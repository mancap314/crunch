#ifndef CRUNCH_OPS_H
#define CRUNCH_OPS_H

#include "crunch/column.h"
#include "crunch/core.h"
#include "crunch/expr.h"

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Sort keys (arrange) ---- */
typedef struct CrSortKey {
    const char *col_name;
    bool desc;
    bool na_last;
} CrSortKey;

CR_INLINE CrSortKey cr_asc(const char *col_name) {
    CrSortKey k = {.col_name = col_name, .desc = false, .na_last = true};
    return k;
}

CR_INLINE CrSortKey cr_desc(const char *col_name) {
    CrSortKey k = {.col_name = col_name, .desc = true, .na_last = true};
    return k;
}

/* ---- Aggregation specs (summarise) ---- */
typedef enum CrAggKind {
    CR_AGG_COUNT = 0,
    CR_AGG_SUM,
    CR_AGG_MEAN,
    CR_AGG_MIN,
    CR_AGG_MAX,
    CR_AGG_VAR,
    CR_AGG_SD,
    CR_AGG_N_DISTINCT,
    CR_AGG_MEDIAN,
    CR_AGG_QUANTILE
} CrAggKind;

typedef struct CrAgg {
    CrAggKind kind;
    const char *col_name; /* NULL for CR_AGG_COUNT */
    const char *out_name;
    double param; /* quantile probability for CR_AGG_QUANTILE */
} CrAgg;

CR_INLINE CrAgg cr_agg_count(const char *out_name) {
    CrAgg a = {.kind = CR_AGG_COUNT, .col_name = NULL, .out_name = out_name, .param = 0.0};
    return a;
}
CR_INLINE CrAgg cr_agg_sum(const char *col, const char *out_name) {
    CrAgg a = {.kind = CR_AGG_SUM, .col_name = col, .out_name = out_name, .param = 0.0};
    return a;
}
CR_INLINE CrAgg cr_agg_mean(const char *col, const char *out_name) {
    CrAgg a = {.kind = CR_AGG_MEAN, .col_name = col, .out_name = out_name, .param = 0.0};
    return a;
}
CR_INLINE CrAgg cr_agg_min(const char *col, const char *out_name) {
    CrAgg a = {.kind = CR_AGG_MIN, .col_name = col, .out_name = out_name, .param = 0.0};
    return a;
}
CR_INLINE CrAgg cr_agg_max(const char *col, const char *out_name) {
    CrAgg a = {.kind = CR_AGG_MAX, .col_name = col, .out_name = out_name, .param = 0.0};
    return a;
}
CR_INLINE CrAgg cr_agg_var(const char *col, const char *out_name) {
    CrAgg a = {.kind = CR_AGG_VAR, .col_name = col, .out_name = out_name, .param = 0.0};
    return a;
}
CR_INLINE CrAgg cr_agg_sd(const char *col, const char *out_name) {
    CrAgg a = {.kind = CR_AGG_SD, .col_name = col, .out_name = out_name, .param = 0.0};
    return a;
}
CR_INLINE CrAgg cr_agg_n_distinct(const char *col, const char *out_name) {
    CrAgg a = {.kind = CR_AGG_N_DISTINCT, .col_name = col, .out_name = out_name, .param = 0.0};
    return a;
}
CR_INLINE CrAgg cr_agg_median(const char *col, const char *out_name) {
    CrAgg a = {.kind = CR_AGG_MEDIAN, .col_name = col, .out_name = out_name, .param = 0.5};
    return a;
}
CR_INLINE CrAgg cr_agg_quantile(const char *col, double prob,
                                const char *out_name) {
    CrAgg a = {.kind = CR_AGG_QUANTILE, .col_name = col, .out_name = out_name, .param = prob};
    return a;
}

/* ---- Rename & relocate specs ---- */
typedef struct CrRenamePair {
    const char *old_name;
    const char *new_name;
} CrRenamePair;

CR_INLINE CrRenamePair cr_rename_pair(const char *old_name,
                                      const char *new_name) {
    CrRenamePair p = {.old_name = old_name, .new_name = new_name};
    return p;
}

typedef enum CrRelocatePos {
    CR_RELOCATE_FRONT = 0,
    CR_RELOCATE_BEFORE,
    CR_RELOCATE_AFTER
} CrRelocatePos;

typedef struct CrRelocateOpts {
    CrRelocatePos pos;
    const char *anchor_col; /* required for BEFORE / AFTER */
} CrRelocateOpts;

/* ---- Column selection pattern helpers ---- */
typedef enum CrSelectPredKind {
    CR_SEL_STARTS_WITH = 0,
    CR_SEL_ENDS_WITH,
    CR_SEL_CONTAINS,
    CR_SEL_ALL_OF
} CrSelectPredKind;

typedef struct CrColSelector {
    CrSelectPredKind kind;
    const char *pattern;
    size_t n_names;
    const char *const *names;
} CrColSelector;

CR_INLINE CrColSelector cr_starts_with(const char *prefix) {
    CrColSelector s = {.kind = CR_SEL_STARTS_WITH, .pattern = prefix, .n_names = 0, .names = NULL};
    return s;
}
CR_INLINE CrColSelector cr_ends_with(const char *suffix) {
    CrColSelector s = {.kind = CR_SEL_ENDS_WITH, .pattern = suffix, .n_names = 0, .names = NULL};
    return s;
}
CR_INLINE CrColSelector cr_contains(const char *substr) {
    CrColSelector s = {.kind = CR_SEL_CONTAINS, .pattern = substr, .n_names = 0, .names = NULL};
    return s;
}

/* ---- Pivot wider options ---- */
typedef struct CrPivotWiderOpts {
    bool has_fill;
    double fill_f64;
    int64_t fill_i64;
    const char *fill_str;
    bool has_values_fn;
    CrAggKind values_fn; /* defaults to first/last overwrite if false */
} CrPivotWiderOpts;

#define cr_pivot_wider_opts(...) ((CrPivotWiderOpts){__VA_ARGS__})

/* ---- Join types ---- */
typedef enum CrJoinKind {
    CR_JOIN_INNER = 0,
    CR_JOIN_LEFT,
    CR_JOIN_RIGHT,
    CR_JOIN_FULL,
    CR_JOIN_SEMI,
    CR_JOIN_ANTI
} CrJoinKind;

/* ---- Internal parallel execution kernels ---- */
CrTable *cr_exec_arrange(const CrTable *in_tbl, size_t n_keys,
                         const CrSortKey *keys, CrError *err);

CrTable *cr_exec_distinct(const CrTable *in_tbl, size_t n_cols,
                          char *const *cols, CrError *err);

CrTable *cr_exec_summarise(const CrTable *in_tbl, size_t n_group_cols,
                           char *const *group_cols, size_t n_aggs,
                           const CrAgg *aggs, CrError *err);

CrTable *cr_exec_pivot_longer(const CrTable *in_tbl, size_t n_cols,
                              char *const *cols, const char *names_to,
                              const char *values_to, CrError *err);

CrTable *cr_exec_pivot_wider(const CrTable *in_tbl, const char *names_from,
                             const char *values_from,
                             const CrPivotWiderOpts *opts, CrError *err);

CrTable *cr_exec_join(const CrTable *left, const CrTable *right,
                      CrJoinKind kind, size_t n_keys,
                      char *const *left_keys, char *const *right_keys,
                      CrError *err);

CrStatus cr_exec_window_eval(const CrTable *tbl, size_t n_group_cols,
                             char *const *group_cols, const CrExpr *expr,
                             CrColumn *out_col, CrError *err);

#ifdef __cplusplus
}
#endif

#endif /* CRUNCH_OPS_H */
