#define _POSIX_C_SOURCE 200809L
#include "crunch/crunch.h"

#include <math.h>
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

static bool sv_eq_cstr(CrStringView sv, const char *s) {
    size_t sl = strlen(s);
    return sv.len == sl && memcmp(cr_sv_ptr(&sv), s, sl) == 0;
}

static CrTable *make_sales_table(void) {
    const int64_t ids[] = {1, 2, 3, 4, 5, 6, 7};
    const char *regions[] = {"EU", "US", "EU", "APAC", "US", "EU", "APAC"};
    const char *cats[] = {"A", "B", "A", "A", "B", "B", "A"};
    const double amounts[] = {100.0, 250.0, 300.0, -50.0, 150.0, 200.0, 400.0};
    const double taxes[] = {10.0, 25.0, 30.0, 5.0, 15.0, 20.0, 40.0};

    CrTable *t = cr_table_create(5u);
    CR_CHECK(t != NULL);
    CR_CHECK(cr_table_add_i64(t, "id", ids, 7u) == CR_OK);
    CR_CHECK(cr_table_add_dict(t, "region", regions, 7u) == CR_OK);
    CR_CHECK(cr_table_add_str(t, "cat", cats, 7u) == CR_OK);
    CR_CHECK(cr_table_add_f64(t, "amount", amounts, 7u) == CR_OK);
    CR_CHECK(cr_table_add_f64(t, "tax", taxes, 7u) == CR_OK);
    return t;
}

static void test_zero_copy_and_single_verbs(void) {
    CrTable *src = make_sales_table();

    /* Zero-copy sharing across select / rename / relocate */
    CrTable *t1 = cr_df_from_table(src)
                      ->select(cols("id", "region", "amount", "tax"))
                      ->rename(renames(cr_rename_pair("amount", "gross")))
                      ->relocate(cols("gross"), cr_before("region"))
                      ->$$;
    CR_CHECK(t1 != NULL);
    CR_CHECK(t1->n_cols == 4u && t1->n_rows == 7u);
    CR_CHECK(strcmp(t1->cols[0].name, "id") == 0);
    CR_CHECK(strcmp(t1->cols[1].name, "gross") == 0);
    CR_CHECK(strcmp(t1->cols[2].name, "region") == 0);
    CR_CHECK(strcmp(t1->cols[3].name, "tax") == 0);
    /* Verify underlying storage was shared zero-copy! */
    CR_CHECK(t1->cols[0].data == src->cols[0].data);
    CR_CHECK(t1->cols[1].data == src->cols[3].data);
    cr_table_release(t1);

    /* select_match + transmute + dict filter + head/tail */
    CrTable *t2 =
        cr_df_from_table(src)
            ->filter(cr_eq(col("region"), lit_str("EU")))
            ->transmute(exprs(
                as("id", col("id")),
                as("net", cr_sub(col("amount"), col("tax"))),
                as("val_plus_10", cr_add(col("amount"), lit_f64(10.0)))))
            ->select_match(cr_starts_with("val_"))
            ->tail(2u)
            ->$$;
    CR_CHECK(t2 != NULL);
    CR_CHECK(t2->n_cols == 1u && t2->n_rows == 2u);
    CR_CHECK(strcmp(t2->cols[0].name, "val_plus_10") == 0);
    const double *vp = (const double *)t2->cols[0].data;
    CR_CHECK(fabs(vp[0] - 310.0) < 1e-9);
    CR_CHECK(fabs(vp[1] - 210.0) < 1e-9);
    cr_table_release(t2);

    /* distinct() on (region, cat) */
    CrTable *d = cr_df_from_table(src)->distinct(cols("region", "cat"))->$$;
    CR_CHECK(d != NULL);
    /* Pairs: (EU,A), (US,B), (APAC,A), (EU,B) => 4 distinct */
    CR_CHECK(d->n_rows == 4u);
    cr_table_release(d);

    cr_table_release(src);
}

static void test_arrange_radix_and_multikey(void) {
    CrTable *src = make_sales_table();

    /* Single-key numeric f64 descending (radix fast path) */
    CrTable *s1 = cr_df_from_table(src)->arrange(keys(desc("amount")))->$$;
    CR_CHECK(s1 != NULL && s1->n_rows == 7u);
    const double *amts = (const double *)s1->cols[3].data;
    CR_CHECK(fabs(amts[0] - 400.0) < 1e-9);
    CR_CHECK(fabs(amts[1] - 300.0) < 1e-9);
    CR_CHECK(fabs(amts[6] - (-50.0)) < 1e-9);
    cr_table_release(s1);

    /* Multi-key: asc(region), desc(amount) */
    CrTable *s2 = cr_df_from_table(src)
                      ->arrange(keys(asc("region"), desc("amount")))
                      ->$$;
    CR_CHECK(s2 != NULL && s2->n_rows == 7u);
    const int64_t *ids = (const int64_t *)s2->cols[0].data;
    /* APAC: 7 (400), 4 (-50); EU: 3 (300), 6 (200), 1 (100); US: 2 (250), 5 (150) */
    CR_CHECK(ids[0] == 7 && ids[1] == 4);
    CR_CHECK(ids[2] == 3 && ids[3] == 6 && ids[4] == 1);
    CR_CHECK(ids[5] == 2 && ids[6] == 5);
    cr_table_release(s2);

    /* Large parallel radix sort check (200k rows) */
    const size_t N = 200000u;
    double *vals = (double *)cr_aligned_alloc(64u, N * sizeof(double));
    CR_CHECK(vals != NULL);
    for (size_t i = 0; i < N; i++) {
        vals[i] = (double)(((int64_t)(i * 7919u) % 100000) - 50000) * 0.25;
    }
    CrTable *big = cr_table_create(1u);
    CR_CHECK(cr_table_add_f64(big, "x", vals, N) == CR_OK);
    cr_aligned_free(vals);

    CrTable *sorted = cr_df_from_table(big)->arrange(keys(asc("x")))->$$;
    CR_CHECK(sorted != NULL && sorted->n_rows == N);
    const double *sx = (const double *)sorted->cols[0].data;
    for (size_t i = 1; i < N; i++) {
        CR_CHECK(sx[i - 1] <= sx[i]);
    }
    cr_table_release(sorted);
    cr_table_release(big);
    cr_table_release(src);
}

static void test_group_by_and_summarise(void) {
    CrTable *src = make_sales_table();

    CrTable *summary =
        cr_df_from_table(src)
            ->group_by(cols("region"))
            ->summarise(aggs(
                agg_count("n"), agg_sum("amount", "total"),
                agg_mean("amount", "avg"), agg_min("amount", "min_a"),
                agg_max("amount", "max_a"), agg_sd("amount", "sd_a"),
                agg_median("amount", "med_a"),
                agg_n_distinct("cat", "n_cats")))
            ->arrange(keys(asc("region")))
            ->$$;

    CR_CHECK(summary != NULL);
    CR_CHECK(summary->n_rows == 3u);
    cr_table_print(summary, 10u);

    /* Rows sorted by region: APAC, EU, US */
    const int64_t *ns = (const int64_t *)summary->cols[1].data;
    const double *totals = (const double *)summary->cols[2].data;
    const double *avgs = (const double *)summary->cols[3].data;
    const double *meds = (const double *)summary->cols[7].data;
    const int64_t *ncats = (const int64_t *)summary->cols[8].data;

    /* APAC: -50, 400 -> n=2, sum=350, avg=175, med=175, n_cats=1 */
    CR_CHECK(sv_eq_cstr(cr_column_get_sv(&summary->cols[0], 0), "APAC"));
    CR_CHECK(ns[0] == 2 && fabs(totals[0] - 350.0) < 1e-9);
    CR_CHECK(fabs(avgs[0] - 175.0) < 1e-9 && fabs(meds[0] - 175.0) < 1e-9);
    CR_CHECK(ncats[0] == 1);

    /* EU: 100, 300, 200 -> n=3, sum=600, avg=200, med=200, n_cats=2 */
    CR_CHECK(sv_eq_cstr(cr_column_get_sv(&summary->cols[0], 1), "EU"));
    CR_CHECK(ns[1] == 3 && fabs(totals[1] - 600.0) < 1e-9);
    CR_CHECK(fabs(avgs[1] - 200.0) < 1e-9 && fabs(meds[1] - 200.0) < 1e-9);
    CR_CHECK(ncats[1] == 2);

    /* US: 250, 150 -> n=2, sum=400, avg=200, med=200, n_cats=1 */
    CR_CHECK(sv_eq_cstr(cr_column_get_sv(&summary->cols[0], 2), "US"));
    CR_CHECK(ns[2] == 2 && fabs(totals[2] - 400.0) < 1e-9);
    CR_CHECK(ncats[2] == 1);

    cr_table_release(summary);

    /* Ungrouped summarise after ungroup() */
    CrTable *global = cr_df_from_table(src)
                          ->group_by(cols("region"))
                          ->ungroup()
                          ->summarise(aggs(agg_count("n"),
                                           agg_sum("amount", "grand_total")))
                          ->$$;
    CR_CHECK(global != NULL && global->n_rows == 1u);
    CR_CHECK(((const int64_t *)global->cols[0].data)[0] == 7);
    CR_CHECK(fabs(((const double *)global->cols[1].data)[0] - 1350.0) < 1e-9);
    cr_table_release(global);

    cr_table_release(src);
}

static void test_pivots(void) {
    const char *stores[] = {"S1", "S2"};
    const double q1[] = {10.0, 40.0};
    const double q2[] = {20.0, 50.0};
    const double q3[] = {30.0, 60.0};

    CrTable *wide = cr_table_create(4u);
    CR_CHECK(cr_table_add_str(wide, "store", stores, 2u) == CR_OK);
    CR_CHECK(cr_table_add_f64(wide, "Q1", q1, 2u) == CR_OK);
    CR_CHECK(cr_table_add_f64(wide, "Q2", q2, 2u) == CR_OK);
    CR_CHECK(cr_table_add_f64(wide, "Q3", q3, 2u) == CR_OK);

    /* pivot_longer -> 6 rows */
    CrDf *longer_df = cr_df_from_table(wide)
                          ->pivot_longer(cols("Q1", "Q2", "Q3"), "quarter",
                                         "revenue")
                          ->save();
    CrTable *longer = $(longer_df)->$$;
    CR_CHECK(longer != NULL && longer->n_rows == 6u && longer->n_cols == 3u);
    CR_CHECK(sv_eq_cstr(cr_column_get_sv(&longer->cols[0], 0), "S1"));
    CR_CHECK(sv_eq_cstr(cr_column_get_sv(&longer->cols[1], 0), "Q1"));
    CR_CHECK(fabs(((const double *)longer->cols[2].data)[0] - 10.0) < 1e-9);
    CR_CHECK(sv_eq_cstr(cr_column_get_sv(&longer->cols[0], 5), "S2"));
    CR_CHECK(sv_eq_cstr(cr_column_get_sv(&longer->cols[1], 5), "Q3"));
    CR_CHECK(fabs(((const double *)longer->cols[2].data)[5] - 60.0) < 1e-9);
    cr_table_release(longer);

    /* Round-trip pivot_wider back to wide format */
    CrTable *roundtrip =
        $(longer_df)
            ->pivot_wider("quarter", "revenue",
                          cr_pivot_wider_opts(.has_fill = true,
                                              .fill_f64 = 0.0))
            ->arrange(keys(asc("store")))
            ->$$;
    CR_CHECK(roundtrip != NULL);
    CR_CHECK(roundtrip->n_rows == 2u && roundtrip->n_cols == 4u);
    CR_CHECK(fabs(((const double *)roundtrip->cols[1].data)[0] - 10.0) < 1e-9);
    CR_CHECK(fabs(((const double *)roundtrip->cols[3].data)[1] - 60.0) < 1e-9);

    cr_table_release(roundtrip);
    cr_df_release(longer_df);
    cr_table_release(wide);

    /* pivot_wider with missing combinations + values_fn sum */
    const char *id[] = {"A", "A", "B"};
    const char *k[] = {"x", "x", "y"};
    const double v[] = {5.0, 7.0, 9.0};
    CrTable *dup = cr_table_create(3u);
    CR_CHECK(cr_table_add_str(dup, "id", id, 3u) == CR_OK);
    CR_CHECK(cr_table_add_str(dup, "k", k, 3u) == CR_OK);
    CR_CHECK(cr_table_add_f64(dup, "v", v, 3u) == CR_OK);

    CrTable *pw = cr_df_from_table(dup)
                      ->pivot_wider("k", "v",
                                    cr_pivot_wider_opts(
                                        .has_fill = true, .fill_f64 = -1.0,
                                        .has_values_fn = true,
                                        .values_fn = CR_AGG_SUM))
                      ->$$;
    CR_CHECK(pw != NULL && pw->n_rows == 2u && pw->n_cols == 3u);
    /* A: x=12, y=-1; B: x=-1, y=9 */
    CR_CHECK(fabs(((const double *)pw->cols[1].data)[0] - 12.0) < 1e-9);
    CR_CHECK(fabs(((const double *)pw->cols[2].data)[0] - (-1.0)) < 1e-9);
    CR_CHECK(fabs(((const double *)pw->cols[1].data)[1] - (-1.0)) < 1e-9);
    CR_CHECK(fabs(((const double *)pw->cols[2].data)[1] - 9.0) < 1e-9);
    cr_table_release(pw);
    cr_table_release(dup);
}

static void test_na_handling(void) {
    /* 1. Table with F64, I64, I32, BOOL, STR (short + long), and DICT nulls. */
    const int64_t ids[] = {1, 2, 3, 4, 5};
    const double vals[] = {10.0, 0.0, 30.0, 0.0, 50.0};
    const int64_t counts[] = {100, 0, 300, 400, 0};
    const int32_t codes[] = {7, 0, 9, 10, 11};
    const uint8_t flags[] = {1u, 0u, 0u, 1u, 0u};
    const char *tags[] = {"ok", NULL, "long_tag_over_12_bytes", NULL, "end"};
    const char *dicts[] = {"EU", NULL, "US", "EU", NULL};

    CrTable *tbl = cr_table_create(7u);
    CR_CHECK(tbl != NULL);
    CR_CHECK(cr_table_add_i64(tbl, "id", ids, 5u) == CR_OK);
    CR_CHECK(cr_table_add_f64(tbl, "val", vals, 5u) == CR_OK);
    CR_CHECK(cr_table_add_i64(tbl, "cnt", counts, 5u) == CR_OK);
    CR_CHECK(cr_table_add_i32(tbl, "code", codes, 5u) == CR_OK);
    CR_CHECK(cr_table_add_bool(tbl, "flag", flags, 5u) == CR_OK);
    CR_CHECK(cr_table_add_str(tbl, "tag", tags, 5u) == CR_OK);
    CR_CHECK(cr_table_add_dict(tbl, "dict", dicts, 5u) == CR_OK);

    cr_column_set_null(&tbl->cols[1], 1u, true);
    cr_column_set_null(&tbl->cols[1], 3u, true);
    cr_column_set_null(&tbl->cols[2], 1u, true);
    cr_column_set_null(&tbl->cols[2], 4u, true);
    cr_column_set_null(&tbl->cols[3], 1u, true);
    cr_column_set_null(&tbl->cols[4], 2u, true);
    cr_column_set_null(&tbl->cols[5], 1u, true);
    cr_column_set_null(&tbl->cols[5], 3u, true);
    cr_column_set_null(&tbl->cols[6], 1u, true);
    cr_column_set_null(&tbl->cols[6], 4u, true);

    /* 2. is_na / not(is_na) in filter + mutate, including non-nullable "id". */
    CrTable *na_rows =
        cr_df_from_table(tbl)->filter(is_na(col("val")))->$$;
    CR_CHECK(na_rows != NULL && na_rows->n_rows == 2u);
    CR_CHECK(((const int64_t *)na_rows->cols[0].data)[0] == 2);
    CR_CHECK(((const int64_t *)na_rows->cols[0].data)[1] == 4);
    cr_table_release(na_rows);

    CrTable *non_na_rows =
        cr_df_from_table(tbl)->filter(cr_not(is_na(col("val"))))->$$;
    CR_CHECK(non_na_rows != NULL && non_na_rows->n_rows == 3u);
    CR_CHECK(((const int64_t *)non_na_rows->cols[0].data)[0] == 1);
    CR_CHECK(((const int64_t *)non_na_rows->cols[0].data)[1] == 3);
    CR_CHECK(((const int64_t *)non_na_rows->cols[0].data)[2] == 5);
    cr_table_release(non_na_rows);

    CrTable *no_na_id =
        cr_df_from_table(tbl)->filter(is_na(col("id")))->$$;
    CR_CHECK(no_na_id != NULL && no_na_id->n_rows == 0u);
    cr_table_release(no_na_id);

    CrTable *all_id =
        cr_df_from_table(tbl)->filter(cr_not(is_na(col("id"))))->$$;
    CR_CHECK(all_id != NULL && all_id->n_rows == 5u);
    cr_table_release(all_id);

    /* 3. is_na and coalesce inside mutate across F64, I32, BOOL, STR, DICT. */
    CrTable *mut =
        cr_df_from_table(tbl)
            ->mutate(exprs(
                as("val_is_na", is_na(col("val"))),
                as("id_is_na", is_na(col("id"))),
                as("val_expr",
                   coalesce(col("val"), cr_mul(col("id"), lit_f64(10.0)))),
                as("code_fill", coalesce(col("code"), lit_i64(-1))),
                as("flag_fill", coalesce(col("flag"), lit_bool(true))),
                as("tag_short", coalesce(col("tag"), lit_str("N/A"))),
                as("tag_long",
                   coalesce(col("tag"), lit_str("fallback_over_twelve_bytes"))),
                as("dict_str", coalesce(col("dict"), lit_str("OTHER")))))
            ->$$;
    CR_CHECK(mut != NULL && mut->n_rows == 5u);
    const CrColumn *c_val_na = &mut->cols[cr_table_find_col(mut, "val_is_na")];
    const CrColumn *c_id_na = &mut->cols[cr_table_find_col(mut, "id_is_na")];
    const CrColumn *c_val_ex = &mut->cols[cr_table_find_col(mut, "val_expr")];
    const CrColumn *c_code_f = &mut->cols[cr_table_find_col(mut, "code_fill")];
    const CrColumn *c_flag_f = &mut->cols[cr_table_find_col(mut, "flag_fill")];
    const CrColumn *c_tag_s = &mut->cols[cr_table_find_col(mut, "tag_short")];
    const CrColumn *c_tag_l = &mut->cols[cr_table_find_col(mut, "tag_long")];
    const CrColumn *c_dict_s = &mut->cols[cr_table_find_col(mut, "dict_str")];

    CR_CHECK(c_val_na->dtype == CR_TYPE_BOOL && c_val_na->validity == NULL);
    CR_CHECK(((const uint8_t *)c_val_na->data)[0] == 0u &&
             ((const uint8_t *)c_val_na->data)[1] == 1u &&
             ((const uint8_t *)c_val_na->data)[3] == 1u);
    CR_CHECK(((const uint8_t *)c_id_na->data)[0] == 0u &&
             ((const uint8_t *)c_id_na->data)[1] == 0u);
    CR_CHECK(fabs(((const double *)c_val_ex->data)[1] - 20.0) < 1e-9);
    CR_CHECK(fabs(((const double *)c_val_ex->data)[3] - 40.0) < 1e-9);
    CR_CHECK(c_code_f->dtype == CR_TYPE_I64);
    CR_CHECK(((const int64_t *)c_code_f->data)[0] == 7 &&
             ((const int64_t *)c_code_f->data)[1] == -1);
    CR_CHECK(c_flag_f->dtype == CR_TYPE_BOOL);
    CR_CHECK(((const uint8_t *)c_flag_f->data)[1] == 0u &&
             ((const uint8_t *)c_flag_f->data)[2] == 1u);
    CR_CHECK(sv_eq_cstr(cr_column_get_sv(c_tag_s, 1u), "N/A"));
    CR_CHECK(sv_eq_cstr(cr_column_get_sv(c_tag_s, 2u),
                        "long_tag_over_12_bytes"));
    CR_CHECK(sv_eq_cstr(cr_column_get_sv(c_tag_l, 1u),
                        "fallback_over_twelve_bytes"));
    CR_CHECK(sv_eq_cstr(cr_column_get_sv(c_dict_s, 0u), "EU"));
    CR_CHECK(sv_eq_cstr(cr_column_get_sv(c_dict_s, 1u), "OTHER"));
    CR_CHECK(sv_eq_cstr(cr_column_get_sv(c_dict_s, 4u), "OTHER"));
    cr_table_release(mut);

    /* 4. fill_na() replaces named columns in place and preserves column order. */
    CrTable *filled =
        cr_df_from_table(tbl)
            ->fill_na(exprs(
                as("id", lit_i64(-99)), /* zero-null fast path */
                as("val", lit_f64(-1.0)),
                as("cnt", lit_i64(0)),
                as("code", lit_i64(-5)),
                as("tag", lit_str("missing_tag_over_12b")),
                as("dict", lit_str("UNKNOWN"))))
            ->$$;
    CR_CHECK(filled != NULL && filled->n_rows == 5u && filled->n_cols == 7u);
    CR_CHECK(strcmp(filled->cols[0].name, "id") == 0);
    CR_CHECK(strcmp(filled->cols[1].name, "val") == 0);
    CR_CHECK(strcmp(filled->cols[3].name, "code") == 0);
    CR_CHECK(strcmp(filled->cols[5].name, "tag") == 0);
    CR_CHECK(strcmp(filled->cols[6].name, "dict") == 0);
    /* Zero-null "id" shares underlying buffer zero-copy. */
    CR_CHECK(filled->cols[0].data == tbl->cols[0].data);
    CR_CHECK(filled->cols[1].validity == NULL);
    CR_CHECK(fabs(((const double *)filled->cols[1].data)[1] - (-1.0)) < 1e-9);
    CR_CHECK(fabs(((const double *)filled->cols[1].data)[3] - (-1.0)) < 1e-9);
    CR_CHECK(((const int64_t *)filled->cols[2].data)[1] == 0);
    CR_CHECK(((const int64_t *)filled->cols[2].data)[4] == 0);
    CR_CHECK(filled->cols[3].dtype == CR_TYPE_I32 &&
             filled->cols[3].validity == NULL);
    CR_CHECK(((const int32_t *)filled->cols[3].data)[0] == 7 &&
             ((const int32_t *)filled->cols[3].data)[1] == -5);
    CR_CHECK(sv_eq_cstr(cr_column_get_sv(&filled->cols[5], 1u),
                        "missing_tag_over_12b"));
    CR_CHECK(sv_eq_cstr(cr_column_get_sv(&filled->cols[5], 2u),
                        "long_tag_over_12_bytes"));
    CR_CHECK(sv_eq_cstr(cr_column_get_sv(&filled->cols[6], 1u), "UNKNOWN"));
    CR_CHECK(sv_eq_cstr(cr_column_get_sv(&filled->cols[6], 4u), "UNKNOWN"));
    cr_table_release(filled);

    /* 5. drop_na(cols(...)) and drop_na(all_cols). */
    CrTable *d_val = cr_df_from_table(tbl)->drop_na(cols("val"))->$$;
    CR_CHECK(d_val != NULL && d_val->n_rows == 3u); /* ids 1, 3, 5 */
    CR_CHECK(((const int64_t *)d_val->cols[0].data)[0] == 1);
    CR_CHECK(((const int64_t *)d_val->cols[0].data)[1] == 3);
    CR_CHECK(((const int64_t *)d_val->cols[0].data)[2] == 5);
    /* Row id 5 still had NULL cnt, which was not in cols("val"). */
    CR_CHECK(!cr_column_is_valid(&d_val->cols[2], 2u));
    cr_table_release(d_val);

    CrTable *d_all = cr_df_from_table(tbl)->drop_na(all_cols)->$$;
    CR_CHECK(d_all != NULL && d_all->n_rows == 1u); /* only id 1 has no NAs */
    CR_CHECK(((const int64_t *)d_all->cols[0].data)[0] == 1);
    cr_table_release(d_all);

    CrTable *d_noop = cr_df_from_table(tbl)->drop_na(cols("id"))->$$;
    CR_CHECK(d_noop != NULL && d_noop->n_rows == 5u);
    CR_CHECK(d_noop->cols[0].data == tbl->cols[0].data);
    cr_table_release(d_noop);

    /* 6. Error propagation for missing column / incompatible fallback type. */
    CrDf *bad_col =
        cr_df_from_table(tbl)->fill_na(exprs(as("nope", lit_f64(0.0))))->save();
    CR_CHECK($(bad_col)->$$ == NULL);
    CR_CHECK($(bad_col)->err_code() == CR_ERR_NOT_FOUND);
    cr_df_release(bad_col);

    CrDf *bad_type = cr_df_from_table(tbl)
                         ->fill_na(exprs(as("val", lit_str("oops"))))
                         ->save();
    CR_CHECK($(bad_type)->$$ == NULL);
    CR_CHECK($(bad_type)->err_code() == CR_ERR_TYPE_MISMATCH);
    cr_df_release(bad_type);

    CrDf *bad_drop =
        cr_df_from_table(tbl)->drop_na(cols("missing_col"))->save();
    CR_CHECK($(bad_drop)->$$ == NULL);
    CR_CHECK($(bad_drop)->err_code() == CR_ERR_NOT_FOUND);
    cr_df_release(bad_drop);

    cr_table_release(tbl);

    /* 7. Multi-morsel (> 65536 rows) parallel drop_na + fill_na. */
    const size_t N = 70000u;
    double *big_x = (double *)malloc(N * sizeof(double));
    int64_t *big_k = (int64_t *)malloc(N * sizeof(int64_t));
    CR_CHECK(big_x != NULL && big_k != NULL);
    for (size_t i = 0; i < N; i++) {
        big_x[i] = (double)i;
        big_k[i] = (int64_t)i;
    }
    CrTable *big = cr_table_create(2u);
    CR_CHECK(big != NULL);
    CR_CHECK(cr_table_add_i64(big, "k", big_k, N) == CR_OK);
    CR_CHECK(cr_table_add_f64(big, "x", big_x, N) == CR_OK);
    free(big_x);
    free(big_k);

    size_t expected_dropped = 0;
    for (size_t i = 0; i < N; i += 100u) {
        cr_column_set_null(&big->cols[1], i, true);
        expected_dropped++;
    }

    CrTable *big_dropped = cr_df_from_table(big)->drop_na(all_cols)->$$;
    CR_CHECK(big_dropped != NULL &&
             big_dropped->n_rows == N - expected_dropped);
    for (size_t r = 0; r < big_dropped->n_rows; r++) {
        CR_CHECK(cr_column_is_valid(&big_dropped->cols[1], r));
    }
    cr_table_release(big_dropped);

    CrTable *big_filled =
        cr_df_from_table(big)->fill_na(exprs(as("x", lit_f64(-1.0))))->$$;
    CR_CHECK(big_filled != NULL && big_filled->n_rows == N);
    CR_CHECK(big_filled->cols[1].validity == NULL);
    const double *fx = (const double *)big_filled->cols[1].data;
    CR_CHECK(fabs(fx[0] - (-1.0)) < 1e-9);
    CR_CHECK(fabs(fx[1] - 1.0) < 1e-9);
    CR_CHECK(fabs(fx[65600] - (-1.0)) < 1e-9);
    CR_CHECK(fabs(fx[69999] - 69999.0) < 1e-9);
    cr_table_release(big_filled);
    cr_table_release(big);
}

int main(void) {
    test_zero_copy_and_single_verbs();
    test_arrange_radix_and_multikey();
    test_group_by_and_summarise();
    test_pivots();
    test_na_handling();
    printf("[test] All Phase 1 tests PASSED.\n");
    return 0;
}
