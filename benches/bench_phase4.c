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
    const size_t N = 5000000u;

    int64_t *ids = (int64_t *)cr_aligned_alloc(64u, N * sizeof(int64_t));
    double *amounts = (double *)cr_aligned_alloc(64u, N * sizeof(double));
    double *taxes = (double *)cr_aligned_alloc(64u, N * sizeof(double));
    const char **regions =
        (const char **)malloc(N * sizeof(const char *));
    const char *rvals[] = {"EU", "US", "APAC", "LATAM", "MEA"};

    for (size_t i = 0; i < N; i++) {
        ids[i] = (int64_t)(i % 500u);
        amounts[i] = (double)((i * 2654435761u) % 10000u);
        taxes[i] = amounts[i] * 0.12;
        regions[i] = rvals[i % 5u];
    }

    CrTable *tbl = cr_table_create(4u);
    cr_table_add_i64(tbl, "id", ids, N);
    cr_table_add_dict(tbl, "region", regions, N);
    cr_table_add_f64(tbl, "amount", amounts, N);
    cr_table_add_f64(tbl, "tax", taxes, N);
    cr_aligned_free(ids);
    cr_aligned_free(amounts);
    cr_aligned_free(taxes);
    free(regions);

    printf("=== crunch Phase 4 End-to-End Performance Suite (5M rows) ===\n");

    double t0 = now_sec();
    CrTable *e2e =
        cr_df_from_table(tbl)
            ->filter(cr_gt(col("amount"), lit_f64(2500.0)))
            ->mutate(exprs(as("net", cr_sub(col("amount"), col("tax")))))
            ->group_by(cols("region"))
            ->summarise(aggs(agg_count("n"), agg_sum("net", "total_net"),
                             agg_mean("net", "avg_net")))
            ->arrange(keys(desc("total_net")))
            ->$$;
    double t1 = now_sec();
    printf("1. E2E dplyr pipeline (filter+mutate+group_by+summarise+arrange): %.2f ms (%.2f M rows/s)\n",
           (t1 - t0) * 1000.0, ((double)N / 1e6) / (t1 - t0));
    cr_table_release(e2e);

    char pq[512];
    make_tmp_path(pq, sizeof(pq), "crunch_p4_bench.parquet");
    double t2 = now_sec();
    cr_df_from_table(tbl)->write_parquet(
        pq, cr_parquet_write_opts(.compression = CR_PARQUET_ZSTD));
    double t3 = now_sec();
    printf("2. Write 5M rows Parquet (ZSTD): %.2f ms\n", (t3 - t2) * 1000.0);

    double t4 = now_sec();
    CrTable *pq_full = cr_df_read_parquet(pq, cr_parquet_read_opts())->$$;
    double t5 = now_sec();
    printf("3. Read 5M rows Parquet (all 4 cols): %.2f ms (%.2f M rows/s)\n",
           (t5 - t4) * 1000.0, ((double)N / 1e6) / (t5 - t4));
    cr_table_release(pq_full);

    double t6 = now_sec();
    CrTable *pq_opt = cr_df_read_parquet(pq, cr_parquet_read_opts())
                          ->filter(cr_gt(col("amount"), lit_f64(9000.0)))
                          ->select(cols("region", "amount"))
                          ->$$;
    double t7 = now_sec();
    printf("4. Optimized Parquet query (proj+pred pushdown -> %zu rows): %.2f ms\n",
           pq_opt->n_rows, (t7 - t6) * 1000.0);
    cr_table_release(pq_opt);

    remove(pq);
    cr_table_release(tbl);
    return 0;
}
