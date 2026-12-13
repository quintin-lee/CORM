/**
 * @file query.h
 * @brief Fluent query builder state, SQL generation, execution, preloading, and batch operations.
 */
#ifndef CORM_QUERY_H
#define CORM_QUERY_H

#include "corm/expr.h"
#include "corm/model.h"
#include "corm/result.h"
#include "corm/strbuf.h"
#include "corm/types.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Query operation type — set automatically by query-building functions. */
typedef enum {
    CORM_OP_SELECT, /**< SELECT query */
    CORM_OP_INSERT, /**< INSERT query */
    CORM_OP_UPDATE, /**< UPDATE query */
    CORM_OP_DELETE  /**< DELETE query */
} corm_query_op_t;

struct corm;
struct corm_query;

/** Opaque fluent query builder handle. Created by corm_query_new(), freed by corm_query_free(). */
typedef struct corm_query corm_query_t;

/** Reusable query modifier callback for corm_query_scope() and scoped preloads. */
typedef corm_query_t* (*corm_scope_fn)(corm_query_t* q, void* ctx);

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

/** Enable DISTINCT for SELECT queries. */
CORM_API corm_query_t* corm_query_distinct(corm_query_t* q);

/** Exclude soft-delete filter from subsequent queries. */
CORM_API corm_query_t* corm_query_unscoped(corm_query_t* q);

/** Bypass attached read cache for this query. */
CORM_API corm_query_t* corm_query_no_cache(corm_query_t* q);

/** Return the effective table name for a query (table_override if set, else model->table_name). */
CORM_API const char* corm_query_effective_table(const corm_query_t* q);

/** Return the sticky builder error recorded on @p q (CORM_OK if none, CORM_ERR_NULL if NULL). */
CORM_API corm_err_t corm_query_error(const corm_query_t* q);

/** Return the number of currently bound parameters on @p q (0 if NULL). */
CORM_API int corm_query_param_count(const corm_query_t* q);

/** Override target table name for this query (e.g. time-sharded tables).
 *  Name must be a valid simple SQL identifier; invalid names fail closed at build time. */
CORM_API corm_query_t* corm_query_table(corm_query_t* q, const char* table_name);

/** Apply a reusable scope callback to this query (supports chaining). */
CORM_API corm_query_t* corm_query_scope(corm_query_t* q, corm_scope_fn fn, void* ctx);

/** CTE: WITH <name> AS (<subquery snapshot>) — prepends a non-recursive CTE to SELECTs.
 *  The subquery is snapshotted at call time; caller may free it afterwards.
 *  CTE name must be a valid simple identifier. */
CORM_API corm_query_t*
corm_query_with(corm_query_t* q, const char* cte_name, const corm_query_t* sub);

/** Recursive CTE: WITH RECURSIVE <name> AS (<subquery snapshot>). */
CORM_API corm_query_t*
corm_query_with_recursive(corm_query_t* q, const char* cte_name, const corm_query_t* sub);

/** Set row-level lock mode (FOR UPDATE / FOR SHARE / NOWAIT / SKIP LOCKED).
 *  Locking queries automatically bypass the read cache. */
CORM_API corm_query_t* corm_query_lock(corm_query_t* q, corm_lock_mode_t mode);

/** Create a new query builder for the given model and database. */
CORM_API corm_query_t* corm_query_new(struct corm* db, corm_model_t* model);
/** Free all resources owned by the query, including deep-copied params. */
CORM_API void corm_query_free(corm_query_t* q);
/** Reset query state for reuse — clears clauses, params, and options. */
CORM_API void corm_query_reset(corm_query_t* q);
/** Override the query operation type. */
CORM_API corm_query_t* corm_query_op(corm_query_t* q, corm_query_op_t op);
/** Set columns for SELECT: "id, name, age" or "*". */
CORM_API corm_query_t* corm_query_select(corm_query_t* q, const char* columns);
/** Add a WHERE condition. Use ? placeholders and corm_query_bind() for values.
 */
CORM_API corm_query_t* corm_query_where(corm_query_t* q, const char* condition);
/** Append a WHERE condition and bind @p count values in order.
 *  Equivalent to corm_query_where(q, condition) followed by one
 *  corm_query_bind() call per parameter. Values are deep-copied. */
CORM_API corm_query_t* corm_query_where_params(corm_query_t*       q,
                                               const char*         condition,
                                               const corm_value_t* params,
                                               int                 count);
/** Add an OR WHERE condition. */
CORM_API corm_query_t* corm_query_or_where(corm_query_t* q, const char* condition);
/** Add a WHERE condition built from an expression tree (auto-binds params).
 *  Clears any raw where string and takes ownership of expr (do NOT call
 *  corm_expr_free(expr) after this call; also freed if q is NULL). */
CORM_API corm_query_t* corm_query_where_expr(corm_query_t* q, corm_expr_t* expr);
/** Add an OR WHERE condition built from an expression tree.
 *  Clears any raw where string and takes ownership of expr (do NOT call
 *  corm_expr_free(expr) after this call; also freed if q is NULL). */
CORM_API corm_query_t* corm_query_or_where_expr(corm_query_t* q, corm_expr_t* expr);
/** Add a WHERE field IS NULL clause. */
CORM_API corm_query_t* corm_query_where_null(corm_query_t* q, const char* field);
/** Add a WHERE field IS NOT NULL clause. */
CORM_API corm_query_t* corm_query_where_not_null(corm_query_t* q, const char* field);
/** Add a WHERE field IN (?, ?, ...) clause. */
CORM_API corm_query_t*
corm_query_where_in(corm_query_t* q, const char* field, corm_value_t* vals, int count);
/** Add a WHERE field IN (?, ?, ...) clause (OR conjunction). */
CORM_API corm_query_t*
corm_query_or_where_in(corm_query_t* q, const char* field, corm_value_t* vals, int count);
/** Add a WHERE field NOT IN (?, ?, ...) clause. */
CORM_API corm_query_t*
corm_query_where_not_in(corm_query_t* q, const char* field, corm_value_t* vals, int count);
/** Add a WHERE field NOT IN (?, ?, ...) clause (OR conjunction). */
CORM_API corm_query_t*
corm_query_or_where_not_in(corm_query_t* q, const char* field, corm_value_t* vals, int count);
/** Add a WHERE field BETWEEN ? AND ? clause. */
CORM_API corm_query_t* corm_query_where_between(corm_query_t* q,
                                                const char*   field,
                                                corm_value_t  min_val,
                                                corm_value_t  max_val);
/** Add a WHERE field BETWEEN ? AND ? clause (OR conjunction). */
CORM_API corm_query_t* corm_query_or_where_between(corm_query_t* q,
                                                   const char*   field,
                                                   corm_value_t  min_val,
                                                   corm_value_t  max_val);
/** Add a WHERE field IS NULL clause (OR conjunction). */
CORM_API corm_query_t* corm_query_or_where_null(corm_query_t* q, const char* field);
/** Add a WHERE field IS NOT NULL clause (OR conjunction). */
CORM_API corm_query_t* corm_query_or_where_not_null(corm_query_t* q, const char* field);
/** Add a JOIN clause: "LEFT JOIN orders ON orders.user_id = users.id". */
CORM_API corm_query_t* corm_query_join(corm_query_t* q, const char* join_clause);
/** Add ORDER BY clause. */
CORM_API corm_query_t* corm_query_order(corm_query_t* q, const char* order);
/** Add GROUP BY clause. */
CORM_API corm_query_t* corm_query_group(corm_query_t* q, const char* group);
/** Add HAVING clause. */
CORM_API corm_query_t* corm_query_having(corm_query_t* q, const char* condition);
/** Set LIMIT. */
CORM_API corm_query_t* corm_query_limit(corm_query_t* q, int limit);
/** Set OFFSET. */
CORM_API corm_query_t* corm_query_offset(corm_query_t* q, int offset);
/** Bind a parameter value for the next ? placeholder. Data is deep-copied. */
CORM_API corm_query_t* corm_query_bind(corm_query_t* q, corm_value_t val);
/** Set a column value for UPDATE: "name = ?". Binds val internally. */
CORM_API corm_query_t* corm_query_set(corm_query_t* q, const char* field, corm_value_t val);
/** Set the entire SET clause verbatim (no placeholder conversion). */
CORM_API corm_query_t* corm_query_set_raw(corm_query_t* q, const char* clause);
/** Preload relation by name or dotted nested path (e.g. "orders" or "orders.items").
 *  Can be called multiple times to preload multiple relations in one query. */
CORM_API corm_query_t* corm_query_preload(corm_query_t* q, const char* relation_name);

/** Preload relation (or dotted nested path) with an optional scope callback applied
 *  to the leaf relation query (for filtering, ordering, or limiting preloaded rows). */
CORM_API corm_query_t* corm_query_preload_scoped(corm_query_t* q,
                                                 const char*   relation_path,
                                                 corm_scope_fn scope,
                                                 void*         scope_ctx);
/** Add a RETURNING clause to INSERT/UPDATE/DELETE.
 *  \p columns is a comma-separated list of column names or "*".
 *  Pass NULL to clear the clause. Supported: SQLite 3.35+, PostgreSQL. */
CORM_API corm_query_t* corm_query_returning(corm_query_t* q, const char* columns);
/** Configure upsert behavior for INSERT.
 *  \p constraint_cols is a comma-separated list of conflict column(s) (e.g.
 *  "email" or "id"). \p action is the dialect-raw conflict action, e.g.
 *  "DO NOTHING", "DO UPDATE SET name=excluded.name, age=excluded.age".
 *  For MySQL, the action is automatically wrapped in ON DUPLICATE KEY UPDATE.
 *  Pass NULL for \p constraint_cols to clear the upsert clause. */
CORM_API corm_query_t*
corm_query_on_conflict(corm_query_t* q, const char* constraint_cols, const char* action);
/** Batch callback for corm_find_in_batches().
 *  Return CORM_OK to continue, CORM_ERR_ABORTED to stop cleanly (corm_find_in_batches
 *  returns CORM_OK), or any other error code to abort and propagate that error. */
typedef corm_err_t (*corm_batch_cb)(corm_result_t* batch, int batch_index, void* ctx);

/** Iterate matching rows in fixed-size batches with O(batch_size) peak memory.
 *  Uses keyset pagination automatically when the model has a single integer PK and
 *  no custom ORDER BY / GROUP BY / OFFSET / expr_where / SELECT projection is set;
 *  otherwise falls back to LIMIT/OFFSET pagination. Preserves caller's query state. */
CORM_API corm_err_t corm_find_in_batches(corm_query_t* q,
                                         int           batch_size,
                                         corm_batch_cb cb,
                                         void*         ctx);

/** Execute a SELECT and return a result set. */
CORM_API corm_err_t corm_find(corm_query_t* q, corm_result_t** out);
/** Execute a SELECT and populate a single record (with WHERE LIMIT 1). */
CORM_API corm_err_t corm_first(corm_query_t* q, void* record);
/** Execute an INSERT using the query's model. */
CORM_API corm_err_t corm_create(corm_query_t* q, void* record, int64_t* insert_id);
/** Execute an UPDATE using the query's SET clauses and WHERE. */
CORM_API corm_err_t corm_update(corm_query_t* q, int* affected);
/** Execute a DELETE using the query's WHERE (or soft-delete if the model has
 * CORM_FLAG_SOFT_DELETE). */
CORM_API corm_err_t corm_delete(corm_query_t* q, int* affected);
/** Execute a COUNT(*) query matching current query filters. */
CORM_API corm_err_t corm_query_count(corm_query_t* q, int64_t* out_count);
/** Execute SUM(field) with current query filters and return the result. */
CORM_API corm_err_t corm_query_sum(corm_query_t* q, const char* field, double* out);
/** Execute AVG(field) with current query filters and return the result. */
CORM_API corm_err_t corm_query_avg(corm_query_t* q, const char* field, double* out);
/** Execute MIN(field) with current query filters and return the result. */
CORM_API corm_err_t corm_query_min(corm_query_t* q, const char* field, int64_t* out);
/** Execute MAX(field) with current query filters and return the result. */
CORM_API corm_err_t corm_query_max(corm_query_t* q, const char* field, int64_t* out);
/** Set a column to a raw expression: "views = views + 1". Unlike set_raw(),
 *  this appends to the SET clause rather than replacing it entirely. */
CORM_API corm_query_t* corm_query_set_expr(corm_query_t* q, const char* field, const char* expr);

#if defined(__GNUC__) || defined(__clang__)
/** RAII scope guard cleanup function for corm_query_t pointers. */
static inline void
corm_auto_query_cleanup(corm_query_t** qp)
{
    if (qp && *qp) {
        corm_query_free(*qp);
        *qp = NULL;
    }
}
/** Automatic RAII cleanup macro for query builder pointers. */
#define CORM_AUTO_QUERY corm_query_t* __attribute__((cleanup(corm_auto_query_cleanup)))
#endif

#ifdef __cplusplus
}
#endif

#endif /* CORM_QUERY_H */
