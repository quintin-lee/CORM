/**
 * @file query.h
 * @brief Fluent query builder state, SQL generation, execution, preloading, and batch operations.
 */
#ifndef CORM_QUERY_H
#define CORM_QUERY_H

#ifdef __cplusplus
extern "C" {
#endif

#include "strbuf.h"
#include "expr.h"
#include "model.h"
#include "result.h"
#include "types.h"

/** Query operation type — set automatically by query-building functions. */
typedef enum {
    CORM_OP_SELECT, /**< SELECT query */
    CORM_OP_INSERT, /**< INSERT query */
    CORM_OP_UPDATE, /**< UPDATE query */
    CORM_OP_DELETE  /**< DELETE query */
} corm_query_op_t;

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

struct corm_query;

/** Reusable query modifier callback for corm_query_scope() and scoped preloads. */
typedef struct corm_query* (*corm_scope_fn)(struct corm_query* q, void* ctx);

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

/** Row-level locking mode for SELECT queries (FOR UPDATE / FOR SHARE). */
typedef enum {
    CORM_LOCK_NONE = 0,           /**< No row-level lock clause */
    CORM_LOCK_UPDATE,             /**< FOR UPDATE */
    CORM_LOCK_UPDATE_NOWAIT,      /**< FOR UPDATE NOWAIT */
    CORM_LOCK_UPDATE_SKIP_LOCKED, /**< FOR UPDATE SKIP LOCKED */
    CORM_LOCK_SHARE,              /**< FOR SHARE */
    CORM_LOCK_SHARE_NOWAIT,       /**< FOR SHARE NOWAIT */
    CORM_LOCK_SHARE_SKIP_LOCKED   /**< FOR SHARE SKIP LOCKED */
} corm_lock_mode_t;

/** Fluent query builder state. Created by corm_query_new(), freed by
 * corm_query_free(). All builder methods return the same pointer for chaining.
 */
struct corm_query {
    struct corm*    db;              /**< Database connection */
    corm_model_t*   model;           /**< Target ORM model */
    corm_query_op_t op;              /**< Current operation type */
    corm_strbuf_t   select_cols, where, order, group, having, joins,
        set_clause;                  /**< SQL clause buffers */
    corm_expr_t*         expr_where; /**< Expression-tree WHERE (overrides where string) */
    corm_value_t*        params;     /**< Bound parameter values (deep-copied on bind) */
    int                  param_count, param_cap; /**< Number of bound params / allocated capacity */
    int                  limit, offset;          /**< LIMIT and OFFSET values (0 = none) */
    bool                 unscoped;               /**< Skip soft-delete WHERE clause when true */
    bool                 distinct;               /**< Enable DISTINCT for SELECT queries */
    bool                 no_cache;               /**< Bypass query cache for this query when true */
    corm_lock_mode_t     lock_mode;          /**< Row-level lock mode for SELECT (default NONE) */
    char                 table_override[64]; /**< Optional dynamic table override (empty = model) */
    char                 preload_rel[64];    /**< First preload relation name (legacy alias) */
    corm_preload_spec_t* preloads;           /**< Dynamic list of preload specifications */
    int                  preload_count, preload_cap; /**< Number / capacity of preload specs */

    /* ── CTE (WITH clause) ── */
    corm_cte_entry_t* ctes;               /**< Array of CTE entries (owned) */
    int               cte_count, cte_cap; /**< Number / capacity of CTE entries */

    /* ── Structured metadata for non-SQL backends ── */
    corm_set_item_t*   set_items;
    int                set_count, set_cap;
    corm_order_item_t* order_items;
    int                order_count, order_cap;
    char**             select_fields;
    int                select_field_count, select_field_cap;

    /* ── Upsert / ON CONFLICT ── */
    corm_strbuf_t conflict_cols;   /**< Conflict target column(s) for ON CONFLICT /
                                  ON DUPLICATE KEY */
    corm_strbuf_t conflict_action; /**< Action clause: "DO NOTHING", "DO UPDATE SET ...", or
                          "ON DUPLICATE KEY UPDATE ..." (dialect-raw) */

    /* ── RETURNING clause ── */
    corm_strbuf_t returning;        /**< RETURNING columns (e.g. "id", "*"). Empty =
                              none. Supported: SQLite 3.35+, PostgreSQL. */
    corm_err_t    build_err;        /**< Sticky builder error (fail-closed in corm_build_sql) */
    int           expr_bound_count; /**< Tail params bound by expr_where on last build */
    int           query_depth;      /**< Current WHERE expression nesting depth */
    int           join_count;       /**< Number of JOIN clauses */
    int           subquery_count;   /**< Number of subqueries detected */
    corm_strbuf_t last_build_sql;   /**< Last successfully built SQL string, for error context */
    corm_strbuf_t
        last_exec_sql; /**< Last SQL string sent to backend, for execution error context */
};
typedef struct corm_query corm_query_t;

/** Enable DISTINCT for SELECT queries. */
extern corm_query_t* corm_query_distinct(corm_query_t* q);

/** Exclude soft-delete filter from subsequent queries. */
extern corm_query_t* corm_query_unscoped(corm_query_t* q);

/** Bypass attached read cache for this query. */
extern corm_query_t* corm_query_no_cache(corm_query_t* q);

/** Return the effective table name for a query (table_override if set, else model->table_name). */
static inline const char*
corm_query_effective_table(const corm_query_t* q)
{
    if (!q) {
        return NULL;
    }
    if (q->table_override[0] != '\0') {
        return q->table_override;
    }
    return q->model ? q->model->table_name : NULL;
}

/** Override target table name for this query (e.g. time-sharded tables).
 *  Name must be a valid simple SQL identifier; invalid names fail closed at build time. */
extern corm_query_t* corm_query_table(corm_query_t* q, const char* table_name);

/** Apply a reusable scope callback to this query (supports chaining). */
extern corm_query_t* corm_query_scope(corm_query_t* q, corm_scope_fn fn, void* ctx);

/** CTE: WITH <name> AS (<subquery snapshot>) — prepends a non-recursive CTE to SELECTs.
 *  The subquery is snapshotted at call time; caller may free it afterwards.
 *  CTE name must be a valid simple identifier. */
extern corm_query_t*
corm_query_with(corm_query_t* q, const char* cte_name, const corm_query_t* sub);

/** Recursive CTE: WITH RECURSIVE <name> AS (<subquery snapshot>). */
extern corm_query_t*
corm_query_with_recursive(corm_query_t* q, const char* cte_name, const corm_query_t* sub);

/** Set row-level lock mode (FOR UPDATE / FOR SHARE / NOWAIT / SKIP LOCKED).
 *  Locking queries automatically bypass the read cache. */
extern corm_query_t* corm_query_lock(corm_query_t* q, corm_lock_mode_t mode);

/** Create a new query builder for the given model and database. */
extern corm_query_t* corm_query_new(struct corm* db, corm_model_t* model);
/** Free all resources owned by the query, including deep-copied params. */
extern void corm_query_free(corm_query_t* q);
/** Reset query state for reuse — clears clauses, params, and options. */
extern void corm_query_reset(corm_query_t* q);
/** Override the query operation type. */
extern corm_query_t* corm_query_op(corm_query_t* q, corm_query_op_t op);
/** Set columns for SELECT: "id, name, age" or "*". */
extern corm_query_t* corm_query_select(corm_query_t* q, const char* columns);
/** Add a WHERE condition. Use ? placeholders and corm_query_bind() for values.
 */
extern corm_query_t* corm_query_where(corm_query_t* q, const char* condition);
/** Append a WHERE condition and bind @p count values in order.
 *  Equivalent to corm_query_where(q, condition) followed by one
 *  corm_query_bind() call per parameter. Values are deep-copied. */
extern corm_query_t* corm_query_where_params(corm_query_t*       q,
                                             const char*         condition,
                                             const corm_value_t* params,
                                             int                 count);
/** Add an OR WHERE condition. */
extern corm_query_t* corm_query_or_where(corm_query_t* q, const char* condition);
/** Add a WHERE condition built from an expression tree (auto-binds params).
 *  Clears any raw where string and takes ownership of expr (do NOT call
 *  corm_expr_free(expr) after this call; also freed if q is NULL). */
extern corm_query_t* corm_query_where_expr(corm_query_t* q, corm_expr_t* expr);
/** Add an OR WHERE condition built from an expression tree.
 *  Clears any raw where string and takes ownership of expr (do NOT call
 *  corm_expr_free(expr) after this call; also freed if q is NULL). */
extern corm_query_t* corm_query_or_where_expr(corm_query_t* q, corm_expr_t* expr);
/** Add a WHERE field IS NULL clause. */
extern corm_query_t* corm_query_where_null(corm_query_t* q, const char* field);
/** Add a WHERE field IS NOT NULL clause. */
extern corm_query_t* corm_query_where_not_null(corm_query_t* q, const char* field);
/** Add a WHERE field IN (?, ?, ...) clause. */
extern corm_query_t*
corm_query_where_in(corm_query_t* q, const char* field, corm_value_t* vals, int count);
/** Add a WHERE field IN (?, ?, ...) clause (OR conjunction). */
extern corm_query_t*
corm_query_or_where_in(corm_query_t* q, const char* field, corm_value_t* vals, int count);
/** Add a WHERE field NOT IN (?, ?, ...) clause. */
extern corm_query_t*
corm_query_where_not_in(corm_query_t* q, const char* field, corm_value_t* vals, int count);
/** Add a WHERE field NOT IN (?, ?, ...) clause (OR conjunction). */
extern corm_query_t*
corm_query_or_where_not_in(corm_query_t* q, const char* field, corm_value_t* vals, int count);
/** Add a WHERE field BETWEEN ? AND ? clause. */
extern corm_query_t* corm_query_where_between(corm_query_t* q,
                                              const char*   field,
                                              corm_value_t  min_val,
                                              corm_value_t  max_val);
/** Add a WHERE field BETWEEN ? AND ? clause (OR conjunction). */
extern corm_query_t* corm_query_or_where_between(corm_query_t* q,
                                                 const char*   field,
                                                 corm_value_t  min_val,
                                                 corm_value_t  max_val);
/** Add a WHERE field IS NULL clause (OR conjunction). */
extern corm_query_t* corm_query_or_where_null(corm_query_t* q, const char* field);
/** Add a WHERE field IS NOT NULL clause (OR conjunction). */
extern corm_query_t* corm_query_or_where_not_null(corm_query_t* q, const char* field);
/** Add a JOIN clause: "LEFT JOIN orders ON orders.user_id = users.id". */
extern corm_query_t* corm_query_join(corm_query_t* q, const char* join_clause);
/** Add ORDER BY clause. */
extern corm_query_t* corm_query_order(corm_query_t* q, const char* order);
/** Add GROUP BY clause. */
extern corm_query_t* corm_query_group(corm_query_t* q, const char* group);
/** Add HAVING clause. */
extern corm_query_t* corm_query_having(corm_query_t* q, const char* condition);
/** Set LIMIT. */
extern corm_query_t* corm_query_limit(corm_query_t* q, int limit);
/** Set OFFSET. */
extern corm_query_t* corm_query_offset(corm_query_t* q, int offset);
/** Bind a parameter value for the next ? placeholder. Data is deep-copied. */
extern corm_query_t* corm_query_bind(corm_query_t* q, corm_value_t val);
/** Set a column value for UPDATE: "name = ?". Binds val internally. */
extern corm_query_t* corm_query_set(corm_query_t* q, const char* field, corm_value_t val);
/** Set the entire SET clause verbatim (no placeholder conversion). */
extern corm_query_t* corm_query_set_raw(corm_query_t* q, const char* clause);
/** Preload relation by name or dotted nested path (e.g. "orders" or "orders.items").
 *  Can be called multiple times to preload multiple relations in one query. */
extern corm_query_t* corm_query_preload(corm_query_t* q, const char* relation_name);

/** Preload relation (or dotted nested path) with an optional scope callback applied
 *  to the leaf relation query (for filtering, ordering, or limiting preloaded rows). */
extern corm_query_t* corm_query_preload_scoped(corm_query_t* q,
                                               const char*   relation_path,
                                               corm_scope_fn scope,
                                               void*         scope_ctx);
/** Add a RETURNING clause to INSERT/UPDATE/DELETE.
 *  \p columns is a comma-separated list of column names or "*".
 *  Pass NULL to clear the clause. Supported: SQLite 3.35+, PostgreSQL. */
extern corm_query_t* corm_query_returning(corm_query_t* q, const char* columns);
/** Configure upsert behavior for INSERT.
 *  \p constraint_cols is a comma-separated list of conflict column(s) (e.g.
 *  "email" or "id"). \p action is the dialect-raw conflict action, e.g.
 *  "DO NOTHING", "DO UPDATE SET name=excluded.name, age=excluded.age".
 *  For MySQL, the action is automatically wrapped in ON DUPLICATE KEY UPDATE.
 *  Pass NULL for \p constraint_cols to clear the upsert clause. */
extern corm_query_t*
corm_query_on_conflict(corm_query_t* q, const char* constraint_cols, const char* action);
/** Batch callback for corm_find_in_batches().
 *  Return CORM_OK to continue, CORM_ERR_ABORTED to stop cleanly (corm_find_in_batches
 *  returns CORM_OK), or any other error code to abort and propagate that error. */
typedef corm_err_t (*corm_batch_cb)(corm_result_t* batch, int batch_index, void* ctx);

/** Iterate matching rows in fixed-size batches with O(batch_size) peak memory.
 *  Uses keyset pagination automatically when the model has a single integer PK and
 *  no custom ORDER BY / GROUP BY / OFFSET / expr_where / SELECT projection is set;
 *  otherwise falls back to LIMIT/OFFSET pagination. Preserves caller's query state. */
extern corm_err_t
corm_find_in_batches(corm_query_t* q, int batch_size, corm_batch_cb cb, void* ctx);

/** Execute a SELECT and return a result set. */
extern corm_err_t corm_find(corm_query_t* q, corm_result_t** out);
/** Execute a SELECT and populate a single record (with WHERE LIMIT 1). */
extern corm_err_t corm_first(corm_query_t* q, void* record);
/** Execute an INSERT using the query's model. */
extern corm_err_t corm_create(corm_query_t* q, void* record, int64_t* insert_id);
/** Execute an UPDATE using the query's SET clauses and WHERE. */
extern corm_err_t corm_update(corm_query_t* q, int* affected);
/** Execute a DELETE using the query's WHERE (or soft-delete if the model has
 * CORM_FLAG_SOFT_DELETE). */
extern corm_err_t corm_delete(corm_query_t* q, int* affected);
/** Execute a COUNT(*) query matching current query filters. */
extern corm_err_t corm_query_count(corm_query_t* q, int64_t* out_count);
/** Execute SUM(field) with current query filters and return the result. */
extern corm_err_t corm_query_sum(corm_query_t* q, const char* field, double* out);
/** Execute AVG(field) with current query filters and return the result. */
extern corm_err_t corm_query_avg(corm_query_t* q, const char* field, double* out);
/** Execute MIN(field) with current query filters and return the result. */
extern corm_err_t corm_query_min(corm_query_t* q, const char* field, int64_t* out);
/** Execute MAX(field) with current query filters and return the result. */
extern corm_err_t corm_query_max(corm_query_t* q, const char* field, int64_t* out);
/** Set a column to a raw expression: "views = views + 1". Unlike set_raw(),
 *  this appends to the SET clause rather than replacing it entirely. */
extern corm_query_t* corm_query_set_expr(corm_query_t* q, const char* field, const char* expr);

/** RAII scope guard cleanup function for corm_query_t pointers. */
static inline void
corm_auto_query_cleanup(corm_query_t** qp)
{
    if (qp && *qp) {
        corm_query_free(*qp);
        *qp = NULL;
    }
}

#if defined(__GNUC__) || defined(__clang__)
/** Automatic RAII cleanup macro for query builder pointers. */
#define CORM_AUTO_QUERY corm_query_t* __attribute__((cleanup(corm_auto_query_cleanup)))
#endif

#ifdef __cplusplus
}
#endif

#endif /* CORM_QUERY_H */
