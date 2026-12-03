#define _POSIX_C_SOURCE 200809L
#include "crunch/crunch.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ((double)ts.tv_sec * 1e3) + ((double)ts.tv_nsec * 1e-6);
}

static int cmp_double(const void *a, const void *b) {
    double x = *(const double *)a;
    double y = *(const double *)b;
    return (x > y) - (x < y);
}

static void report_bench(const char *name, const double times[3], size_t rows) {
    double sorted[3] = {times[0], times[1], times[2]};
    qsort(sorted, 3u, sizeof(double), cmp_double);
    printf("%-42s | min: %8.2f ms | med: %8.2f ms | rows: %zu\n", name,
           sorted[0], sorted[1], rows);
}

static const char *P_MAIN_PQ = "/tmp/crunch_cmp_5m.parquet";
static const char *P_MAIN_CSV = "/tmp/crunch_cmp_5m.csv";
static const char *P_JOIN_L = "/tmp/crunch_cmp_left_2m.parquet";
static const char *P_JOIN_R = "/tmp/crunch_cmp_right_200k.parquet";
static const char *P_WIDE_PQ = "/tmp/crunch_cmp_wide_1m.parquet";

static void generate_datasets(void) {
    const size_t N = 5000000u;
    int64_t *ids = (int64_t *)cr_aligned_alloc(64u, N * sizeof(int64_t));
    double *amounts = (double *)cr_aligned_alloc(64u, N * sizeof(double));
    double *taxes = (double *)cr_aligned_alloc(64u, N * sizeof(double));
    const char **regions = (const char **)malloc(N * sizeof(const char *));
    const char *rvals[] = {"EU", "US", "APAC", "LATAM", "MEA"};

    for (size_t i = 0; i < N; i++) {
        ids[i] = (int64_t)(i % 1000u);
        amounts[i] = (double)((i * 2654435761u) % 10000u);
        taxes[i] = amounts[i] * 0.12;
        regions[i] = rvals[i % 5u];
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

    printf("Generating %s and %s...\n", P_MAIN_PQ, P_MAIN_CSV);
    cr_df_from_table(tbl)->write_parquet(
        P_MAIN_PQ, cr_parquet_write_opts(.compression = CR_PARQUET_ZSTD));
    cr_df_from_table(tbl)->write_csv(P_MAIN_CSV, cr_csv_opts());
    cr_table_release(tbl);

    /* Join tables: 2M x 200k */
    const size_t NL = 2000000u, NR = 200000u;
    int64_t *lk = (int64_t *)cr_aligned_alloc(64u, NL * sizeof(int64_t));
    double *lv = (double *)cr_aligned_alloc(64u, NL * sizeof(double));
    for (size_t i = 0; i < NL; i++) {
        lk[i] = (int64_t)(i % NR);
        lv[i] = (double)i * 0.5;
    }
    CrTable *jl = cr_table_create(2u);
    cr_table_add_i64(jl, "k", lk, NL);
    cr_table_add_f64(jl, "v", lv, NL);
    cr_aligned_free(lk);
    cr_aligned_free(lv);
    cr_df_from_table(jl)->write_parquet(
        P_JOIN_L, cr_parquet_write_opts(.compression = CR_PARQUET_ZSTD));
    cr_table_release(jl);

    int64_t *rk = (int64_t *)cr_aligned_alloc(64u, NR * sizeof(int64_t));
    double *rw = (double *)cr_aligned_alloc(64u, NR * sizeof(double));
    for (size_t i = 0; i < NR; i++) {
        rk[i] = (int64_t)i;
        rw[i] = (double)i * 2.0;
    }
    CrTable *jr = cr_table_create(2u);
    cr_table_add_i64(jr, "k", rk, NR);
    cr_table_add_f64(jr, "w", rw, NR);
    cr_aligned_free(rk);
    cr_aligned_free(rw);
    cr_df_from_table(jr)->write_parquet(
        P_JOIN_R, cr_parquet_write_opts(.compression = CR_PARQUET_ZSTD));
    cr_table_release(jr);

    /* Wide table for pivot_longer: 1M rows x 4 cols */
    const size_t NW = 1000000u;
    int64_t *wid = (int64_t *)cr_aligned_alloc(64u, NW * sizeof(int64_t));
    double *q1 = (double *)cr_aligned_alloc(64u, NW * sizeof(double));
    double *q2 = (double *)cr_aligned_alloc(64u, NW * sizeof(double));
    double *q3 = (double *)cr_aligned_alloc(64u, NW * sizeof(double));
    for (size_t i = 0; i < NW; i++) {
        wid[i] = (int64_t)i;
        q1[i] = (double)(i % 100u);
        q2[i] = (double)((i + 1u) % 100u);
        q3[i] = (double)((i + 2u) % 100u);
    }
    CrTable *wt = cr_table_create(4u);
    cr_table_add_i64(wt, "id", wid, NW);
    cr_table_add_f64(wt, "q1", q1, NW);
    cr_table_add_f64(wt, "q2", q2, NW);
    cr_table_add_f64(wt, "q3", q3, NW);
    cr_aligned_free(wid);
    cr_aligned_free(q1);
    cr_aligned_free(q2);
    cr_aligned_free(q3);
    cr_df_from_table(wt)->write_parquet(
        P_WIDE_PQ, cr_parquet_write_opts(.compression = CR_PARQUET_ZSTD));
    cr_table_release(wt);
    printf("Datasets ready.\n");
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "--gen") == 0) {
        generate_datasets();
        return 0;
    }

    (void)cr_pool_global();
    printf("=== crunch (C11, threads=%zu) ===\n",
           cr_pool_num_threads(cr_pool_global()));

    CrTable *main_tbl = cr_df_read_parquet(P_MAIN_PQ, cr_parquet_read_opts())->$$;
    CrTable *join_l = cr_df_read_parquet(P_JOIN_L, cr_parquet_read_opts())->$$;
    CrTable *join_r = cr_df_read_parquet(P_JOIN_R, cr_parquet_read_opts())->$$;
    CrTable *wide_tbl = cr_df_read_parquet(P_WIDE_PQ, cr_parquet_read_opts())->$$;
    if (!main_tbl || !join_l || !join_r || !wide_tbl) {
        fprintf(stderr, "Missing benchmark files. Run with --gen first.\n");
        return 1;
    }

    double times[3];
    size_t out_rows = 0;

    /* 1. filter + mutate + select (5M rows) */
    for (int it = -1; it < 3; it++) {
        double t0 = now_ms();
        CrTable *r = cr_df_from_table(main_tbl)
                         ->filter(cr_gt(col("amount"), lit_f64(5000.0)))
                         ->mutate(exprs(as("net", cr_sub(col("amount"), col("tax")))))
                         ->select(cols("id", "region", "net"))
                         ->$$;
        double t1 = now_ms();
        out_rows = r->n_rows;
        cr_table_release(r);
        if (it >= 0) times[it] = t1 - t0;
    }
    report_bench("1. filter+mutate+select (5M)", times, out_rows);

    /* 2. group_by + summarise (5M rows, 5000 groups) */
    for (int it = -1; it < 3; it++) {
        double t0 = now_ms();
        CrTable *r = cr_df_from_table(main_tbl)
                         ->group_by(cols("region", "id"))
                         ->summarise(aggs(agg_count("n"),
                                          agg_sum("amount", "sum_a"),
                                          agg_mean("amount", "mean_a")))
                         ->$$;
        double t1 = now_ms();
        out_rows = r->n_rows;
        cr_table_release(r);
        if (it >= 0) times[it] = t1 - t0;
    }
    report_bench("2. group_by+summarise (5M, 5k grps)", times, out_rows);

    /* 3. arrange desc(amount) (5M rows) */
    for (int it = -1; it < 3; it++) {
        double t0 = now_ms();
        CrTable *r =
            cr_df_from_table(main_tbl)->arrange(keys(desc("amount")))->$$;
        double t1 = now_ms();
        out_rows = r->n_rows;
        cr_table_release(r);
        if (it >= 0) times[it] = t1 - t0;
    }
    report_bench("3. arrange desc(amount) (5M)", times, out_rows);

    /* 4. inner_join (2M x 200k) */
    for (int it = -1; it < 3; it++) {
        double t0 = now_ms();
        CrTable *r = cr_df_from_table(join_l)
                         ->inner_join(cr_df_from_table(join_r), on("k"))
                         ->$$;
        double t1 = now_ms();
        out_rows = r->n_rows;
        cr_table_release(r);
        if (it >= 0) times[it] = t1 - t0;
    }
    report_bench("4. inner_join (2M x 200k)", times, out_rows);

    /* 5. pivot_longer (1M x 3 cols -> 3M rows) */
    for (int it = -1; it < 3; it++) {
        double t0 = now_ms();
        CrTable *r = cr_df_from_table(wide_tbl)
                         ->pivot_longer(cols("q1", "q2", "q3"), "q", "val")
                         ->$$;
        double t1 = now_ms();
        out_rows = r->n_rows;
        cr_table_release(r);
        if (it >= 0) times[it] = t1 - t0;
    }
    report_bench("5. pivot_longer (1M -> 3M)", times, out_rows);

    /* 6. read_csv (5M rows) */
    for (int it = -1; it < 3; it++) {
        double t0 = now_ms();
        CrTable *r = cr_df_read_csv(P_MAIN_CSV, cr_csv_opts())->$$;
        double t1 = now_ms();
        out_rows = r->n_rows;
        cr_table_release(r);
        if (it >= 0) times[it] = t1 - t0;
    }
    report_bench("6. read_csv (5M)", times, out_rows);

    /* 7. read_parquet full + pushed proj/pred */
    for (int it = -1; it < 3; it++) {
        double t0 = now_ms();
        CrTable *r = cr_df_read_parquet(P_MAIN_PQ, cr_parquet_read_opts())->$$;
        double t1 = now_ms();
        out_rows = r->n_rows;
        cr_table_release(r);
        if (it >= 0) times[it] = t1 - t0;
    }
    report_bench("7a. read_parquet all 4 cols (5M)", times, out_rows);

    for (int it = -1; it < 3; it++) {
        double t0 = now_ms();
        CrTable *r = cr_df_read_parquet(P_MAIN_PQ, cr_parquet_read_opts())
                         ->filter(cr_gt(col("amount"), lit_f64(9000.0)))
                         ->select(cols("region", "amount"))
                         ->$$;
        double t1 = now_ms();
        out_rows = r->n_rows;
        cr_table_release(r);
        if (it >= 0) times[it] = t1 - t0;
    }
    report_bench("7b. scan_parquet filter+select (5M)", times, out_rows);

    /* 8. E2E lazy pipeline */
    for (int it = -1; it < 3; it++) {
        double t0 = now_ms();
        CrTable *r =
            cr_df_read_parquet(P_MAIN_PQ, cr_parquet_read_opts())
                ->filter(cr_gt(col("amount"), lit_f64(2500.0)))
                ->mutate(exprs(as("net", cr_sub(col("amount"), col("tax")))))
                ->group_by(cols("region"))
                ->summarise(aggs(agg_count("n"), agg_sum("net", "sum_net"),
                                 agg_mean("net", "avg_net")))
                ->arrange(keys(desc("sum_net")))
                ->$$;
        double t1 = now_ms();
        out_rows = r->n_rows;
        cr_table_release(r);
        if (it >= 0) times[it] = t1 - t0;
    }
    report_bench("8. E2E parquet->agg->sort (5M)", times, out_rows);

    cr_table_release(main_tbl);
    cr_table_release(join_l);
    cr_table_release(join_r);
    cr_table_release(wide_tbl);
    return 0;
}
