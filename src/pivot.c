#define _POSIX_C_SOURCE 200809L
#include "plan_internal.h"
#include "crunch/ops.h"
#include "crunch/thread_pool.h"

#include <float.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- Shared hash/equality helpers ---- */

CR_INLINE uint64_t p_mix64(uint64_t k) {
    k ^= k >> 33;
    k *= 0xff51afd7ed558ccdULL;
    k ^= k >> 33;
    k *= 0xc4ceb9fe1a85ec53ULL;
    k ^= k >> 33;
    return k;
}

static uint64_t p_hash_bytes(const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    uint64_t h = 0x9e3779b97f4a7c15ULL ^ (len * 0xc6a4a7935bd1e995ULL);
    for (size_t i = 0; i < len; i++) {
        h ^= p[i];
        h *= 0x100000001b3ULL;
    }
    return p_mix64(h);
}

static uint64_t p_hash_cell(const CrColumn *col, size_t row) {
    if (!cr_column_is_valid(col, row)) return 0x517cc1b727220a95ULL;
    switch (col->dtype) {
        case CR_TYPE_I64:
        case CR_TYPE_TIMESTAMP_US:
            return p_mix64((uint64_t)((const int64_t *)col->data)[row]);
        case CR_TYPE_I32:
        case CR_TYPE_DATE32:
        case CR_TYPE_DICT:
            return p_mix64((uint64_t)((const int32_t *)col->data)[row]);
        case CR_TYPE_F64: {
            double d = ((const double *)col->data)[row];
            if (d == 0.0) d = 0.0;
            uint64_t u;
            memcpy(&u, &d, 8u);
            return p_mix64(u);
        }
        case CR_TYPE_BOOL:
            return p_mix64((uint64_t)(((const uint8_t *)col->data)[row] != 0));
        case CR_TYPE_STR: {
            const CrStringView *sv = &((const CrStringView *)col->data)[row];
            return p_hash_bytes(cr_sv_ptr(sv), sv->len);
        }
    }
    return 0;
}

static bool p_cells_eq(const CrColumn *col, size_t r1, size_t r2) {
    bool v1 = cr_column_is_valid(col, r1);
    bool v2 = cr_column_is_valid(col, r2);
    if (!v1 || !v2) return !v1 && !v2;
    switch (col->dtype) {
        case CR_TYPE_I64:
        case CR_TYPE_TIMESTAMP_US:
            return ((const int64_t *)col->data)[r1] ==
                   ((const int64_t *)col->data)[r2];
        case CR_TYPE_I32:
        case CR_TYPE_DATE32:
        case CR_TYPE_DICT:
            return ((const int32_t *)col->data)[r1] ==
                   ((const int32_t *)col->data)[r2];
        case CR_TYPE_F64:
            return ((const double *)col->data)[r1] ==
                   ((const double *)col->data)[r2];
        case CR_TYPE_BOOL:
            return (((const uint8_t *)col->data)[r1] != 0) ==
                   (((const uint8_t *)col->data)[r2] != 0);
        case CR_TYPE_STR: {
            const CrStringView *a = &((const CrStringView *)col->data)[r1];
            const CrStringView *b = &((const CrStringView *)col->data)[r2];
            if (a->len != b->len) return false;
            return memcmp(cr_sv_ptr(a), cr_sv_ptr(b), a->len) == 0;
        }
    }
    return false;
}

/* ---- pivot_longer() ---- */

typedef struct PivotLongerTask {
    const CrTable *in_tbl;
    const size_t *id_idx;
    size_t n_ids;
    const size_t *piv_idx;
    size_t k;
    bool all_nonnull;
    CrColumn *out_ids;
    CrColumn *out_names;
    CrColumn *out_vals;
    CrArena *worker_id_arenas;
    CrArena *worker_val_arenas;
    CrStatus status;
} PivotLongerTask;

static void write_cell_str_arena(CrColumn *dst, size_t dst_row,
                                 const CrStringView *src, CrArena *arena) {
    CrStringView *dsv = &((CrStringView *)dst->data)[dst_row];
    if (src->len <= CR_STR_INLINE_MAX) {
        *dsv = *src;
        return;
    }
    const char *raw = cr_sv_ptr(src);
    char *copied = cr_arena_strdup(arena, raw, src->len);
    dsv->len = src->len;
    memcpy(dsv->prefix, src->prefix, 4u);
    dsv->data.ptr = copied;
}

static void pivot_longer_worker(size_t start_row, size_t end_row,
                                size_t worker_id, void *ctx) {
    PivotLongerTask *t = (PivotLongerTask *)ctx;
    size_t k = t->k;

    if (t->all_nonnull && t->n_ids == 1u &&
        t->out_ids[0].dtype == CR_TYPE_I64 &&
        t->out_vals->dtype == CR_TYPE_F64) {
        bool all_piv_f64 = true;
        for (size_t j = 0; j < k; j++) {
            if (t->in_tbl->cols[t->piv_idx[j]].dtype != CR_TYPE_F64) {
                all_piv_f64 = false;
                break;
            }
        }
        if (all_piv_f64) {
            const uint64_t *id_src =
                (const uint64_t *)t->in_tbl->cols[t->id_idx[0]].data;
            uint64_t *id_dst = (uint64_t *)t->out_ids[0].data;
            int32_t *names_dst = (int32_t *)t->out_names->data;
            double *vals_dst = (double *)t->out_vals->data;

            if (k == 3u) {
                const double *p0 =
                    (const double *)t->in_tbl->cols[t->piv_idx[0]].data;
                const double *p1 =
                    (const double *)t->in_tbl->cols[t->piv_idx[1]].data;
                const double *p2 =
                    (const double *)t->in_tbl->cols[t->piv_idx[2]].data;
                for (size_t r = start_row; r < end_row; r++) {
                    size_t base = r * 3u;
                    uint64_t idv = id_src[r];
                    id_dst[base + 0u] = idv;
                    id_dst[base + 1u] = idv;
                    id_dst[base + 2u] = idv;
                    names_dst[base + 0u] = 0;
                    names_dst[base + 1u] = 1;
                    names_dst[base + 2u] = 2;
                    vals_dst[base + 0u] = p0[r];
                    vals_dst[base + 1u] = p1[r];
                    vals_dst[base + 2u] = p2[r];
                }
                return;
            }
            for (size_t r = start_row; r < end_row; r++) {
                size_t base = r * k;
                uint64_t idv = id_src[r];
                for (size_t j = 0; j < k; j++) {
                    id_dst[base + j] = idv;
                    names_dst[base + j] = (int32_t)j;
                    vals_dst[base + j] =
                        ((const double *)t->in_tbl->cols[t->piv_idx[j]].data)[r];
                }
            }
            return;
        }
    }

    int32_t *names_dst = (int32_t *)t->out_names->data;
    for (size_t r = start_row; r < end_row; r++) {
        size_t base = r * k;
        /* Copy ID columns repeated k times */
        for (size_t id_i = 0; id_i < t->n_ids; id_i++) {
            const CrColumn *sc = &t->in_tbl->cols[t->id_idx[id_i]];
            CrColumn *dc = &t->out_ids[id_i];
            if (!cr_column_is_valid(sc, r)) {
                for (size_t j = 0; j < k; j++) {
                    cr_column_set_null(dc, base + j, true);
                }
                continue;
            }
            if (dc->dtype == CR_TYPE_STR) {
                CrStringView sv = cr_column_get_sv(sc, r);
                if (sv.len <= CR_STR_INLINE_MAX) {
                    for (size_t j = 0; j < k; j++) {
                        ((CrStringView *)dc->data)[base + j] = sv;
                    }
                } else {
                    CrArena *ia = &t->worker_id_arenas[worker_id * t->n_ids + id_i];
                    char *stored = cr_arena_strdup(ia, cr_sv_ptr(&sv), sv.len);
                    CrStringView shared_sv = sv;
                    shared_sv.data.ptr = stored;
                    for (size_t j = 0; j < k; j++) {
                        ((CrStringView *)dc->data)[base + j] = shared_sv;
                    }
                }
            } else {
                size_t esz = cr_dtype_size(dc->dtype);
                const uint8_t *src_ptr = (const uint8_t *)sc->data + r * esz;
                uint8_t *dst_ptr = (uint8_t *)dc->data + base * esz;
                for (size_t j = 0; j < k; j++) {
                    memcpy(dst_ptr + j * esz, src_ptr, esz);
                }
            }
        }

        /* Write names_to & values_to */
        for (size_t j = 0; j < k; j++) {
            size_t out_r = base + j;
            names_dst[out_r] = (int32_t)j;

            const CrColumn *vc = &t->in_tbl->cols[t->piv_idx[j]];
            if (!cr_column_is_valid(vc, r)) {
                cr_column_set_null(t->out_vals, out_r, true);
                continue;
            }
            if (t->out_vals->dtype == CR_TYPE_F64) {
                double v = 0.0;
                if (vc->dtype == CR_TYPE_F64) v = ((const double *)vc->data)[r];
                else if (vc->dtype == CR_TYPE_I64)
                    v = (double)((const int64_t *)vc->data)[r];
                else if (vc->dtype == CR_TYPE_I32)
                    v = (double)((const int32_t *)vc->data)[r];
                else v = (double)(((const uint8_t *)vc->data)[r] != 0);
                ((double *)t->out_vals->data)[out_r] = v;
            } else if (t->out_vals->dtype == CR_TYPE_I64) {
                int64_t v = (vc->dtype == CR_TYPE_I64)
                                ? ((const int64_t *)vc->data)[r]
                                : (int64_t)((const int32_t *)vc->data)[r];
                ((int64_t *)t->out_vals->data)[out_r] = v;
            } else if (t->out_vals->dtype == CR_TYPE_BOOL) {
                ((uint8_t *)t->out_vals->data)[out_r] =
                    ((const uint8_t *)vc->data)[r];
            } else if (t->out_vals->dtype == CR_TYPE_STR) {
                CrStringView sv = cr_column_get_sv(vc, r);
                write_cell_str_arena(t->out_vals, out_r, &sv,
                                     &t->worker_val_arenas[worker_id]);
            }
        }
    }
}

CrTable *cr_exec_pivot_longer(const CrTable *in_tbl, size_t n_cols,
                              char *const *cols, const char *names_to,
                              const char *values_to, CrError *err) {
    if (!in_tbl || n_cols == 0 || !cols || !names_to || !values_to) {
        cr_error_set(err, CR_ERR_INVALID_ARG,
                     "Invalid pivot_longer() arguments");
        return NULL;
    }

    bool *is_piv = (bool *)calloc(in_tbl->n_cols, sizeof(bool));
    size_t *piv_idx = (size_t *)calloc(n_cols, sizeof(size_t));
    size_t *id_idx =
        (size_t *)calloc(in_tbl->n_cols > 0 ? in_tbl->n_cols : 1u,
                         sizeof(size_t));
    if (!is_piv || !piv_idx || !id_idx) {
        free(is_piv);
        free(piv_idx);
        free(id_idx);
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return NULL;
    }

    CrDType val_dtype = CR_TYPE_I64;
    bool all_str = true, all_bool = true, any_f64 = false;

    for (size_t i = 0; i < n_cols; i++) {
        ptrdiff_t idx = cr_table_find_col(in_tbl, cols[i]);
        if (idx < 0) {
            cr_error_set(err, CR_ERR_NOT_FOUND, "Column '%s' not found",
                         cols[i]);
            free(is_piv);
            free(piv_idx);
            free(id_idx);
            return NULL;
        }
        piv_idx[i] = (size_t)idx;
        is_piv[idx] = true;
        CrDType dt = in_tbl->cols[idx].dtype;
        if (dt != CR_TYPE_STR && dt != CR_TYPE_DICT) all_str = false;
        if (dt != CR_TYPE_BOOL) all_bool = false;
        if (dt == CR_TYPE_F64) any_f64 = true;
    }

    if (all_str) {
        val_dtype = CR_TYPE_STR;
    } else if (all_bool) {
        val_dtype = CR_TYPE_BOOL;
    } else {
        for (size_t i = 0; i < n_cols; i++) {
            CrDType dt = in_tbl->cols[piv_idx[i]].dtype;
            if (dt == CR_TYPE_STR || dt == CR_TYPE_DICT) {
                free(is_piv);
                free(piv_idx);
                free(id_idx);
                cr_error_set(err, CR_ERR_TYPE_MISMATCH,
                             "Cannot melt incompatible string and numeric "
                             "columns in pivot_longer()");
                return NULL;
            }
        }
        val_dtype = any_f64 ? CR_TYPE_F64 : CR_TYPE_I64;
    }

    size_t n_ids = 0;
    for (size_t c = 0; c < in_tbl->n_cols; c++) {
        if (!is_piv[c]) id_idx[n_ids++] = c;
    }

    size_t out_rows = in_tbl->n_rows * n_cols;
    CrTable *out = cr_table_create(n_ids + 2u);
    if (!out) {
        free(is_piv);
        free(piv_idx);
        free(id_idx);
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return NULL;
    }

    bool any_nulls = false;
    for (size_t i = 0; i < n_cols; i++) {
        if (in_tbl->cols[piv_idx[i]].validity) any_nulls = true;
    }
    for (size_t i = 0; i < n_ids; i++) {
        const CrColumn *sc = &in_tbl->cols[id_idx[i]];
        CrDType out_dt = (sc->dtype == CR_TYPE_DICT) ? CR_TYPE_STR : sc->dtype;
        CrColumn dc;
        CrStatus ist = (!sc->validity && out_dt != CR_TYPE_STR && out_rows > 0)
                           ? cr_column_init_uninit(&dc, sc->name, out_dt,
                                                   out_rows)
                           : cr_column_init(&dc, sc->name, out_dt, out_rows);
        if (ist != CR_OK) {
            cr_table_release(out);
            free(is_piv);
            free(piv_idx);
            free(id_idx);
            cr_error_set(err, CR_ERR_OOM, "Out of memory");
            return NULL;
        }
        dc.len = out_rows;
        dc.storage->len = out_rows;
        if (sc->validity) {
            cr_column_ensure_validity(&dc);
        }
        cr_table_add_column_move(out, &dc);
    }

    CrColumn names_col = {0}, vals_col = {0}, dict_vals_col = {0};
    CrStatus nst = (out_rows > 0)
                       ? cr_column_init_uninit(&names_col, names_to,
                                               CR_TYPE_DICT, out_rows)
                       : cr_column_init(&names_col, names_to, CR_TYPE_DICT,
                                        out_rows);
    CrStatus vst = (!any_nulls && val_dtype != CR_TYPE_STR && out_rows > 0)
                       ? cr_column_init_uninit(&vals_col, values_to,
                                               val_dtype, out_rows)
                       : cr_column_init(&vals_col, values_to, val_dtype,
                                        out_rows);
    if (nst != CR_OK || vst != CR_OK ||
        cr_column_init(&dict_vals_col, "", CR_TYPE_STR, n_cols) != CR_OK) {
        cr_column_destroy(&names_col);
        cr_column_destroy(&vals_col);
        cr_column_destroy(&dict_vals_col);
        cr_table_release(out);
        free(is_piv);
        free(piv_idx);
        free(id_idx);
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return NULL;
    }
    names_col.len = out_rows;
    names_col.storage->len = out_rows;
    vals_col.len = out_rows;
    vals_col.storage->len = out_rows;
    dict_vals_col.len = n_cols;
    dict_vals_col.storage->len = n_cols;

    CrStringView *dict_svs = (CrStringView *)dict_vals_col.data;
    for (size_t j = 0; j < n_cols; j++) {
        const char *nm = in_tbl->cols[piv_idx[j]].name;
        size_t nl = strlen(nm);
        dict_svs[j].len = (uint32_t)nl;
        if (nl <= CR_STR_INLINE_MAX) {
            memcpy(dict_svs[j].prefix, nm, nl);
        } else {
            memcpy(dict_svs[j].prefix, nm, 4u);
            dict_svs[j].data.ptr =
                cr_arena_strdup(&dict_vals_col.storage->str_arena, nm, nl);
        }
    }
    names_col.storage->dict_values = dict_vals_col.storage;
    dict_vals_col.storage = NULL;
    cr_column_destroy(&dict_vals_col);

    bool any_id_null = false;
    for (size_t i = 0; i < n_ids; i++) {
        if (in_tbl->cols[id_idx[i]].validity) any_id_null = true;
    }
    if (any_nulls) {
        cr_column_ensure_validity(&vals_col);
    }

    cr_table_add_column_move(out, &names_col);
    cr_table_add_column_move(out, &vals_col);

    if (in_tbl->n_rows > 0) {
        CrThreadPool *pool = cr_pool_global();
        size_t nt = cr_pool_num_threads(pool);
        if (nt == 0) nt = 1u;
        size_t n_id_alloc = (n_ids > 0 ? n_ids : 1u) * nt;
        CrArena *w_id_arenas = (CrArena *)calloc(n_id_alloc, sizeof(CrArena));
        CrArena *w_val_arenas = (CrArena *)calloc(nt, sizeof(CrArena));
        for (size_t i = 0; i < n_id_alloc; i++) {
            cr_arena_init(&w_id_arenas[i], 65536u);
        }
        for (size_t w = 0; w < nt; w++) {
            cr_arena_init(&w_val_arenas[w], 65536u);
        }

        PivotLongerTask task = {.in_tbl = in_tbl,
                                .id_idx = id_idx,
                                .n_ids = n_ids,
                                .piv_idx = piv_idx,
                                .k = n_cols,
                                .all_nonnull = (!any_id_null && !any_nulls),
                                .out_ids = out->cols,
                                .out_names = &out->cols[n_ids],
                                .out_vals = &out->cols[n_ids + 1u],
                                .worker_id_arenas = w_id_arenas,
                                .worker_val_arenas = w_val_arenas,
                                .status = CR_OK};
        cr_pool_parallel_for(pool, in_tbl->n_rows, 8192u, pivot_longer_worker,
                             &task);
        for (size_t id_i = 0; id_i < n_ids; id_i++) {
            for (size_t w = 0; w < nt; w++) {
                cr_arena_splice(&out->cols[id_i].storage->str_arena,
                                &w_id_arenas[w * n_ids + id_i]);
            }
        }
        for (size_t w = 0; w < nt; w++) {
            cr_arena_splice(&out->cols[n_ids + 1u].storage->str_arena,
                            &w_val_arenas[w]);
        }
        free(w_id_arenas);
        free(w_val_arenas);
    }

    free(is_piv);
    free(piv_idx);
    free(id_idx);
    return out;
}

/* ---- pivot_wider() ---- */

static char *cell_to_col_name(const CrColumn *col, size_t row) {
    if (!cr_column_is_valid(col, row)) {
        char *s = (char *)malloc(3u);
        if (s) strcpy(s, "NA");
        return s;
    }
    char buf[64];
    switch (col->dtype) {
        case CR_TYPE_STR:
        case CR_TYPE_DICT: {
            CrStringView sv = cr_column_get_sv(col, row);
            char *s = (char *)malloc((size_t)sv.len + 1u);
            if (!s) return NULL;
            memcpy(s, cr_sv_ptr(&sv), sv.len);
            s[sv.len] = '\0';
            return s;
        }
        case CR_TYPE_I64:
            snprintf(buf, sizeof(buf), "%lld",
                     (long long)((const int64_t *)col->data)[row]);
            break;
        case CR_TYPE_I32:
            snprintf(buf, sizeof(buf), "%d", ((const int32_t *)col->data)[row]);
            break;
        case CR_TYPE_F64:
            snprintf(buf, sizeof(buf), "%g", ((const double *)col->data)[row]);
            break;
        case CR_TYPE_BOOL:
            snprintf(buf, sizeof(buf), "%s",
                     ((const uint8_t *)col->data)[row] ? "TRUE" : "FALSE");
            break;
        default:
            snprintf(buf, sizeof(buf), "?");
            break;
    }
    size_t n = strlen(buf);
    char *s = (char *)malloc(n + 1u);
    if (s) memcpy(s, buf, n + 1u);
    return s;
}

static bool id_rows_eq(const CrTable *tbl, const size_t *id_idx, size_t n_ids,
                       size_t r1, size_t r2) {
    for (size_t i = 0; i < n_ids; i++) {
        if (!p_cells_eq(&tbl->cols[id_idx[i]], r1, r2)) return false;
    }
    return true;
}

static uint64_t hash_id_row(const CrTable *tbl, const size_t *id_idx,
                            size_t n_ids, size_t row) {
    uint64_t h = 0x9e3779b97f4a7c15ULL;
    for (size_t i = 0; i < n_ids; i++) {
        h ^= p_hash_cell(&tbl->cols[id_idx[i]], row);
        h = p_mix64(h);
    }
    return h;
}

CrTable *cr_exec_pivot_wider(const CrTable *in_tbl, const char *names_from,
                             const char *values_from,
                             const CrPivotWiderOpts *opts, CrError *err) {
    if (!in_tbl || !names_from || !values_from) {
        cr_error_set(err, CR_ERR_INVALID_ARG,
                     "Invalid pivot_wider() arguments");
        return NULL;
    }
    ptrdiff_t nf_idx = cr_table_find_col(in_tbl, names_from);
    ptrdiff_t vf_idx = cr_table_find_col(in_tbl, values_from);
    if (nf_idx < 0 || vf_idx < 0) {
        cr_error_set(err, CR_ERR_NOT_FOUND,
                     "pivot_wider() column '%s' not found",
                     nf_idx < 0 ? names_from : values_from);
        return NULL;
    }
    const CrColumn *nf_col = &in_tbl->cols[nf_idx];
    const CrColumn *vf_col = &in_tbl->cols[vf_idx];

    size_t *id_idx =
        (size_t *)calloc(in_tbl->n_cols > 0 ? in_tbl->n_cols : 1u,
                         sizeof(size_t));
    if (!id_idx) {
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return NULL;
    }
    size_t n_ids = 0;
    for (size_t c = 0; c < in_tbl->n_cols; c++) {
        if ((ptrdiff_t)c != nf_idx && (ptrdiff_t)c != vf_idx) {
            id_idx[n_ids++] = c;
        }
    }

    size_t n = in_tbl->n_rows;
    if (n == 0) {
        CrTable *out = cr_table_create(n_ids);
        for (size_t i = 0; i < n_ids; i++) {
            CrColumn c;
            cr_column_init(&c, in_tbl->cols[id_idx[i]].name,
                           in_tbl->cols[id_idx[i]].dtype, 0u);
            cr_table_add_column_move(out, &c);
        }
        free(id_idx);
        return out;
    }

    /* Step 1: Discover distinct wide column names in first-seen order */
    size_t w_ht_cap = 64u;
    while (w_ht_cap < n * 2u && w_ht_cap < 131072u) w_ht_cap *= 2u;
    uint32_t *w_ht = (uint32_t *)malloc(w_ht_cap * sizeof(uint32_t));
    uint32_t *w_rep = (uint32_t *)malloc(n * sizeof(uint32_t));
    uint32_t *row_wide_col = (uint32_t *)malloc(n * sizeof(uint32_t));
    if (!w_ht || !w_rep || !row_wide_col) {
        free(w_ht);
        free(w_rep);
        free(row_wide_col);
        free(id_idx);
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return NULL;
    }
    memset(w_ht, 0xFF, w_ht_cap * sizeof(uint32_t));
    size_t n_wide = 0;

    for (size_t r = 0; r < n; r++) {
        if (n_wide * 2u >= w_ht_cap) {
            w_ht_cap *= 2u;
            free(w_ht);
            w_ht = (uint32_t *)malloc(w_ht_cap * sizeof(uint32_t));
            if (!w_ht) {
                free(w_rep);
                free(row_wide_col);
                free(id_idx);
                cr_error_set(err, CR_ERR_OOM, "Out of memory");
                return NULL;
            }
            memset(w_ht, 0xFF, w_ht_cap * sizeof(uint32_t));
            size_t m2 = w_ht_cap - 1u;
            for (size_t wi = 0; wi < n_wide; wi++) {
                uint64_t hv = p_hash_cell(nf_col, w_rep[wi]);
                size_t sl = (size_t)hv & m2;
                while (w_ht[sl] != UINT32_MAX) sl = (sl + 1u) & m2;
                w_ht[sl] = (uint32_t)wi;
            }
        }
        size_t mask = w_ht_cap - 1u;
        uint64_t hv = p_hash_cell(nf_col, r);
        size_t slot = (size_t)hv & mask;
        uint32_t wid = UINT32_MAX;
        while (w_ht[slot] != UINT32_MAX) {
            uint32_t cand = w_ht[slot];
            if (p_cells_eq(nf_col, w_rep[cand], r)) {
                wid = cand;
                break;
            }
            slot = (slot + 1u) & mask;
        }
        if (wid == UINT32_MAX) {
            wid = (uint32_t)n_wide++;
            w_rep[wid] = (uint32_t)r;
            w_ht[slot] = wid;
        }
        row_wide_col[r] = wid;
    }
    free(w_ht);

    /* Step 2: Group rows by id_cols */
    uint32_t *row_group = (uint32_t *)malloc(n * sizeof(uint32_t));
    uint32_t *g_rep = (uint32_t *)malloc(n * sizeof(uint32_t));
    if (!row_group || !g_rep) {
        free(row_group);
        free(g_rep);
        free(w_rep);
        free(row_wide_col);
        free(id_idx);
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return NULL;
    }

    size_t n_groups = 0;
    if (n_ids == 0) {
        n_groups = 1u;
        g_rep[0] = 0;
        memset(row_group, 0, n * sizeof(uint32_t));
    } else {
        size_t g_ht_cap = 64u;
        while (g_ht_cap < n * 2u) g_ht_cap *= 2u;
        uint32_t *g_ht = (uint32_t *)malloc(g_ht_cap * sizeof(uint32_t));
        if (!g_ht) {
            free(row_group);
            free(g_rep);
            free(w_rep);
            free(row_wide_col);
            free(id_idx);
            cr_error_set(err, CR_ERR_OOM, "Out of memory");
            return NULL;
        }
        memset(g_ht, 0xFF, g_ht_cap * sizeof(uint32_t));
        size_t mask = g_ht_cap - 1u;
        for (size_t r = 0; r < n; r++) {
            uint64_t hv = hash_id_row(in_tbl, id_idx, n_ids, r);
            size_t slot = (size_t)hv & mask;
            uint32_t gid = UINT32_MAX;
            while (g_ht[slot] != UINT32_MAX) {
                uint32_t cand = g_ht[slot];
                if (id_rows_eq(in_tbl, id_idx, n_ids, g_rep[cand], r)) {
                    gid = cand;
                    break;
                }
                slot = (slot + 1u) & mask;
            }
            if (gid == UINT32_MAX) {
                gid = (uint32_t)n_groups++;
                g_rep[gid] = (uint32_t)r;
                g_ht[slot] = gid;
            }
            row_group[r] = gid;
        }
        free(g_ht);
    }

    /* Step 3: Build output table */
    CrTable *out = cr_table_create(n_ids + n_wide);
    if (!out) {
        free(row_group);
        free(g_rep);
        free(w_rep);
        free(row_wide_col);
        free(id_idx);
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return NULL;
    }

    for (size_t i = 0; i < n_ids; i++) {
        CrColumn idc;
        if (cr_column_take(&in_tbl->cols[id_idx[i]], g_rep, n_groups, &idc) !=
            CR_OK) {
            cr_table_release(out);
            free(row_group);
            free(g_rep);
            free(w_rep);
            free(row_wide_col);
            free(id_idx);
            cr_error_set(err, CR_ERR_OOM, "Out of memory");
            return NULL;
        }
        cr_table_add_column_move(out, &idc);
    }

    bool use_agg = opts && opts->has_values_fn;
    bool has_fill = opts && opts->has_fill;
    CrDType out_val_dt = vf_col->dtype;
    if (out_val_dt == CR_TYPE_DICT) out_val_dt = CR_TYPE_STR;
    if (use_agg && opts->values_fn == CR_AGG_COUNT) out_val_dt = CR_TYPE_I64;
    else if (use_agg && opts->values_fn == CR_AGG_MEAN) out_val_dt = CR_TYPE_F64;

    for (size_t wi = 0; wi < n_wide; wi++) {
        char *wname = cell_to_col_name(nf_col, w_rep[wi]);
        CrColumn wc;
        if (!wname ||
            cr_column_init(&wc, wname, out_val_dt, n_groups) != CR_OK) {
            free(wname);
            cr_table_release(out);
            free(row_group);
            free(g_rep);
            free(w_rep);
            free(row_wide_col);
            free(id_idx);
            cr_error_set(err, CR_ERR_OOM, "Out of memory");
            return NULL;
        }
        free(wname);
        wc.len = n_groups;
        if (has_fill) {
            for (size_t g = 0; g < n_groups; g++) {
                if (out_val_dt == CR_TYPE_F64) {
                    ((double *)wc.data)[g] = opts->fill_f64;
                } else if (out_val_dt == CR_TYPE_I64) {
                    ((int64_t *)wc.data)[g] = opts->fill_i64;
                } else if (out_val_dt == CR_TYPE_STR && opts->fill_str) {
                    size_t fl = strlen(opts->fill_str);
                    CrStringView *sv = &((CrStringView *)wc.data)[g];
                    sv->len = (uint32_t)fl;
                    if (fl <= CR_STR_INLINE_MAX) {
                        memcpy(sv->prefix, opts->fill_str, fl);
                    } else {
                        memcpy(sv->prefix, opts->fill_str, 4u);
                        sv->data.ptr = cr_arena_strdup(&wc.storage->str_arena,
                                                       opts->fill_str, fl);
                    }
                } else {
                    cr_column_set_null(&wc, g, true);
                }
            }
        } else {
            if (cr_column_ensure_validity(&wc) == CR_OK) {
                memset(wc.validity, 0, ((n_groups + 63u) / 64u) * 8u);
            }
        }
        cr_table_add_column_move(out, &wc);
    }

    size_t n_cells = n_groups * n_wide;
    uint64_t *cell_counts = use_agg ? (uint64_t *)calloc(n_cells, sizeof(uint64_t))
                                    : NULL;

    /* Step 4: Scatter / aggregate values into wide columns */
    for (size_t r = 0; r < n; r++) {
        uint32_t g = row_group[r];
        uint32_t wi = row_wide_col[r];
        CrColumn *wc = &out->cols[n_ids + wi];
        size_t cell = (size_t)g * n_wide + wi;

        if (!cr_column_is_valid(vf_col, r)) continue;

        if (!use_agg) {
            cr_column_set_null(wc, g, false);
            if (out_val_dt == CR_TYPE_STR) {
                CrStringView sv = cr_column_get_sv(vf_col, r);
                CrStringView *dsv = &((CrStringView *)wc->data)[g];
                if (sv.len <= CR_STR_INLINE_MAX) {
                    *dsv = sv;
                } else {
                    dsv->len = sv.len;
                    memcpy(dsv->prefix, sv.prefix, 4u);
                    dsv->data.ptr = cr_arena_strdup(&wc->storage->str_arena,
                                                    cr_sv_ptr(&sv), sv.len);
                }
            } else {
                size_t esz = cr_dtype_size(out_val_dt);
                memcpy((uint8_t *)wc->data + (size_t)g * esz,
                       (const uint8_t *)vf_col->data + r * esz, esz);
            }
        } else {
            uint64_t prev_cnt = cell_counts[cell]++;
            cr_column_set_null(wc, g, false);
            if (opts->values_fn == CR_AGG_COUNT) {
                ((int64_t *)wc->data)[g] = (int64_t)cell_counts[cell];
            } else if (out_val_dt == CR_TYPE_F64) {
                double v = (vf_col->dtype == CR_TYPE_F64)
                               ? ((const double *)vf_col->data)[r]
                               : (double)((const int64_t *)vf_col->data)[r];
                double *slot = &((double *)wc->data)[g];
                if (prev_cnt == 0) {
                    *slot = v;
                } else if (opts->values_fn == CR_AGG_SUM ||
                           opts->values_fn == CR_AGG_MEAN) {
                    *slot += v;
                } else if (opts->values_fn == CR_AGG_MIN) {
                    if (v < *slot) *slot = v;
                } else if (opts->values_fn == CR_AGG_MAX) {
                    if (v > *slot) *slot = v;
                }
            } else if (out_val_dt == CR_TYPE_I64) {
                int64_t v = ((const int64_t *)vf_col->data)[r];
                int64_t *slot = &((int64_t *)wc->data)[g];
                if (prev_cnt == 0) {
                    *slot = v;
                } else if (opts->values_fn == CR_AGG_SUM) {
                    *slot += v;
                } else if (opts->values_fn == CR_AGG_MIN) {
                    if (v < *slot) *slot = v;
                } else if (opts->values_fn == CR_AGG_MAX) {
                    if (v > *slot) *slot = v;
                }
            }
        }
    }

    if (use_agg && opts->values_fn == CR_AGG_MEAN && cell_counts) {
        for (size_t wi = 0; wi < n_wide; wi++) {
            double *d = (double *)out->cols[n_ids + wi].data;
            for (size_t g = 0; g < n_groups; g++) {
                uint64_t cnt = cell_counts[g * n_wide + wi];
                if (cnt > 1u) d[g] /= (double)cnt;
            }
        }
    }

    free(cell_counts);
    free(row_group);
    free(g_rep);
    free(w_rep);
    free(row_wide_col);
    free(id_idx);
    return out;
}
