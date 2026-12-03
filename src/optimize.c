#define _POSIX_C_SOURCE 200809L
#include "plan_internal.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct StrSet {
    char **items;
    size_t len;
    size_t cap;
    bool all; /* true => universe / unknown column set */
} StrSet;

static void ss_init_all(StrSet *s) {
    s->items = NULL;
    s->len = 0;
    s->cap = 0;
    s->all = true;
}

static void ss_init_empty(StrSet *s) {
    s->items = NULL;
    s->len = 0;
    s->cap = 0;
    s->all = false;
}

static void ss_destroy(StrSet *s) {
    for (size_t i = 0; i < s->len; i++) free(s->items[i]);
    free(s->items);
    s->items = NULL;
    s->len = 0;
    s->cap = 0;
}

static bool ss_contains(const StrSet *s, const char *name) {
    if (s->all) return true;
    for (size_t i = 0; i < s->len; i++) {
        if (strcmp(s->items[i], name) == 0) return true;
    }
    return false;
}

static void ss_add(StrSet *s, const char *name) {
    if (s->all || !name) return;
    if (ss_contains(s, name)) return;
    if (s->len == s->cap) {
        size_t nc = s->cap ? s->cap * 2u : 16u;
        char **ni = (char **)realloc(s->items, nc * sizeof(char *));
        if (!ni) return;
        s->items = ni;
        s->cap = nc;
    }
    s->items[s->len++] = cr_dup_cstr(name);
}

static void ss_remove(StrSet *s, const char *name) {
    if (s->all || !name) return;
    for (size_t i = 0; i < s->len; i++) {
        if (strcmp(s->items[i], name) == 0) {
            free(s->items[i]);
            s->items[i] = s->items[--s->len];
            return;
        }
    }
}

static void collect_expr_cols(const CrExpr *e, StrSet *out) {
    if (!e || out->all) return;
    if (e->kind == CR_EXPR_COL && e->name) {
        ss_add(out, e->name);
    }
    collect_expr_cols(e->lhs, out);
    collect_expr_cols(e->rhs, out);
}

static CrExpr *rewrite_expr_rename(const CrExpr *e, size_t n_renames,
                                   char *const *old_names,
                                   char *const *new_names) {
    if (!e) return NULL;
    if (e->kind == CR_EXPR_COL && e->name) {
        const char *mapped = e->name;
        for (size_t i = 0; i < n_renames; i++) {
            if (strcmp(e->name, new_names[i]) == 0) {
                mapped = old_names[i];
                break;
            }
        }
        return cr_col(mapped);
    }
    CrExpr *nl = e->lhs ? rewrite_expr_rename(e->lhs, n_renames, old_names,
                                              new_names)
                        : NULL;
    CrExpr *nr = e->rhs ? rewrite_expr_rename(e->rhs, n_renames, old_names,
                                              new_names)
                        : NULL;
    switch (e->kind) {
        case CR_EXPR_ALIAS: return cr_as(e->name, nl);
        case CR_EXPR_NOT: return cr_not(nl);
        case CR_EXPR_IS_NA: return cr_is_na(nl);
        case CR_EXPR_COALESCE: return cr_coalesce(nl, nr);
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
        case CR_EXPR_LIT_I64: return cr_lit_i64(e->lit.i64);
        case CR_EXPR_LIT_F64: return cr_lit_f64(e->lit.f64);
        case CR_EXPR_LIT_BOOL: return cr_lit_bool(e->lit.b);
        case CR_EXPR_LIT_STR: return cr_lit_str(e->lit.str);
        default: return NULL;
    }
}

static CrPlanNode *clone_node_shallow(const CrPlanNode *src, CrPlanNode *new_in,
                                      CrPlanNode *new_right) {
    CrPlanNode *n = cr_plan_create(src->kind, new_in);
    if (!n) return NULL;
    if (new_right) n->right = cr_plan_retain(new_right);

    if (src->source_table) n->source_table = cr_table_retain(src->source_table);
    if (src->predicate) n->predicate = cr_expr_retain(src->predicate);

    if (src->n_cols > 0 && src->col_names) {
        n->n_cols = src->n_cols;
        n->col_names = (char **)calloc(src->n_cols, sizeof(char *));
        for (size_t i = 0; i < src->n_cols; i++)
            n->col_names[i] = cr_dup_cstr(src->col_names[i]);
    }
    n->sel_pred_kind = src->sel_pred_kind;
    if (src->sel_pattern) n->sel_pattern = cr_dup_cstr(src->sel_pattern);

    if (src->n_renames > 0) {
        n->n_renames = src->n_renames;
        n->old_names = (char **)calloc(src->n_renames, sizeof(char *));
        n->new_names = (char **)calloc(src->n_renames, sizeof(char *));
        for (size_t i = 0; i < src->n_renames; i++) {
            n->old_names[i] = cr_dup_cstr(src->old_names[i]);
            n->new_names[i] = cr_dup_cstr(src->new_names[i]);
        }
    }
    n->reloc_pos = src->reloc_pos;
    if (src->reloc_anchor) n->reloc_anchor = cr_dup_cstr(src->reloc_anchor);

    if (src->n_exprs > 0 && src->exprs) {
        n->n_exprs = src->n_exprs;
        n->exprs = (CrExpr **)calloc(src->n_exprs, sizeof(CrExpr *));
        for (size_t i = 0; i < src->n_exprs; i++)
            n->exprs[i] = cr_expr_retain(src->exprs[i]);
    }
    if (src->n_mutate_keep > 0 && src->mutate_keep_cols) {
        n->n_mutate_keep = src->n_mutate_keep;
        n->mutate_keep_cols = (char **)calloc(src->n_mutate_keep, sizeof(char *));
        for (size_t i = 0; i < src->n_mutate_keep; i++)
            n->mutate_keep_cols[i] = cr_dup_cstr(src->mutate_keep_cols[i]);
    }
    n->slice_offset = src->slice_offset;
    n->slice_count = src->slice_count;

    if (src->n_keys > 0) {
        n->n_keys = src->n_keys;
        n->sort_keys = (CrSortKey *)calloc(src->n_keys, sizeof(CrSortKey));
        n->sort_key_names = (char **)calloc(src->n_keys, sizeof(char *));
        for (size_t i = 0; i < src->n_keys; i++) {
            n->sort_keys[i] = src->sort_keys[i];
            n->sort_key_names[i] = cr_dup_cstr(src->sort_key_names[i]);
            n->sort_keys[i].col_name = n->sort_key_names[i];
        }
    }
    if (src->n_aggs > 0) {
        n->n_aggs = src->n_aggs;
        n->aggs = (CrAgg *)calloc(src->n_aggs, sizeof(CrAgg));
        n->agg_col_names = (char **)calloc(src->n_aggs, sizeof(char *));
        n->agg_out_names = (char **)calloc(src->n_aggs, sizeof(char *));
        for (size_t i = 0; i < src->n_aggs; i++) {
            n->aggs[i] = src->aggs[i];
            if (src->agg_col_names[i]) {
                n->agg_col_names[i] = cr_dup_cstr(src->agg_col_names[i]);
                n->aggs[i].col_name = n->agg_col_names[i];
            }
            n->agg_out_names[i] = cr_dup_cstr(src->agg_out_names[i]);
            n->aggs[i].out_name = n->agg_out_names[i];
        }
    }

    if (src->names_to) n->names_to = cr_dup_cstr(src->names_to);
    if (src->values_to) n->values_to = cr_dup_cstr(src->values_to);
    if (src->names_from) n->names_from = cr_dup_cstr(src->names_from);
    if (src->values_from) n->values_from = cr_dup_cstr(src->values_from);
    n->wider_opts = src->wider_opts;
    if (src->wider_fill_str) {
        n->wider_fill_str = cr_dup_cstr(src->wider_fill_str);
        n->wider_opts.fill_str = n->wider_fill_str;
    }

    if (src->io_path) n->io_path = cr_dup_cstr(src->io_path);
    if (src->io_sub) n->io_sub = cr_dup_cstr(src->io_sub);
    n->csv_opts = src->csv_opts;
    if (src->csv_na) {
        n->csv_na = cr_dup_cstr(src->csv_na);
        n->csv_opts.na_string = n->csv_na;
    }
    if (src->csv_opts.n_schema_cols > 0) {
        size_t sc = src->csv_opts.n_schema_cols;
        n->csv_schema_names = (char **)calloc(sc, sizeof(char *));
        n->csv_schema_types = (CrDType *)calloc(sc, sizeof(CrDType));
        for (size_t i = 0; i < sc; i++) {
            n->csv_schema_names[i] = cr_dup_cstr(src->csv_schema_names[i]);
            n->csv_schema_types[i] = src->csv_schema_types[i];
        }
        n->csv_opts.schema_names = (const char *const *)n->csv_schema_names;
        n->csv_opts.schema_types = n->csv_schema_types;
    }
    n->pq_read_opts = src->pq_read_opts;
    if (src->pq_read_opts.n_proj_cols > 0 && src->pq_proj_names) {
        size_t pc = src->pq_read_opts.n_proj_cols;
        n->pq_proj_names = (char **)calloc(pc, sizeof(char *));
        for (size_t i = 0; i < pc; i++)
            n->pq_proj_names[i] = cr_dup_cstr(src->pq_proj_names[i]);
        n->pq_read_opts.proj_cols = (const char *const *)n->pq_proj_names;
    }
    if (src->pq_pushdown_pred) {
        n->pq_pushdown_pred = cr_expr_retain(src->pq_pushdown_pred);
        n->pq_read_opts.pushdown_pred = n->pq_pushdown_pred;
    }
    n->xlsx_no_header = src->xlsx_no_header;

    n->join_kind = src->join_kind;
    if (src->n_join_keys > 0) {
        n->n_join_keys = src->n_join_keys;
        n->join_left_keys = (char **)calloc(src->n_join_keys, sizeof(char *));
        n->join_right_keys = (char **)calloc(src->n_join_keys, sizeof(char *));
        for (size_t i = 0; i < src->n_join_keys; i++) {
            n->join_left_keys[i] = cr_dup_cstr(src->join_left_keys[i]);
            n->join_right_keys[i] = cr_dup_cstr(src->join_right_keys[i]);
        }
    }
    return n;
}

static bool pred_touches_mutate(const CrExpr *pred, const CrPlanNode *mut) {
    StrSet pcols;
    ss_init_empty(&pcols);
    collect_expr_cols(pred, &pcols);
    bool touches = false;
    for (size_t e = 0; e < mut->n_exprs; e++) {
        if (mut->exprs[e]->name && ss_contains(&pcols, mut->exprs[e]->name)) {
            touches = true;
            break;
        }
    }
    ss_destroy(&pcols);
    return touches;
}

/* Pass 1 & 2: Constant fold + algebraic pushdowns */
static CrPlanNode *opt_rewrite(const CrPlanNode *node) {
    if (!node) return NULL;
    CrPlanNode *in = node->input ? opt_rewrite(node->input) : NULL;
    CrPlanNode *rt = node->right ? opt_rewrite(node->right) : NULL;

    CrPlanNode *cur = clone_node_shallow(node, in, rt);
    cr_plan_release(in);
    cr_plan_release(rt);
    if (!cur) return NULL;

    /* Constant fold expressions */
    if (cur->predicate) {
        CrExpr *folded = cr_expr_fold_constants(cur->predicate);
        if (folded) {
            cr_expr_release(cur->predicate);
            cur->predicate = cr_expr_retain(folded);
        }
    }
    for (size_t i = 0; i < cur->n_exprs; i++) {
        CrExpr *folded = cr_expr_fold_constants(cur->exprs[i]);
        if (folded) {
            cr_expr_release(cur->exprs[i]);
            cur->exprs[i] = cr_expr_retain(folded);
        }
    }

    /* Filter pushdown rules */
    if (cur->kind == CR_PLAN_FILTER && cur->input) {
        CrPlanNode *child = cur->input;

        /* Filter(Arrange(X)) -> Arrange(Filter(X)) */
        if (child->kind == CR_PLAN_ARRANGE) {
            CrPlanNode *pushed_f =
                clone_node_shallow(cur, child->input, NULL);
            CrPlanNode *opt_f = opt_rewrite(pushed_f);
            cr_plan_release(pushed_f);
            CrPlanNode *arr = clone_node_shallow(child, opt_f, NULL);
            cr_plan_release(opt_f);
            cr_plan_release(cur);
            return arr;
        }

        /* Filter(Select(X)) -> Select(Filter(X)) */
        if (child->kind == CR_PLAN_SELECT) {
            CrPlanNode *pushed_f =
                clone_node_shallow(cur, child->input, NULL);
            CrPlanNode *opt_f = opt_rewrite(pushed_f);
            cr_plan_release(pushed_f);
            CrPlanNode *sel = clone_node_shallow(child, opt_f, NULL);
            cr_plan_release(opt_f);
            cr_plan_release(cur);
            return sel;
        }

        /* Filter(Relocate(X)) -> Relocate(Filter(X)) */
        if (child->kind == CR_PLAN_RELOCATE) {
            CrPlanNode *pushed_f =
                clone_node_shallow(cur, child->input, NULL);
            CrPlanNode *opt_f = opt_rewrite(pushed_f);
            cr_plan_release(pushed_f);
            CrPlanNode *rel = clone_node_shallow(child, opt_f, NULL);
            cr_plan_release(opt_f);
            cr_plan_release(cur);
            return rel;
        }

        /* Filter(Rename(X)) -> Rename(Filter(X, rewritten_pred)) */
        if (child->kind == CR_PLAN_RENAME) {
            CrPlanNode *pushed_f =
                clone_node_shallow(cur, child->input, NULL);
            CrExpr *rw = rewrite_expr_rename(cur->predicate, child->n_renames,
                                             child->old_names, child->new_names);
            if (rw) {
                cr_expr_release(pushed_f->predicate);
                pushed_f->predicate = cr_expr_retain(rw);
            }
            CrPlanNode *opt_f = opt_rewrite(pushed_f);
            cr_plan_release(pushed_f);
            CrPlanNode *ren = clone_node_shallow(child, opt_f, NULL);
            cr_plan_release(opt_f);
            cr_plan_release(cur);
            return ren;
        }

        /* Filter(Mutate(X)) -> Mutate(Filter(X)) if pred doesn't use mutated cols */
        if (child->kind == CR_PLAN_MUTATE &&
            !pred_touches_mutate(cur->predicate, child)) {
            CrPlanNode *pushed_f =
                clone_node_shallow(cur, child->input, NULL);
            CrPlanNode *opt_f = opt_rewrite(pushed_f);
            cr_plan_release(pushed_f);
            CrPlanNode *mut = clone_node_shallow(child, opt_f, NULL);
            cr_plan_release(opt_f);
            cr_plan_release(cur);
            return mut;
        }
    }

    return cur;
}

static bool expr_to_sql_where(const CrExpr *e, char *buf, size_t cap,
                              size_t *pos) {
    if (!e) return false;
    if (e->kind == CR_EXPR_AND || e->kind == CR_EXPR_OR) {
        size_t save = *pos;
        if (*pos + 2u >= cap) return false;
        buf[(*pos)++] = '(';
        if (!expr_to_sql_where(e->lhs, buf, cap, pos)) {
            *pos = save;
            return false;
        }
        int n = snprintf(buf + *pos, cap - *pos,
                         e->kind == CR_EXPR_AND ? " AND " : " OR ");
        if (n < 0 || *pos + (size_t)n >= cap) {
            *pos = save;
            return false;
        }
        *pos += (size_t)n;
        if (!expr_to_sql_where(e->rhs, buf, cap, pos) || *pos + 2u >= cap) {
            *pos = save;
            return false;
        }
        buf[(*pos)++] = ')';
        buf[*pos] = '\0';
        return true;
    }

    if ((e->kind == CR_EXPR_EQ || e->kind == CR_EXPR_NE ||
         e->kind == CR_EXPR_LT || e->kind == CR_EXPR_LE ||
         e->kind == CR_EXPR_GT || e->kind == CR_EXPR_GE) &&
        e->lhs && e->lhs->kind == CR_EXPR_COL && e->rhs) {
        const char *op = "=";
        if (e->kind == CR_EXPR_NE) op = "<>";
        else if (e->kind == CR_EXPR_LT) op = "<";
        else if (e->kind == CR_EXPR_LE) op = "<=";
        else if (e->kind == CR_EXPR_GT) op = ">";
        else if (e->kind == CR_EXPR_GE) op = ">=";

        const char *cname = e->lhs->name;
        if (strchr(cname, '"')) return false;

        int n = -1;
        if (e->rhs->kind == CR_EXPR_LIT_I64) {
            n = snprintf(buf + *pos, cap - *pos, "\"%s\" %s %lld", cname, op,
                         (long long)e->rhs->lit.i64);
        } else if (e->rhs->kind == CR_EXPR_LIT_F64) {
            n = snprintf(buf + *pos, cap - *pos, "\"%s\" %s %.15g", cname, op,
                         e->rhs->lit.f64);
        } else if (e->rhs->kind == CR_EXPR_LIT_STR &&
                   !strchr(e->rhs->lit.str, '\'')) {
            n = snprintf(buf + *pos, cap - *pos, "\"%s\" %s '%s'", cname, op,
                         e->rhs->lit.str);
        }
        if (n > 0 && *pos + (size_t)n < cap) {
            *pos += (size_t)n;
            return true;
        }
    }
    return false;
}

static bool is_bare_table_name(const char *s) {
    if (!s || !s[0]) return false;
    for (const char *p = s; *p; p++) {
        if (!isalnum((unsigned char)*p) && *p != '_') return false;
    }
    return true;
}

/* Pass 3 & 4: Top-down projection & predicate pushdown + dead mutate pruning */
static void pushdown_pass(CrPlanNode *node, const StrSet *needed,
                          const CrExpr *pushed_pred) {
    if (!node) return;

    /* Dead mutate / fill_na column pruning when needed set is known */
    if ((node->kind == CR_PLAN_MUTATE || node->kind == CR_PLAN_FILL_NA) &&
        !needed->all && node->n_exprs > 1u) {
        size_t keep_cnt = 0;
        for (size_t i = 0; i < node->n_exprs; i++) {
            if (ss_contains(needed, node->exprs[i]->name)) keep_cnt++;
        }
        if (keep_cnt > 0 && keep_cnt < node->n_exprs) {
            CrExpr **kept = (CrExpr **)calloc(keep_cnt, sizeof(CrExpr *));
            size_t k = 0;
            for (size_t i = 0; i < node->n_exprs; i++) {
                if (ss_contains(needed, node->exprs[i]->name)) {
                    kept[k++] = node->exprs[i];
                } else {
                    cr_expr_release(node->exprs[i]);
                }
            }
            free(node->exprs);
            node->exprs = kept;
            node->n_exprs = keep_cnt;
        }
    }

    if (node->kind == CR_PLAN_SCAN_PARQUET) {
        if (!needed->all && needed->len > 0 &&
            node->pq_read_opts.n_proj_cols == 0) {
            node->pq_proj_names = (char **)calloc(needed->len, sizeof(char *));
            if (node->pq_proj_names) {
                for (size_t i = 0; i < needed->len; i++) {
                    node->pq_proj_names[i] = cr_dup_cstr(needed->items[i]);
                }
                node->pq_read_opts.n_proj_cols = needed->len;
                node->pq_read_opts.proj_cols =
                    (const char *const *)node->pq_proj_names;
            }
        }
        if (pushed_pred && !node->pq_pushdown_pred) {
            node->pq_pushdown_pred = cr_expr_retain((CrExpr *)(uintptr_t)pushed_pred);
            node->pq_read_opts.pushdown_pred = node->pq_pushdown_pred;
        }
        return;
    }

    if ((node->kind == CR_PLAN_SCAN_SQLITE ||
         node->kind == CR_PLAN_SCAN_POSTGRES) &&
        is_bare_table_name(node->io_sub)) {
        char sql[4096];
        size_t pos = 0;
        pos += (size_t)snprintf(sql + pos, sizeof(sql) - pos, "SELECT ");
        if (!needed->all && needed->len > 0) {
            for (size_t i = 0; i < needed->len; i++) {
                pos += (size_t)snprintf(sql + pos, sizeof(sql) - pos,
                                        "%s\"%s\"", i > 0 ? ", " : "",
                                        needed->items[i]);
            }
        } else {
            pos += (size_t)snprintf(sql + pos, sizeof(sql) - pos, "*");
        }
        pos += (size_t)snprintf(sql + pos, sizeof(sql) - pos, " FROM \"%s\"",
                                node->io_sub);
        if (pushed_pred) {
            char where[2048];
            size_t wpos = 0;
            if (expr_to_sql_where(pushed_pred, where, sizeof(where), &wpos)) {
                snprintf(sql + pos, sizeof(sql) - pos, " WHERE %s", where);
            }
        }
        free(node->io_sub);
        node->io_sub = cr_dup_cstr(sql);
        return;
    }

    if (!node->input) return;

    StrSet child_need;
    const CrExpr *child_pred = NULL;

    switch (node->kind) {
        case CR_PLAN_SELECT:
            ss_init_empty(&child_need);
            for (size_t i = 0; i < node->n_cols; i++)
                ss_add(&child_need, node->col_names[i]);
            child_pred = pushed_pred;
            break;

        case CR_PLAN_FILTER:
            if (needed->all) ss_init_all(&child_need);
            else {
                ss_init_empty(&child_need);
                for (size_t i = 0; i < needed->len; i++)
                    ss_add(&child_need, needed->items[i]);
                collect_expr_cols(node->predicate, &child_need);
            }
            child_pred = node->predicate;
            break;

        case CR_PLAN_DROP_NA:
            if (needed->all || node->n_cols == 0) {
                ss_init_all(&child_need);
            } else {
                ss_init_empty(&child_need);
                for (size_t i = 0; i < needed->len; i++)
                    ss_add(&child_need, needed->items[i]);
                for (size_t i = 0; i < node->n_cols; i++)
                    ss_add(&child_need, node->col_names[i]);
            }
            child_pred = pushed_pred;
            break;

        case CR_PLAN_FILL_NA:
            if (needed->all) ss_init_all(&child_need);
            else {
                ss_init_empty(&child_need);
                for (size_t i = 0; i < needed->len; i++)
                    ss_add(&child_need, needed->items[i]);
                for (size_t i = 0; i < node->n_exprs; i++) {
                    if (node->exprs[i]->name)
                        ss_add(&child_need, node->exprs[i]->name);
                    collect_expr_cols(node->exprs[i], &child_need);
                }
            }
            break;

        case CR_PLAN_MUTATE:
            if (needed->all) ss_init_all(&child_need);
            else {
                if (needed->len > 0 && !node->mutate_keep_cols) {
                    node->mutate_keep_cols =
                        (char **)calloc(needed->len, sizeof(char *));
                    if (node->mutate_keep_cols) {
                        for (size_t i = 0; i < needed->len; i++) {
                            node->mutate_keep_cols[i] =
                                cr_dup_cstr(needed->items[i]);
                        }
                        node->n_mutate_keep = needed->len;
                    }
                }
                ss_init_empty(&child_need);
                for (size_t i = 0; i < needed->len; i++)
                    ss_add(&child_need, needed->items[i]);
                for (size_t i = 0; i < node->n_exprs; i++) {
                    if (node->exprs[i]->name)
                        ss_remove(&child_need, node->exprs[i]->name);
                }
                for (size_t i = 0; i < node->n_exprs; i++)
                    collect_expr_cols(node->exprs[i], &child_need);
            }
            break;

        case CR_PLAN_TRANSMUTE:
            ss_init_empty(&child_need);
            for (size_t i = 0; i < node->n_exprs; i++)
                collect_expr_cols(node->exprs[i], &child_need);
            break;

        case CR_PLAN_ARRANGE:
            if (needed->all) ss_init_all(&child_need);
            else {
                ss_init_empty(&child_need);
                for (size_t i = 0; i < needed->len; i++)
                    ss_add(&child_need, needed->items[i]);
                for (size_t i = 0; i < node->n_keys; i++)
                    ss_add(&child_need, node->sort_keys[i].col_name);
            }
            child_pred = pushed_pred;
            break;

        case CR_PLAN_RENAME:
            if (needed->all) ss_init_all(&child_need);
            else {
                ss_init_empty(&child_need);
                for (size_t i = 0; i < needed->len; i++) {
                    const char *mapped = needed->items[i];
                    for (size_t r = 0; r < node->n_renames; r++) {
                        if (strcmp(mapped, node->new_names[r]) == 0) {
                            mapped = node->old_names[r];
                            break;
                        }
                    }
                    ss_add(&child_need, mapped);
                }
            }
            break;

        case CR_PLAN_RELOCATE:
        case CR_PLAN_SLICE:
        case CR_PLAN_TAIL:
        case CR_PLAN_UNGROUP:
            if (needed->all) ss_init_all(&child_need);
            else {
                ss_init_empty(&child_need);
                for (size_t i = 0; i < needed->len; i++)
                    ss_add(&child_need, needed->items[i]);
            }
            if (node->kind == CR_PLAN_RELOCATE) child_pred = pushed_pred;
            break;

        case CR_PLAN_GROUP_BY:
            if (needed->all) ss_init_all(&child_need);
            else {
                ss_init_empty(&child_need);
                for (size_t i = 0; i < needed->len; i++)
                    ss_add(&child_need, needed->items[i]);
                for (size_t i = 0; i < node->n_cols; i++)
                    ss_add(&child_need, node->col_names[i]);
            }
            break;

        case CR_PLAN_SUMMARISE: {
            ss_init_empty(&child_need);
            for (size_t a = 0; a < node->n_aggs; a++) {
                if (node->aggs[a].col_name)
                    ss_add(&child_need, node->aggs[a].col_name);
            }
            /* Also keep group_by columns walking down past group_by */
            CrPlanNode *g = node->input;
            while (g && g->kind != CR_PLAN_GROUP_BY &&
                   g->kind != CR_PLAN_UNGROUP &&
                   g->kind != CR_PLAN_SCAN_TABLE) {
                g = g->input;
            }
            if (g && g->kind == CR_PLAN_GROUP_BY) {
                for (size_t i = 0; i < g->n_cols; i++)
                    ss_add(&child_need, g->col_names[i]);
            }
            break;
        }

        default:
            ss_init_all(&child_need);
            break;
    }

    pushdown_pass(node->input, &child_need, child_pred);
    ss_destroy(&child_need);

    if (node->right) {
        StrSet rneed;
        ss_init_all(&rneed);
        pushdown_pass(node->right, &rneed, NULL);
        ss_destroy(&rneed);
    }
}

CrPlanNode *cr_plan_optimize(CrPlanNode *root) {
    if (!root) return NULL;
    CrPlanNode *rewritten = opt_rewrite(root);
    if (!rewritten) return cr_plan_retain(root);
    StrSet top_need;
    ss_init_all(&top_need);
    pushdown_pass(rewritten, &top_need, NULL);
    ss_destroy(&top_need);
    return rewritten;
}
