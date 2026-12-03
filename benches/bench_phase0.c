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
    const size_t N = 5000000u;
    int64_t *ids = (int64_t *)cr_aligned_alloc(64u, N * sizeof(int64_t));
    double *amounts = (double *)cr_aligned_alloc(64u, N * sizeof(double));
    double *taxes = (double *)cr_aligned_alloc(64u, N * sizeof(double));
    if (!ids || !amounts || !taxes) {
        fprintf(stderr, "Allocation failed\n");
        return 1;
    }

    for (size_t i = 0; i < N; i++) {
        ids[i] = (int64_t)i;
        amounts[i] = (double)(i % 1000u);
        taxes[i] = (double)(i % 100u) * 0.5;
    }

    CrTable *tbl = cr_table_create(3u);
    cr_table_add_i64(tbl, "id", ids, N);
    cr_table_add_f64(tbl, "amount", amounts, N);
    cr_table_add_f64(tbl, "tax", taxes, N);
    cr_aligned_free(ids);
    cr_aligned_free(amounts);
    cr_aligned_free(taxes);

    /* Warm up thread pool */
    (void)cr_pool_global();

    double t0 = now_sec();
    CrTable *out = cr_df_from_table(tbl)
                       ->filter(cr_gt(col("amount"), lit_f64(500.0)))
                       ->mutate(exprs(as("net", cr_sub(col("amount"), col("tax")))))
                       ->select(cols("id", "net"))
                       ->$$;
    double t1 = now_sec();

    printf("Benchmarked %zu rows -> %zu matched rows in %.2f ms (%.2f M rows/s)\n",
           N, out ? out->n_rows : 0u, (t1 - t0) * 1000.0,
           ((double)N / 1e6) / (t1 - t0));

    cr_table_release(out);
    cr_table_release(tbl);
    return 0;
}
