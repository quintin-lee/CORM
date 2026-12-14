/**
 * @file corm.h
 * @brief Aggregate public API header for CORM database connections, transactions, CRUD, and queries.
 */
#ifndef CORM_H
#define CORM_H

#include "corm/backend.h"
#include "corm/cache.h"
#include "corm/config.h"
#include "corm/expr.h"
#include "corm/future.h"
#include "corm/migrator.h"
#include "corm/model.h"
#include "corm/model_schema.h"
#include "corm/pool.h"
#include "corm/query.h"
#include "corm/result.h"
#include "corm/strbuf.h"
#include "corm/types.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Opaque database connection handle. All operations go through this. */
struct corm;
typedef struct corm corm_t;

/** Opaque transaction context handle. Enables nested transactions via savepoints. */
struct corm_tx;
typedef struct corm_tx corm_tx_t;

/* ── Connection & Transaction API ── */

/** Open a database connection.
 *  DSN format: "sqlite3:///path/to/db" or "sqlite3://:memory:". */
CORM_API corm_err_t corm_open(const char* dsn, corm_t** out);

/** Open a connection with custom config (NULL uses CORM_DEFAULT_CONFIG). */
CORM_API corm_err_t corm_open_with_config(const char*          dsn,
                                          const corm_config_t* config,
                                          corm_t**             out);

/** Close a database connection deterministically and free all resources.
 *
 *  Deterministic shutdown contract:
 *  - Sets the closing barrier under the async lock so concurrent
 *    corm_query_async() submissions fail immediately with CORM_ERR_BUSY.
 *  - Refuses with CORM_ERR_BUSY (leaving the handle valid) if a transaction
 *    is still open (tx_depth > 0); commit or roll back first.
 *  - Cancels every incomplete in-flight corm_future_t associated with @p db
 *    (marking them cancelled and calling backend->interrupt() when supported
 *    so incomplete futures deterministically finish with CORM_ERR_ABORTED),
 *    joins every async worker pthread, drains async_inflight to 0, and frees
 *    internal query copies before closing the backend and freeing @p db.
 *  - Callers still holding a corm_future_t* handle may safely inspect its
 *    completed status/error/result and call corm_future_free() after
 *    corm_close() returns (corm_future_free() will not touch the closed db
 *    or double-join the worker thread).
 *  - CORM registers no atexit() or global destructor teardown hooks; embedders
 *    should invoke corm_close() / corm_close_ptr() explicitly in LIFO order.
 *
 *  The handle becomes invalid once this call returns CORM_OK: call it
 *  exactly once. Concurrent or repeated calls on the same non-NULL handle
 *  are undefined behavior. Use corm_close_ptr() when the pointer may be
 *  closed twice. */
CORM_API corm_err_t corm_close(corm_t* db);

/** Close a database connection and set @p dbp to NULL on success.
 *  Passing NULL or a pointer to NULL is a safe no-op.
 *  Inherits the deterministic async-worker join/drain guarantees of corm_close(). */
CORM_API corm_err_t corm_close_ptr(corm_t** dbp);

/** Ping the database to verify connectivity. */
CORM_API corm_err_t corm_ping(corm_t* db);

/** Perform an online hot backup of the database to @p dst_path.
 *  Implemented by backends that provide the optional backup() vtable hook
 *  (e.g. SQLite3 via sqlite3_backup_*()). Returns CORM_ERR_UNSUPPORTED on
 *  backends that do not support online file backup. */
CORM_API corm_err_t corm_backup(corm_t* db, const char* dst_path);

/** Return true when the connection's backend implements interrupt().
 *  When false, corm_future_cancel() only marks the future canceled and
 *  cannot abort an already executing query. */
CORM_API bool corm_backend_supports_interrupt(const corm_t* db);

/** Set a logging callback for SQL queries. Pass NULL to disable. */
CORM_API void corm_set_logger(corm_t* db, corm_logger_fn logger, void* user_data);

/** BEGIN a transaction. */
CORM_API corm_err_t corm_begin(corm_t* db);

/** COMMIT the current transaction. */
CORM_API corm_err_t corm_commit(corm_t* db);

/** Callback function type for corm_transaction(). Return CORM_OK to commit, or
 * error code to rollback. */
typedef corm_err_t (*corm_tx_fn)(corm_t* db, void* arg);

/** Execute a function within an automatic transaction block (BEGIN -> fn() ->
 * COMMIT/ROLLBACK). */
CORM_API corm_err_t corm_transaction(corm_t* db, corm_tx_fn fn, void* arg);

/** ROLLBACK the current transaction. */
CORM_API corm_err_t corm_rollback(corm_t* db);

/** Return true if a transaction is currently active on @p db (tx_depth > 0).
 *  Returns false if @p db is NULL or no transaction is active. */
CORM_API bool corm_in_transaction(const corm_t* db);

/** Return the current transaction nesting depth on @p db (0 = no active tx).
 *  Returns 0 if @p db is NULL. */
CORM_API int corm_tx_depth(const corm_t* db);

/** Set transaction isolation level before BEGIN.
 *  Emits "SET TRANSACTION ISOLATION LEVEL ..." then returns CORM_OK.
 *  Only takes effect on the next transaction. */
CORM_API corm_err_t corm_set_isolation(corm_t* db, corm_isolation_level_t level);

/** Create a named savepoint. Name must be alphanumeric (underscore/hyphen
 * allowed only). */
CORM_API corm_err_t corm_savepoint(corm_t* db, const char* name);

/** Roll back to a named savepoint without releasing it. */
CORM_API corm_err_t corm_rollback_to(corm_t* db, const char* name);

/** Release (forget) a named savepoint. */
CORM_API corm_err_t corm_release_savepoint(corm_t* db, const char* name);

/* ── Nested Transaction API (corm_tx_t) ── */

/** Begin a new transaction or savepoint context.
 *  At depth 0 issues BEGIN; at deeper levels issues SAVEPOINT.
 *  The returned corm_tx_t MUST be released with corm_tx_free() when done. */
CORM_API corm_err_t corm_tx_begin(corm_t* db, corm_tx_t** out);

/** Commit the current transaction or savepoint level.
 *  At depth 0 issues COMMIT; at deeper levels releases the savepoint. */
CORM_API corm_err_t corm_tx_commit(corm_tx_t* tx);

/** Rollback the current transaction or savepoint level.
 *  At depth 0 issues ROLLBACK; at deeper levels rolls back to the savepoint. */
CORM_API corm_err_t corm_tx_rollback(corm_tx_t* tx);

/** Create a named savepoint within the current transaction context. */
CORM_API corm_err_t corm_tx_savepoint(corm_tx_t* tx, const char* name);

/** Roll back to a named savepoint within the context. */
CORM_API corm_err_t corm_tx_rollback_to(corm_tx_t* tx, const char* name);

/** Release (forget) a named savepoint. */
CORM_API corm_err_t corm_tx_release_savepoint(corm_tx_t* tx, const char* name);

/** Free a transaction context. Automatically rolls back if still uncommitted. */
CORM_API void corm_tx_free(corm_tx_t* tx);

#if defined(__GNUC__) || defined(__clang__)
/** RAII scope guard cleanup function for corm_tx_t pointers. */
static inline void
corm_tx_auto_free_cleanup(corm_tx_t** txp)
{
    if (txp && *txp) {
        corm_tx_free(*txp);
        *txp = NULL;
    }
}
/** Automatic RAII cleanup macro for corm_tx_t pointers. */
#define CORM_AUTO_TX corm_tx_t* __attribute__((cleanup(corm_tx_auto_free_cleanup)))
#endif

/** Execute a raw SQL string (no binding). */
CORM_API corm_err_t corm_exec(corm_t* db, const char* sql);

/** Execute a raw SQL string (no binding) and optionally report rows affected.
 *  When @p out_affected is non-NULL, sets it to 0 on entry and writes the
 *  backend's affected row count atomically under the connection lock on
 *  success. */
CORM_API corm_err_t corm_exec_affected(corm_t* db, const char* sql, int64_t* out_affected);

/** Execute a raw SQL query with typed parameters.
 *  Placeholders are dialect-aware (? for SQLite/MySQL, $N for PostgreSQL, :N for Oracle).
 *  When config.rewrite_placeholders is true, unquoted/uncommented '?' placeholders are
 *  automatically rewritten to $1, $2... (PostgreSQL) or :1, :2... (Oracle). */
CORM_API corm_err_t corm_exec_params(corm_t*       db,
                                     const char*   sql,
                                     corm_value_t* params,
                                     int           param_count);

/** Execute a raw SQL query with typed parameters and optionally report rows affected.
 *  Honors config.rewrite_placeholders identically to corm_exec_params().
 *  When @p out_affected is non-NULL, sets it to 0 on entry and writes the
 *  backend's affected row count atomically under the connection lock on
 *  success. */
CORM_API corm_err_t corm_exec_params_affected(
    corm_t* db, const char* sql, corm_value_t* params, int param_count, int64_t* out_affected);

/** Execute a raw SQL query and return a result set. */
CORM_API corm_err_t corm_raw(corm_t* db, const char* sql, corm_result_t** out);

/** Execute a raw SQL query with typed parameters and return a result set.
 *  Placeholders are dialect-aware (? for SQLite/MySQL, $N for PostgreSQL, :N for Oracle).
 *  When config.rewrite_placeholders is true, unquoted/uncommented '?' placeholders are
 *  automatically rewritten to $1, $2... (PostgreSQL) or :1, :2... (Oracle). */
CORM_API corm_err_t corm_raw_params(
    corm_t* db, const char* sql, corm_value_t* params, int param_count, corm_result_t** out);

/** Return a static error string for an error code. */
CORM_API const char* corm_err_string(corm_err_t err);

/** Retrieve the last error from a connection into a corm_error_t struct.
 *  Returns a pointer to an internal error object; valid until the next
 *  corm call on the same connection. Returns NULL if db is NULL.
 *  The message/sql/backend fields must NOT be freed. */
CORM_API const corm_error_t* corm_get_error(const corm_t* db);

/** Reason the most recent corm_open() / corm_open_with_config() on the
 *  calling thread failed (no handle exists to query in that case).
 *  Returns NULL when the last open on this thread succeeded or none ran.
 *  The string is thread-local and owned by CORM. CORM never copies the DSN
 *  into it, but driver messages may name the host or user. It stays valid
 *  until the next open attempt on the same thread. */
CORM_API const char* corm_open_error(void);

/** Auto-migrate: create missing tables and add missing columns for the given
 * models. */
CORM_API corm_err_t corm_auto_migrate(corm_t* db, corm_model_t* models[], int model_count);

/** Create an index on a table column.
 *  If \p name is NULL, auto-generates "{prefix}_{table}_{column}" where
 *  prefix is "uidx" if CORM_FLAG_UNIQUE or "idx" otherwise.
 *  Returns CORM_OK even if the index already exists (uses IF NOT EXISTS). */
CORM_API corm_err_t corm_create_index(
    corm_t* db, const char* table, const char* column, const char* name, unsigned int flags);

/** Drop an index by name. */
CORM_API corm_err_t corm_drop_index(corm_t* db, const char* name);

/** Register all compiled-in backends (sqlite3, mysql, postgres, mongodb, oracle).
 *  Backends also self-register via constructor where supported; this explicit
 *  call is for static linking / environments without constructors.
 *  Returns CORM_OK, or the first backend registration error. */
CORM_API corm_err_t corm_init(void);

/** Register custom memory allocation callbacks for CORM (init-time only). */
CORM_API void corm_set_allocator(corm_malloc_fn  malloc_fn,
                                 corm_realloc_fn realloc_fn,
                                 corm_free_fn    free_fn,
                                 corm_strdup_fn  strdup_fn);

/** Register a backend implementation for a specific database type. */
CORM_API corm_err_t corm_register_backend(corm_backend_type_t type, corm_backend_t* backend);

/** Look up a registered backend by type. Returns NULL if not found. */
CORM_API corm_backend_t* corm_get_backend(corm_backend_type_t type);

/** Register a model on the connection for auto-migration and lookup. */
CORM_API corm_err_t corm_register_model(corm_t* db, corm_model_t* model);

/** Parse a DSN string into backend type and body (no I/O, no allocation).
 *
 *  Recognised schemes (matched case-insensitively, except mongodb which
 *  libmongoc requires in lowercase):
 *  | scheme                             | backend  | @p out_body          |
 *  |------------------------------------|----------|----------------------|
 *  | `sqlite3://`, `sqlite://`          | SQLite   | text after scheme    |
 *  | `mysql://`                         | MySQL    | text after scheme    |
 *  | `postgres://`, `postgresql://`     | Postgres | text after scheme    |
 *  | `mongodb://`, `mongodb+srv://`     | MongoDB  | the full URI         |
 *  | `oracle://`, `oci://`              | Oracle   | text after scheme    |
 *  Input without `scheme://` (a path, `:memory:`) and SQLite `file:` URIs
 *  route to SQLite with @p out_body == @p dsn.
 *
 *  @p out_body points into @p dsn (not a copy).
 *  @return CORM_OK; CORM_ERR_NULL for NULL arguments; CORM_ERR_DSN for an
 *          empty DSN, an unsupported `scheme://`, nothing after a known
 *          scheme, or whitespace around a URI-style DSN. corm_open() reports
 *          the specific reason through corm_open_error(). */
CORM_API corm_err_t corm_dsn_parse(const char*          dsn,
                                   corm_backend_type_t* out_type,
                                   const char**         out_body);

/** Find a registered model by table name. Returns NULL if not found. */
CORM_API corm_model_t* corm_find_model(corm_t* db, const char* table_name);

/** Find a field descriptor by name within a model. Returns NULL if not found.
 */
CORM_API corm_field_t* corm_find_field(corm_model_t* model, const char* field_name);

/** Extract a corm_value_t from a record struct field (zero-copy — pointer into
 * struct). */
CORM_API corm_value_t corm_field_get_value(void* record, corm_field_t* field);

/** Write a corm_value_t into a record struct field. */
CORM_API void corm_field_set_value(void* record, corm_field_t* field, corm_value_t* val);

/* ── High-Level CRUD Conveniences ── */

/** Find all records matching a WHERE clause. Populates an array of structs.
 *  When records != NULL, *count is required and specifies the array capacity on
 *  entry and the number of copied structs on return (returns CORM_ERR_BOUNDS if
 *  count == NULL or *count <= 0). When records == NULL, sets *count to total matches. */
CORM_API corm_err_t
corm_find_all(corm_t* db, corm_model_t* model, const char* where, void* records, int* count);

/** Find one record by WHERE condition. Populates a single struct. */
CORM_API corm_err_t corm_find_one(corm_t* db, corm_model_t* model, const char* where, void* record);

/** Count records matching a WHERE condition. Pass NULL for total count. */
CORM_API corm_err_t corm_count(corm_t* db, corm_model_t* model, const char* where, int* count);

/** Create a single record and return its insert ID. */
CORM_API corm_err_t corm_create_one(corm_t*       db,
                                    corm_model_t* model,
                                    void*         record,
                                    int64_t*      insert_id);

/** Update an existing record by primary key.
 *  If the model defines a CORM_FLAG_VERSION field, enforces optimistic locking
 *  (WHERE pk = ? AND version = ?, SET version = version + 1), returning
 *  CORM_ERR_CONFLICT on stale version and incrementing record's version on success. */
CORM_API corm_err_t corm_save(corm_t* db, corm_model_t* model, void* record);

/** Create multiple records in batched transactions. */
CORM_API corm_err_t corm_create_batch(
    corm_t* db, corm_model_t* model, void* records, int count, int batch_size, int* inserted_count);

/** Update multiple records identified by primary key in a transaction. */
CORM_API corm_err_t
corm_update_batch(corm_t* db, corm_model_t* model, void* records, int count, int* affected_count);

/** Delete multiple records identified by primary key in a transaction.
 *  Respects CORM_FLAG_SOFT_DELETE (performs UPDATE instead of DELETE). */
CORM_API corm_err_t
corm_delete_batch(corm_t* db, corm_model_t* model, void* records, int count, int* affected_count);

/* ── Dialect API ── */

/** Return "IF NOT EXISTS" clause for the given backend (empty for Oracle). */
CORM_API const char* corm_dialect_if_not_exists(corm_backend_type_t backend);
/** Return the dialect-specific identifier quote character as a string. */
CORM_API const char* corm_dialect_quote(corm_backend_type_t backend, const char* name);
/** Return the dialect-specific auto-increment SQL keyword/clause. */
CORM_API const char* corm_dialect_autoinc(corm_backend_type_t backend);
/** Write the column type name for a given field type into buf. */
CORM_API void corm_dialect_type_name_str(
    corm_backend_type_t backend, corm_field_type_t type, size_t size, char* buf, size_t bufsz);
/** Write the Nth placeholder string (?, $N, or :N) into buf. */
CORM_API void
corm_dialect_placeholder_str(corm_backend_type_t backend, int index, char* buf, size_t bufsz);
/** Build SQL from a query builder state. Used internally by exec/query. */
CORM_API corm_err_t corm_build_sql(corm_query_t* q, corm_strbuf_t* sql, corm_backend_type_t bt);

/* ── Versioning & ABI Compatibility ── */

/** Return the compiled library version string (e.g. "1.0.0"). */
CORM_API const char* corm_version(void);

/** Return the ABI version compiled into the linked CORM library. */
CORM_API uint32_t corm_library_abi_version(void);

/** Return the ABI version embedded in a connection handle. */
CORM_API uint32_t corm_abi_version(const corm_t* db);

/** Verify that both @p db and the linked library match @p expected_abi. */
CORM_API corm_err_t corm_check_abi_version(const corm_t* db, uint32_t expected_abi);

/** Check whether the connection and linked library match the caller's
 *  compile-time CORM_ABI_VERSION. Returns CORM_OK if compatible,
 *  CORM_ERR_MISMATCH if not, or CORM_ERR_NULL if @p db is NULL. */
static inline corm_err_t
corm_check_abi(const corm_t* db)
{
    return corm_check_abi_version(db, CORM_ABI_VERSION);
}

#if defined(__GNUC__) || defined(__clang__)
/** Lexical-scope RAII cleanup helper for local corm_t* variables (NOT atexit).
 *  Ignores the corm_err_t returned by corm_close_ptr(). Library/server
 *  integrators managing long-lived connections should call corm_close() or
 *  corm_close_ptr() explicitly in deterministic LIFO teardown instead. */
static inline void
corm_auto_db_cleanup(corm_t** dbp)
{
    (void)corm_close_ptr(dbp);
}
/** Automatic lexical-scope RAII cleanup macro for local corm_t* pointers. */
#define CORM_AUTO_DB corm_t* __attribute__((cleanup(corm_auto_db_cleanup)))
#endif

#ifdef __cplusplus
}
#endif
#endif /* CORM_H */
