#define _POSIX_C_SOURCE 200809L
#include "crunch/crunch.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CR_CHECK(cond)                                                     \
    do {                                                                   \
        if (!(cond)) {                                                     \
            fprintf(stderr, "CHECK FAILED at %s:%d: %s\n", __FILE__,       \
                    __LINE__, #cond);                                      \
            abort();                                                       \
        }                                                                  \
    } while (0)

static void test_core_and_arena(void) {
    CrCpuFeatures feat = cr_cpu_features();
    printf("[test] CPU SIMD: sse42=%d avx2=%d fma=%d avx512f=%d neon=%d\n",
           feat.sse42, feat.avx2, feat.fma, feat.avx512f, feat.neon);

    void *p = cr_aligned_alloc(64u, 1024u);
    CR_CHECK(p != NULL);
    CR_CHECK(((uintptr_t)p % 64u) == 0u);
    cr_aligned_free(p);

    CrArena arena;
    cr_arena_init(&arena, 256u);
    void *a1 = cr_arena_alloc(&arena, 64u, 64u);
    void *a2 = cr_arena_alloc(&arena, 512u, 32u);
    CR_CHECK(a1 && ((uintptr_t)a1 % 64u) == 0u);
    CR_CHECK(a2 && ((uintptr_t)a2 % 32u) == 0u);
    cr_arena_reset(&arena);
    cr_arena_destroy(&arena);
}

typedef struct PoolTestCtx {
    int64_t *arr;
} PoolTestCtx;

static void fill_range(size_t start, size_t end, size_t worker_id, void *ctx) {
    (void)worker_id;
    PoolTestCtx *c = (PoolTestCtx *)ctx;
    for (size_t i = start; i < end; i++) {
        c->arr[i] = (int64_t)(i * 2u + 1u);
    }
}

static void test_thread_pool(void) {
    const size_t N = 200000u;
    int64_t *arr = (int64_t *)cr_aligned_calloc(64u, N, sizeof(int64_t));
    CR_CHECK(arr != NULL);
    PoolTestCtx ctx = {.arr = arr};
    cr_pool_parallel_for(cr_pool_global(), N, 4096u, fill_range, &ctx);
    for (size_t i = 0; i < N; i++) {
        CR_CHECK(arr[i] == (int64_t)(i * 2u + 1u));
    }
    cr_aligned_free(arr);
}

static CrTable *make_sample_table(void) {
    const char *regions[] = {"EU", "US", "EU", "APAC", "US", "EU"};
    const double amounts[] = {120.0, 45.0, 250.0, 310.0, 80.0, 150.0};
    const double taxes[] = {20.0, 5.0, 50.0, 10.0, 8.0, 30.0};
    const int64_t ids[] = {1, 2, 3, 4, 5, 6};

    CrTable *tbl = cr_table_create(4u);
    CR_CHECK(tbl != NULL);
    CR_CHECK(cr_table_add_i64(tbl, "id", ids, 6u) == CR_OK);
    CR_CHECK(cr_table_add_str(tbl, "region", regions, 6u) == CR_OK);
    CR_CHECK(cr_table_add_f64(tbl, "amount", amounts, 6u) == CR_OK);
    CR_CHECK(cr_table_add_f64(tbl, "tax", taxes, 6u) == CR_OK);
    return tbl;
}

static void test_fluent_pipeline_and_save(void) {
    CrTable *src = make_sample_table();

    /* Basic chain: all intermediate CrDf wrappers auto-freed by ->$$ */
    CrTable *res =
        cr_df_from_table(src)
            ->filter(cr_gt(col("amount"), lit_f64(100.0)))
            ->mutate(exprs(as("net", cr_sub(col("amount"), col("tax")))))
            ->select(cols("id", "region", "net"))
            ->$$;

    CR_CHECK(res != NULL);
    CR_CHECK(res->n_rows == 4u);
    CR_CHECK(res->n_cols == 3u);

    const int64_t *ids = (const int64_t *)res->cols[0].data;
    const double *nets = (const double *)res->cols[2].data;
    CR_CHECK(ids[0] == 1 && fabs(nets[0] - 100.0) < 1e-9);
    CR_CHECK(ids[1] == 3 && fabs(nets[1] - 200.0) < 1e-9);
    CR_CHECK(ids[2] == 4 && fabs(nets[2] - 300.0) < 1e-9);
    CR_CHECK(ids[3] == 6 && fabs(nets[3] - 120.0) < 1e-9);

    cr_table_print(res, 10u);
    cr_table_release(res);

    /* Retained base chain reused twice via $(base) */
    CrDf *saved = cr_df_from_table(src)
                      ->filter(cr_eq(col("region"), lit_str("EU")))
                      ->save();

    CrTable *eu_all = $(saved)->select(cols("id", "amount"))->$$;
    CrTable *eu_top = $(saved)->slice(1u, 2u)->select(cols("id"))->$$;
    CR_CHECK(eu_all != NULL && eu_all->n_rows == 3u);
    CR_CHECK(eu_top != NULL && eu_top->n_rows == 2u);
    CR_CHECK(((const int64_t *)eu_top->cols[0].data)[0] == 3);
    CR_CHECK(((const int64_t *)eu_top->cols[0].data)[1] == 6);

    cr_table_release(eu_all);
    cr_table_release(eu_top);
    cr_df_release(saved);
    cr_table_release(src);
}

static void test_sticky_error_propagation(void) {
    CrTable *src = make_sample_table();

    CrDf *bad = cr_df_from_table(src)
                    ->filter(cr_gt(col("amount"), lit_f64(100.0)))
                    ->select(cols("does_not_exist"))
                    ->mutate(exprs(as("x", cr_lit_i64(1))))
                    ->save();

    CrTable *out = $(bad)->$$;
    CR_CHECK(out == NULL);
    CR_CHECK(!$(bad)->ok());
    CR_CHECK($(bad)->err_code() == CR_ERR_NOT_FOUND);
    printf("[test] Expected sticky error: %s\n", $(bad)->err_msg());

    cr_df_release(bad);
    cr_table_release(src);
}

static void *concurrent_chain_worker(void *arg) {
    CrTable *src = (CrTable *)arg;
    for (int iter = 0; iter < 50; iter++) {
        CrTable *t =
            cr_df_from_table(src)
                ->filter(cr_gt(col("amount"), lit_f64(100.0)))
                ->mutate(
                    exprs(as("doubled", cr_mul(col("amount"), lit_f64(2.0)))))
                ->select(cols("id", "doubled"))
                ->$$;
        CR_CHECK(t != NULL && t->n_rows == 4u);
        cr_table_release(t);
    }
    return NULL;
}

static void test_concurrent_user_chains(void) {
    CrTable *src = make_sample_table();
    pthread_t t1, t2;
    pthread_create(&t1, NULL, concurrent_chain_worker, src);
    pthread_create(&t2, NULL, concurrent_chain_worker, src);
    pthread_join(t1, NULL);
    pthread_join(t2, NULL);
    cr_table_release(src);
}

int main(void) {
    test_core_and_arena();
    test_thread_pool();
    test_fluent_pipeline_and_save();
    test_sticky_error_propagation();
    test_concurrent_user_chains();
    printf("[test] All Phase 0 tests PASSED.\n");
    return 0;
}
