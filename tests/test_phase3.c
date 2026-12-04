#define _POSIX_C_SOURCE 200809L
#include "crunch/crunch.h"
#include "../src/plan_internal.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

#define CR_CHECK(cond)                                                     \
    do {                                                                   \
        if (!(cond)) {                                                     \
            fprintf(stderr, "CHECK FAILED at %s:%d: %s\n", __FILE__,       \
                    __LINE__, #cond);                                      \
            abort();                                                       \
        }                                                                  \
    } while (0)

static bool sv_eq(CrStringView sv, const char *s) {
    size_t l = strlen(s);
    return sv.len == l && memcmp(cr_sv_ptr(&sv), s, l) == 0;
}

static void test_optimizer_and_pushdowns(void) {
    /* 1. Verify constant folding + Parquet projection/predicate pushdown */
    const size_t N = 300u;
    int64_t ids[300];
    double vals[300];
    const char *tags[300];
    for (size_t i = 0; i < N; i++) {
        ids[i] = (int64_t)i;
        vals[i] = (double)i * 1.5;
        tags[i] = (i % 2 == 0) ? "even" : "odd";
    }
    CrTable *tbl = cr_table_create(3u);
    CR_CHECK(cr_table_add_i64(tbl, "id", ids, N) == CR_OK);
    CR_CHECK(cr_table_add_f64(tbl, "val", vals, N) == CR_OK);
    CR_CHECK(cr_table_add_str(tbl, "tag", tags, N) == CR_OK);

    char pq_path[512];
    make_tmp_path(pq_path, sizeof(pq_path), "crunch_opt_test.parquet");
    CR_CHECK(cr_df_from_table(tbl)->write_parquet(
                 pq_path, cr_parquet_write_opts(.row_group_size = 100u)) ==
             CR_OK);

    /* Build plan: read_parquet -> mutate(dead, live) -> arrange -> filter -> select */
    CrDf *df =
        cr_df_read_parquet(pq_path, cr_parquet_read_opts())
            ->mutate(exprs(
                as("unused_col", cr_mul(col("val"), lit_f64(99.0))),
                as("scaled", cr_add(col("val"), cr_add(lit_f64(2.0), lit_f64(3.0))))))
            ->arrange(keys(desc("id")))
            ->filter(cr_gt(col("id"), lit_i64(250)))
            ->select(cols("id", "scaled"))
            ->save();

    /* Inspect optimized plan structure */
    CrPlanNode *opt = cr_plan_optimize(df->plan);
    CR_CHECK(opt != NULL);
    /* Walk to SCAN_PARQUET and confirm projection + predicate pushdown */
    CrPlanNode *scan = opt;
    while (scan && scan->input) scan = scan->input;
    CR_CHECK(scan && scan->kind == CR_PLAN_SCAN_PARQUET);
    CR_CHECK(scan->pq_read_opts.n_proj_cols == 2u); /* id and val only! */
    CR_CHECK(scan->pq_read_opts.pushdown_pred != NULL);
    cr_plan_release(opt);

    CrTable *res = $(df)->$$;
    CR_CHECK(res != NULL && res->n_rows == 49u && res->n_cols == 2u);
    CR_CHECK(((const int64_t *)res->cols[0].data)[0] == 299);
    CR_CHECK(fabs(((const double *)res->cols[1].data)[0] - (299.0 * 1.5 + 5.0)) <
             1e-9);
    CR_CHECK(((const int64_t *)res->cols[0].data)[48] == 251);

    cr_table_release(res);
    cr_df_release(df);
    remove(pq_path);

    /* 2. SQLite SQL projection + predicate pushdown */
    char sq_path[512];
    make_tmp_path(sq_path, sizeof(sq_path), "crunch_opt_test.sqlite");
    remove(sq_path);
    CR_CHECK(cr_df_from_table(tbl)->write_sqlite(sq_path, "items", true) ==
             CR_OK);

    CrTable *sq_res = cr_df_read_sqlite(sq_path, "items")
                          ->filter(cr_and(cr_ge(col("id"), lit_i64(10)),
                                          cr_lt(col("id"), lit_i64(15))))
                          ->select(cols("id", "tag"))
                          ->$$;
    CR_CHECK(sq_res != NULL && sq_res->n_rows == 5u && sq_res->n_cols == 2u);
    CR_CHECK(((const int64_t *)sq_res->cols[0].data)[0] == 10);
    CR_CHECK(sv_eq(cr_column_get_sv(&sq_res->cols[1], 0), "even"));

    cr_table_release(sq_res);
    remove(sq_path);
    cr_table_release(tbl);
    printf("[test] Optimizer, constant fold, and Parquet/SQLite pushdowns PASSED.\n");
}

static void test_all_joins(void) {
    /* Left: orders(oid, uid, amt) */
    const int64_t oids[] = {101, 102, 103, 104};
    const int64_t ouids[] = {1, 2, 1, 99};
    const double oamts[] = {50.0, 75.0, 25.0, 100.0};
    CrTable *orders = cr_table_create(3u);
    CR_CHECK(cr_table_add_i64(orders, "oid", oids, 4u) == CR_OK);
    CR_CHECK(cr_table_add_i64(orders, "uid", ouids, 4u) == CR_OK);
    CR_CHECK(cr_table_add_f64(orders, "amt", oamts, 4u) == CR_OK);

    /* Right: users(id, name, amt) -> duplicate non-key 'amt' tests .y suffix */
    const int64_t uids[] = {1, 2, 3};
    const char *unames[] = {"Alice", "Bob", "Carol"};
    const double uamts[] = {1.0, 2.0, 3.0};
    CrTable *users = cr_table_create(3u);
    CR_CHECK(cr_table_add_i64(users, "id", uids, 3u) == CR_OK);
    CR_CHECK(cr_table_add_str(users, "name", unames, 3u) == CR_OK);
    CR_CHECK(cr_table_add_f64(users, "amt", uamts, 3u) == CR_OK);

    /* 1. inner_join with inline fluent right arg */
    CrTable *ij = cr_df_from_table(orders)
                      ->inner_join(cr_df_from_table(users),
                                   on_pair("uid", "id"))
                      ->arrange(keys(asc("oid")))
                      ->$$;
    CR_CHECK(ij != NULL && ij->n_rows == 3u && ij->n_cols == 5u);
    CR_CHECK(strcmp(ij->cols[4].name, "amt.y") == 0);
    CR_CHECK(((const int64_t *)ij->cols[0].data)[0] == 101);
    CR_CHECK(sv_eq(cr_column_get_sv(&ij->cols[3], 0), "Alice"));
    CR_CHECK(((const int64_t *)ij->cols[0].data)[2] == 103);
    CR_CHECK(sv_eq(cr_column_get_sv(&ij->cols[3], 2), "Alice"));
    cr_table_release(ij);

    /* 2. left_join */
    CrTable *lj = cr_df_from_table(orders)
                      ->left_join(cr_df_from_table(users),
                                  on_pair("uid", "id"))
                      ->arrange(keys(asc("oid")))
                      ->$$;
    CR_CHECK(lj != NULL && lj->n_rows == 4u);
    CR_CHECK(!cr_column_is_valid(&lj->cols[3], 3)); /* oid 104 unmatched -> NA */
    cr_table_release(lj);

    /* 3. right_join */
    CrTable *rj = cr_df_from_table(orders)
                      ->right_join(cr_df_from_table(users),
                                   on_pair("uid", "id"))
                      ->arrange(keys(asc("uid")))
                      ->$$;
    CR_CHECK(rj != NULL && rj->n_rows == 4u);
    /* uid 3 (Carol) has NA oid, uid=3, name="Carol" */
    CR_CHECK(((const int64_t *)rj->cols[1].data)[3] == 3);
    CR_CHECK(!cr_column_is_valid(&rj->cols[0], 3));
    CR_CHECK(sv_eq(cr_column_get_sv(&rj->cols[3], 3), "Carol"));
    cr_table_release(rj);

    /* 4. full_join */
    CrTable *fj = cr_df_from_table(orders)
                      ->full_join(cr_df_from_table(users),
                                  on_pair("uid", "id"))
                      ->$$;
    CR_CHECK(fj != NULL && fj->n_rows == 5u);
    cr_table_release(fj);

    /* 5. semi_join & anti_join */
    CrTable *sj = cr_df_from_table(orders)
                      ->semi_join(cr_df_from_table(users),
                                  on_pair("uid", "id"))
                      ->arrange(keys(asc("oid")))
                      ->$$;
    CR_CHECK(sj != NULL && sj->n_rows == 3u && sj->n_cols == 3u);
    cr_table_release(sj);

    CrTable *aj = cr_df_from_table(orders)
                      ->anti_join(cr_df_from_table(users),
                                  on_pair("uid", "id"))
                      ->$$;
    CR_CHECK(aj != NULL && aj->n_rows == 1u && aj->n_cols == 3u);
    CR_CHECK(((const int64_t *)aj->cols[0].data)[0] == 104);
    cr_table_release(aj);

    /* 6. Saved self-join test */
    CrDf *saved_u = cr_df_from_table(users)->save();
    CrTable *self_j = $(saved_u)->inner_join(saved_u, on("id"))->$$;
    CR_CHECK(self_j != NULL && self_j->n_rows == 3u);
    cr_table_release(self_j);
    cr_df_release(saved_u);

    cr_table_release(orders);
    cr_table_release(users);
    printf("[test] All 6 parallel partitioned hash joins PASSED.\n");
}

static void test_grouped_windows(void) {
    const char *regions[] = {"EU", "US", "EU", "EU", "US"};
    const double amounts[] = {10.0, 100.0, 20.0, 30.0, 200.0};

    CrTable *tbl = cr_table_create(2u);
    CR_CHECK(cr_table_add_str(tbl, "region", regions, 5u) == CR_OK);
    CR_CHECK(cr_table_add_f64(tbl, "amount", amounts, 5u) == CR_OK);

    CrTable *res =
        cr_df_from_table(tbl)
            ->group_by(cols("region"))
            ->mutate(exprs(
                as("rn", win_row_number()),
                as("grp_n", win_count()),
                as("grp_mean", win_mean(col("amount"))),
                as("diff", cr_sub(col("amount"), win_mean(col("amount")))),
                as("prev", win_lag(col("amount"), 1, lit_f64(0.0))),
                as("next", win_lead(col("amount"), 1, lit_f64(-1.0)))))
            ->$$;

    CR_CHECK(res != NULL && res->n_rows == 5u && res->n_cols == 8u);
    cr_table_print(res, 10u);

    const int64_t *rn = (const int64_t *)res->cols[2].data;
    const int64_t *gn = (const int64_t *)res->cols[3].data;
    const double *gm = (const double *)res->cols[4].data;
    const double *df = (const double *)res->cols[5].data;
    const double *pv = (const double *)res->cols[6].data;
    const double *nx = (const double *)res->cols[7].data;

    /* Row 0: EU 10 -> rn=1, n=3, mean=20, diff=-10, prev=0, next=20 */
    CR_CHECK(rn[0] == 1 && gn[0] == 3 && fabs(gm[0] - 20.0) < 1e-9);
    CR_CHECK(fabs(df[0] - (-10.0)) < 1e-9 && fabs(pv[0] - 0.0) < 1e-9 &&
             fabs(nx[0] - 20.0) < 1e-9);

    /* Row 1: US 100 -> rn=1, n=2, mean=150, diff=-50, prev=0, next=200 */
    CR_CHECK(rn[1] == 1 && gn[1] == 2 && fabs(gm[1] - 150.0) < 1e-9);
    CR_CHECK(fabs(df[1] - (-50.0)) < 1e-9 && fabs(pv[1] - 0.0) < 1e-9 &&
             fabs(nx[1] - 200.0) < 1e-9);

    /* Row 3: EU 30 -> rn=3, n=3, mean=20, diff=+10, prev=20, next=-1 */
    CR_CHECK(rn[3] == 3 && gn[3] == 3 && fabs(df[3] - 10.0) < 1e-9);
    CR_CHECK(fabs(pv[3] - 20.0) < 1e-9 && fabs(nx[3] - (-1.0)) < 1e-9);

    /* Row 4: US 200 -> rn=2, n=2, mean=150, diff=+50, prev=100, next=-1 */
    CR_CHECK(rn[4] == 2 && gn[4] == 2 && fabs(df[4] - 50.0) < 1e-9);
    CR_CHECK(fabs(pv[4] - 100.0) < 1e-9 && fabs(nx[4] - (-1.0)) < 1e-9);

    cr_table_release(res);
    cr_table_release(tbl);
    printf("[test] Grouped window mutate() PASSED.\n");
}

int main(void) {
    test_optimizer_and_pushdowns();
    test_all_joins();
    test_grouped_windows();
    printf("[test] All Phase 3 tests PASSED.\n");
    return 0;
}
