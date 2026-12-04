#define _POSIX_C_SOURCE 200809L
#include "crunch/crunch.h"

#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <time.h>

static void make_tmp_path(char *out, size_t cap, const char *name) {
#ifdef _WIN32
    const char *dir = getenv("TEMP");
    if (!dir || !dir[0]) dir = getenv("TMP");
    if (!dir || !dir[0]) dir = ".";
    snprintf(out, cap, "%s\\%s", dir, name);
#else
    snprintf(out, cap, "/tmp/%s", name);
#endif
}

static double now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static double file_mb(const char *path) {
    struct stat st;
    if (stat(path, &st) != 0) return 0.0;
    return (double)st.st_size / (1024.0 * 1024.0);
}

int main(void) {
    const size_t N = 1000000u;
    int64_t *ids = (int64_t *)cr_aligned_alloc(64u, N * sizeof(int64_t));
    double *amounts = (double *)cr_aligned_alloc(64u, N * sizeof(double));
    double *taxes = (double *)cr_aligned_alloc(64u, N * sizeof(double));
    const char **regions =
        (const char **)malloc(N * sizeof(const char *));
    const char *reg_vals[] = {"EU", "US", "APAC", "LATAM", "MEA"};

    for (size_t i = 0; i < N; i++) {
        ids[i] = (int64_t)i;
        amounts[i] = (double)((i * 2654435761u) % 10000u) * 0.25;
        taxes[i] = amounts[i] * 0.1;
        regions[i] = reg_vals[i % 5u];
    }

    CrTable *tbl = cr_table_create(4u);
    cr_table_add_i64(tbl, "id", ids, N);
    cr_table_add_str(tbl, "region", regions, N);
    cr_table_add_f64(tbl, "amount", amounts, N);
    cr_table_add_f64(tbl, "tax", taxes, N);
    cr_aligned_free(ids);
    cr_aligned_free(amounts);
    cr_aligned_free(taxes);
    free(regions);

    (void)cr_pool_global();

    char csv_p[512], pq_z_p[512], pq_u_p[512], sq_p[512];
    make_tmp_path(csv_p, sizeof(csv_p), "crunch_bench.csv");
    make_tmp_path(pq_z_p, sizeof(pq_z_p), "crunch_bench_zstd.parquet");
    make_tmp_path(pq_u_p, sizeof(pq_u_p), "crunch_bench_uncomp.parquet");
    make_tmp_path(sq_p, sizeof(sq_p), "crunch_bench.sqlite");
    remove(sq_p);

    double t0 = now_sec();
    cr_df_from_table(tbl)->write_csv(csv_p, cr_csv_opts());
    double t1 = now_sec();
    double csv_mb = file_mb(csv_p);
    printf("[1M] write_csv: %.2f ms (%.1f MB, %.1f MB/s)\n", (t1 - t0) * 1000.0,
           csv_mb, csv_mb / (t1 - t0));

    double t2 = now_sec();
    CrTable *c_in = cr_df_read_csv(csv_p, cr_csv_opts())->$$;
    double t3 = now_sec();
    printf("[1M] read_csv (SIMD+parallel): %.2f ms (%.1f MB/s, %.2f M rows/s)\n",
           (t3 - t2) * 1000.0, csv_mb / (t3 - t2), 1.0 / (t3 - t2));
    cr_table_release(c_in);

    double t4 = now_sec();
    cr_df_from_table(tbl)->write_parquet(
        pq_z_p, cr_parquet_write_opts(.compression = CR_PARQUET_ZSTD));
    double t5 = now_sec();
    printf("[1M] write_parquet (ZSTD): %.2f ms (%.2f MB)\n",
           (t5 - t4) * 1000.0, file_mb(pq_z_p));

    double t6 = now_sec();
    CrTable *pq_in =
        cr_df_read_parquet(pq_z_p, cr_parquet_read_opts())->$$;
    double t7 = now_sec();
    printf("[1M] read_parquet (ZSTD, all cols): %.2f ms (%.2f M rows/s)\n",
           (t7 - t6) * 1000.0, 1.0 / (t7 - t6));
    cr_table_release(pq_in);

    cr_df_from_table(tbl)->write_parquet(
        pq_u_p, cr_parquet_write_opts(.compression = CR_PARQUET_UNCOMPRESSED));
    const char *proj[] = {"id", "amount"};
    double t8 = now_sec();
    CrTable *pq_proj =
        cr_df_read_parquet(
            pq_u_p, cr_parquet_read_opts(.n_proj_cols = 2u, .proj_cols = proj))
            ->$$;
    double t9 = now_sec();
    printf("[1M] read_parquet (Uncomp, 2-col proj): %.2f ms (%.2f M rows/s)\n",
           (t9 - t8) * 1000.0, 1.0 / (t9 - t8));
    cr_table_release(pq_proj);

    /* SQLite 100k rows */
    CrTable *sub = cr_df_from_table(tbl)->head(100000u)->$$;
    double t10 = now_sec();
    cr_df_from_table(sub)->write_sqlite(sq_p, "bench", true);
    double t11 = now_sec();
    CrTable *sq_in = cr_df_read_sqlite(sq_p, "bench")->$$;
    double t12 = now_sec();
    printf("[100k] write_sqlite: %.2f ms | read_sqlite: %.2f ms\n",
           (t11 - t10) * 1000.0, (t12 - t11) * 1000.0);
    cr_table_release(sq_in);
    cr_table_release(sub);

    remove(csv_p);
    remove(pq_z_p);
    remove(pq_u_p);
    remove(sq_p);
    cr_table_release(tbl);
    return 0;
}
