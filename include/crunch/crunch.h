#ifndef CRUNCH_H
#define CRUNCH_H

#include "crunch/chain.h"
#include "crunch/column.h"
#include "crunch/core.h"
#include "crunch/df.h"
#include "crunch/expr.h"
#include "crunch/io.h"
#include "crunch/ops.h"
#include "crunch/thread_pool.h"

/*
 * Optional short-name ergonomics matching dplyr + iso-c-chaining.
 * Define CR_NO_SHORT_NAMES before including crunch.h for strict ISO C
 * without '$' identifiers.
 */
#ifndef CR_NO_SHORT_NAMES
#define $(obj) _Generic((obj), CrDf *: cr_df_bind(obj))
#define $$ collect()

#define col(name) cr_col(name)
#define lit_i64(v) cr_lit_i64(v)
#define lit_f64(v) cr_lit_f64(v)
#define lit_bool(v) cr_lit_bool(v)
#define lit_str(v) cr_lit_str(v)
#define as(alias, expr) cr_as(alias, expr)
#define is_na(expr) cr_is_na(expr)
#define coalesce(a, b) cr_coalesce(a, b)

#define cols(...) CR_COLS(__VA_ARGS__)
#define all_cols CR_ALL_COLS
#define exprs(...) CR_EXPRS(__VA_ARGS__)
#define keys(...) CR_KEYS(__VA_ARGS__)
#define aggs(...) CR_AGGS(__VA_ARGS__)
#define renames(...) CR_RENAMES(__VA_ARGS__)
#define on(...) CR_ON(__VA_ARGS__)
#define on_pair(l, r) CR_ON_PAIR(l, r)

#define win_row_number() cr_win_row_number()
#define win_count() cr_win_count()
#define win_sum(e) cr_win_sum(e)
#define win_mean(e) cr_win_mean(e)
#define win_min(e) cr_win_min(e)
#define win_max(e) cr_win_max(e)
#define win_lag(e, off, def) cr_win_lag(e, off, def)
#define win_lead(e, off, def) cr_win_lead(e, off, def)

#define asc(c) cr_asc(c)
#define desc(c) cr_desc(c)
#define agg_count(out) cr_agg_count(out)
#define agg_sum(c, out) cr_agg_sum(c, out)
#define agg_mean(c, out) cr_agg_mean(c, out)
#define agg_min(c, out) cr_agg_min(c, out)
#define agg_max(c, out) cr_agg_max(c, out)
#define agg_var(c, out) cr_agg_var(c, out)
#define agg_sd(c, out) cr_agg_sd(c, out)
#define agg_n_distinct(c, out) cr_agg_n_distinct(c, out)
#define agg_median(c, out) cr_agg_median(c, out)
#define agg_quantile(c, p, out) cr_agg_quantile(c, p, out)
#endif

#endif /* CRUNCH_H */
