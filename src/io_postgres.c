#define _POSIX_C_SOURCE 200809L
#include "crunch/io.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef CR_HAVE_LIBPQ
#include <libpq-fe.h>
#endif

/*
 * PostgreSQL COPY BINARY format signature:
 *   "PGCOPY\n\377\r\n\0" (11 bytes) + uint32 flags (0) + uint32 ext_len (0)
 */
static const uint8_t PG_COPY_HDR[11] = {
    'P', 'G', 'C', 'O', 'P', 'Y', '\n', 0xFF, '\r', '\n', '\0'};

typedef struct ByteWriter {
    uint8_t *buf;
    size_t len;
    size_t cap;
} ByteWriter;

static bool bw_ensure(ByteWriter *bw, size_t extra) {
    if (bw->len + extra <= bw->cap) return true;
    size_t nc = bw->cap ? bw->cap * 2u : 4096u;
    while (nc < bw->len + extra) nc *= 2u;
    uint8_t *nb = (uint8_t *)realloc(bw->buf, nc);
    if (!nb) return false;
    bw->buf = nb;
    bw->cap = nc;
    return true;
}

static bool bw_write_bytes(ByteWriter *bw, const void *p, size_t n) {
    if (!bw_ensure(bw, n)) return false;
    memcpy(bw->buf + bw->len, p, n);
    bw->len += n;
    return true;
}

static bool bw_write_i16_be(ByteWriter *bw, int16_t v) {
    uint16_t u = (uint16_t)v;
    uint8_t b[2] = {(uint8_t)(u >> 8), (uint8_t)(u & 0xFFu)};
    return bw_write_bytes(bw, b, 2u);
}

static bool bw_write_i32_be(ByteWriter *bw, int32_t v) {
    uint32_t u = (uint32_t)v;
    uint8_t b[4] = {(uint8_t)(u >> 24), (uint8_t)((u >> 16) & 0xFFu),
                    (uint8_t)((u >> 8) & 0xFFu), (uint8_t)(u & 0xFFu)};
    return bw_write_bytes(bw, b, 4u);
}

static bool bw_write_i64_be(ByteWriter *bw, int64_t v) {
    uint64_t u = (uint64_t)v;
    uint8_t b[8];
    for (int i = 0; i < 8; i++) {
        b[i] = (uint8_t)((u >> ((7 - i) * 8)) & 0xFFu);
    }
    return bw_write_bytes(bw, b, 8u);
}

static int16_t read_i16_be(const uint8_t *p) {
    uint16_t u = ((uint16_t)p[0] << 8) | (uint16_t)p[1];
    return (int16_t)u;
}

static int32_t read_i32_be(const uint8_t *p) {
    uint32_t u = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
                 ((uint32_t)p[2] << 8) | (uint32_t)p[3];
    return (int32_t)u;
}

static int64_t read_i64_be(const uint8_t *p) {
    uint64_t u = 0;
    for (int i = 0; i < 8; i++) {
        u = (u << 8) | (uint64_t)p[i];
    }
    return (int64_t)u;
}

CrStatus cr_pg_copy_bin_encode(const CrTable *tbl, uint8_t **out_buf,
                               size_t *out_len, CrError *err) {
    if (!tbl || !out_buf || !out_len) {
        cr_error_set(err, CR_ERR_INVALID_ARG, "Invalid PG binary encode args");
        return CR_ERR_INVALID_ARG;
    }

    ByteWriter bw = {0};
    if (!bw_write_bytes(&bw, PG_COPY_HDR, sizeof(PG_COPY_HDR)) ||
        !bw_write_i32_be(&bw, 0) || !bw_write_i32_be(&bw, 0)) {
        free(bw.buf);
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return CR_ERR_OOM;
    }

    int16_t ncols = (int16_t)tbl->n_cols;
    for (size_t r = 0; r < tbl->n_rows; r++) {
        if (!bw_write_i16_be(&bw, ncols)) goto oom;
        for (size_t c = 0; c < tbl->n_cols; c++) {
            const CrColumn *col = &tbl->cols[c];
            if (!cr_column_is_valid(col, r)) {
                if (!bw_write_i32_be(&bw, -1)) goto oom;
                continue;
            }
            switch (col->dtype) {
                case CR_TYPE_I64:
                case CR_TYPE_TIMESTAMP_US:
                    if (!bw_write_i32_be(&bw, 8) ||
                        !bw_write_i64_be(&bw, ((const int64_t *)col->data)[r]))
                        goto oom;
                    break;
                case CR_TYPE_I32:
                case CR_TYPE_DATE32:
                    if (!bw_write_i32_be(&bw, 4) ||
                        !bw_write_i32_be(&bw, ((const int32_t *)col->data)[r]))
                        goto oom;
                    break;
                case CR_TYPE_F64: {
                    uint64_t bits;
                    memcpy(&bits, &((const double *)col->data)[r], 8u);
                    if (!bw_write_i32_be(&bw, 8) ||
                        !bw_write_i64_be(&bw, (int64_t)bits))
                        goto oom;
                    break;
                }
                case CR_TYPE_BOOL: {
                    uint8_t b = ((const uint8_t *)col->data)[r] ? 1u : 0u;
                    if (!bw_write_i32_be(&bw, 1) || !bw_write_bytes(&bw, &b, 1u))
                        goto oom;
                    break;
                }
                case CR_TYPE_STR:
                case CR_TYPE_DICT: {
                    CrStringView sv = cr_column_get_sv(col, r);
                    if (!bw_write_i32_be(&bw, (int32_t)sv.len) ||
                        !bw_write_bytes(&bw, cr_sv_ptr(&sv), sv.len))
                        goto oom;
                    break;
                }
            }
        }
    }

    if (!bw_write_i16_be(&bw, -1)) goto oom;
    *out_buf = bw.buf;
    *out_len = bw.len;
    return CR_OK;

oom:
    free(bw.buf);
    cr_error_set(err, CR_ERR_OOM, "Out of memory encoding PG binary COPY");
    return CR_ERR_OOM;
}

CrTable *cr_pg_copy_bin_decode(const uint8_t *buf, size_t len, size_t n_cols,
                               const char *const *col_names,
                               const CrDType *col_types, CrError *err) {
    if (!buf || len < 19u || !col_names || !col_types) {
        cr_error_set(err, CR_ERR_INVALID_ARG, "Invalid PG binary buffer");
        return NULL;
    }
    if (memcmp(buf, PG_COPY_HDR, sizeof(PG_COPY_HDR)) != 0) {
        cr_error_set(err, CR_ERR_IO, "Invalid PGCOPY binary header");
        return NULL;
    }
    size_t pos = 11u;
    (void)read_i32_be(buf + pos); /* flags */
    pos += 4u;
    int32_t ext_len = read_i32_be(buf + pos);
    pos += 4u;
    if (ext_len < 0 || pos + (size_t)ext_len > len) {
        cr_error_set(err, CR_ERR_IO, "Corrupt PGCOPY extension header");
        return NULL;
    }
    pos += (size_t)ext_len;

    /* Pass 1: count tuples */
    size_t scan = pos;
    size_t n_rows = 0;
    while (scan + 2u <= len) {
        int16_t nf = read_i16_be(buf + scan);
        scan += 2u;
        if (nf == -1) break;
        if ((size_t)nf != n_cols) {
            cr_error_set(err, CR_ERR_IO, "PGCOPY column count mismatch");
            return NULL;
        }
        for (size_t c = 0; c < n_cols; c++) {
            if (scan + 4u > len) {
                cr_error_set(err, CR_ERR_IO, "Truncated PGCOPY field length");
                return NULL;
            }
            int32_t fl = read_i32_be(buf + scan);
            scan += 4u;
            if (fl >= 0) {
                if (scan + (size_t)fl > len) {
                    cr_error_set(err, CR_ERR_IO, "Truncated PGCOPY field");
                    return NULL;
                }
                scan += (size_t)fl;
            }
        }
        n_rows++;
    }

    CrTable *tbl = cr_table_create(n_cols);
    if (!tbl) {
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return NULL;
    }
    for (size_t c = 0; c < n_cols; c++) {
        CrColumn col;
        if (cr_column_init(&col, col_names[c], col_types[c], n_rows) != CR_OK) {
            cr_table_release(tbl);
            cr_error_set(err, CR_ERR_OOM, "Out of memory");
            return NULL;
        }
        col.len = n_rows;
        cr_table_add_column_move(tbl, &col);
    }

    for (size_t r = 0; r < n_rows; r++) {
        pos += 2u; /* tuple nf */
        for (size_t c = 0; c < n_cols; c++) {
            int32_t fl = read_i32_be(buf + pos);
            pos += 4u;
            CrColumn *col = &tbl->cols[c];
            if (fl < 0) {
                cr_column_set_null(col, r, true);
                continue;
            }
            const uint8_t *fp = buf + pos;
            pos += (size_t)fl;

            switch (col->dtype) {
                case CR_TYPE_I64:
                case CR_TYPE_TIMESTAMP_US:
                    ((int64_t *)col->data)[r] = read_i64_be(fp);
                    break;
                case CR_TYPE_I32:
                case CR_TYPE_DATE32:
                    ((int32_t *)col->data)[r] = read_i32_be(fp);
                    break;
                case CR_TYPE_F64: {
                    uint64_t bits = (uint64_t)read_i64_be(fp);
                    memcpy(&((double *)col->data)[r], &bits, 8u);
                    break;
                }
                case CR_TYPE_BOOL:
                    ((uint8_t *)col->data)[r] = (fp[0] != 0) ? 1u : 0u;
                    break;
                case CR_TYPE_STR:
                case CR_TYPE_DICT: {
                    CrStringView *sv = &((CrStringView *)col->data)[r];
                    sv->len = (uint32_t)fl;
                    if ((size_t)fl <= CR_STR_INLINE_MAX) {
                        memcpy(sv->prefix, fp, (size_t)fl);
                    } else {
                        memcpy(sv->prefix, fp, 4u);
                        sv->data.ptr = cr_arena_strdup(
                            &col->storage->str_arena, (const char *)fp,
                            (size_t)fl);
                    }
                    break;
                }
            }
        }
    }
    return tbl;
}

CrTable *cr_io_read_postgres(const char *conninfo, const char *query_or_table,
                             CrError *err) {
#ifdef CR_HAVE_LIBPQ
    if (!conninfo || !query_or_table) {
        cr_error_set(err, CR_ERR_INVALID_ARG, "Invalid Postgres read args");
        return NULL;
    }
    PGconn *conn = PQconnectdb(conninfo);
    if (PQstatus(conn) != CONNECTION_OK) {
        cr_error_set(err, CR_ERR_IO, "Postgres connect failed: %s",
                     PQerrorMessage(conn));
        PQfinish(conn);
        return NULL;
    }

    char sql_hdr[4096];
    /* Probe schema with LIMIT 0 */
    snprintf(sql_hdr, sizeof(sql_hdr), "SELECT * FROM (%s) AS _cr_probe LIMIT 0",
             query_or_table);
    PGresult *probe = PQexec(conn, sql_hdr);
    if (PQresultStatus(probe) != PGRES_TUPLES_OK) {
        snprintf(sql_hdr, sizeof(sql_hdr), "SELECT * FROM %s LIMIT 0",
                 query_or_table);
        PQclear(probe);
        probe = PQexec(conn, sql_hdr);
    }
    if (PQresultStatus(probe) != PGRES_TUPLES_OK) {
        cr_error_set(err, CR_ERR_IO, "Postgres schema probe failed: %s",
                     PQerrorMessage(conn));
        PQclear(probe);
        PQfinish(conn);
        return NULL;
    }

    size_t n_cols = (size_t)PQnfields(probe);
    const char **names = (const char **)calloc(n_cols, sizeof(char *));
    CrDType *types = (CrDType *)calloc(n_cols, sizeof(CrDType));
    for (size_t c = 0; c < n_cols; c++) {
        names[c] = PQfname(probe, (int)c);
        Oid oid = PQftype(probe, (int)c);
        if (oid == 20 || oid == 21 || oid == 23) types[c] = CR_TYPE_I64;
        else if (oid == 700 || oid == 701) types[c] = CR_TYPE_F64;
        else if (oid == 16) types[c] = CR_TYPE_BOOL;
        else types[c] = CR_TYPE_STR;
    }

    snprintf(sql_hdr, sizeof(sql_hdr),
             "COPY (%s) TO STDOUT (FORMAT BINARY)", query_or_table);
    PGresult *copy_res = PQexec(conn, sql_hdr);
    if (PQresultStatus(copy_res) != PGRES_COPY_OUT) {
        cr_error_set(err, CR_ERR_IO, "Postgres COPY OUT failed: %s",
                     PQerrorMessage(conn));
        PQclear(copy_res);
        PQclear(probe);
        free((void *)names);
        free(types);
        PQfinish(conn);
        return NULL;
    }

    ByteWriter bw = {0};
    char *chunk = NULL;
    int rlen;
    while ((rlen = PQgetCopyData(conn, &chunk, 0)) > 0) {
        bw_write_bytes(&bw, chunk, (size_t)rlen);
        PQfreemem(chunk);
    }
    PQclear(copy_res);
    PQclear(PQgetResult(conn));

    CrTable *tbl =
        cr_pg_copy_bin_decode(bw.buf, bw.len, n_cols, names, types, err);
    free(bw.buf);
    PQclear(probe);
    free((void *)names);
    free(types);
    PQfinish(conn);
    return tbl;
#else
    (void)conninfo;
    (void)query_or_table;
    cr_error_set(err, CR_ERR_IO,
                 "libpq not found at build time; install libpq-dev and "
                 "reconfigure CMake to enable live PostgreSQL connections");
    return NULL;
#endif
}

CrStatus cr_io_write_postgres(const CrTable *tbl, const char *conninfo,
                              const char *table_name, bool truncate_first,
                              CrError *err) {
#ifdef CR_HAVE_LIBPQ
    if (!tbl || !conninfo || !table_name) {
        cr_error_set(err, CR_ERR_INVALID_ARG, "Invalid Postgres write args");
        return CR_ERR_INVALID_ARG;
    }
    uint8_t *buf = NULL;
    size_t len = 0;
    CrStatus st = cr_pg_copy_bin_encode(tbl, &buf, &len, err);
    if (st != CR_OK) return st;

    PGconn *conn = PQconnectdb(conninfo);
    if (PQstatus(conn) != CONNECTION_OK) {
        cr_error_set(err, CR_ERR_IO, "Postgres connect failed: %s",
                     PQerrorMessage(conn));
        free(buf);
        PQfinish(conn);
        return CR_ERR_IO;
    }
    if (truncate_first) {
        char trunc_sql[512];
        snprintf(trunc_sql, sizeof(trunc_sql), "TRUNCATE TABLE %s", table_name);
        PGresult *tr = PQexec(conn, trunc_sql);
        PQclear(tr);
    }

    char copy_sql[512];
    snprintf(copy_sql, sizeof(copy_sql), "COPY %s FROM STDIN (FORMAT BINARY)",
             table_name);
    PGresult *res = PQexec(conn, copy_sql);
    if (PQresultStatus(res) != PGRES_COPY_IN) {
        cr_error_set(err, CR_ERR_IO, "Postgres COPY IN failed: %s",
                     PQerrorMessage(conn));
        PQclear(res);
        free(buf);
        PQfinish(conn);
        return CR_ERR_IO;
    }
    PQclear(res);

    int ok = PQputCopyData(conn, (const char *)buf, (int)len);
    free(buf);
    if (ok != 1 || PQputCopyEnd(conn, NULL) != 1) {
        cr_error_set(err, CR_ERR_IO, "Postgres PQputCopyData failed: %s",
                     PQerrorMessage(conn));
        PQfinish(conn);
        return CR_ERR_IO;
    }
    PGresult *done = PQgetResult(conn);
    ExecStatusType est = PQresultStatus(done);
    PQclear(done);
    PQfinish(conn);
    if (est != PGRES_COMMAND_OK) {
        cr_error_set(err, CR_ERR_IO, "Postgres COPY IN final error");
        return CR_ERR_IO;
    }
    return CR_OK;
#else
    (void)tbl;
    (void)conninfo;
    (void)table_name;
    (void)truncate_first;
    cr_error_set(err, CR_ERR_IO,
                 "libpq not found at build time; install libpq-dev and "
                 "reconfigure CMake to enable live PostgreSQL connections");
    return CR_ERR_IO;
#endif
}
