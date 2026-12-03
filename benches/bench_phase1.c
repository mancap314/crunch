#define _POSIX_C_SOURCE 200809L
#include "crunch/crunch.h"

#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static double now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

int main(void) {
    const size_t N = 10000000u;
    int64_t *ids = (int64_t *)cr_aligned_alloc(64u, N * sizeof(int64_t));
    double *amounts = (double *)cr_aligned_alloc(64u, N * sizeof(double));
    double *taxes = (double *)cr_aligned_alloc(64u, N * sizeof(double));
    const char **regions =
        (const char **)malloc(N * sizeof(const char *));
    const char *reg_vals[] = {"EU", "US", "APAC", "LATAM", "MEA"};

    if (!ids || !amounts || !taxes || !regions) {
        fprintf(stderr, "OOM\n");
        return 1;
    }

    for (size_t i = 0; i < N; i++) {
        ids[i] = (int64_t)(i % 1000u);
        amounts[i] = (double)((i * 2654435761u) % 10000u);
        taxes[i] = amounts[i] * 0.1;
        regions[i] = reg_vals[i % 5u];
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

    (void)cr_pool_global();

    /* 1. Filter + Mutate + Zero-Copy Select */
    double t0 = now_sec();
    CrTable *fms = cr_df_from_table(tbl)
                       ->filter(cr_gt(col("amount"), lit_f64(5000.0)))
                       ->mutate(exprs(as("net", cr_sub(col("amount"), col("tax")))))
                       ->select(cols("region", "net"))
                       ->$$;
    double t1 = now_sec();
    printf("[10M] filter+mutate+select -> %zu rows in %.2f ms (%.2f M rows/s)\n",
           fms->n_rows, (t1 - t0) * 1000.0, ((double)N / 1e6) / (t1 - t0));
    cr_table_release(fms);

    /* 2. Parallel Radix Arrange on 10M f64 */
    double t2 = now_sec();
    CrTable *sorted =
        cr_df_from_table(tbl)->arrange(keys(desc("amount")))->$$;
    double t3 = now_sec();
    printf("[10M] arrange(desc(amount)) -> %zu rows in %.2f ms (%.2f M rows/s)\n",
           sorted->n_rows, (t3 - t2) * 1000.0, ((double)N / 1e6) / (t3 - t2));
    cr_table_release(sorted);

    /* 3. Parallel GroupBy + Summarise on 10M rows (5000 groups) */
    double t4 = now_sec();
    CrTable *grp = cr_df_from_table(tbl)
                       ->group_by(cols("region", "id"))
                       ->summarise(aggs(agg_count("n"),
                                        agg_sum("amount", "sum_a"),
                                        agg_mean("amount", "mean_a")))
                       ->$$;
    double t5 = now_sec();
    printf("[10M] group_by+summarise -> %zu groups in %.2f ms (%.2f M rows/s)\n",
           grp->n_rows, (t5 - t4) * 1000.0, ((double)N / 1e6) / (t5 - t4));
    cr_table_release(grp);

    /* 4. Parallel Pivot Longer on 2M rows x 3 cols -> 6M rows */
    CrTable *wide = cr_df_from_table(tbl)
                        ->slice(0u, 2000000u)
                        ->select(cols("id", "amount", "tax"))
                        ->$$;
    double t6 = now_sec();
    CrTable *pl = cr_df_from_table(wide)
                      ->pivot_longer(cols("amount", "tax"), "metric", "val")
                      ->$$;
    double t7 = now_sec();
    printf("[2M->4M] pivot_longer -> %zu rows in %.2f ms (%.2f M out-rows/s)\n",
           pl->n_rows, (t7 - t6) * 1000.0,
           ((double)pl->n_rows / 1e6) / (t7 - t6));
    cr_table_release(pl);
    cr_table_release(wide);

    cr_table_release(tbl);
    return 0;
}
