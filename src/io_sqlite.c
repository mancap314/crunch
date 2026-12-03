#define _POSIX_C_SOURCE 200809L
#include "crunch/io.h"

#include <ctype.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool starts_with_ci(const char *s, const char *prefix) {
    while (*s && isspace((unsigned char)*s)) s++;
    size_t n = strlen(prefix);
    for (size_t i = 0; i < n; i++) {
        if (tolower((unsigned char)s[i]) != tolower((unsigned char)prefix[i])) {
            return false;
        }
    }
    return s[n] == '\0' || isspace((unsigned char)s[n]);
}

static char *quote_ident(const char *name) {
    size_t len = strlen(name);
    char *out = (char *)malloc(len * 2u + 3u);
    if (!out) return NULL;
    size_t pos = 0;
    out[pos++] = '"';
    for (size_t i = 0; i < len; i++) {
        if (name[i] == '"') out[pos++] = '"';
        out[pos++] = name[i];
    }
    out[pos++] = '"';
    out[pos] = '\0';
    return out;
}

typedef struct SqlColBuf {
    char *name;
    CrDType dtype;
    bool type_locked;
    size_t len;
    size_t cap;
    void *data;
    uint64_t *validity;
    CrArena str_arena;
} SqlColBuf;

static bool sql_col_grow(SqlColBuf *cb, size_t min_cap) {
    size_t new_cap = cb->cap ? cb->cap * 2u : 256u;
    while (new_cap < min_cap) new_cap *= 2u;
    size_t esz = cr_dtype_size(cb->dtype);
    void *nd = cr_aligned_calloc(CR_SIMD_ALIGN, new_cap, esz);
    if (!nd) return false;
    if (cb->len > 0 && cb->data) {
        memcpy(nd, cb->data, cb->len * esz);
    }
    cr_aligned_free(cb->data);
    cb->data = nd;

    size_t old_words = (cb->cap + 63u) / 64u;
    size_t new_words = (new_cap + 63u) / 64u;
    if (new_words > old_words) {
        uint64_t *nv = (uint64_t *)cr_aligned_alloc(
            CR_SIMD_ALIGN, new_words * sizeof(uint64_t));
        if (!nv) return false;
        memset(nv, 0xFF, new_words * sizeof(uint64_t));
        if (cb->validity && old_words > 0) {
            memcpy(nv, cb->validity, old_words * sizeof(uint64_t));
        }
        cr_aligned_free(cb->validity);
        cb->validity = nv;
    }
    cb->cap = new_cap;
    return true;
}

static bool sql_col_widen_i64_to_f64(SqlColBuf *cb) {
    double *nd =
        (double *)cr_aligned_calloc(CR_SIMD_ALIGN, cb->cap, sizeof(double));
    if (!nd) return false;
    const int64_t *old = (const int64_t *)cb->data;
    for (size_t i = 0; i < cb->len; i++) {
        nd[i] = (double)old[i];
    }
    cr_aligned_free(cb->data);
    cb->data = nd;
    cb->dtype = CR_TYPE_F64;
    return true;
}

CrTable *cr_io_read_sqlite(const char *db_path, const char *query_or_table,
                           CrError *err) {
    if (!db_path || !query_or_table) {
        cr_error_set(err, CR_ERR_INVALID_ARG, "Invalid SQLite read arguments");
        return NULL;
    }

    sqlite3 *db = NULL;
    if (sqlite3_open_v2(db_path, &db, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK) {
        cr_error_set(err, CR_ERR_IO, "sqlite3_open '%s' failed: %s", db_path,
                     db ? sqlite3_errmsg(db) : "OOM");
        if (db) sqlite3_close(db);
        return NULL;
    }

    char *sql_buf = NULL;
    const char *sql = query_or_table;
    if (!starts_with_ci(query_or_table, "SELECT") &&
        !starts_with_ci(query_or_table, "WITH") &&
        !starts_with_ci(query_or_table, "PRAGMA")) {
        char *qname = quote_ident(query_or_table);
        if (!qname) {
            sqlite3_close(db);
            cr_error_set(err, CR_ERR_OOM, "Out of memory");
            return NULL;
        }
        size_t slen = strlen(qname) + 32u;
        sql_buf = (char *)malloc(slen);
        if (!sql_buf) {
            free(qname);
            sqlite3_close(db);
            cr_error_set(err, CR_ERR_OOM, "Out of memory");
            return NULL;
        }
        snprintf(sql_buf, slen, "SELECT * FROM %s", qname);
        free(qname);
        sql = sql_buf;
    }

    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) {
        cr_error_set(err, CR_ERR_IO, "sqlite3_prepare_v2 failed: %s",
                     sqlite3_errmsg(db));
        free(sql_buf);
        sqlite3_close(db);
        return NULL;
    }
    free(sql_buf);

    int n_cols_i = sqlite3_column_count(stmt);
    if (n_cols_i <= 0) {
        sqlite3_finalize(stmt);
        sqlite3_close(db);
        return cr_table_create(4u);
    }
    size_t n_cols = (size_t)n_cols_i;

    SqlColBuf *cols = (SqlColBuf *)calloc(n_cols, sizeof(SqlColBuf));
    if (!cols) {
        sqlite3_finalize(stmt);
        sqlite3_close(db);
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return NULL;
    }
    for (size_t c = 0; c < n_cols; c++) {
        const char *cn = sqlite3_column_name(stmt, (int)c);
        size_t clen = cn ? strlen(cn) : 0u;
        cols[c].name = (char *)malloc(clen + 1u);
        if (cols[c].name) {
            if (clen) memcpy(cols[c].name, cn, clen);
            cols[c].name[clen] = '\0';
        }
        cols[c].dtype = CR_TYPE_I64;
        cols[c].type_locked = false;
        cr_arena_init(&cols[c].str_arena, 65536u);
    }

    size_t n_rows = 0;
    int rc;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        for (size_t c = 0; c < n_cols; c++) {
            SqlColBuf *cb = &cols[c];
            int stype = sqlite3_column_type(stmt, (int)c);

            if (!cb->type_locked && stype != SQLITE_NULL) {
                if (stype == SQLITE_INTEGER) cb->dtype = CR_TYPE_I64;
                else if (stype == SQLITE_FLOAT) cb->dtype = CR_TYPE_F64;
                else cb->dtype = CR_TYPE_STR;
                cb->type_locked = true;
            } else if (cb->type_locked && cb->dtype == CR_TYPE_I64 &&
                       stype == SQLITE_FLOAT) {
                if (!sql_col_widen_i64_to_f64(cb)) {
                    rc = SQLITE_NOMEM;
                    break;
                }
            }

            if (n_rows >= cb->cap) {
                if (!sql_col_grow(cb, n_rows + 1u)) {
                    rc = SQLITE_NOMEM;
                    break;
                }
            }

            if (stype == SQLITE_NULL) {
                cb->validity[n_rows >> 6] &= ~(1ULL << (n_rows & 63u));
            } else if (cb->dtype == CR_TYPE_I64) {
                ((int64_t *)cb->data)[n_rows] = sqlite3_column_int64(stmt, (int)c);
            } else if (cb->dtype == CR_TYPE_F64) {
                ((double *)cb->data)[n_rows] = sqlite3_column_double(stmt, (int)c);
            } else {
                const char *txt =
                    (const char *)sqlite3_column_text(stmt, (int)c);
                int bytes = sqlite3_column_bytes(stmt, (int)c);
                if (!txt) {
                    cb->validity[n_rows >> 6] &= ~(1ULL << (n_rows & 63u));
                } else {
                    size_t sl = (size_t)bytes;
                    CrStringView *sv = &((CrStringView *)cb->data)[n_rows];
                    sv->len = (uint32_t)sl;
                    if (sl <= CR_STR_INLINE_MAX) {
                        memcpy(sv->prefix, txt, sl);
                    } else {
                        memcpy(sv->prefix, txt, 4u);
                        sv->data.ptr =
                            cr_arena_strdup(&cb->str_arena, txt, sl);
                    }
                }
            }
            cb->len = n_rows + 1u;
        }
        if (rc == SQLITE_NOMEM) break;
        n_rows++;
    }

    if (rc != SQLITE_DONE) {
        cr_error_set(err, CR_ERR_IO, "sqlite3_step failed: %s",
                     sqlite3_errmsg(db));
        for (size_t c = 0; c < n_cols; c++) {
            free(cols[c].name);
            cr_aligned_free(cols[c].data);
            cr_aligned_free(cols[c].validity);
            cr_arena_destroy(&cols[c].str_arena);
        }
        free(cols);
        sqlite3_finalize(stmt);
        sqlite3_close(db);
        return NULL;
    }

    sqlite3_finalize(stmt);
    sqlite3_close(db);

    CrTable *tbl = cr_table_create(n_cols);
    if (!tbl) {
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        for (size_t c = 0; c < n_cols; c++) {
            free(cols[c].name);
            cr_aligned_free(cols[c].data);
            cr_aligned_free(cols[c].validity);
            cr_arena_destroy(&cols[c].str_arena);
        }
        free(cols);
        return NULL;
    }

    for (size_t c = 0; c < n_cols; c++) {
        SqlColBuf *cb = &cols[c];
        CrColumn col;
        if (cr_column_init(&col, cb->name, cb->dtype, n_rows) != CR_OK) {
            cr_table_release(tbl);
            for (size_t j = c; j < n_cols; j++) {
                free(cols[j].name);
                cr_aligned_free(cols[j].data);
                cr_aligned_free(cols[j].validity);
                cr_arena_destroy(&cols[j].str_arena);
            }
            free(cols);
            cr_error_set(err, CR_ERR_OOM, "Out of memory");
            return NULL;
        }
        col.len = n_rows;
        if (n_rows > 0) {
            if (cb->dtype == CR_TYPE_STR) {
                CrStringView *dst_svs = (CrStringView *)col.data;
                const CrStringView *src_svs = (const CrStringView *)cb->data;
                for (size_t r = 0; r < n_rows; r++) {
                    if ((cb->validity[r >> 6] & (1ULL << (r & 63u))) == 0) {
                        cr_column_set_null(&col, r, true);
                        continue;
                    }
                    if (src_svs[r].len <= CR_STR_INLINE_MAX) {
                        dst_svs[r] = src_svs[r];
                    } else {
                        dst_svs[r].len = src_svs[r].len;
                        memcpy(dst_svs[r].prefix, src_svs[r].prefix, 4u);
                        dst_svs[r].data.ptr = cr_arena_strdup(
                            &col.storage->str_arena, src_svs[r].data.ptr,
                            src_svs[r].len);
                    }
                }
            } else {
                memcpy(col.data, cb->data, n_rows * cr_dtype_size(cb->dtype));
                for (size_t r = 0; r < n_rows; r++) {
                    if ((cb->validity[r >> 6] & (1ULL << (r & 63u))) == 0) {
                        cr_column_set_null(&col, r, true);
                    }
                }
            }
        }
        cr_table_add_column_move(tbl, &col);
        free(cb->name);
        cr_aligned_free(cb->data);
        cr_aligned_free(cb->validity);
        cr_arena_destroy(&cb->str_arena);
    }
    free(cols);
    return tbl;
}

CrStatus cr_io_write_sqlite(const CrTable *tbl, const char *db_path,
                            const char *table_name, bool replace, CrError *err) {
    if (!tbl || !db_path || !table_name) {
        cr_error_set(err, CR_ERR_INVALID_ARG, "Invalid SQLite write arguments");
        return CR_ERR_INVALID_ARG;
    }

    sqlite3 *db = NULL;
    if (sqlite3_open(db_path, &db) != SQLITE_OK) {
        cr_error_set(err, CR_ERR_IO, "sqlite3_open '%s' failed: %s", db_path,
                     db ? sqlite3_errmsg(db) : "OOM");
        if (db) sqlite3_close(db);
        return CR_ERR_IO;
    }

    sqlite3_exec(db, "PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL;",
                 NULL, NULL, NULL);

    char *qtbl = quote_ident(table_name);
    if (!qtbl) {
        sqlite3_close(db);
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return CR_ERR_OOM;
    }

    if (replace) {
        size_t dl = strlen(qtbl) + 32u;
        char *drop_sql = (char *)malloc(dl);
        snprintf(drop_sql, dl, "DROP TABLE IF EXISTS %s;", qtbl);
        sqlite3_exec(db, drop_sql, NULL, NULL, NULL);
        free(drop_sql);
    }

    /* Build CREATE TABLE & INSERT INTO SQL */
    size_t cap = 512u + tbl->n_cols * 64u;
    char *create_sql = (char *)malloc(cap);
    char *insert_sql = (char *)malloc(cap);
    if (!create_sql || !insert_sql) {
        free(create_sql);
        free(insert_sql);
        free(qtbl);
        sqlite3_close(db);
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return CR_ERR_OOM;
    }

    size_t cp = (size_t)snprintf(create_sql, cap, "CREATE TABLE IF NOT EXISTS %s (",
                                 qtbl);
    size_t ip = (size_t)snprintf(insert_sql, cap, "INSERT INTO %s VALUES (",
                                 qtbl);

    for (size_t c = 0; c < tbl->n_cols; c++) {
        char *qc = quote_ident(tbl->cols[c].name);
        const char *sql_type = "TEXT";
        switch (tbl->cols[c].dtype) {
            case CR_TYPE_I32:
            case CR_TYPE_I64:
            case CR_TYPE_BOOL:
            case CR_TYPE_DATE32:
            case CR_TYPE_TIMESTAMP_US:
                sql_type = "INTEGER";
                break;
            case CR_TYPE_F64:
                sql_type = "REAL";
                break;
            default:
                sql_type = "TEXT";
                break;
        }
        cp += (size_t)snprintf(create_sql + cp, cap - cp, "%s%s %s",
                               c > 0 ? ", " : "", qc, sql_type);
        ip += (size_t)snprintf(insert_sql + ip, cap - ip, "%s?",
                               c > 0 ? ", " : "");
        free(qc);
    }
    snprintf(create_sql + cp, cap - cp, ");");
    snprintf(insert_sql + ip, cap - ip, ");");

    char *sq_err = NULL;
    if (sqlite3_exec(db, create_sql, NULL, NULL, &sq_err) != SQLITE_OK) {
        cr_error_set(err, CR_ERR_IO, "CREATE TABLE failed: %s",
                     sq_err ? sq_err : "");
        sqlite3_free(sq_err);
        free(create_sql);
        free(insert_sql);
        free(qtbl);
        sqlite3_close(db);
        return CR_ERR_IO;
    }
    free(create_sql);
    free(qtbl);

    sqlite3_exec(db, "BEGIN IMMEDIATE;", NULL, NULL, NULL);
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, insert_sql, -1, &stmt, NULL) != SQLITE_OK) {
        cr_error_set(err, CR_ERR_IO, "INSERT prepare failed: %s",
                     sqlite3_errmsg(db));
        free(insert_sql);
        sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
        sqlite3_close(db);
        return CR_ERR_IO;
    }
    free(insert_sql);

    for (size_t r = 0; r < tbl->n_rows; r++) {
        for (size_t c = 0; c < tbl->n_cols; c++) {
            const CrColumn *col = &tbl->cols[c];
            int idx = (int)(c + 1u);
            if (!cr_column_is_valid(col, r)) {
                sqlite3_bind_null(stmt, idx);
                continue;
            }
            switch (col->dtype) {
                case CR_TYPE_I64:
                case CR_TYPE_TIMESTAMP_US:
                    sqlite3_bind_int64(stmt, idx,
                                       ((const int64_t *)col->data)[r]);
                    break;
                case CR_TYPE_I32:
                case CR_TYPE_DATE32:
                    sqlite3_bind_int(stmt, idx,
                                     ((const int32_t *)col->data)[r]);
                    break;
                case CR_TYPE_BOOL:
                    sqlite3_bind_int(
                        stmt, idx,
                        ((const uint8_t *)col->data)[r] ? 1 : 0);
                    break;
                case CR_TYPE_F64:
                    sqlite3_bind_double(stmt, idx,
                                        ((const double *)col->data)[r]);
                    break;
                case CR_TYPE_STR: {
                    const CrStringView *sv =
                        &((const CrStringView *)col->data)[r];
                    sqlite3_bind_text(stmt, idx, cr_sv_ptr(sv), (int)sv->len,
                                      SQLITE_STATIC);
                    break;
                }
                case CR_TYPE_DICT: {
                    int32_t code = ((const int32_t *)col->data)[r];
                    const CrStringView *sv =
                        &((const CrStringView *)col->storage->dict_values->data)
                            [code];
                    sqlite3_bind_text(stmt, idx, cr_sv_ptr(sv), (int)sv->len,
                                      SQLITE_STATIC);
                    break;
                }
            }
        }
        if (sqlite3_step(stmt) != SQLITE_DONE) {
            cr_error_set(err, CR_ERR_IO, "INSERT step failed: %s",
                         sqlite3_errmsg(db));
            sqlite3_finalize(stmt);
            sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
            sqlite3_close(db);
            return CR_ERR_IO;
        }
        sqlite3_reset(stmt);
        sqlite3_clear_bindings(stmt);
    }

    sqlite3_finalize(stmt);
    if (sqlite3_exec(db, "COMMIT;", NULL, NULL, &sq_err) != SQLITE_OK) {
        cr_error_set(err, CR_ERR_IO, "COMMIT failed: %s",
                     sq_err ? sq_err : "");
        sqlite3_free(sq_err);
        sqlite3_close(db);
        return CR_ERR_IO;
    }
    sqlite3_close(db);
    return CR_OK;
}
