#define _POSIX_C_SOURCE 200809L
#include "plan_internal.h"
#include "crunch/thread_pool.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

char *cr_dup_cstr(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s);
    char *p = (char *)malloc(n + 1u);
    if (!p) return NULL;
    memcpy(p, s, n + 1u);
    return p;
}

CrPlanNode *cr_plan_create(CrPlanKind kind, CrPlanNode *input) {
    CrPlanNode *p = (CrPlanNode *)calloc(1, sizeof(CrPlanNode));
    if (!p) return NULL;
    atomic_init(&p->refs, 1);
    p->kind = kind;
    if (input) {
        p->input = cr_plan_retain(input);
    }
    return p;
}

CrPlanNode *cr_plan_retain(CrPlanNode *p) {
    if (!p) return NULL;
    atomic_fetch_add_explicit(&p->refs, 1, memory_order_relaxed);
    return p;
}

void cr_plan_release(CrPlanNode *p) {
    if (!p) return;
    if (atomic_fetch_sub_explicit(&p->refs, 1, memory_order_acq_rel) == 1) {
        if (p->input) cr_plan_release(p->input);
        if (p->right) cr_plan_release(p->right);
        if (p->source_table) cr_table_release(p->source_table);
        if (p->predicate) cr_expr_release(p->predicate);
        for (size_t i = 0; i < p->n_cols; i++) free(p->col_names[i]);
        free(p->col_names);
        free(p->sel_pattern);
        for (size_t i = 0; i < p->n_renames; i++) {
            free(p->old_names[i]);
            free(p->new_names[i]);
        }
        free(p->old_names);
        free(p->new_names);
        free(p->reloc_anchor);
        for (size_t i = 0; i < p->n_exprs; i++) cr_expr_release(p->exprs[i]);
        free(p->exprs);
        for (size_t i = 0; i < p->n_mutate_keep; i++) {
            if (p->mutate_keep_cols) free(p->mutate_keep_cols[i]);
        }
        free(p->mutate_keep_cols);
        for (size_t i = 0; i < p->n_keys; i++) free(p->sort_key_names[i]);
        free(p->sort_key_names);
        free(p->sort_keys);
        for (size_t i = 0; i < p->n_aggs; i++) {
            free(p->agg_col_names[i]);
            free(p->agg_out_names[i]);
        }
        free(p->agg_col_names);
        free(p->agg_out_names);
        free(p->aggs);
        free(p->names_to);
        free(p->values_to);
        free(p->names_from);
        free(p->values_from);
        free(p->wider_fill_str);
        free(p->io_path);
        free(p->io_sub);
        free(p->csv_na);
        for (size_t i = 0; i < p->csv_opts.n_schema_cols; i++) {
            if (p->csv_schema_names) free(p->csv_schema_names[i]);
        }
        free(p->csv_schema_names);
        free(p->csv_schema_types);
        for (size_t i = 0; i < p->pq_read_opts.n_proj_cols; i++) {
            if (p->pq_proj_names) free(p->pq_proj_names[i]);
        }
        free(p->pq_proj_names);
        if (p->pq_pushdown_pred) cr_expr_release(p->pq_pushdown_pred);
        for (size_t i = 0; i < p->n_join_keys; i++) {
            if (p->join_left_keys) free(p->join_left_keys[i]);
            if (p->join_right_keys) free(p->join_right_keys[i]);
        }
        free(p->join_left_keys);
        free(p->join_right_keys);
        free(p);
    }
}

static void df_destroy(CrChainHeader *hdr) {
    CrDf *df = (CrDf *)hdr;
    if (df->plan) {
        cr_plan_release(df->plan);
        df->plan = NULL;
    }
    free(df);
}

static CrDf *df_self(void) {
    return (CrDf *)cr_chain_self(CR_CHAIN_TYPE_DF);
}

static CrDf *df_filter(CrExpr *predicate);
static CrDf *df_drop_na(size_t n_cols, const char *const *cols);
static CrDf *df_fill_na(size_t n_exprs, CrExpr *const *exprs);
static CrDf *df_select(size_t n_cols, const char *const *cols);
static CrDf *df_select_match(CrColSelector pred);
static CrDf *df_rename(size_t n_pairs, const CrRenamePair *pairs);
static CrDf *df_relocate(size_t n_cols, const char *const *cols,
                         CrRelocateOpts opts);
static CrDf *df_mutate(size_t n_exprs, CrExpr *const *exprs);
static CrDf *df_transmute(size_t n_exprs, CrExpr *const *exprs);
static CrDf *df_distinct(size_t n_cols, const char *const *cols);
static CrDf *df_slice(size_t offset, size_t count);
static CrDf *df_head(size_t count);
static CrDf *df_tail(size_t count);
static CrDf *df_arrange(size_t n_keys, const CrSortKey *keys);
static CrDf *df_group_by(size_t n_cols, const char *const *cols);
static CrDf *df_ungroup(void);
static CrDf *df_summarise(size_t n_aggs, const CrAgg *aggs);
static CrDf *df_pivot_longer(size_t n_cols, const char *const *cols,
                             const char *names_to, const char *values_to);
static CrDf *df_pivot_wider(const char *names_from, const char *values_from,
                            CrPivotWiderOpts opts);
static CrDf *df_inner_join(CrDf *right, size_t n_keys,
                           const char *const *lk, const char *const *rk);
static CrDf *df_left_join(CrDf *right, size_t n_keys,
                          const char *const *lk, const char *const *rk);
static CrDf *df_right_join(CrDf *right, size_t n_keys,
                           const char *const *lk, const char *const *rk);
static CrDf *df_full_join(CrDf *right, size_t n_keys,
                          const char *const *lk, const char *const *rk);
static CrDf *df_semi_join(CrDf *right, size_t n_keys,
                          const char *const *lk, const char *const *rk);
static CrDf *df_anti_join(CrDf *right, size_t n_keys,
                          const char *const *lk, const char *const *rk);
static CrDf *df_save(void);
static CrDf *df_bind_method(void);
static CrTable *df_collect(void);
static CrStatus df_write_csv(const char *path, CrCsvOpts opts);
static CrStatus df_write_parquet(const char *path, CrParquetWriteOpts opts);
static CrStatus df_write_sqlite(const char *db_path, const char *table_name,
                                bool replace);
static CrStatus df_write_postgres(const char *conninfo, const char *table_name,
                                  bool truncate_first);
static CrStatus df_write_xlsx(const char *path, const char *sheet_name);
static bool df_ok(void);
static CrStatus df_err_code(void);
static const char *df_err_msg(void);

static CrDf *df_alloc(CrPlanNode *plan, const CrError *err) {
    CrDf *df = (CrDf *)calloc(1, sizeof(CrDf));
    if (!df) return NULL;

    df->filter = df_filter;
    df->drop_na = df_drop_na;
    df->fill_na = df_fill_na;
    df->select = df_select;
    df->select_match = df_select_match;
    df->rename = df_rename;
    df->relocate = df_relocate;
    df->mutate = df_mutate;
    df->transmute = df_transmute;
    df->distinct = df_distinct;
    df->slice = df_slice;
    df->head = df_head;
    df->tail = df_tail;
    df->arrange = df_arrange;
    df->group_by = df_group_by;
    df->ungroup = df_ungroup;
    df->summarise = df_summarise;
    df->pivot_longer = df_pivot_longer;
    df->pivot_wider = df_pivot_wider;
    df->inner_join = df_inner_join;
    df->left_join = df_left_join;
    df->right_join = df_right_join;
    df->full_join = df_full_join;
    df->semi_join = df_semi_join;
    df->anti_join = df_anti_join;
    df->save = df_save;
    df->bind = df_bind_method;
    df->collect = df_collect;
    df->write_csv = df_write_csv;
    df->write_parquet = df_write_parquet;
    df->write_sqlite = df_write_sqlite;
    df->write_postgres = df_write_postgres;
    df->write_xlsx = df_write_xlsx;
    df->ok = df_ok;
    df->err_code = df_err_code;
    df->err_msg = df_err_msg;

    df->plan = plan;
    if (err) {
        df->err = *err;
    } else {
        cr_error_clear(&df->err);
    }

    cr_chain_init(&df->chain, CR_CHAIN_TYPE_DF, df_destroy);
    return df;
}

static CrDf *df_propagate_error(CrDf *prev, CrStatus code, const char *msg) {
    CrError err = prev->err;
    if (err.code == CR_OK) {
        cr_error_set(&err, code, "%s", msg ? msg : "Unknown error");
    }
    cr_chain_pop(CR_CHAIN_TYPE_DF);
    cr_chain_consume_temp(prev);
    return df_alloc(NULL, &err);
}

static CrDf *df_finish_step(CrDf *prev, CrPlanNode *node) {
    cr_chain_pop(CR_CHAIN_TYPE_DF);
    cr_chain_consume_temp(prev);
    CrDf *next = df_alloc(node, NULL);
    if (!next) cr_plan_release(node);
    return next;
}

static bool copy_col_names(CrPlanNode *node, size_t n_cols,
                           const char *const *cols) {
    if (n_cols == 0) return true;
    node->n_cols = n_cols;
    node->col_names = (char **)calloc(n_cols, sizeof(char *));
    if (!node->col_names) return false;
    for (size_t i = 0; i < n_cols; i++) {
        node->col_names[i] = cr_dup_cstr(cols[i] ? cols[i] : "");
        if (!node->col_names[i]) return false;
    }
    return true;
}

static CrDf *df_filter(CrExpr *predicate) {
    CrDf *self = df_self();
    if (self->err.code != CR_OK) {
        if (predicate && atomic_load(&predicate->refs) == 0)
            cr_expr_release(predicate);
        return df_propagate_error(self, self->err.code, self->err.message);
    }
    if (!predicate) {
        return df_propagate_error(self, CR_ERR_INVALID_ARG,
                                    "filter() predicate cannot be NULL");
    }
    CrPlanNode *node = cr_plan_create(CR_PLAN_FILTER, self->plan);
    if (!node) {
        if (atomic_load(&predicate->refs) == 0) cr_expr_release(predicate);
        return df_propagate_error(self, CR_ERR_OOM, "Out of memory");
    }
    node->predicate = cr_expr_retain(predicate);
    return df_finish_step(self, node);
}

static CrDf *df_drop_na(size_t n_cols, const char *const *cols) {
    CrDf *self = df_self();
    if (self->err.code != CR_OK)
        return df_propagate_error(self, self->err.code, self->err.message);
    CrPlanNode *node = cr_plan_create(CR_PLAN_DROP_NA, self->plan);
    if (!node || !copy_col_names(node, n_cols, cols)) {
        cr_plan_release(node);
        return df_propagate_error(self, CR_ERR_OOM, "Out of memory");
    }
    return df_finish_step(self, node);
}

static CrDf *df_mutate_common(CrPlanKind kind, size_t n_exprs, CrExpr *const *exprs);

static CrDf *df_fill_na(size_t n_exprs, CrExpr *const *exprs) {
    return df_mutate_common(CR_PLAN_FILL_NA, n_exprs, exprs);
}

static CrDf *df_select(size_t n_cols, const char *const *cols) {
    CrDf *self = df_self();
    if (self->err.code != CR_OK)
        return df_propagate_error(self, self->err.code, self->err.message);
    if (n_cols == 0 || !cols) {
        return df_propagate_error(self, CR_ERR_INVALID_ARG,
                                    "select() requires at least one column");
    }
    CrPlanNode *node = cr_plan_create(CR_PLAN_SELECT, self->plan);
    if (!node || !copy_col_names(node, n_cols, cols)) {
        cr_plan_release(node);
        return df_propagate_error(self, CR_ERR_OOM, "Out of memory");
    }
    return df_finish_step(self, node);
}

static CrDf *df_select_match(CrColSelector pred) {
    CrDf *self = df_self();
    if (self->err.code != CR_OK)
        return df_propagate_error(self, self->err.code, self->err.message);
    if (!pred.pattern) {
        return df_propagate_error(self, CR_ERR_INVALID_ARG,
                                    "select_match() pattern cannot be NULL");
    }
    CrPlanNode *node = cr_plan_create(CR_PLAN_SELECT_MATCH, self->plan);
    if (!node) return df_propagate_error(self, CR_ERR_OOM, "Out of memory");
    node->sel_pred_kind = pred.kind;
    node->sel_pattern = cr_dup_cstr(pred.pattern);
    if (!node->sel_pattern) {
        cr_plan_release(node);
        return df_propagate_error(self, CR_ERR_OOM, "Out of memory");
    }
    return df_finish_step(self, node);
}

static CrDf *df_rename(size_t n_pairs, const CrRenamePair *pairs) {
    CrDf *self = df_self();
    if (self->err.code != CR_OK)
        return df_propagate_error(self, self->err.code, self->err.message);
    if (n_pairs == 0 || !pairs) {
        return df_propagate_error(self, CR_ERR_INVALID_ARG,
                                    "rename() requires at least one pair");
    }
    CrPlanNode *node = cr_plan_create(CR_PLAN_RENAME, self->plan);
    if (!node) return df_propagate_error(self, CR_ERR_OOM, "Out of memory");
    node->n_renames = n_pairs;
    node->old_names = (char **)calloc(n_pairs, sizeof(char *));
    node->new_names = (char **)calloc(n_pairs, sizeof(char *));
    if (!node->old_names || !node->new_names) {
        cr_plan_release(node);
        return df_propagate_error(self, CR_ERR_OOM, "Out of memory");
    }
    for (size_t i = 0; i < n_pairs; i++) {
        node->old_names[i] =
            cr_dup_cstr(pairs[i].old_name ? pairs[i].old_name : "");
        node->new_names[i] =
            cr_dup_cstr(pairs[i].new_name ? pairs[i].new_name : "");
        if (!node->old_names[i] || !node->new_names[i]) {
            cr_plan_release(node);
            return df_propagate_error(self, CR_ERR_OOM, "Out of memory");
        }
    }
    return df_finish_step(self, node);
}

static CrDf *df_relocate(size_t n_cols, const char *const *cols,
                         CrRelocateOpts opts) {
    CrDf *self = df_self();
    if (self->err.code != CR_OK)
        return df_propagate_error(self, self->err.code, self->err.message);
    if (n_cols == 0 || !cols) {
        return df_propagate_error(self, CR_ERR_INVALID_ARG,
                                    "relocate() requires at least one column");
    }
    CrPlanNode *node = cr_plan_create(CR_PLAN_RELOCATE, self->plan);
    if (!node || !copy_col_names(node, n_cols, cols)) {
        cr_plan_release(node);
        return df_propagate_error(self, CR_ERR_OOM, "Out of memory");
    }
    node->reloc_pos = opts.pos;
    if (opts.anchor_col) {
        node->reloc_anchor = cr_dup_cstr(opts.anchor_col);
        if (!node->reloc_anchor) {
            cr_plan_release(node);
            return df_propagate_error(self, CR_ERR_OOM, "Out of memory");
        }
    }
    return df_finish_step(self, node);
}

static CrDf *df_mutate_common(CrPlanKind kind, size_t n_exprs,
                              CrExpr *const *exprs) {
    CrDf *self = df_self();
    if (self->err.code != CR_OK) {
        for (size_t i = 0; i < n_exprs; i++) {
            if (exprs && exprs[i] && atomic_load(&exprs[i]->refs) == 0)
                cr_expr_release(exprs[i]);
        }
        return df_propagate_error(self, self->err.code, self->err.message);
    }
    if (n_exprs == 0 || !exprs) {
        return df_propagate_error(self, CR_ERR_INVALID_ARG,
                                    "mutate/transmute requires expressions");
    }
    CrPlanNode *node = cr_plan_create(kind, self->plan);
    if (!node) {
        for (size_t i = 0; i < n_exprs; i++) {
            if (exprs[i] && atomic_load(&exprs[i]->refs) == 0)
                cr_expr_release(exprs[i]);
        }
        return df_propagate_error(self, CR_ERR_OOM, "Out of memory");
    }
    node->n_exprs = n_exprs;
    node->exprs = (CrExpr **)calloc(n_exprs, sizeof(CrExpr *));
    if (!node->exprs) {
        cr_plan_release(node);
        return df_propagate_error(self, CR_ERR_OOM, "Out of memory");
    }
    for (size_t i = 0; i < n_exprs; i++) {
        if (!exprs[i] || exprs[i]->kind != CR_EXPR_ALIAS ||
            !exprs[i]->name || exprs[i]->name[0] == '\0') {
            for (size_t j = i; j < n_exprs; j++) {
                if (exprs[j] && atomic_load(&exprs[j]->refs) == 0)
                    cr_expr_release(exprs[j]);
            }
            cr_plan_release(node);
            return df_propagate_error(
                self, CR_ERR_INVALID_ARG,
                "Expressions must be named with as(\"name\", expr)");
        }
        node->exprs[i] = cr_expr_retain(exprs[i]);
    }
    return df_finish_step(self, node);
}

static CrDf *df_mutate(size_t n_exprs, CrExpr *const *exprs) {
    return df_mutate_common(CR_PLAN_MUTATE, n_exprs, exprs);
}
static CrDf *df_transmute(size_t n_exprs, CrExpr *const *exprs) {
    return df_mutate_common(CR_PLAN_TRANSMUTE, n_exprs, exprs);
}

static CrDf *df_distinct(size_t n_cols, const char *const *cols) {
    CrDf *self = df_self();
    if (self->err.code != CR_OK)
        return df_propagate_error(self, self->err.code, self->err.message);
    CrPlanNode *node = cr_plan_create(CR_PLAN_DISTINCT, self->plan);
    if (!node || !copy_col_names(node, n_cols, cols)) {
        cr_plan_release(node);
        return df_propagate_error(self, CR_ERR_OOM, "Out of memory");
    }
    return df_finish_step(self, node);
}

static CrDf *df_slice(size_t offset, size_t count) {
    CrDf *self = df_self();
    if (self->err.code != CR_OK)
        return df_propagate_error(self, self->err.code, self->err.message);
    CrPlanNode *node = cr_plan_create(CR_PLAN_SLICE, self->plan);
    if (!node) return df_propagate_error(self, CR_ERR_OOM, "Out of memory");
    node->slice_offset = offset;
    node->slice_count = count;
    return df_finish_step(self, node);
}

static CrDf *df_head(size_t count) { return df_slice(0u, count); }

static CrDf *df_tail(size_t count) {
    CrDf *self = df_self();
    if (self->err.code != CR_OK)
        return df_propagate_error(self, self->err.code, self->err.message);
    CrPlanNode *node = cr_plan_create(CR_PLAN_TAIL, self->plan);
    if (!node) return df_propagate_error(self, CR_ERR_OOM, "Out of memory");
    node->slice_count = count;
    return df_finish_step(self, node);
}

static CrDf *df_arrange(size_t n_keys, const CrSortKey *keys) {
    CrDf *self = df_self();
    if (self->err.code != CR_OK)
        return df_propagate_error(self, self->err.code, self->err.message);
    if (n_keys == 0 || !keys) {
        return df_propagate_error(self, CR_ERR_INVALID_ARG,
                                    "arrange() requires at least one key");
    }
    CrPlanNode *node = cr_plan_create(CR_PLAN_ARRANGE, self->plan);
    if (!node) return df_propagate_error(self, CR_ERR_OOM, "Out of memory");
    node->n_keys = n_keys;
    node->sort_keys = (CrSortKey *)calloc(n_keys, sizeof(CrSortKey));
    node->sort_key_names = (char **)calloc(n_keys, sizeof(char *));
    if (!node->sort_keys || !node->sort_key_names) {
        cr_plan_release(node);
        return df_propagate_error(self, CR_ERR_OOM, "Out of memory");
    }
    for (size_t i = 0; i < n_keys; i++) {
        node->sort_key_names[i] =
            cr_dup_cstr(keys[i].col_name ? keys[i].col_name : "");
        if (!node->sort_key_names[i]) {
            cr_plan_release(node);
            return df_propagate_error(self, CR_ERR_OOM, "Out of memory");
        }
        node->sort_keys[i] = keys[i];
        node->sort_keys[i].col_name = node->sort_key_names[i];
    }
    return df_finish_step(self, node);
}

static CrDf *df_group_by(size_t n_cols, const char *const *cols) {
    CrDf *self = df_self();
    if (self->err.code != CR_OK)
        return df_propagate_error(self, self->err.code, self->err.message);
    if (n_cols == 0 || !cols) {
        return df_propagate_error(self, CR_ERR_INVALID_ARG,
                                    "group_by() requires at least one column");
    }
    CrPlanNode *node = cr_plan_create(CR_PLAN_GROUP_BY, self->plan);
    if (!node || !copy_col_names(node, n_cols, cols)) {
        cr_plan_release(node);
        return df_propagate_error(self, CR_ERR_OOM, "Out of memory");
    }
    return df_finish_step(self, node);
}

static CrDf *df_ungroup(void) {
    CrDf *self = df_self();
    if (self->err.code != CR_OK)
        return df_propagate_error(self, self->err.code, self->err.message);
    CrPlanNode *node = cr_plan_create(CR_PLAN_UNGROUP, self->plan);
    if (!node) return df_propagate_error(self, CR_ERR_OOM, "Out of memory");
    return df_finish_step(self, node);
}

static CrDf *df_summarise(size_t n_aggs, const CrAgg *aggs) {
    CrDf *self = df_self();
    if (self->err.code != CR_OK)
        return df_propagate_error(self, self->err.code, self->err.message);
    if (n_aggs == 0 || !aggs) {
        return df_propagate_error(self, CR_ERR_INVALID_ARG,
                                    "summarise() requires aggregates");
    }
    CrPlanNode *node = cr_plan_create(CR_PLAN_SUMMARISE, self->plan);
    if (!node) return df_propagate_error(self, CR_ERR_OOM, "Out of memory");
    node->n_aggs = n_aggs;
    node->aggs = (CrAgg *)calloc(n_aggs, sizeof(CrAgg));
    node->agg_col_names = (char **)calloc(n_aggs, sizeof(char *));
    node->agg_out_names = (char **)calloc(n_aggs, sizeof(char *));
    if (!node->aggs || !node->agg_col_names || !node->agg_out_names) {
        cr_plan_release(node);
        return df_propagate_error(self, CR_ERR_OOM, "Out of memory");
    }
    for (size_t i = 0; i < n_aggs; i++) {
        node->aggs[i] = aggs[i];
        if (aggs[i].col_name) {
            node->agg_col_names[i] = cr_dup_cstr(aggs[i].col_name);
            node->aggs[i].col_name = node->agg_col_names[i];
        }
        node->agg_out_names[i] =
            cr_dup_cstr(aggs[i].out_name ? aggs[i].out_name : "");
        node->aggs[i].out_name = node->agg_out_names[i];
        if ((aggs[i].col_name && !node->agg_col_names[i]) ||
            !node->agg_out_names[i]) {
            cr_plan_release(node);
            return df_propagate_error(self, CR_ERR_OOM, "Out of memory");
        }
    }
    return df_finish_step(self, node);
}

static CrDf *df_pivot_longer(size_t n_cols, const char *const *cols,
                             const char *names_to, const char *values_to) {
    CrDf *self = df_self();
    if (self->err.code != CR_OK)
        return df_propagate_error(self, self->err.code, self->err.message);
    if (n_cols == 0 || !cols || !names_to || !values_to) {
        return df_propagate_error(self, CR_ERR_INVALID_ARG,
                                    "Invalid pivot_longer() arguments");
    }
    CrPlanNode *node = cr_plan_create(CR_PLAN_PIVOT_LONGER, self->plan);
    if (!node || !copy_col_names(node, n_cols, cols)) {
        cr_plan_release(node);
        return df_propagate_error(self, CR_ERR_OOM, "Out of memory");
    }
    node->names_to = cr_dup_cstr(names_to);
    node->values_to = cr_dup_cstr(values_to);
    if (!node->names_to || !node->values_to) {
        cr_plan_release(node);
        return df_propagate_error(self, CR_ERR_OOM, "Out of memory");
    }
    return df_finish_step(self, node);
}

static CrDf *df_pivot_wider(const char *names_from, const char *values_from,
                            CrPivotWiderOpts opts) {
    CrDf *self = df_self();
    if (self->err.code != CR_OK)
        return df_propagate_error(self, self->err.code, self->err.message);
    if (!names_from || !values_from) {
        return df_propagate_error(self, CR_ERR_INVALID_ARG,
                                    "Invalid pivot_wider() arguments");
    }
    CrPlanNode *node = cr_plan_create(CR_PLAN_PIVOT_WIDER, self->plan);
    if (!node) return df_propagate_error(self, CR_ERR_OOM, "Out of memory");
    node->names_from = cr_dup_cstr(names_from);
    node->values_from = cr_dup_cstr(values_from);
    node->wider_opts = opts;
    if (opts.fill_str) {
        node->wider_fill_str = cr_dup_cstr(opts.fill_str);
        node->wider_opts.fill_str = node->wider_fill_str;
    }
    if (!node->names_from || !node->values_from ||
        (opts.fill_str && !node->wider_fill_str)) {
        cr_plan_release(node);
        return df_propagate_error(self, CR_ERR_OOM, "Out of memory");
    }
    return df_finish_step(self, node);
}

static CrDf *df_join_common(CrJoinKind kind, CrDf *right, size_t n_keys,
                            const char *const *lk, const char *const *rk) {
    /*
     * Unlink 'right' from the _Thread_local self stack if it was pushed as an
     * argument (unless it is the sole element on the stack, i.e., a self-join).
     */
    bool right_is_self = false;
    if (right && right->chain.on_stack) {
        CrDf *top = df_self();
        if (right == top && right->chain.prev_self == NULL) {
            right_is_self = true;
        } else {
            cr_chain_unlink(right);
        }
    }

    CrDf *self = df_self();
    if (self->err.code != CR_OK || !right || right->err.code != CR_OK) {
        CrStatus code = self->err.code != CR_OK
                            ? self->err.code
                            : (right ? right->err.code : CR_ERR_INVALID_ARG);
        const char *msg =
            self->err.code != CR_OK
                ? self->err.message
                : (right ? right->err.message : "Right DataFrame cannot be NULL");
        if (right && !right_is_self) cr_chain_consume_temp(right);
        return df_propagate_error(self, code, msg);
    }
    if (n_keys == 0 || !lk || !rk) {
        if (!right_is_self) cr_chain_consume_temp(right);
        return df_propagate_error(self, CR_ERR_INVALID_ARG,
                                    "Join requires at least one key");
    }

    CrPlanNode *node = cr_plan_create(CR_PLAN_JOIN, self->plan);
    if (!node) {
        if (!right_is_self) cr_chain_consume_temp(right);
        return df_propagate_error(self, CR_ERR_OOM, "Out of memory");
    }
    node->right = cr_plan_retain(right->plan);
    node->join_kind = kind;
    node->n_join_keys = n_keys;
    node->join_left_keys = (char **)calloc(n_keys, sizeof(char *));
    node->join_right_keys = (char **)calloc(n_keys, sizeof(char *));
    if (!node->join_left_keys || !node->join_right_keys) {
        if (!right_is_self) cr_chain_consume_temp(right);
        cr_plan_release(node);
        return df_propagate_error(self, CR_ERR_OOM, "Out of memory");
    }
    for (size_t i = 0; i < n_keys; i++) {
        node->join_left_keys[i] = cr_dup_cstr(lk[i] ? lk[i] : "");
        node->join_right_keys[i] = cr_dup_cstr(rk[i] ? rk[i] : "");
    }

    if (!right_is_self) cr_chain_consume_temp(right);
    return df_finish_step(self, node);
}

static CrDf *df_inner_join(CrDf *r, size_t n, const char *const *lk,
                           const char *const *rk) {
    return df_join_common(CR_JOIN_INNER, r, n, lk, rk);
}
static CrDf *df_left_join(CrDf *r, size_t n, const char *const *lk,
                          const char *const *rk) {
    return df_join_common(CR_JOIN_LEFT, r, n, lk, rk);
}
static CrDf *df_right_join(CrDf *r, size_t n, const char *const *lk,
                           const char *const *rk) {
    return df_join_common(CR_JOIN_RIGHT, r, n, lk, rk);
}
static CrDf *df_full_join(CrDf *r, size_t n, const char *const *lk,
                          const char *const *rk) {
    return df_join_common(CR_JOIN_FULL, r, n, lk, rk);
}
static CrDf *df_semi_join(CrDf *r, size_t n, const char *const *lk,
                          const char *const *rk) {
    return df_join_common(CR_JOIN_SEMI, r, n, lk, rk);
}
static CrDf *df_anti_join(CrDf *r, size_t n, const char *const *lk,
                          const char *const *rk) {
    return df_join_common(CR_JOIN_ANTI, r, n, lk, rk);
}

static CrDf *df_save(void) { return (CrDf *)cr_chain_retain(df_self()); }
static CrDf *df_bind_method(void) { return df_self(); }
static bool df_ok(void) { return df_self()->err.code == CR_OK; }
static CrStatus df_err_code(void) { return df_self()->err.code; }
static const char *df_err_msg(void) { return df_self()->err.message; }

/* ---- Execution Frame with Selection Vector & Active Group Keys ---- */

typedef struct CrExecFrame {
    CrTable *tbl;
    uint32_t *sel;
    size_t sel_len;
    size_t n_group_cols;
    char **group_cols;
} CrExecFrame;

static void frame_set_groups(CrExecFrame *f, size_t n, char *const *cols) {
    for (size_t i = 0; i < f->n_group_cols; i++) free(f->group_cols[i]);
    free(f->group_cols);
    f->n_group_cols = 0;
    f->group_cols = NULL;
    if (n > 0 && cols) {
        f->group_cols = (char **)calloc(n, sizeof(char *));
        if (f->group_cols) {
            f->n_group_cols = n;
            for (size_t i = 0; i < n; i++)
                f->group_cols[i] = cr_dup_cstr(cols[i]);
        }
    }
}

static void frame_destroy(CrExecFrame *f) {
    cr_table_release(f->tbl);
    cr_aligned_free(f->sel);
    frame_set_groups(f, 0, NULL);
}

typedef struct MaterializeColsTask {
    const CrTable *src;
    const uint32_t *sel;
    size_t n_rows;
    CrTable *dst;
    CrStatus status;
} MaterializeColsTask;

static void materialize_col_worker(size_t start_col, size_t end_col,
                                   size_t worker_id, void *ctx) {
    (void)worker_id;
    MaterializeColsTask *t = (MaterializeColsTask *)ctx;
    for (size_t c = start_col; c < end_col; c++) {
        CrStatus st = cr_column_take(&t->src->cols[c], t->sel, t->n_rows,
                                     &t->dst->cols[c]);
        if (st != CR_OK) t->status = st;
    }
}

static bool frame_materialize(CrExecFrame *f, CrError *err) {
    if (!f->sel) return true;

    CrTable *dense = cr_table_create(f->tbl->n_cols);
    if (!dense) {
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return false;
    }
    dense->n_cols = f->tbl->n_cols;
    dense->n_rows = f->sel_len;

    MaterializeColsTask task = {.src = f->tbl,
                                .sel = f->sel,
                                .n_rows = f->sel_len,
                                .dst = dense,
                                .status = CR_OK};
    cr_pool_parallel_for(cr_pool_global(), f->tbl->n_cols, 1u,
                         materialize_col_worker, &task);
    if (task.status != CR_OK) {
        cr_table_release(dense);
        cr_error_set(err, task.status, "Materialization failed");
        return false;
    }
    cr_table_release(f->tbl);
    f->tbl = dense;
    cr_aligned_free(f->sel);
    f->sel = NULL;
    f->sel_len = dense->n_rows;
    return true;
}

typedef struct FilterChunkTask {
    const CrTable *tbl;
    const uint32_t *in_sel;
    size_t n_in;
    const CrExpr *pred;
    size_t n_morsels;
    uint32_t **morsel_sels;
    size_t *morsel_counts;
    CrError *morsel_errs;
    CrArena *worker_arenas;
} FilterChunkTask;

static void filter_morsel_worker(size_t start_morsel, size_t end_morsel,
                                 size_t worker_id, void *ctx) {
    FilterChunkTask *t = (FilterChunkTask *)ctx;
    CrArena *arena = &t->worker_arenas[worker_id];
    for (size_t m = start_morsel; m < end_morsel; m++) {
        size_t s = m * CR_MORSEL_SIZE;
        size_t e = s + CR_MORSEL_SIZE;
        if (e > t->n_in) e = t->n_in;
        uint32_t *sel = (uint32_t *)cr_arena_alloc(
            arena, (e - s) * sizeof(uint32_t), sizeof(uint32_t));
        if (!sel) {
            cr_error_set(&t->morsel_errs[m], CR_ERR_OOM, "Out of memory");
            continue;
        }
        size_t cnt = 0;
        if (cr_expr_eval_filter_sel(t->pred, t->tbl, t->in_sel, s, e, sel, &cnt,
                                    &t->morsel_errs[m]) != CR_OK) {
            continue;
        }
        t->morsel_sels[m] = sel;
        t->morsel_counts[m] = cnt;
    }
}

static bool apply_filter(CrExecFrame *f, const CrExpr *pred, CrError *err) {
    size_t n_in = f->sel ? f->sel_len : f->tbl->n_rows;
    if (n_in == 0) {
        cr_aligned_free(f->sel);
        f->sel = (uint32_t *)cr_aligned_alloc(CR_SIMD_ALIGN, sizeof(uint32_t));
        f->sel_len = 0;
        return true;
    }

    CrThreadPool *pool = cr_pool_global();
    size_t n_threads = cr_pool_num_threads(pool);
    if (n_threads == 0) n_threads = 1u;
    size_t n_morsels = (n_in + CR_MORSEL_SIZE - 1u) / CR_MORSEL_SIZE;

    CrArena *worker_arenas =
        (CrArena *)calloc(n_threads, sizeof(CrArena));
    FilterChunkTask task;
    task.tbl = f->tbl;
    task.in_sel = f->sel;
    task.n_in = n_in;
    task.pred = pred;
    task.n_morsels = n_morsels;
    task.morsel_sels = (uint32_t **)calloc(n_morsels, sizeof(uint32_t *));
    task.morsel_counts = (size_t *)calloc(n_morsels, sizeof(size_t));
    task.morsel_errs = (CrError *)calloc(n_morsels, sizeof(CrError));
    task.worker_arenas = worker_arenas;
    if (!worker_arenas || !task.morsel_sels || !task.morsel_counts ||
        !task.morsel_errs) {
        free(worker_arenas);
        free(task.morsel_sels);
        free(task.morsel_counts);
        free(task.morsel_errs);
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return false;
    }
    for (size_t w = 0; w < n_threads; w++) {
        cr_arena_init(&worker_arenas[w], CR_MORSEL_SIZE * sizeof(uint32_t));
    }

    cr_pool_parallel_for(pool, n_morsels, 1u, filter_morsel_worker, &task);

    size_t total = 0;
    for (size_t m = 0; m < n_morsels; m++) {
        if (task.morsel_errs[m].code != CR_OK) {
            *err = task.morsel_errs[m];
            for (size_t w = 0; w < n_threads; w++)
                cr_arena_destroy(&worker_arenas[w]);
            free(worker_arenas);
            free(task.morsel_sels);
            free(task.morsel_counts);
            free(task.morsel_errs);
            return false;
        }
        total += task.morsel_counts[m];
    }

    uint32_t *out_sel = (uint32_t *)cr_aligned_alloc(
        CR_SIMD_ALIGN, (total > 0 ? total : 1u) * sizeof(uint32_t));
    if (!out_sel) {
        for (size_t w = 0; w < n_threads; w++)
            cr_arena_destroy(&worker_arenas[w]);
        free(worker_arenas);
        free(task.morsel_sels);
        free(task.morsel_counts);
        free(task.morsel_errs);
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return false;
    }
    size_t pos = 0;
    for (size_t m = 0; m < n_morsels; m++) {
        if (task.morsel_counts[m] > 0) {
            memcpy(out_sel + pos, task.morsel_sels[m],
                   task.morsel_counts[m] * sizeof(uint32_t));
            pos += task.morsel_counts[m];
        }
    }
    for (size_t w = 0; w < n_threads; w++) cr_arena_destroy(&worker_arenas[w]);
    free(worker_arenas);
    free(task.morsel_sels);
    free(task.morsel_counts);
    free(task.morsel_errs);

    cr_aligned_free(f->sel);
    f->sel = out_sel;
    f->sel_len = total;
    return true;
}

typedef struct DropNaChunkTask {
    const CrColumn *const *check_cols;
    size_t n_check;
    const uint32_t *in_sel;
    size_t n_in;
    uint32_t **morsel_sels;
    size_t *morsel_counts;
    CrError *morsel_errs;
    CrArena *worker_arenas;
} DropNaChunkTask;

static void drop_na_morsel_worker(size_t start_morsel, size_t end_morsel,
                                  size_t worker_id, void *ctx) {
    DropNaChunkTask *t = (DropNaChunkTask *)ctx;
    CrArena *arena = &t->worker_arenas[worker_id];
    for (size_t m = start_morsel; m < end_morsel; m++) {
        size_t s = m * CR_MORSEL_SIZE;
        size_t e = s + CR_MORSEL_SIZE;
        if (e > t->n_in) e = t->n_in;
        uint32_t *sel = (uint32_t *)cr_arena_alloc(
            arena, (e - s) * sizeof(uint32_t), sizeof(uint32_t));
        if (!sel) {
            cr_error_set(&t->morsel_errs[m], CR_ERR_OOM, "Out of memory");
            continue;
        }
        size_t cnt = 0;
        if (t->n_check == 1u) {
            const CrColumn *col = t->check_cols[0];
            if (t->in_sel) {
                for (size_t i = s; i < e; i++) {
                    uint32_t r = t->in_sel[i];
                    if (cr_column_is_valid(col, r)) sel[cnt++] = r;
                }
            } else {
                for (size_t r = s; r < e; r++) {
                    if (cr_column_is_valid(col, r)) sel[cnt++] = (uint32_t)r;
                }
            }
        } else {
            for (size_t i = s; i < e; i++) {
                uint32_t r = t->in_sel ? t->in_sel[i] : (uint32_t)i;
                bool keep = true;
                for (size_t c = 0; c < t->n_check; c++) {
                    if (!cr_column_is_valid(t->check_cols[c], r)) {
                        keep = false;
                        break;
                    }
                }
                if (keep) sel[cnt++] = r;
            }
        }
        t->morsel_sels[m] = sel;
        t->morsel_counts[m] = cnt;
    }
}

static bool apply_drop_na(CrExecFrame *f, size_t n_cols,
                          char *const *col_names, CrError *err) {
    size_t max_check = (n_cols > 0) ? n_cols : f->tbl->n_cols;
    const CrColumn **check_cols =
        max_check ? (const CrColumn **)calloc(max_check, sizeof(CrColumn *))
                  : NULL;
    if (max_check && !check_cols) {
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return false;
    }
    size_t n_check = 0;
    if (n_cols > 0) {
        for (size_t i = 0; i < n_cols; i++) {
            ptrdiff_t idx = cr_table_find_col(f->tbl, col_names[i]);
            if (idx < 0) {
                cr_error_set(err, CR_ERR_NOT_FOUND, "Column '%s' not found",
                             col_names[i]);
                free(check_cols);
                return false;
            }
            if (f->tbl->cols[idx].validity) {
                check_cols[n_check++] = &f->tbl->cols[idx];
            }
        }
    } else {
        for (size_t c = 0; c < f->tbl->n_cols; c++) {
            if (f->tbl->cols[c].validity) {
                check_cols[n_check++] = &f->tbl->cols[c];
            }
        }
    }
    if (n_check == 0) {
        free(check_cols);
        return true;
    }

    size_t n_in = f->sel ? f->sel_len : f->tbl->n_rows;
    if (n_in == 0) {
        free(check_cols);
        cr_aligned_free(f->sel);
        f->sel = (uint32_t *)cr_aligned_alloc(CR_SIMD_ALIGN, sizeof(uint32_t));
        f->sel_len = 0;
        return true;
    }

    CrThreadPool *pool = cr_pool_global();
    size_t n_threads = cr_pool_num_threads(pool);
    if (n_threads == 0) n_threads = 1u;
    size_t n_morsels = (n_in + CR_MORSEL_SIZE - 1u) / CR_MORSEL_SIZE;
    CrArena *worker_arenas = (CrArena *)calloc(n_threads, sizeof(CrArena));
    DropNaChunkTask task = {
        .check_cols = check_cols,
        .n_check = n_check,
        .in_sel = f->sel,
        .n_in = n_in,
        .morsel_sels = (uint32_t **)calloc(n_morsels, sizeof(uint32_t *)),
        .morsel_counts = (size_t *)calloc(n_morsels, sizeof(size_t)),
        .morsel_errs = (CrError *)calloc(n_morsels, sizeof(CrError)),
        .worker_arenas = worker_arenas};
    if (!worker_arenas || !task.morsel_sels || !task.morsel_counts ||
        !task.morsel_errs) {
        free(worker_arenas);
        free(task.morsel_sels);
        free(task.morsel_counts);
        free(task.morsel_errs);
        free(check_cols);
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return false;
    }
    for (size_t w = 0; w < n_threads; w++) {
        cr_arena_init(&worker_arenas[w], CR_MORSEL_SIZE * sizeof(uint32_t));
    }
    cr_pool_parallel_for(pool, n_morsels, 1u, drop_na_morsel_worker, &task);

    size_t total = 0;
    for (size_t m = 0; m < n_morsels; m++) {
        if (task.morsel_errs[m].code != CR_OK) {
            *err = task.morsel_errs[m];
            for (size_t w = 0; w < n_threads; w++)
                cr_arena_destroy(&worker_arenas[w]);
            free(worker_arenas);
            free(task.morsel_sels);
            free(task.morsel_counts);
            free(task.morsel_errs);
            free(check_cols);
            return false;
        }
        total += task.morsel_counts[m];
    }

    uint32_t *out_sel = (uint32_t *)cr_aligned_alloc(
        CR_SIMD_ALIGN, (total > 0 ? total : 1u) * sizeof(uint32_t));
    if (!out_sel) {
        for (size_t w = 0; w < n_threads; w++)
            cr_arena_destroy(&worker_arenas[w]);
        free(worker_arenas);
        free(task.morsel_sels);
        free(task.morsel_counts);
        free(task.morsel_errs);
        free(check_cols);
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return false;
    }
    size_t pos = 0;
    for (size_t m = 0; m < n_morsels; m++) {
        if (task.morsel_counts[m] > 0) {
            memcpy(out_sel + pos, task.morsel_sels[m],
                   task.morsel_counts[m] * sizeof(uint32_t));
            pos += task.morsel_counts[m];
        }
    }
    for (size_t w = 0; w < n_threads; w++) cr_arena_destroy(&worker_arenas[w]);
    free(worker_arenas);
    free(task.morsel_sels);
    free(task.morsel_counts);
    free(task.morsel_errs);
    free(check_cols);

    cr_aligned_free(f->sel);
    f->sel = out_sel;
    f->sel_len = total;
    return true;
}

typedef struct MutateMorselTask {
    const CrTable *tbl;
    const uint32_t *sel;
    const CrExpr *expr;
    CrColumn *dst;
    CrArena *worker_arenas;
    CrError err;
} MutateMorselTask;

static void mutate_morsel_worker(size_t start, size_t end, size_t worker_id,
                                 void *ctx) {
    MutateMorselTask *t = (MutateMorselTask *)ctx;
    CrArena *sa = t->worker_arenas ? &t->worker_arenas[worker_id] : NULL;
    CrError local_err;
    cr_error_clear(&local_err);
    if (cr_expr_eval_into_arena(t->expr, t->tbl, t->sel, start, end, t->dst,
                                start, sa, &local_err) != CR_OK) {
        t->err = local_err;
    }
}

static bool expr_may_produce_null(const CrExpr *e, const CrTable *tbl) {
    if (!e) return false;
    switch (e->kind) {
        case CR_EXPR_LIT_I64:
        case CR_EXPR_LIT_F64:
        case CR_EXPR_LIT_BOOL:
        case CR_EXPR_LIT_STR:
        case CR_EXPR_IS_NA:
            return false;
        case CR_EXPR_COL: {
            ptrdiff_t idx = cr_table_find_col(tbl, e->name);
            return (idx >= 0 && tbl->cols[idx].validity != NULL);
        }
        case CR_EXPR_ALIAS:
        case CR_EXPR_NOT:
            return expr_may_produce_null(e->lhs, tbl);
        case CR_EXPR_COALESCE:
            return expr_may_produce_null(e->lhs, tbl) &&
                   expr_may_produce_null(e->rhs, tbl);
        default:
            return expr_may_produce_null(e->lhs, tbl) ||
                   expr_may_produce_null(e->rhs, tbl);
    }
}

static bool eval_col_parallel(const CrTable *tbl, const uint32_t *sel,
                              size_t n_out, const CrExpr *expr,
                              const char *col_name, CrDType out_dtype,
                              CrColumn *out_col, CrError *err) {
    if (cr_column_init(out_col, col_name, out_dtype, n_out) != CR_OK) {
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return false;
    }
    out_col->len = n_out;
    out_col->storage->len = n_out;
    if (expr_may_produce_null(expr, tbl) &&
        cr_column_ensure_validity(out_col) != CR_OK) {
        cr_column_destroy(out_col);
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return false;
    }
    CrThreadPool *pool = cr_pool_global();
    size_t nt = cr_pool_num_threads(pool);
    if (nt == 0) nt = 1u;
    CrArena *warenas =
        (out_dtype == CR_TYPE_STR) ? (CrArena *)calloc(nt, sizeof(CrArena))
                                   : NULL;
    if (out_dtype == CR_TYPE_STR && !warenas) {
        cr_column_destroy(out_col);
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return false;
    }
    if (warenas) {
        for (size_t w = 0; w < nt; w++) cr_arena_init(&warenas[w], 65536u);
    }
    MutateMorselTask task = {.tbl = tbl,
                             .sel = sel,
                             .expr = expr,
                             .dst = out_col,
                             .worker_arenas = warenas};
    cr_error_clear(&task.err);
    cr_pool_parallel_for(pool, n_out, CR_MORSEL_SIZE, mutate_morsel_worker,
                         &task);
    if (warenas) {
        for (size_t w = 0; w < nt; w++) {
            if (task.err.code == CR_OK) {
                cr_arena_splice(&out_col->storage->str_arena, &warenas[w]);
            } else {
                cr_arena_destroy(&warenas[w]);
            }
        }
        free(warenas);
    }
    if (task.err.code != CR_OK) {
        *err = task.err;
        cr_column_destroy(out_col);
        return false;
    }
    return true;
}

typedef struct DfTakeChunkTask {
    const CrColumn *src;
    const uint32_t *sel;
    CrColumn *dst;
    CrArena *worker_arenas;
} DfTakeChunkTask;

static void df_take_chunk_worker(size_t start, size_t end, size_t worker_id,
                                 void *ctx) {
    DfTakeChunkTask *t = (DfTakeChunkTask *)ctx;
    const CrColumn *src = t->src;
    const uint32_t *sel = t->sel;
    CrColumn *dst = t->dst;
    switch (src->dtype) {
        case CR_TYPE_I64:
        case CR_TYPE_F64:
        case CR_TYPE_TIMESTAMP_US: {
            uint64_t *d = (uint64_t *)dst->data;
            const uint64_t *s = (const uint64_t *)src->data;
            for (size_t i = start; i < end; i++) d[i] = s[sel[i]];
            break;
        }
        case CR_TYPE_I32:
        case CR_TYPE_DATE32: {
            uint32_t *d = (uint32_t *)dst->data;
            const uint32_t *s = (const uint32_t *)src->data;
            for (size_t i = start; i < end; i++) d[i] = s[sel[i]];
            break;
        }
        case CR_TYPE_BOOL: {
            uint8_t *d = (uint8_t *)dst->data;
            const uint8_t *s = (const uint8_t *)src->data;
            for (size_t i = start; i < end; i++) d[i] = s[sel[i]];
            break;
        }
        case CR_TYPE_STR: {
            CrStringView *d = (CrStringView *)dst->data;
            const CrStringView *s = (const CrStringView *)src->data;
            CrArena *wa = &t->worker_arenas[worker_id];
            for (size_t i = start; i < end; i++) {
                const CrStringView *sv = &s[sel[i]];
                if (sv->len <= CR_STR_INLINE_MAX) {
                    d[i] = *sv;
                } else {
                    d[i].len = sv->len;
                    memcpy(d[i].prefix, sv->prefix, 4u);
                    d[i].data.ptr = cr_arena_strdup(wa, cr_sv_ptr(sv), sv->len);
                }
            }
            break;
        }
        default:
            break;
    }
}

static CrStatus df_parallel_column_take(const CrColumn *src,
                                        const uint32_t *sel, size_t n_rows,
                                        CrColumn *dst) {
    if (n_rows >= 65536u && sel && !src->validity &&
        src->dtype != CR_TYPE_DICT) {
        CrStatus st = (src->dtype != CR_TYPE_STR)
                          ? cr_column_init_uninit(dst, src->name, src->dtype,
                                                  n_rows)
                          : cr_column_init(dst, src->name, src->dtype, n_rows);
        if (st != CR_OK) return st;
        dst->len = n_rows;
        dst->storage->len = n_rows;
        CrThreadPool *pool = cr_pool_global();
        size_t nt = cr_pool_num_threads(pool);
        if (nt == 0) nt = 1u;
        CrArena *warenas =
            (src->dtype == CR_TYPE_STR) ? (CrArena *)calloc(nt, sizeof(CrArena))
                                        : NULL;
        if (warenas) {
            for (size_t w = 0; w < nt; w++) cr_arena_init(&warenas[w], 65536u);
        }
        DfTakeChunkTask ctask = {
            .src = src, .sel = sel, .dst = dst, .worker_arenas = warenas};
        cr_pool_parallel_for(pool, n_rows, 32768u, df_take_chunk_worker, &ctask);
        if (warenas) {
            for (size_t w = 0; w < nt; w++) {
                cr_arena_splice(&dst->storage->str_arena, &warenas[w]);
            }
            free(warenas);
        }
        return CR_OK;
    }
    return cr_column_take(src, sel, n_rows, dst);
}

static bool expr_uses_prev_mutated(const CrExpr *e, CrExpr *const *exprs,
                                   size_t prev_count) {
    if (!e) return false;
    if (e->kind == CR_EXPR_COL && e->name) {
        for (size_t k = 0; k < prev_count; k++) {
            if (exprs[k]->name && strcmp(e->name, exprs[k]->name) == 0) {
                return true;
            }
        }
        return false;
    }
    if (expr_uses_prev_mutated(e->lhs, exprs, prev_count)) return true;
    if (expr_uses_prev_mutated(e->rhs, exprs, prev_count)) return true;
    return false;
}

static bool apply_mutate(CrExecFrame *f, bool transmute, size_t n_exprs,
                         CrExpr *const *exprs, size_t n_keep_cols,
                         char *const *keep_cols, CrError *err) {
    bool any_win = false;
    for (size_t i = 0; i < n_exprs; i++) {
        if (cr_expr_has_window(exprs[i])) {
            any_win = true;
            break;
        }
    }

    /*
     * Fused filter+mutate path: if there's an active selection vector f->sel
     * and no window functions, evaluate new columns directly over f->sel
     * before compacting existing columns (so filtered-out rows are skipped!).
     */
    if (f->sel && !any_win) {
        size_t n_out = f->sel_len;
        CrTable *out = cr_table_create(
            transmute ? n_exprs : (f->tbl->n_cols + n_exprs));
        if (!out) {
            cr_error_set(err, CR_ERR_OOM, "Out of memory");
            return false;
        }
        if (!transmute) {
            bool has_seq_dep = false;
            for (size_t e = 1u; e < n_exprs; e++) {
                if (expr_uses_prev_mutated(exprs[e], exprs, e)) {
                    has_seq_dep = true;
                    break;
                }
            }
            bool use_prune =
                (!has_seq_dep && f->n_group_cols == 0 && n_keep_cols > 0 &&
                 keep_cols != NULL);
            if (use_prune) {
                for (size_t c = 0; c < f->tbl->n_cols; c++) {
                    const char *cname = f->tbl->cols[c].name;
                    bool wanted = false;
                    for (size_t k = 0; k < n_keep_cols; k++) {
                        if (keep_cols[k] && strcmp(cname, keep_cols[k]) == 0) {
                            wanted = true;
                            break;
                        }
                    }
                    if (!wanted) continue;
                    bool overwritten = false;
                    for (size_t e = 0; e < n_exprs; e++) {
                        if (exprs[e]->name &&
                            strcmp(cname, exprs[e]->name) == 0) {
                            overwritten = true;
                            break;
                        }
                    }
                    if (overwritten) continue;
                    CrColumn kcol;
                    CrStatus st = df_parallel_column_take(
                        &f->tbl->cols[c], f->sel, n_out, &kcol);
                    if (st != CR_OK) {
                        cr_table_release(out);
                        cr_error_set(err, st, "Materialization failed");
                        return false;
                    }
                    cr_table_add_column_move(out, &kcol);
                }
                out->n_rows = n_out;
            } else {
                out->n_cols = f->tbl->n_cols;
                out->n_rows = n_out;
                if (f->tbl->n_cols == 1u && n_out >= 65536u &&
                    !f->tbl->cols[0].validity &&
                    f->tbl->cols[0].dtype != CR_TYPE_DICT) {
                    CrStatus st = df_parallel_column_take(
                        &f->tbl->cols[0], f->sel, n_out, &out->cols[0]);
                    if (st != CR_OK) {
                        out->n_cols = 0;
                        cr_table_release(out);
                        cr_error_set(err, st, "Materialization failed");
                        return false;
                    }
                } else {
                    MaterializeColsTask mtask = {.src = f->tbl,
                                                 .sel = f->sel,
                                                 .n_rows = n_out,
                                                 .dst = out,
                                                 .status = CR_OK};
                    cr_pool_parallel_for(cr_pool_global(), f->tbl->n_cols, 1u,
                                         materialize_col_worker, &mtask);
                    if (mtask.status != CR_OK) {
                        cr_table_release(out);
                        cr_error_set(err, mtask.status,
                                     "Materialization failed");
                        return false;
                    }
                }
            }
        }

        /* Evaluate expressions using f->sel on f->tbl (or dense out if sequential dep) */
        for (size_t e = 0; e < n_exprs; e++) {
            CrDType out_dtype;
            if (cr_expr_infer_type(exprs[e], f->tbl, &out_dtype, err) != CR_OK) {
                /* Retry against 'out' in case it references an earlier mutated col */
                cr_error_clear(err);
                if (cr_expr_infer_type(exprs[e], out, &out_dtype, err) !=
                    CR_OK) {
                    cr_table_release(out);
                    return false;
                }
                CrColumn new_col;
                if (!eval_col_parallel(out, NULL, n_out, exprs[e],
                                       exprs[e]->name, out_dtype, &new_col,
                                       err)) {
                    cr_table_release(out);
                    return false;
                }
                ptrdiff_t existing = cr_table_find_col(out, exprs[e]->name);
                if (existing >= 0) {
                    cr_column_destroy(&out->cols[existing]);
                    out->cols[existing] = new_col;
                } else {
                    cr_table_add_column_move(out, &new_col);
                }
                continue;
            }

            CrColumn new_col;
            if (!eval_col_parallel(f->tbl, f->sel, n_out, exprs[e],
                                   exprs[e]->name, out_dtype, &new_col, err)) {
                cr_table_release(out);
                return false;
            }
            ptrdiff_t existing = cr_table_find_col(out, exprs[e]->name);
            if (existing >= 0) {
                cr_column_destroy(&out->cols[existing]);
                out->cols[existing] = new_col;
            } else {
                cr_table_add_column_move(out, &new_col);
            }
        }

        cr_table_release(f->tbl);
        f->tbl = out;
        cr_aligned_free(f->sel);
        f->sel = NULL;
        f->sel_len = n_out;
        if (transmute) frame_set_groups(f, 0, NULL);
        return true;
    }

    if (!frame_materialize(f, err)) return false;

    CrTable *cur = cr_table_shallow_clone(f->tbl);
    if (!cur) {
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return false;
    }

    CrTable *trans_out = transmute ? cr_table_create(n_exprs) : NULL;
    if (transmute && !trans_out) {
        cr_table_release(cur);
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return false;
    }

    for (size_t e = 0; e < n_exprs; e++) {
        CrColumn new_col;
        if (cr_expr_has_window(exprs[e])) {
            if (cr_exec_window_eval(cur, f->n_group_cols, f->group_cols,
                                    exprs[e], &new_col, err) != CR_OK) {
                cr_table_release(cur);
                cr_table_release(trans_out);
                return false;
            }
        } else {
            CrDType out_dtype;
            if (cr_expr_infer_type(exprs[e], cur, &out_dtype, err) != CR_OK) {
                cr_table_release(cur);
                cr_table_release(trans_out);
                return false;
            }
            if (!eval_col_parallel(cur, NULL, cur->n_rows, exprs[e],
                                   exprs[e]->name, out_dtype, &new_col, err)) {
                cr_table_release(cur);
                cr_table_release(trans_out);
                return false;
            }
        }

        if (transmute) {
            CrColumn dup_for_cur;
            cr_column_share(&dup_for_cur, &new_col, NULL);
            cr_table_add_column_move(trans_out, &new_col);
            ptrdiff_t existing = cr_table_find_col(cur, exprs[e]->name);
            if (existing >= 0) {
                cr_column_destroy(&cur->cols[existing]);
                cur->cols[existing] = dup_for_cur;
            } else {
                cr_table_add_column_move(cur, &dup_for_cur);
            }
        } else {
            ptrdiff_t existing = cr_table_find_col(cur, exprs[e]->name);
            if (existing >= 0) {
                cr_column_destroy(&cur->cols[existing]);
                cur->cols[existing] = new_col;
            } else {
                if (cr_table_add_column_move(cur, &new_col) != CR_OK) {
                    cr_column_destroy(&new_col);
                    cr_table_release(cur);
                    cr_error_set(err, CR_ERR_OOM, "Out of memory");
                    return false;
                }
            }
        }
    }

    cr_table_release(f->tbl);
    if (transmute) {
        cr_table_release(cur);
        f->tbl = trans_out;
        frame_set_groups(f, 0, NULL);
    } else {
        f->tbl = cur;
    }
    return true;
}

static bool apply_fill_na(CrExecFrame *f, size_t n_exprs,
                          CrExpr *const *exprs, CrError *err) {
    if (!frame_materialize(f, err)) return false;
    CrTable *cur = cr_table_shallow_clone(f->tbl);
    if (!cur) {
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return false;
    }
    for (size_t e = 0; e < n_exprs; e++) {
        const char *cname = exprs[e]->name;
        ptrdiff_t idx = cr_table_find_col(cur, cname);
        if (idx < 0) {
            cr_error_set(err, CR_ERR_NOT_FOUND, "Column '%s' not found", cname);
            cr_table_release(cur);
            return false;
        }
        CrExpr *coal = cr_coalesce(cr_col(cname), exprs[e]->lhs);
        if (!coal) {
            cr_error_set(err, CR_ERR_OOM, "Out of memory");
            cr_table_release(cur);
            return false;
        }
        CrDType orig_dtype = cur->cols[idx].dtype;
        CrDType out_dtype;
        if (cr_expr_infer_type(coal, cur, &out_dtype, err) != CR_OK) {
            cr_expr_release(cr_expr_retain(coal));
            cr_table_release(cur);
            return false;
        }
        /* Keep I32/DATE32 column dtype when filling with an in-range i64 literal. */
        if ((orig_dtype == CR_TYPE_I32 || orig_dtype == CR_TYPE_DATE32) &&
            out_dtype == CR_TYPE_I64 &&
            exprs[e]->lhs->kind == CR_EXPR_LIT_I64 &&
            exprs[e]->lhs->lit.i64 >= INT32_MIN &&
            exprs[e]->lhs->lit.i64 <= INT32_MAX) {
            out_dtype = orig_dtype;
        }
        if (!cur->cols[idx].validity && orig_dtype == out_dtype) {
            cr_expr_release(cr_expr_retain(coal));
            continue;
        }
        CrColumn new_col;
        bool ok = eval_col_parallel(cur, NULL, cur->n_rows, coal, cname,
                                    out_dtype, &new_col, err);
        cr_expr_release(cr_expr_retain(coal));
        if (!ok) {
            cr_table_release(cur);
            return false;
        }
        cr_column_destroy(&cur->cols[idx]);
        cur->cols[idx] = new_col;
    }
    cr_table_release(f->tbl);
    f->tbl = cur;
    return true;
}

static bool apply_select(CrExecFrame *f, size_t n_cols, char *const *col_names,
                         CrError *err) {
    CrTable *out = cr_table_create(n_cols);
    if (!out) {
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return false;
    }
    for (size_t i = 0; i < n_cols; i++) {
        ptrdiff_t idx = cr_table_find_col(f->tbl, col_names[i]);
        if (idx < 0) {
            cr_error_set(err, CR_ERR_NOT_FOUND, "Column '%s' not found",
                         col_names[i]);
            cr_table_release(out);
            return false;
        }
        CrColumn shared;
        if (cr_column_share(&shared, &f->tbl->cols[idx], NULL) != CR_OK) {
            cr_table_release(out);
            cr_error_set(err, CR_ERR_OOM, "Out of memory");
            return false;
        }
        cr_table_add_column_move(out, &shared);
    }
    cr_table_release(f->tbl);
    f->tbl = out;
    return true;
}

static bool col_matches_pred(const char *name, CrSelectPredKind kind,
                             const char *pat) {
    size_t nlen = strlen(name);
    size_t plen = strlen(pat);
    switch (kind) {
        case CR_SEL_STARTS_WITH:
            return nlen >= plen && memcmp(name, pat, plen) == 0;
        case CR_SEL_ENDS_WITH:
            return nlen >= plen &&
                   memcmp(name + (nlen - plen), pat, plen) == 0;
        case CR_SEL_CONTAINS:
            return strstr(name, pat) != NULL;
        default:
            return strcmp(name, pat) == 0;
    }
}

static bool apply_select_match(CrExecFrame *f, CrSelectPredKind kind,
                               const char *pattern, CrError *err) {
    CrTable *out = cr_table_create(f->tbl->n_cols);
    if (!out) {
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return false;
    }
    for (size_t c = 0; c < f->tbl->n_cols; c++) {
        if (col_matches_pred(f->tbl->cols[c].name, kind, pattern)) {
            CrColumn shared;
            if (cr_column_share(&shared, &f->tbl->cols[c], NULL) != CR_OK) {
                cr_table_release(out);
                cr_error_set(err, CR_ERR_OOM, "Out of memory");
                return false;
            }
            cr_table_add_column_move(out, &shared);
        }
    }
    if (out->n_cols == 0) out->n_rows = f->tbl->n_rows;
    cr_table_release(f->tbl);
    f->tbl = out;
    return true;
}

static bool apply_rename(CrExecFrame *f, size_t n_pairs, char *const *old_names,
                         char *const *new_names, CrError *err) {
    CrTable *out = cr_table_shallow_clone(f->tbl);
    if (!out) {
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return false;
    }
    for (size_t i = 0; i < n_pairs; i++) {
        ptrdiff_t idx = cr_table_find_col(out, old_names[i]);
        if (idx < 0) {
            cr_error_set(err, CR_ERR_NOT_FOUND, "Column '%s' not found",
                         old_names[i]);
            cr_table_release(out);
            return false;
        }
        char *nn = cr_dup_cstr(new_names[i]);
        if (!nn) {
            cr_error_set(err, CR_ERR_OOM, "Out of memory");
            cr_table_release(out);
            return false;
        }
        free(out->cols[idx].name);
        out->cols[idx].name = nn;
    }
    cr_table_release(f->tbl);
    f->tbl = out;
    return true;
}

static bool apply_relocate(CrExecFrame *f, size_t n_cols, char *const *cols,
                           CrRelocatePos pos, const char *anchor,
                           CrError *err) {
    bool *moving = (bool *)calloc(f->tbl->n_cols, sizeof(bool));
    size_t *move_idx = (size_t *)calloc(n_cols, sizeof(size_t));
    if (!moving || !move_idx) {
        free(moving);
        free(move_idx);
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return false;
    }
    for (size_t i = 0; i < n_cols; i++) {
        ptrdiff_t idx = cr_table_find_col(f->tbl, cols[i]);
        if (idx < 0) {
            cr_error_set(err, CR_ERR_NOT_FOUND, "Column '%s' not found",
                         cols[i]);
            free(moving);
            free(move_idx);
            return false;
        }
        move_idx[i] = (size_t)idx;
        moving[idx] = true;
    }

    ptrdiff_t anchor_idx = -1;
    if (pos == CR_RELOCATE_BEFORE || pos == CR_RELOCATE_AFTER) {
        anchor_idx = cr_table_find_col(f->tbl, anchor);
        if (anchor_idx < 0 || moving[anchor_idx]) {
            cr_error_set(err, CR_ERR_INVALID_ARG,
                         "Invalid relocate() anchor column '%s'",
                         anchor ? anchor : "");
            free(moving);
            free(move_idx);
            return false;
        }
    }

    CrTable *out = cr_table_create(f->tbl->n_cols);
    if (!out) {
        free(moving);
        free(move_idx);
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return false;
    }

    if (pos == CR_RELOCATE_FRONT) {
        for (size_t i = 0; i < n_cols; i++) {
            CrColumn sh;
            cr_column_share(&sh, &f->tbl->cols[move_idx[i]], NULL);
            cr_table_add_column_move(out, &sh);
        }
    }
    for (size_t c = 0; c < f->tbl->n_cols; c++) {
        if (moving[c]) continue;
        if (pos == CR_RELOCATE_BEFORE && (ptrdiff_t)c == anchor_idx) {
            for (size_t i = 0; i < n_cols; i++) {
                CrColumn sh;
                cr_column_share(&sh, &f->tbl->cols[move_idx[i]], NULL);
                cr_table_add_column_move(out, &sh);
            }
        }
        CrColumn sh;
        cr_column_share(&sh, &f->tbl->cols[c], NULL);
        cr_table_add_column_move(out, &sh);
        if (pos == CR_RELOCATE_AFTER && (ptrdiff_t)c == anchor_idx) {
            for (size_t i = 0; i < n_cols; i++) {
                CrColumn msh;
                cr_column_share(&msh, &f->tbl->cols[move_idx[i]], NULL);
                cr_table_add_column_move(out, &msh);
            }
        }
    }

    free(moving);
    free(move_idx);
    cr_table_release(f->tbl);
    f->tbl = out;
    return true;
}

static bool apply_slice(CrExecFrame *f, size_t offset, size_t count,
                        bool is_tail, CrError *err) {
    size_t n_in = f->sel ? f->sel_len : f->tbl->n_rows;
    if (is_tail) offset = (count >= n_in) ? 0u : (n_in - count);
    if (offset >= n_in) {
        count = 0;
        offset = n_in;
    } else if (offset + count > n_in) {
        count = n_in - offset;
    }

    uint32_t *new_sel = (uint32_t *)cr_aligned_alloc(
        CR_SIMD_ALIGN, (count > 0 ? count : 1u) * sizeof(uint32_t));
    if (!new_sel) {
        cr_error_set(err, CR_ERR_OOM, "Out of memory");
        return false;
    }
    if (f->sel) {
        if (count > 0) memcpy(new_sel, f->sel + offset, count * sizeof(uint32_t));
    } else {
        for (size_t i = 0; i < count; i++) new_sel[i] = (uint32_t)(offset + i);
    }
    cr_aligned_free(f->sel);
    f->sel = new_sel;
    f->sel_len = count;
    return true;
}

static bool is_fusible_mut_expr(const CrExpr *e, CrExpr *const *all_muts,
                                size_t n_muts) {
    if (!e) return false;
    if (e->kind == CR_EXPR_ALIAS) e = e->lhs;
    if (!e ||
        (e->kind != CR_EXPR_ADD && e->kind != CR_EXPR_SUB &&
         e->kind != CR_EXPR_MUL && e->kind != CR_EXPR_DIV) ||
        !e->lhs || e->lhs->kind != CR_EXPR_COL || !e->rhs) {
        return false;
    }
    for (size_t m = 0; m < n_muts; m++) {
        if (all_muts[m]->name && e->lhs->name &&
            strcmp(all_muts[m]->name, e->lhs->name) == 0) {
            return false;
        }
    }
    if (e->rhs->kind == CR_EXPR_LIT_F64 || e->rhs->kind == CR_EXPR_LIT_I64) {
        return true;
    }
    if (e->rhs->kind == CR_EXPR_COL && e->rhs->name) {
        for (size_t m = 0; m < n_muts; m++) {
            if (all_muts[m]->name &&
                strcmp(all_muts[m]->name, e->rhs->name) == 0) {
                return false;
            }
        }
        return true;
    }
    return false;
}

static bool col_is_nonnull_num(const CrTable *tbl, const char *name) {
    ptrdiff_t idx = cr_table_find_col(tbl, name);
    if (idx < 0) return false;
    const CrColumn *c = &tbl->cols[idx];
    return !c->validity &&
           (c->dtype == CR_TYPE_F64 || c->dtype == CR_TYPE_I64);
}

static bool can_bind_expr_runtime(const CrTable *tbl, const CrExpr *e) {
    if (!e) return false;
    if (e->kind == CR_EXPR_ALIAS) e = e->lhs;
    if (!e || !e->lhs || !e->rhs) return false;
    if (!col_is_nonnull_num(tbl, e->lhs->name)) return false;
    if (e->rhs->kind == CR_EXPR_COL) {
        return col_is_nonnull_num(tbl, e->rhs->name);
    }
    return true;
}

static bool execute_plan_frame(const CrPlanNode *node, CrExecFrame *out_frame,
                               CrError *err) {
    if (!node) {
        cr_error_set(err, CR_ERR_INVALID_ARG, "Empty plan");
        return false;
    }
    if (node->kind == CR_PLAN_SCAN_TABLE) {
        memset(out_frame, 0, sizeof(*out_frame));
        out_frame->tbl = cr_table_retain(node->source_table);
        out_frame->sel = NULL;
        out_frame->sel_len = out_frame->tbl->n_rows;
        return true;
    }
    if (node->kind == CR_PLAN_SCAN_CSV || node->kind == CR_PLAN_SCAN_PARQUET ||
        node->kind == CR_PLAN_SCAN_SQLITE ||
        node->kind == CR_PLAN_SCAN_POSTGRES ||
        node->kind == CR_PLAN_SCAN_XLSX) {
        CrTable *loaded = NULL;
        if (node->kind == CR_PLAN_SCAN_CSV) {
            loaded = cr_io_read_csv(node->io_path, node->csv_opts, err);
        } else if (node->kind == CR_PLAN_SCAN_PARQUET) {
            loaded = cr_io_read_parquet(node->io_path, node->pq_read_opts, err);
        } else if (node->kind == CR_PLAN_SCAN_SQLITE) {
            loaded = cr_io_read_sqlite(node->io_path, node->io_sub, err);
        } else if (node->kind == CR_PLAN_SCAN_POSTGRES) {
            loaded = cr_io_read_postgres(node->io_path, node->io_sub, err);
        } else {
            loaded = cr_io_read_xlsx(node->io_path, node->io_sub,
                                     node->xlsx_no_header, err);
        }
        if (!loaded) return false;
        memset(out_frame, 0, sizeof(*out_frame));
        out_frame->tbl = loaded;
        out_frame->sel = NULL;
        out_frame->sel_len = loaded->n_rows;
        return true;
    }

    if (node->kind == CR_PLAN_FILTER && node->input &&
        node->input->kind == CR_PLAN_SCAN_PARQUET && node->predicate) {
        CrTable *filtered = cr_io_read_parquet_filtered(
            node->input->io_path, node->input->pq_read_opts, node->predicate,
            err);
        if (!filtered) return false;
        memset(out_frame, 0, sizeof(*out_frame));
        out_frame->tbl = filtered;
        out_frame->sel = NULL;
        out_frame->sel_len = filtered->n_rows;
        return true;
    }

    /* Fuse MUTATE -> [GROUP_BY] -> SUMMARISE directly without materializing mutated col */
    if (node->kind == CR_PLAN_SUMMARISE && node->input) {
        const CrPlanNode *gby =
            (node->input->kind == CR_PLAN_GROUP_BY) ? node->input : NULL;
        const CrPlanNode *mut = gby ? gby->input : node->input;
        if (mut && mut->kind == CR_PLAN_MUTATE && mut->n_exprs > 0 &&
            mut->input) {
            bool fusible = true;
            for (size_t i = 0; i < mut->n_exprs; i++) {
                if (cr_expr_has_window(mut->exprs[i])) {
                    fusible = false;
                    break;
                }
            }
            if (fusible && gby) {
                for (size_t g = 0; g < gby->n_cols; g++) {
                    for (size_t m = 0; m < mut->n_exprs; m++) {
                        if (mut->exprs[m]->name &&
                            strcmp(gby->col_names[g], mut->exprs[m]->name) == 0) {
                            fusible = false;
                            break;
                        }
                    }
                    if (!fusible) break;
                }
            }
            const CrExpr **agg_exprs =
                fusible ? (const CrExpr **)calloc(node->n_aggs, sizeof(CrExpr *))
                        : NULL;
            if (fusible && agg_exprs) {
                bool any_fused = false;
                for (size_t a = 0; a < node->n_aggs; a++) {
                    const CrAgg *ag = &node->aggs[a];
                    if (ag->kind == CR_AGG_COUNT) continue;
                    if (ag->kind == CR_AGG_N_DISTINCT ||
                        ag->kind == CR_AGG_MEDIAN ||
                        ag->kind == CR_AGG_QUANTILE) {
                        fusible = false;
                        break;
                    }
                    for (size_t m = mut->n_exprs; m > 0; m--) {
                        if (mut->exprs[m - 1u]->name && ag->col_name &&
                            strcmp(mut->exprs[m - 1u]->name, ag->col_name) == 0) {
                            if (!is_fusible_mut_expr(mut->exprs[m - 1u],
                                                     mut->exprs,
                                                     mut->n_exprs)) {
                                fusible = false;
                            } else {
                                agg_exprs[a] = mut->exprs[m - 1u];
                                any_fused = true;
                            }
                            break;
                        }
                    }
                    if (!fusible) break;
                }
                if (fusible && any_fused) {
                    CrExecFrame base_f;
                    if (!execute_plan_frame(mut->input, &base_f, err)) {
                        free(agg_exprs);
                        return false;
                    }
                    bool rt_ok = (base_f.n_group_cols == 0 || gby != NULL);
                    if (rt_ok && gby) {
                        for (size_t g = 0; g < gby->n_cols; g++) {
                            if (cr_table_find_col(base_f.tbl, gby->col_names[g]) <
                                0) {
                                rt_ok = false;
                                break;
                            }
                        }
                    }
                    for (size_t a = 0; rt_ok && a < node->n_aggs; a++) {
                        if (agg_exprs[a] &&
                            !can_bind_expr_runtime(base_f.tbl, agg_exprs[a])) {
                            rt_ok = false;
                        }
                    }
                    if (rt_ok) {
                        size_t ng = gby ? gby->n_cols : base_f.n_group_cols;
                        char *const *gcols =
                            gby ? (char *const *)gby->col_names : base_f.group_cols;
                        CrTable *res = cr_exec_summarise_fused(
                            base_f.tbl, base_f.sel, base_f.sel_len, ng, gcols,
                            node->n_aggs, node->aggs, agg_exprs, err);
                        free(agg_exprs);
                        if (!res) {
                            frame_destroy(&base_f);
                            return false;
                        }
                        memset(out_frame, 0, sizeof(*out_frame));
                        out_frame->tbl = res;
                        out_frame->sel_len = res->n_rows;
                        frame_destroy(&base_f);
                        return true;
                    }
                    /* Runtime type mismatch fallback: apply mutate normally */
                    bool ok_fb = apply_mutate(
                        &base_f, false, mut->n_exprs, mut->exprs,
                        mut->n_mutate_keep, mut->mutate_keep_cols, err);
                    if (ok_fb && gby) {
                        frame_set_groups(&base_f, gby->n_cols, gby->col_names);
                    }
                    if (ok_fb) {
                        CrTable *res = cr_exec_summarise_sel(
                            base_f.tbl, base_f.sel, base_f.sel_len,
                            base_f.n_group_cols, base_f.group_cols, node->n_aggs,
                            node->aggs, err);
                        ok_fb = (res != NULL);
                        if (ok_fb) {
                            cr_table_release(base_f.tbl);
                            base_f.tbl = res;
                            cr_aligned_free(base_f.sel);
                            base_f.sel = NULL;
                            base_f.sel_len = res->n_rows;
                            frame_set_groups(&base_f, 0, NULL);
                        }
                    }
                    free(agg_exprs);
                    if (!ok_fb) {
                        frame_destroy(&base_f);
                        return false;
                    }
                    *out_frame = base_f;
                    return true;
                }
            }
            free(agg_exprs);
        }
    }

    CrExecFrame f;
    if (!execute_plan_frame(node->input, &f, err)) return false;

    bool ok = true;
    switch (node->kind) {
        case CR_PLAN_FILTER:
            ok = apply_filter(&f, node->predicate, err);
            break;
        case CR_PLAN_DROP_NA:
            ok = apply_drop_na(&f, node->n_cols, node->col_names, err);
            break;
        case CR_PLAN_FILL_NA:
            ok = apply_fill_na(&f, node->n_exprs, node->exprs, err);
            break;
        case CR_PLAN_SELECT:
            ok = apply_select(&f, node->n_cols, node->col_names, err);
            break;
        case CR_PLAN_SELECT_MATCH:
            ok = apply_select_match(&f, node->sel_pred_kind, node->sel_pattern,
                                    err);
            break;
        case CR_PLAN_RENAME:
            ok = apply_rename(&f, node->n_renames, node->old_names,
                              node->new_names, err);
            break;
        case CR_PLAN_RELOCATE:
            ok = apply_relocate(&f, node->n_cols, node->col_names,
                                node->reloc_pos, node->reloc_anchor, err);
            break;
        case CR_PLAN_MUTATE:
            ok = apply_mutate(&f, false, node->n_exprs, node->exprs,
                              node->n_mutate_keep, node->mutate_keep_cols, err);
            break;
        case CR_PLAN_TRANSMUTE:
            ok = apply_mutate(&f, true, node->n_exprs, node->exprs, 0u, NULL,
                              err);
            break;
        case CR_PLAN_SLICE:
            ok = apply_slice(&f, node->slice_offset, node->slice_count, false,
                             err);
            break;
        case CR_PLAN_TAIL:
            ok = apply_slice(&f, 0u, node->slice_count, true, err);
            break;
        case CR_PLAN_GROUP_BY:
            for (size_t i = 0; i < node->n_cols; i++) {
                if (cr_table_find_col(f.tbl, node->col_names[i]) < 0) {
                    cr_error_set(err, CR_ERR_NOT_FOUND,
                                 "Group column '%s' not found",
                                 node->col_names[i]);
                    ok = false;
                    break;
                }
            }
            if (ok) frame_set_groups(&f, node->n_cols, node->col_names);
            break;
        case CR_PLAN_UNGROUP:
            frame_set_groups(&f, 0, NULL);
            break;
        case CR_PLAN_DISTINCT:
            ok = frame_materialize(&f, err);
            if (ok) {
                CrTable *res = cr_exec_distinct(f.tbl, node->n_cols,
                                                node->col_names, err);
                ok = (res != NULL);
                if (ok) {
                    cr_table_release(f.tbl);
                    f.tbl = res;
                    f.sel_len = res->n_rows;
                }
            }
            break;
        case CR_PLAN_ARRANGE:
            ok = frame_materialize(&f, err);
            if (ok) {
                CrTable *res =
                    cr_exec_arrange(f.tbl, node->n_keys, node->sort_keys, err);
                ok = (res != NULL);
                if (ok) {
                    cr_table_release(f.tbl);
                    f.tbl = res;
                    f.sel_len = res->n_rows;
                }
            }
            break;
        case CR_PLAN_SUMMARISE: {
            CrTable *res = cr_exec_summarise_sel(
                f.tbl, f.sel, f.sel_len, f.n_group_cols, f.group_cols,
                node->n_aggs, node->aggs, err);
            ok = (res != NULL);
            if (ok) {
                cr_table_release(f.tbl);
                f.tbl = res;
                cr_aligned_free(f.sel);
                f.sel = NULL;
                f.sel_len = res->n_rows;
                frame_set_groups(&f, 0, NULL);
            }
            break;
        }
        case CR_PLAN_PIVOT_LONGER:
            ok = frame_materialize(&f, err);
            if (ok) {
                CrTable *res = cr_exec_pivot_longer(
                    f.tbl, node->n_cols, node->col_names, node->names_to,
                    node->values_to, err);
                ok = (res != NULL);
                if (ok) {
                    cr_table_release(f.tbl);
                    f.tbl = res;
                    f.sel_len = res->n_rows;
                }
            }
            break;
        case CR_PLAN_PIVOT_WIDER:
            ok = frame_materialize(&f, err);
            if (ok) {
                CrTable *res = cr_exec_pivot_wider(
                    f.tbl, node->names_from, node->values_from,
                    &node->wider_opts, err);
                ok = (res != NULL);
                if (ok) {
                    cr_table_release(f.tbl);
                    f.tbl = res;
                    f.sel_len = res->n_rows;
                }
            }
            break;
        case CR_PLAN_JOIN: {
            ok = frame_materialize(&f, err);
            if (ok) {
                CrExecFrame rf;
                if (!execute_plan_frame(node->right, &rf, err)) {
                    ok = false;
                } else {
                    if (!frame_materialize(&rf, err)) {
                        ok = false;
                    } else {
                        CrTable *res = cr_exec_join(
                            f.tbl, rf.tbl, node->join_kind, node->n_join_keys,
                            node->join_left_keys, node->join_right_keys, err);
                        ok = (res != NULL);
                        if (ok) {
                            cr_table_release(f.tbl);
                            f.tbl = res;
                            f.sel_len = res->n_rows;
                        }
                    }
                    frame_destroy(&rf);
                }
            }
            break;
        }
        default:
            cr_error_set(err, CR_ERR_INTERNAL, "Unknown plan node");
            ok = false;
            break;
    }

    if (!ok) {
        frame_destroy(&f);
        return false;
    }
    *out_frame = f;
    return true;
}

static CrTable *df_eval_optimized(CrPlanNode *plan, CrError *err) {
    CrPlanNode *opt = cr_plan_optimize(plan);
    CrExecFrame f;
    CrTable *result = NULL;
    if (execute_plan_frame(opt ? opt : plan, &f, err)) {
        if (frame_materialize(&f, err)) {
            result = cr_table_retain(f.tbl);
        }
        frame_destroy(&f);
    }
    cr_plan_release(opt);
    return result;
}

static CrTable *df_collect(void) {
    CrDf *self = df_self();
    CrTable *result = NULL;
    if (self->err.code == CR_OK) {
        CrError err;
        cr_error_clear(&err);
        result = df_eval_optimized(self->plan, &err);
        if (!result) {
            cr_set_last_error(err.code, "%s", err.message);
            if (self->chain.refs > 0) self->err = err;
        }
    } else {
        cr_set_last_error(self->err.code, "%s", self->err.message);
    }
    cr_chain_pop(CR_CHAIN_TYPE_DF);
    cr_chain_consume_temp(self);
    return result;
}

static CrStatus df_finish_sink(CrDf *self, CrStatus st, const CrError *err) {
    if (st != CR_OK && err) {
        cr_set_last_error(st, "%s", err->message);
        if (self->chain.refs > 0) self->err = *err;
    }
    cr_chain_pop(CR_CHAIN_TYPE_DF);
    cr_chain_consume_temp(self);
    return st;
}

static CrStatus df_write_csv(const char *path, CrCsvOpts opts) {
    CrDf *self = df_self();
    CrError err;
    cr_error_clear(&err);
    if (self->err.code != CR_OK)
        return df_finish_sink(self, self->err.code, &self->err);
    CrTable *t = df_eval_optimized(self->plan, &err);
    if (!t) return df_finish_sink(self, err.code, &err);
    CrStatus st = cr_io_write_csv(t, path, opts, &err);
    cr_table_release(t);
    return df_finish_sink(self, st, &err);
}

static CrStatus df_write_parquet(const char *path, CrParquetWriteOpts opts) {
    CrDf *self = df_self();
    CrError err;
    cr_error_clear(&err);
    if (self->err.code != CR_OK)
        return df_finish_sink(self, self->err.code, &self->err);
    CrTable *t = df_eval_optimized(self->plan, &err);
    if (!t) return df_finish_sink(self, err.code, &err);
    CrStatus st = cr_io_write_parquet(t, path, opts, &err);
    cr_table_release(t);
    return df_finish_sink(self, st, &err);
}

static CrStatus df_write_sqlite(const char *db_path, const char *table_name,
                                bool replace) {
    CrDf *self = df_self();
    CrError err;
    cr_error_clear(&err);
    if (self->err.code != CR_OK)
        return df_finish_sink(self, self->err.code, &self->err);
    CrTable *t = df_eval_optimized(self->plan, &err);
    if (!t) return df_finish_sink(self, err.code, &err);
    CrStatus st = cr_io_write_sqlite(t, db_path, table_name, replace, &err);
    cr_table_release(t);
    return df_finish_sink(self, st, &err);
}

static CrStatus df_write_postgres(const char *conninfo, const char *table_name,
                                  bool truncate_first) {
    CrDf *self = df_self();
    CrError err;
    cr_error_clear(&err);
    if (self->err.code != CR_OK)
        return df_finish_sink(self, self->err.code, &self->err);
    CrTable *t = df_eval_optimized(self->plan, &err);
    if (!t) return df_finish_sink(self, err.code, &err);
    CrStatus st =
        cr_io_write_postgres(t, conninfo, table_name, truncate_first, &err);
    cr_table_release(t);
    return df_finish_sink(self, st, &err);
}

static CrStatus df_write_xlsx(const char *path, const char *sheet_name) {
    CrDf *self = df_self();
    CrError err;
    cr_error_clear(&err);
    if (self->err.code != CR_OK)
        return df_finish_sink(self, self->err.code, &self->err);
    CrTable *t = df_eval_optimized(self->plan, &err);
    if (!t) return df_finish_sink(self, err.code, &err);
    CrStatus st = cr_io_write_xlsx(t, path, sheet_name, &err);
    cr_table_release(t);
    return df_finish_sink(self, st, &err);
}

CrDf *cr_df_from_table(CrTable *tbl) {
    if (!tbl) {
        CrError err;
        cr_error_set(&err, CR_ERR_INVALID_ARG, "Table cannot be NULL");
        return df_alloc(NULL, &err);
    }
    CrPlanNode *scan = cr_plan_create(CR_PLAN_SCAN_TABLE, NULL);
    if (!scan) {
        CrError err;
        cr_error_set(&err, CR_ERR_OOM, "Out of memory");
        return df_alloc(NULL, &err);
    }
    scan->source_table = cr_table_retain(tbl);
    CrDf *df = df_alloc(scan, NULL);
    if (!df) cr_plan_release(scan);
    return df;
}

CrDf *cr_df_read_csv(const char *path, CrCsvOpts opts) {
    if (!path) {
        CrError err;
        cr_error_set(&err, CR_ERR_INVALID_ARG, "CSV path cannot be NULL");
        return df_alloc(NULL, &err);
    }
    CrPlanNode *scan = cr_plan_create(CR_PLAN_SCAN_CSV, NULL);
    if (!scan) {
        CrError err;
        cr_error_set(&err, CR_ERR_OOM, "Out of memory");
        return df_alloc(NULL, &err);
    }
    scan->io_path = cr_dup_cstr(path);
    scan->csv_opts = opts;
    if (opts.na_string) {
        scan->csv_na = cr_dup_cstr(opts.na_string);
        scan->csv_opts.na_string = scan->csv_na;
    }
    if (opts.n_schema_cols > 0 && opts.schema_names && opts.schema_types) {
        scan->csv_schema_names =
            (char **)calloc(opts.n_schema_cols, sizeof(char *));
        scan->csv_schema_types =
            (CrDType *)calloc(opts.n_schema_cols, sizeof(CrDType));
        for (size_t i = 0; i < opts.n_schema_cols; i++) {
            scan->csv_schema_names[i] = cr_dup_cstr(opts.schema_names[i]);
            scan->csv_schema_types[i] = opts.schema_types[i];
        }
        scan->csv_opts.schema_names =
            (const char *const *)scan->csv_schema_names;
        scan->csv_opts.schema_types = scan->csv_schema_types;
    }
    CrDf *df = df_alloc(scan, NULL);
    if (!df) cr_plan_release(scan);
    return df;
}

CrDf *cr_df_read_parquet(const char *path, CrParquetReadOpts opts) {
    if (!path) {
        CrError err;
        cr_error_set(&err, CR_ERR_INVALID_ARG, "Parquet path cannot be NULL");
        return df_alloc(NULL, &err);
    }
    CrPlanNode *scan = cr_plan_create(CR_PLAN_SCAN_PARQUET, NULL);
    if (!scan) {
        CrError err;
        cr_error_set(&err, CR_ERR_OOM, "Out of memory");
        return df_alloc(NULL, &err);
    }
    scan->io_path = cr_dup_cstr(path);
    scan->pq_read_opts = opts;
    if (opts.n_proj_cols > 0 && opts.proj_cols) {
        scan->pq_proj_names =
            (char **)calloc(opts.n_proj_cols, sizeof(char *));
        for (size_t i = 0; i < opts.n_proj_cols; i++) {
            scan->pq_proj_names[i] = cr_dup_cstr(opts.proj_cols[i]);
        }
        scan->pq_read_opts.proj_cols =
            (const char *const *)scan->pq_proj_names;
    }
    CrDf *df = df_alloc(scan, NULL);
    if (!df) cr_plan_release(scan);
    return df;
}

CrDf *cr_df_read_sqlite(const char *db_path, const char *query_or_table) {
    if (!db_path || !query_or_table) {
        CrError err;
        cr_error_set(&err, CR_ERR_INVALID_ARG, "SQLite args cannot be NULL");
        return df_alloc(NULL, &err);
    }
    CrPlanNode *scan = cr_plan_create(CR_PLAN_SCAN_SQLITE, NULL);
    if (!scan) {
        CrError err;
        cr_error_set(&err, CR_ERR_OOM, "Out of memory");
        return df_alloc(NULL, &err);
    }
    scan->io_path = cr_dup_cstr(db_path);
    scan->io_sub = cr_dup_cstr(query_or_table);
    CrDf *df = df_alloc(scan, NULL);
    if (!df) cr_plan_release(scan);
    return df;
}

CrDf *cr_df_read_postgres(const char *conninfo, const char *query_or_table) {
    if (!conninfo || !query_or_table) {
        CrError err;
        cr_error_set(&err, CR_ERR_INVALID_ARG, "Postgres args cannot be NULL");
        return df_alloc(NULL, &err);
    }
    CrPlanNode *scan = cr_plan_create(CR_PLAN_SCAN_POSTGRES, NULL);
    if (!scan) {
        CrError err;
        cr_error_set(&err, CR_ERR_OOM, "Out of memory");
        return df_alloc(NULL, &err);
    }
    scan->io_path = cr_dup_cstr(conninfo);
    scan->io_sub = cr_dup_cstr(query_or_table);
    CrDf *df = df_alloc(scan, NULL);
    if (!df) cr_plan_release(scan);
    return df;
}

CrDf *cr_df_read_xlsx(const char *path, const char *sheet_name,
                      bool no_header) {
    if (!path) {
        CrError err;
        cr_error_set(&err, CR_ERR_INVALID_ARG, "xlsx path cannot be NULL");
        return df_alloc(NULL, &err);
    }
    CrPlanNode *scan = cr_plan_create(CR_PLAN_SCAN_XLSX, NULL);
    if (!scan) {
        CrError err;
        cr_error_set(&err, CR_ERR_OOM, "Out of memory");
        return df_alloc(NULL, &err);
    }
    scan->io_path = cr_dup_cstr(path);
    if (sheet_name) scan->io_sub = cr_dup_cstr(sheet_name);
    scan->xlsx_no_header = no_header;
    CrDf *df = df_alloc(scan, NULL);
    if (!df) cr_plan_release(scan);
    return df;
}

CrDf *cr_df_bind(CrDf *df) {
    return (CrDf *)cr_chain_bind(df, CR_CHAIN_TYPE_DF);
}

void cr_df_release(CrDf *df) { cr_chain_release(df); }

void cr_df_cleanup_ptr(CrDf **df) {
    if (df && *df) {
        cr_chain_release(*df);
        *df = NULL;
    }
}
