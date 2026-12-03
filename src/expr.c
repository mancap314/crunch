#define _POSIX_C_SOURCE 200809L
#include "plan_internal.h"
#include "crunch/expr.h"

#include <stdlib.h>
#include <string.h>

#if (defined(__x86_64__) || defined(_M_X64)) && \
    (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#define CR_HAS_X86_SIMD_DISPATCH 1
#else
#define CR_HAS_X86_SIMD_DISPATCH 0
#endif

static char *dup_str(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s);
    char *p = (char *)malloc(n + 1u);
    if (!p) return NULL;
    memcpy(p, s, n + 1u);
    return p;
}

static CrExpr *alloc_expr(CrExprKind kind) {
    CrExpr *e = (CrExpr *)calloc(1, sizeof(CrExpr));
    if (!e) return NULL;
    atomic_init(&e->refs, 0);
    e->kind = kind;
    return e;
}

CrExpr *cr_expr_retain(CrExpr *e) {
    if (!e) return NULL;
    atomic_fetch_add_explicit(&e->refs, 1, memory_order_relaxed);
    return e;
}

static CrExpr *adopt_expr(CrExpr *e) {
    if (!e) return NULL;
    atomic_fetch_add_explicit(&e->refs, 1, memory_order_relaxed);
    return e;
}

void cr_expr_release(CrExpr *e) {
    if (!e) return;
    int prev = atomic_fetch_sub_explicit(&e->refs, 1, memory_order_acq_rel);
    if (prev <= 1) {
        free(e->name);
        if (e->kind == CR_EXPR_LIT_STR) {
            free(e->lit.str);
        }
        if (e->lhs) cr_expr_release(e->lhs);
        if (e->rhs) cr_expr_release(e->rhs);
        free(e);
    }
}

static CrExpr *make_binary(CrExprKind kind, CrExpr *lhs, CrExpr *rhs) {
    CrExpr *e = alloc_expr(kind);
    if (!e) {
        if (lhs && atomic_load(&lhs->refs) == 0) cr_expr_release(lhs);
        if (rhs && atomic_load(&rhs->refs) == 0) cr_expr_release(rhs);
        return NULL;
    }
    e->lhs = adopt_expr(lhs);
    e->rhs = adopt_expr(rhs);
    return e;
}

CrExpr *cr_col(const char *name) {
    CrExpr *e = alloc_expr(CR_EXPR_COL);
    if (!e) return NULL;
    e->name = dup_str(name ? name : "");
    if (!e->name) {
        free(e);
        return NULL;
    }
    return e;
}

CrExpr *cr_lit_i64(int64_t v) {
    CrExpr *e = alloc_expr(CR_EXPR_LIT_I64);
    if (e) e->lit.i64 = v;
    return e;
}

CrExpr *cr_lit_f64(double v) {
    CrExpr *e = alloc_expr(CR_EXPR_LIT_F64);
    if (e) e->lit.f64 = v;
    return e;
}

CrExpr *cr_lit_bool(bool v) {
    CrExpr *e = alloc_expr(CR_EXPR_LIT_BOOL);
    if (e) e->lit.b = v;
    return e;
}

CrExpr *cr_lit_str(const char *s) {
    CrExpr *e = alloc_expr(CR_EXPR_LIT_STR);
    if (!e) return NULL;
    e->lit.str = dup_str(s ? s : "");
    if (!e->lit.str) {
        free(e);
        return NULL;
    }
    return e;
}

CrExpr *cr_add(CrExpr *lhs, CrExpr *rhs) { return make_binary(CR_EXPR_ADD, lhs, rhs); }
CrExpr *cr_sub(CrExpr *lhs, CrExpr *rhs) { return make_binary(CR_EXPR_SUB, lhs, rhs); }
CrExpr *cr_mul(CrExpr *lhs, CrExpr *rhs) { return make_binary(CR_EXPR_MUL, lhs, rhs); }
CrExpr *cr_div(CrExpr *lhs, CrExpr *rhs) { return make_binary(CR_EXPR_DIV, lhs, rhs); }
CrExpr *cr_eq(CrExpr *lhs, CrExpr *rhs) { return make_binary(CR_EXPR_EQ, lhs, rhs); }
CrExpr *cr_ne(CrExpr *lhs, CrExpr *rhs) { return make_binary(CR_EXPR_NE, lhs, rhs); }
CrExpr *cr_lt(CrExpr *lhs, CrExpr *rhs) { return make_binary(CR_EXPR_LT, lhs, rhs); }
CrExpr *cr_le(CrExpr *lhs, CrExpr *rhs) { return make_binary(CR_EXPR_LE, lhs, rhs); }
CrExpr *cr_gt(CrExpr *lhs, CrExpr *rhs) { return make_binary(CR_EXPR_GT, lhs, rhs); }
CrExpr *cr_ge(CrExpr *lhs, CrExpr *rhs) { return make_binary(CR_EXPR_GE, lhs, rhs); }
CrExpr *cr_and(CrExpr *lhs, CrExpr *rhs) { return make_binary(CR_EXPR_AND, lhs, rhs); }
CrExpr *cr_or(CrExpr *lhs, CrExpr *rhs) { return make_binary(CR_EXPR_OR, lhs, rhs); }

CrExpr *cr_not(CrExpr *expr) {
    CrExpr *e = alloc_expr(CR_EXPR_NOT);
    if (!e) {
        if (expr && atomic_load(&expr->refs) == 0) cr_expr_release(expr);
        return NULL;
    }
    e->lhs = adopt_expr(expr);
    return e;
}

CrExpr *cr_is_na(CrExpr *expr) {
    CrExpr *e = alloc_expr(CR_EXPR_IS_NA);
    if (!e) {
        if (expr && atomic_load(&expr->refs) == 0) cr_expr_release(expr);
        return NULL;
    }
    e->lhs = adopt_expr(expr);
    return e;
}

CrExpr *cr_coalesce(CrExpr *lhs, CrExpr *rhs) {
    return make_binary(CR_EXPR_COALESCE, lhs, rhs);
}

CrExpr *cr_as(const char *alias, CrExpr *expr) {
    CrExpr *e = alloc_expr(CR_EXPR_ALIAS);
    if (!e) {
        if (expr && atomic_load(&expr->refs) == 0) cr_expr_release(expr);
        return NULL;
    }
    e->name = dup_str(alias ? alias : "");
    if (!e->name) {
        if (expr && atomic_load(&expr->refs) == 0) cr_expr_release(expr);
        free(e);
        return NULL;
    }
    e->lhs = adopt_expr(expr);
    return e;
}

CrExpr *cr_win_row_number(void) { return alloc_expr(CR_EXPR_WIN_ROW_NUMBER); }
CrExpr *cr_win_count(void) { return alloc_expr(CR_EXPR_WIN_COUNT); }

static CrExpr *make_win_unary(CrExprKind k, CrExpr *expr) {
    CrExpr *e = alloc_expr(k);
    if (!e) {
        if (expr && atomic_load(&expr->refs) == 0) cr_expr_release(expr);
        return NULL;
    }
    e->lhs = adopt_expr(expr);
    return e;
}

CrExpr *cr_win_sum(CrExpr *expr) { return make_win_unary(CR_EXPR_WIN_SUM, expr); }
CrExpr *cr_win_mean(CrExpr *expr) { return make_win_unary(CR_EXPR_WIN_MEAN, expr); }
CrExpr *cr_win_min(CrExpr *expr) { return make_win_unary(CR_EXPR_WIN_MIN, expr); }
CrExpr *cr_win_max(CrExpr *expr) { return make_win_unary(CR_EXPR_WIN_MAX, expr); }

CrExpr *cr_win_lag(CrExpr *expr, int64_t offset, CrExpr *default_expr) {
    CrExpr *e = alloc_expr(CR_EXPR_WIN_LAG);
    if (!e) {
        if (expr && atomic_load(&expr->refs) == 0) cr_expr_release(expr);
        if (default_expr && atomic_load(&default_expr->refs) == 0)
            cr_expr_release(default_expr);
        return NULL;
    }
    e->lit.offset = offset;
    e->lhs = adopt_expr(expr);
    e->rhs = default_expr ? adopt_expr(default_expr) : NULL;
    return e;
}

CrExpr *cr_win_lead(CrExpr *expr, int64_t offset, CrExpr *default_expr) {
    CrExpr *e = alloc_expr(CR_EXPR_WIN_LEAD);
    if (!e) {
        if (expr && atomic_load(&expr->refs) == 0) cr_expr_release(expr);
        if (default_expr && atomic_load(&default_expr->refs) == 0)
            cr_expr_release(default_expr);
        return NULL;
    }
    e->lit.offset = offset;
    e->lhs = adopt_expr(expr);
    e->rhs = default_expr ? adopt_expr(default_expr) : NULL;
    return e;
}

bool cr_expr_has_window(const CrExpr *expr) {
    if (!expr) return false;
    if (expr->kind >= CR_EXPR_WIN_ROW_NUMBER &&
        expr->kind <= CR_EXPR_WIN_LEAD) {
        return true;
    }
    return cr_expr_has_window(expr->lhs) || cr_expr_has_window(expr->rhs);
}

static CrExpr *clone_expr(const CrExpr *e) {
    if (!e) return NULL;
    CrExpr *c = alloc_expr(e->kind);
    if (!c) return NULL;
    if (e->name) c->name = dup_str(e->name);
    if (e->kind == CR_EXPR_LIT_STR) c->lit.str = dup_str(e->lit.str);
    else c->lit = e->lit;
    if (e->lhs) c->lhs = adopt_expr(clone_expr(e->lhs));
    if (e->rhs) c->rhs = adopt_expr(clone_expr(e->rhs));
    return c;
}

CrExpr *cr_expr_fold_constants(CrExpr *expr) {
    if (!expr) return NULL;
    CrExpr *fl = expr->lhs ? cr_expr_fold_constants(expr->lhs) : NULL;
    CrExpr *fr = expr->rhs ? cr_expr_fold_constants(expr->rhs) : NULL;

    /* Fold literal arithmetic */
    if (fl && fr &&
        (expr->kind == CR_EXPR_ADD || expr->kind == CR_EXPR_SUB ||
         expr->kind == CR_EXPR_MUL || expr->kind == CR_EXPR_DIV)) {
        if (fl->kind == CR_EXPR_LIT_I64 && fr->kind == CR_EXPR_LIT_I64 &&
            expr->kind != CR_EXPR_DIV) {
            int64_t v = 0;
            if (expr->kind == CR_EXPR_ADD) v = fl->lit.i64 + fr->lit.i64;
            else if (expr->kind == CR_EXPR_SUB) v = fl->lit.i64 - fr->lit.i64;
            else v = fl->lit.i64 * fr->lit.i64;
            cr_expr_release(adopt_expr(fl));
            cr_expr_release(adopt_expr(fr));
            return cr_lit_i64(v);
        }
        if ((fl->kind == CR_EXPR_LIT_F64 || fl->kind == CR_EXPR_LIT_I64) &&
            (fr->kind == CR_EXPR_LIT_F64 || fr->kind == CR_EXPR_LIT_I64)) {
            double lv = (fl->kind == CR_EXPR_LIT_F64) ? fl->lit.f64
                                                      : (double)fl->lit.i64;
            double rv = (fr->kind == CR_EXPR_LIT_F64) ? fr->lit.f64
                                                      : (double)fr->lit.i64;
            double v = 0.0;
            if (expr->kind == CR_EXPR_ADD) v = lv + rv;
            else if (expr->kind == CR_EXPR_SUB) v = lv - rv;
            else if (expr->kind == CR_EXPR_MUL) v = lv * rv;
            else v = lv / rv;
            cr_expr_release(adopt_expr(fl));
            cr_expr_release(adopt_expr(fr));
            return cr_lit_f64(v);
        }
    }

    /* Fold boolean identities */
    if (expr->kind == CR_EXPR_AND && fl && fr) {
        if (fl->kind == CR_EXPR_LIT_BOOL) {
            if (fl->lit.b) {
                cr_expr_release(adopt_expr(fl));
                return fr;
            }
            cr_expr_release(adopt_expr(fl));
            cr_expr_release(adopt_expr(fr));
            return cr_lit_bool(false);
        }
    }
    if (expr->kind == CR_EXPR_OR && fl && fr) {
        if (fl->kind == CR_EXPR_LIT_BOOL) {
            if (!fl->lit.b) {
                cr_expr_release(adopt_expr(fl));
                return fr;
            }
            cr_expr_release(adopt_expr(fl));
            cr_expr_release(adopt_expr(fr));
            return cr_lit_bool(true);
        }
    }

    if (expr->kind == CR_EXPR_IS_NA && fl) {
        if (fl->kind >= CR_EXPR_LIT_I64 && fl->kind <= CR_EXPR_LIT_STR) {
            cr_expr_release(adopt_expr(fl));
            return cr_lit_bool(false);
        }
    }
    if (expr->kind == CR_EXPR_COALESCE && fl) {
        if (fl->kind >= CR_EXPR_LIT_I64 && fl->kind <= CR_EXPR_LIT_STR) {
            if (fr) cr_expr_release(adopt_expr(fr));
            return fl;
        }
    }

    if (fl || fr) {
        CrExpr *out = alloc_expr(expr->kind);
        if (out) {
            if (expr->name) out->name = dup_str(expr->name);
            if (expr->kind == CR_EXPR_LIT_STR)
                out->lit.str = dup_str(expr->lit.str);
            else
                out->lit = expr->lit;
            if (fl) out->lhs = adopt_expr(fl);
            if (fr) out->rhs = adopt_expr(fr);
        }
        return out;
    }
    return clone_expr(expr);
}

CrStatus cr_expr_infer_type(const CrExpr *expr, const CrTable *tbl,
                            CrDType *out_type, CrError *err) {
    if (!expr || !tbl || !out_type) {
        cr_error_set(err, CR_ERR_INVALID_ARG, "NULL argument in type inference");
        return CR_ERR_INVALID_ARG;
    }

    switch (expr->kind) {
        case CR_EXPR_COL: {
            ptrdiff_t idx = cr_table_find_col(tbl, expr->name);
            if (idx < 0) {
                cr_error_set(err, CR_ERR_NOT_FOUND, "Column '%s' not found",
                             expr->name);
                return CR_ERR_NOT_FOUND;
            }
            *out_type = tbl->cols[idx].dtype;
            return CR_OK;
        }
        case CR_EXPR_LIT_I64:
            *out_type = CR_TYPE_I64;
            return CR_OK;
        case CR_EXPR_LIT_F64:
            *out_type = CR_TYPE_F64;
            return CR_OK;
        case CR_EXPR_LIT_BOOL:
            *out_type = CR_TYPE_BOOL;
            return CR_OK;
        case CR_EXPR_LIT_STR:
            *out_type = CR_TYPE_STR;
            return CR_OK;
        case CR_EXPR_ALIAS:
            return cr_expr_infer_type(expr->lhs, tbl, out_type, err);
        case CR_EXPR_NOT: {
            CrDType ct;
            CrStatus st = expr->lhs ? cr_expr_infer_type(expr->lhs, tbl, &ct, err)
                                    : CR_ERR_INVALID_ARG;
            if (st != CR_OK) {
                if (!expr->lhs) {
                    cr_error_set(err, CR_ERR_INVALID_ARG,
                                 "NULL operand in not()");
                }
                return st;
            }
            *out_type = CR_TYPE_BOOL;
            return CR_OK;
        }
        case CR_EXPR_IS_NA: {
            CrDType ct;
            if (!expr->lhs) {
                cr_error_set(err, CR_ERR_INVALID_ARG,
                             "NULL operand in is_na()");
                return CR_ERR_INVALID_ARG;
            }
            CrStatus st = cr_expr_infer_type(expr->lhs, tbl, &ct, err);
            if (st != CR_OK) return st;
            *out_type = CR_TYPE_BOOL;
            return CR_OK;
        }
        case CR_EXPR_COALESCE: {
            CrDType lt, rt;
            if (!expr->lhs || !expr->rhs) {
                cr_error_set(err, CR_ERR_INVALID_ARG,
                             "NULL operand in coalesce()");
                return CR_ERR_INVALID_ARG;
            }
            CrStatus st = cr_expr_infer_type(expr->lhs, tbl, &lt, err);
            if (st != CR_OK) return st;
            st = cr_expr_infer_type(expr->rhs, tbl, &rt, err);
            if (st != CR_OK) return st;
            if (lt == CR_TYPE_DICT || rt == CR_TYPE_DICT) {
                if ((lt == CR_TYPE_STR || lt == CR_TYPE_DICT) &&
                    (rt == CR_TYPE_STR || rt == CR_TYPE_DICT)) {
                    *out_type = CR_TYPE_STR;
                    return CR_OK;
                }
                cr_error_set(err, CR_ERR_TYPE_MISMATCH,
                             "Incompatible types in coalesce()");
                return CR_ERR_TYPE_MISMATCH;
            }
            if (lt == rt) {
                *out_type = lt;
                return CR_OK;
            }
            if ((lt == CR_TYPE_F64 && (rt == CR_TYPE_I64 || rt == CR_TYPE_I32)) ||
                (rt == CR_TYPE_F64 && (lt == CR_TYPE_I64 || lt == CR_TYPE_I32))) {
                *out_type = CR_TYPE_F64;
                return CR_OK;
            }
            if ((lt == CR_TYPE_I64 && rt == CR_TYPE_I32) ||
                (rt == CR_TYPE_I64 && lt == CR_TYPE_I32)) {
                *out_type = CR_TYPE_I64;
                return CR_OK;
            }
            if ((lt == CR_TYPE_TIMESTAMP_US && rt == CR_TYPE_I64) ||
                (rt == CR_TYPE_TIMESTAMP_US && lt == CR_TYPE_I64)) {
                *out_type = CR_TYPE_TIMESTAMP_US;
                return CR_OK;
            }
            if ((lt == CR_TYPE_DATE32 && rt == CR_TYPE_I32) ||
                (rt == CR_TYPE_DATE32 && lt == CR_TYPE_I32)) {
                *out_type = CR_TYPE_DATE32;
                return CR_OK;
            }
            cr_error_set(err, CR_ERR_TYPE_MISMATCH,
                         "Incompatible types in coalesce()");
            return CR_ERR_TYPE_MISMATCH;
        }
        case CR_EXPR_EQ:
        case CR_EXPR_NE:
        case CR_EXPR_LT:
        case CR_EXPR_LE:
        case CR_EXPR_GT:
        case CR_EXPR_GE:
        case CR_EXPR_AND:
        case CR_EXPR_OR: {
            CrDType lt, rt;
            CrStatus st = cr_expr_infer_type(expr->lhs, tbl, &lt, err);
            if (st != CR_OK) return st;
            st = cr_expr_infer_type(expr->rhs, tbl, &rt, err);
            if (st != CR_OK) return st;
            *out_type = CR_TYPE_BOOL;
            return CR_OK;
        }
        case CR_EXPR_ADD:
        case CR_EXPR_SUB:
        case CR_EXPR_MUL:
        case CR_EXPR_DIV: {
            CrDType lt, rt;
            CrStatus st = cr_expr_infer_type(expr->lhs, tbl, &lt, err);
            if (st != CR_OK) return st;
            st = cr_expr_infer_type(expr->rhs, tbl, &rt, err);
            if (st != CR_OK) return st;
            if (expr->kind == CR_EXPR_DIV || lt == CR_TYPE_F64 ||
                rt == CR_TYPE_F64) {
                *out_type = CR_TYPE_F64;
            } else {
                *out_type = CR_TYPE_I64;
            }
            return CR_OK;
        }
        case CR_EXPR_WIN_ROW_NUMBER:
        case CR_EXPR_WIN_COUNT:
            *out_type = CR_TYPE_I64;
            return CR_OK;
        case CR_EXPR_WIN_MEAN:
            *out_type = CR_TYPE_F64;
            return CR_OK;
        case CR_EXPR_WIN_SUM:
        case CR_EXPR_WIN_MIN:
        case CR_EXPR_WIN_MAX:
        case CR_EXPR_WIN_LAG:
        case CR_EXPR_WIN_LEAD:
            return cr_expr_infer_type(expr->lhs, tbl, out_type, err);
    }
    cr_error_set(err, CR_ERR_INTERNAL, "Unsupported expression kind");
    return CR_ERR_INTERNAL;
}

#if CR_HAS_X86_SIMD_DISPATCH
__attribute__((target("avx2"))) static size_t
avx2_filter_f64_cmp(const double *vals, size_t start, size_t end,
                    CrExprKind op, double rhs, uint32_t *out_sel) {
    size_t count = 0;
    __m256d vrhs = _mm256_set1_pd(rhs);
    size_t i = start;

    for (; i + 4u <= end; i += 4u) {
        __m256d v = _mm256_loadu_pd(vals + i);
        __m256d cmp;
        switch (op) {
            case CR_EXPR_GT: cmp = _mm256_cmp_pd(v, vrhs, _CMP_GT_OQ); break;
            case CR_EXPR_GE: cmp = _mm256_cmp_pd(v, vrhs, _CMP_GE_OQ); break;
            case CR_EXPR_LT: cmp = _mm256_cmp_pd(v, vrhs, _CMP_LT_OQ); break;
            case CR_EXPR_LE: cmp = _mm256_cmp_pd(v, vrhs, _CMP_LE_OQ); break;
            case CR_EXPR_EQ: cmp = _mm256_cmp_pd(v, vrhs, _CMP_EQ_OQ); break;
            default: cmp = _mm256_cmp_pd(v, vrhs, _CMP_NEQ_UQ); break;
        }
        int mask = _mm256_movemask_pd(cmp);
        if (mask) {
            if (mask & 1) out_sel[count++] = (uint32_t)(i + 0u);
            if (mask & 2) out_sel[count++] = (uint32_t)(i + 1u);
            if (mask & 4) out_sel[count++] = (uint32_t)(i + 2u);
            if (mask & 8) out_sel[count++] = (uint32_t)(i + 3u);
        }
    }
    for (; i < end; i++) {
        double v = vals[i];
        bool ok = false;
        switch (op) {
            case CR_EXPR_GT: ok = v > rhs; break;
            case CR_EXPR_GE: ok = v >= rhs; break;
            case CR_EXPR_LT: ok = v < rhs; break;
            case CR_EXPR_LE: ok = v <= rhs; break;
            case CR_EXPR_EQ: ok = v == rhs; break;
            default: ok = v != rhs; break;
        }
        if (ok) out_sel[count++] = (uint32_t)i;
    }
    return count;
}

__attribute__((target("avx2"))) static size_t
avx2_filter_i64_cmp(const int64_t *vals, size_t start, size_t end,
                    CrExprKind op, int64_t rhs, uint32_t *out_sel) {
    size_t count = 0;
    __m256i vrhs = _mm256_set1_epi64x(rhs);
    size_t i = start;

    for (; i + 4u <= end; i += 4u) {
        __m256i v = _mm256_loadu_si256((const __m256i *)(vals + i));
        __m256i cmp;
        switch (op) {
            case CR_EXPR_GT:
                cmp = _mm256_cmpgt_epi64(v, vrhs);
                break;
            case CR_EXPR_LT:
                cmp = _mm256_cmpgt_epi64(vrhs, v);
                break;
            case CR_EXPR_GE: {
                __m256i lt = _mm256_cmpgt_epi64(vrhs, v);
                cmp = _mm256_xor_si256(lt, _mm256_set1_epi64x(-1));
                break;
            }
            case CR_EXPR_LE: {
                __m256i gt = _mm256_cmpgt_epi64(v, vrhs);
                cmp = _mm256_xor_si256(gt, _mm256_set1_epi64x(-1));
                break;
            }
            case CR_EXPR_EQ:
                cmp = _mm256_cmpeq_epi64(v, vrhs);
                break;
            default: {
                __m256i eq = _mm256_cmpeq_epi64(v, vrhs);
                cmp = _mm256_xor_si256(eq, _mm256_set1_epi64x(-1));
                break;
            }
        }
        int mask = _mm256_movemask_pd(_mm256_castsi256_pd(cmp));
        if (mask) {
            if (mask & 1) out_sel[count++] = (uint32_t)(i + 0u);
            if (mask & 2) out_sel[count++] = (uint32_t)(i + 1u);
            if (mask & 4) out_sel[count++] = (uint32_t)(i + 2u);
            if (mask & 8) out_sel[count++] = (uint32_t)(i + 3u);
        }
    }
    for (; i < end; i++) {
        int64_t v = vals[i];
        bool ok = false;
        switch (op) {
            case CR_EXPR_GT: ok = v > rhs; break;
            case CR_EXPR_GE: ok = v >= rhs; break;
            case CR_EXPR_LT: ok = v < rhs; break;
            case CR_EXPR_LE: ok = v <= rhs; break;
            case CR_EXPR_EQ: ok = v == rhs; break;
            default: ok = v != rhs; break;
        }
        if (ok) out_sel[count++] = (uint32_t)i;
    }
    return count;
}

__attribute__((target("avx2"))) static size_t
avx2_filter_i32_eq(const int32_t *vals, size_t start, size_t end,
                   int32_t target, bool negate, uint32_t *out_sel) {
    size_t count = 0;
    __m256i vt = _mm256_set1_epi32(target);
    __m256i all1 = _mm256_set1_epi32(-1);
    size_t i = start;
    for (; i + 8u <= end; i += 8u) {
        __m256i v = _mm256_loadu_si256((const __m256i *)(vals + i));
        __m256i cmp = _mm256_cmpeq_epi32(v, vt);
        if (negate) cmp = _mm256_xor_si256(cmp, all1);
        int mask = _mm256_movemask_ps(_mm256_castsi256_ps(cmp));
        if (mask) {
            for (int b = 0; b < 8; b++) {
                if (mask & (1 << b)) out_sel[count++] = (uint32_t)(i + (size_t)b);
            }
        }
    }
    for (; i < end; i++) {
        bool eq = vals[i] == target;
        if (negate ? !eq : eq) out_sel[count++] = (uint32_t)i;
    }
    return count;
}

__attribute__((target("avx2"))) static void
avx2_eval_f64_binop_lit(const double *lhs, double rhs, CrExprKind op,
                        size_t n, double *dst) {
    __m256d vrhs = _mm256_set1_pd(rhs);
    size_t i = 0;
    for (; i + 4u <= n; i += 4u) {
        __m256d v = _mm256_loadu_pd(lhs + i);
        __m256d res;
        switch (op) {
            case CR_EXPR_ADD: res = _mm256_add_pd(v, vrhs); break;
            case CR_EXPR_SUB: res = _mm256_sub_pd(v, vrhs); break;
            case CR_EXPR_MUL: res = _mm256_mul_pd(v, vrhs); break;
            default: res = _mm256_div_pd(v, vrhs); break;
        }
        _mm256_storeu_pd(dst + i, res);
    }
    for (; i < n; i++) {
        switch (op) {
            case CR_EXPR_ADD: dst[i] = lhs[i] + rhs; break;
            case CR_EXPR_SUB: dst[i] = lhs[i] - rhs; break;
            case CR_EXPR_MUL: dst[i] = lhs[i] * rhs; break;
            default: dst[i] = lhs[i] / rhs; break;
        }
    }
}

__attribute__((target("avx2"))) static void
avx2_eval_f64_binop_vec(const double *lhs, const double *rhs, CrExprKind op,
                        size_t n, double *dst) {
    size_t i = 0;
    for (; i + 4u <= n; i += 4u) {
        __m256d a = _mm256_loadu_pd(lhs + i);
        __m256d b = _mm256_loadu_pd(rhs + i);
        __m256d res;
        switch (op) {
            case CR_EXPR_ADD: res = _mm256_add_pd(a, b); break;
            case CR_EXPR_SUB: res = _mm256_sub_pd(a, b); break;
            case CR_EXPR_MUL: res = _mm256_mul_pd(a, b); break;
            default: res = _mm256_div_pd(a, b); break;
        }
        _mm256_storeu_pd(dst + i, res);
    }
    for (; i < n; i++) {
        switch (op) {
            case CR_EXPR_ADD: dst[i] = lhs[i] + rhs[i]; break;
            case CR_EXPR_SUB: dst[i] = lhs[i] - rhs[i]; break;
            case CR_EXPR_MUL: dst[i] = lhs[i] * rhs[i]; break;
            default: dst[i] = lhs[i] / rhs[i]; break;
        }
    }
}

__attribute__((target("avx2"))) static void
avx2_eval_i64_binop_lit(const int64_t *lhs, int64_t rhs, CrExprKind op,
                        size_t n, int64_t *dst) {
    __m256i vrhs = _mm256_set1_epi64x(rhs);
    size_t i = 0;
    if (op == CR_EXPR_ADD || op == CR_EXPR_SUB) {
        for (; i + 4u <= n; i += 4u) {
            __m256i v = _mm256_loadu_si256((const __m256i *)(lhs + i));
            __m256i res = (op == CR_EXPR_ADD) ? _mm256_add_epi64(v, vrhs)
                                              : _mm256_sub_epi64(v, vrhs);
            _mm256_storeu_si256((__m256i *)(dst + i), res);
        }
    }
    for (; i < n; i++) {
        switch (op) {
            case CR_EXPR_ADD: dst[i] = lhs[i] + rhs; break;
            case CR_EXPR_SUB: dst[i] = lhs[i] - rhs; break;
            default: dst[i] = lhs[i] * rhs; break;
        }
    }
}
#endif

static bool eval_row_f64(const CrExpr *expr, const CrTable *tbl, size_t row,
                         double *out_val, bool *out_valid, CrError *err) {
    switch (expr->kind) {
        case CR_EXPR_COL: {
            ptrdiff_t idx = cr_table_find_col(tbl, expr->name);
            if (idx < 0) {
                cr_error_set(err, CR_ERR_NOT_FOUND, "Column '%s' not found",
                             expr->name);
                return false;
            }
            const CrColumn *c = &tbl->cols[idx];
            if (!cr_column_is_valid(c, row)) {
                *out_valid = false;
                return true;
            }
            *out_valid = true;
            if (c->dtype == CR_TYPE_F64) {
                *out_val = ((const double *)c->data)[row];
            } else if (c->dtype == CR_TYPE_I64) {
                *out_val = (double)((const int64_t *)c->data)[row];
            } else if (c->dtype == CR_TYPE_I32) {
                *out_val = (double)((const int32_t *)c->data)[row];
            } else {
                cr_error_set(err, CR_ERR_TYPE_MISMATCH,
                             "Column '%s' is not numeric", expr->name);
                return false;
            }
            return true;
        }
        case CR_EXPR_LIT_F64:
            *out_valid = true;
            *out_val = expr->lit.f64;
            return true;
        case CR_EXPR_LIT_I64:
            *out_valid = true;
            *out_val = (double)expr->lit.i64;
            return true;
        case CR_EXPR_ALIAS:
            return eval_row_f64(expr->lhs, tbl, row, out_val, out_valid, err);
        case CR_EXPR_COALESCE: {
            bool lvalid = false;
            double lv = 0.0;
            if (!eval_row_f64(expr->lhs, tbl, row, &lv, &lvalid, err))
                return false;
            if (lvalid) {
                *out_valid = true;
                *out_val = lv;
                return true;
            }
            return eval_row_f64(expr->rhs, tbl, row, out_val, out_valid, err);
        }
        case CR_EXPR_ADD:
        case CR_EXPR_SUB:
        case CR_EXPR_MUL:
        case CR_EXPR_DIV: {
            double lv = 0.0, rv = 0.0;
            bool lvalid = false, rvalid = false;
            if (!eval_row_f64(expr->lhs, tbl, row, &lv, &lvalid, err))
                return false;
            if (!eval_row_f64(expr->rhs, tbl, row, &rv, &rvalid, err))
                return false;
            if (!lvalid || !rvalid) {
                *out_valid = false;
                return true;
            }
            *out_valid = true;
            if (expr->kind == CR_EXPR_ADD) *out_val = lv + rv;
            else if (expr->kind == CR_EXPR_SUB) *out_val = lv - rv;
            else if (expr->kind == CR_EXPR_MUL) *out_val = lv * rv;
            else *out_val = lv / rv;
            return true;
        }
        default:
            cr_error_set(err, CR_ERR_TYPE_MISMATCH,
                         "Expression does not evaluate to numeric");
            return false;
    }
}

static bool eval_row_i64(const CrExpr *expr, const CrTable *tbl, size_t row,
                         int64_t *out_val, bool *out_valid, CrError *err) {
    switch (expr->kind) {
        case CR_EXPR_COL: {
            ptrdiff_t idx = cr_table_find_col(tbl, expr->name);
            if (idx < 0) {
                cr_error_set(err, CR_ERR_NOT_FOUND, "Column '%s' not found",
                             expr->name);
                return false;
            }
            const CrColumn *c = &tbl->cols[idx];
            if (!cr_column_is_valid(c, row)) {
                *out_valid = false;
                return true;
            }
            *out_valid = true;
            if (c->dtype == CR_TYPE_I64 || c->dtype == CR_TYPE_TIMESTAMP_US) {
                *out_val = ((const int64_t *)c->data)[row];
            } else if (c->dtype == CR_TYPE_I32 || c->dtype == CR_TYPE_DATE32) {
                *out_val = (int64_t)((const int32_t *)c->data)[row];
            } else {
                cr_error_set(err, CR_ERR_TYPE_MISMATCH,
                             "Column '%s' is not integer", expr->name);
                return false;
            }
            return true;
        }
        case CR_EXPR_LIT_I64:
            *out_valid = true;
            *out_val = expr->lit.i64;
            return true;
        case CR_EXPR_ALIAS:
            return eval_row_i64(expr->lhs, tbl, row, out_val, out_valid, err);
        case CR_EXPR_COALESCE: {
            bool lvalid = false;
            int64_t lv = 0;
            if (!eval_row_i64(expr->lhs, tbl, row, &lv, &lvalid, err))
                return false;
            if (lvalid) {
                *out_valid = true;
                *out_val = lv;
                return true;
            }
            return eval_row_i64(expr->rhs, tbl, row, out_val, out_valid, err);
        }
        case CR_EXPR_ADD:
        case CR_EXPR_SUB:
        case CR_EXPR_MUL: {
            int64_t lv = 0, rv = 0;
            bool lvalid = false, rvalid = false;
            if (!eval_row_i64(expr->lhs, tbl, row, &lv, &lvalid, err))
                return false;
            if (!eval_row_i64(expr->rhs, tbl, row, &rv, &rvalid, err))
                return false;
            if (!lvalid || !rvalid) {
                *out_valid = false;
                return true;
            }
            *out_valid = true;
            if (expr->kind == CR_EXPR_ADD) *out_val = lv + rv;
            else if (expr->kind == CR_EXPR_SUB) *out_val = lv - rv;
            else *out_val = lv * rv;
            return true;
        }
        default:
            cr_error_set(err, CR_ERR_TYPE_MISMATCH,
                         "Expression does not evaluate to i64");
            return false;
    }
}

static bool cmp_sv(const CrStringView *a, const char *b, size_t blen,
                   CrExprKind op) {
    if (op == CR_EXPR_EQ || op == CR_EXPR_NE) {
        if (a->len != blen) return op == CR_EXPR_NE;
        int eq = memcmp(cr_sv_ptr(a), b, blen) == 0;
        return op == CR_EXPR_EQ ? eq : !eq;
    }
    size_t min_len = a->len < blen ? a->len : blen;
    int c = memcmp(cr_sv_ptr(a), b, min_len);
    if (c == 0) c = (a->len > blen) - (a->len < blen);
    switch (op) {
        case CR_EXPR_LT: return c < 0;
        case CR_EXPR_LE: return c <= 0;
        case CR_EXPR_GT: return c > 0;
        case CR_EXPR_GE: return c >= 0;
        default: return false;
    }
}

static CrStringView sv_from_cstr(const char *s) {
    CrStringView sv = {0};
    size_t len = s ? strlen(s) : 0u;
    sv.len = (uint32_t)len;
    if (len <= CR_STR_INLINE_MAX) {
        if (len > 0) memcpy(sv.prefix, s, len);
    } else {
        memcpy(sv.prefix, s, 4u);
        sv.data.ptr = s;
    }
    return sv;
}

static bool eval_row_sv(const CrExpr *expr, const CrTable *tbl, size_t row,
                        CrStringView *out_sv, bool *out_valid, CrError *err) {
    switch (expr->kind) {
        case CR_EXPR_COL: {
            ptrdiff_t idx = cr_table_find_col(tbl, expr->name);
            if (idx < 0) {
                cr_error_set(err, CR_ERR_NOT_FOUND, "Column '%s' not found",
                             expr->name);
                return false;
            }
            const CrColumn *c = &tbl->cols[idx];
            if (c->dtype != CR_TYPE_STR && c->dtype != CR_TYPE_DICT) {
                cr_error_set(err, CR_ERR_TYPE_MISMATCH,
                             "Column '%s' is not string", expr->name);
                return false;
            }
            if (!cr_column_is_valid(c, row)) {
                *out_valid = false;
                return true;
            }
            *out_valid = true;
            *out_sv = cr_column_get_sv(c, row);
            return true;
        }
        case CR_EXPR_LIT_STR:
            *out_valid = true;
            *out_sv = sv_from_cstr(expr->lit.str);
            return true;
        case CR_EXPR_ALIAS:
            return eval_row_sv(expr->lhs, tbl, row, out_sv, out_valid, err);
        case CR_EXPR_COALESCE: {
            bool lvalid = false;
            CrStringView lv = {0};
            if (!eval_row_sv(expr->lhs, tbl, row, &lv, &lvalid, err))
                return false;
            if (lvalid) {
                *out_valid = true;
                *out_sv = lv;
                return true;
            }
            return eval_row_sv(expr->rhs, tbl, row, out_sv, out_valid, err);
        }
        default:
            cr_error_set(err, CR_ERR_TYPE_MISMATCH,
                         "Expression does not evaluate to string");
            return false;
    }
}

static bool eval_row_bool(const CrExpr *expr, const CrTable *tbl, size_t row,
                          bool *out_val, bool *out_valid, CrError *err) {
    switch (expr->kind) {
        case CR_EXPR_LIT_BOOL:
            *out_valid = true;
            *out_val = expr->lit.b;
            return true;
        case CR_EXPR_ALIAS:
            return eval_row_bool(expr->lhs, tbl, row, out_val, out_valid, err);
        case CR_EXPR_COALESCE: {
            bool lvalid = false, lv = false;
            if (!eval_row_bool(expr->lhs, tbl, row, &lv, &lvalid, err))
                return false;
            if (lvalid) {
                *out_valid = true;
                *out_val = lv;
                return true;
            }
            return eval_row_bool(expr->rhs, tbl, row, out_val, out_valid, err);
        }
        case CR_EXPR_IS_NA: {
            if (!expr->lhs) {
                cr_error_set(err, CR_ERR_INVALID_ARG,
                             "NULL operand in is_na()");
                return false;
            }
            if (expr->lhs->kind == CR_EXPR_COL) {
                ptrdiff_t idx = cr_table_find_col(tbl, expr->lhs->name);
                if (idx < 0) {
                    cr_error_set(err, CR_ERR_NOT_FOUND, "Column '%s' not found",
                                 expr->lhs->name);
                    return false;
                }
                *out_valid = true;
                *out_val = !cr_column_is_valid(&tbl->cols[idx], row);
                return true;
            }
            CrDType dt;
            if (cr_expr_infer_type(expr->lhs, tbl, &dt, err) != CR_OK)
                return false;
            bool sub_valid = false;
            if (dt == CR_TYPE_BOOL) {
                bool bv = false;
                if (!eval_row_bool(expr->lhs, tbl, row, &bv, &sub_valid, err))
                    return false;
            } else if (dt == CR_TYPE_STR || dt == CR_TYPE_DICT) {
                CrStringView sv = {0};
                if (!eval_row_sv(expr->lhs, tbl, row, &sv, &sub_valid, err))
                    return false;
            } else if (dt == CR_TYPE_I64 || dt == CR_TYPE_I32 ||
                       dt == CR_TYPE_TIMESTAMP_US || dt == CR_TYPE_DATE32) {
                int64_t iv = 0;
                if (!eval_row_i64(expr->lhs, tbl, row, &iv, &sub_valid, err))
                    return false;
            } else {
                double dv = 0.0;
                if (!eval_row_f64(expr->lhs, tbl, row, &dv, &sub_valid, err))
                    return false;
            }
            *out_valid = true;
            *out_val = !sub_valid;
            return true;
        }
        case CR_EXPR_COL: {
            ptrdiff_t idx = cr_table_find_col(tbl, expr->name);
            if (idx < 0) {
                cr_error_set(err, CR_ERR_NOT_FOUND, "Column '%s' not found",
                             expr->name);
                return false;
            }
            const CrColumn *c = &tbl->cols[idx];
            if (c->dtype != CR_TYPE_BOOL) {
                cr_error_set(err, CR_ERR_TYPE_MISMATCH,
                             "Column '%s' is not boolean", expr->name);
                return false;
            }
            if (!cr_column_is_valid(c, row)) {
                *out_valid = false;
                return true;
            }
            *out_valid = true;
            *out_val = ((const uint8_t *)c->data)[row] != 0;
            return true;
        }
        case CR_EXPR_NOT: {
            bool v = false, valid = false;
            if (!eval_row_bool(expr->lhs, tbl, row, &v, &valid, err))
                return false;
            *out_valid = valid;
            *out_val = !v;
            return true;
        }
        case CR_EXPR_AND:
        case CR_EXPR_OR: {
            bool lv = false, rv = false, lvalid = false, rvalid = false;
            if (!eval_row_bool(expr->lhs, tbl, row, &lv, &lvalid, err))
                return false;
            if (!eval_row_bool(expr->rhs, tbl, row, &rv, &rvalid, err))
                return false;
            if (!lvalid || !rvalid) {
                *out_valid = false;
                return true;
            }
            *out_valid = true;
            *out_val = (expr->kind == CR_EXPR_AND) ? (lv && rv) : (lv || rv);
            return true;
        }
        case CR_EXPR_EQ:
        case CR_EXPR_NE:
        case CR_EXPR_LT:
        case CR_EXPR_LE:
        case CR_EXPR_GT:
        case CR_EXPR_GE: {
            CrDType lt, rt;
            if (cr_expr_infer_type(expr->lhs, tbl, &lt, err) != CR_OK)
                return false;
            if (cr_expr_infer_type(expr->rhs, tbl, &rt, err) != CR_OK)
                return false;

            if ((lt == CR_TYPE_STR || lt == CR_TYPE_DICT) &&
                (rt == CR_TYPE_STR || rt == CR_TYPE_DICT)) {
                CrStringView lsv;
                bool have_l = false;
                if (expr->lhs->kind == CR_EXPR_COL) {
                    ptrdiff_t idx = cr_table_find_col(tbl, expr->lhs->name);
                    const CrColumn *c = &tbl->cols[idx];
                    if (!cr_column_is_valid(c, row)) {
                        *out_valid = false;
                        return true;
                    }
                    lsv = cr_column_get_sv(c, row);
                    have_l = true;
                }
                if (have_l && expr->rhs->kind == CR_EXPR_LIT_STR) {
                    const char *rs = expr->rhs->lit.str;
                    *out_valid = true;
                    *out_val = cmp_sv(&lsv, rs, strlen(rs), expr->kind);
                    return true;
                }
                if (have_l && expr->rhs->kind == CR_EXPR_COL) {
                    ptrdiff_t ridx = cr_table_find_col(tbl, expr->rhs->name);
                    const CrColumn *rc = &tbl->cols[ridx];
                    if (!cr_column_is_valid(rc, row)) {
                        *out_valid = false;
                        return true;
                    }
                    CrStringView rsv = cr_column_get_sv(rc, row);
                    *out_valid = true;
                    *out_val = cmp_sv(&lsv, cr_sv_ptr(&rsv), rsv.len,
                                      expr->kind);
                    return true;
                }
            }

            if ((lt == CR_TYPE_I64 || lt == CR_TYPE_I32) &&
                (rt == CR_TYPE_I64 || rt == CR_TYPE_I32)) {
                int64_t lv = 0, rv = 0;
                bool lvalid = false, rvalid = false;
                if (!eval_row_i64(expr->lhs, tbl, row, &lv, &lvalid, err))
                    return false;
                if (!eval_row_i64(expr->rhs, tbl, row, &rv, &rvalid, err))
                    return false;
                if (!lvalid || !rvalid) {
                    *out_valid = false;
                    return true;
                }
                *out_valid = true;
                switch (expr->kind) {
                    case CR_EXPR_EQ: *out_val = lv == rv; break;
                    case CR_EXPR_NE: *out_val = lv != rv; break;
                    case CR_EXPR_LT: *out_val = lv < rv; break;
                    case CR_EXPR_LE: *out_val = lv <= rv; break;
                    case CR_EXPR_GT: *out_val = lv > rv; break;
                    default: *out_val = lv >= rv; break;
                }
                return true;
            }

            double lv = 0.0, rv = 0.0;
            bool lvalid = false, rvalid = false;
            if (!eval_row_f64(expr->lhs, tbl, row, &lv, &lvalid, err))
                return false;
            if (!eval_row_f64(expr->rhs, tbl, row, &rv, &rvalid, err))
                return false;
            if (!lvalid || !rvalid) {
                *out_valid = false;
                return true;
            }
            *out_valid = true;
            switch (expr->kind) {
                case CR_EXPR_EQ: *out_val = lv == rv; break;
                case CR_EXPR_NE: *out_val = lv != rv; break;
                case CR_EXPR_LT: *out_val = lv < rv; break;
                case CR_EXPR_LE: *out_val = lv <= rv; break;
                case CR_EXPR_GT: *out_val = lv > rv; break;
                default: *out_val = lv >= rv; break;
            }
            return true;
        }
        default:
            cr_error_set(err, CR_ERR_TYPE_MISMATCH,
                         "Predicate must evaluate to boolean");
            return false;
    }
}

CrStatus cr_expr_eval_filter_sel(const CrExpr *expr, const CrTable *tbl,
                                 const uint32_t *in_sel, size_t start,
                                 size_t end, uint32_t *out_sel,
                                 size_t *out_count, CrError *err) {
    if (!expr || !tbl || !out_sel || !out_count) {
        cr_error_set(err, CR_ERR_INVALID_ARG, "NULL argument in filter eval");
        return CR_ERR_INVALID_ARG;
    }

#if CR_HAS_X86_SIMD_DISPATCH
    if (!in_sel &&
        (expr->kind == CR_EXPR_GT || expr->kind == CR_EXPR_GE ||
         expr->kind == CR_EXPR_LT || expr->kind == CR_EXPR_LE ||
         expr->kind == CR_EXPR_EQ || expr->kind == CR_EXPR_NE) &&
        expr->lhs && expr->lhs->kind == CR_EXPR_COL && expr->rhs &&
        cr_cpu_features().avx2) {
        ptrdiff_t idx = cr_table_find_col(tbl, expr->lhs->name);
        if (idx >= 0) {
            const CrColumn *col = &tbl->cols[idx];
            if (!col->validity) {
                if (col->dtype == CR_TYPE_F64 &&
                    (expr->rhs->kind == CR_EXPR_LIT_F64 ||
                     expr->rhs->kind == CR_EXPR_LIT_I64)) {
                    double rhs = expr->rhs->kind == CR_EXPR_LIT_F64
                                     ? expr->rhs->lit.f64
                                     : (double)expr->rhs->lit.i64;
                    *out_count = avx2_filter_f64_cmp((const double *)col->data,
                                                     start, end, expr->kind,
                                                     rhs, out_sel);
                    return CR_OK;
                }
                if (col->dtype == CR_TYPE_I64 &&
                    expr->rhs->kind == CR_EXPR_LIT_I64) {
                    *out_count = avx2_filter_i64_cmp(
                        (const int64_t *)col->data, start, end, expr->kind,
                        expr->rhs->lit.i64, out_sel);
                    return CR_OK;
                }
                if (col->dtype == CR_TYPE_DICT &&
                    (expr->kind == CR_EXPR_EQ || expr->kind == CR_EXPR_NE) &&
                    expr->rhs->kind == CR_EXPR_LIT_STR) {
                    const char *target = expr->rhs->lit.str;
                    size_t tlen = strlen(target);
                    const CrColumnStorage *dict = col->storage->dict_values;
                    const CrStringView *dsvs =
                        (const CrStringView *)dict->data;
                    int32_t match_code = -1;
                    for (size_t d = 0; d < dict->len; d++) {
                        if (dsvs[d].len == tlen &&
                            memcmp(cr_sv_ptr(&dsvs[d]), target, tlen) == 0) {
                            match_code = (int32_t)d;
                            break;
                        }
                    }
                    if (match_code < 0) {
                        if (expr->kind == CR_EXPR_EQ) {
                            *out_count = 0;
                        } else {
                            size_t c = 0;
                            for (size_t r = start; r < end; r++)
                                out_sel[c++] = (uint32_t)r;
                            *out_count = c;
                        }
                        return CR_OK;
                    }
                    *out_count = avx2_filter_i32_eq(
                        (const int32_t *)col->data, start, end, match_code,
                        expr->kind == CR_EXPR_NE, out_sel);
                    return CR_OK;
                }
            }
        }
    }
#endif

    if (in_sel &&
        (expr->kind == CR_EXPR_GT || expr->kind == CR_EXPR_GE ||
         expr->kind == CR_EXPR_LT || expr->kind == CR_EXPR_LE ||
         expr->kind == CR_EXPR_EQ || expr->kind == CR_EXPR_NE) &&
        expr->lhs && expr->lhs->kind == CR_EXPR_COL && expr->rhs) {
        ptrdiff_t idx = cr_table_find_col(tbl, expr->lhs->name);
        if (idx >= 0) {
            const CrColumn *col = &tbl->cols[idx];
            if (!col->validity) {
                if (col->dtype == CR_TYPE_F64 &&
                    (expr->rhs->kind == CR_EXPR_LIT_F64 ||
                     expr->rhs->kind == CR_EXPR_LIT_I64)) {
                    double rhs = expr->rhs->kind == CR_EXPR_LIT_F64
                                     ? expr->rhs->lit.f64
                                     : (double)expr->rhs->lit.i64;
                    const double *vals = (const double *)col->data;
                    size_t n = 0;
                    for (size_t i = start; i < end; i++) {
                        uint32_t r = in_sel[i];
                        double v = vals[r];
                        bool ok = false;
                        switch (expr->kind) {
                            case CR_EXPR_GT: ok = v > rhs; break;
                            case CR_EXPR_GE: ok = v >= rhs; break;
                            case CR_EXPR_LT: ok = v < rhs; break;
                            case CR_EXPR_LE: ok = v <= rhs; break;
                            case CR_EXPR_EQ: ok = v == rhs; break;
                            case CR_EXPR_NE: ok = v != rhs; break;
                            default: break;
                        }
                        if (ok) out_sel[n++] = r;
                    }
                    *out_count = n;
                    return CR_OK;
                }
                if (col->dtype == CR_TYPE_I64 &&
                    expr->rhs->kind == CR_EXPR_LIT_I64) {
                    int64_t rhs = expr->rhs->lit.i64;
                    const int64_t *vals = (const int64_t *)col->data;
                    size_t n = 0;
                    for (size_t i = start; i < end; i++) {
                        uint32_t r = in_sel[i];
                        int64_t v = vals[r];
                        bool ok = false;
                        switch (expr->kind) {
                            case CR_EXPR_GT: ok = v > rhs; break;
                            case CR_EXPR_GE: ok = v >= rhs; break;
                            case CR_EXPR_LT: ok = v < rhs; break;
                            case CR_EXPR_LE: ok = v <= rhs; break;
                            case CR_EXPR_EQ: ok = v == rhs; break;
                            case CR_EXPR_NE: ok = v != rhs; break;
                            default: break;
                        }
                        if (ok) out_sel[n++] = r;
                    }
                    *out_count = n;
                    return CR_OK;
                }
            }
        }
    }

    /* Fast path for is_na(col) and not(is_na(col)) */
    if ((expr->kind == CR_EXPR_IS_NA && expr->lhs &&
         expr->lhs->kind == CR_EXPR_COL) ||
        (expr->kind == CR_EXPR_NOT && expr->lhs &&
         expr->lhs->kind == CR_EXPR_IS_NA && expr->lhs->lhs &&
         expr->lhs->lhs->kind == CR_EXPR_COL)) {
        bool want_na = (expr->kind == CR_EXPR_IS_NA);
        const char *cname =
            want_na ? expr->lhs->name : expr->lhs->lhs->name;
        ptrdiff_t idx = cr_table_find_col(tbl, cname);
        if (idx < 0) {
            cr_error_set(err, CR_ERR_NOT_FOUND, "Column '%s' not found",
                         cname ? cname : "");
            return CR_ERR_NOT_FOUND;
        }
        const CrColumn *col = &tbl->cols[idx];
        if (!col->validity) {
            if (want_na) {
                *out_count = 0;
            } else if (in_sel) {
                size_t cnt = end - start;
                if (cnt > 0) memcpy(out_sel, in_sel + start, cnt * sizeof(uint32_t));
                *out_count = cnt;
            } else {
                size_t cnt = 0;
                for (size_t r = start; r < end; r++) out_sel[cnt++] = (uint32_t)r;
                *out_count = cnt;
            }
            return CR_OK;
        }
        size_t cnt = 0;
        if (in_sel) {
            for (size_t i = start; i < end; i++) {
                uint32_t r = in_sel[i];
                bool valid = cr_column_is_valid(col, r);
                if (want_na ? !valid : valid) out_sel[cnt++] = r;
            }
        } else {
            for (size_t r = start; r < end; r++) {
                bool valid = cr_column_is_valid(col, r);
                if (want_na ? !valid : valid) out_sel[cnt++] = (uint32_t)r;
            }
        }
        *out_count = cnt;
        return CR_OK;
    }

    size_t n = 0;
    for (size_t i = start; i < end; i++) {
        size_t r = in_sel ? in_sel[i] : i;
        bool v = false, valid = false;
        if (!eval_row_bool(expr, tbl, r, &v, &valid, err)) {
            return err ? err->code : CR_ERR_INTERNAL;
        }
        if (valid && v) {
            out_sel[n++] = (uint32_t)r;
        }
    }
    *out_count = n;
    return CR_OK;
}

CrStatus cr_expr_eval_filter_range(const CrExpr *expr, const CrTable *tbl,
                                   size_t start, size_t end, uint32_t *out_sel,
                                   size_t *out_count, CrError *err) {
    return cr_expr_eval_filter_sel(expr, tbl, NULL, start, end, out_sel,
                                   out_count, err);
}

CrStatus cr_expr_eval_into_arena(const CrExpr *expr, const CrTable *tbl,
                                 const uint32_t *sel, size_t start, size_t end,
                                 CrColumn *dst, size_t dst_offset,
                                 CrArena *str_arena, CrError *err) {
    if (!expr || !tbl || !dst) {
        cr_error_set(err, CR_ERR_INVALID_ARG, "NULL argument in eval_into");
        return CR_ERR_INVALID_ARG;
    }
    const CrExpr *inner = (expr->kind == CR_EXPR_ALIAS) ? expr->lhs : expr;
    size_t n = end - start;
    CrArena *sa = str_arena ? str_arena : &dst->storage->str_arena;

#if CR_HAS_X86_SIMD_DISPATCH
    if (cr_cpu_features().avx2 &&
        (inner->kind == CR_EXPR_ADD || inner->kind == CR_EXPR_SUB ||
         inner->kind == CR_EXPR_MUL || inner->kind == CR_EXPR_DIV) &&
        inner->lhs && inner->lhs->kind == CR_EXPR_COL && inner->rhs) {
        ptrdiff_t lidx = cr_table_find_col(tbl, inner->lhs->name);
        if (lidx >= 0) {
            const CrColumn *lcol = &tbl->cols[lidx];
            if (!lcol->validity && dst->dtype == CR_TYPE_F64 &&
                lcol->dtype == CR_TYPE_F64) {
                if (inner->rhs->kind == CR_EXPR_LIT_F64 ||
                    inner->rhs->kind == CR_EXPR_LIT_I64) {
                    double rhs = inner->rhs->kind == CR_EXPR_LIT_F64
                                     ? inner->rhs->lit.f64
                                     : (double)inner->rhs->lit.i64;
                    if (!sel) {
                        avx2_eval_f64_binop_lit(
                            (const double *)lcol->data + start, rhs,
                            inner->kind, n, (double *)dst->data + dst_offset);
                    } else {
                        const double *sp = (const double *)lcol->data;
                        double *dp = (double *)dst->data + dst_offset;
                        double buf[1024];
                        for (size_t base = 0; base < n; base += 1024u) {
                            size_t ch =
                                (n - base < 1024u) ? (n - base) : 1024u;
                            const uint32_t *s = sel + start + base;
                            for (size_t i = 0; i < ch; i++) buf[i] = sp[s[i]];
                            avx2_eval_f64_binop_lit(buf, rhs, inner->kind, ch,
                                                    dp + base);
                        }
                    }
                    return CR_OK;
                }
                if (inner->rhs->kind == CR_EXPR_COL) {
                    ptrdiff_t ridx = cr_table_find_col(tbl, inner->rhs->name);
                    if (ridx >= 0) {
                        const CrColumn *rcol = &tbl->cols[ridx];
                        if (!rcol->validity && rcol->dtype == CR_TYPE_F64) {
                            if (!sel) {
                                avx2_eval_f64_binop_vec(
                                    (const double *)lcol->data + start,
                                    (const double *)rcol->data + start,
                                    inner->kind, n,
                                    (double *)dst->data + dst_offset);
                            } else {
                                const double *lsp = (const double *)lcol->data;
                                const double *rsp = (const double *)rcol->data;
                                double *dp = (double *)dst->data + dst_offset;
                                double lbuf[1024], rbuf[1024];
                                for (size_t base = 0; base < n; base += 1024u) {
                                    size_t ch = (n - base < 1024u)
                                                    ? (n - base)
                                                    : 1024u;
                                    const uint32_t *s = sel + start + base;
                                    for (size_t i = 0; i < ch; i++) {
                                        lbuf[i] = lsp[s[i]];
                                        rbuf[i] = rsp[s[i]];
                                    }
                                    avx2_eval_f64_binop_vec(lbuf, rbuf,
                                                            inner->kind, ch,
                                                            dp + base);
                                }
                            }
                            return CR_OK;
                        }
                    }
                }
            }
            if (!lcol->validity && dst->dtype == CR_TYPE_I64 &&
                lcol->dtype == CR_TYPE_I64 &&
                inner->rhs->kind == CR_EXPR_LIT_I64 &&
                (inner->kind == CR_EXPR_ADD || inner->kind == CR_EXPR_SUB ||
                 inner->kind == CR_EXPR_MUL)) {
                if (!sel) {
                    avx2_eval_i64_binop_lit(
                        (const int64_t *)lcol->data + start,
                        inner->rhs->lit.i64, inner->kind, n,
                        (int64_t *)dst->data + dst_offset);
                } else {
                    const int64_t *sp = (const int64_t *)lcol->data;
                    int64_t *dp = (int64_t *)dst->data + dst_offset;
                    int64_t buf[1024];
                    for (size_t base = 0; base < n; base += 1024u) {
                        size_t ch = (n - base < 1024u) ? (n - base) : 1024u;
                        const uint32_t *s = sel + start + base;
                        for (size_t i = 0; i < ch; i++) buf[i] = sp[s[i]];
                        avx2_eval_i64_binop_lit(buf, inner->rhs->lit.i64,
                                                inner->kind, ch, dp + base);
                    }
                }
                return CR_OK;
            }
        }
    }
#endif

    for (size_t i = 0; i < n; i++) {
        size_t r = sel ? sel[start + i] : (start + i);
        size_t out_r = dst_offset + i;

        if (dst->dtype == CR_TYPE_F64) {
            double val = 0.0;
            bool valid = false;
            if (!eval_row_f64(inner, tbl, r, &val, &valid, err)) {
                return err ? err->code : CR_ERR_INTERNAL;
            }
            if (!valid) {
                cr_column_set_null(dst, out_r, true);
            } else {
                ((double *)dst->data)[out_r] = val;
            }
        } else if (dst->dtype == CR_TYPE_I64 ||
                   dst->dtype == CR_TYPE_TIMESTAMP_US) {
            int64_t val = 0;
            bool valid = false;
            if (!eval_row_i64(inner, tbl, r, &val, &valid, err)) {
                return err ? err->code : CR_ERR_INTERNAL;
            }
            if (!valid) {
                cr_column_set_null(dst, out_r, true);
            } else {
                ((int64_t *)dst->data)[out_r] = val;
            }
        } else if (dst->dtype == CR_TYPE_I32 || dst->dtype == CR_TYPE_DATE32) {
            int64_t val = 0;
            bool valid = false;
            if (!eval_row_i64(inner, tbl, r, &val, &valid, err)) {
                return err ? err->code : CR_ERR_INTERNAL;
            }
            if (!valid) {
                cr_column_set_null(dst, out_r, true);
            } else {
                ((int32_t *)dst->data)[out_r] = (int32_t)val;
            }
        } else if (dst->dtype == CR_TYPE_BOOL) {
            bool val = false, valid = false;
            if (!eval_row_bool(inner, tbl, r, &val, &valid, err)) {
                return err ? err->code : CR_ERR_INTERNAL;
            }
            if (!valid) {
                cr_column_set_null(dst, out_r, true);
            } else {
                ((uint8_t *)dst->data)[out_r] = val ? 1u : 0u;
            }
        } else if (dst->dtype == CR_TYPE_STR) {
            CrStringView sv = {0};
            bool valid = false;
            if (!eval_row_sv(inner, tbl, r, &sv, &valid, err)) {
                return err ? err->code : CR_ERR_INTERNAL;
            }
            if (!valid) {
                cr_column_set_null(dst, out_r, true);
                ((CrStringView *)dst->data)[out_r] = (CrStringView){0};
            } else if (sv.len <= CR_STR_INLINE_MAX) {
                CrStringView clean = {0};
                clean.len = sv.len;
                if (sv.len > 0) memcpy(clean.prefix, sv.prefix, sv.len);
                ((CrStringView *)dst->data)[out_r] = clean;
            } else {
                CrStringView copy = {0};
                copy.len = sv.len;
                memcpy(copy.prefix, sv.prefix, 4u);
                copy.data.ptr = cr_arena_strdup(sa, cr_sv_ptr(&sv), sv.len);
                if (!copy.data.ptr) {
                    cr_error_set(err, CR_ERR_OOM, "Out of memory");
                    return CR_ERR_OOM;
                }
                ((CrStringView *)dst->data)[out_r] = copy;
            }
        } else {
            cr_error_set(err, CR_ERR_TYPE_MISMATCH,
                         "Unsupported target column dtype in mutate");
            return CR_ERR_TYPE_MISMATCH;
        }
    }
    return CR_OK;
}

CrStatus cr_expr_eval_into(const CrExpr *expr, const CrTable *tbl,
                           const uint32_t *sel, size_t start, size_t end,
                           CrColumn *dst, size_t dst_offset, CrError *err) {
    return cr_expr_eval_into_arena(expr, tbl, sel, start, end, dst, dst_offset,
                                   NULL, err);
}
