#ifndef CRUNCH_PLAN_INTERNAL_H
#define CRUNCH_PLAN_INTERNAL_H

#include "crunch/df.h"

typedef enum CrPlanKind {
    CR_PLAN_SCAN_TABLE = 0,
    CR_PLAN_SCAN_CSV,
    CR_PLAN_SCAN_PARQUET,
    CR_PLAN_SCAN_SQLITE,
    CR_PLAN_SCAN_POSTGRES,
    CR_PLAN_SCAN_XLSX,
    CR_PLAN_FILTER,
    CR_PLAN_DROP_NA,
    CR_PLAN_FILL_NA,
    CR_PLAN_SELECT,
    CR_PLAN_SELECT_MATCH,
    CR_PLAN_RENAME,
    CR_PLAN_RELOCATE,
    CR_PLAN_MUTATE,
    CR_PLAN_TRANSMUTE,
    CR_PLAN_DISTINCT,
    CR_PLAN_SLICE,
    CR_PLAN_TAIL,
    CR_PLAN_ARRANGE,
    CR_PLAN_GROUP_BY,
    CR_PLAN_UNGROUP,
    CR_PLAN_SUMMARISE,
    CR_PLAN_PIVOT_LONGER,
    CR_PLAN_PIVOT_WIDER,
    CR_PLAN_JOIN
} CrPlanKind;

typedef struct CrPlanNode {
    atomic_int refs;
    CrPlanKind kind;
    struct CrPlanNode *input;
    struct CrPlanNode *right; /* for CR_PLAN_JOIN */

    CrTable *source_table;
    CrExpr *predicate;

    size_t n_cols;
    char **col_names;

    CrSelectPredKind sel_pred_kind;
    char *sel_pattern;

    size_t n_renames;
    char **old_names;
    char **new_names;

    CrRelocatePos reloc_pos;
    char *reloc_anchor;

    size_t n_exprs;
    CrExpr **exprs;
    size_t n_mutate_keep;
    char **mutate_keep_cols;

    size_t slice_offset;
    size_t slice_count;

    size_t n_keys;
    CrSortKey *sort_keys;
    char **sort_key_names;

    size_t n_aggs;
    CrAgg *aggs;
    char **agg_col_names;
    char **agg_out_names;

    char *names_to;
    char *values_to;
    char *names_from;
    char *values_from;
    CrPivotWiderOpts wider_opts;
    char *wider_fill_str;

    /* Scan node parameters */
    char *io_path;
    char *io_sub;
    CrCsvOpts csv_opts;
    char *csv_na;
    char **csv_schema_names;
    CrDType *csv_schema_types;
    CrParquetReadOpts pq_read_opts;
    char **pq_proj_names;
    CrExpr *pq_pushdown_pred;
    bool xlsx_no_header;

    /* Join node parameters */
    CrJoinKind join_kind;
    size_t n_join_keys;
    char **join_left_keys;
    char **join_right_keys;
} CrPlanNode;

CrPlanNode *cr_plan_create(CrPlanKind kind, CrPlanNode *input);
CrPlanNode *cr_plan_retain(CrPlanNode *p);
void cr_plan_release(CrPlanNode *p);
char *cr_dup_cstr(const char *s);

/* Returns an optimized physical plan DAG (caller owns returned ref). */
CrPlanNode *cr_plan_optimize(CrPlanNode *root);

/* Execute summarise() with optional selection vector and fused mutate expressions. */
CrTable *cr_exec_summarise_fused(const CrTable *in_tbl, const uint32_t *sel,
                                 size_t n_sel, size_t n_group_cols,
                                 char *const *group_cols, size_t n_aggs,
                                 const CrAgg *aggs,
                                 const CrExpr *const *agg_exprs,
                                 CrError *err);

CrTable *cr_exec_summarise_sel(const CrTable *in_tbl, const uint32_t *sel,
                               size_t n_sel, size_t n_group_cols,
                               char *const *group_cols, size_t n_aggs,
                               const CrAgg *aggs, CrError *err);

/* Filtered Parquet scan combining page decode + row-group predicate filtering. */
CrTable *cr_io_read_parquet_filtered(const char *path, CrParquetReadOpts opts,
                                     const CrExpr *exact_pred, CrError *err);

/* Internal unzeroed column allocation for callers overwriting all elements. */
CrStatus cr_column_init_uninit(CrColumn *col, const char *name, CrDType dtype,
                               size_t capacity);

/* Internal expression evaluation targeting a caller-provided string arena. */
CrStatus cr_expr_eval_into_arena(const CrExpr *expr, const CrTable *tbl,
                                 const uint32_t *sel, size_t start, size_t end,
                                 CrColumn *dst, size_t dst_offset,
                                 CrArena *str_arena, CrError *err);

#endif /* CRUNCH_PLAN_INTERNAL_H */
