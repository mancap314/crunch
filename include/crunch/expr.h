#ifndef CRUNCH_EXPR_H
#define CRUNCH_EXPR_H

#include "crunch/column.h"
#include "crunch/core.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum CrExprKind {
    CR_EXPR_COL = 0,
    CR_EXPR_LIT_I64,
    CR_EXPR_LIT_F64,
    CR_EXPR_LIT_BOOL,
    CR_EXPR_LIT_STR,
    CR_EXPR_ADD,
    CR_EXPR_SUB,
    CR_EXPR_MUL,
    CR_EXPR_DIV,
    CR_EXPR_EQ,
    CR_EXPR_NE,
    CR_EXPR_LT,
    CR_EXPR_LE,
    CR_EXPR_GT,
    CR_EXPR_GE,
    CR_EXPR_AND,
    CR_EXPR_OR,
    CR_EXPR_NOT,
    CR_EXPR_IS_NA,
    CR_EXPR_COALESCE,
    CR_EXPR_ALIAS,
    CR_EXPR_WIN_ROW_NUMBER,
    CR_EXPR_WIN_COUNT,
    CR_EXPR_WIN_SUM,
    CR_EXPR_WIN_MEAN,
    CR_EXPR_WIN_MIN,
    CR_EXPR_WIN_MAX,
    CR_EXPR_WIN_LAG,
    CR_EXPR_WIN_LEAD
} CrExprKind;

typedef struct CrExpr {
    atomic_int refs;
    CrExprKind kind;
    char *name; /* column name for COL or output alias for ALIAS */
    union {
        int64_t i64;
        double f64;
        bool b;
        char *str;
        int64_t offset; /* for WIN_LAG / WIN_LEAD */
    } lit;
    struct CrExpr *lhs;
    struct CrExpr *rhs; /* optional default expr for WIN_LAG / WIN_LEAD */
} CrExpr;

CrExpr *cr_expr_retain(CrExpr *e);
void cr_expr_release(CrExpr *e);

/* Expression AST constructors (return unowned refs=0 nodes adopted by parent/verb). */
CrExpr *cr_col(const char *name);
CrExpr *cr_lit_i64(int64_t v);
CrExpr *cr_lit_f64(double v);
CrExpr *cr_lit_bool(bool v);
CrExpr *cr_lit_str(const char *s);

CrExpr *cr_add(CrExpr *lhs, CrExpr *rhs);
CrExpr *cr_sub(CrExpr *lhs, CrExpr *rhs);
CrExpr *cr_mul(CrExpr *lhs, CrExpr *rhs);
CrExpr *cr_div(CrExpr *lhs, CrExpr *rhs);

CrExpr *cr_eq(CrExpr *lhs, CrExpr *rhs);
CrExpr *cr_ne(CrExpr *lhs, CrExpr *rhs);
CrExpr *cr_lt(CrExpr *lhs, CrExpr *rhs);
CrExpr *cr_le(CrExpr *lhs, CrExpr *rhs);
CrExpr *cr_gt(CrExpr *lhs, CrExpr *rhs);
CrExpr *cr_ge(CrExpr *lhs, CrExpr *rhs);

CrExpr *cr_and(CrExpr *lhs, CrExpr *rhs);
CrExpr *cr_or(CrExpr *lhs, CrExpr *rhs);
CrExpr *cr_not(CrExpr *expr);
CrExpr *cr_is_na(CrExpr *expr);
CrExpr *cr_coalesce(CrExpr *lhs, CrExpr *rhs);

CrExpr *cr_as(const char *alias, CrExpr *expr);

/* Grouped window expression constructors (used inside mutate() after group_by()) */
CrExpr *cr_win_row_number(void);
CrExpr *cr_win_count(void);
CrExpr *cr_win_sum(CrExpr *expr);
CrExpr *cr_win_mean(CrExpr *expr);
CrExpr *cr_win_min(CrExpr *expr);
CrExpr *cr_win_max(CrExpr *expr);
CrExpr *cr_win_lag(CrExpr *expr, int64_t offset, CrExpr *default_expr);
CrExpr *cr_win_lead(CrExpr *expr, int64_t offset, CrExpr *default_expr);

bool cr_expr_has_window(const CrExpr *expr);
CrExpr *cr_expr_fold_constants(CrExpr *expr);

/* Infers the output dtype of expr against tbl. */
CrStatus cr_expr_infer_type(const CrExpr *expr, const CrTable *tbl,
                            CrDType *out_type, CrError *err);

/*
 * Evaluates a boolean predicate expr over positions [start, end) of in_sel
 * (or contiguous rows [start, end) if in_sel == NULL), writing matching row
 * indices into out_sel.
 */
CrStatus cr_expr_eval_filter_sel(const CrExpr *expr, const CrTable *tbl,
                                 const uint32_t *in_sel, size_t start,
                                 size_t end, uint32_t *out_sel,
                                 size_t *out_count, CrError *err);

/* Convenience wrapper for contiguous row range [start, end). */
CrStatus cr_expr_eval_filter_range(const CrExpr *expr, const CrTable *tbl,
                                   size_t start, size_t end, uint32_t *out_sel,
                                   size_t *out_count, CrError *err);

/*
 * Evaluates a value expression over positions [start, end) of sel
 * (or contiguous rows [start, end) if sel == NULL) into dst[dst_offset..].
 */
CrStatus cr_expr_eval_into(const CrExpr *expr, const CrTable *tbl,
                           const uint32_t *sel, size_t start, size_t end,
                           CrColumn *dst, size_t dst_offset, CrError *err);

#ifdef __cplusplus
}
#endif

#endif /* CRUNCH_EXPR_H */
