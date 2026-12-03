# crunch API Reference

Complete reference of all public types, functions, `CrDf` fluent methods, and helper macros across `include/crunch/*.h`.

Include the umbrella header:

```c
#include "crunch/crunch.h"
```

Define `#define CR_NO_SHORT_NAMES` before including `crunch/crunch.h` to disable short-name and `$` / `$$` convenience macros.

---

## Table of Contents

1. [DataFrame Constructors & Lifecycle (`df.h`)](#1-dataframe-constructors--lifecycle-dfh)
2. [Fluent `CrDf` Methods (`df.h`)](#2-fluent-crdf-methods-dfh)
3. [Macros & Operator Descriptors (`crunch.h`, `df.h`, `ops.h`)](#3-macros--operator-descriptors-crunchh-dfh-opsh)
4. [Expression AST & Evaluator (`expr.h`)](#4-expression-ast--evaluator-exprh)
5. [I/O Connectors & Options (`io.h`)](#5-i%2Fo-connectors--options-ioh)
6. [Columnar Tables & Columns (`column.h`)](#6-columnar-tables--columns-columnh)
7. [Core Utilities, Allocator & Errors (`core.h`)](#7-core-utilities-allocator--errors-coreh)
8. [Chaining Runtime (`chain.h`)](#8-chaining-runtime-chainh)
9. [Thread Pool (`thread_pool.h`)](#9-thread-pool-thread_poolh)

---

## 1. DataFrame Constructors & Lifecycle (`df.h`)

All DataFrame constructors allocate a lazy `CrDf*` handle (`refs = 0` temporary) and push it onto the calling thread's `_Thread_local` receiver stack.

### Constructors

| Signature | Description |
| :--- | :--- |
| `CrDf *cr_df_from_table(CrTable *tbl)` | Wraps an existing `CrTable*` (retains a reference) as a lazy scan source. |
| `CrDf *cr_df_read_csv(const char *path, CrCsvOpts opts)` | Creates a lazy CSV scan source. |
| `CrDf *cr_df_read_parquet(const char *path, CrParquetReadOpts opts)` | Creates a lazy Parquet scan source (supports projection & row-group pruning). |
| `CrDf *cr_df_read_sqlite(const char *db_path, const char *query_or_table)` | Creates a lazy SQLite scan source from a table name or `SELECT`/`WITH`/`PRAGMA` query. |
| `CrDf *cr_df_read_postgres(const char *conninfo, const char *query_or_table)` | Creates a lazy PostgreSQL `COPY ... TO STDOUT (FORMAT BINARY)` scan source. |
| `CrDf *cr_df_read_xlsx(const char *path, const char *sheet_name, bool no_header)` | Creates a lazy Excel `.xlsx` scan source (`sheet_name == NULL` selects the first sheet). |

### Lifecycle Functions

| Signature | Description |
| :--- | :--- |
| `CrDf *cr_df_bind(CrDf *df)` | Binds a saved `CrDf*` to the top of the calling thread's `_Thread_local` self stack. Equivalent to `$(df)`. |
| `void cr_df_release(CrDf *df)` | Decrements the refcount on a `->save()`d `CrDf*` and frees it when `refs == 0`. |
| `void cr_df_cleanup_ptr(CrDf **df)` | Cleanup callback used by `CR_DF_SCOPED` (`__attribute__((cleanup))` on GCC/Clang). |

---

## 2. Fluent `CrDf` Methods (`df.h`)

Invoke these via `->` on any `CrDf*` chain. Intermediate `refs == 0` handles are freed automatically as each link executes.

### Single-Table Verbs

| Method Signature | Description |
| :--- | :--- |
| `df->filter(CrExpr *predicate)` | Keeps rows where `predicate` evaluates to `true`. Uses selection vectors without eager row copying. |
| `df->select(size_t n_cols, const char *const *cols)` | Projects and orders the specified columns zero-copy. Helper: `cols("a", "b")`. |
| `df->select_match(CrColSelector pred)` | Selects columns matching a name predicate (`cr_starts_with`, `cr_ends_with`, `cr_contains`). |
| `df->rename(size_t n_pairs, const CrRenamePair *pairs)` | Renames columns zero-copy. Helper: `renames(cr_rename_pair("old", "new"))`. |
| `df->relocate(size_t n_cols, const char *const *cols, CrRelocateOpts opts)` | Moves columns to front, before, or after an anchor column zero-copy (`cr_front()`, `cr_before("col")`, `cr_after("col")`). |
| `df->mutate(size_t n_exprs, CrExpr *const *exprs)` | Adds or overwrites columns using `as("name", expr)`. Respects active `group_by()` for window expressions. Helper: `exprs(...)`. |
| `df->transmute(size_t n_exprs, CrExpr *const *exprs)` | Like `mutate()`, but drops all columns not listed in `exprs`. |
| `df->drop_na(size_t n_cols, const char *const *cols)` | Drops rows containing `NA` in any listed column (`all_cols` / `0, NULL` checks all columns). Zero-copy no-op when none of the checked columns have a validity bitmap. |
| `df->fill_na(size_t n_exprs, CrExpr *const *exprs)` | Replaces `NA` values in existing named columns in place via `as("col", fallback_expr)` (`coalesce(col("col"), fallback_expr)`), preserving column order and sharing zero-copy when a target column has no `NA`s and matching type. Helper: `exprs(...)`. |
| `df->distinct(size_t n_cols, const char *const *cols)` | Parallel hash deduplication on `cols` (pass `all_cols` / `0, NULL` for all columns), preserving first-occurrence order. |
| `df->slice(size_t offset, size_t count)` | Keeps `count` rows starting at `offset` via selection vector. |
| `df->head(size_t count)` | Equivalent to `slice(0, count)`. |
| `df->tail(size_t count)` | Keeps the last `count` rows. |

### Sorting, Grouping & Aggregation

| Method Signature | Description |
| :--- | :--- |
| `df->arrange(size_t n_keys, const CrSortKey *keys)` | Sorts rows by one or more keys (`asc("col")`, `desc("col")`). Uses parallel LSD radix sort for single-key non-null numeric columns and parallel stable merge sort otherwise. Helper: `keys(...)`. |
| `df->group_by(size_t n_cols, const char *const *cols)` | Sets active grouping columns for downstream `summarise()` or window `mutate()`. |
| `df->ungroup(void)` | Clears active grouping columns. |
| `df->summarise(size_t n_aggs, const CrAgg *aggs)` | Computes grouped (or global if ungrouped) aggregations via 64-way radix-partitioned parallel hashing, then clears grouping. Helper: `aggs(...)`. |

### Reshaping (`tidyr`)

| Method Signature | Description |
| :--- | :--- |
| `df->pivot_longer(size_t n_cols, const char *const *cols, const char *names_to, const char *values_to)` | Melts `cols` into key/value columns (`names_to`, `values_to`) in parallel across input row morsels. |
| `df->pivot_wider(const char *names_from, const char *values_from, CrPivotWiderOpts opts)` | Pivots unique values of `names_from` into wide columns populated from `values_from` (with optional `values_fill` and `values_fn` aggregation). |

### Two-Table Joins

All join methods accept `right` as either an inline fluent chain (`cr_df_from_table(...)`) or a saved `CrDf*` (including self-joins). Duplicate non-key right columns receive a `.y` suffix.

| Method Signature | Description |
| :--- | :--- |
| `df->inner_join(CrDf *right, size_t n_keys, const char *const *left_keys, const char *const *right_keys)` | Rows matching in both tables. Helpers: `on("k")` or `on_pair("lk", "rk")`. |
| `df->left_join(CrDf *right, size_t n_keys, const char *const *left_keys, const char *const *right_keys)` | All left rows + matching right columns (`NA` if unmatched). |
| `df->right_join(CrDf *right, size_t n_keys, const char *const *left_keys, const char *const *right_keys)` | All right rows + matching left columns (`NA` if unmatched). |
| `df->full_join(CrDf *right, size_t n_keys, const char *const *left_keys, const char *const *right_keys)` | All rows from both tables (`NA` for unmatched sides). |
| `df->semi_join(CrDf *right, size_t n_keys, const char *const *left_keys, const char *const *right_keys)` | Left rows (left columns only) that have at least one match in `right`. |
| `df->anti_join(CrDf *right, size_t n_keys, const char *const *left_keys, const char *const *right_keys)` | Left rows (left columns only) that have no match in `right`. |

### Lifecycle, Error Inspection & Terminal Sinks

| Method Signature | Description |
| :--- | :--- |
| `df->save(void)` | Increments the `CrDf*` refcount so it survives chain execution and can be reused via `$(saved)`. Release later with `cr_df_release(saved)`. |
| `df->bind(void)` | Re-binds the receiver to the top of the `_Thread_local` stack. |
| `df->collect(void)` | **Terminal:** Optimizes and executes the plan, frees temporary `CrDf*` wrappers, and returns a newly retained `CrTable*` (or `NULL` on error). Alias: `->$$`. |
| `df->write_csv(const char *path, CrCsvOpts opts)` | **Terminal sink:** Executes the plan, writes CSV, frees temporary `CrDf*` wrappers, returns `CrStatus`. |
| `df->write_parquet(const char *path, CrParquetWriteOpts opts)` | **Terminal sink:** Executes the plan, writes Parquet, frees temporary `CrDf*` wrappers, returns `CrStatus`. |
| `df->write_sqlite(const char *db_path, const char *table_name, bool replace)` | **Terminal sink:** Executes the plan, writes to SQLite table, frees temporary `CrDf*` wrappers, returns `CrStatus`. |
| `df->write_postgres(const char *conninfo, const char *table_name, bool truncate_first)` | **Terminal sink:** Executes the plan, bulk-loads into PostgreSQL via `COPY BINARY`, frees temporary `CrDf*` wrappers, returns `CrStatus`. |
| `df->write_xlsx(const char *path, const char *sheet_name)` | **Terminal sink:** Executes the plan, writes Excel `.xlsx` sheet, frees temporary `CrDf*` wrappers, returns `CrStatus`. |
| `df->ok(void)` | Non-destructively returns `true` if no sticky error is set on the current receiver. |
| `df->err_code(void)` | Non-destructively returns the `CrStatus` error code on the current receiver. |
| `df->err_msg(void)` | Non-destructively returns the error message string on the current receiver. |

---

## 3. Macros & Operator Descriptors (`crunch.h`, `df.h`, `ops.h`)

### Chaining & Vararg Helpers

| Macro | Short Name | Expands / Purpose |
| :--- | :--- | :--- |
| `_Generic((obj), CrDf *: cr_df_bind(obj))` | `$(obj)` | Binds a saved `CrDf*` to resume chaining. |
| `collect()` | `$$` | Terminal collection operator (`df->$$` → `df->collect()`). |
| `CR_COLS(...)` | `cols(...)` | Passes `(count, (const char *[]){...})` to `select`, `group_by`, `distinct`, `drop_na`, `relocate`, `pivot_longer`. |
| `CR_ALL_COLS` | `all_cols` | `0u, NULL` (used with `distinct(all_cols)` and `drop_na(all_cols)`). |
| `CR_EXPRS(...)` | `exprs(...)` | Passes `(count, (CrExpr *[]){...})` to `mutate`, `transmute`, and `fill_na`. |
| `CR_KEYS(...)` | `keys(...)` | Passes `(count, (CrSortKey[]){...})` to `arrange`. |
| `CR_AGGS(...)` | `aggs(...)` | Passes `(count, (CrAgg[]){...})` to `summarise`. |
| `CR_RENAMES(...)` | `renames(...)` | Passes `(count, (CrRenamePair[]){...})` to `rename`. |
| `CR_ON(...)` | `on(...)` | Passes `(count, keys, keys)` for equal-name join keys. |
| `CR_ON_PAIR(l, r)` | `on_pair(l, r)` | Passes `1u, {l}, {r}` for differently named single join keys. |
| `CR_DF_SCOPED` | — | Attribute macro calling `cr_df_cleanup_ptr` on scope exit. |

### Sort Keys (`CrSortKey`)

| Function | Short Name | Description |
| :--- | :--- | :--- |
| `CrSortKey cr_asc(const char *col_name)` | `asc(c)` | Ascending sort key (`na_last = true`). |
| `CrSortKey cr_desc(const char *col_name)` | `desc(c)` | Descending sort key (`na_last = true`). |

### Aggregate Descriptors (`CrAgg` / `CrAggKind`)

`CrAggKind` values: `CR_AGG_COUNT`, `CR_AGG_SUM`, `CR_AGG_MEAN`, `CR_AGG_MIN`, `CR_AGG_MAX`, `CR_AGG_VAR`, `CR_AGG_SD`, `CR_AGG_N_DISTINCT`, `CR_AGG_MEDIAN`, `CR_AGG_QUANTILE`.

| Function | Short Name | Output Type | Description |
| :--- | :--- | :--- | :--- |
| `CrAgg cr_agg_count(const char *out_name)` | `agg_count(out)` | `i64` | Total row count per group. |
| `CrAgg cr_agg_sum(const char *col, const char *out_name)` | `agg_sum(c, out)` | `i64` or `f64` | Sum of non-null values. |
| `CrAgg cr_agg_mean(const char *col, const char *out_name)` | `agg_mean(c, out)` | `f64` | Arithmetic mean. |
| `CrAgg cr_agg_min(const char *col, const char *out_name)` | `agg_min(c, out)` | `i64` or `f64` | Minimum non-null value. |
| `CrAgg cr_agg_max(const char *col, const char *out_name)` | `agg_max(c, out)` | `i64` or `f64` | Maximum non-null value. |
| `CrAgg cr_agg_var(const char *col, const char *out_name)` | `agg_var(c, out)` | `f64` | Sample variance (`n - 1` denominator). |
| `CrAgg cr_agg_sd(const char *col, const char *out_name)` | `agg_sd(c, out)` | `f64` | Sample standard deviation. |
| `CrAgg cr_agg_n_distinct(const char *col, const char *out_name)` | `agg_n_distinct(c, out)` | `i64` | Distinct non-null value count. |
| `CrAgg cr_agg_median(const char *col, const char *out_name)` | `agg_median(c, out)` | `f64` | Exact median (50th percentile). |
| `CrAgg cr_agg_quantile(const char *col, double prob, const char *out_name)` | `agg_quantile(c, p, out)` | `f64` | Linearly interpolated quantile at `prob` in `[0, 1]`. |

### Column Selectors, Rename, Relocate & Pivot Options

| Symbol | Description |
| :--- | :--- |
| `CrRenamePair cr_rename_pair(const char *old_name, const char *new_name)` | Creates a rename pair for `rename()`. |
| `CrRelocateOpts cr_front(void)` | Moves selected columns to the front in `relocate()`. |
| `CrRelocateOpts cr_before(const char *col)` | Moves selected columns immediately before `col`. |
| `CrRelocateOpts cr_after(const char *col)` | Moves selected columns immediately after `col`. |
| `CrColSelector cr_starts_with(const char *prefix)` | Matches column names starting with `prefix` for `select_match()`. |
| `CrColSelector cr_ends_with(const char *suffix)` | Matches column names ending with `suffix` for `select_match()`. |
| `CrColSelector cr_contains(const char *substr)` | Matches column names containing `substr` for `select_match()`. |
| `cr_pivot_wider_opts(...)` | Compound-literal builder for `CrPivotWiderOpts` (`has_fill`, `fill_f64`, `fill_i64`, `fill_str`, `has_values_fn`, `values_fn`). |

### Internal Execution Kernels (`ops.h`)

| Signature | Description |
| :--- | :--- |
| `CrTable *cr_exec_arrange(const CrTable *in_tbl, size_t n_keys, const CrSortKey *keys, CrError *err)` | Direct parallel sort execution kernel. |
| `CrTable *cr_exec_distinct(const CrTable *in_tbl, size_t n_cols, char *const *cols, CrError *err)` | Direct parallel distinct execution kernel. |
| `CrTable *cr_exec_summarise(const CrTable *in_tbl, size_t n_group_cols, char *const *group_cols, size_t n_aggs, const CrAgg *aggs, CrError *err)` | Direct parallel summarise execution kernel. |
| `CrTable *cr_exec_pivot_longer(const CrTable *in_tbl, size_t n_cols, char *const *cols, const char *names_to, const char *values_to, CrError *err)` | Direct parallel `pivot_longer` kernel. |
| `CrTable *cr_exec_pivot_wider(const CrTable *in_tbl, const char *names_from, const char *values_from, const CrPivotWiderOpts *opts, CrError *err)` | Direct `pivot_wider` kernel. |
| `CrTable *cr_exec_join(const CrTable *left, const CrTable *right, CrJoinKind kind, size_t n_keys, char *const *left_keys, char *const *right_keys, CrError *err)` | Direct 64-way partitioned hash join kernel (`CrJoinKind`: `CR_JOIN_INNER`, `CR_JOIN_LEFT`, `CR_JOIN_RIGHT`, `CR_JOIN_FULL`, `CR_JOIN_SEMI`, `CR_JOIN_ANTI`). |
| `CrStatus cr_exec_window_eval(const CrTable *tbl, size_t n_group_cols, char *const *group_cols, const CrExpr *expr, CrColumn *out_col, CrError *err)` | Evaluates a window-bearing expression per group into `out_col`. |

---

## 4. Expression AST & Evaluator (`expr.h`)

Expression constructors return unowned `refs = 0` nodes that are automatically adopted and freed by parent expressions or `CrDf` plan nodes.

### Leaf & Alias Constructors

| Function | Short Name | Description |
| :--- | :--- | :--- |
| `CrExpr *cr_col(const char *name)` | `col(name)` | Column reference. |
| `CrExpr *cr_lit_i64(int64_t v)` | `lit_i64(v)` | 64-bit integer literal. |
| `CrExpr *cr_lit_f64(double v)` | `lit_f64(v)` | 64-bit floating-point literal. |
| `CrExpr *cr_lit_bool(bool v)` | `lit_bool(v)` | Boolean literal. |
| `CrExpr *cr_lit_str(const char *s)` | `lit_str(s)` | UTF-8 string literal. |
| `CrExpr *cr_as(const char *alias, CrExpr *expr)` | `as(alias, expr)` | Names an expression output column for `mutate()` / `transmute()`. |

### Arithmetic, Comparison & Logical Operators

| Signature | Description |
| :--- | :--- |
| `CrExpr *cr_add(CrExpr *lhs, CrExpr *rhs)` | Addition (`lhs + rhs`). |
| `CrExpr *cr_sub(CrExpr *lhs, CrExpr *rhs)` | Subtraction (`lhs - rhs`). |
| `CrExpr *cr_mul(CrExpr *lhs, CrExpr *rhs)` | Multiplication (`lhs * rhs`). |
| `CrExpr *cr_div(CrExpr *lhs, CrExpr *rhs)` | Division (`lhs / rhs`, always `f64`). |
| `CrExpr *cr_eq(CrExpr *lhs, CrExpr *rhs)` | Equality (`lhs == rhs`). |
| `CrExpr *cr_ne(CrExpr *lhs, CrExpr *rhs)` | Inequality (`lhs != rhs`). |
| `CrExpr *cr_lt(CrExpr *lhs, CrExpr *rhs)` | Less than (`lhs < rhs`). |
| `CrExpr *cr_le(CrExpr *lhs, CrExpr *rhs)` | Less than or equal (`lhs <= rhs`). |
| `CrExpr *cr_gt(CrExpr *lhs, CrExpr *rhs)` | Greater than (`lhs > rhs`). |
| `CrExpr *cr_ge(CrExpr *lhs, CrExpr *rhs)` | Greater than or equal (`lhs >= rhs`). |
| `CrExpr *cr_and(CrExpr *lhs, CrExpr *rhs)` | Logical AND (`lhs && rhs`). |
| `CrExpr *cr_or(CrExpr *lhs, CrExpr *rhs)` | Logical OR (`lhs \|\| rhs`). |
| `CrExpr *cr_not(CrExpr *expr)` | Logical NOT (`!expr`). |

### NA / Null Handling Expressions

| Function | Short Name | Description |
| :--- | :--- | :--- |
| `CrExpr *cr_is_na(CrExpr *expr)` | `is_na(expr)` | Evaluates to valid `CR_TYPE_BOOL` (`true` if `expr` is `NA`, `false` otherwise; does not propagate null validity, so `cr_not(is_na(col("x")))` keeps non-`NA` rows). |
| `CrExpr *cr_coalesce(CrExpr *lhs, CrExpr *rhs)` | `coalesce(a, b)` | Returns `lhs` when valid (non-`NA`), otherwise evaluates `rhs` (`f64`, `i64`, `i32`, `bool`, `str`, `dict`, `date32`, `timestamp_us`). |

### Grouped Window Expressions

| Function | Short Name | Description |
| :--- | :--- | :--- |
| `CrExpr *cr_win_row_number(void)` | `win_row_number()` | 1-based row index within each group (`i64`). |
| `CrExpr *cr_win_count(void)` | `win_count()` | Group size broadcast to each row (`i64`). |
| `CrExpr *cr_win_sum(CrExpr *expr)` | `win_sum(e)` | Group sum broadcast to each row. |
| `CrExpr *cr_win_mean(CrExpr *expr)` | `win_mean(e)` | Group mean (`f64`) broadcast to each row. |
| `CrExpr *cr_win_min(CrExpr *expr)` | `win_min(e)` | Group minimum broadcast to each row. |
| `CrExpr *cr_win_max(CrExpr *expr)` | `win_max(e)` | Group maximum broadcast to each row. |
| `CrExpr *cr_win_lag(CrExpr *expr, int64_t offset, CrExpr *default_expr)` | `win_lag(e, off, def)` | Value `offset` rows earlier in the group (`default_expr` or `NA` if out of bounds; `default_expr` may be `NULL`). |
| `CrExpr *cr_win_lead(CrExpr *expr, int64_t offset, CrExpr *default_expr)` | `win_lead(e, off, def)` | Value `offset` rows ahead in the group (`default_expr` or `NA` if out of bounds; `default_expr` may be `NULL`). |

### Expression Lifecycle, Inspection & Evaluation

| Signature | Description |
| :--- | :--- |
| `CrExpr *cr_expr_retain(CrExpr *e)` | Increments refcount so `e` can be shared across multiple expressions/chains. |
| `void cr_expr_release(CrExpr *e)` | Decrements refcount and recursively frees when `refs` reaches `0`. |
| `bool cr_expr_has_window(const CrExpr *expr)` | Returns `true` if `expr` contains any window node. |
| `CrExpr *cr_expr_fold_constants(CrExpr *expr)` | Returns a new constant-folded expression AST. |
| `CrStatus cr_expr_infer_type(const CrExpr *expr, const CrTable *tbl, CrDType *out_type, CrError *err)` | Infers output `CrDType` against `tbl`. |
| `CrStatus cr_expr_eval_filter_sel(const CrExpr *expr, const CrTable *tbl, const uint32_t *in_sel, size_t start, size_t end, uint32_t *out_sel, size_t *out_count, CrError *err)` | Evaluates boolean predicate over `[start, end)` (indexed by `in_sel` if non-`NULL`). |
| `CrStatus cr_expr_eval_filter_range(const CrExpr *expr, const CrTable *tbl, size_t start, size_t end, uint32_t *out_sel, size_t *out_count, CrError *err)` | Convenience wrapper for `cr_expr_eval_filter_sel` with `in_sel == NULL`. |
| `CrStatus cr_expr_eval_into(const CrExpr *expr, const CrTable *tbl, const uint32_t *sel, size_t start, size_t end, CrColumn *dst, size_t dst_offset, CrError *err)` | Evaluates value expression into `dst[dst_offset..]`. |

---

## 5. I/O Connectors & Options (`io.h`)

### Thread-Local Last Error

| Signature | Description |
| :--- | :--- |
| `const CrError *cr_last_error(void)` | Returns the calling thread's last I/O or sink error. |
| `void cr_set_last_error(CrStatus code, const char *fmt, ...)` | Sets the calling thread's last I/O error. |

### CSV

`CrCsvOpts` fields (zero-initialized defaults via `cr_csv_opts(...)`):
`sep` (`','`), `quote` (`'"'`), `escape` (`'"'`), `no_header` (`false`), `no_quote` (`false`), `skip_rows` (`0`), `na_string` (`"NA"`), `sample_rows` (`1024`), `n_schema_cols`, `schema_names`, `schema_types`.

| Signature | Description |
| :--- | :--- |
| `CrTable *cr_io_read_csv(const char *path, CrCsvOpts opts, CrError *err)` | Reads a CSV file using `mmap`, AVX2 newline/quote scanning, and parallel chunk parsing. |
| `CrStatus cr_io_write_csv(const CrTable *tbl, const char *path, CrCsvOpts opts, CrError *err)` | Writes `tbl` to CSV. |

### Parquet

- `CrParquetCompression`: `CR_PARQUET_ZSTD` (0), `CR_PARQUET_UNCOMPRESSED` (1), `CR_PARQUET_GZIP` (2).
- `CrParquetReadOpts` (`cr_parquet_read_opts(...)`): `no_mmap`, `n_proj_cols`, `proj_cols`, `pushdown_pred`.
- `CrParquetWriteOpts` (`cr_parquet_write_opts(...)`): `compression`, `row_group_size` (0 → `65536`).

| Signature | Description |
| :--- | :--- |
| `CrTable *cr_io_read_parquet(const char *path, CrParquetReadOpts opts, CrError *err)` | Reads Parquet in parallel across projected columns with `mmap` and row-group min/max pruning. |
| `CrStatus cr_io_write_parquet(const CrTable *tbl, const char *path, CrParquetWriteOpts opts, CrError *err)` | Writes `tbl` to Parquet with parallel column chunk encoding and min/max statistics. |

### SQLite

| Signature | Description |
| :--- | :--- |
| `CrTable *cr_io_read_sqlite(const char *db_path, const char *query_or_table, CrError *err)` | Reads a table or SQL query (`SELECT`/`WITH`/`PRAGMA`) from SQLite. |
| `CrStatus cr_io_write_sqlite(const CrTable *tbl, const char *db_path, const char *table_name, bool replace, CrError *err)` | Creates/appends `table_name` in SQLite using WAL mode and a single transactional prepared `INSERT`. |

### PostgreSQL

| Signature | Description |
| :--- | :--- |
| `CrStatus cr_pg_copy_bin_encode(const CrTable *tbl, uint8_t **out_buf, size_t *out_len, CrError *err)` | Encodes `tbl` into PostgreSQL `PGCOPY` binary format (`free(*out_buf)` when done). |
| `CrTable *cr_pg_copy_bin_decode(const uint8_t *buf, size_t len, size_t n_cols, const char *const *col_names, const CrDType *col_types, CrError *err)` | Decodes a `PGCOPY` binary buffer into a `CrTable*`. |
| `CrTable *cr_io_read_postgres(const char *conninfo, const char *query_or_table, CrError *err)` | Executes `COPY (...) TO STDOUT (FORMAT BINARY)` via `libpq` (when compiled with `CR_HAVE_LIBPQ`). |
| `CrStatus cr_io_write_postgres(const CrTable *tbl, const char *conninfo, const char *table_name, bool truncate_first, CrError *err)` | Streams `COPY table FROM STDIN (FORMAT BINARY)` via `libpq` (when compiled with `CR_HAVE_LIBPQ`). |

### Excel (`.xlsx`)

| Signature | Description |
| :--- | :--- |
| `CrTable *cr_io_read_xlsx(const char *path, const char *sheet_name, bool no_header, CrError *err)` | Streams `.xlsx` XML for `sheet_name` (or first sheet if `NULL`) into a `CrTable*`. |
| `CrStatus cr_io_write_xlsx(const CrTable *tbl, const char *path, const char *sheet_name, CrError *err)` | Writes `tbl` to `.xlsx` under `sheet_name` (defaults to `"Sheet1"` if `NULL`). |

---

## 6. Columnar Tables & Columns (`column.h`)

### Types & Constants

- `CR_MORSEL_SIZE` (`65536u`), `CR_STR_INLINE_MAX` (`12u`)
- `CrDType`: `CR_TYPE_I32`, `CR_TYPE_I64`, `CR_TYPE_F64`, `CR_TYPE_BOOL`, `CR_TYPE_STR`, `CR_TYPE_DATE32`, `CR_TYPE_TIMESTAMP_US`, `CR_TYPE_DICT`
- `CrStringView`: 16-byte string view (`len`, 4-byte `prefix`, inline 8-byte tail or heap `ptr`).
- `CrColumnStorage`: refcounted backing buffer (`data`, `validity`, `str_arena`, `dict_values`).
- `CrColumn`: named column referencing a `CrColumnStorage`.
- `CrSelectionVector`: `{ uint32_t *indices; size_t len; }`.
- `CrTable`: refcounted collection of `CrColumn`s (`n_cols`, `n_rows`, `cols`).

### Data Type & StringView Helpers

| Signature | Description |
| :--- | :--- |
| `const char *cr_dtype_name(CrDType t)` | Human-readable type name (`"i64"`, `"f64"`, `"str"`, `"dict"`, etc.). |
| `size_t cr_dtype_size(CrDType t)` | Element byte size (`sizeof(CrStringView)` for `CR_TYPE_STR`, `4` for `CR_TYPE_DICT`). |
| `const char *cr_sv_ptr(const CrStringView *sv)` | Inline helper returning a pointer to `sv`'s bytes (not guaranteed NUL-terminated for inline strings; use `sv->len`). |

### Column Functions

| Signature | Description |
| :--- | :--- |
| `CrStatus cr_column_init(CrColumn *col, const char *name, CrDType dtype, size_t capacity)` | Allocates 64-byte aligned storage for a new column. |
| `CrStatus cr_column_share(CrColumn *dst, const CrColumn *src, const char *new_name)` | Zero-copy shares `src`'s `CrColumnStorage` under `new_name` (or `src->name` if `NULL`). |
| `void cr_column_destroy(CrColumn *col)` | Frees `col->name` and releases `col->storage`. |
| `CrStatus cr_column_ensure_validity(CrColumn *col)` | Lazily allocates the 1-bit-per-row validity bitmap initialized to all valid (`0xFF`). |
| `bool cr_column_is_valid(const CrColumn *col, size_t row)` | Returns `true` if `row` is non-null. |
| `void cr_column_set_null(CrColumn *col, size_t row, bool is_null)` | Marks `row` as null (`is_null = true`) or valid (`false`). |
| `CrStringView cr_column_get_sv(const CrColumn *col, size_t row)` | Returns `CrStringView` for either `CR_TYPE_STR` or `CR_TYPE_DICT`. |
| `CrStatus cr_column_take(const CrColumn *src, const uint32_t *sel, size_t n_rows, CrColumn *dst)` | Gathers `n_rows` via `sel` (or shares zero-copy if `sel == NULL && n_rows == src->len`). |
| `CrStatus cr_column_to_dict(const CrColumn *src, CrColumn *dst)` | Dictionary-encodes a `CR_TYPE_STR` column into `CR_TYPE_DICT`. |

### Table Functions

| Signature | Description |
| :--- | :--- |
| `CrTable *cr_table_create(size_t initial_col_cap)` | Allocates a new `CrTable*` with `refs = 1`. |
| `CrTable *cr_table_retain(CrTable *tbl)` | Increments `tbl->refs` atomically and returns `tbl`. |
| `void cr_table_release(CrTable *tbl)` | Decrements `tbl->refs` and destroys all columns when `0`. |
| `ptrdiff_t cr_table_find_col(const CrTable *tbl, const char *name)` | Returns column index or `-1` if not found. |
| `CrStatus cr_table_add_i32(CrTable *tbl, const char *name, const int32_t *vals, size_t n_rows)` | Appends a new `i32` column copied from `vals`. |
| `CrStatus cr_table_add_i64(CrTable *tbl, const char *name, const int64_t *vals, size_t n_rows)` | Appends a new `i64` column copied from `vals`. |
| `CrStatus cr_table_add_f64(CrTable *tbl, const char *name, const double *vals, size_t n_rows)` | Appends a new `f64` column copied from `vals`. |
| `CrStatus cr_table_add_bool(CrTable *tbl, const char *name, const uint8_t *vals, size_t n_rows)` | Appends a new `bool` column copied from `vals`. |
| `CrStatus cr_table_add_str(CrTable *tbl, const char *name, const char *const *vals, size_t n_rows)` | Appends a new `CR_TYPE_STR` column (`NULL` entries become `NA`). |
| `CrStatus cr_table_add_dict(CrTable *tbl, const char *name, const char *const *vals, size_t n_rows)` | Appends a new dictionary-encoded `CR_TYPE_DICT` column (`NULL` entries become `NA`). |
| `CrStatus cr_table_add_column_move(CrTable *tbl, CrColumn *col)` | Moves an initialized `CrColumn` into `tbl` (zeros `*col`). |
| `CrTable *cr_table_shallow_clone(const CrTable *tbl)` | Clones `tbl` metadata while sharing every column's storage zero-copy. |
| `void cr_table_print(const CrTable *tbl, size_t max_rows)` | Pretty-prints up to `max_rows` rows to `stdout`. |

---

## 7. Core Utilities, Allocator & Errors (`core.h`)

### Status & Error Handling

- `CrStatus`: `CR_OK` (0), `CR_ERR_OOM` (1), `CR_ERR_INVALID_ARG` (2), `CR_ERR_NOT_FOUND` (3), `CR_ERR_TYPE_MISMATCH` (4), `CR_ERR_IO` (5), `CR_ERR_INTERNAL` (6).
- `CrError`: `{ CrStatus code; char message[256]; }`.

| Signature | Description |
| :--- | :--- |
| `void cr_error_clear(CrError *err)` | Resets `err` to `CR_OK`. |
| `void cr_error_set(CrError *err, CrStatus code, const char *fmt, ...)` | Formats an error message into `err`. |

### CPU Features & Aligned Allocator

| Signature | Description |
| :--- | :--- |
| `CrCpuFeatures cr_cpu_features(void)` | Detects CPU SIMD support (`sse42`, `avx2`, `fma`, `avx512f`, `neon`). |
| `void *cr_aligned_alloc(size_t alignment, size_t size)` | Allocates `size` bytes aligned to `alignment` (rounds size up to a multiple of `alignment` per ISO C11). |
| `void *cr_aligned_calloc(size_t alignment, size_t count, size_t elem_size)` | Zero-initialized aligned allocation with overflow check. |
| `void cr_aligned_free(void *ptr)` | Frees memory allocated by `cr_aligned_alloc` / `cr_aligned_calloc`. |

### Arena Allocator (`CrArena`)

| Signature | Description |
| :--- | :--- |
| `void cr_arena_init(CrArena *arena, size_t default_block_size)` | Initializes bump-pointer arena (0 → `4096`). |
| `void *cr_arena_alloc(CrArena *arena, size_t size, size_t align)` | Allocates `size` bytes aligned to `align` inside arena slabs. |
| `char *cr_arena_strdup(CrArena *arena, const char *str, size_t len)` | Copies `len` bytes + NUL terminator into `arena`. |
| `void cr_arena_reset(CrArena *arena)` | Resets arena cursor while keeping the latest slab for reuse. |
| `void cr_arena_destroy(CrArena *arena)` | Frees all slabs owned by `arena`. |

---

## 8. Chaining Runtime (`chain.h`)

Low-level primitives implementing `google/iso-c-chaining` semantics (`CR_CHAIN_MAGIC = 0x43524348u`).

| Signature | Description |
| :--- | :--- |
| `void cr_chain_init(CrChainHeader *hdr, uint32_t type_id, void (*destroy)(CrChainHeader *self))` | Initializes `hdr` with `refs = 0` and pushes it onto the thread-local stack for `type_id`. |
| `void *cr_chain_bind(void *obj, uint32_t type_id)` | Pushes or moves `obj` to the top of the calling thread's self stack. |
| `void *cr_chain_self(uint32_t type_id)` | Returns the top element of the calling thread's self stack. |
| `void *cr_chain_pop(uint32_t type_id)` | Pops and returns the top element of the calling thread's self stack. |
| `void cr_chain_unlink(void *obj)` | Unlinks `obj` from the calling thread's self stack if present. |
| `void cr_chain_consume_temp(void *obj)` | Destroys `obj` if `refs == 0`. |
| `void *cr_chain_retain(void *obj)` | Increments `refs` and pushes `obj` to top of stack (`->save()`). |
| `void cr_chain_release(void *obj)` | Decrements `refs` and destroys `obj` when `refs == 0`. |

---

## 9. Thread Pool (`thread_pool.h`)

| Signature | Description |
| :--- | :--- |
| `CrThreadPool *cr_pool_create(size_t n_threads)` | Creates a persistent `pthread` pool (`0` auto-detects CPU cores). |
| `void cr_pool_destroy(CrThreadPool *pool)` | Joins workers and destroys `pool`. |
| `CrThreadPool *cr_pool_global(void)` | Returns the lazily initialized process-wide thread pool. |
| `size_t cr_pool_num_threads(const CrThreadPool *pool)` | Returns total worker count (including the calling thread). |
| `void cr_pool_parallel_for(CrThreadPool *pool, size_t n_items, size_t grain, CrParallelRangeFn fn, void *ctx)` | Executes `fn(start, end, worker_id, ctx)` across `[0, n_items)` using dynamic work-stealing morsels of size ≥ `grain`. |
