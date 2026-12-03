#ifndef CRUNCH_DF_H
#define CRUNCH_DF_H

#include "crunch/chain.h"
#include "crunch/column.h"
#include "crunch/core.h"
#include "crunch/expr.h"
#include "crunch/io.h"
#include "crunch/ops.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct CrDf CrDf;

/*
 * Fluent dplyr-like DataFrame handle using iso-c-chaining semantics:
 *   - Methods read the implicit receiver from the _Thread_local self stack
 *   - Temporary intermediates (refs == 0) are freed automatically
 *   - ->save() retains the handle; ->collect() / ->$$ materializes to CrTable*
 */
struct CrDf {
    CrChainHeader chain;

    /* Single-table verbs */
    CrDf *(*filter)(CrExpr *predicate);
    CrDf *(*drop_na)(size_t n_cols, const char *const *cols);
    CrDf *(*fill_na)(size_t n_exprs, CrExpr *const *exprs);
    CrDf *(*select)(size_t n_cols, const char *const *cols);
    CrDf *(*select_match)(CrColSelector pred);
    CrDf *(*rename)(size_t n_pairs, const CrRenamePair *pairs);
    CrDf *(*relocate)(size_t n_cols, const char *const *cols,
                      CrRelocateOpts opts);
    CrDf *(*mutate)(size_t n_exprs, CrExpr *const *exprs);
    CrDf *(*transmute)(size_t n_exprs, CrExpr *const *exprs);
    CrDf *(*distinct)(size_t n_cols, const char *const *cols);
    CrDf *(*slice)(size_t offset, size_t count);
    CrDf *(*head)(size_t count);
    CrDf *(*tail)(size_t count);

    /* Sorting, grouping & aggregation */
    CrDf *(*arrange)(size_t n_keys, const CrSortKey *keys);
    CrDf *(*group_by)(size_t n_cols, const char *const *cols);
    CrDf *(*ungroup)(void);
    CrDf *(*summarise)(size_t n_aggs, const CrAgg *aggs);

    /* Reshaping (tidyr) */
    CrDf *(*pivot_longer)(size_t n_cols, const char *const *cols,
                          const char *names_to, const char *values_to);
    CrDf *(*pivot_wider)(const char *names_from, const char *values_from,
                         CrPivotWiderOpts opts);

    /* Two-table joins (dplyr) */
    CrDf *(*inner_join)(CrDf *right, size_t n_keys,
                        const char *const *left_keys,
                        const char *const *right_keys);
    CrDf *(*left_join)(CrDf *right, size_t n_keys,
                       const char *const *left_keys,
                       const char *const *right_keys);
    CrDf *(*right_join)(CrDf *right, size_t n_keys,
                        const char *const *left_keys,
                        const char *const *right_keys);
    CrDf *(*full_join)(CrDf *right, size_t n_keys,
                       const char *const *left_keys,
                       const char *const *right_keys);
    CrDf *(*semi_join)(CrDf *right, size_t n_keys,
                       const char *const *left_keys,
                       const char *const *right_keys);
    CrDf *(*anti_join)(CrDf *right, size_t n_keys,
                       const char *const *left_keys,
                       const char *const *right_keys);

    /* Lifecycle / terminal operators */
    CrDf *(*save)(void);
    CrDf *(*bind)(void);
    CrTable *(*collect)(void);

    /* Terminal I/O sinks (execute pipeline, write, free temps, return status) */
    CrStatus (*write_csv)(const char *path, CrCsvOpts opts);
    CrStatus (*write_parquet)(const char *path, CrParquetWriteOpts opts);
    CrStatus (*write_sqlite)(const char *db_path, const char *table_name,
                             bool replace);
    CrStatus (*write_postgres)(const char *conninfo, const char *table_name,
                               bool truncate_first);
    CrStatus (*write_xlsx)(const char *path, const char *sheet_name);

    /* Sticky error inspection (non-destructive if saved) */
    bool (*ok)(void);
    CrStatus (*err_code)(void);
    const char *(*err_msg)(void);

    /* Internal state */
    CrError err;
    struct CrPlanNode *plan;
};

/* Constructors & lifecycle */
CrDf *cr_df_from_table(CrTable *tbl);
CrDf *cr_df_read_csv(const char *path, CrCsvOpts opts);
CrDf *cr_df_read_parquet(const char *path, CrParquetReadOpts opts);
CrDf *cr_df_read_sqlite(const char *db_path, const char *query_or_table);
CrDf *cr_df_read_postgres(const char *conninfo, const char *query_or_table);
CrDf *cr_df_read_xlsx(const char *path, const char *sheet_name, bool no_header);
CrDf *cr_df_bind(CrDf *df);
void cr_df_release(CrDf *df);
void cr_df_cleanup_ptr(CrDf **df);

#define CR_DF_SCOPED CR_SCOPED(cr_df_cleanup_ptr)

/* Ergonomic C11 compound-literal helpers */
#define CR_COLS(...) \
    (sizeof((const char *[]){__VA_ARGS__}) / sizeof(const char *)), \
    ((const char *[]){__VA_ARGS__})

#define CR_ALL_COLS 0u, NULL

#define CR_EXPRS(...) \
    (sizeof((CrExpr *[]){__VA_ARGS__}) / sizeof(CrExpr *)), \
    ((CrExpr *[]){__VA_ARGS__})

#define CR_KEYS(...) \
    (sizeof((CrSortKey[]){__VA_ARGS__}) / sizeof(CrSortKey)), \
    ((CrSortKey[]){__VA_ARGS__})

#define CR_AGGS(...) \
    (sizeof((CrAgg[]){__VA_ARGS__}) / sizeof(CrAgg)), \
    ((CrAgg[]){__VA_ARGS__})

#define CR_RENAMES(...) \
    (sizeof((CrRenamePair[]){__VA_ARGS__}) / sizeof(CrRenamePair)), \
    ((CrRenamePair[]){__VA_ARGS__})

#define CR_ON(...) \
    (sizeof((const char *[]){__VA_ARGS__}) / sizeof(const char *)), \
    ((const char *[]){__VA_ARGS__}), ((const char *[]){__VA_ARGS__})

#define CR_ON_PAIR(l_col, r_col) \
    1u, ((const char *[]){l_col}), ((const char *[]){r_col})

CR_INLINE CrRelocateOpts cr_front(void) {
    CrRelocateOpts o = {.pos = CR_RELOCATE_FRONT, .anchor_col = NULL};
    return o;
}
CR_INLINE CrRelocateOpts cr_before(const char *col) {
    CrRelocateOpts o = {.pos = CR_RELOCATE_BEFORE, .anchor_col = col};
    return o;
}
CR_INLINE CrRelocateOpts cr_after(const char *col) {
    CrRelocateOpts o = {.pos = CR_RELOCATE_AFTER, .anchor_col = col};
    return o;
}

#ifdef __cplusplus
}
#endif

#endif /* CRUNCH_DF_H */
