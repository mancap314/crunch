#define _POSIX_C_SOURCE 200809L
#include "crunch/ops.h"
#include "crunch/thread_pool.h"

#include <float.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

CR_INLINE uint64_t w_mix64(uint64_t k) {
    k ^= k >> 33;
    k *= 0xff51afd7ed558ccdULL;
    k ^= k >> 33;
    k *= 0xc4ceb9fe1a85ec53ULL;
    k ^= k >> 33;
    return k;
}

static uint64_t w_hash_cell(const CrColumn *col, size_t row) {
    if (!cr_column_is_valid(col, row)) return 0x517cc1b727220a95ULL;
    switch (col->dtype) {
        case CR_TYPE_I64:
        case CR_TYPE_TIMESTAMP_US:
            return w_mix64((uint64_t)((const int64_t *)col->data)[row]);
        case CR_TYPE_I32:
        case CR_TYPE_DATE32:
        case CR_TYPE_DICT:
            return w_mix64((uint64_t)((const int32_t *)col->data)[row]);
        case CR_TYPE_F64: {
            double d = ((const double *)col->data)[row];
            if (d == 0.0) d = 0.0;
            uint64_t u;
            memcpy(&u, &d, 8u);
            return w_mix64(u);
        }
        case CR_TYPE_BOOL:
            return w_mix64((uint64_t)(((const uint8_t *)col->data)[row] != 0));
        case CR_TYPE_STR: {
            const CrStringView *sv = &((const CrStringView *)col->data)[row];
            const char *p = cr_sv_ptr(sv);
            uint64_t h = 0x9e3779b97f4a7c15ULL ^ sv->len;
            for (size_t i = 0; i < sv->len; i++) {
                h ^= (uint8_t)p[i];
                h *= 0x100000001b3ULL;
            }
            return w_mix64(h);
        }
    }
    return 0;
}

static bool w_cells_eq(const CrColumn *col, size_t r1, size_t r2) {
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

typedef struct WinGroups {
    size_t n_rows;
    size_t n_groups;
    uint32_t *grp_offsets; /* CSR: n_groups + 1 */
    uint32_t *grp_rows;    /* CSR: n_rows in original row order per group */
} WinGroups;

static bool build_win_groups(const CrTable *tbl, size_t n_gcols,
                             char *const *gcols, WinGroups *wg, CrError *err) {
    memset(wg, 0, sizeof(*wg));
    size_t n = tbl->n_rows;
    wg->n_rows = n;
    if (n == 0) return true;

    if (n_gcols == 0) {
        wg->n_groups = 1u;
        wg->grp_offsets = (uint32_t *)malloc(2u * sizeof(uint32_t));
        wg->grp_rows = (uint32_t *)malloc(n * sizeof(uint32_t));
        if (!wg->grp_offsets || !wg->grp_rows) {
            free(wg->grp_offsets);
            free(wg->grp_rows);
            cr_error_set(err, CR_ERR_OOM, "Out of memory");
            return false;
        }
        wg->grp_offsets[0] = 0u;
        wg->grp_offsets[1] = (uint32_t)n;
        for (size_t r = 0; r < n; r++) wg->grp_rows[r] = (uint32_t)r;
        return true;
    }

    const CrColumn **kcols =
        (const CrColumn **)calloc(n_gcols, sizeof(CrColumn *));
    if (!kcols) {
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return false;
    }
    for (size_t k = 0; k < n_gcols; k++) {
        ptrdiff_t idx = cr_table_find_col(tbl, gcols[k]);
        if (idx < 0) {
            cr_error_set(err, CR_ERR_NOT_FOUND, "Group column '%s' not found",
                         gcols[k]);
            free(kcols);
            return false;
        }
        kcols[k] = &tbl->cols[idx];
    }

    size_t ht_cap = 32u;
    while (ht_cap < n * 2u) ht_cap *= 2u;
    uint32_t *ht = (uint32_t *)malloc(ht_cap * sizeof(uint32_t));
    uint32_t *rep = (uint32_t *)malloc(n * sizeof(uint32_t));
    uint32_t *row_gid = (uint32_t *)malloc(n * sizeof(uint32_t));
    uint32_t *counts = (uint32_t *)calloc(n, sizeof(uint32_t));
    if (!ht || !rep || !row_gid || !counts) {
        free(ht);
        free(rep);
        free(row_gid);
        free(counts);
        free(kcols);
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return false;
    }
    memset(ht, 0xFF, ht_cap * sizeof(uint32_t));
    size_t mask = ht_cap - 1u;
    size_t ng = 0;

    for (size_t r = 0; r < n; r++) {
        uint64_t hv = 0x9e3779b97f4a7c15ULL;
        for (size_t k = 0; k < n_gcols; k++) {
            hv = w_mix64(hv ^ w_hash_cell(kcols[k], r));
        }
        size_t slot = (size_t)hv & mask;
        uint32_t gid = UINT32_MAX;
        while (ht[slot] != UINT32_MAX) {
            uint32_t cand = ht[slot];
            bool eq = true;
            for (size_t k = 0; k < n_gcols; k++) {
                if (!w_cells_eq(kcols[k], rep[cand], r)) {
                    eq = false;
                    break;
                }
            }
            if (eq) {
                gid = cand;
                break;
            }
            slot = (slot + 1u) & mask;
        }
        if (gid == UINT32_MAX) {
            gid = (uint32_t)ng++;
            rep[gid] = (uint32_t)r;
            ht[slot] = gid;
        }
        row_gid[r] = gid;
        counts[gid]++;
    }
    free(ht);
    free(rep);
    free(kcols);

    wg->n_groups = ng;
    wg->grp_offsets = (uint32_t *)malloc((ng + 1u) * sizeof(uint32_t));
    wg->grp_rows = (uint32_t *)malloc(n * sizeof(uint32_t));
    uint32_t *cursors = (uint32_t *)malloc(ng * sizeof(uint32_t));
    if (!wg->grp_offsets || !wg->grp_rows || !cursors) {
        free(wg->grp_offsets);
        free(wg->grp_rows);
        free(cursors);
        free(row_gid);
        free(counts);
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return false;
    }

    uint32_t acc = 0;
    for (size_t g = 0; g < ng; g++) {
        wg->grp_offsets[g] = acc;
        cursors[g] = acc;
        acc += counts[g];
    }
    wg->grp_offsets[ng] = acc;

    for (size_t r = 0; r < n; r++) {
        uint32_t g = row_gid[r];
        wg->grp_rows[cursors[g]++] = (uint32_t)r;
    }

    free(cursors);
    free(row_gid);
    free(counts);
    return true;
}

static void destroy_win_groups(WinGroups *wg) {
    free(wg->grp_offsets);
    free(wg->grp_rows);
    memset(wg, 0, sizeof(*wg));
}

static CrStatus eval_single_window_node(CrTable *work_tbl, const WinGroups *wg,
                                       const CrExpr *wexpr,
                                       const char *out_name, CrColumn *out_col,
                                       CrError *err) {
    size_t n = work_tbl->n_rows;
    CrDType dt;
    if (cr_expr_infer_type(wexpr, work_tbl, &dt, err) != CR_OK) {
        return err->code;
    }

    CrStatus st = cr_column_init(out_col, out_name, dt, n);
    if (st != CR_OK) {
        cr_error_set(err, st, "Out of memory");
        return st;
    }
    out_col->len = n;
    out_col->storage->len = n;

    if (wexpr->kind == CR_EXPR_WIN_ROW_NUMBER) {
        int64_t *dst = (int64_t *)out_col->data;
        for (size_t g = 0; g < wg->n_groups; g++) {
            uint32_t s = wg->grp_offsets[g], e = wg->grp_offsets[g + 1u];
            for (uint32_t pos = s; pos < e; pos++) {
                dst[wg->grp_rows[pos]] = (int64_t)(pos - s + 1u);
            }
        }
        return CR_OK;
    }

    if (wexpr->kind == CR_EXPR_WIN_COUNT) {
        int64_t *dst = (int64_t *)out_col->data;
        for (size_t g = 0; g < wg->n_groups; g++) {
            uint32_t s = wg->grp_offsets[g], e = wg->grp_offsets[g + 1u];
            int64_t cnt = (int64_t)(e - s);
            for (uint32_t pos = s; pos < e; pos++) {
                dst[wg->grp_rows[pos]] = cnt;
            }
        }
        return CR_OK;
    }

    /* Evaluate inner lhs expression into temporary column */
    CrDType inner_dt;
    if (cr_expr_infer_type(wexpr->lhs, work_tbl, &inner_dt, err) != CR_OK) {
        cr_column_destroy(out_col);
        return err->code;
    }
    CrColumn src_col;
    if (cr_column_init(&src_col, "__win_arg", inner_dt, n) != CR_OK) {
        cr_column_destroy(out_col);
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return CR_ERR_OOM;
    }
    src_col.len = n;
    src_col.storage->len = n;
    if (cr_expr_eval_into(wexpr->lhs, work_tbl, NULL, 0u, n, &src_col, 0u,
                          err) != CR_OK) {
        cr_column_destroy(&src_col);
        cr_column_destroy(out_col);
        return err->code;
    }

    if (wexpr->kind == CR_EXPR_WIN_LAG || wexpr->kind == CR_EXPR_WIN_LEAD) {
        int64_t off = wexpr->lit.offset;
        if (off < 0) off = 0;
        CrColumn def_col;
        bool has_def = (wexpr->rhs != NULL);
        if (has_def) {
            if (cr_column_init(&def_col, "__win_def", dt, n) != CR_OK ||
                cr_expr_eval_into(wexpr->rhs, work_tbl, NULL, 0u, n, &def_col,
                                  0u, err) != CR_OK) {
                cr_column_destroy(&def_col);
                cr_column_destroy(&src_col);
                cr_column_destroy(out_col);
                return err->code;
            }
        }
        size_t esz = cr_dtype_size(dt);
        for (size_t g = 0; g < wg->n_groups; g++) {
            uint32_t s = wg->grp_offsets[g], e = wg->grp_offsets[g + 1u];
            int64_t glen = (int64_t)(e - s);
            for (int64_t idx = 0; idx < glen; idx++) {
                uint32_t dst_r = wg->grp_rows[s + (uint32_t)idx];
                int64_t src_idx = (wexpr->kind == CR_EXPR_WIN_LAG)
                                      ? (idx - off)
                                      : (idx + off);
                if (src_idx >= 0 && src_idx < glen) {
                    uint32_t src_r = wg->grp_rows[s + (uint32_t)src_idx];
                    if (!cr_column_is_valid(&src_col, src_r)) {
                        cr_column_set_null(out_col, dst_r, true);
                    } else {
                        memcpy((uint8_t *)out_col->data + dst_r * esz,
                               (const uint8_t *)src_col.data + src_r * esz,
                               esz);
                    }
                } else if (has_def && cr_column_is_valid(&def_col, dst_r)) {
                    memcpy((uint8_t *)out_col->data + dst_r * esz,
                           (const uint8_t *)def_col.data + dst_r * esz, esz);
                } else {
                    cr_column_set_null(out_col, dst_r, true);
                }
            }
        }
        if (has_def) cr_column_destroy(&def_col);
        cr_column_destroy(&src_col);
        return CR_OK;
    }

    /* WIN_SUM / WIN_MEAN / WIN_MIN / WIN_MAX */
    for (size_t g = 0; g < wg->n_groups; g++) {
        uint32_t s = wg->grp_offsets[g], e = wg->grp_offsets[g + 1u];
        if (dt == CR_TYPE_I64) {
            int64_t acc = 0;
            int64_t mn = INT64_MAX, mx = INT64_MIN;
            size_t valid_cnt = 0;
            const int64_t *sv = (const int64_t *)src_col.data;
            for (uint32_t pos = s; pos < e; pos++) {
                uint32_t r = wg->grp_rows[pos];
                if (!cr_column_is_valid(&src_col, r)) continue;
                int64_t v = sv[r];
                acc += v;
                if (v < mn) mn = v;
                if (v > mx) mx = v;
                valid_cnt++;
            }
            int64_t out_v = (wexpr->kind == CR_EXPR_WIN_SUM)
                                ? acc
                                : (wexpr->kind == CR_EXPR_WIN_MIN ? mn : mx);
            bool is_na =
                (valid_cnt == 0 && wexpr->kind != CR_EXPR_WIN_SUM);
            int64_t *dv = (int64_t *)out_col->data;
            for (uint32_t pos = s; pos < e; pos++) {
                uint32_t r = wg->grp_rows[pos];
                if (is_na) cr_column_set_null(out_col, r, true);
                else dv[r] = out_v;
            }
        } else {
            double acc = 0.0, mn = DBL_MAX, mx = -DBL_MAX;
            size_t valid_cnt = 0;
            for (uint32_t pos = s; pos < e; pos++) {
                uint32_t r = wg->grp_rows[pos];
                if (!cr_column_is_valid(&src_col, r)) continue;
                double v = (src_col.dtype == CR_TYPE_F64)
                               ? ((const double *)src_col.data)[r]
                               : (double)((const int64_t *)src_col.data)[r];
                acc += v;
                if (v < mn) mn = v;
                if (v > mx) mx = v;
                valid_cnt++;
            }
            double out_v = 0.0;
            if (wexpr->kind == CR_EXPR_WIN_SUM) out_v = acc;
            else if (wexpr->kind == CR_EXPR_WIN_MEAN)
                out_v = valid_cnt ? (acc / (double)valid_cnt) : 0.0;
            else if (wexpr->kind == CR_EXPR_WIN_MIN) out_v = mn;
            else out_v = mx;

            bool is_na =
                (valid_cnt == 0 && wexpr->kind != CR_EXPR_WIN_SUM);
            double *dv = (double *)out_col->data;
            for (uint32_t pos = s; pos < e; pos++) {
                uint32_t r = wg->grp_rows[pos];
                if (is_na) cr_column_set_null(out_col, r, true);
                else dv[r] = out_v;
            }
        }
    }

    cr_column_destroy(&src_col);
    return CR_OK;
}

static CrExpr *rewrite_windows_in_expr(const CrExpr *e, CrTable *work_tbl,
                                       const WinGroups *wg, int *counter,
                                       CrError *err) {
    if (!e) return NULL;
    if (e->kind >= CR_EXPR_WIN_ROW_NUMBER && e->kind <= CR_EXPR_WIN_LEAD) {
        char tmp_name[64];
        snprintf(tmp_name, sizeof(tmp_name), "__cr_win_%d", (*counter)++);
        CrColumn wc;
        if (eval_single_window_node(work_tbl, wg, e, tmp_name, &wc, err) !=
            CR_OK) {
            return NULL;
        }
        cr_table_add_column_move(work_tbl, &wc);
        return cr_col(tmp_name);
    }

    CrExpr *nl = NULL, *nr = NULL;
    if (e->lhs) {
        nl = rewrite_windows_in_expr(e->lhs, work_tbl, wg, counter, err);
        if (!nl) return NULL;
    }
    if (e->rhs) {
        nr = rewrite_windows_in_expr(e->rhs, work_tbl, wg, counter, err);
        if (!nr) {
            if (nl) cr_expr_release(cr_expr_retain(nl));
            return NULL;
        }
    }

    switch (e->kind) {
        case CR_EXPR_ALIAS: return cr_as(e->name, nl);
        case CR_EXPR_NOT: return cr_not(nl);
        case CR_EXPR_ADD: return cr_add(nl, nr);
        case CR_EXPR_SUB: return cr_sub(nl, nr);
        case CR_EXPR_MUL: return cr_mul(nl, nr);
        case CR_EXPR_DIV: return cr_div(nl, nr);
        case CR_EXPR_EQ: return cr_eq(nl, nr);
        case CR_EXPR_NE: return cr_ne(nl, nr);
        case CR_EXPR_LT: return cr_lt(nl, nr);
        case CR_EXPR_LE: return cr_le(nl, nr);
        case CR_EXPR_GT: return cr_gt(nl, nr);
        case CR_EXPR_GE: return cr_ge(nl, nr);
        case CR_EXPR_AND: return cr_and(nl, nr);
        case CR_EXPR_OR: return cr_or(nl, nr);
        case CR_EXPR_COL: return cr_col(e->name);
        case CR_EXPR_LIT_I64: return cr_lit_i64(e->lit.i64);
        case CR_EXPR_LIT_F64: return cr_lit_f64(e->lit.f64);
        case CR_EXPR_LIT_BOOL: return cr_lit_bool(e->lit.b);
        case CR_EXPR_LIT_STR: return cr_lit_str(e->lit.str);
        default: return NULL;
    }
}

CrStatus cr_exec_window_eval(const CrTable *tbl, size_t n_group_cols,
                             char *const *group_cols, const CrExpr *expr,
                             CrColumn *out_col, CrError *err) {
    WinGroups wg;
    if (!build_win_groups(tbl, n_group_cols, group_cols, &wg, err)) {
        return err->code;
    }

    CrTable *work = cr_table_shallow_clone(tbl);
    if (!work) {
        destroy_win_groups(&wg);
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return CR_ERR_OOM;
    }

    int counter = 0;
    CrExpr *rewritten =
        rewrite_windows_in_expr(expr, work, &wg, &counter, err);
    destroy_win_groups(&wg);
    if (!rewritten) {
        cr_table_release(work);
        return err->code;
    }
    cr_expr_retain(rewritten);

    CrDType out_dt;
    CrStatus st = cr_expr_infer_type(rewritten, work, &out_dt, err);
    if (st == CR_OK) {
        const char *cname = (expr->kind == CR_EXPR_ALIAS && expr->name)
                                ? expr->name
                                : "win_col";
        st = cr_column_init(out_col, cname, out_dt, work->n_rows);
        if (st == CR_OK) {
            out_col->len = work->n_rows;
            out_col->storage->len = work->n_rows;
            st = cr_expr_eval_into(rewritten, work, NULL, 0u, work->n_rows,
                                   out_col, 0u, err);
            if (st != CR_OK) cr_column_destroy(out_col);
        } else {
            cr_error_set(err, st, "Out of memory");
        }
    }

    cr_expr_release(rewritten);
    cr_table_release(work);
    return st;
}
