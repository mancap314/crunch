#define _POSIX_C_SOURCE 200809L
#include "plan_internal.h"
#include "crunch/ops.h"
#include "crunch/thread_pool.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

typedef struct RadixItem {
    uint64_t key;
    uint32_t row;
} RadixItem;

CR_INLINE uint64_t i64_to_radix_key(int64_t v, bool desc) {
    uint64_t u = (uint64_t)v ^ (1ULL << 63);
    return desc ? ~u : u;
}

CR_INLINE uint64_t f64_to_radix_key(double d, bool desc) {
    if (d == 0.0) d = 0.0; /* normalize -0.0 to +0.0 */
    uint64_t u;
    memcpy(&u, &d, sizeof(u));
    uint64_t mask = (uint64_t)(-(int64_t)(u >> 63)) | (1ULL << 63);
    u ^= mask;
    return desc ? ~u : u;
}

static void lsd_radix_sort_chunk(RadixItem *buf, RadixItem *tmp, size_t n) {
    if (n <= 1u) return;
    if (n <= 32u) {
        for (size_t i = 1; i < n; i++) {
            RadixItem cur = buf[i];
            size_t j = i;
            while (j > 0 && buf[j - 1].key > cur.key) {
                buf[j] = buf[j - 1];
                j--;
            }
            buf[j] = cur;
        }
        return;
    }

    RadixItem *src = buf;
    RadixItem *dst = tmp;

    for (unsigned pass = 0; pass < 8u; pass++) {
        size_t counts[256] = {0};
        unsigned shift = pass * 8u;
        bool already_sorted = true;
        uint8_t prev_b = (uint8_t)(src[0].key >> shift);
        for (size_t i = 0; i < n; i++) {
            uint8_t b = (uint8_t)(src[i].key >> shift);
            counts[b]++;
            if (b < prev_b) already_sorted = false;
            prev_b = b;
        }
        if (already_sorted) continue;

        size_t offsets[256];
        size_t sum = 0;
        for (size_t b = 0; b < 256u; b++) {
            offsets[b] = sum;
            sum += counts[b];
        }
        for (size_t i = 0; i < n; i++) {
            uint8_t b = (uint8_t)(src[i].key >> shift);
            dst[offsets[b]++] = src[i];
        }
        RadixItem *swap = src;
        src = dst;
        dst = swap;
    }

    if (src != buf) {
        memcpy(buf, src, n * sizeof(RadixItem));
    }
}

typedef struct RadixBuildTask {
    const CrColumn *col;
    bool desc;
    RadixItem *items;
} RadixBuildTask;

static void radix_build_worker(size_t start, size_t end, size_t worker_id,
                               void *ctx) {
    (void)worker_id;
    RadixBuildTask *t = (RadixBuildTask *)ctx;
    if (t->col->dtype == CR_TYPE_F64) {
        const double *vals = (const double *)t->col->data;
        for (size_t i = start; i < end; i++) {
            t->items[i].key = f64_to_radix_key(vals[i], t->desc);
            t->items[i].row = (uint32_t)i;
        }
    } else if (t->col->dtype == CR_TYPE_I64 ||
               t->col->dtype == CR_TYPE_TIMESTAMP_US) {
        const int64_t *vals = (const int64_t *)t->col->data;
        for (size_t i = start; i < end; i++) {
            t->items[i].key = i64_to_radix_key(vals[i], t->desc);
            t->items[i].row = (uint32_t)i;
        }
    } else if (t->col->dtype == CR_TYPE_I32 || t->col->dtype == CR_TYPE_DATE32) {
        const int32_t *vals = (const int32_t *)t->col->data;
        for (size_t i = start; i < end; i++) {
            t->items[i].key = i64_to_radix_key((int64_t)vals[i], t->desc);
            t->items[i].row = (uint32_t)i;
        }
    } else {
        const uint8_t *vals = (const uint8_t *)t->col->data;
        for (size_t i = start; i < end; i++) {
            t->items[i].key = i64_to_radix_key((int64_t)(vals[i] != 0), t->desc);
            t->items[i].row = (uint32_t)i;
        }
    }
}

typedef struct RadixChunkSortTask {
    RadixItem *items;
    RadixItem *tmp;
    size_t n_rows;
    size_t chunk_size;
} RadixChunkSortTask;

static void radix_chunk_sort_worker(size_t start_chunk, size_t end_chunk,
                                    size_t worker_id, void *ctx) {
    (void)worker_id;
    RadixChunkSortTask *t = (RadixChunkSortTask *)ctx;
    for (size_t c = start_chunk; c < end_chunk; c++) {
        size_t s = c * t->chunk_size;
        size_t e = s + t->chunk_size;
        if (e > t->n_rows) e = t->n_rows;
        lsd_radix_sort_chunk(t->items + s, t->tmp + s, e - s);
    }
}

typedef struct RadixMergePairTask {
    const RadixItem *src;
    RadixItem *dst;
    size_t n_rows;
    size_t run_size;
    size_t n_pairs;
} RadixMergePairTask;

static void radix_merge_pair_worker(size_t start_pair, size_t end_pair,
                                    size_t worker_id, void *ctx) {
    (void)worker_id;
    RadixMergePairTask *t = (RadixMergePairTask *)ctx;
    for (size_t p = start_pair; p < end_pair; p++) {
        size_t left = p * 2u * t->run_size;
        size_t mid = left + t->run_size;
        if (mid >= t->n_rows) {
            memcpy(t->dst + left, t->src + left,
                   (t->n_rows - left) * sizeof(RadixItem));
            continue;
        }
        size_t right = mid + t->run_size;
        if (right > t->n_rows) right = t->n_rows;

        size_t i = left, j = mid, k = left;
        while (i < mid && j < right) {
            /* <= preserves input stability */
            if (t->src[i].key <= t->src[j].key) {
                t->dst[k++] = t->src[i++];
            } else {
                t->dst[k++] = t->src[j++];
            }
        }
        if (i < mid) {
            memcpy(t->dst + k, t->src + i, (mid - i) * sizeof(RadixItem));
        } else if (j < right) {
            memcpy(t->dst + k, t->src + j, (right - j) * sizeof(RadixItem));
        }
    }
}

/* ---- General multi-key comparison & merge sort ---- */

typedef struct ResolvedSortKey {
    const CrColumn *col;
    bool desc;
    bool na_last;
} ResolvedSortKey;

CR_INLINE uint32_t load_be32(const char p[4]) {
    const uint8_t *u = (const uint8_t *)p;
    return ((uint32_t)u[0] << 24) | ((uint32_t)u[1] << 16) |
           ((uint32_t)u[2] << 8) | (uint32_t)u[3];
}

static int compare_rows(const ResolvedSortKey *keys, size_t n_keys, uint32_t r1,
                        uint32_t r2) {
    for (size_t k = 0; k < n_keys; k++) {
        const CrColumn *c = keys[k].col;
        bool v1 = cr_column_is_valid(c, r1);
        bool v2 = cr_column_is_valid(c, r2);
        if (!v1 || !v2) {
            if (!v1 && !v2) continue;
            int na_cmp = v1 ? -1 : 1; /* valid before NA if na_last */
            return keys[k].na_last ? na_cmp : -na_cmp;
        }

        int cmp = 0;
        switch (c->dtype) {
            case CR_TYPE_I64:
            case CR_TYPE_TIMESTAMP_US: {
                int64_t a = ((const int64_t *)c->data)[r1];
                int64_t b = ((const int64_t *)c->data)[r2];
                cmp = (a > b) - (a < b);
                break;
            }
            case CR_TYPE_I32:
            case CR_TYPE_DATE32: {
                int32_t a = ((const int32_t *)c->data)[r1];
                int32_t b = ((const int32_t *)c->data)[r2];
                cmp = (a > b) - (a < b);
                break;
            }
            case CR_TYPE_F64: {
                double a = ((const double *)c->data)[r1];
                double b = ((const double *)c->data)[r2];
                cmp = (a > b) - (a < b);
                break;
            }
            case CR_TYPE_BOOL: {
                uint8_t a = ((const uint8_t *)c->data)[r1] != 0;
                uint8_t b = ((const uint8_t *)c->data)[r2] != 0;
                cmp = (a > b) - (a < b);
                break;
            }
            case CR_TYPE_STR:
            case CR_TYPE_DICT: {
                CrStringView sa = cr_column_get_sv(c, r1);
                CrStringView sb = cr_column_get_sv(c, r2);
                uint32_t pa = load_be32(sa.prefix);
                uint32_t pb = load_be32(sb.prefix);
                if (pa != pb) {
                    cmp = (pa > pb) ? 1 : -1;
                } else if (sa.len <= 4u && sb.len <= 4u) {
                    cmp = (sa.len > sb.len) - (sa.len < sb.len);
                } else {
                    size_t min_len = sa.len < sb.len ? sa.len : sb.len;
                    cmp = memcmp(cr_sv_ptr(&sa), cr_sv_ptr(&sb), min_len);
                    if (cmp == 0) {
                        cmp = (sa.len > sb.len) - (sa.len < sb.len);
                    }
                }
                break;
            }
        }
        if (cmp != 0) {
            return keys[k].desc ? -cmp : cmp;
        }
    }
    return (r1 > r2) - (r1 < r2);
}

static void merge_sort_general_slice(uint32_t *buf, uint32_t *tmp, size_t n,
                                     const ResolvedSortKey *keys,
                                     size_t n_keys) {
    if (n <= 32u) {
        for (size_t i = 1; i < n; i++) {
            uint32_t cur = buf[i];
            size_t j = i;
            while (j > 0 && compare_rows(keys, n_keys, buf[j - 1], cur) > 0) {
                buf[j] = buf[j - 1];
                j--;
            }
            buf[j] = cur;
        }
        return;
    }

    size_t mid = n / 2u;
    merge_sort_general_slice(buf, tmp, mid, keys, n_keys);
    merge_sort_general_slice(buf + mid, tmp + mid, n - mid, keys, n_keys);

    if (compare_rows(keys, n_keys, buf[mid - 1], buf[mid]) <= 0) {
        return;
    }

    size_t i = 0, j = mid, k = 0;
    while (i < mid && j < n) {
        if (compare_rows(keys, n_keys, buf[i], buf[j]) <= 0) {
            tmp[k++] = buf[i++];
        } else {
            tmp[k++] = buf[j++];
        }
    }
    if (i < mid) memcpy(tmp + k, buf + i, (mid - i) * sizeof(uint32_t));
    else if (j < n) memcpy(tmp + k, buf + j, (n - j) * sizeof(uint32_t));
    memcpy(buf, tmp, n * sizeof(uint32_t));
}

typedef struct GeneralChunkTask {
    uint32_t *perm;
    uint32_t *tmp;
    size_t n_rows;
    size_t chunk_size;
    const ResolvedSortKey *keys;
    size_t n_keys;
} GeneralChunkTask;

static void general_chunk_worker(size_t start_chunk, size_t end_chunk,
                                 size_t worker_id, void *ctx) {
    (void)worker_id;
    GeneralChunkTask *t = (GeneralChunkTask *)ctx;
    for (size_t c = start_chunk; c < end_chunk; c++) {
        size_t s = c * t->chunk_size;
        size_t e = s + t->chunk_size;
        if (e > t->n_rows) e = t->n_rows;
        merge_sort_general_slice(t->perm + s, t->tmp + s, e - s, t->keys,
                                 t->n_keys);
    }
}

typedef struct GeneralMergeTask {
    const uint32_t *src;
    uint32_t *dst;
    size_t n_rows;
    size_t run_size;
    const ResolvedSortKey *keys;
    size_t n_keys;
} GeneralMergeTask;

static void general_merge_worker(size_t start_pair, size_t end_pair,
                                 size_t worker_id, void *ctx) {
    (void)worker_id;
    GeneralMergeTask *t = (GeneralMergeTask *)ctx;
    for (size_t p = start_pair; p < end_pair; p++) {
        size_t left = p * 2u * t->run_size;
        size_t mid = left + t->run_size;
        if (mid >= t->n_rows) {
            memcpy(t->dst + left, t->src + left,
                   (t->n_rows - left) * sizeof(uint32_t));
            continue;
        }
        size_t right = mid + t->run_size;
        if (right > t->n_rows) right = t->n_rows;

        size_t i = left, j = mid, k = left;
        while (i < mid && j < right) {
            if (compare_rows(t->keys, t->n_keys, t->src[i], t->src[j]) <= 0) {
                t->dst[k++] = t->src[i++];
            } else {
                t->dst[k++] = t->src[j++];
            }
        }
        if (i < mid) {
            memcpy(t->dst + k, t->src + i, (mid - i) * sizeof(uint32_t));
        } else if (j < right) {
            memcpy(t->dst + k, t->src + j, (right - j) * sizeof(uint32_t));
        }
    }
}

typedef struct TakeColTask {
    const CrTable *src;
    const uint32_t *perm;
    CrTable *dst;
    CrStatus status;
} TakeColTask;

static void take_col_worker(size_t start_col, size_t end_col, size_t worker_id,
                            void *ctx) {
    (void)worker_id;
    TakeColTask *t = (TakeColTask *)ctx;
    for (size_t c = start_col; c < end_col; c++) {
        CrStatus st = cr_column_take(&t->src->cols[c], t->perm, t->src->n_rows,
                                     &t->dst->cols[c]);
        if (st != CR_OK) t->status = st;
    }
}

typedef struct TakeChunkTask {
    const CrColumn *src;
    const uint32_t *perm;
    CrColumn *dst;
    pthread_mutex_t *str_mu;
} TakeChunkTask;

static void take_chunk_worker(size_t start, size_t end, size_t worker_id,
                              void *ctx) {
    (void)worker_id;
    TakeChunkTask *t = (TakeChunkTask *)ctx;
    const CrColumn *src = t->src;
    const uint32_t *perm = t->perm;
    CrColumn *dst = t->dst;
    switch (src->dtype) {
        case CR_TYPE_I64:
        case CR_TYPE_F64:
        case CR_TYPE_TIMESTAMP_US: {
            uint64_t *d = (uint64_t *)dst->data;
            const uint64_t *s = (const uint64_t *)src->data;
            for (size_t i = start; i < end; i++) d[i] = s[perm[i]];
            break;
        }
        case CR_TYPE_I32:
        case CR_TYPE_DATE32: {
            uint32_t *d = (uint32_t *)dst->data;
            const uint32_t *s = (const uint32_t *)src->data;
            for (size_t i = start; i < end; i++) d[i] = s[perm[i]];
            break;
        }
        case CR_TYPE_BOOL: {
            uint8_t *d = (uint8_t *)dst->data;
            const uint8_t *s = (const uint8_t *)src->data;
            for (size_t i = start; i < end; i++) d[i] = s[perm[i]];
            break;
        }
        case CR_TYPE_STR: {
            CrStringView *d = (CrStringView *)dst->data;
            const CrStringView *s = (const CrStringView *)src->data;
            for (size_t i = start; i < end; i++) {
                const CrStringView *sv = &s[perm[i]];
                if (sv->len <= CR_STR_INLINE_MAX) {
                    d[i] = *sv;
                } else {
                    d[i].len = sv->len;
                    memcpy(d[i].prefix, sv->prefix, 4u);
                    pthread_mutex_lock(t->str_mu);
                    d[i].data.ptr = cr_arena_strdup(
                        &dst->storage->str_arena, cr_sv_ptr(sv), sv->len);
                    pthread_mutex_unlock(t->str_mu);
                }
            }
            break;
        }
        default:
            break;
    }
}

CrTable *cr_exec_arrange(const CrTable *in_tbl, size_t n_keys,
                         const CrSortKey *keys, CrError *err) {
    if (!in_tbl || n_keys == 0 || !keys) {
        cr_error_set(err, CR_ERR_INVALID_ARG, "Invalid arrange() arguments");
        return NULL;
    }

    ResolvedSortKey *rkeys =
        (ResolvedSortKey *)calloc(n_keys, sizeof(ResolvedSortKey));
    if (!rkeys) {
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return NULL;
    }
    for (size_t k = 0; k < n_keys; k++) {
        ptrdiff_t idx = cr_table_find_col(in_tbl, keys[k].col_name);
        if (idx < 0) {
            cr_error_set(err, CR_ERR_NOT_FOUND, "Column '%s' not found",
                         keys[k].col_name);
            free(rkeys);
            return NULL;
        }
        rkeys[k].col = &in_tbl->cols[idx];
        rkeys[k].desc = keys[k].desc;
        rkeys[k].na_last = keys[k].na_last;
    }

    if (in_tbl->n_rows <= 1u) {
        free(rkeys);
        return cr_table_shallow_clone(in_tbl);
    }

    size_t n = in_tbl->n_rows;
    uint32_t *perm =
        (uint32_t *)cr_aligned_alloc(CR_SIMD_ALIGN, n * sizeof(uint32_t));
    if (!perm) {
        free(rkeys);
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return NULL;
    }

    CrThreadPool *pool = cr_pool_global();
    bool use_radix = (n_keys == 1u && !rkeys[0].col->validity &&
                      rkeys[0].col->dtype != CR_TYPE_STR &&
                      rkeys[0].col->dtype != CR_TYPE_DICT);

    if (use_radix) {
        RadixItem *items =
            (RadixItem *)cr_aligned_alloc(CR_SIMD_ALIGN, n * sizeof(RadixItem));
        RadixItem *tmp =
            (RadixItem *)cr_aligned_alloc(CR_SIMD_ALIGN, n * sizeof(RadixItem));
        if (!items || !tmp) {
            cr_aligned_free(items);
            cr_aligned_free(tmp);
            cr_aligned_free(perm);
            free(rkeys);
            cr_error_set(err, CR_ERR_OOM, "Out of memory");
            return NULL;
        }

        RadixBuildTask btask = {
            .col = rkeys[0].col, .desc = rkeys[0].desc, .items = items};
        cr_pool_parallel_for(pool, n, CR_MORSEL_SIZE, radix_build_worker,
                             &btask);

        const size_t chunk_sz = CR_MORSEL_SIZE;
        size_t n_chunks = (n + chunk_sz - 1u) / chunk_sz;
        RadixChunkSortTask ctask = {
            .items = items, .tmp = tmp, .n_rows = n, .chunk_size = chunk_sz};
        cr_pool_parallel_for(pool, n_chunks, 1u, radix_chunk_sort_worker,
                             &ctask);

        RadixItem *src_buf = items;
        RadixItem *dst_buf = tmp;
        for (size_t run = chunk_sz; run < n; run *= 2u) {
            size_t n_pairs = (n + 2u * run - 1u) / (2u * run);
            RadixMergePairTask mtask = {.src = src_buf,
                                        .dst = dst_buf,
                                        .n_rows = n,
                                        .run_size = run,
                                        .n_pairs = n_pairs};
            cr_pool_parallel_for(pool, n_pairs, 1u, radix_merge_pair_worker,
                                 &mtask);
            RadixItem *sw = src_buf;
            src_buf = dst_buf;
            dst_buf = sw;
        }

        for (size_t i = 0; i < n; i++) {
            perm[i] = src_buf[i].row;
        }
        cr_aligned_free(items);
        cr_aligned_free(tmp);
    } else {
        uint32_t *tmp =
            (uint32_t *)cr_aligned_alloc(CR_SIMD_ALIGN, n * sizeof(uint32_t));
        if (!tmp) {
            cr_aligned_free(perm);
            free(rkeys);
            cr_error_set(err, CR_ERR_OOM, "Out of memory");
            return NULL;
        }
        for (size_t i = 0; i < n; i++) perm[i] = (uint32_t)i;

        const size_t chunk_sz = 32768u;
        size_t n_chunks = (n + chunk_sz - 1u) / chunk_sz;
        GeneralChunkTask ctask = {.perm = perm,
                                  .tmp = tmp,
                                  .n_rows = n,
                                  .chunk_size = chunk_sz,
                                  .keys = rkeys,
                                  .n_keys = n_keys};
        cr_pool_parallel_for(pool, n_chunks, 1u, general_chunk_worker, &ctask);

        uint32_t *src_buf = perm;
        uint32_t *dst_buf = tmp;
        for (size_t run = chunk_sz; run < n; run *= 2u) {
            size_t n_pairs = (n + 2u * run - 1u) / (2u * run);
            GeneralMergeTask mtask = {.src = src_buf,
                                      .dst = dst_buf,
                                      .n_rows = n,
                                      .run_size = run,
                                      .keys = rkeys,
                                      .n_keys = n_keys};
            cr_pool_parallel_for(pool, n_pairs, 1u, general_merge_worker,
                                 &mtask);
            uint32_t *sw = src_buf;
            src_buf = dst_buf;
            dst_buf = sw;
        }
        if (src_buf != perm) {
            memcpy(perm, src_buf, n * sizeof(uint32_t));
        }
        cr_aligned_free(tmp);
    }

    free(rkeys);

    CrTable *out = cr_table_create(in_tbl->n_cols);
    if (!out) {
        cr_aligned_free(perm);
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return NULL;
    }
    out->n_cols = in_tbl->n_cols;
    out->n_rows = n;

    CrStatus mat_status = CR_OK;
    bool all_fast = (n >= 65536u);
    if (all_fast) {
        for (size_t c = 0; c < in_tbl->n_cols; c++) {
            const CrColumn *sc = &in_tbl->cols[c];
            if (sc->validity || sc->dtype == CR_TYPE_DICT) {
                all_fast = false;
                break;
            }
        }
    }

    if (all_fast) {
        for (size_t c = 0; c < in_tbl->n_cols; c++) {
            const CrColumn *sc = &in_tbl->cols[c];
            mat_status =
                cr_column_init_uninit(&out->cols[c], sc->name, sc->dtype, n);
            if (mat_status != CR_OK) break;
            out->cols[c].len = n;
            out->cols[c].storage->len = n;
            pthread_mutex_t str_mu;
            pthread_mutex_init(&str_mu, NULL);
            TakeChunkTask ctask = {.src = sc,
                                   .perm = perm,
                                   .dst = &out->cols[c],
                                   .str_mu = &str_mu};
            cr_pool_parallel_for(pool, n, 32768u, take_chunk_worker, &ctask);
            pthread_mutex_destroy(&str_mu);
        }
    } else {
        TakeColTask ttask = {
            .src = in_tbl, .perm = perm, .dst = out, .status = CR_OK};
        cr_pool_parallel_for(pool, in_tbl->n_cols, 1u, take_col_worker, &ttask);
        mat_status = ttask.status;
    }
    cr_aligned_free(perm);

    if (mat_status != CR_OK) {
        cr_table_release(out);
        cr_error_set(err, mat_status, "Failed to materialize sorted table");
        return NULL;
    }
    return out;
}
