/**
 * @file corm_query_internal.h
 * @brief Internal definition of struct corm_query and structured query clauses.
 */
#ifndef CORM_QUERY_INTERNAL_H
#define CORM_QUERY_INTERNAL_H

#include "corm/query.h"
#include "corm_expr_internal.h"

struct corm;

/** Structured SET assignment recorded by corm_query_set() for non-SQL backends. */
typedef struct corm_set_item {
    char*        field;
    corm_value_t value;
} corm_set_item_t;

/** Structured ORDER BY term recorded by corm_query_order() for non-SQL backends. */
typedef struct corm_order_item {
    char* field;
    bool  desc;
} corm_order_item_t;

/** Preload specification for multi-relation, scoped, and nested eager loading. */
typedef struct corm_preload_spec {
    char*         path;      /**< Relation name or dotted path, e.g. "orders.items" */
    corm_scope_fn scope;     /**< Optional scope callback applied to leaf relation query */
    void*         scope_ctx; /**< Opaque context pointer passed to scope */
} corm_preload_spec_t;

/** CTE entry snapshot (owned SQL + params). */
typedef struct corm_cte_entry {
    char*         name;   /**< CTE name (owned) */
    char*         sql;    /**< Rendered subquery SQL (owned) */
    corm_value_t* params; /**< Deep-copied params (owned) */
    int           param_count;
    bool          recursive;
} corm_cte_entry_t;

/** Internal query builder state (opaque to public API callers). */
struct corm_query {
    struct corm*         db;                 /**< Database connection */
    corm_model_t*        model;              /**< Target ORM model */
    corm_query_op_t      op;                 /**< Current operation type */
    corm_strbuf_t        select_cols, where, order, group, having, joins, set_clause;
    corm_expr_t*         expr_where;         /**< Expression-tree WHERE */
    corm_value_t*        params;             /**< Bound parameter values (deep-copied) */
    int                  param_count, param_cap;
    int                  limit, offset;
    bool                 unscoped;           /**< Skip soft-delete WHERE clause */
    bool                 distinct;           /**< Enable DISTINCT for SELECT queries */
    bool                 no_cache;           /**< Bypass query cache for this query */
    corm_lock_mode_t     lock_mode;          /**< Row-level lock mode for SELECT */
    char                 table_override[64]; /**< Optional dynamic table override */
    corm_preload_spec_t* preloads;           /**< Dynamic list of preload specifications */
    int                  preload_count, preload_cap;

    /* ── CTE (WITH clause) ── */
    corm_cte_entry_t* ctes;
    int               cte_count, cte_cap;

    /* ── Structured metadata for non-SQL backends ── */
    corm_set_item_t* set_items;
    int              set_count, set_cap;
    bool set_raw_expr; /*< A raw SET expr term is active; structured set() is rejected */
    corm_order_item_t* order_items;
    int                order_count, order_cap;
    char**             select_fields;
    int                select_field_count, select_field_cap;

    /* ── Upsert / ON CONFLICT ── */
    corm_strbuf_t conflict_cols;
    corm_strbuf_t conflict_action;

    /* ── RETURNING clause ── */
    corm_strbuf_t returning;
    corm_err_t    build_err;        /**< Sticky builder error */
    int           expr_bound_count; /**< Tail params bound by expr_where on last build */
    int           query_depth;      /**< Current WHERE expression nesting depth */
    int           join_count;       /**< Number of JOIN clauses */
    int           subquery_count;   /**< Number of subqueries detected */
    corm_strbuf_t last_build_sql;   /**< Last built SQL string for error context */
    corm_strbuf_t last_exec_sql;    /**< Last executed SQL string for error context */
};

/* ── Shared helpers across query.c / query_where.c ── */

/** Record the first sticky build error on q (keeps the earliest failure). */
static inline void
query_set_err(corm_query_t* q, corm_err_t err)
{
    if (q && q->build_err == CORM_OK && err != CORM_OK) {
        q->build_err = err;
    }
}

/** Append s to sb, recording a sticky build error on failure.
 *  Returns false when the append failed. */
static inline bool
query_append_str(corm_query_t* q, corm_strbuf_t* sb, const char* s)
{
    corm_err_t err = corm_strbuf_append(sb, s);
    if (err != CORM_OK) {
        query_set_err(q, err);
        return false;
    }
    return true;
}

#endif /* CORM_QUERY_INTERNAL_H */
