/**
 * @file backend.h
 * @brief Database backend registry, vtable SPI, dialect helpers, and index introspection types.
 */
#ifndef CORM_BACKEND_H
#define CORM_BACKEND_H

#include "corm/types.h"
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

struct corm;
struct corm_model;
struct corm_query;
struct corm_result;

/** Aggregate operation kind for structured backend aggregate_query() hook. */
typedef enum {
    CORM_AGG_COUNT = 0,
    CORM_AGG_SUM,
    CORM_AGG_AVG,
    CORM_AGG_MIN,
    CORM_AGG_MAX
} corm_agg_op_t;

/** Column descriptor returned by the describe_table backend hook.
 *
 *  Populated by the backend via PRAGMA table_info (SQLite),
 *  DESCRIBE (MySQL), or information_schema.columns (PostgreSQL).
 *  Free with corm_column_info_free(). */
typedef struct corm_column_info {
    char*    name;          /**< Column name (allocated, freed by _free) */
    char*    type_name;     /**< Backend type string, e.g. "INTEGER" (allocated) */
    int      not_null;      /**< 1 if NOT NULL, 0 otherwise */
    int      is_pk;         /**< 1 if part of PRIMARY KEY, 0 otherwise */
    char*    default_value; /**< Default expression or NULL if none (allocated) */
    uint64_t _reserved[2];  /**< Reserved for 1.x ABI stability */
} corm_column_info_t;

/** Free an array of column info returned by describe_table. */
CORM_API void corm_column_info_free(corm_column_info_t* cols, int count);

/** Index descriptor returned by the describe_indexes backend hook.
 *
 *  Populated by the backend via PRAGMA index_list/index_info (SQLite),
 *  SHOW INDEX (MySQL), pg_catalog queries (PostgreSQL), or listIndexes
 *  (MongoDB). Free with corm_index_info_free(). */
typedef struct corm_index_info {
    char* name; /**< Index name (allocated, freed by _free) */
    char*
        column; /**< Leading indexed column (allocated, freed by _free; NULL if expression-only) */
    int unique; /**< 1 if UNIQUE index, 0 otherwise */
    char** columns; /**< All indexed columns in key order (length = column_count; freed by _free) */
    int    column_count;   /**< Number of columns in `columns` (>= 0) */
    uint64_t _reserved[2]; /**< Reserved for 1.x ABI stability */
} corm_index_info_t;

/** Free an array of index info returned by describe_indexes. */
CORM_API void corm_index_info_free(corm_index_info_t* info, int count);

/** Standard header fields for initializing corm_backend_t vtables. */
#define CORM_BACKEND_HEADER .struct_size = sizeof(corm_backend_t), .abi_version = CORM_ABI_VERSION

/** Backend virtual-table — one instance per supported database.
 *
 * Implementations: sqlite3, mysql, postgres, mongodb, oracle. Registered via
 * corm_register_backend() and dispatched through corm_open() DSN prefix. */
typedef struct corm_backend {
    size_t              struct_size; /**< sizeof(corm_backend_t) — required for registration */
    uint32_t            abi_version; /**< CORM_ABI_VERSION (or 0 to skip version check) */
    const char*         name;        /**< Human-readable backend name (e.g. "sqlite3") */
    corm_backend_type_t type;        /**< Enum matching dialect/placeholder logic */
    corm_err_t (*open)(struct corm* db, const char* dsn); /**< Connect / open database */
    corm_err_t (*close)(struct corm* db);                 /**< Disconnect / close database */
    corm_err_t (*ping)(struct corm* db);                  /**< Health-check the connection */
    corm_err_t (*exec)(struct corm*  db,
                       const char*   sql,
                       corm_value_t* params,
                       int           param_count); /**< Execute write statement */
    corm_err_t (*query)(struct corm*         db,
                        const char*          sql,
                        corm_value_t*        params,
                        int                  param_count,
                        struct corm_result** out); /**< Execute read query */
    corm_err_t (*begin)(struct corm* db);          /**< Begin transaction */
    corm_err_t (*commit)(struct corm* db);         /**< Commit transaction */
    corm_err_t (*rollback)(struct corm* db);       /**< Rollback transaction */
    size_t (*escape_string)(
        struct corm* db,
        char*        dst,
        const char*  src,
        size_t
            len); /**< Escape string for SQL safety (SQL backends; NULL on schemaless non-SQL backends) */
    int64_t (*last_insert_id)(struct corm* db); /**< Return last inserted row ID */
    int (*rows_affected)(struct corm* db);      /**< Return rows affected by last exec.
                                                 * Direct SPI users: hold db->backend_lock across
                                                 * the exec->getter pair or the value may belong
                                                 * to another thread's exec. */
    corm_err_t (*describe_table)(
        struct corm*         db,
        const char*          table_name,
        corm_column_info_t** out,
        int*
            count); /**< Introspect existing columns (SQL backends; NULL on schemaless non-SQL backends) */
    corm_err_t (*describe_indexes)(struct corm*        db,
                                   const char*         table_name,
                                   corm_index_info_t** out,
                                   int*                count); /**< Introspect existing indexes */
    corm_err_t (*advisory_lock)(struct corm* db, int64_t lock_id); /**< Acquire distributed lock */
    corm_err_t (*advisory_unlock)(struct corm* db,
                                  int64_t      lock_id);                /**< Release distributed lock */
    corm_err_t (*exec2)(struct corm*  db,
                        const char*   sql,
                        corm_value_t* params,
                        int           param_count,
                        int64_t*      out_last_id,
                        int*          out_affected); /**< Atomic exec + attribution. Optional:
                                                     * NULL = not implemented, core falls back
                                                     * to exec + getters (racy for out-of-tree
                                                     * backends under concurrency). In-tree
                                                     * backends must implement it. Invoked with
                                                     * backend_lock already held; must NOT lock. */

    /* ── Optional structured hooks for non-SQL backends (NULL = use SQL builder) ── */
    corm_err_t (*find_query)(struct corm* db, const struct corm_query* q, struct corm_result** out);
    corm_err_t (*insert_record)(struct corm*             db,
                                const struct corm_model* model,
                                const void*              record,
                                int64_t*                 out_insert_id);
    corm_err_t (*insert_batch)(struct corm*             db,
                               const struct corm_model* model,
                               const void*              records,
                               int                      count,
                               int*                     out_inserted);
    corm_err_t (*update_query)(struct corm* db, const struct corm_query* q, int* out_affected);
    corm_err_t (*delete_query)(struct corm* db, const struct corm_query* q, int* out_affected);
    corm_err_t (*aggregate_query)(struct corm*             db,
                                  const struct corm_query* q,
                                  corm_agg_op_t            op,
                                  const char*              field,
                                  corm_value_t*            out_val);
    corm_err_t (*ensure_model)(struct corm* db, const struct corm_model* model);
    corm_err_t (*create_index)(struct corm* db,
                               const char*  table,
                               const char*  column,
                               const char*  name,
                               unsigned int flags); /**< Implemented by all in-tree backends;
                                                     * NULL falls back to SQL builder in core. */
    corm_err_t (*drop_index)(struct corm* db, const char* table, const char* name);

    /* ── Optional async cancel support ── */
    /** Interrupt a currently executing query on this backend. Called from
     * corm_future_cancel() when a query is in flight. Must be thread-safe and
     * non-blocking. May be NULL if the backend does not support cancellation.
     * Invoked with db->backend_lock NOT held; the implementation must acquire
     * any backend-specific locks it needs. */
    void (*interrupt)(struct corm* db);

    /* ── Optional online backup support ── */
    /** Perform an online backup of the database to @p dst_path.
     * May be NULL if the backend does not support online file backup.
     * Invoked with db->backend_lock already held when called via corm_backup(). */
    corm_err_t (*backup)(struct corm* db, const char* dst_path);
} corm_backend_t;

#ifdef __cplusplus
}
#endif

#endif /* CORM_BACKEND_H */
