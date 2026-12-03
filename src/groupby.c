#define _POSIX_C_SOURCE 200809L
#include "plan_internal.h"
#include "crunch/ops.h"
#include "crunch/thread_pool.h"

#include <float.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define CR_NUM_PARTITIONS 64u
#define CR_PART_SHIFT 58u /* top 6 bits of 64-bit hash */

CR_INLINE uint64_t mix64(uint64_t k) {
    k ^= k >> 33;
    k *= 0xff51afd7ed558ccdULL;
    k ^= k >> 33;
    k *= 0xc4ceb9fe1a85ec53ULL;
    k ^= k >> 33;
    return k;
}

CR_INLINE uint64_t hash_bytes(const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    uint64_t h = 0x9e3779b97f4a7c15ULL ^ (len * 0xc6a4a7935bd1e995ULL);
    size_t i = 0;
    while (i + 8u <= len) {
        uint64_t w;
        memcpy(&w, p + i, 8u);
        h ^= mix64(w);
        h = (h << 27) | (h >> 37);
        h = h * 0x52dce729u + 0x38495ab5u;
        i += 8u;
    }
    uint64_t tail = 0;
    for (size_t b = 0; i + b < len; b++) {
        tail |= ((uint64_t)p[i + b]) << (b * 8u);
    }
    h ^= mix64(tail);
    return mix64(h);
}

CR_INLINE uint64_t hash_sv(const CrStringView *sv) {
    size_t len = sv->len;
    const uint8_t *p = (const uint8_t *)cr_sv_ptr(sv);
    if (len == 0u) return 0x9e3779b97f4a7c15ULL;
    if (len <= 4u) {
        uint32_t w = p[0];
        if (len >= 2u) w |= ((uint32_t)p[1]) << 8;
        if (len >= 3u) w |= ((uint32_t)p[2]) << 16;
        if (len == 4u) w |= ((uint32_t)p[3]) << 24;
        return mix64((uint64_t)w ^ ((uint64_t)len * 0xc6a4a7935bd1e995ULL));
    }
    if (len <= 8u) {
        uint32_t lo;
        memcpy(&lo, p, 4u);
        uint64_t w = (uint64_t)lo | (((uint64_t)p[4]) << 32);
        if (len >= 6u) w |= ((uint64_t)p[5]) << 40;
        if (len >= 7u) w |= ((uint64_t)p[6]) << 48;
        if (len == 8u) w |= ((uint64_t)p[7]) << 56;
        return mix64(w ^ ((uint64_t)len * 0xc6a4a7935bd1e995ULL));
    }
    return hash_bytes(p, len);
}

CR_INLINE bool sv_eq(const CrStringView *a, const CrStringView *b) {
    if (a->len != b->len) return false;
    if (a->len == 0u) return true;
    if (a->len <= 4u) return memcmp(a->prefix, b->prefix, a->len) == 0;
    if (memcmp(a->prefix, b->prefix, 4u) != 0) return false;
    if (a->len <= CR_STR_INLINE_MAX) {
        return memcmp(a->data.inline_tail, b->data.inline_tail, a->len - 4u) == 0;
    }
    return memcmp(a->data.ptr, b->data.ptr, a->len) == 0;
}

static uint64_t hash_cell(const CrColumn *col, size_t row) {
    if (!cr_column_is_valid(col, row)) {
        return 0x517cc1b727220a95ULL;
    }
    switch (col->dtype) {
        case CR_TYPE_I64:
        case CR_TYPE_TIMESTAMP_US:
            return mix64((uint64_t)((const int64_t *)col->data)[row]);
        case CR_TYPE_I32:
        case CR_TYPE_DATE32:
        case CR_TYPE_DICT:
            return mix64((uint64_t)((const int32_t *)col->data)[row]);
        case CR_TYPE_F64: {
            double d = ((const double *)col->data)[row];
            if (d == 0.0) d = 0.0;
            uint64_t u;
            memcpy(&u, &d, 8u);
            return mix64(u);
        }
        case CR_TYPE_BOOL:
            return mix64((uint64_t)(((const uint8_t *)col->data)[row] != 0));
        case CR_TYPE_STR:
            return hash_sv(&((const CrStringView *)col->data)[row]);
    }
    return 0;
}

static bool cells_equal(const CrColumn *col, size_t r1, size_t r2) {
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
        case CR_TYPE_F64: {
            double a = ((const double *)col->data)[r1];
            double b = ((const double *)col->data)[r2];
            if (isnan(a) && isnan(b)) return true;
            return a == b;
        }
        case CR_TYPE_BOOL:
            return (((const uint8_t *)col->data)[r1] != 0) ==
                   (((const uint8_t *)col->data)[r2] != 0);
        case CR_TYPE_STR: {
            const CrStringView *a = &((const CrStringView *)col->data)[r1];
            const CrStringView *b = &((const CrStringView *)col->data)[r2];
            if (a->len != b->len) return false;
            if (memcmp(a->prefix, b->prefix, 4u) != 0) return false;
            if (a->len <= 4u) return true;
            return memcmp(cr_sv_ptr(a), cr_sv_ptr(b), a->len) == 0;
        }
    }
    return false;
}

static bool keys_equal(const CrColumn *const *cols, size_t n_cols, size_t r1,
                       size_t r2) {
    for (size_t c = 0; c < n_cols; c++) {
        if (!cells_equal(cols[c], r1, r2)) return false;
    }
    return true;
}

CR_INLINE uint64_t hash_row_keys(const CrColumn *const *key_cols, size_t n_keys,
                                 size_t r) {
    if (n_keys == 1u) {
        return hash_cell(key_cols[0], r);
    }
    uint64_t h = 0x9e3779b97f4a7c15ULL;
    for (size_t k = 0; k < n_keys; k++) {
        h ^= hash_cell(key_cols[k], r);
        h = mix64(h);
    }
    return h;
}

typedef struct HashRowsTask {
    const CrColumn *const *key_cols;
    size_t n_keys;
    const uint32_t *sel;
    uint64_t *hashes;
} HashRowsTask;

static void hash_rows_worker(size_t start, size_t end, size_t worker_id,
                             void *ctx) {
    (void)worker_id;
    HashRowsTask *t = (HashRowsTask *)ctx;
    const uint32_t *sel = t->sel;
    if (t->n_keys == 1u) {
        const CrColumn *c = t->key_cols[0];
        if (!c->validity && c->dtype == CR_TYPE_I64) {
            const int64_t *vals = (const int64_t *)c->data;
            if (!sel) {
                for (size_t r = start; r < end; r++) {
                    t->hashes[r] = mix64((uint64_t)vals[r]);
                }
            } else {
                for (size_t i = start; i < end; i++) {
                    t->hashes[i] = mix64((uint64_t)vals[sel[i]]);
                }
            }
            return;
        }
        if (!c->validity &&
            (c->dtype == CR_TYPE_DICT || c->dtype == CR_TYPE_I32)) {
            const int32_t *vals = (const int32_t *)c->data;
            if (!sel) {
                for (size_t r = start; r < end; r++) {
                    t->hashes[r] = mix64((uint64_t)vals[r]);
                }
            } else {
                for (size_t i = start; i < end; i++) {
                    t->hashes[i] = mix64((uint64_t)vals[sel[i]]);
                }
            }
            return;
        }
        for (size_t i = start; i < end; i++) {
            size_t r = sel ? sel[i] : i;
            t->hashes[i] = hash_cell(c, r);
        }
        return;
    }

    for (size_t i = start; i < end; i++) {
        size_t r = sel ? sel[i] : i;
        uint64_t h = 0x9e3779b97f4a7c15ULL;
        for (size_t k = 0; k < t->n_keys; k++) {
            h ^= hash_cell(t->key_cols[k], r);
            h = mix64(h);
        }
        t->hashes[i] = h;
    }
}

typedef struct PartitionEntry {
    uint64_t hash;
    uint32_t row;
} PartitionEntry;

typedef struct PartitionPlan {
    size_t n_chunks;
    size_t chunk_size;
    size_t *hist; /* n_chunks * CR_NUM_PARTITIONS */
    const uint64_t *hashes;
    const uint32_t *sel;
    size_t n_rows;
    PartitionEntry *entries;
    size_t part_offsets[CR_NUM_PARTITIONS + 1u];
} PartitionPlan;

static void part_count_worker(size_t start_chunk, size_t end_chunk,
                              size_t worker_id, void *ctx) {
    (void)worker_id;
    PartitionPlan *pp = (PartitionPlan *)ctx;
    for (size_t c = start_chunk; c < end_chunk; c++) {
        size_t s = c * pp->chunk_size;
        size_t e = s + pp->chunk_size;
        if (e > pp->n_rows) e = pp->n_rows;
        size_t *h = pp->hist + c * CR_NUM_PARTITIONS;
        for (size_t r = s; r < e; r++) {
            size_t p = (size_t)(pp->hashes[r] >> CR_PART_SHIFT);
            h[p]++;
        }
    }
}

static void part_scatter_worker(size_t start_chunk, size_t end_chunk,
                                size_t worker_id, void *ctx) {
    (void)worker_id;
    PartitionPlan *pp = (PartitionPlan *)ctx;
    for (size_t c = start_chunk; c < end_chunk; c++) {
        size_t s = c * pp->chunk_size;
        size_t e = s + pp->chunk_size;
        if (e > pp->n_rows) e = pp->n_rows;
        size_t *offs = pp->hist + c * CR_NUM_PARTITIONS;
        for (size_t r = s; r < e; r++) {
            uint64_t hv = pp->hashes[r];
            size_t p = (size_t)(hv >> CR_PART_SHIFT);
            size_t dst = offs[p]++;
            pp->entries[dst].hash = hv;
            pp->entries[dst].row = pp->sel ? pp->sel[r] : (uint32_t)r;
        }
    }
}

static CrStatus build_partitions_sel(const CrColumn *const *key_cols,
                                     size_t n_keys, const uint32_t *sel,
                                     size_t n_rows, PartitionPlan *pp,
                                     CrError *err) {
    memset(pp, 0, sizeof(*pp));
    pp->n_rows = n_rows;
    pp->sel = sel;
    if (n_rows == 0) return CR_OK;

    uint64_t *hashes =
        (uint64_t *)cr_aligned_alloc(CR_SIMD_ALIGN, n_rows * sizeof(uint64_t));
    if (!hashes) {
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return CR_ERR_OOM;
    }

    CrThreadPool *pool = cr_pool_global();
    HashRowsTask htask = {
        .key_cols = key_cols, .n_keys = n_keys, .sel = sel, .hashes = hashes};
    cr_pool_parallel_for(pool, n_rows, CR_MORSEL_SIZE, hash_rows_worker,
                         &htask);

    const size_t chunk_sz = CR_MORSEL_SIZE;
    size_t n_chunks = (n_rows + chunk_sz - 1u) / chunk_sz;
    size_t *hist =
        (size_t *)calloc(n_chunks * CR_NUM_PARTITIONS, sizeof(size_t));
    PartitionEntry *entries = (PartitionEntry *)cr_aligned_alloc(
        CR_SIMD_ALIGN, n_rows * sizeof(PartitionEntry));
    if (!hist || !entries) {
        cr_aligned_free(hashes);
        free(hist);
        cr_aligned_free(entries);
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return CR_ERR_OOM;
    }

    pp->n_chunks = n_chunks;
    pp->chunk_size = chunk_sz;
    pp->hist = hist;
    pp->hashes = hashes;
    pp->entries = entries;

    cr_pool_parallel_for(pool, n_chunks, 1u, part_count_worker, pp);

    /* Prefix sum per partition across chunks */
    size_t total = 0;
    for (size_t p = 0; p < CR_NUM_PARTITIONS; p++) {
        pp->part_offsets[p] = total;
        for (size_t c = 0; c < n_chunks; c++) {
            size_t cnt = hist[c * CR_NUM_PARTITIONS + p];
            hist[c * CR_NUM_PARTITIONS + p] = total;
            total += cnt;
        }
    }
    pp->part_offsets[CR_NUM_PARTITIONS] = total;

    cr_pool_parallel_for(pool, n_chunks, 1u, part_scatter_worker, pp);

    cr_aligned_free(hashes);
    pp->hashes = NULL;
    free(hist);
    pp->hist = NULL;
    return CR_OK;
}

static CrStatus build_partitions(const CrColumn *const *key_cols, size_t n_keys,
                                 size_t n_rows, PartitionPlan *pp,
                                 CrError *err) {
    return build_partitions_sel(key_cols, n_keys, NULL, n_rows, pp, err);
}

static void destroy_partitions(PartitionPlan *pp) {
    cr_aligned_free(pp->entries);
    free(pp->hist);
    memset(pp, 0, sizeof(*pp));
}

/* ---- distinct() ---- */

typedef struct DistinctPartTask {
    const PartitionPlan *pp;
    const CrColumn *const *key_cols;
    size_t n_keys;
    uint32_t *part_rows[CR_NUM_PARTITIONS];
    size_t part_counts[CR_NUM_PARTITIONS];
    CrStatus status;
} DistinctPartTask;

static void distinct_part_worker(size_t start_p, size_t end_p, size_t worker_id,
                                 void *ctx) {
    (void)worker_id;
    DistinctPartTask *t = (DistinctPartTask *)ctx;
    for (size_t p = start_p; p < end_p; p++) {
        size_t s = t->pp->part_offsets[p];
        size_t e = t->pp->part_offsets[p + 1u];
        size_t n = e - s;
        if (n == 0) continue;

        size_t ht_cap = 16u;
        while (ht_cap < n * 2u) ht_cap *= 2u;
        uint32_t *ht = (uint32_t *)malloc(ht_cap * sizeof(uint32_t));
        uint32_t *out = (uint32_t *)malloc(n * sizeof(uint32_t));
        if (!ht || !out) {
            free(ht);
            free(out);
            t->status = CR_ERR_OOM;
            continue;
        }
        memset(ht, 0xFF, ht_cap * sizeof(uint32_t));
        size_t mask = ht_cap - 1u;
        size_t uniq = 0;

        for (size_t i = s; i < e; i++) {
            uint64_t hv = t->pp->entries[i].hash;
            uint32_t r = t->pp->entries[i].row;
            size_t slot = (size_t)hv & mask;
            bool dup = false;
            while (ht[slot] != UINT32_MAX) {
                uint32_t existing_r = ht[slot];
                if (keys_equal(t->key_cols, t->n_keys, existing_r, r)) {
                    /* Keep smallest original row index for first-occurrence order */
                    if (r < existing_r) ht[slot] = r;
                    dup = true;
                    break;
                }
                slot = (slot + 1u) & mask;
            }
            if (!dup) {
                ht[slot] = r;
            }
        }
        for (size_t slot = 0; slot < ht_cap; slot++) {
            if (ht[slot] != UINT32_MAX) {
                out[uniq++] = ht[slot];
            }
        }
        free(ht);
        t->part_rows[p] = out;
        t->part_counts[p] = uniq;
    }
}

static int cmp_u32(const void *a, const void *b) {
    uint32_t x = *(const uint32_t *)a;
    uint32_t y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

CrTable *cr_exec_distinct(const CrTable *in_tbl, size_t n_cols,
                          char *const *cols, CrError *err) {
    if (!in_tbl) {
        cr_error_set(err, CR_ERR_INVALID_ARG, "NULL table in distinct()");
        return NULL;
    }
    size_t n_keys = n_cols > 0 ? n_cols : in_tbl->n_cols;
    if (n_keys == 0 || in_tbl->n_rows <= 1u) {
        return cr_table_shallow_clone(in_tbl);
    }

    const CrColumn **key_cols =
        (const CrColumn **)calloc(n_keys, sizeof(CrColumn *));
    if (!key_cols) {
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return NULL;
    }
    for (size_t k = 0; k < n_keys; k++) {
        if (n_cols == 0) {
            key_cols[k] = &in_tbl->cols[k];
        } else {
            ptrdiff_t idx = cr_table_find_col(in_tbl, cols[k]);
            if (idx < 0) {
                cr_error_set(err, CR_ERR_NOT_FOUND, "Column '%s' not found",
                             cols[k]);
                free(key_cols);
                return NULL;
            }
            key_cols[k] = &in_tbl->cols[idx];
        }
    }

    PartitionPlan pp;
    if (build_partitions(key_cols, n_keys, in_tbl->n_rows, &pp, err) != CR_OK) {
        free(key_cols);
        return NULL;
    }

    DistinctPartTask dtask;
    memset(&dtask, 0, sizeof(dtask));
    dtask.pp = &pp;
    dtask.key_cols = key_cols;
    dtask.n_keys = n_keys;
    dtask.status = CR_OK;

    cr_pool_parallel_for(cr_pool_global(), CR_NUM_PARTITIONS, 1u,
                         distinct_part_worker, &dtask);

    size_t total_uniq = 0;
    for (size_t p = 0; p < CR_NUM_PARTITIONS; p++) {
        total_uniq += dtask.part_counts[p];
    }

    uint32_t *rows = NULL;
    if (dtask.status == CR_OK && total_uniq > 0) {
        rows = (uint32_t *)malloc(total_uniq * sizeof(uint32_t));
        if (!rows) dtask.status = CR_ERR_OOM;
    }
    size_t pos = 0;
    for (size_t p = 0; p < CR_NUM_PARTITIONS; p++) {
        if (dtask.status == CR_OK && dtask.part_counts[p] > 0) {
            memcpy(rows + pos, dtask.part_rows[p],
                   dtask.part_counts[p] * sizeof(uint32_t));
            pos += dtask.part_counts[p];
        }
        free(dtask.part_rows[p]);
    }
    destroy_partitions(&pp);
    free(key_cols);

    if (dtask.status != CR_OK) {
        free(rows);
        cr_error_set(err, dtask.status, "distinct() failed");
        return NULL;
    }

    if (total_uniq > 1u) {
        qsort(rows, total_uniq, sizeof(uint32_t), cmp_u32);
    }

    CrTable *out = cr_table_create(in_tbl->n_cols);
    if (!out) {
        free(rows);
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return NULL;
    }
    for (size_t c = 0; c < in_tbl->n_cols; c++) {
        CrColumn taken;
        if (cr_column_take(&in_tbl->cols[c], rows, total_uniq, &taken) !=
            CR_OK) {
            free(rows);
            cr_table_release(out);
            cr_error_set(err, CR_ERR_OOM, "Out of memory");
            return NULL;
        }
        cr_table_add_column_move(out, &taken);
    }
    free(rows);
    return out;
}

/* ---- summarise() ---- */

typedef struct AggState {
    uint64_t count_all;
    uint64_t count_valid;
    double sum;
    double mean;
    double m2;
    double dmin;
    double dmax;
    int64_t isum;
    int64_t imin;
    int64_t imax;
    /* Buffers for holistic aggregates (n_distinct, median, quantile) */
    double *samples;
    size_t n_samples;
    size_t cap_samples;
    uint32_t *row_ids;
    size_t n_row_ids;
    size_t cap_row_ids;
} AggState;

static void agg_state_init(AggState *st) {
    memset(st, 0, sizeof(*st));
    st->dmin = DBL_MAX;
    st->dmax = -DBL_MAX;
    st->imin = INT64_MAX;
    st->imax = INT64_MIN;
}

static void agg_state_destroy(AggState *st) {
    free(st->samples);
    free(st->row_ids);
}

static double read_numeric(const CrColumn *col, size_t row, bool *valid) {
    if (!cr_column_is_valid(col, row)) {
        *valid = false;
        return 0.0;
    }
    *valid = true;
    switch (col->dtype) {
        case CR_TYPE_F64:
            return ((const double *)col->data)[row];
        case CR_TYPE_I64:
        case CR_TYPE_TIMESTAMP_US:
            return (double)((const int64_t *)col->data)[row];
        case CR_TYPE_I32:
        case CR_TYPE_DATE32:
            return (double)((const int32_t *)col->data)[row];
        case CR_TYPE_BOOL:
            return (double)(((const uint8_t *)col->data)[row] != 0);
        default:
            *valid = false;
            return 0.0;
    }
}

static CrStatus agg_state_update(AggState *st, const CrAgg *agg,
                                 const CrColumn *col, size_t row) {
    st->count_all++;
    if (agg->kind == CR_AGG_COUNT) return CR_OK;

    if (agg->kind == CR_AGG_N_DISTINCT) {
        if (st->n_row_ids == st->cap_row_ids) {
            size_t nc = st->cap_row_ids ? st->cap_row_ids * 2u : 16u;
            uint32_t *nb = (uint32_t *)realloc(st->row_ids, nc * sizeof(uint32_t));
            if (!nb) return CR_ERR_OOM;
            st->row_ids = nb;
            st->cap_row_ids = nc;
        }
        st->row_ids[st->n_row_ids++] = (uint32_t)row;
        return CR_OK;
    }

    bool valid = false;
    double val = read_numeric(col, row, &valid);
    if (!valid) return CR_OK;
    st->count_valid++;

    if (col->dtype == CR_TYPE_I64 &&
        (agg->kind == CR_AGG_SUM || agg->kind == CR_AGG_MIN ||
         agg->kind == CR_AGG_MAX)) {
        int64_t iv = ((const int64_t *)col->data)[row];
        st->isum += iv;
        if (iv < st->imin) st->imin = iv;
        if (iv > st->imax) st->imax = iv;
    }

    switch (agg->kind) {
        case CR_AGG_SUM:
        case CR_AGG_MEAN:
            st->sum += val;
            break;
        case CR_AGG_MIN:
            if (val < st->dmin) st->dmin = val;
            break;
        case CR_AGG_MAX:
            if (val > st->dmax) st->dmax = val;
            break;
        case CR_AGG_VAR:
        case CR_AGG_SD: {
            st->sum += val;
            double delta = val - st->mean;
            st->mean += delta / (double)st->count_valid;
            double delta2 = val - st->mean;
            st->m2 += delta * delta2;
            break;
        }
        case CR_AGG_MEDIAN:
        case CR_AGG_QUANTILE: {
            if (st->n_samples == st->cap_samples) {
                size_t nc = st->cap_samples ? st->cap_samples * 2u : 16u;
                double *nb = (double *)realloc(st->samples, nc * sizeof(double));
                if (!nb) return CR_ERR_OOM;
                st->samples = nb;
                st->cap_samples = nc;
            }
            st->samples[st->n_samples++] = val;
            break;
        }
        default:
            break;
    }
    return CR_OK;
}

typedef struct AggFastExpr {
    bool has_expr;
    CrExprKind op;
    const CrColumn *lhs;
    const CrColumn *rhs;
    double rhs_lit;
    bool rhs_is_lit;
    CrDType out_dtype;
} AggFastExpr;

CR_INLINE double eval_fast_expr_f64(const AggFastExpr *fe, size_t r) {
    double lv = (fe->lhs->dtype == CR_TYPE_F64)
                    ? ((const double *)fe->lhs->data)[r]
                    : (double)((const int64_t *)fe->lhs->data)[r];
    double rv = fe->rhs_is_lit
                    ? fe->rhs_lit
                    : ((fe->rhs->dtype == CR_TYPE_F64)
                           ? ((const double *)fe->rhs->data)[r]
                           : (double)((const int64_t *)fe->rhs->data)[r]);
    switch (fe->op) {
        case CR_EXPR_ADD: return lv + rv;
        case CR_EXPR_SUB: return lv - rv;
        case CR_EXPR_MUL: return lv * rv;
        default: return lv / rv;
    }
}

CR_INLINE int64_t eval_fast_expr_i64(const AggFastExpr *fe, size_t r) {
    int64_t lv = ((const int64_t *)fe->lhs->data)[r];
    int64_t rv = fe->rhs_is_lit ? (int64_t)fe->rhs_lit
                                : ((const int64_t *)fe->rhs->data)[r];
    switch (fe->op) {
        case CR_EXPR_ADD: return lv + rv;
        case CR_EXPR_SUB: return lv - rv;
        default: return lv * rv;
    }
}

static CrStatus agg_state_update_val(AggState *st, const CrAgg *agg,
                                     const AggFastExpr *fe, size_t row) {
    st->count_all++;
    if (agg->kind == CR_AGG_COUNT) return CR_OK;
    st->count_valid++;
    if (fe->out_dtype == CR_TYPE_I64 &&
        (agg->kind == CR_AGG_SUM || agg->kind == CR_AGG_MIN ||
         agg->kind == CR_AGG_MAX)) {
        int64_t iv = eval_fast_expr_i64(fe, row);
        st->isum += iv;
        if (iv < st->imin) st->imin = iv;
        if (iv > st->imax) st->imax = iv;
    }
    double val = eval_fast_expr_f64(fe, row);
    switch (agg->kind) {
        case CR_AGG_SUM:
        case CR_AGG_MEAN:
            st->sum += val;
            break;
        case CR_AGG_MIN:
            if (val < st->dmin) st->dmin = val;
            break;
        case CR_AGG_MAX:
            if (val > st->dmax) st->dmax = val;
            break;
        case CR_AGG_VAR:
        case CR_AGG_SD: {
            st->sum += val;
            double delta = val - st->mean;
            st->mean += delta / (double)st->count_valid;
            double delta2 = val - st->mean;
            st->m2 += delta * delta2;
            break;
        }
        default:
            break;
    }
    return CR_OK;
}

static int cmp_f64(const void *a, const void *b) {
    double x = *(const double *)a;
    double y = *(const double *)b;
    return (x > y) - (x < y);
}

static size_t count_distinct_rows(const CrColumn *col, const uint32_t *rows,
                                  size_t n) {
    if (n == 0) return 0;
    size_t cap = 16u;
    while (cap < n * 2u) cap *= 2u;
    uint32_t *ht = (uint32_t *)malloc(cap * sizeof(uint32_t));
    if (!ht) return 0;
    memset(ht, 0xFF, cap * sizeof(uint32_t));
    size_t mask = cap - 1u;
    size_t uniq = 0;

    for (size_t i = 0; i < n; i++) {
        uint32_t r = rows[i];
        if (!cr_column_is_valid(col, r)) continue;
        uint64_t hv = hash_cell(col, r);
        size_t slot = (size_t)hv & mask;
        bool found = false;
        while (ht[slot] != UINT32_MAX) {
            if (cells_equal(col, ht[slot], r)) {
                found = true;
                break;
            }
            slot = (slot + 1u) & mask;
        }
        if (!found) {
            ht[slot] = r;
            uniq++;
        }
    }
    free(ht);
    return uniq;
}

static void agg_finalize_cell(AggState *st, const CrAgg *agg,
                              const CrColumn *src_col, CrColumn *dst_col,
                              size_t dst_row) {
    if (agg->kind == CR_AGG_COUNT) {
        ((int64_t *)dst_col->data)[dst_row] = (int64_t)st->count_all;
        return;
    }
    if (agg->kind == CR_AGG_N_DISTINCT) {
        size_t nd = count_distinct_rows(src_col, st->row_ids, st->n_row_ids);
        ((int64_t *)dst_col->data)[dst_row] = (int64_t)nd;
        return;
    }
    if (dst_col->dtype == CR_TYPE_I64) {
        if (st->count_valid == 0 && agg->kind != CR_AGG_SUM) {
            cr_column_set_null(dst_col, dst_row, true);
            return;
        }
        if (agg->kind == CR_AGG_SUM) ((int64_t *)dst_col->data)[dst_row] = st->isum;
        else if (agg->kind == CR_AGG_MIN) ((int64_t *)dst_col->data)[dst_row] = st->imin;
        else ((int64_t *)dst_col->data)[dst_row] = st->imax;
        return;
    }

    if (st->count_valid == 0 && agg->kind != CR_AGG_SUM) {
        cr_column_set_null(dst_col, dst_row, true);
        return;
    }

    double res = 0.0;
    switch (agg->kind) {
        case CR_AGG_SUM:
            res = st->sum;
            break;
        case CR_AGG_MEAN:
            res = st->sum / (double)st->count_valid;
            break;
        case CR_AGG_MIN:
            res = st->dmin;
            break;
        case CR_AGG_MAX:
            res = st->dmax;
            break;
        case CR_AGG_VAR:
            if (st->count_valid < 2u) {
                cr_column_set_null(dst_col, dst_row, true);
                return;
            }
            res = st->m2 / (double)(st->count_valid - 1u);
            break;
        case CR_AGG_SD:
            if (st->count_valid < 2u) {
                cr_column_set_null(dst_col, dst_row, true);
                return;
            }
            res = sqrt(st->m2 / (double)(st->count_valid - 1u));
            break;
        case CR_AGG_MEDIAN:
        case CR_AGG_QUANTILE: {
            if (st->n_samples == 0) {
                cr_column_set_null(dst_col, dst_row, true);
                return;
            }
            qsort(st->samples, st->n_samples, sizeof(double), cmp_f64);
            double p = (agg->kind == CR_AGG_MEDIAN) ? 0.5 : agg->param;
            if (p < 0.0) p = 0.0;
            if (p > 1.0) p = 1.0;
            double idx = p * (double)(st->n_samples - 1u);
            size_t lo = (size_t)floor(idx);
            size_t hi = (size_t)ceil(idx);
            double frac = idx - (double)lo;
            res = st->samples[lo] * (1.0 - frac) + st->samples[hi] * frac;
            break;
        }
        default:
            break;
    }
    ((double *)dst_col->data)[dst_row] = res;
}


#define CR_PREAGG_CAP 8192u
#define CR_PREAGG_BATCH 2048u

typedef struct PartGroup {
    uint32_t rep_row;
    AggState *aggs; /* array of n_aggs */
} PartGroup;

typedef enum PreAggKeyMode {
    PK_GENERIC = 0,
    PK_I64_1 = 1,
    PK_I32_1 = 2,
    PK_STR_1 = 3,
    PK_I64_2 = 4,
    PK_STR_I64 = 5
} PreAggKeyMode;

typedef struct HtSlot {
    uint32_t gid;
    uint32_t hash32;
} HtSlot;

typedef struct ColAggPlan {
    bool active;
    bool need_cnt;
    bool need_val;
    bool is_i64;
    bool is_var_sd;
    int sum_src;
    int cnt_src;
} ColAggPlan;

typedef struct ColAcc {
    uint64_t *cnt;
    double *dval;
    int64_t *ival;
    double *dmean;
    double *dm2;
} ColAcc;

typedef struct PreAggWorkerState {
    uint32_t *rep_rows;
    uint64_t *hashes;
    ColAcc *accs;
    size_t n_groups;
    bool overflow;
    bool oom;
} PreAggWorkerState;

typedef struct PreAggTask {
    const CrColumn *const *key_cols;
    size_t n_keys;
    PreAggKeyMode key_mode;
    size_t str_key_idx;
    size_t int_key_idx;
    const uint32_t *sel;
    size_t n_rows;
    size_t n_workers;
    size_t n_aggs;
    const CrAgg *aggs;
    const CrColumn *const *agg_cols;
    const AggFastExpr *fast_exprs;
    const ColAggPlan *plans;
    PreAggWorkerState *wstates;
} PreAggTask;

static void hash_col_batch(const CrColumn *col, const uint32_t *rsel,
                           size_t base_r, size_t bn, uint64_t *out,
                           bool is_first) {
    if (!col->validity) {
        if (col->dtype == CR_TYPE_I64 || col->dtype == CR_TYPE_TIMESTAMP_US) {
            const int64_t *vals = (const int64_t *)col->data;
            if (!rsel) {
                const int64_t *vp = vals + base_r;
                if (is_first) {
                    for (size_t i = 0; i < bn; i++) out[i] = mix64((uint64_t)vp[i]);
                } else {
                    for (size_t i = 0; i < bn; i++) {
                        out[i] = mix64(out[i] ^ mix64((uint64_t)vp[i]));
                    }
                }
            } else {
                if (is_first) {
                    for (size_t i = 0; i < bn; i++) {
                        out[i] = mix64((uint64_t)vals[rsel[i]]);
                    }
                } else {
                    for (size_t i = 0; i < bn; i++) {
                        out[i] = mix64(out[i] ^ mix64((uint64_t)vals[rsel[i]]));
                    }
                }
            }
            return;
        }
        if (col->dtype == CR_TYPE_I32 || col->dtype == CR_TYPE_DATE32 ||
            col->dtype == CR_TYPE_DICT) {
            const int32_t *vals = (const int32_t *)col->data;
            if (!rsel) {
                const int32_t *vp = vals + base_r;
                if (is_first) {
                    for (size_t i = 0; i < bn; i++) out[i] = mix64((uint64_t)vp[i]);
                } else {
                    for (size_t i = 0; i < bn; i++) {
                        out[i] = mix64(out[i] ^ mix64((uint64_t)vp[i]));
                    }
                }
            } else {
                if (is_first) {
                    for (size_t i = 0; i < bn; i++) {
                        out[i] = mix64((uint64_t)vals[rsel[i]]);
                    }
                } else {
                    for (size_t i = 0; i < bn; i++) {
                        out[i] = mix64(out[i] ^ mix64((uint64_t)vals[rsel[i]]));
                    }
                }
            }
            return;
        }
        if (col->dtype == CR_TYPE_STR) {
            const CrStringView *svs = (const CrStringView *)col->data;
            if (!rsel) {
                const CrStringView *sp = svs + base_r;
                if (is_first) {
                    for (size_t i = 0; i < bn; i++) out[i] = hash_sv(&sp[i]);
                } else {
                    for (size_t i = 0; i < bn; i++) {
                        out[i] = mix64(out[i] ^ hash_sv(&sp[i]));
                    }
                }
            } else {
                if (is_first) {
                    for (size_t i = 0; i < bn; i++) out[i] = hash_sv(&svs[rsel[i]]);
                } else {
                    for (size_t i = 0; i < bn; i++) {
                        out[i] = mix64(out[i] ^ hash_sv(&svs[rsel[i]]));
                    }
                }
            }
            return;
        }
    }
    for (size_t i = 0; i < bn; i++) {
        size_t r = rsel ? rsel[i] : (base_r + i);
        uint64_t h = hash_cell(col, r);
        out[i] = is_first ? h : mix64(out[i] ^ h);
    }
}

CR_INLINE int64_t read_int_key(const CrColumn *col, size_t r) {
    if (col->dtype == CR_TYPE_I64 || col->dtype == CR_TYPE_TIMESTAMP_US) {
        return ((const int64_t *)col->data)[r];
    }
    if (col->dtype == CR_TYPE_I32 || col->dtype == CR_TYPE_DATE32 ||
        col->dtype == CR_TYPE_DICT) {
        return (int64_t)((const int32_t *)col->data)[r];
    }
    return (int64_t)(((const uint8_t *)col->data)[r] != 0);
}

static void free_col_accs(ColAcc *accs, size_t n_aggs) {
    if (!accs) return;
    for (size_t a = 0; a < n_aggs; a++) {
        free(accs[a].cnt);
        free(accs[a].dval);
        free(accs[a].ival);
        free(accs[a].dmean);
        free(accs[a].dm2);
    }
    free(accs);
}

static bool alloc_grow_accs(ColAcc *accs, const ColAggPlan *plans, size_t n_aggs,
                            size_t new_cap) {
    for (size_t a = 0; a < n_aggs; a++) {
        const ColAggPlan *pl = &plans[a];
        if (!pl->active) continue;
        if (pl->need_cnt) {
            uint64_t *nc = (uint64_t *)realloc(accs[a].cnt, new_cap * sizeof(uint64_t));
            if (!nc) return false;
            accs[a].cnt = nc;
        }
        if (pl->need_val) {
            if (pl->is_i64) {
                int64_t *ni = (int64_t *)realloc(accs[a].ival, new_cap * sizeof(int64_t));
                if (!ni) return false;
                accs[a].ival = ni;
            } else {
                double *nd = (double *)realloc(accs[a].dval, new_cap * sizeof(double));
                if (!nd) return false;
                accs[a].dval = nd;
                if (pl->is_var_sd) {
                    double *nm = (double *)realloc(accs[a].dmean, new_cap * sizeof(double));
                    double *nm2 = (double *)realloc(accs[a].dm2, new_cap * sizeof(double));
                    if (!nm || !nm2) {
                        if (nm) accs[a].dmean = nm;
                        if (nm2) accs[a].dm2 = nm2;
                        return false;
                    }
                    accs[a].dmean = nm;
                    accs[a].dm2 = nm2;
                }
            }
        }
    }
    return true;
}

static void init_acc_group(ColAcc *accs, const ColAggPlan *plans,
                           const CrAgg *aggs, size_t n_aggs, size_t gid) {
    for (size_t a = 0; a < n_aggs; a++) {
        const ColAggPlan *pl = &plans[a];
        if (!pl->active) continue;
        if (pl->need_cnt) accs[a].cnt[gid] = 0u;
        if (!pl->need_val) continue;
        CrAggKind k = aggs[a].kind;
        if (pl->is_i64) {
            accs[a].ival[gid] =
                (k == CR_AGG_MIN) ? INT64_MAX
                                  : ((k == CR_AGG_MAX) ? INT64_MIN : 0);
        } else {
            accs[a].dval[gid] =
                (k == CR_AGG_MIN) ? DBL_MAX
                                  : ((k == CR_AGG_MAX) ? -DBL_MAX : 0.0);
            if (pl->is_var_sd) {
                accs[a].dmean[gid] = 0.0;
                accs[a].dm2[gid] = 0.0;
            }
        }
    }
}

static void update_acc_batch(ColAcc *accs, const ColAggPlan *plans,
                             const CrAgg *aggs, const CrColumn *const *agg_cols,
                             const AggFastExpr *fast_exprs, size_t n_aggs,
                             const uint32_t *gids, const uint32_t *rsel,
                             size_t base_r, size_t bn) {
    for (size_t a = 0; a < n_aggs; a++) {
        const ColAggPlan *pl = &plans[a];
        if (!pl->active) continue;
        CrAggKind kind = aggs[a].kind;
        if (kind == CR_AGG_COUNT) {
            uint64_t * restrict cnt = accs[a].cnt;
            for (size_t i = 0; i < bn; i++) cnt[gids[i]]++;
            continue;
        }
        if (fast_exprs && fast_exprs[a].has_expr) {
            const AggFastExpr *fe = &fast_exprs[a];
            if (pl->is_i64) {
                int64_t * restrict iv = accs[a].ival;
                for (size_t i = 0; i < bn; i++) {
                    size_t r = rsel ? rsel[i] : (base_r + i);
                    int64_t v = eval_fast_expr_i64(fe, r);
                    uint32_t g = gids[i];
                    if (kind == CR_AGG_SUM) iv[g] += v;
                    else if (kind == CR_AGG_MIN) { if (v < iv[g]) iv[g] = v; }
                    else if (kind == CR_AGG_MAX) { if (v > iv[g]) iv[g] = v; }
                }
            } else {
                double * restrict dv = accs[a].dval;
                uint64_t * restrict cnt = pl->need_cnt ? accs[a].cnt : NULL;
                for (size_t i = 0; i < bn; i++) {
                    size_t r = rsel ? rsel[i] : (base_r + i);
                    double v = eval_fast_expr_f64(fe, r);
                    uint32_t g = gids[i];
                    if (cnt) cnt[g]++;
                    if (kind == CR_AGG_SUM || kind == CR_AGG_MEAN) dv[g] += v;
                    else if (kind == CR_AGG_MIN) { if (v < dv[g]) dv[g] = v; }
                    else if (kind == CR_AGG_MAX) { if (v > dv[g]) dv[g] = v; }
                    else {
                        dv[g] += v;
                        uint64_t c = cnt[g];
                        double d1 = v - accs[a].dmean[g];
                        accs[a].dmean[g] += d1 / (double)c;
                        double d2 = v - accs[a].dmean[g];
                        accs[a].dm2[g] += d1 * d2;
                    }
                }
            }
            continue;
        }

        const CrColumn *col = agg_cols[a];
        if (!col->validity) {
            if (col->dtype == CR_TYPE_F64) {
                const double *vals = (const double *)col->data;
                double * restrict dv = accs[a].dval;
                uint64_t * restrict cnt = pl->need_cnt ? accs[a].cnt : NULL;
                if (kind == CR_AGG_SUM && !cnt) {
                    if (!rsel) {
                        const double * restrict vp = vals + base_r;
                        for (size_t i = 0; i < bn; i++) dv[gids[i]] += vp[i];
                    } else {
                        for (size_t i = 0; i < bn; i++) dv[gids[i]] += vals[rsel[i]];
                    }
                    continue;
                }
                if (kind == CR_AGG_MEAN) {
                    if (!rsel) {
                        const double * restrict vp = vals + base_r;
                        if (cnt) {
                            for (size_t i = 0; i < bn; i++) {
                                uint32_t g = gids[i];
                                cnt[g]++;
                                dv[g] += vp[i];
                            }
                        } else {
                            for (size_t i = 0; i < bn; i++) dv[gids[i]] += vp[i];
                        }
                    } else {
                        if (cnt) {
                            for (size_t i = 0; i < bn; i++) {
                                uint32_t g = gids[i];
                                cnt[g]++;
                                dv[g] += vals[rsel[i]];
                            }
                        } else {
                            for (size_t i = 0; i < bn; i++) dv[gids[i]] += vals[rsel[i]];
                        }
                    }
                    continue;
                }
                if (kind == CR_AGG_MIN && !cnt) {
                    if (!rsel) {
                        const double * restrict vp = vals + base_r;
                        for (size_t i = 0; i < bn; i++) {
                            if (vp[i] < dv[gids[i]]) dv[gids[i]] = vp[i];
                        }
                    } else {
                        for (size_t i = 0; i < bn; i++) {
                            double v = vals[rsel[i]];
                            if (v < dv[gids[i]]) dv[gids[i]] = v;
                        }
                    }
                    continue;
                }
                if (kind == CR_AGG_MAX && !cnt) {
                    if (!rsel) {
                        const double * restrict vp = vals + base_r;
                        for (size_t i = 0; i < bn; i++) {
                            if (vp[i] > dv[gids[i]]) dv[gids[i]] = vp[i];
                        }
                    } else {
                        for (size_t i = 0; i < bn; i++) {
                            double v = vals[rsel[i]];
                            if (v > dv[gids[i]]) dv[gids[i]] = v;
                        }
                    }
                    continue;
                }
            } else if (col->dtype == CR_TYPE_I64 && pl->is_i64) {
                const int64_t *vals = (const int64_t *)col->data;
                int64_t * restrict iv = accs[a].ival;
                if (kind == CR_AGG_SUM && !pl->need_cnt) {
                    if (!rsel) {
                        const int64_t * restrict vp = vals + base_r;
                        for (size_t i = 0; i < bn; i++) iv[gids[i]] += vp[i];
                    } else {
                        for (size_t i = 0; i < bn; i++) iv[gids[i]] += vals[rsel[i]];
                    }
                    continue;
                }
            }
        }

        /* Generic fallback for nullable / var / sd / i32 / bool / i64->mean */
        for (size_t i = 0; i < bn; i++) {
            size_t r = rsel ? rsel[i] : (base_r + i);
            bool valid = false;
            double v = read_numeric(col, r, &valid);
            if (!valid) continue;
            uint32_t g = gids[i];
            if (pl->need_cnt) accs[a].cnt[g]++;
            if (pl->is_i64) {
                int64_t iv = ((const int64_t *)col->data)[r];
                if (kind == CR_AGG_SUM) accs[a].ival[g] += iv;
                else if (kind == CR_AGG_MIN) { if (iv < accs[a].ival[g]) accs[a].ival[g] = iv; }
                else if (kind == CR_AGG_MAX) { if (iv > accs[a].ival[g]) accs[a].ival[g] = iv; }
            } else if (pl->need_val) {
                if (kind == CR_AGG_SUM || kind == CR_AGG_MEAN) accs[a].dval[g] += v;
                else if (kind == CR_AGG_MIN) { if (v < accs[a].dval[g]) accs[a].dval[g] = v; }
                else if (kind == CR_AGG_MAX) { if (v > accs[a].dval[g]) accs[a].dval[g] = v; }
                else if (pl->is_var_sd) {
                    accs[a].dval[g] += v;
                    uint64_t c = accs[a].cnt[g];
                    double d1 = v - accs[a].dmean[g];
                    accs[a].dmean[g] += d1 / (double)c;
                    double d2 = v - accs[a].dmean[g];
                    accs[a].dm2[g] += d1 * d2;
                }
            }
        }
    }
}

static void preagg_worker(size_t start_w, size_t end_w, size_t worker_id,
                          void *ctx) {
    (void)worker_id;
    PreAggTask *t = (PreAggTask *)ctx;
    const uint32_t *sel = t->sel;
    const PreAggKeyMode km = t->key_mode;
    const size_t sidx = t->str_key_idx;
    const size_t iidx = t->int_key_idx;
    const CrStringView *col_sv =
        (km == PK_STR_1)
            ? (const CrStringView *)t->key_cols[0]->data
            : ((km == PK_STR_I64)
                   ? (const CrStringView *)t->key_cols[sidx]->data
                   : NULL);
    const int64_t *col_i64_0 =
        (km == PK_I64_1 || km == PK_I64_2)
            ? (const int64_t *)t->key_cols[0]->data
            : NULL;
    const int32_t *col_i32_0 =
        (km == PK_I32_1) ? (const int32_t *)t->key_cols[0]->data : NULL;
    const CrColumn *col_int = (km == PK_STR_I64) ? t->key_cols[iidx] : NULL;

    for (size_t w = start_w; w < end_w; w++) {
        PreAggWorkerState *ws = &t->wstates[w];
        size_t r_start = (w * t->n_rows) / t->n_workers;
        size_t r_end = ((w + 1u) * t->n_rows) / t->n_workers;
        if (r_start >= r_end) continue;

        size_t cap = 256u;
        size_t ht_cap = 512u;
        HtSlot *ht = (HtSlot *)malloc(ht_cap * sizeof(HtSlot));
        uint32_t *rep_rows = (uint32_t *)malloc(cap * sizeof(uint32_t));
        uint64_t *hashes = (uint64_t *)malloc(cap * sizeof(uint64_t));
        ColAcc *accs = (ColAcc *)calloc(t->n_aggs, sizeof(ColAcc));

        int64_t *k0_i64 = NULL;
        int64_t *k1_i64 = NULL;
        int32_t *k0_i32 = NULL;
        CrStringView *k_sv = NULL;
        bool k_alloc_ok = true;
        if (km == PK_I64_1) {
            k0_i64 = (int64_t *)malloc(cap * sizeof(int64_t));
            k_alloc_ok = (k0_i64 != NULL);
        } else if (km == PK_I32_1) {
            k0_i32 = (int32_t *)malloc(cap * sizeof(int32_t));
            k_alloc_ok = (k0_i32 != NULL);
        } else if (km == PK_STR_1) {
            k_sv = (CrStringView *)malloc(cap * sizeof(CrStringView));
            k_alloc_ok = (k_sv != NULL);
        } else if (km == PK_I64_2) {
            k0_i64 = (int64_t *)malloc(cap * sizeof(int64_t));
            k1_i64 = (int64_t *)malloc(cap * sizeof(int64_t));
            k_alloc_ok = (k0_i64 != NULL && k1_i64 != NULL);
        } else if (km == PK_STR_I64) {
            k_sv = (CrStringView *)malloc(cap * sizeof(CrStringView));
            k1_i64 = (int64_t *)malloc(cap * sizeof(int64_t));
            k_alloc_ok = (k_sv != NULL && k1_i64 != NULL);
        }

        if (!ht || !rep_rows || !hashes || !accs || !k_alloc_ok ||
            !alloc_grow_accs(accs, t->plans, t->n_aggs, cap)) {
            free(ht);
            free(rep_rows);
            free(hashes);
            free(k0_i64);
            free(k1_i64);
            free(k0_i32);
            free(k_sv);
            free_col_accs(accs, t->n_aggs);
            ws->oom = true;
            continue;
        }
        memset(ht, 0xFF, ht_cap * sizeof(HtSlot));
        size_t mask = ht_cap - 1u;
        size_t n_grp = 0;

        uint64_t b_hashes[CR_PREAGG_BATCH];
        uint32_t b_gids[CR_PREAGG_BATCH];

        for (size_t b0 = r_start; b0 < r_end; b0 += CR_PREAGG_BATCH) {
            size_t bn = r_end - b0;
            if (bn > CR_PREAGG_BATCH) bn = CR_PREAGG_BATCH;
            const uint32_t *rsel = sel ? (sel + b0) : NULL;

            /* Phase A: batch vectorized key hashing */
            for (size_t k = 0; k < t->n_keys; k++) {
                hash_col_batch(t->key_cols[k], rsel, b0, bn, b_hashes, k == 0u);
            }

            /* Phase B: tight L1 hash-table lookup -> b_gids[0..bn-1] */
            for (size_t i = 0; i < bn; i++) {
                size_t r = rsel ? rsel[i] : (b0 + i);
                uint64_t hv = b_hashes[i];
                uint32_t h32 = (uint32_t)(hv ^ (hv >> 32));
                size_t slot = (size_t)hv & mask;
                uint32_t gid = UINT32_MAX;

                if (km == PK_STR_I64) {
                    int64_t kv = read_int_key(col_int, r);
                    const CrStringView *sv = &col_sv[r];
                    while (ht[slot].gid != UINT32_MAX) {
                        if (ht[slot].hash32 == h32) {
                            uint32_t cand = ht[slot].gid;
                            if (k1_i64[cand] == kv && sv_eq(&k_sv[cand], sv)) {
                                gid = cand;
                                break;
                            }
                        }
                        slot = (slot + 1u) & mask;
                    }
                    if (gid == UINT32_MAX) {
                        if (n_grp >= CR_PREAGG_CAP) {
                            ws->overflow = true;
                            break;
                        }
                        if (n_grp >= cap) {
                            size_t ncap = cap * 2u;
                            size_t nht_cap = ncap * 2u;
                            HtSlot *nht = (HtSlot *)malloc(nht_cap * sizeof(HtSlot));
                            uint32_t *nrep = (uint32_t *)realloc(rep_rows, ncap * sizeof(uint32_t));
                            uint64_t *nhv = (uint64_t *)realloc(hashes, ncap * sizeof(uint64_t));
                            CrStringView *nsv = (CrStringView *)realloc(k_sv, ncap * sizeof(CrStringView));
                            int64_t *nk1 = (int64_t *)realloc(k1_i64, ncap * sizeof(int64_t));
                            if (nrep) rep_rows = nrep;
                            if (nhv) hashes = nhv;
                            if (nsv) k_sv = nsv;
                            if (nk1) k1_i64 = nk1;
                            if (!nht || !nrep || !nhv || !nsv || !nk1 ||
                                !alloc_grow_accs(accs, t->plans, t->n_aggs, ncap)) {
                                free(nht);
                                ws->oom = true;
                                break;
                            }
                            free(ht);
                            ht = nht;
                            cap = ncap;
                            ht_cap = nht_cap;
                            mask = ht_cap - 1u;
                            memset(ht, 0xFF, ht_cap * sizeof(HtSlot));
                            for (size_t g = 0; g < n_grp; g++) {
                                uint64_t gh = hashes[g];
                                size_t sl = (size_t)gh & mask;
                                while (ht[sl].gid != UINT32_MAX) sl = (sl + 1u) & mask;
                                ht[sl] = (HtSlot){.gid = (uint32_t)g,
                                                  .hash32 = (uint32_t)(gh ^ (gh >> 32))};
                            }
                            slot = (size_t)hv & mask;
                            while (ht[slot].gid != UINT32_MAX) slot = (slot + 1u) & mask;
                        }
                        gid = (uint32_t)n_grp++;
                        rep_rows[gid] = (uint32_t)r;
                        hashes[gid] = hv;
                        k_sv[gid] = *sv;
                        k1_i64[gid] = kv;
                        init_acc_group(accs, t->plans, t->aggs, t->n_aggs, gid);
                        ht[slot] = (HtSlot){.gid = gid, .hash32 = h32};
                    }
                } else if (km == PK_I64_1) {
                    int64_t kv = col_i64_0[r];
                    while (ht[slot].gid != UINT32_MAX) {
                        uint32_t cand = ht[slot].gid;
                        if (k0_i64[cand] == kv) {
                            gid = cand;
                            break;
                        }
                        slot = (slot + 1u) & mask;
                    }
                    if (gid == UINT32_MAX) {
                        if (n_grp >= CR_PREAGG_CAP) { ws->overflow = true; break; }
                        if (n_grp >= cap) {
                            size_t ncap = cap * 2u;
                            size_t nht_cap = ncap * 2u;
                            HtSlot *nht = (HtSlot *)malloc(nht_cap * sizeof(HtSlot));
                            uint32_t *nrep = (uint32_t *)realloc(rep_rows, ncap * sizeof(uint32_t));
                            uint64_t *nhv = (uint64_t *)realloc(hashes, ncap * sizeof(uint64_t));
                            int64_t *nk0 = (int64_t *)realloc(k0_i64, ncap * sizeof(int64_t));
                            if (nrep) rep_rows = nrep;
                            if (nhv) hashes = nhv;
                            if (nk0) k0_i64 = nk0;
                            if (!nht || !nrep || !nhv || !nk0 ||
                                !alloc_grow_accs(accs, t->plans, t->n_aggs, ncap)) {
                                free(nht); ws->oom = true; break;
                            }
                            free(ht); ht = nht; cap = ncap; ht_cap = nht_cap; mask = ht_cap - 1u;
                            memset(ht, 0xFF, ht_cap * sizeof(HtSlot));
                            for (size_t g = 0; g < n_grp; g++) {
                                uint64_t gh = hashes[g];
                                size_t sl = (size_t)gh & mask;
                                while (ht[sl].gid != UINT32_MAX) sl = (sl + 1u) & mask;
                                ht[sl] = (HtSlot){.gid = (uint32_t)g, .hash32 = (uint32_t)(gh ^ (gh >> 32))};
                            }
                            slot = (size_t)hv & mask;
                            while (ht[slot].gid != UINT32_MAX) slot = (slot + 1u) & mask;
                        }
                        gid = (uint32_t)n_grp++;
                        rep_rows[gid] = (uint32_t)r;
                        hashes[gid] = hv;
                        k0_i64[gid] = kv;
                        init_acc_group(accs, t->plans, t->aggs, t->n_aggs, gid);
                        ht[slot] = (HtSlot){.gid = gid, .hash32 = h32};
                    }
                } else if (km == PK_I32_1) {
                    int32_t kv = col_i32_0[r];
                    while (ht[slot].gid != UINT32_MAX) {
                        uint32_t cand = ht[slot].gid;
                        if (k0_i32[cand] == kv) {
                            gid = cand;
                            break;
                        }
                        slot = (slot + 1u) & mask;
                    }
                    if (gid == UINT32_MAX) {
                        if (n_grp >= CR_PREAGG_CAP) { ws->overflow = true; break; }
                        if (n_grp >= cap) {
                            size_t ncap = cap * 2u;
                            size_t nht_cap = ncap * 2u;
                            HtSlot *nht = (HtSlot *)malloc(nht_cap * sizeof(HtSlot));
                            uint32_t *nrep = (uint32_t *)realloc(rep_rows, ncap * sizeof(uint32_t));
                            uint64_t *nhv = (uint64_t *)realloc(hashes, ncap * sizeof(uint64_t));
                            int32_t *nk0 = (int32_t *)realloc(k0_i32, ncap * sizeof(int32_t));
                            if (nrep) rep_rows = nrep;
                            if (nhv) hashes = nhv;
                            if (nk0) k0_i32 = nk0;
                            if (!nht || !nrep || !nhv || !nk0 ||
                                !alloc_grow_accs(accs, t->plans, t->n_aggs, ncap)) {
                                free(nht); ws->oom = true; break;
                            }
                            free(ht); ht = nht; cap = ncap; ht_cap = nht_cap; mask = ht_cap - 1u;
                            memset(ht, 0xFF, ht_cap * sizeof(HtSlot));
                            for (size_t g = 0; g < n_grp; g++) {
                                uint64_t gh = hashes[g];
                                size_t sl = (size_t)gh & mask;
                                while (ht[sl].gid != UINT32_MAX) sl = (sl + 1u) & mask;
                                ht[sl] = (HtSlot){.gid = (uint32_t)g, .hash32 = (uint32_t)(gh ^ (gh >> 32))};
                            }
                            slot = (size_t)hv & mask;
                            while (ht[slot].gid != UINT32_MAX) slot = (slot + 1u) & mask;
                        }
                        gid = (uint32_t)n_grp++;
                        rep_rows[gid] = (uint32_t)r;
                        hashes[gid] = hv;
                        k0_i32[gid] = kv;
                        init_acc_group(accs, t->plans, t->aggs, t->n_aggs, gid);
                        ht[slot] = (HtSlot){.gid = gid, .hash32 = h32};
                    }
                } else if (km == PK_STR_1) {
                    const CrStringView *sv = &col_sv[r];
                    while (ht[slot].gid != UINT32_MAX) {
                        if (ht[slot].hash32 == h32) {
                            uint32_t cand = ht[slot].gid;
                            if (sv_eq(&k_sv[cand], sv)) {
                                gid = cand;
                                break;
                            }
                        }
                        slot = (slot + 1u) & mask;
                    }
                    if (gid == UINT32_MAX) {
                        if (n_grp >= CR_PREAGG_CAP) { ws->overflow = true; break; }
                        if (n_grp >= cap) {
                            size_t ncap = cap * 2u;
                            size_t nht_cap = ncap * 2u;
                            HtSlot *nht = (HtSlot *)malloc(nht_cap * sizeof(HtSlot));
                            uint32_t *nrep = (uint32_t *)realloc(rep_rows, ncap * sizeof(uint32_t));
                            uint64_t *nhv = (uint64_t *)realloc(hashes, ncap * sizeof(uint64_t));
                            CrStringView *nsv = (CrStringView *)realloc(k_sv, ncap * sizeof(CrStringView));
                            if (nrep) rep_rows = nrep;
                            if (nhv) hashes = nhv;
                            if (nsv) k_sv = nsv;
                            if (!nht || !nrep || !nhv || !nsv ||
                                !alloc_grow_accs(accs, t->plans, t->n_aggs, ncap)) {
                                free(nht); ws->oom = true; break;
                            }
                            free(ht); ht = nht; cap = ncap; ht_cap = nht_cap; mask = ht_cap - 1u;
                            memset(ht, 0xFF, ht_cap * sizeof(HtSlot));
                            for (size_t g = 0; g < n_grp; g++) {
                                uint64_t gh = hashes[g];
                                size_t sl = (size_t)gh & mask;
                                while (ht[sl].gid != UINT32_MAX) sl = (sl + 1u) & mask;
                                ht[sl] = (HtSlot){.gid = (uint32_t)g, .hash32 = (uint32_t)(gh ^ (gh >> 32))};
                            }
                            slot = (size_t)hv & mask;
                            while (ht[slot].gid != UINT32_MAX) slot = (slot + 1u) & mask;
                        }
                        gid = (uint32_t)n_grp++;
                        rep_rows[gid] = (uint32_t)r;
                        hashes[gid] = hv;
                        k_sv[gid] = *sv;
                        init_acc_group(accs, t->plans, t->aggs, t->n_aggs, gid);
                        ht[slot] = (HtSlot){.gid = gid, .hash32 = h32};
                    }
                } else if (km == PK_I64_2) {
                    int64_t v0 = read_int_key(t->key_cols[0], r);
                    int64_t v1 = read_int_key(t->key_cols[1], r);
                    (void)col_i64_0;
                    while (ht[slot].gid != UINT32_MAX) {
                        if (ht[slot].hash32 == h32) {
                            uint32_t cand = ht[slot].gid;
                            if (k0_i64[cand] == v0 && k1_i64[cand] == v1) {
                                gid = cand;
                                break;
                            }
                        }
                        slot = (slot + 1u) & mask;
                    }
                    if (gid == UINT32_MAX) {
                        if (n_grp >= CR_PREAGG_CAP) { ws->overflow = true; break; }
                        if (n_grp >= cap) {
                            size_t ncap = cap * 2u;
                            size_t nht_cap = ncap * 2u;
                            HtSlot *nht = (HtSlot *)malloc(nht_cap * sizeof(HtSlot));
                            uint32_t *nrep = (uint32_t *)realloc(rep_rows, ncap * sizeof(uint32_t));
                            uint64_t *nhv = (uint64_t *)realloc(hashes, ncap * sizeof(uint64_t));
                            int64_t *nk0 = (int64_t *)realloc(k0_i64, ncap * sizeof(int64_t));
                            int64_t *nk1 = (int64_t *)realloc(k1_i64, ncap * sizeof(int64_t));
                            if (nrep) rep_rows = nrep;
                            if (nhv) hashes = nhv;
                            if (nk0) k0_i64 = nk0;
                            if (nk1) k1_i64 = nk1;
                            if (!nht || !nrep || !nhv || !nk0 || !nk1 ||
                                !alloc_grow_accs(accs, t->plans, t->n_aggs, ncap)) {
                                free(nht); ws->oom = true; break;
                            }
                            free(ht); ht = nht; cap = ncap; ht_cap = nht_cap; mask = ht_cap - 1u;
                            memset(ht, 0xFF, ht_cap * sizeof(HtSlot));
                            for (size_t g = 0; g < n_grp; g++) {
                                uint64_t gh = hashes[g];
                                size_t sl = (size_t)gh & mask;
                                while (ht[sl].gid != UINT32_MAX) sl = (sl + 1u) & mask;
                                ht[sl] = (HtSlot){.gid = (uint32_t)g, .hash32 = (uint32_t)(gh ^ (gh >> 32))};
                            }
                            slot = (size_t)hv & mask;
                            while (ht[slot].gid != UINT32_MAX) slot = (slot + 1u) & mask;
                        }
                        gid = (uint32_t)n_grp++;
                        rep_rows[gid] = (uint32_t)r;
                        hashes[gid] = hv;
                        k0_i64[gid] = v0;
                        k1_i64[gid] = v1;
                        init_acc_group(accs, t->plans, t->aggs, t->n_aggs, gid);
                        ht[slot] = (HtSlot){.gid = gid, .hash32 = h32};
                    }
                } else {
                    while (ht[slot].gid != UINT32_MAX) {
                        if (ht[slot].hash32 == h32) {
                            uint32_t cand = ht[slot].gid;
                            if (keys_equal(t->key_cols, t->n_keys,
                                           rep_rows[cand], r)) {
                                gid = cand;
                                break;
                            }
                        }
                        slot = (slot + 1u) & mask;
                    }
                    if (gid == UINT32_MAX) {
                        if (n_grp >= CR_PREAGG_CAP) { ws->overflow = true; break; }
                        if (n_grp >= cap) {
                            size_t ncap = cap * 2u;
                            size_t nht_cap = ncap * 2u;
                            HtSlot *nht = (HtSlot *)malloc(nht_cap * sizeof(HtSlot));
                            uint32_t *nrep = (uint32_t *)realloc(rep_rows, ncap * sizeof(uint32_t));
                            uint64_t *nhv = (uint64_t *)realloc(hashes, ncap * sizeof(uint64_t));
                            if (nrep) rep_rows = nrep;
                            if (nhv) hashes = nhv;
                            if (!nht || !nrep || !nhv ||
                                !alloc_grow_accs(accs, t->plans, t->n_aggs, ncap)) {
                                free(nht); ws->oom = true; break;
                            }
                            free(ht); ht = nht; cap = ncap; ht_cap = nht_cap; mask = ht_cap - 1u;
                            memset(ht, 0xFF, ht_cap * sizeof(HtSlot));
                            for (size_t g = 0; g < n_grp; g++) {
                                uint64_t gh = hashes[g];
                                size_t sl = (size_t)gh & mask;
                                while (ht[sl].gid != UINT32_MAX) sl = (sl + 1u) & mask;
                                ht[sl] = (HtSlot){.gid = (uint32_t)g, .hash32 = (uint32_t)(gh ^ (gh >> 32))};
                            }
                            slot = (size_t)hv & mask;
                            while (ht[slot].gid != UINT32_MAX) slot = (slot + 1u) & mask;
                        }
                        gid = (uint32_t)n_grp++;
                        rep_rows[gid] = (uint32_t)r;
                        hashes[gid] = hv;
                        init_acc_group(accs, t->plans, t->aggs, t->n_aggs, gid);
                        ht[slot] = (HtSlot){.gid = gid, .hash32 = h32};
                    }
                }
                b_gids[i] = gid;
            }
            if (ws->overflow || ws->oom) break;

            /* Phase C: columnar aggregate kernels over dense b_gids[0..bn-1] */
            update_acc_batch(accs, t->plans, t->aggs, t->agg_cols, t->fast_exprs,
                             t->n_aggs, b_gids, rsel, b0, bn);
        }

        free(ht);
        free(k0_i64);
        free(k1_i64);
        free(k0_i32);
        free(k_sv);
        if (ws->overflow || ws->oom) {
            free(rep_rows);
            free(hashes);
            free_col_accs(accs, t->n_aggs);
        } else {
            ws->rep_rows = rep_rows;
            ws->hashes = hashes;
            ws->accs = accs;
            ws->n_groups = n_grp;
        }
    }
}

typedef struct SummarisePartTask {
    const PartitionPlan *pp;
    const CrColumn *const *key_cols;
    size_t n_keys;
    size_t n_aggs;
    const CrAgg *aggs;
    const CrColumn *const *agg_cols;
    const AggFastExpr *fast_exprs;
    PartGroup *part_groups[CR_NUM_PARTITIONS];
    size_t part_n_groups[CR_NUM_PARTITIONS];
    CrStatus status;
} SummarisePartTask;

static void summarise_part_worker(size_t start_p, size_t end_p,
                                  size_t worker_id, void *ctx) {
    (void)worker_id;
    SummarisePartTask *t = (SummarisePartTask *)ctx;
    for (size_t p = start_p; p < end_p; p++) {
        size_t s = t->pp->part_offsets[p];
        size_t e = t->pp->part_offsets[p + 1u];
        size_t n = e - s;
        if (n == 0) continue;

        size_t ht_cap = 32u;
        while (ht_cap < n * 2u) ht_cap *= 2u;
        uint32_t *ht = (uint32_t *)malloc(ht_cap * sizeof(uint32_t));
        PartGroup *groups = (PartGroup *)calloc(n, sizeof(PartGroup));
        AggState *states =
            (AggState *)calloc(n * t->n_aggs, sizeof(AggState));
        if (!ht || !groups || !states) {
            free(ht);
            free(groups);
            free(states);
            t->status = CR_ERR_OOM;
            continue;
        }
        memset(ht, 0xFF, ht_cap * sizeof(uint32_t));
        size_t mask = ht_cap - 1u;
        size_t n_grp = 0;

        for (size_t i = s; i < e; i++) {
            uint64_t hv = t->pp->entries[i].hash;
            uint32_t r = t->pp->entries[i].row;
            size_t slot = (size_t)hv & mask;
            uint32_t gid = UINT32_MAX;
            while (ht[slot] != UINT32_MAX) {
                uint32_t cand = ht[slot];
                if (keys_equal(t->key_cols, t->n_keys, groups[cand].rep_row,
                               r)) {
                    gid = cand;
                    break;
                }
                slot = (slot + 1u) & mask;
            }
            if (gid == UINT32_MAX) {
                gid = (uint32_t)n_grp++;
                groups[gid].rep_row = r;
                groups[gid].aggs = &states[(size_t)gid * t->n_aggs];
                for (size_t a = 0; a < t->n_aggs; a++) {
                    agg_state_init(&groups[gid].aggs[a]);
                }
                ht[slot] = gid;
            }
            for (size_t a = 0; a < t->n_aggs; a++) {
                if (t->fast_exprs && t->fast_exprs[a].has_expr) {
                    agg_state_update_val(&groups[gid].aggs[a], &t->aggs[a],
                                         &t->fast_exprs[a], r);
                } else if (agg_state_update(&groups[gid].aggs[a], &t->aggs[a],
                                            t->agg_cols[a], r) != CR_OK) {
                    t->status = CR_ERR_OOM;
                }
            }
        }
        free(ht);
        t->part_groups[p] = groups;
        t->part_n_groups[p] = n_grp;
    }
}

static CrDType infer_agg_dtype_src(const CrAgg *agg, const CrColumn *col,
                                     const AggFastExpr *fe) {
    if (agg->kind == CR_AGG_COUNT || agg->kind == CR_AGG_N_DISTINCT) {
        return CR_TYPE_I64;
    }
    CrDType dt = (fe && fe->has_expr) ? fe->out_dtype
                                      : (col ? col->dtype : CR_TYPE_F64);
    if (dt == CR_TYPE_I64 &&
        (agg->kind == CR_AGG_SUM || agg->kind == CR_AGG_MIN ||
         agg->kind == CR_AGG_MAX)) {
        return CR_TYPE_I64;
    }
    return CR_TYPE_F64;
}

static CrTable *summarise_ungrouped_sel(const CrTable *in_tbl,
                                        const uint32_t *sel, size_t n_sel,
                                        size_t n_aggs, const CrAgg *aggs,
                                        const CrColumn *const *agg_cols,
                                        const AggFastExpr *fast_exprs,
                                        CrError *err) {
    AggState *states = (AggState *)calloc(n_aggs, sizeof(AggState));
    if (!states) {
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return NULL;
    }
    for (size_t a = 0; a < n_aggs; a++) agg_state_init(&states[a]);

    size_t n_rows = sel ? n_sel : in_tbl->n_rows;
    for (size_t i = 0; i < n_rows; i++) {
        size_t r = sel ? sel[i] : i;
        for (size_t a = 0; a < n_aggs; a++) {
            if (fast_exprs && fast_exprs[a].has_expr) {
                agg_state_update_val(&states[a], &aggs[a], &fast_exprs[a], r);
            } else if (agg_state_update(&states[a], &aggs[a], agg_cols[a], r) !=
                       CR_OK) {
                for (size_t j = 0; j < n_aggs; j++) agg_state_destroy(&states[j]);
                free(states);
                cr_error_set(err, CR_ERR_OOM, "Out of memory");
                return NULL;
            }
        }
    }

    CrTable *out = cr_table_create(n_aggs);
    if (!out) {
        for (size_t j = 0; j < n_aggs; j++) agg_state_destroy(&states[j]);
        free(states);
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return NULL;
    }
    for (size_t a = 0; a < n_aggs; a++) {
        CrColumn col;
        CrDType dt = infer_agg_dtype_src(
            &aggs[a], agg_cols[a], fast_exprs ? &fast_exprs[a] : NULL);
        if (cr_column_init(&col, aggs[a].out_name, dt, 1u) != CR_OK) {
            for (size_t j = 0; j < n_aggs; j++) agg_state_destroy(&states[j]);
            free(states);
            cr_table_release(out);
            cr_error_set(err, CR_ERR_OOM, "Out of memory");
            return NULL;
        }
        col.len = 1u;
        agg_finalize_cell(&states[a], &aggs[a], agg_cols[a], &col, 0u);
        cr_table_add_column_move(out, &col);
        agg_state_destroy(&states[a]);
    }
    free(states);
    return out;
}

static bool bind_fast_agg_expr(const CrTable *tbl, const CrExpr *e,
                               AggFastExpr *out) {
    memset(out, 0, sizeof(*out));
    if (!e) return false;
    if (e->kind == CR_EXPR_ALIAS) e = e->lhs;
    if (!e ||
        (e->kind != CR_EXPR_ADD && e->kind != CR_EXPR_SUB &&
         e->kind != CR_EXPR_MUL && e->kind != CR_EXPR_DIV) ||
        !e->lhs || e->lhs->kind != CR_EXPR_COL || !e->rhs) {
        return false;
    }
    ptrdiff_t li = cr_table_find_col(tbl, e->lhs->name);
    if (li < 0) return false;
    const CrColumn *lc = &tbl->cols[li];
    if (lc->validity || (lc->dtype != CR_TYPE_F64 && lc->dtype != CR_TYPE_I64)) {
        return false;
    }
    out->op = e->kind;
    out->lhs = lc;
    if (e->rhs->kind == CR_EXPR_LIT_F64 || e->rhs->kind == CR_EXPR_LIT_I64) {
        out->rhs_is_lit = true;
        out->rhs_lit = (e->rhs->kind == CR_EXPR_LIT_F64)
                           ? e->rhs->lit.f64
                           : (double)e->rhs->lit.i64;
        bool rhs_f64 = (e->rhs->kind == CR_EXPR_LIT_F64);
        out->out_dtype =
            (lc->dtype == CR_TYPE_F64 || rhs_f64 || e->kind == CR_EXPR_DIV)
                ? CR_TYPE_F64
                : CR_TYPE_I64;
        out->has_expr = true;
        return true;
    }
    if (e->rhs->kind == CR_EXPR_COL) {
        ptrdiff_t ri = cr_table_find_col(tbl, e->rhs->name);
        if (ri < 0) return false;
        const CrColumn *rc = &tbl->cols[ri];
        if (rc->validity ||
            (rc->dtype != CR_TYPE_F64 && rc->dtype != CR_TYPE_I64)) {
            return false;
        }
        out->rhs = rc;
        out->rhs_is_lit = false;
        out->out_dtype = (lc->dtype == CR_TYPE_F64 || rc->dtype == CR_TYPE_F64 ||
                          e->kind == CR_EXPR_DIV)
                             ? CR_TYPE_F64
                             : CR_TYPE_I64;
        out->has_expr = true;
        return true;
    }
    return false;
}

static bool same_fast_expr(const AggFastExpr *a, const AggFastExpr *b) {
    if (a->has_expr != b->has_expr) return false;
    if (!a->has_expr) return true;
    return a->op == b->op && a->lhs == b->lhs && a->rhs_is_lit == b->rhs_is_lit &&
           (a->rhs_is_lit ? (a->rhs_lit == b->rhs_lit) : (a->rhs == b->rhs));
}

static bool same_agg_source(size_t i, size_t j, const CrColumn *const *agg_cols,
                            const AggFastExpr *fast_exprs) {
    bool fa = (fast_exprs && fast_exprs[i].has_expr);
    bool fb = (fast_exprs && fast_exprs[j].has_expr);
    if (fa != fb) return false;
    if (fa) return same_fast_expr(&fast_exprs[i], &fast_exprs[j]);
    return agg_cols[i] == agg_cols[j];
}

static void build_col_agg_plans(size_t n_aggs, const CrAgg *aggs,
                                const CrColumn *const *agg_cols,
                                const AggFastExpr *fast_exprs,
                                ColAggPlan *plans) {
    memset(plans, 0, n_aggs * sizeof(ColAggPlan));
    int first_count = -1;
    for (size_t a = 0; a < n_aggs; a++) {
        plans[a].sum_src = -1;
        plans[a].cnt_src = -1;
        CrAggKind k = aggs[a].kind;
        if (k == CR_AGG_COUNT) {
            if (first_count < 0) {
                first_count = (int)a;
                plans[a].active = true;
                plans[a].need_cnt = true;
            } else {
                plans[a].cnt_src = first_count;
            }
            continue;
        }
        bool has_fe = (fast_exprs && fast_exprs[a].has_expr);
        const CrColumn *col = has_fe ? NULL : agg_cols[a];
        bool nullable = (col && col->validity != NULL);
        bool is_i64 =
            (k == CR_AGG_SUM || k == CR_AGG_MIN || k == CR_AGG_MAX) &&
            (has_fe ? (fast_exprs[a].out_dtype == CR_TYPE_I64)
                    : (col && col->dtype == CR_TYPE_I64));
        plans[a].is_i64 = is_i64;
        if (k == CR_AGG_SUM) {
            for (size_t j = 0; j < a; j++) {
                if ((aggs[j].kind == CR_AGG_SUM || aggs[j].kind == CR_AGG_MEAN) &&
                    plans[j].is_i64 == is_i64 && plans[j].sum_src < 0 &&
                    same_agg_source(j, a, agg_cols, fast_exprs)) {
                    plans[a].sum_src = (int)j;
                    break;
                }
            }
            if (plans[a].sum_src < 0) {
                plans[a].need_val = true;
                plans[a].active = true;
            }
        } else if (k == CR_AGG_MEAN) {
            for (size_t j = 0; j < a; j++) {
                if ((aggs[j].kind == CR_AGG_SUM || aggs[j].kind == CR_AGG_MEAN) &&
                    !plans[j].is_i64 && plans[j].sum_src < 0 &&
                    same_agg_source(j, a, agg_cols, fast_exprs)) {
                    plans[a].sum_src = (int)j;
                    break;
                }
            }
            if (!nullable && first_count >= 0) {
                plans[a].cnt_src = first_count;
            } else {
                for (size_t j = 0; j < a; j++) {
                    if (aggs[j].kind != CR_AGG_COUNT && plans[j].need_cnt &&
                        same_agg_source(j, a, agg_cols, fast_exprs)) {
                        plans[a].cnt_src = (int)j;
                        break;
                    }
                }
                if (plans[a].cnt_src < 0 && plans[a].sum_src >= 0) {
                    int ss = plans[a].sum_src;
                    plans[ss].need_cnt = true;
                    plans[ss].active = true;
                    plans[a].cnt_src = ss;
                }
            }
            if (plans[a].sum_src < 0) plans[a].need_val = true;
            if (plans[a].cnt_src < 0) plans[a].need_cnt = true;
            plans[a].active = (plans[a].need_val || plans[a].need_cnt);
        } else if (k == CR_AGG_MIN || k == CR_AGG_MAX) {
            plans[a].need_val = true;
            plans[a].need_cnt = nullable;
            plans[a].active = true;
        } else {
            plans[a].is_var_sd = true;
            plans[a].need_val = true;
            plans[a].need_cnt = true;
            plans[a].active = true;
        }
    }
}

static bool is_int_key_dtype(CrDType dt) {
    return dt == CR_TYPE_I64 || dt == CR_TYPE_TIMESTAMP_US ||
           dt == CR_TYPE_I32 || dt == CR_TYPE_DATE32 || dt == CR_TYPE_DICT ||
           dt == CR_TYPE_BOOL;
}

static void detect_preagg_key_mode(size_t n_keys, const CrColumn *const *key_cols,
                                   PreAggKeyMode *out_km, size_t *out_sidx,
                                   size_t *out_iidx) {
    *out_km = PK_GENERIC;
    *out_sidx = 0;
    *out_iidx = 0;
    if (n_keys == 1u && !key_cols[0]->validity) {
        CrDType dt = key_cols[0]->dtype;
        if (dt == CR_TYPE_I64 || dt == CR_TYPE_TIMESTAMP_US) *out_km = PK_I64_1;
        else if (dt == CR_TYPE_I32 || dt == CR_TYPE_DATE32 || dt == CR_TYPE_DICT) *out_km = PK_I32_1;
        else if (dt == CR_TYPE_STR) *out_km = PK_STR_1;
    } else if (n_keys == 2u && !key_cols[0]->validity && !key_cols[1]->validity) {
        CrDType d0 = key_cols[0]->dtype;
        CrDType d1 = key_cols[1]->dtype;
        if (is_int_key_dtype(d0) && is_int_key_dtype(d1)) {
            *out_km = PK_I64_2;
        } else if (d0 == CR_TYPE_STR && is_int_key_dtype(d1)) {
            *out_km = PK_STR_I64;
            *out_sidx = 0u;
            *out_iidx = 1u;
        } else if (d1 == CR_TYPE_STR && is_int_key_dtype(d0)) {
            *out_km = PK_STR_I64;
            *out_sidx = 1u;
            *out_iidx = 0u;
        }
    }
}

CrTable *cr_exec_summarise_fused(const CrTable *in_tbl, const uint32_t *sel,
                                 size_t n_sel, size_t n_group_cols,
                                 char *const *group_cols, size_t n_aggs,
                                 const CrAgg *aggs,
                                 const CrExpr *const *agg_exprs, CrError *err) {
    if (!in_tbl || n_aggs == 0 || !aggs) {
        cr_error_set(err, CR_ERR_INVALID_ARG, "Invalid summarise() arguments");
        return NULL;
    }

    size_t eff_rows = sel ? n_sel : in_tbl->n_rows;
    const CrColumn **agg_cols =
        (const CrColumn **)calloc(n_aggs, sizeof(CrColumn *));
    AggFastExpr *fast_exprs =
        (AggFastExpr *)calloc(n_aggs, sizeof(AggFastExpr));
    if (!agg_cols || !fast_exprs) {
        free(agg_cols);
        free(fast_exprs);
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return NULL;
    }
    for (size_t a = 0; a < n_aggs; a++) {
        if (!aggs[a].out_name || aggs[a].out_name[0] == '\0') {
            free(fast_exprs);
            free(agg_cols);
            cr_error_set(err, CR_ERR_INVALID_ARG,
                         "Aggregate must have non-empty out_name");
            return NULL;
        }
        if (aggs[a].kind != CR_AGG_COUNT) {
            if (agg_exprs && agg_exprs[a]) {
                if (!bind_fast_agg_expr(in_tbl, agg_exprs[a], &fast_exprs[a])) {
                    free(fast_exprs);
                    free(agg_cols);
                    cr_error_set(err, CR_ERR_INVALID_ARG,
                                 "Invalid fused expression");
                    return NULL;
                }
                continue;
            }
            ptrdiff_t idx = cr_table_find_col(in_tbl, aggs[a].col_name);
            if (idx < 0) {
                cr_error_set(err, CR_ERR_NOT_FOUND, "Column '%s' not found",
                             aggs[a].col_name ? aggs[a].col_name : "");
                free(fast_exprs);
                free(agg_cols);
                return NULL;
            }
            agg_cols[a] = &in_tbl->cols[idx];
            if (aggs[a].kind != CR_AGG_N_DISTINCT &&
                agg_cols[a]->dtype != CR_TYPE_F64 &&
                agg_cols[a]->dtype != CR_TYPE_I64 &&
                agg_cols[a]->dtype != CR_TYPE_I32 &&
                agg_cols[a]->dtype != CR_TYPE_BOOL) {
                cr_error_set(err, CR_ERR_TYPE_MISMATCH,
                             "Aggregate on non-numeric column '%s'",
                             aggs[a].col_name);
                free(fast_exprs);
                free(agg_cols);
                return NULL;
            }
        }
    }

    if (n_group_cols == 0) {
        CrTable *res = summarise_ungrouped_sel(
            in_tbl, sel, n_sel, n_aggs, aggs, agg_cols, fast_exprs, err);
        free(fast_exprs);
        free(agg_cols);
        return res;
    }

    const CrColumn **key_cols =
        (const CrColumn **)calloc(n_group_cols, sizeof(CrColumn *));
    if (!key_cols) {
        free(fast_exprs);
        free(agg_cols);
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return NULL;
    }
    for (size_t g = 0; g < n_group_cols; g++) {
        ptrdiff_t idx = cr_table_find_col(in_tbl, group_cols[g]);
        if (idx < 0) {
            cr_error_set(err, CR_ERR_NOT_FOUND, "Group column '%s' not found",
                         group_cols[g]);
            free(fast_exprs);
            free(key_cols);
            free(agg_cols);
            return NULL;
        }
        key_cols[g] = &in_tbl->cols[idx];
    }

    if (eff_rows == 0) {
        CrTable *out = cr_table_create(n_group_cols + n_aggs);
        if (!out) {
            free(fast_exprs);
            free(key_cols);
            free(agg_cols);
            cr_error_set(err, CR_ERR_OOM, "Out of memory");
            return NULL;
        }
        for (size_t g = 0; g < n_group_cols; g++) {
            CrColumn c;
            cr_column_init(&c, key_cols[g]->name, key_cols[g]->dtype, 0u);
            cr_table_add_column_move(out, &c);
        }
        for (size_t a = 0; a < n_aggs; a++) {
            CrColumn c;
            cr_column_init(&c, aggs[a].out_name,
                           infer_agg_dtype_src(&aggs[a], agg_cols[a],
                                               &fast_exprs[a]),
                           0u);
            cr_table_add_column_move(out, &c);
        }
        free(fast_exprs);
        free(key_cols);
        free(agg_cols);
        return out;
    }

    bool can_preagg = (eff_rows >= 65536u);
    if (can_preagg) {
        for (size_t a = 0; a < n_aggs; a++) {
            if (aggs[a].kind == CR_AGG_N_DISTINCT ||
                aggs[a].kind == CR_AGG_MEDIAN ||
                aggs[a].kind == CR_AGG_QUANTILE) {
                can_preagg = false;
                break;
            }
        }
    }

    if (can_preagg) {
        CrThreadPool *pool = cr_pool_global();
        size_t nw = cr_pool_num_threads(pool);
        if (nw == 0) nw = 1u;
        PreAggWorkerState *wstates =
            (PreAggWorkerState *)calloc(nw, sizeof(PreAggWorkerState));
        ColAggPlan *plans = (ColAggPlan *)calloc(n_aggs, sizeof(ColAggPlan));
        if (wstates && plans) {
            build_col_agg_plans(n_aggs, aggs, agg_cols, fast_exprs, plans);
            PreAggKeyMode km = PK_GENERIC;
            size_t sidx = 0, iidx = 0;
            detect_preagg_key_mode(n_group_cols, key_cols, &km, &sidx, &iidx);

            PreAggTask ptask = {.key_cols = key_cols,
                                .n_keys = n_group_cols,
                                .key_mode = km,
                                .str_key_idx = sidx,
                                .int_key_idx = iidx,
                                .sel = sel,
                                .n_rows = eff_rows,
                                .n_workers = nw,
                                .n_aggs = n_aggs,
                                .aggs = aggs,
                                .agg_cols = agg_cols,
                                .fast_exprs = fast_exprs,
                                .plans = plans,
                                .wstates = wstates};
            cr_pool_parallel_for(pool, nw, 1u, preagg_worker, &ptask);

            bool fallback = false;
            size_t total_local = 0;
            for (size_t w = 0; w < nw; w++) {
                if (wstates[w].overflow || wstates[w].oom) {
                    fallback = true;
                    break;
                }
                total_local += wstates[w].n_groups;
            }
            if (!fallback) {
                size_t m_cap = 32u;
                while (m_cap < total_local * 2u + 16u) m_cap *= 2u;
                uint32_t *m_ht = (uint32_t *)malloc(m_cap * sizeof(uint32_t));
                size_t m_acc_cap = total_local ? total_local : 1u;
                uint32_t *m_reps =
                    (uint32_t *)malloc(m_acc_cap * sizeof(uint32_t));
                ColAcc *m_accs = (ColAcc *)calloc(n_aggs, sizeof(ColAcc));
                if (m_ht && m_reps && m_accs &&
                    alloc_grow_accs(m_accs, plans, n_aggs, m_acc_cap)) {
                    memset(m_ht, 0xFF, m_cap * sizeof(uint32_t));
                    size_t mask = m_cap - 1u;
                    size_t n_merged = 0;
                    for (size_t w = 0; w < nw; w++) {
                        PreAggWorkerState *ws = &wstates[w];
                        for (size_t g = 0; g < ws->n_groups; g++) {
                            uint64_t hv = ws->hashes[g];
                            uint32_t rr = ws->rep_rows[g];
                            size_t slot = (size_t)hv & mask;
                            uint32_t gid = UINT32_MAX;
                            while (m_ht[slot] != UINT32_MAX) {
                                uint32_t cand = m_ht[slot];
                                if (keys_equal(key_cols, n_group_cols,
                                               m_reps[cand], rr)) {
                                    gid = cand;
                                    break;
                                }
                                slot = (slot + 1u) & mask;
                            }
                            if (gid == UINT32_MAX) {
                                gid = (uint32_t)n_merged++;
                                m_reps[gid] = rr;
                                for (size_t a = 0; a < n_aggs; a++) {
                                    const ColAggPlan *pl = &plans[a];
                                    if (!pl->active) continue;
                                    if (pl->need_cnt) {
                                        m_accs[a].cnt[gid] =
                                            ws->accs[a].cnt[g];
                                    }
                                    if (!pl->need_val) continue;
                                    if (pl->is_i64) {
                                        m_accs[a].ival[gid] =
                                            ws->accs[a].ival[g];
                                    } else {
                                        m_accs[a].dval[gid] =
                                            ws->accs[a].dval[g];
                                        if (pl->is_var_sd) {
                                            m_accs[a].dmean[gid] =
                                                ws->accs[a].dmean[g];
                                            m_accs[a].dm2[gid] =
                                                ws->accs[a].dm2[g];
                                        }
                                    }
                                }
                                m_ht[slot] = gid;
                            } else {
                                for (size_t a = 0; a < n_aggs; a++) {
                                    const ColAggPlan *pl = &plans[a];
                                    if (!pl->active) continue;
                                    CrAggKind k = aggs[a].kind;
                                    if (k == CR_AGG_COUNT) {
                                        m_accs[a].cnt[gid] +=
                                            ws->accs[a].cnt[g];
                                        continue;
                                    }
                                    if (pl->is_var_sd) {
                                        uint64_t na = m_accs[a].cnt[gid];
                                        uint64_t nb = ws->accs[a].cnt[g];
                                        if (nb > 0) {
                                            m_accs[a].dval[gid] +=
                                                ws->accs[a].dval[g];
                                            if (na == 0) {
                                                m_accs[a].cnt[gid] = nb;
                                                m_accs[a].dmean[gid] =
                                                    ws->accs[a].dmean[g];
                                                m_accs[a].dm2[gid] =
                                                    ws->accs[a].dm2[g];
                                            } else {
                                                uint64_t nc = na + nb;
                                                double delta =
                                                    ws->accs[a].dmean[g] -
                                                    m_accs[a].dmean[gid];
                                                m_accs[a].dmean[gid] +=
                                                    delta *
                                                    ((double)nb / (double)nc);
                                                m_accs[a].dm2[gid] +=
                                                    ws->accs[a].dm2[g] +
                                                    delta * delta *
                                                        ((double)na *
                                                         (double)nb /
                                                         (double)nc);
                                                m_accs[a].cnt[gid] = nc;
                                            }
                                        }
                                        continue;
                                    }
                                    bool has_src =
                                        !pl->need_cnt || ws->accs[a].cnt[g] > 0;
                                    if (pl->need_cnt) {
                                        m_accs[a].cnt[gid] +=
                                            ws->accs[a].cnt[g];
                                    }
                                    if (!pl->need_val || !has_src) continue;
                                    if (pl->is_i64) {
                                        int64_t sv = ws->accs[a].ival[g];
                                        if (k == CR_AGG_SUM) {
                                            m_accs[a].ival[gid] += sv;
                                        } else if (k == CR_AGG_MIN) {
                                            if (sv < m_accs[a].ival[gid]) {
                                                m_accs[a].ival[gid] = sv;
                                            }
                                        } else if (k == CR_AGG_MAX) {
                                            if (sv > m_accs[a].ival[gid]) {
                                                m_accs[a].ival[gid] = sv;
                                            }
                                        }
                                    } else {
                                        double sv = ws->accs[a].dval[g];
                                        if (k == CR_AGG_SUM ||
                                            k == CR_AGG_MEAN) {
                                            m_accs[a].dval[gid] += sv;
                                        } else if (k == CR_AGG_MIN) {
                                            if (sv < m_accs[a].dval[gid]) {
                                                m_accs[a].dval[gid] = sv;
                                            }
                                        } else if (k == CR_AGG_MAX) {
                                            if (sv > m_accs[a].dval[gid]) {
                                                m_accs[a].dval[gid] = sv;
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }

                    CrTable *out = cr_table_create(n_group_cols + n_aggs);
                    CrStatus mst = out ? CR_OK : CR_ERR_OOM;
                    if (mst == CR_OK) {
                        for (size_t k = 0; k < n_group_cols; k++) {
                            CrColumn kc;
                            if (cr_column_take(key_cols[k], m_reps, n_merged,
                                               &kc) != CR_OK) {
                                mst = CR_ERR_OOM;
                                break;
                            }
                            cr_table_add_column_move(out, &kc);
                        }
                    }
                    if (mst == CR_OK) {
                        for (size_t a = 0; a < n_aggs; a++) {
                            CrColumn ac;
                            CrDType dt = infer_agg_dtype_src(
                                &aggs[a], agg_cols[a], &fast_exprs[a]);
                            if (cr_column_init(&ac, aggs[a].out_name, dt,
                                               n_merged) != CR_OK) {
                                mst = CR_ERR_OOM;
                                break;
                            }
                            ac.len = n_merged;
                            ac.storage->len = n_merged;
                            const ColAggPlan *pl = &plans[a];
                            int vs = (pl->sum_src >= 0) ? pl->sum_src : (int)a;
                            int cs = (pl->cnt_src >= 0) ? pl->cnt_src : (int)a;
                            CrAggKind k = aggs[a].kind;
                            if (k == CR_AGG_COUNT) {
                                int64_t *dst = (int64_t *)ac.data;
                                const uint64_t *src = m_accs[cs].cnt;
                                for (size_t g = 0; g < n_merged; g++) {
                                    dst[g] = (int64_t)src[g];
                                }
                            } else if (dt == CR_TYPE_I64) {
                                int64_t *dst = (int64_t *)ac.data;
                                const int64_t *src = m_accs[vs].ival;
                                const uint64_t *cnt =
                                    plans[vs].need_cnt ? m_accs[vs].cnt : NULL;
                                for (size_t g = 0; g < n_merged; g++) {
                                    if (cnt && cnt[g] == 0 && k != CR_AGG_SUM) {
                                        cr_column_set_null(&ac, g, true);
                                    } else {
                                        dst[g] = src[g];
                                    }
                                }
                            } else if (k == CR_AGG_MEAN) {
                                double *dst = (double *)ac.data;
                                const double *dsum = m_accs[vs].dval;
                                const uint64_t *cnt = m_accs[cs].cnt;
                                for (size_t g = 0; g < n_merged; g++) {
                                    if (cnt[g] == 0) {
                                        cr_column_set_null(&ac, g, true);
                                    } else {
                                        dst[g] = dsum[g] / (double)cnt[g];
                                    }
                                }
                            } else if (k == CR_AGG_VAR || k == CR_AGG_SD) {
                                double *dst = (double *)ac.data;
                                const double *dm2 = m_accs[a].dm2;
                                const uint64_t *cnt = m_accs[a].cnt;
                                for (size_t g = 0; g < n_merged; g++) {
                                    if (cnt[g] < 2u) {
                                        cr_column_set_null(&ac, g, true);
                                    } else {
                                        double v =
                                            dm2[g] / (double)(cnt[g] - 1u);
                                        dst[g] = (k == CR_AGG_SD) ? sqrt(v) : v;
                                    }
                                }
                            } else {
                                double *dst = (double *)ac.data;
                                const double *src = m_accs[vs].dval;
                                const uint64_t *cnt =
                                    plans[vs].need_cnt ? m_accs[vs].cnt : NULL;
                                for (size_t g = 0; g < n_merged; g++) {
                                    if (cnt && cnt[g] == 0 && k != CR_AGG_SUM) {
                                        cr_column_set_null(&ac, g, true);
                                    } else {
                                        dst[g] = src[g];
                                    }
                                }
                            }
                            cr_table_add_column_move(out, &ac);
                        }
                    }
                    free(m_ht);
                    free(m_reps);
                    free_col_accs(m_accs, n_aggs);
                    for (size_t w = 0; w < nw; w++) {
                        free(wstates[w].hashes);
                        free(wstates[w].rep_rows);
                        free_col_accs(wstates[w].accs, n_aggs);
                    }
                    free(wstates);
                    free(plans);
                    free(fast_exprs);
                    free(key_cols);
                    free(agg_cols);
                    if (mst != CR_OK) {
                        cr_table_release(out);
                        cr_error_set(err, mst, "summarise() failed");
                        return NULL;
                    }
                    return out;
                }
                free(m_ht);
                free(m_reps);
                free_col_accs(m_accs, n_aggs);
            }
            for (size_t w = 0; w < nw; w++) {
                free(wstates[w].hashes);
                free(wstates[w].rep_rows);
                free_col_accs(wstates[w].accs, n_aggs);
            }
        }
        free(wstates);
        free(plans);
    }

    PartitionPlan pp;
    if (build_partitions_sel(key_cols, n_group_cols, sel, eff_rows, &pp, err) !=
        CR_OK) {
        free(fast_exprs);
        free(key_cols);
        free(agg_cols);
        return NULL;
    }

    SummarisePartTask stask;
    memset(&stask, 0, sizeof(stask));
    stask.pp = &pp;
    stask.key_cols = key_cols;
    stask.n_keys = n_group_cols;
    stask.n_aggs = n_aggs;
    stask.aggs = aggs;
    stask.agg_cols = agg_cols;
    stask.fast_exprs = fast_exprs;
    stask.status = CR_OK;

    cr_pool_parallel_for(cr_pool_global(), CR_NUM_PARTITIONS, 1u,
                         summarise_part_worker, &stask);

    size_t total_groups = 0;
    for (size_t p = 0; p < CR_NUM_PARTITIONS; p++) {
        total_groups += stask.part_n_groups[p];
    }

    uint32_t *rep_rows = NULL;
    if (stask.status == CR_OK && total_groups > 0) {
        rep_rows = (uint32_t *)malloc(total_groups * sizeof(uint32_t));
        if (!rep_rows) stask.status = CR_ERR_OOM;
    }

    CrTable *out = NULL;
    if (stask.status == CR_OK) {
        out = cr_table_create(n_group_cols + n_aggs);
        if (!out) stask.status = CR_ERR_OOM;
    }

    if (stask.status == CR_OK) {
        size_t pos = 0;
        for (size_t p = 0; p < CR_NUM_PARTITIONS; p++) {
            for (size_t g = 0; g < stask.part_n_groups[p]; g++) {
                rep_rows[pos++] = stask.part_groups[p][g].rep_row;
            }
        }
        for (size_t k = 0; k < n_group_cols; k++) {
            CrColumn kc;
            if (cr_column_take(key_cols[k], rep_rows, total_groups, &kc) !=
                CR_OK) {
                stask.status = CR_ERR_OOM;
                break;
            }
            cr_table_add_column_move(out, &kc);
        }
    }
    free(rep_rows);

    if (stask.status == CR_OK) {
        for (size_t a = 0; a < n_aggs; a++) {
            CrColumn ac;
            CrDType dt =
                infer_agg_dtype_src(&aggs[a], agg_cols[a], &fast_exprs[a]);
            if (cr_column_init(&ac, aggs[a].out_name, dt, total_groups) !=
                CR_OK) {
                stask.status = CR_ERR_OOM;
                break;
            }
            ac.len = total_groups;
            size_t row_out = 0;
            for (size_t p = 0; p < CR_NUM_PARTITIONS; p++) {
                for (size_t g = 0; g < stask.part_n_groups[p]; g++) {
                    agg_finalize_cell(&stask.part_groups[p][g].aggs[a],
                                      &aggs[a], agg_cols[a], &ac, row_out++);
                }
            }
            cr_table_add_column_move(out, &ac);
        }
    }

    for (size_t p = 0; p < CR_NUM_PARTITIONS; p++) {
        if (stask.part_groups[p]) {
            AggState *base = stask.part_groups[p][0].aggs;
            size_t cnt = stask.part_n_groups[p] * n_aggs;
            for (size_t i = 0; i < cnt; i++) {
                agg_state_destroy(&base[i]);
            }
            free(base);
            free(stask.part_groups[p]);
        }
    }
    destroy_partitions(&pp);
    free(fast_exprs);
    free(key_cols);
    free(agg_cols);

    if (stask.status != CR_OK) {
        cr_table_release(out);
        cr_error_set(err, stask.status, "summarise() failed");
        return NULL;
    }
    return out;
}

CrTable *cr_exec_summarise_sel(const CrTable *in_tbl, const uint32_t *sel,
                               size_t n_sel, size_t n_group_cols,
                               char *const *group_cols, size_t n_aggs,
                               const CrAgg *aggs, CrError *err) {
    return cr_exec_summarise_fused(in_tbl, sel, n_sel, n_group_cols, group_cols,
                                   n_aggs, aggs, NULL, err);
}

CrTable *cr_exec_summarise(const CrTable *in_tbl, size_t n_group_cols,
                           char *const *group_cols, size_t n_aggs,
                           const CrAgg *aggs, CrError *err) {
    return cr_exec_summarise_sel(in_tbl, NULL, 0u, n_group_cols, group_cols,
                                 n_aggs, aggs, err);
}
