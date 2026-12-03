#define _POSIX_C_SOURCE 200809L
#include "plan_internal.h"
#include "crunch/ops.h"
#include "crunch/thread_pool.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define J_PARTS 64u
#define J_SHIFT 58u

CR_INLINE uint64_t j_mix64(uint64_t k) {
    k ^= k >> 33;
    k *= 0xff51afd7ed558ccdULL;
    k ^= k >> 33;
    k *= 0xc4ceb9fe1a85ec53ULL;
    k ^= k >> 33;
    return k;
}

static uint64_t j_hash_bytes(const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    uint64_t h = 0x9e3779b97f4a7c15ULL ^ (len * 0xc6a4a7935bd1e995ULL);
    for (size_t i = 0; i < len; i++) {
        h ^= p[i];
        h *= 0x100000001b3ULL;
    }
    return j_mix64(h);
}

static uint64_t j_hash_cell(const CrColumn *col, size_t row) {
    if (!cr_column_is_valid(col, row)) return 0x517cc1b727220a95ULL;
    switch (col->dtype) {
        case CR_TYPE_I64:
        case CR_TYPE_TIMESTAMP_US:
            return j_mix64((uint64_t)((const int64_t *)col->data)[row]);
        case CR_TYPE_I32:
        case CR_TYPE_DATE32:
            return j_mix64((uint64_t)(int64_t)((const int32_t *)col->data)[row]);
        case CR_TYPE_F64: {
            double d = ((const double *)col->data)[row];
            if (d == 0.0) d = 0.0;
            uint64_t u;
            memcpy(&u, &d, 8u);
            return j_mix64(u);
        }
        case CR_TYPE_BOOL:
            return j_mix64((uint64_t)(((const uint8_t *)col->data)[row] != 0));
        case CR_TYPE_STR:
        case CR_TYPE_DICT: {
            CrStringView sv = cr_column_get_sv(col, row);
            return j_hash_bytes(cr_sv_ptr(&sv), sv.len);
        }
    }
    return 0;
}

static bool j_cells_eq(const CrColumn *c1, size_t r1, const CrColumn *c2,
                       size_t r2) {
    bool v1 = cr_column_is_valid(c1, r1);
    bool v2 = cr_column_is_valid(c2, r2);
    if (!v1 || !v2) return false; /* SQL/dplyr standard: NA != NA in joins */

    if ((c1->dtype == CR_TYPE_STR || c1->dtype == CR_TYPE_DICT) &&
        (c2->dtype == CR_TYPE_STR || c2->dtype == CR_TYPE_DICT)) {
        CrStringView a = cr_column_get_sv(c1, r1);
        CrStringView b = cr_column_get_sv(c2, r2);
        if (a.len != b.len) return false;
        if (memcmp(a.prefix, b.prefix, 4u) != 0) return false;
        return memcmp(cr_sv_ptr(&a), cr_sv_ptr(&b), a.len) == 0;
    }
    if ((c1->dtype == CR_TYPE_I64 || c1->dtype == CR_TYPE_I32 ||
         c1->dtype == CR_TYPE_DATE32 || c1->dtype == CR_TYPE_TIMESTAMP_US) &&
        (c2->dtype == CR_TYPE_I64 || c2->dtype == CR_TYPE_I32 ||
         c2->dtype == CR_TYPE_DATE32 || c2->dtype == CR_TYPE_TIMESTAMP_US)) {
        int64_t a = (c1->dtype == CR_TYPE_I32 || c1->dtype == CR_TYPE_DATE32)
                        ? (int64_t)((const int32_t *)c1->data)[r1]
                        : ((const int64_t *)c1->data)[r1];
        int64_t b = (c2->dtype == CR_TYPE_I32 || c2->dtype == CR_TYPE_DATE32)
                        ? (int64_t)((const int32_t *)c2->data)[r2]
                        : ((const int64_t *)c2->data)[r2];
        return a == b;
    }
    if (c1->dtype == CR_TYPE_F64 && c2->dtype == CR_TYPE_F64) {
        return ((const double *)c1->data)[r1] ==
               ((const double *)c2->data)[r2];
    }
    if (c1->dtype == CR_TYPE_BOOL && c2->dtype == CR_TYPE_BOOL) {
        return (((const uint8_t *)c1->data)[r1] != 0) ==
               (((const uint8_t *)c2->data)[r2] != 0);
    }
    return false;
}

static bool j_keys_eq(const CrColumn *const *lcols, const CrColumn *const *rcols,
                      size_t n_keys, size_t lr, size_t rr) {
    for (size_t k = 0; k < n_keys; k++) {
        if (!j_cells_eq(lcols[k], lr, rcols[k], rr)) return false;
    }
    return true;
}

typedef struct JEntry {
    uint64_t hash;
    uint32_t row;
} JEntry;

typedef struct JPartPlan {
    size_t n_rows;
    size_t n_chunks;
    size_t chunk_size;
    size_t *hist;
    uint64_t *hashes;
    JEntry *entries;
    size_t offsets[J_PARTS + 1u];
} JPartPlan;

typedef struct JHashTask {
    const CrColumn *const *cols;
    size_t n_keys;
    uint64_t *hashes;
} JHashTask;

static uint64_t j_hash_row(const CrColumn *const *cols, size_t n_keys, size_t r) {
    if (n_keys == 1u) {
        return j_hash_cell(cols[0], r);
    }
    uint64_t h = 0x9e3779b97f4a7c15ULL;
    for (size_t k = 0; k < n_keys; k++) {
        h ^= j_hash_cell(cols[k], r);
        h = j_mix64(h);
    }
    return h;
}

static void j_hash_worker(size_t s, size_t e, size_t wid, void *ctx) {
    (void)wid;
    JHashTask *t = (JHashTask *)ctx;
    if (t->n_keys == 1u) {
        const CrColumn *c = t->cols[0];
        if (!c->validity && c->dtype == CR_TYPE_I64) {
            const int64_t *vals = (const int64_t *)c->data;
            for (size_t r = s; r < e; r++) t->hashes[r] = j_mix64((uint64_t)vals[r]);
            return;
        }
        if (!c->validity && c->dtype == CR_TYPE_I32) {
            const int32_t *vals = (const int32_t *)c->data;
            for (size_t r = s; r < e; r++) {
                t->hashes[r] = j_mix64((uint64_t)(int64_t)vals[r]);
            }
            return;
        }
        for (size_t r = s; r < e; r++) t->hashes[r] = j_hash_cell(c, r);
        return;
    }
    for (size_t r = s; r < e; r++) {
        t->hashes[r] = j_hash_row(t->cols, t->n_keys, r);
    }
}

static void j_count_worker(size_t sc, size_t ec, size_t wid, void *ctx) {
    (void)wid;
    JPartPlan *pp = (JPartPlan *)ctx;
    for (size_t c = sc; c < ec; c++) {
        size_t s = c * pp->chunk_size;
        size_t e = s + pp->chunk_size;
        if (e > pp->n_rows) e = pp->n_rows;
        size_t *h = pp->hist + c * J_PARTS;
        for (size_t r = s; r < e; r++) {
            h[pp->hashes[r] >> J_SHIFT]++;
        }
    }
}

static void j_scatter_worker(size_t sc, size_t ec, size_t wid, void *ctx) {
    (void)wid;
    JPartPlan *pp = (JPartPlan *)ctx;
    for (size_t c = sc; c < ec; c++) {
        size_t s = c * pp->chunk_size;
        size_t e = s + pp->chunk_size;
        if (e > pp->n_rows) e = pp->n_rows;
        size_t *offs = pp->hist + c * J_PARTS;
        for (size_t r = s; r < e; r++) {
            uint64_t hv = pp->hashes[r];
            size_t dst = offs[hv >> J_SHIFT]++;
            pp->entries[dst].hash = hv;
            pp->entries[dst].row = (uint32_t)r;
        }
    }
}

static bool j_build_parts(const CrColumn *const *cols, size_t n_keys,
                          size_t n_rows, JPartPlan *pp) {
    memset(pp, 0, sizeof(*pp));
    pp->n_rows = n_rows;
    if (n_rows == 0) return true;

    pp->hashes =
        (uint64_t *)cr_aligned_alloc(CR_SIMD_ALIGN, n_rows * sizeof(uint64_t));
    if (!pp->hashes) return false;
    CrThreadPool *pool = cr_pool_global();
    JHashTask ht = {.cols = cols, .n_keys = n_keys, .hashes = pp->hashes};
    cr_pool_parallel_for(pool, n_rows, CR_MORSEL_SIZE, j_hash_worker, &ht);

    pp->chunk_size = CR_MORSEL_SIZE;
    pp->n_chunks = (n_rows + pp->chunk_size - 1u) / pp->chunk_size;
    pp->hist = (size_t *)calloc(pp->n_chunks * J_PARTS, sizeof(size_t));
    pp->entries = (JEntry *)cr_aligned_alloc(CR_SIMD_ALIGN,
                                             n_rows * sizeof(JEntry));
    if (!pp->hist || !pp->entries) {
        cr_aligned_free(pp->hashes);
        free(pp->hist);
        cr_aligned_free(pp->entries);
        memset(pp, 0, sizeof(*pp));
        return false;
    }

    cr_pool_parallel_for(pool, pp->n_chunks, 1u, j_count_worker, pp);
    size_t tot = 0;
    for (size_t p = 0; p < J_PARTS; p++) {
        pp->offsets[p] = tot;
        for (size_t c = 0; c < pp->n_chunks; c++) {
            size_t cnt = pp->hist[c * J_PARTS + p];
            pp->hist[c * J_PARTS + p] = tot;
            tot += cnt;
        }
    }
    pp->offsets[J_PARTS] = tot;
    cr_pool_parallel_for(pool, pp->n_chunks, 1u, j_scatter_worker, pp);

    cr_aligned_free(pp->hashes);
    pp->hashes = NULL;
    free(pp->hist);
    pp->hist = NULL;
    return true;
}

static void j_destroy_parts(JPartPlan *pp) {
    cr_aligned_free(pp->hashes);
    free(pp->hist);
    cr_aligned_free(pp->entries);
    memset(pp, 0, sizeof(*pp));
}

typedef struct JoinPair {
    uint32_t l_row;
    uint32_t r_row;
} JoinPair;

typedef struct JoinProbeTask {
    CrJoinKind kind;
    const JPartPlan *lp;
    const JPartPlan *rp;
    const CrColumn *const *lcols;
    const CrColumn *const *rcols;
    size_t n_keys;
    JoinPair *part_pairs[J_PARTS];
    size_t part_counts[J_PARTS];
    CrStatus status;
} JoinProbeTask;

static bool append_pair(JoinPair **buf, size_t *cnt, size_t *cap, uint32_t l,
                        uint32_t r) {
    if (*cnt == *cap) {
        size_t nc = *cap ? (*cap * 2u) : 64u;
        JoinPair *nb = (JoinPair *)realloc(*buf, nc * sizeof(JoinPair));
        if (!nb) return false;
        *buf = nb;
        *cap = nc;
    }
    (*buf)[(*cnt)++] = (JoinPair){.l_row = l, .r_row = r};
    return true;
}

static void join_probe_worker(size_t sp, size_t ep, size_t wid, void *ctx) {
    (void)wid;
    JoinProbeTask *t = (JoinProbeTask *)ctx;
    bool emit_left_unmatched =
        (t->kind == CR_JOIN_LEFT || t->kind == CR_JOIN_FULL ||
         t->kind == CR_JOIN_ANTI);
    bool emit_right_unmatched =
        (t->kind == CR_JOIN_RIGHT || t->kind == CR_JOIN_FULL);

    for (size_t p = sp; p < ep; p++) {
        size_t ls = t->lp->offsets[p], le = t->lp->offsets[p + 1u];
        size_t rs = t->rp->offsets[p], re = t->rp->offsets[p + 1u];
        size_t ln = le - ls, rn = re - rs;

        JoinPair *out = NULL;
        size_t cnt = 0, cap = 0;

        if (ln == 0 && !emit_right_unmatched) continue;
        if (rn == 0) {
            if (emit_left_unmatched && ln > 0) {
                out = (JoinPair *)malloc(ln * sizeof(JoinPair));
                if (!out) {
                    t->status = CR_ERR_OOM;
                    continue;
                }
                for (size_t i = ls; i < le; i++) {
                    out[cnt++] = (JoinPair){.l_row = t->lp->entries[i].row,
                                            .r_row = UINT32_MAX};
                }
                t->part_pairs[p] = out;
                t->part_counts[p] = cnt;
            }
            continue;
        }

        /* Build chained hash table over right partition [rs, re) */
        size_t nbuckets = 16u;
        while (nbuckets < rn * 2u) nbuckets *= 2u;
        uint32_t *buckets = (uint32_t *)malloc(nbuckets * sizeof(uint32_t));
        uint32_t *next = (uint32_t *)malloc(rn * sizeof(uint32_t));
        uint8_t *r_matched =
            emit_right_unmatched ? (uint8_t *)calloc(rn, 1u) : NULL;
        if (!buckets || !next || (emit_right_unmatched && !r_matched)) {
            free(buckets);
            free(next);
            free(r_matched);
            t->status = CR_ERR_OOM;
            continue;
        }
        memset(buckets, 0xFF, nbuckets * sizeof(uint32_t));
        size_t bmask = nbuckets - 1u;

        for (size_t j = 0; j < rn; j++) {
            size_t b = (size_t)t->rp->entries[rs + j].hash & bmask;
            next[j] = buckets[b];
            buckets[b] = (uint32_t)j;
        }

        /* Probe left partition */
        for (size_t i = ls; i < le; i++) {
            uint64_t hv = t->lp->entries[i].hash;
            uint32_t lrow = t->lp->entries[i].row;
            size_t b = (size_t)hv & bmask;
            bool matched = false;

            for (uint32_t j = buckets[b]; j != UINT32_MAX; j = next[j]) {
                uint32_t rrow = t->rp->entries[rs + j].row;
                if (t->rp->entries[rs + j].hash == hv &&
                    j_keys_eq(t->lcols, t->rcols, t->n_keys, lrow, rrow)) {
                    matched = true;
                    if (r_matched) r_matched[j] = 1u;
                    if (t->kind == CR_JOIN_SEMI) {
                        if (!append_pair(&out, &cnt, &cap, lrow, UINT32_MAX))
                            t->status = CR_ERR_OOM;
                        break;
                    } else if (t->kind != CR_JOIN_ANTI) {
                        if (!append_pair(&out, &cnt, &cap, lrow, rrow))
                            t->status = CR_ERR_OOM;
                    }
                }
            }
            if (!matched && emit_left_unmatched) {
                if (!append_pair(&out, &cnt, &cap, lrow, UINT32_MAX))
                    t->status = CR_ERR_OOM;
            }
        }

        if (emit_right_unmatched) {
            for (size_t j = 0; j < rn; j++) {
                if (!r_matched[j]) {
                    if (!append_pair(&out, &cnt, &cap, UINT32_MAX,
                                     t->rp->entries[rs + j].row)) {
                        t->status = CR_ERR_OOM;
                    }
                }
            }
        }

        free(buckets);
        free(next);
        free(r_matched);
        t->part_pairs[p] = out;
        t->part_counts[p] = cnt;
    }
}

typedef struct DirectProbeTask {
    CrJoinKind kind;
    size_t n_left;
    size_t n_workers;
    const CrColumn *const *lcols;
    const CrColumn *const *rcols;
    size_t n_keys;
    const uint64_t *r_hashes;
    const uint32_t *buckets;
    const uint32_t *next;
    size_t bmask;
    JoinPair **w_pairs;
    size_t *w_counts;
    CrStatus status;
} DirectProbeTask;

static void direct_probe_worker(size_t sw, size_t ew, size_t wid, void *ctx) {
    (void)wid;
    DirectProbeTask *t = (DirectProbeTask *)ctx;
    bool emit_unmatched =
        (t->kind == CR_JOIN_LEFT || t->kind == CR_JOIN_ANTI);
    bool one_i64 = (t->n_keys == 1u && !t->lcols[0]->validity &&
                    !t->rcols[0]->validity && t->lcols[0]->dtype == CR_TYPE_I64 &&
                    t->rcols[0]->dtype == CR_TYPE_I64);
    const int64_t *l_i64 = one_i64 ? (const int64_t *)t->lcols[0]->data : NULL;
    const int64_t *r_i64 = one_i64 ? (const int64_t *)t->rcols[0]->data : NULL;

    for (size_t w = sw; w < ew; w++) {
        size_t rs = (w * t->n_left) / t->n_workers;
        size_t re = ((w + 1u) * t->n_left) / t->n_workers;
        if (rs >= re) continue;

        size_t cap = (re - rs);
        if (cap < 64u) cap = 64u;
        JoinPair *out = (JoinPair *)malloc(cap * sizeof(JoinPair));
        if (!out) {
            t->status = CR_ERR_OOM;
            continue;
        }
        size_t cnt = 0;

        for (size_t lr = rs; lr < re; lr++) {
            uint64_t hv = one_i64 ? j_mix64((uint64_t)l_i64[lr])
                                  : j_hash_row(t->lcols, t->n_keys, lr);
            size_t b = (size_t)hv & t->bmask;
            bool matched = false;

            if (one_i64) {
                int64_t lk = l_i64[lr];
                for (uint32_t jr = t->buckets[b]; jr != UINT32_MAX;
                     jr = t->next[jr]) {
                    if (t->r_hashes[jr] == hv && lk == r_i64[jr]) {
                        matched = true;
                        if (t->kind == CR_JOIN_SEMI) {
                            if (!append_pair(&out, &cnt, &cap, (uint32_t)lr,
                                             UINT32_MAX)) {
                                t->status = CR_ERR_OOM;
                            }
                            break;
                        } else if (t->kind != CR_JOIN_ANTI) {
                            if (!append_pair(&out, &cnt, &cap, (uint32_t)lr,
                                             jr)) {
                                t->status = CR_ERR_OOM;
                            }
                        } else {
                            break;
                        }
                    }
                }
            } else {
                for (uint32_t jr = t->buckets[b]; jr != UINT32_MAX;
                     jr = t->next[jr]) {
                    if (t->r_hashes[jr] == hv &&
                        j_keys_eq(t->lcols, t->rcols, t->n_keys, lr, jr)) {
                        matched = true;
                        if (t->kind == CR_JOIN_SEMI) {
                            if (!append_pair(&out, &cnt, &cap, (uint32_t)lr,
                                             UINT32_MAX)) {
                                t->status = CR_ERR_OOM;
                            }
                            break;
                        } else if (t->kind != CR_JOIN_ANTI) {
                            if (!append_pair(&out, &cnt, &cap, (uint32_t)lr,
                                             jr)) {
                                t->status = CR_ERR_OOM;
                            }
                        } else {
                            break;
                        }
                    }
                }
            }
            if (!matched && emit_unmatched) {
                if (!append_pair(&out, &cnt, &cap, (uint32_t)lr, UINT32_MAX)) {
                    t->status = CR_ERR_OOM;
                }
            }
        }
        t->w_pairs[w] = out;
        t->w_counts[w] = cnt;
    }
}

typedef struct JoinMatTask {
    const CrColumn *src;
    const CrColumn *fallback_right_key;
    const JoinPair *pairs;
    bool use_left;
    bool fast_nonnull;
    CrColumn *dst;
    CrArena *worker_arenas;
} JoinMatTask;

static void join_mat_worker(size_t start, size_t end, size_t worker_id,
                            void *ctx) {
    JoinMatTask *t = (JoinMatTask *)ctx;
    const JoinPair *pairs = t->pairs;
    const CrColumn *src = t->src;
    CrColumn *dst = t->dst;
    CrDType out_dt = dst->dtype;

    if (t->fast_nonnull) {
        if (out_dt == CR_TYPE_I64 || out_dt == CR_TYPE_F64 ||
            out_dt == CR_TYPE_TIMESTAMP_US) {
            uint64_t *d = (uint64_t *)dst->data;
            const uint64_t *s = (const uint64_t *)src->data;
            if (t->use_left) {
                for (size_t i = start; i < end; i++) d[i] = s[pairs[i].l_row];
            } else {
                for (size_t i = start; i < end; i++) d[i] = s[pairs[i].r_row];
            }
            return;
        }
        if (out_dt == CR_TYPE_I32 || out_dt == CR_TYPE_DATE32) {
            uint32_t *d = (uint32_t *)dst->data;
            const uint32_t *s = (const uint32_t *)src->data;
            if (t->use_left) {
                for (size_t i = start; i < end; i++) d[i] = s[pairs[i].l_row];
            } else {
                for (size_t i = start; i < end; i++) d[i] = s[pairs[i].r_row];
            }
            return;
        }
        if (out_dt == CR_TYPE_BOOL) {
            uint8_t *d = (uint8_t *)dst->data;
            const uint8_t *s = (const uint8_t *)src->data;
            if (t->use_left) {
                for (size_t i = start; i < end; i++) d[i] = s[pairs[i].l_row];
            } else {
                for (size_t i = start; i < end; i++) d[i] = s[pairs[i].r_row];
            }
            return;
        }
        if (out_dt == CR_TYPE_STR) {
            CrStringView *d = (CrStringView *)dst->data;
            const CrStringView *s = (const CrStringView *)src->data;
            CrArena *wa = &t->worker_arenas[worker_id];
            for (size_t i = start; i < end; i++) {
                uint32_t row = t->use_left ? pairs[i].l_row : pairs[i].r_row;
                const CrStringView *sv = &s[row];
                if (sv->len <= CR_STR_INLINE_MAX) {
                    d[i] = *sv;
                } else {
                    d[i].len = sv->len;
                    memcpy(d[i].prefix, sv->prefix, 4u);
                    d[i].data.ptr = cr_arena_strdup(wa, cr_sv_ptr(sv), sv->len);
                }
            }
            return;
        }
    }

    size_t esz = cr_dtype_size(out_dt);
    for (size_t i = start; i < end; i++) {
        uint32_t row = t->use_left ? pairs[i].l_row : pairs[i].r_row;
        const CrColumn *pick = src;
        if (row == UINT32_MAX && t->fallback_right_key) {
            row = pairs[i].r_row;
            pick = t->fallback_right_key;
        }
        if (row == UINT32_MAX || !cr_column_is_valid(pick, row)) {
            cr_column_set_null(dst, i, true);
            continue;
        }
        if (out_dt == CR_TYPE_STR) {
            CrStringView sv = cr_column_get_sv(pick, row);
            CrStringView *dsv = &((CrStringView *)dst->data)[i];
            if (sv.len <= CR_STR_INLINE_MAX) {
                *dsv = sv;
            } else {
                dsv->len = sv.len;
                memcpy(dsv->prefix, sv.prefix, 4u);
                dsv->data.ptr = cr_arena_strdup(&t->worker_arenas[worker_id],
                                                cr_sv_ptr(&sv), sv.len);
            }
        } else {
            memcpy((uint8_t *)dst->data + i * esz,
                   (const uint8_t *)pick->data + (size_t)row * esz, esz);
        }
    }
}

static CrStatus materialize_join_col(const CrColumn *src, const JoinPair *pairs,
                                     size_t n_out, bool use_left,
                                     bool can_have_unmatched,
                                     const CrColumn *fallback_right_key,
                                     const char *out_name, CrColumn *dst) {
    CrDType out_dt = (src->dtype == CR_TYPE_DICT) ? CR_TYPE_STR : src->dtype;
    bool might_have_nulls = can_have_unmatched || (src->validity != NULL) ||
                            (fallback_right_key && fallback_right_key->validity);
    bool fast_nonnull = !might_have_nulls && !fallback_right_key &&
                        src->dtype != CR_TYPE_DICT;
    CrStatus st = (fast_nonnull && n_out > 0)
                      ? cr_column_init_uninit(dst, out_name, out_dt, n_out)
                      : cr_column_init(dst, out_name, out_dt, n_out);
    if (st != CR_OK) return st;
    dst->len = n_out;
    dst->storage->len = n_out;
    if (n_out == 0) return CR_OK;

    if (might_have_nulls) {
        st = cr_column_ensure_validity(dst);
        if (st != CR_OK) return st;
    }
    CrThreadPool *pool = cr_pool_global();
    size_t nt = cr_pool_num_threads(pool);
    if (nt == 0) nt = 1u;
    CrArena *warenas =
        (out_dt == CR_TYPE_STR) ? (CrArena *)calloc(nt, sizeof(CrArena)) : NULL;
    if (warenas) {
        for (size_t w = 0; w < nt; w++) cr_arena_init(&warenas[w], 65536u);
    }
    JoinMatTask task = {.src = src,
                        .fallback_right_key = fallback_right_key,
                        .pairs = pairs,
                        .use_left = use_left,
                        .fast_nonnull = fast_nonnull,
                        .dst = dst,
                        .worker_arenas = warenas};
    cr_pool_parallel_for(pool, n_out, 4096u, join_mat_worker, &task);
    if (warenas) {
        for (size_t w = 0; w < nt; w++) {
            cr_arena_splice(&dst->storage->str_arena, &warenas[w]);
        }
        free(warenas);
    }
    return CR_OK;
}

CrTable *cr_exec_join(const CrTable *left, const CrTable *right,
                      CrJoinKind kind, size_t n_keys,
                      char *const *left_keys, char *const *right_keys,
                      CrError *err) {
    if (!left || !right || n_keys == 0 || !left_keys || !right_keys) {
        cr_error_set(err, CR_ERR_INVALID_ARG, "Invalid join() arguments");
        return NULL;
    }

    const CrColumn **lcols =
        (const CrColumn **)calloc(n_keys, sizeof(CrColumn *));
    const CrColumn **rcols =
        (const CrColumn **)calloc(n_keys, sizeof(CrColumn *));
    ptrdiff_t *lkey_col_idx = (ptrdiff_t *)calloc(n_keys, sizeof(ptrdiff_t));
    bool *r_is_key = (bool *)calloc(right->n_cols ? right->n_cols : 1u,
                                    sizeof(bool));
    if (!lcols || !rcols || !lkey_col_idx || !r_is_key) {
        free(lcols);
        free(rcols);
        free(lkey_col_idx);
        free(r_is_key);
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return NULL;
    }

    for (size_t k = 0; k < n_keys; k++) {
        ptrdiff_t li = cr_table_find_col(left, left_keys[k]);
        ptrdiff_t ri = cr_table_find_col(right, right_keys[k]);
        if (li < 0 || ri < 0) {
            cr_error_set(err, CR_ERR_NOT_FOUND, "Join key '%s' not found",
                         li < 0 ? left_keys[k] : right_keys[k]);
            free(lcols);
            free(rcols);
            free(lkey_col_idx);
            free(r_is_key);
            return NULL;
        }
        lcols[k] = &left->cols[li];
        rcols[k] = &right->cols[ri];
        lkey_col_idx[k] = li;
        r_is_key[ri] = true;
    }

    JoinPair *all_pairs = NULL;
    size_t total_out = 0;

    bool use_direct =
        (right->n_rows > 0 && right->n_rows <= 524288u &&
         left->n_rows >= 2u * right->n_rows &&
         (kind == CR_JOIN_INNER || kind == CR_JOIN_LEFT ||
          kind == CR_JOIN_SEMI || kind == CR_JOIN_ANTI));

    if (use_direct) {
        CrThreadPool *pool = cr_pool_global();
        size_t rn = right->n_rows;
        uint64_t *r_hashes = (uint64_t *)cr_aligned_alloc(
            CR_SIMD_ALIGN, rn * sizeof(uint64_t));
        size_t nbuckets = 16u;
        while (nbuckets < rn * 2u) nbuckets *= 2u;
        uint32_t *buckets = (uint32_t *)malloc(nbuckets * sizeof(uint32_t));
        uint32_t *next = (uint32_t *)malloc(rn * sizeof(uint32_t));
        size_t nt = cr_pool_num_threads(pool);
        if (nt == 0) nt = 1u;
        JoinPair **w_pairs = (JoinPair **)calloc(nt, sizeof(JoinPair *));
        size_t *w_counts = (size_t *)calloc(nt, sizeof(size_t));
        if (!r_hashes || !buckets || !next || !w_pairs || !w_counts) {
            cr_aligned_free(r_hashes);
            free(buckets);
            free(next);
            free(w_pairs);
            free(w_counts);
            free(lcols);
            free(rcols);
            free(lkey_col_idx);
            free(r_is_key);
            cr_error_set(err, CR_ERR_OOM, "Out of memory in join");
            return NULL;
        }
        JHashTask rht = {.cols = rcols, .n_keys = n_keys, .hashes = r_hashes};
        cr_pool_parallel_for(pool, rn, CR_MORSEL_SIZE, j_hash_worker, &rht);
        memset(buckets, 0xFF, nbuckets * sizeof(uint32_t));
        size_t bmask = nbuckets - 1u;
        for (size_t jr = 0; jr < rn; jr++) {
            size_t b = (size_t)r_hashes[jr] & bmask;
            next[jr] = buckets[b];
            buckets[b] = (uint32_t)jr;
        }

        DirectProbeTask dtask = {.kind = kind,
                                 .n_left = left->n_rows,
                                 .n_workers = nt,
                                 .lcols = lcols,
                                 .rcols = rcols,
                                 .n_keys = n_keys,
                                 .r_hashes = r_hashes,
                                 .buckets = buckets,
                                 .next = next,
                                 .bmask = bmask,
                                 .w_pairs = w_pairs,
                                 .w_counts = w_counts,
                                 .status = CR_OK};
        cr_pool_parallel_for(pool, nt, 1u, direct_probe_worker, &dtask);

        for (size_t w = 0; w < nt; w++) total_out += w_counts[w];
        if (dtask.status == CR_OK && total_out > 0) {
            all_pairs = (JoinPair *)malloc(total_out * sizeof(JoinPair));
            if (!all_pairs) dtask.status = CR_ERR_OOM;
        }
        size_t pos = 0;
        for (size_t w = 0; w < nt; w++) {
            if (dtask.status == CR_OK && w_counts[w] > 0) {
                memcpy(all_pairs + pos, w_pairs[w],
                       w_counts[w] * sizeof(JoinPair));
                pos += w_counts[w];
            }
            free(w_pairs[w]);
        }
        cr_aligned_free(r_hashes);
        free(buckets);
        free(next);
        free(w_pairs);
        free(w_counts);

        if (dtask.status != CR_OK) {
            free(all_pairs);
            free(lcols);
            free(rcols);
            free(lkey_col_idx);
            free(r_is_key);
            cr_error_set(err, dtask.status, "Join probe failed");
            return NULL;
        }
    } else {
        JPartPlan lp, rp;
        if (!j_build_parts(lcols, n_keys, left->n_rows, &lp) ||
            !j_build_parts(rcols, n_keys, right->n_rows, &rp)) {
            j_destroy_parts(&lp);
            j_destroy_parts(&rp);
            free(lcols);
            free(rcols);
            free(lkey_col_idx);
            free(r_is_key);
            cr_error_set(err, CR_ERR_OOM, "Out of memory partitioning join");
            return NULL;
        }

        JoinProbeTask ptask;
        memset(&ptask, 0, sizeof(ptask));
        ptask.kind = kind;
        ptask.lp = &lp;
        ptask.rp = &rp;
        ptask.lcols = lcols;
        ptask.rcols = rcols;
        ptask.n_keys = n_keys;
        ptask.status = CR_OK;

        cr_pool_parallel_for(cr_pool_global(), J_PARTS, 1u, join_probe_worker,
                             &ptask);

        for (size_t p = 0; p < J_PARTS; p++) total_out += ptask.part_counts[p];

        if (ptask.status == CR_OK && total_out > 0) {
            all_pairs = (JoinPair *)malloc(total_out * sizeof(JoinPair));
            if (!all_pairs) ptask.status = CR_ERR_OOM;
        }
        size_t pos = 0;
        for (size_t p = 0; p < J_PARTS; p++) {
            if (ptask.status == CR_OK && ptask.part_counts[p] > 0) {
                memcpy(all_pairs + pos, ptask.part_pairs[p],
                       ptask.part_counts[p] * sizeof(JoinPair));
                pos += ptask.part_counts[p];
            }
            free(ptask.part_pairs[p]);
        }
        j_destroy_parts(&lp);
        j_destroy_parts(&rp);

        if (ptask.status != CR_OK) {
            free(all_pairs);
            free(lcols);
            free(rcols);
            free(lkey_col_idx);
            free(r_is_key);
            cr_error_set(err, ptask.status, "Join probe failed");
            return NULL;
        }
    }

    bool include_right_cols =
        (kind != CR_JOIN_SEMI && kind != CR_JOIN_ANTI);
    size_t n_r_nonkey = 0;
    if (include_right_cols) {
        for (size_t rc = 0; rc < right->n_cols; rc++) {
            if (!r_is_key[rc]) n_r_nonkey++;
        }
    }

    CrTable *out = cr_table_create(left->n_cols + n_r_nonkey);
    if (!out) {
        free(all_pairs);
        free(lcols);
        free(rcols);
        free(lkey_col_idx);
        free(r_is_key);
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return NULL;
    }

    bool can_unmatch = (kind == CR_JOIN_LEFT || kind == CR_JOIN_RIGHT ||
                        kind == CR_JOIN_FULL);

    for (size_t lc = 0; lc < left->n_cols; lc++) {
        const CrColumn *fallback = NULL;
        if (kind == CR_JOIN_RIGHT || kind == CR_JOIN_FULL) {
            for (size_t k = 0; k < n_keys; k++) {
                if ((size_t)lkey_col_idx[k] == lc) {
                    fallback = rcols[k];
                    break;
                }
            }
        }
        CrColumn col;
        if (materialize_join_col(&left->cols[lc], all_pairs, total_out, true,
                                 can_unmatch && !fallback, fallback,
                                 left->cols[lc].name, &col) !=
            CR_OK) {
            cr_table_release(out);
            out = NULL;
            cr_error_set(err, CR_ERR_OOM, "Out of memory");
            goto cleanup;
        }
        cr_table_add_column_move(out, &col);
    }

    if (include_right_cols) {
        for (size_t rc = 0; rc < right->n_cols; rc++) {
            if (r_is_key[rc]) continue;
            const char *rname = right->cols[rc].name;
            char name_buf[256];
            if (cr_table_find_col(out, rname) >= 0) {
                snprintf(name_buf, sizeof(name_buf), "%s.y", rname);
                rname = name_buf;
            }
            CrColumn col;
            if (materialize_join_col(&right->cols[rc], all_pairs, total_out,
                                     false, can_unmatch, NULL, rname, &col) !=
                CR_OK) {
                cr_table_release(out);
                out = NULL;
                cr_error_set(err, CR_ERR_OOM, "Out of memory");
                goto cleanup;
            }
            cr_table_add_column_move(out, &col);
        }
    }

cleanup:
    free(all_pairs);
    free(lcols);
    free(rcols);
    free(lkey_col_idx);
    free(r_is_key);
    return out;
}
