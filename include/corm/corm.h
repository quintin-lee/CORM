/**
 * @file corm.h
 * @brief Aggregate public API header for CORM database connections, transactions, CRUD, and queries.
 */
#ifndef CORM_H
#define CORM_H

#ifdef __cplusplus
extern "C" {
#endif

#include "corm/backend.h"
#include "corm/cache.h"
#include "corm/config.h"
#include "corm/migrator.h"
#include "corm/model.h"
#include "corm/pool.h"
#include "corm/query.h"
#include "corm/result.h"
#include "corm/types.h"
#include "corm/expr.h"

/** Opaque database connection handle. All operations go through this. */
struct corm;
typedef struct corm corm_t;

/** Opaque transaction context handle. Enables nested transactions via savepoints. */
struct corm_tx;
typedef struct corm_tx corm_tx_t;

/* ── Connection & Transaction API ── */

/** Open a database connection.
 *  DSN format: "sqlite3:///path/to/db" or "sqlite3://:memory:". */
extern corm_err_t corm_open(const char* dsn, corm_t** out);

/** Open a connection with custom config (pool limits, timeouts, logging). */
extern corm_err_t corm_open_with_config(const char* dsn, corm_config_t config, corm_t** out);

/** Close a database connection and free all resources.
 *  The handle becomes invalid after this call: call it exactly once.
 *  Concurrent or repeated calls on the same non-NULL handle are undefined
 *  behavior. Use corm_close_ptr() when the pointer may be closed twice. */
extern corm_err_t corm_close(corm_t* db);

/** Close a database connection and set @p dbp to NULL on success.
 *  Passing NULL or a pointer to NULL is a safe no-op. */
extern corm_err_t corm_close_ptr(corm_t** dbp);

/** Ping the database to verify connectivity. */
extern corm_err_t corm_ping(corm_t* db);

/** Return true when the connection's backend implements interrupt().
 *  When false, corm_future_cancel() only marks the future canceled and
 *  cannot abort an already executing query. */
extern bool corm_backend_supports_interrupt(corm_t* db);

/** Set a logging callback for SQL queries. Pass NULL to disable. */
extern void corm_set_logger(corm_t* db, corm_logger_fn logger, void* user_data);

/** BEGIN a transaction. */
extern corm_err_t corm_begin(corm_t* db);

/** COMMIT the current transaction. */
extern corm_err_t corm_commit(corm_t* db);

/** Callback function type for corm_transaction(). Return CORM_OK to commit, or
 * error code to rollback. */
typedef corm_err_t (*corm_tx_fn)(corm_t* db, void* arg);

/** Execute a function within an automatic transaction block (BEGIN -> fn() ->
 * COMMIT/ROLLBACK). */
extern corm_err_t corm_transaction(corm_t* db, corm_tx_fn fn, void* arg);

/** ROLLBACK the current transaction. */
extern corm_err_t corm_rollback(corm_t* db);

/** Set transaction isolation level before BEGIN.
 *  Emits "SET TRANSACTION ISOLATION LEVEL ..." then returns CORM_OK.
 *  Only takes effect on the next transaction. */
extern corm_err_t corm_set_isolation(corm_t* db, corm_isolation_level_t level);

/** Create a named savepoint. Name must be alphanumeric (underscore/hyphen
 * allowed only). */
extern corm_err_t corm_savepoint(corm_t* db, const char* name);

/** Roll back to a named savepoint without releasing it. */
extern corm_err_t corm_rollback_to(corm_t* db, const char* name);

/** Release (forget) a named savepoint. */
extern corm_err_t corm_release_savepoint(corm_t* db, const char* name);

/* ── Nested Transaction API (corm_tx_t) ── */

/** Begin a new transaction or savepoint context.
 *  At depth 0 issues BEGIN; at deeper levels issues SAVEPOINT.
 *  The returned corm_tx_t MUST be released with corm_tx_free() when done. */
extern corm_err_t corm_tx_begin(corm_t* db, corm_tx_t** out);

/** Commit the current transaction or savepoint level.
 *  At depth 0 issues COMMIT; at deeper levels releases the savepoint. */
extern corm_err_t corm_tx_commit(corm_tx_t* tx);

/** Rollback the current transaction or savepoint level.
 *  At depth 0 issues ROLLBACK; at deeper levels rolls back to the savepoint. */
extern corm_err_t corm_tx_rollback(corm_tx_t* tx);

/** Create a named savepoint within the current transaction context. */
extern corm_err_t corm_tx_savepoint(corm_tx_t* tx, const char* name);

/** Roll back to a named savepoint within the context. */
extern corm_err_t corm_tx_rollback_to(corm_tx_t* tx, const char* name);

/** Release (forget) a named savepoint. */
extern corm_err_t corm_tx_release_savepoint(corm_tx_t* tx, const char* name);

/** Free a transaction context. Automatically rolls back if still uncommitted. */
extern void corm_tx_free(corm_tx_t* tx);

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
extern corm_err_t corm_exec(corm_t* db, const char* sql);

/** Execute a raw SQL query with typed parameters.
 *  Placeholders are dialect-aware (? for SQLite/MySQL, $N for PostgreSQL). */
extern corm_err_t
corm_exec_params(corm_t* db, const char* sql, corm_value_t* params, int param_count);

/** Execute a raw SQL query and return a result set. */
extern corm_err_t corm_raw(corm_t* db, const char* sql, corm_result_t** out);

/** Execute a raw SQL query with typed parameters and return a result set.
 *  Placeholders are dialect-aware (? for SQLite/MySQL, $N for PostgreSQL). */
extern corm_err_t corm_raw_params(
    corm_t* db, const char* sql, corm_value_t* params, int param_count, corm_result_t** out);

/** Return a static error string for an error code. */
extern const char* corm_err_string(corm_err_t err);

/** Retrieve the last error from a connection into a corm_error_t struct.
 *  Returns a pointer to an internal error object; valid until the next
 *  corm call on the same connection. Returns NULL if db is NULL.
 *  The message/sql/backend fields must NOT be freed. */
extern const corm_error_t* corm_get_error(const corm_t* db);

/** Retrieve the last error as a formatted string.
 *  DEPRECATED — prefer corm_get_error() for structured access. */
extern corm_err_t corm_last_error(corm_t* db, char* buf, size_t bufsz);

/** Reason the most recent corm_open() / corm_open_with_config() on the
 *  calling thread failed (no handle exists to query in that case).
 *  Returns NULL when the last open on this thread succeeded or none ran.
 *  The string is thread-local and owned by CORM. CORM never copies the DSN
 *  into it, but driver messages may name the host or user. It stays valid
 *  until the next open attempt on the same thread. */
extern const char* corm_open_error(void);

/** Auto-migrate: create missing tables and add missing columns for the given
 * models. */
extern corm_err_t corm_auto_migrate(corm_t* db, corm_model_t* models[], int model_count);

/** Create an index on a table column.
 *  If \p name is NULL, auto-generates "{prefix}_{table}_{column}" where
 *  prefix is "uidx" if CORM_FLAG_UNIQUE or "idx" otherwise.
 *  Returns CORM_OK even if the index already exists (uses IF NOT EXISTS). */
extern corm_err_t corm_create_index(
    corm_t* db, const char* table, const char* column, const char* name, unsigned int flags);

/** Drop an index by name. */
extern corm_err_t corm_drop_index(corm_t* db, const char* name);

/** Register all compiled-in backends (sqlite3, mysql, postgres, mongodb).
 *  Backends also self-register via constructor where supported; this explicit
 *  call is for static linking / environments without constructors.
 *  Returns CORM_OK, or the first backend registration error. */
extern corm_err_t corm_init(void);

/** Register custom memory allocation callbacks for CORM. */
extern void corm_set_allocator(corm_malloc_fn  malloc_fn,
                               corm_realloc_fn realloc_fn,
                               corm_free_fn    free_fn,
                               corm_strdup_fn  strdup_fn);

/** Register a backend implementation for a specific database type. */
extern corm_err_t corm_register_backend(corm_backend_type_t type, corm_backend_t* backend);

/** Look up a registered backend by type. Returns NULL if not found. */
extern corm_backend_t* corm_get_backend(corm_backend_type_t type);

/** Register a model on the connection for auto-migration and lookup. */
extern corm_err_t corm_register_model(corm_t* db, corm_model_t* model);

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
extern corm_err_t
corm_dsn_parse(const char* dsn, corm_backend_type_t* out_type, const char** out_body);

/** Set custom memory allocator hooks for a specific connection.
 *
 *  CORM-layer allocations owned by this connection are routed through these
 *  hooks: the error strings (err_msg/err_sql), query-builder state (bound
 *  params, CTE snapshots, select/order/set item arrays), batch parameter
 *  arrays, and the payload of result sets created by CORM itself (preloaded
 *  relation sub-results). Everything else stays on the process-wide
 *  allocator: SQL text buffers (corm_strbuf_*), the expression tree, the
 *  model registry, pool/cache bookkeeping, and driver-internal allocations
 *  — including result containers, column names and row values filled in by
 *  the backend's own query implementation.
 *
 *  Each block is freed through the connection's current hooks, so switching
 *  allocators while allocations are outstanding requires both allocators to
 *  stay callable until the connection is closed (a realloc through the new
 *  hook may move memory the old hook allocated).
 *
 *  Passing NULL for a callback keeps the corresponding global hook
 *  (corm_set_allocator()). Hook updates are atomic, so reads on the
 *  allocation path stay lock-free; the call itself is thread-safe. */
extern void corm_set_connection_allocator(corm_t*         db,
                                          corm_malloc_fn  malloc_fn,
                                          corm_realloc_fn realloc_fn,
                                          corm_free_fn    free_fn,
                                          corm_strdup_fn  strdup_fn);

/** Find a registered model by table name. Returns NULL if not found. */
extern corm_model_t* corm_find_model(corm_t* db, const char* table_name);

/** Find a field descriptor by name within a model. Returns NULL if not found.
 */
extern corm_field_t* corm_find_field(corm_model_t* model, const char* field_name);

/** Extract a corm_value_t from a record struct field (zero-copy — pointer into
 * struct). */
extern corm_value_t corm_field_get_value(void* record, corm_field_t* field);

/** Write a corm_value_t into a record struct field. */
extern void corm_field_set_value(void* record, corm_field_t* field, corm_value_t* val);

/* ── High-Level CRUD Conveniences ── */

/** Find all records matching a WHERE clause. Populates an array of structs.
 *  When records != NULL, *count is required and specifies the array capacity on
 *  entry and the number of copied structs on return (returns CORM_ERR_BOUNDS if
 *  count == NULL or *count <= 0). When records == NULL, sets *count to total matches. */
extern corm_err_t
corm_find_all(corm_t* db, corm_model_t* model, const char* where, void* records, int* count);

/** Find one record by WHERE condition. Populates a single struct. */
extern corm_err_t corm_find_one(corm_t* db, corm_model_t* model, const char* where, void* record);

/** Count records matching a WHERE condition. Pass NULL for total count. */
extern corm_err_t corm_count(corm_t* db, corm_model_t* model, const char* where, int* count);

/** Create a single record and return its insert ID. */
extern corm_err_t
corm_create_one(corm_t* db, corm_model_t* model, void* record, int64_t* insert_id);

/** Update an existing record by primary key.
 *  If the model defines a CORM_FLAG_VERSION field, enforces optimistic locking
 *  (WHERE pk = ? AND version = ?, SET version = version + 1), returning
 *  CORM_ERR_CONFLICT on stale version and incrementing record's version on success. */
extern corm_err_t corm_save(corm_t* db, corm_model_t* model, void* record);

/** Create multiple records in batched transactions. */
extern corm_err_t corm_create_batch(
    corm_t* db, corm_model_t* model, void* records, int count, int batch_size, int* inserted_count);

/** Update multiple records identified by primary key in a transaction. */
extern corm_err_t
corm_update_batch(corm_t* db, corm_model_t* model, void* records, int count, int* affected_count);

/** Delete multiple records identified by primary key in a transaction.
 *  Respects CORM_FLAG_SOFT_DELETE (performs UPDATE instead of DELETE). */
extern corm_err_t
corm_delete_batch(corm_t* db, corm_model_t* model, void* records, int count, int* affected_count);

/* ── Dialect API ── */

/** Return "IF NOT EXISTS" for every backend (the argument is currently ignored). */
extern const char* corm_dialect_if_not_exists(corm_backend_type_t backend);
/** Return the dialect-specific identifier quote character as a string. */
extern const char* corm_dialect_quote(corm_backend_type_t backend, const char* name);
/** Return the dialect-specific AUTO_INCREMENT clause (empty for non-MySQL). */
extern const char* corm_dialect_autoinc(corm_backend_type_t backend);
/** Write the column type name for a given field type into buf. */
extern void corm_dialect_type_name_str(
    corm_backend_type_t backend, corm_field_type_t type, size_t size, char* buf, size_t bufsz);
/** Write the Nth placeholder string (? or $N) into buf. */
extern void
corm_dialect_placeholder_str(corm_backend_type_t backend, int index, char* buf, size_t bufsz);
/** Build SQL from a query builder state. Used internally by exec/query. */
extern corm_err_t corm_build_sql(corm_query_t* q, corm_strbuf_t* sql, corm_backend_type_t bt);

/* ── ABI Compatibility ── */

/** Return the ABI version embedded in a connection handle. */
extern uint32_t corm_abi_version(const corm_t* db);

/** Check whether the connection's ABI version matches the compile-time
 *  CORM_ABI_VERSION. Returns CORM_OK if compatible, CORM_ERR_MISMATCH if not.
 *  Use this when loading corm as a shared library from a separately-built
 *  consumer. */
extern corm_err_t corm_check_abi(const corm_t* db);

/* ── RAII Scope-Guard Macros ── */

/** RAII scope guard cleanup function for corm_t pointers (corm_close_ptr). */
static inline void
corm_auto_db_cleanup(corm_t** dbp)
{
    (void)corm_close_ptr(dbp);
}

#if defined(__GNUC__) || defined(__clang__)
/** Automatic RAII cleanup macro for database connection pointers. */
#define CORM_AUTO_DB corm_t* __attribute__((cleanup(corm_auto_db_cleanup)))
#endif

#ifdef __cplusplus
}
#endif
#endif /* CORM_H */
