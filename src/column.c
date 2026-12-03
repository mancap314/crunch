#define _POSIX_C_SOURCE 200809L
#include "plan_internal.h"
#include "crunch/column.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char *cr_dtype_name(CrDType t) {
    switch (t) {
        case CR_TYPE_I32:
            return "i32";
        case CR_TYPE_I64:
            return "i64";
        case CR_TYPE_F64:
            return "f64";
        case CR_TYPE_BOOL:
            return "bool";
        case CR_TYPE_STR:
            return "str";
        case CR_TYPE_DATE32:
            return "date32";
        case CR_TYPE_TIMESTAMP_US:
            return "timestamp";
        case CR_TYPE_DICT:
            return "dict";
    }
    return "unknown";
}

size_t cr_dtype_size(CrDType t) {
    switch (t) {
        case CR_TYPE_I32:
        case CR_TYPE_DATE32:
        case CR_TYPE_DICT:
            return 4u;
        case CR_TYPE_I64:
        case CR_TYPE_F64:
        case CR_TYPE_TIMESTAMP_US:
            return 8u;
        case CR_TYPE_BOOL:
            return 1u;
        case CR_TYPE_STR:
            return sizeof(CrStringView);
    }
    return 0u;
}

static char *dup_cstr(const char *s) {
    size_t len = strlen(s);
    char *out = (char *)malloc(len + 1u);
    if (!out) return NULL;
    memcpy(out, s, len + 1u);
    return out;
}

static size_t bitmap_words(size_t n_rows) {
    return (n_rows + 63u) / 64u;
}

static void storage_release(CrColumnStorage *st) {
    if (!st) return;
    if (atomic_fetch_sub_explicit(&st->refs, 1, memory_order_acq_rel) == 1) {
        cr_aligned_free(st->data);
        cr_aligned_free(st->validity);
        cr_arena_destroy(&st->str_arena);
        if (st->dict_values) {
            storage_release(st->dict_values);
        }
        free(st);
    }
}

static CrColumnStorage *storage_alloc_opts(CrDType dtype, size_t capacity,
                                           bool zero_init) {
    CrColumnStorage *st =
        (CrColumnStorage *)calloc(1, sizeof(CrColumnStorage));
    if (!st) return NULL;
    atomic_init(&st->refs, 1);
    st->dtype = dtype;
    st->capacity = capacity;
    cr_arena_init(&st->str_arena, 65536u);
    if (capacity > 0) {
        size_t elem_sz = cr_dtype_size(dtype);
        st->data = zero_init
                       ? cr_aligned_calloc(CR_SIMD_ALIGN, capacity, elem_sz)
                       : cr_aligned_alloc(CR_SIMD_ALIGN, capacity * elem_sz);
        if (!st->data) {
            cr_arena_destroy(&st->str_arena);
            free(st);
            return NULL;
        }
    }
    return st;
}

static CrColumnStorage *storage_alloc(CrDType dtype, size_t capacity) {
    return storage_alloc_opts(dtype, capacity, true);
}

static void sync_cached_fields(CrColumn *col) {
    if (!col->storage) return;
    col->dtype = col->storage->dtype;
    col->len = col->storage->len;
    col->capacity = col->storage->capacity;
    col->data = col->storage->data;
    col->validity = col->storage->validity;
}

static CrStatus column_init_opts(CrColumn *col, const char *name, CrDType dtype,
                                 size_t capacity, bool zero_init) {
    memset(col, 0, sizeof(*col));
    col->name = dup_cstr(name ? name : "");
    if (!col->name) return CR_ERR_OOM;

    col->storage = storage_alloc_opts(dtype, capacity, zero_init);
    if (!col->storage) {
        free(col->name);
        col->name = NULL;
        return CR_ERR_OOM;
    }
    sync_cached_fields(col);
    return CR_OK;
}

CrStatus cr_column_init(CrColumn *col, const char *name, CrDType dtype,
                        size_t capacity) {
    return column_init_opts(col, name, dtype, capacity, true);
}

CrStatus cr_column_init_uninit(CrColumn *col, const char *name, CrDType dtype,
                               size_t capacity) {
    return column_init_opts(col, name, dtype, capacity, false);
}

CrStatus cr_column_share(CrColumn *dst, const CrColumn *src,
                         const char *new_name) {
    if (!dst || !src || !src->storage) return CR_ERR_INVALID_ARG;
    memset(dst, 0, sizeof(*dst));
    dst->name = dup_cstr(new_name ? new_name : src->name);
    if (!dst->name) return CR_ERR_OOM;
    atomic_fetch_add_explicit(&src->storage->refs, 1, memory_order_relaxed);
    dst->storage = src->storage;
    sync_cached_fields(dst);
    dst->len = src->len;
    return CR_OK;
}

void cr_column_destroy(CrColumn *col) {
    if (!col) return;
    free(col->name);
    storage_release(col->storage);
    memset(col, 0, sizeof(*col));
}

CrStatus cr_column_ensure_validity(CrColumn *col) {
    if (!col->storage) return CR_ERR_INVALID_ARG;
    if (col->storage->validity) {
        col->validity = col->storage->validity;
        return CR_OK;
    }
    size_t cap = col->storage->capacity > 0 ? col->storage->capacity : 64u;
    size_t words = bitmap_words(cap);
    col->storage->validity = (uint64_t *)cr_aligned_alloc(
        CR_SIMD_ALIGN, words * sizeof(uint64_t));
    if (!col->storage->validity) return CR_ERR_OOM;
    memset(col->storage->validity, 0xFF, words * sizeof(uint64_t));
    col->validity = col->storage->validity;
    return CR_OK;
}

bool cr_column_is_valid(const CrColumn *col, size_t row) {
    if (!col->validity) return true;
    return (col->validity[row >> 6] & (1ULL << (row & 63u))) != 0;
}

void cr_column_set_null(CrColumn *col, size_t row, bool is_null) {
    if (is_null) {
        if (cr_column_ensure_validity(col) != CR_OK) return;
        col->validity[row >> 6] &= ~(1ULL << (row & 63u));
    } else if (col->validity) {
        col->validity[row >> 6] |= (1ULL << (row & 63u));
    }
}

CrStringView cr_column_get_sv(const CrColumn *col, size_t row) {
    if (col->dtype == CR_TYPE_DICT) {
        int32_t code = ((const int32_t *)col->data)[row];
        const CrStringView *dict_arr =
            (const CrStringView *)col->storage->dict_values->data;
        return dict_arr[code];
    }
    return ((const CrStringView *)col->data)[row];
}

static CrStatus copy_sv(CrColumnStorage *dst_st, size_t dst_row,
                        const CrStringView *src) {
    CrStringView *dsv = &((CrStringView *)dst_st->data)[dst_row];
    if (src->len <= CR_STR_INLINE_MAX) {
        *dsv = *src;
        return CR_OK;
    }
    const char *raw = cr_sv_ptr(src);
    char *copied = cr_arena_strdup(&dst_st->str_arena, raw, src->len);
    if (!copied) return CR_ERR_OOM;
    dsv->len = src->len;
    memcpy(dsv->prefix, src->prefix, 4u);
    dsv->data.ptr = copied;
    return CR_OK;
}

CrStatus cr_column_take(const CrColumn *src, const uint32_t *sel, size_t n_rows,
                        CrColumn *dst) {
    /* Zero-copy fast path when taking the full column unmodified! */
    if (!sel && n_rows == src->len && src->storage) {
        return cr_column_share(dst, src, src->name);
    }

    CrStatus st = cr_column_init(dst, src->name, src->dtype, n_rows);
    if (st != CR_OK) return st;
    dst->storage->len = n_rows;
    dst->len = n_rows;

    if (src->dtype == CR_TYPE_DICT && src->storage->dict_values) {
        atomic_fetch_add_explicit(&src->storage->dict_values->refs, 1,
                                  memory_order_relaxed);
        dst->storage->dict_values = src->storage->dict_values;
    }

    if (n_rows == 0) return CR_OK;

    if (!sel && !src->validity && src->dtype != CR_TYPE_STR) {
        memcpy(dst->data, src->data, n_rows * cr_dtype_size(src->dtype));
        return CR_OK;
    }

    if (src->validity) {
        st = cr_column_ensure_validity(dst);
        if (st != CR_OK) {
            cr_column_destroy(dst);
            return st;
        }
    }

    if (!src->validity) {
        if (src->dtype == CR_TYPE_I64 || src->dtype == CR_TYPE_F64 ||
            src->dtype == CR_TYPE_TIMESTAMP_US) {
            const uint64_t *sp = (const uint64_t *)src->data;
            uint64_t *dp = (uint64_t *)dst->data;
            for (size_t i = 0; i < n_rows; i++) {
                dp[i] = sp[sel[i]];
            }
            return CR_OK;
        }
        if (src->dtype == CR_TYPE_I32 || src->dtype == CR_TYPE_DATE32 ||
            src->dtype == CR_TYPE_DICT) {
            const uint32_t *sp = (const uint32_t *)src->data;
            uint32_t *dp = (uint32_t *)dst->data;
            for (size_t i = 0; i < n_rows; i++) {
                dp[i] = sp[sel[i]];
            }
            return CR_OK;
        }
        if (src->dtype == CR_TYPE_BOOL) {
            const uint8_t *sp = (const uint8_t *)src->data;
            uint8_t *dp = (uint8_t *)dst->data;
            for (size_t i = 0; i < n_rows; i++) {
                dp[i] = sp[sel[i]];
            }
            return CR_OK;
        }
        if (src->dtype == CR_TYPE_STR) {
            const CrStringView *sp = (const CrStringView *)src->data;
            CrStringView *dp = (CrStringView *)dst->data;
            for (size_t i = 0; i < n_rows; i++) {
                const CrStringView *sv = &sp[sel[i]];
                if (sv->len <= CR_STR_INLINE_MAX) {
                    dp[i] = *sv;
                } else {
                    st = copy_sv(dst->storage, i, sv);
                    if (st != CR_OK) {
                        cr_column_destroy(dst);
                        return st;
                    }
                }
            }
            return CR_OK;
        }
    }

    size_t elem_sz = cr_dtype_size(src->dtype);
    for (size_t i = 0; i < n_rows; i++) {
        size_t r = sel ? sel[i] : i;
        if (src->validity && !cr_column_is_valid(src, r)) {
            cr_column_set_null(dst, i, true);
            continue;
        }
        if (src->dtype == CR_TYPE_STR) {
            const CrStringView *sv = &((const CrStringView *)src->data)[r];
            st = copy_sv(dst->storage, i, sv);
            if (st != CR_OK) {
                cr_column_destroy(dst);
                return st;
            }
        } else {
            memcpy((uint8_t *)dst->data + i * elem_sz,
                   (const uint8_t *)src->data + r * elem_sz, elem_sz);
        }
    }
    return CR_OK;
}

static uint64_t hash_bytes_fnv_mix(const char *s, size_t len) {
    uint64_t h = 0xcbf29ce484222325ULL;
    for (size_t i = 0; i < len; i++) {
        h ^= (uint8_t)s[i];
        h *= 0x100000001b3ULL;
    }
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    return h;
}

CrStatus cr_column_to_dict(const CrColumn *src, CrColumn *dst) {
    if (!src || !dst) return CR_ERR_INVALID_ARG;
    if (src->dtype == CR_TYPE_DICT) {
        return cr_column_share(dst, src, src->name);
    }
    if (src->dtype != CR_TYPE_STR) return CR_ERR_TYPE_MISMATCH;

    CrStatus st = cr_column_init(dst, src->name, CR_TYPE_DICT, src->len);
    if (st != CR_OK) return st;
    dst->storage->len = src->len;
    dst->len = src->len;

    CrColumnStorage *dict_st = storage_alloc(CR_TYPE_STR, src->len > 0 ? 64u : 1u);
    if (!dict_st) {
        cr_column_destroy(dst);
        return CR_ERR_OOM;
    }
    dst->storage->dict_values = dict_st;

    if (src->validity) {
        st = cr_column_ensure_validity(dst);
        if (st != CR_OK) {
            cr_column_destroy(dst);
            return st;
        }
    }

    size_t ht_cap = 128u;
    while (ht_cap < src->len * 2u) ht_cap *= 2u;
    int32_t *ht = (int32_t *)malloc(ht_cap * sizeof(int32_t));
    if (!ht) {
        cr_column_destroy(dst);
        return CR_ERR_OOM;
    }
    memset(ht, 0xFF, ht_cap * sizeof(int32_t));

    int32_t *codes = (int32_t *)dst->data;
    const CrStringView *svs = (const CrStringView *)src->data;
    size_t mask = ht_cap - 1u;

    for (size_t i = 0; i < src->len; i++) {
        if (src->validity && !cr_column_is_valid(src, i)) {
            cr_column_set_null(dst, i, true);
            codes[i] = 0;
            continue;
        }
        const CrStringView *sv = &svs[i];
        const char *p = cr_sv_ptr(sv);
        uint64_t h = hash_bytes_fnv_mix(p, sv->len);
        size_t slot = (size_t)h & mask;
        int32_t found = -1;
        while (ht[slot] != -1) {
            int32_t id = ht[slot];
            const CrStringView *cand = &((const CrStringView *)dict_st->data)[id];
            if (cand->len == sv->len &&
                memcmp(cand->prefix, sv->prefix, 4u) == 0 &&
                memcmp(cr_sv_ptr(cand), p, sv->len) == 0) {
                found = id;
                break;
            }
            slot = (slot + 1u) & mask;
        }
        if (found < 0) {
            if (dict_st->len == dict_st->capacity) {
                size_t new_cap = dict_st->capacity * 2u;
                CrStringView *grown = (CrStringView *)cr_aligned_calloc(
                    CR_SIMD_ALIGN, new_cap, sizeof(CrStringView));
                if (!grown) {
                    free(ht);
                    cr_column_destroy(dst);
                    return CR_ERR_OOM;
                }
                memcpy(grown, dict_st->data,
                       dict_st->len * sizeof(CrStringView));
                cr_aligned_free(dict_st->data);
                dict_st->data = grown;
                dict_st->capacity = new_cap;
            }
            found = (int32_t)dict_st->len++;
            if (copy_sv(dict_st, (size_t)found, sv) != CR_OK) {
                free(ht);
                cr_column_destroy(dst);
                return CR_ERR_OOM;
            }
            ht[slot] = found;
        }
        codes[i] = found;
    }

    free(ht);
    return CR_OK;
}

CrTable *cr_table_create(size_t initial_col_cap) {
    CrTable *tbl = (CrTable *)calloc(1, sizeof(CrTable));
    if (!tbl) return NULL;
    atomic_init(&tbl->refs, 1);
    tbl->cap_cols = initial_col_cap ? initial_col_cap : 8u;
    tbl->cols = (CrColumn *)calloc(tbl->cap_cols, sizeof(CrColumn));
    if (!tbl->cols) {
        free(tbl);
        return NULL;
    }
    return tbl;
}

CrTable *cr_table_retain(CrTable *tbl) {
    if (!tbl) return NULL;
    atomic_fetch_add_explicit(&tbl->refs, 1, memory_order_relaxed);
    return tbl;
}

void cr_table_release(CrTable *tbl) {
    if (!tbl) return;
    if (atomic_fetch_sub_explicit(&tbl->refs, 1, memory_order_acq_rel) == 1) {
        for (size_t i = 0; i < tbl->n_cols; i++) {
            cr_column_destroy(&tbl->cols[i]);
        }
        free(tbl->cols);
        free(tbl);
    }
}

ptrdiff_t cr_table_find_col(const CrTable *tbl, const char *name) {
    if (!tbl || !name) return -1;
    for (size_t i = 0; i < tbl->n_cols; i++) {
        if (strcmp(tbl->cols[i].name, name) == 0) {
            return (ptrdiff_t)i;
        }
    }
    return -1;
}

CrStatus cr_table_add_column_move(CrTable *tbl, CrColumn *col) {
    if (!tbl || !col) return CR_ERR_INVALID_ARG;
    if (tbl->n_cols > 0 && tbl->n_rows != col->len) {
        return CR_ERR_INVALID_ARG;
    }
    if (tbl->n_cols == tbl->cap_cols) {
        size_t new_cap = tbl->cap_cols * 2u;
        CrColumn *grown =
            (CrColumn *)realloc(tbl->cols, new_cap * sizeof(CrColumn));
        if (!grown) return CR_ERR_OOM;
        tbl->cols = grown;
        tbl->cap_cols = new_cap;
    }
    if (tbl->n_cols == 0) {
        tbl->n_rows = col->len;
    }
    if (col->storage) {
        col->storage->len = col->len;
    }
    tbl->cols[tbl->n_cols++] = *col;
    memset(col, 0, sizeof(*col));
    return CR_OK;
}

CrStatus cr_table_add_i32(CrTable *tbl, const char *name, const int32_t *vals,
                          size_t n_rows) {
    CrColumn col;
    CrStatus st = cr_column_init(&col, name, CR_TYPE_I32, n_rows);
    if (st != CR_OK) return st;
    col.len = n_rows;
    if (n_rows > 0 && vals) {
        memcpy(col.data, vals, n_rows * sizeof(int32_t));
    }
    st = cr_table_add_column_move(tbl, &col);
    if (st != CR_OK) cr_column_destroy(&col);
    return st;
}

CrStatus cr_table_add_i64(CrTable *tbl, const char *name, const int64_t *vals,
                          size_t n_rows) {
    CrColumn col;
    CrStatus st = cr_column_init(&col, name, CR_TYPE_I64, n_rows);
    if (st != CR_OK) return st;
    col.len = n_rows;
    if (n_rows > 0 && vals) {
        memcpy(col.data, vals, n_rows * sizeof(int64_t));
    }
    st = cr_table_add_column_move(tbl, &col);
    if (st != CR_OK) cr_column_destroy(&col);
    return st;
}

CrStatus cr_table_add_f64(CrTable *tbl, const char *name, const double *vals,
                          size_t n_rows) {
    CrColumn col;
    CrStatus st = cr_column_init(&col, name, CR_TYPE_F64, n_rows);
    if (st != CR_OK) return st;
    col.len = n_rows;
    if (n_rows > 0 && vals) {
        memcpy(col.data, vals, n_rows * sizeof(double));
    }
    st = cr_table_add_column_move(tbl, &col);
    if (st != CR_OK) cr_column_destroy(&col);
    return st;
}

CrStatus cr_table_add_bool(CrTable *tbl, const char *name, const uint8_t *vals,
                           size_t n_rows) {
    CrColumn col;
    CrStatus st = cr_column_init(&col, name, CR_TYPE_BOOL, n_rows);
    if (st != CR_OK) return st;
    col.len = n_rows;
    if (n_rows > 0 && vals) {
        memcpy(col.data, vals, n_rows * sizeof(uint8_t));
    }
    st = cr_table_add_column_move(tbl, &col);
    if (st != CR_OK) cr_column_destroy(&col);
    return st;
}

CrStatus cr_table_add_str(CrTable *tbl, const char *name,
                          const char *const *vals, size_t n_rows) {
    CrColumn col;
    CrStatus st = cr_column_init(&col, name, CR_TYPE_STR, n_rows);
    if (st != CR_OK) return st;
    col.len = n_rows;
    CrStringView *svs = (CrStringView *)col.data;
    for (size_t i = 0; i < n_rows; i++) {
        const char *s = vals ? vals[i] : NULL;
        if (!s) {
            cr_column_set_null(&col, i, true);
            continue;
        }
        size_t slen = strlen(s);
        svs[i].len = (uint32_t)slen;
        if (slen <= CR_STR_INLINE_MAX) {
            memcpy(svs[i].prefix, s, slen);
        } else {
            memcpy(svs[i].prefix, s, 4u);
            char *stored = cr_arena_strdup(&col.storage->str_arena, s, slen);
            if (!stored) {
                cr_column_destroy(&col);
                return CR_ERR_OOM;
            }
            svs[i].data.ptr = stored;
        }
    }
    st = cr_table_add_column_move(tbl, &col);
    if (st != CR_OK) cr_column_destroy(&col);
    return st;
}

CrStatus cr_table_add_dict(CrTable *tbl, const char *name,
                           const char *const *vals, size_t n_rows) {
    CrColumn tmp;
    CrColumn dict_col;
    CrStatus st = cr_column_init(&tmp, name, CR_TYPE_STR, n_rows);
    if (st != CR_OK) return st;
    tmp.len = n_rows;
    tmp.storage->len = n_rows;
    CrStringView *svs = (CrStringView *)tmp.data;
    for (size_t i = 0; i < n_rows; i++) {
        const char *s = vals ? vals[i] : NULL;
        if (!s) {
            cr_column_set_null(&tmp, i, true);
            continue;
        }
        size_t slen = strlen(s);
        svs[i].len = (uint32_t)slen;
        if (slen <= CR_STR_INLINE_MAX) {
            memcpy(svs[i].prefix, s, slen);
        } else {
            memcpy(svs[i].prefix, s, 4u);
            char *stored = cr_arena_strdup(&tmp.storage->str_arena, s, slen);
            if (!stored) {
                cr_column_destroy(&tmp);
                return CR_ERR_OOM;
            }
            svs[i].data.ptr = stored;
        }
    }
    st = cr_column_to_dict(&tmp, &dict_col);
    cr_column_destroy(&tmp);
    if (st != CR_OK) return st;

    st = cr_table_add_column_move(tbl, &dict_col);
    if (st != CR_OK) cr_column_destroy(&dict_col);
    return st;
}

CrTable *cr_table_shallow_clone(const CrTable *tbl) {
    if (!tbl) return NULL;
    CrTable *out = cr_table_create(tbl->n_cols);
    if (!out) return NULL;
    for (size_t i = 0; i < tbl->n_cols; i++) {
        CrColumn shared;
        if (cr_column_share(&shared, &tbl->cols[i], NULL) != CR_OK) {
            cr_table_release(out);
            return NULL;
        }
        cr_table_add_column_move(out, &shared);
    }
    return out;
}

void cr_table_print(const CrTable *tbl, size_t max_rows) {
    if (!tbl) {
        printf("<NULL Table>\n");
        return;
    }
    printf("# A crunch table: %zu x %zu\n", tbl->n_rows, tbl->n_cols);
    for (size_t c = 0; c < tbl->n_cols; c++) {
        printf("%-16s", tbl->cols[c].name);
    }
    printf("\n");
    for (size_t c = 0; c < tbl->n_cols; c++) {
        printf("<%-14s>", cr_dtype_name(tbl->cols[c].dtype));
    }
    printf("\n");

    size_t lim = tbl->n_rows < max_rows ? tbl->n_rows : max_rows;
    for (size_t r = 0; r < lim; r++) {
        for (size_t c = 0; c < tbl->n_cols; c++) {
            const CrColumn *col = &tbl->cols[c];
            if (!cr_column_is_valid(col, r)) {
                printf("%-16s", "NA");
                continue;
            }
            switch (col->dtype) {
                case CR_TYPE_I64:
                    printf("%-16lld",
                           (long long)((const int64_t *)col->data)[r]);
                    break;
                case CR_TYPE_I32:
                    printf("%-16d", ((const int32_t *)col->data)[r]);
                    break;
                case CR_TYPE_F64:
                    printf("%-16.4g", ((const double *)col->data)[r]);
                    break;
                case CR_TYPE_BOOL:
                    printf("%-16s",
                           ((const uint8_t *)col->data)[r] ? "TRUE" : "FALSE");
                    break;
                case CR_TYPE_STR:
                case CR_TYPE_DICT: {
                    CrStringView sv = cr_column_get_sv(col, r);
                    printf("%-16.*s", (int)sv.len, cr_sv_ptr(&sv));
                    break;
                }
                default:
                    printf("%-16s", "?");
                    break;
            }
        }
        printf("\n");
    }
    if (tbl->n_rows > lim) {
        printf("# ... with %zu more rows\n", tbl->n_rows - lim);
    }
}
