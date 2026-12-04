#define _POSIX_C_SOURCE 200809L
#include "crunch/crunch.h"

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

static CrTable *make_io_sample(void) {
    const int64_t ids[] = {10, 20, 30, 40, 50};
    const char *names[] = {"Alice", "Bob, Jr.", "Charlie \"X\"",
                           "Longer Name Exceeding Twelve Bytes", NULL};
    const double vals[] = {12.5, 99.75, -3.25, 0.0, 42.0};
    const uint8_t flags[] = {1, 0, 1, 1, 0};

    CrTable *t = cr_table_create(4u);
    CR_CHECK(cr_table_add_i64(t, "id", ids, 5u) == CR_OK);
    CR_CHECK(cr_table_add_str(t, "name", names, 5u) == CR_OK);
    CR_CHECK(cr_table_add_f64(t, "val", vals, 5u) == CR_OK);
    CR_CHECK(cr_table_add_bool(t, "flag", flags, 5u) == CR_OK);
    cr_column_set_null(&t->cols[2], 3u, true); /* NA in val[3] */
    return t;
}

static void test_csv_roundtrip(void) {
    char p1[512], p2[512];
    make_tmp_path(p1, sizeof(p1), "crunch_test1.csv");
    make_tmp_path(p2, sizeof(p2), "crunch_test2.csv");
    CrTable *src = make_io_sample();

    CR_CHECK(cr_df_from_table(src)->write_csv(p1, cr_csv_opts(.sep = ';')) ==
             CR_OK);

    CrTable *r1 = cr_df_read_csv(p1, cr_csv_opts(.sep = ';'))->$$;
    CR_CHECK(r1 != NULL && r1->n_rows == 5u && r1->n_cols == 4u);
    CR_CHECK(((const int64_t *)r1->cols[0].data)[2] == 30);
    CR_CHECK(sv_eq(cr_column_get_sv(&r1->cols[1], 1), "Bob, Jr."));
    CR_CHECK(sv_eq(cr_column_get_sv(&r1->cols[1], 2), "Charlie \"X\""));
    CR_CHECK(sv_eq(cr_column_get_sv(&r1->cols[1], 3),
                   "Longer Name Exceeding Twelve Bytes"));
    CR_CHECK(!cr_column_is_valid(&r1->cols[1], 4));
    CR_CHECK(!cr_column_is_valid(&r1->cols[2], 3));
    CR_CHECK(fabs(((const double *)r1->cols[2].data)[1] - 99.75) < 1e-9);
    CR_CHECK(((const uint8_t *)r1->cols[3].data)[0] == 1);
    CR_CHECK(((const uint8_t *)r1->cols[3].data)[1] == 0);

    /* Test no_header + skip_rows */
    CR_CHECK(cr_df_from_table(src)->write_csv(
                 p2, cr_csv_opts(.no_header = true)) == CR_OK);
    CrTable *r2 =
        cr_df_read_csv(p2, cr_csv_opts(.no_header = true, .skip_rows = 1u))
            ->$$;
    CR_CHECK(r2 != NULL && r2->n_rows == 4u);
    CR_CHECK(strcmp(r2->cols[0].name, "V1") == 0);
    CR_CHECK(((const int64_t *)r2->cols[0].data)[0] == 20);

    cr_table_release(r1);
    cr_table_release(r2);
    cr_table_release(src);
    remove(p1);
    remove(p2);
    printf("[test] CSV roundtrip PASSED.\n");
}

static void test_parquet_roundtrip(void) {
    char p[512];
    make_tmp_path(p, sizeof(p), "crunch_test.parquet");
    CrTable *src = make_io_sample();

    CrParquetCompression codecs[] = {
        CR_PARQUET_ZSTD, CR_PARQUET_GZIP, CR_PARQUET_UNCOMPRESSED};
    for (size_t ci = 0; ci < 3u; ci++) {
        CR_CHECK(cr_df_from_table(src)->write_parquet(
                     p, cr_parquet_write_opts(.compression = codecs[ci],
                                              .row_group_size = 2u)) == CR_OK);

        CrTable *back =
            cr_df_read_parquet(p, cr_parquet_read_opts())->$$;
        CR_CHECK(back != NULL && back->n_rows == 5u && back->n_cols == 4u);
        CR_CHECK(((const int64_t *)back->cols[0].data)[4] == 50);
        CR_CHECK(sv_eq(cr_column_get_sv(&back->cols[1], 3),
                       "Longer Name Exceeding Twelve Bytes"));
        CR_CHECK(!cr_column_is_valid(&back->cols[1], 4));
        CR_CHECK(!cr_column_is_valid(&back->cols[2], 3));
        CR_CHECK(fabs(((const double *)back->cols[2].data)[2] - (-3.25)) <
                 1e-9);
        CR_CHECK(((const uint8_t *)back->cols[3].data)[2] == 1);
        cr_table_release(back);
    }

    /* Projection pushdown */
    const char *proj[] = {"name", "id"};
    CrTable *pback =
        cr_df_read_parquet(
            p, cr_parquet_read_opts(.n_proj_cols = 2u, .proj_cols = proj))
            ->$$;
    CR_CHECK(pback != NULL && pback->n_cols == 2u && pback->n_rows == 5u);
    CR_CHECK(strcmp(pback->cols[0].name, "name") == 0);
    CR_CHECK(strcmp(pback->cols[1].name, "id") == 0);
    CR_CHECK(((const int64_t *)pback->cols[1].data)[1] == 20);
    cr_table_release(pback);

    cr_table_release(src);
    remove(p);
    printf("[test] Parquet roundtrip (ZSTD/GZIP/Uncompressed/Proj) PASSED.\n");
}

static void test_sqlite_roundtrip(void) {
    char db[512];
    make_tmp_path(db, sizeof(db), "crunch_test.sqlite");
    remove(db);
    CrTable *src = make_io_sample();

    CR_CHECK(cr_df_from_table(src)->write_sqlite(db, "items", true) == CR_OK);

    CrTable *full = cr_df_read_sqlite(db, "items")->$$;
    CR_CHECK(full != NULL && full->n_rows == 5u && full->n_cols == 4u);
    CR_CHECK(((const int64_t *)full->cols[0].data)[0] == 10);
    CR_CHECK(!cr_column_is_valid(&full->cols[1], 4));
    CR_CHECK(!cr_column_is_valid(&full->cols[2], 3));
    CR_CHECK(sv_eq(cr_column_get_sv(&full->cols[1], 3),
                   "Longer Name Exceeding Twelve Bytes"));
    cr_table_release(full);

    CrTable *qres =
        cr_df_read_sqlite(db, "SELECT id, val FROM items WHERE id >= 30")->$$;
    CR_CHECK(qres != NULL && qres->n_rows == 3u && qres->n_cols == 2u);
    CR_CHECK(((const int64_t *)qres->cols[0].data)[0] == 30);
    cr_table_release(qres);

    cr_table_release(src);
    remove(db);
    printf("[test] SQLite roundtrip PASSED.\n");
}

static void test_postgres_copy_binary(void) {
    CrTable *src = make_io_sample();
    CrError err;
    cr_error_clear(&err);

    uint8_t *buf = NULL;
    size_t len = 0;
    CR_CHECK(cr_pg_copy_bin_encode(src, &buf, &len, &err) == CR_OK);
    CR_CHECK(len > 19u && memcmp(buf, "PGCOPY\n\377\r\n\0", 11u) == 0);

    const char *cnames[] = {"id", "name", "val", "flag"};
    const CrDType ctypes[] = {CR_TYPE_I64, CR_TYPE_STR, CR_TYPE_F64,
                              CR_TYPE_BOOL};
    CrTable *dec =
        cr_pg_copy_bin_decode(buf, len, 4u, cnames, ctypes, &err);
    CR_CHECK(dec != NULL && dec->n_rows == 5u && dec->n_cols == 4u);
    CR_CHECK(((const int64_t *)dec->cols[0].data)[2] == 30);
    CR_CHECK(sv_eq(cr_column_get_sv(&dec->cols[1], 3),
                   "Longer Name Exceeding Twelve Bytes"));
    CR_CHECK(!cr_column_is_valid(&dec->cols[1], 4));
    CR_CHECK(!cr_column_is_valid(&dec->cols[2], 3));
    CR_CHECK(fabs(((const double *)dec->cols[2].data)[1] - 99.75) < 1e-9);
    CR_CHECK(((const uint8_t *)dec->cols[3].data)[0] == 1);

    free(buf);
    cr_table_release(dec);
    cr_table_release(src);
    printf("[test] PostgreSQL PGCOPY binary encode/decode PASSED.\n");
}

static void test_xlsx_and_cross_pipeline(void) {
    char xp[512], pp[512];
    make_tmp_path(xp, sizeof(xp), "crunch_test.xlsx");
    make_tmp_path(pp, sizeof(pp), "crunch_pipe.parquet");
    remove(xp);
    remove(pp);

    CrTable *src = make_io_sample();
    CR_CHECK(cr_df_from_table(src)->write_xlsx(xp, "Sales2026") == CR_OK);

    CrTable *back = cr_df_read_xlsx(xp, "Sales2026", false)->$$;
    CR_CHECK(back != NULL && back->n_rows == 5u && back->n_cols == 4u);
    CR_CHECK(((const int64_t *)back->cols[0].data)[0] == 10);
    CR_CHECK(sv_eq(cr_column_get_sv(&back->cols[1], 2), "Charlie \"X\""));
    CR_CHECK(sv_eq(cr_column_get_sv(&back->cols[1], 3),
                   "Longer Name Exceeding Twelve Bytes"));
    CR_CHECK(!cr_column_is_valid(&back->cols[1], 4));
    CR_CHECK(!cr_column_is_valid(&back->cols[2], 3));
    CR_CHECK(fabs(((const double *)back->cols[2].data)[1] - 99.75) < 1e-9);
    CR_CHECK(((const uint8_t *)back->cols[3].data)[2] == 1);
    cr_table_release(back);

    /* Non-existent sheet must error cleanly */
    CrTable *missing = cr_df_read_xlsx(xp, "WrongSheet", false)->$$;
    CR_CHECK(missing == NULL);
    CR_CHECK(cr_last_error()->code == CR_ERR_NOT_FOUND);

    /* Cross-format pipeline: xlsx -> filter -> mutate -> parquet -> read_parquet */
    CR_CHECK(cr_df_read_xlsx(xp, "Sales2026", false)
                 ->filter(cr_gt(col("id"), lit_i64(15)))
                 ->mutate(exprs(as("id2", cr_mul(col("id"), lit_i64(2)))))
                 ->select(cols("id2", "name"))
                 ->write_parquet(pp, cr_parquet_write_opts()) == CR_OK);

    CrTable *final = cr_df_read_parquet(pp, cr_parquet_read_opts())
                         ->arrange(keys(desc("id2")))
                         ->$$;
    CR_CHECK(final != NULL && final->n_rows == 4u);
    CR_CHECK(((const int64_t *)final->cols[0].data)[0] == 100);
    CR_CHECK(((const int64_t *)final->cols[0].data)[3] == 40);

    cr_table_release(final);
    cr_table_release(src);
    remove(xp);
    remove(pp);
    printf("[test] Excel .xlsx + cross-format pipeline PASSED.\n");
}

int main(void) {
    test_csv_roundtrip();
    test_parquet_roundtrip();
    test_sqlite_roundtrip();
    test_postgres_copy_binary();
    test_xlsx_and_cross_pipeline();
    printf("[test] All Phase 2 tests PASSED.\n");
    return 0;
}
