#define _POSIX_C_SOURCE 200809L
#include "crunch/crunch.h"

#include <stdio.h>
#include <stdlib.h>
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

int main(void) {
    (void)cr_pool_global();

    /* 1. Parallel Partitioned Hash Join: 2,000,000 x 200,000 */
    const size_t NL = 2000000u;
    const size_t NR = 200000u;
    int64_t *lkeys = (int64_t *)cr_aligned_alloc(64u, NL * sizeof(int64_t));
    double *lvals = (double *)cr_aligned_alloc(64u, NL * sizeof(double));
    for (size_t i = 0; i < NL; i++) {
        lkeys[i] = (int64_t)(i % NR);
        lvals[i] = (double)i * 0.5;
    }
    CrTable *left = cr_table_create(2u);
    cr_table_add_i64(left, "k", lkeys, NL);
    cr_table_add_f64(left, "v", lvals, NL);
    cr_aligned_free(lkeys);
    cr_aligned_free(lvals);

    int64_t *rkeys = (int64_t *)cr_aligned_alloc(64u, NR * sizeof(int64_t));
    double *rvals = (double *)cr_aligned_alloc(64u, NR * sizeof(double));
    for (size_t i = 0; i < NR; i++) {
        rkeys[i] = (int64_t)i;
        rvals[i] = (double)i * 2.0;
    }
    CrTable *right = cr_table_create(2u);
    cr_table_add_i64(right, "k", rkeys, NR);
    cr_table_add_f64(right, "w", rvals, NR);
    cr_aligned_free(rkeys);
    cr_aligned_free(rvals);

    double t0 = now_sec();
    CrTable *joined = cr_df_from_table(left)
                          ->inner_join(cr_df_from_table(right), on("k"))
                          ->$$;
    double t1 = now_sec();
    printf("[2M x 200k] inner_join -> %zu rows in %.2f ms (%.2f M out-rows/s)\n",
           joined->n_rows, (t1 - t0) * 1000.0,
           ((double)joined->n_rows / 1e6) / (t1 - t0));
    cr_table_release(joined);
    cr_table_release(right);

    /* 2. Parquet Row-Group Pruning + Projection Pushdown on 2M rows (31 RGs) */
    char pq[512];
    make_tmp_path(pq, sizeof(pq), "crunch_bench_opt.parquet");
    cr_df_from_table(left)->write_parquet(
        pq, cr_parquet_write_opts(.compression = CR_PARQUET_ZSTD,
                                  .row_group_size = 65536u));

    double t2 = now_sec();
    CrTable *pruned = cr_df_read_parquet(pq, cr_parquet_read_opts())
                          ->filter(cr_gt(col("k"), lit_i64(199990)))
                          ->select(cols("k"))
                          ->$$;
    double t3 = now_sec();
    printf("[2M Parquet] pushed filter+proj -> %zu rows in %.2f ms\n",
           pruned->n_rows, (t3 - t2) * 1000.0);
    cr_table_release(pruned);
    remove(pq);

    /* 3. Fused filter + mutate on 2M rows (10% selectivity) */
    double t4 = now_sec();
    CrTable *fused =
        cr_df_from_table(left)
            ->filter(cr_gt(col("k"), lit_i64(180000)))
            ->mutate(exprs(as("v2", cr_mul(col("v"), lit_f64(2.0)))))
            ->select(cols("k", "v2"))
            ->$$;
    double t5 = now_sec();
    printf("[2M, 10%% sel] fused filter+mutate+select -> %zu rows in %.2f ms\n",
           fused->n_rows, (t5 - t4) * 1000.0);
    cr_table_release(fused);
    cr_table_release(left);

    return 0;
}
