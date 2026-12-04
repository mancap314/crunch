#define _POSIX_C_SOURCE 200809L
#include "crunch/crunch.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>

static const char *tmp_dir(void) {
#ifdef _WIN32
    const char *dir = getenv("TEMP");
    if (!dir || !dir[0]) dir = getenv("TMP");
    return (dir && dir[0]) ? dir : ".";
#else
    return "/tmp";
#endif
}

#define CR_CHECK(cond)                                                     \
    do {                                                                   \
        if (!(cond)) {                                                     \
            fprintf(stderr, "CHECK FAILED at %s:%d: %s\n", __FILE__,       \
                    __LINE__, #cond);                                      \
            abort();                                                       \
        }                                                                  \
    } while (0)

typedef struct TsanWorkerArg {
    int tid;
    CrTable *shared_left;
    CrTable *shared_right;
} TsanWorkerArg;

static void *tsan_worker(void *arg) {
    TsanWorkerArg *wa = (TsanWorkerArg *)arg;
    char csv_path[512];
    char pq_path[512];
    const char *td = tmp_dir();
    snprintf(csv_path, sizeof(csv_path), "%s/crunch_tsan_%d.csv", td, wa->tid);
    snprintf(pq_path, sizeof(pq_path), "%s/crunch_tsan_%d.parquet", td, wa->tid);

    for (int iter = 0; iter < 5; iter++) {
        /* 1. Filter + Mutate + GroupBy + Arrange */
        CrTable *agg =
            cr_df_from_table(wa->shared_left)
                ->filter(cr_gt(col("val"), lit_f64(10.0)))
                ->mutate(exprs(as("v2", cr_mul(col("val"), lit_f64(1.5)))))
                ->group_by(cols("region"))
                ->summarise(aggs(agg_count("n"), agg_sum("v2", "tot")))
                ->arrange(keys(desc("tot")))
                ->$$;
        CR_CHECK(agg != NULL && agg->n_rows == 3u);
        cr_table_release(agg);

        /* 2. Concurrent Join + Window Mutate */
        CrTable *jn =
            cr_df_from_table(wa->shared_left)
                ->inner_join(cr_df_from_table(wa->shared_right), on("id"))
                ->group_by(cols("region"))
                ->mutate(exprs(as("rn", win_row_number()),
                               as("mean_v", win_mean(col("val")))))
                ->$$;
        CR_CHECK(jn != NULL && jn->n_rows == wa->shared_left->n_rows);
        cr_table_release(jn);

        /* 3. Concurrent CSV + Parquet roundtrip */
        CR_CHECK(cr_df_from_table(wa->shared_left)
                     ->head(500u)
                     ->write_parquet(pq_path, cr_parquet_write_opts()) ==
                 CR_OK);
        CrTable *pq =
            cr_df_read_parquet(pq_path, cr_parquet_read_opts())->$$;
        CR_CHECK(pq != NULL && pq->n_rows == 500u);
        cr_table_release(pq);

        CR_CHECK(cr_df_from_table(wa->shared_left)
                     ->head(200u)
                     ->write_csv(csv_path, cr_csv_opts()) == CR_OK);
        CrTable *cv = cr_df_read_csv(csv_path, cr_csv_opts())->$$;
        CR_CHECK(cv != NULL && cv->n_rows == 200u);
        cr_table_release(cv);
    }

    remove(csv_path);
    remove(pq_path);
    return NULL;
}

int main(void) {
    const size_t N = 2000u;
    int64_t *ids = (int64_t *)cr_aligned_alloc(64u, N * sizeof(int64_t));
    double *vals = (double *)cr_aligned_alloc(64u, N * sizeof(double));
    const char **regs = (const char **)malloc(N * sizeof(const char *));
    const char *rlist[] = {"EU", "US", "APAC"};
    for (size_t i = 0; i < N; i++) {
        ids[i] = (int64_t)i;
        vals[i] = (double)(i % 100u) + 1.0;
        regs[i] = rlist[i % 3u];
    }

    CrTable *left = cr_table_create(3u);
    CR_CHECK(cr_table_add_i64(left, "id", ids, N) == CR_OK);
    CR_CHECK(cr_table_add_dict(left, "region", regs, N) == CR_OK);
    CR_CHECK(cr_table_add_f64(left, "val", vals, N) == CR_OK);

    CrTable *right = cr_table_create(2u);
    CR_CHECK(cr_table_add_i64(right, "id", ids, N) == CR_OK);
    CR_CHECK(cr_table_add_f64(right, "w", vals, N) == CR_OK);

    cr_aligned_free(ids);
    cr_aligned_free(vals);
    free(regs);

    enum { N_THREADS = 6 };
    pthread_t th[N_THREADS];
    TsanWorkerArg args[N_THREADS];
    for (int t = 0; t < N_THREADS; t++) {
        args[t].tid = t;
        args[t].shared_left = left;
        args[t].shared_right = right;
        pthread_create(&th[t], NULL, tsan_worker, &args[t]);
    }
    for (int t = 0; t < N_THREADS; t++) {
        pthread_join(th[t], NULL);
    }

    cr_table_release(left);
    cr_table_release(right);
    printf("[test] Phase 4 TSan concurrency stress test PASSED.\n");
    return 0;
}
