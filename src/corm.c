#include "corm/corm_pub.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "internal/corm_internal.h"

/*
 * Macro to generate a locked wrapper for a corm_err_t-returning backend
 * hook that takes only (corm_t* db). Acquires db->backend_lock around the
 * call so concurrent exec/query and attribution getters cannot interleave.
 */
#define CORM_LOCKED_ERR_FUNC1(name, fn)                                                            \
    static corm_err_t name(corm_t* db)                                                             \
    {                                                                                              \
        if (!db || !db->backend_real || !db->backend_real->fn)                                     \
            return CORM_ERR_NULL;                                                                  \
        pthread_mutex_lock(&db->backend_lock);                                                     \
        corm_err_t err = db->backend_real->fn(db);                                                 \
        pthread_mutex_unlock(&db->backend_lock);                                                   \
        return err;                                                                                \
    }

/*
 * Macro to generate a locked wrapper for a value-returning backend hook
 * that takes only (corm_t* db). Returns null_val when db or fn is NULL.
 */
#define CORM_LOCKED_VAL_FUNC1(name, ret_type, fn, null_val)                                        \
    static ret_type name(corm_t* db)                                                               \
    {                                                                                              \
        if (!db || !db->backend_real || !db->backend_real->fn)                                     \
            return (null_val);                                                                     \
        pthread_mutex_lock(&db->backend_lock);                                                     \
        ret_type v = db->backend_real->fn(db);                                                     \
        pthread_mutex_unlock(&db->backend_lock);                                                   \
        return v;                                                                                  \
    }

/* Per-thread error-string copy storage, keyed by pthread so that memory is
 * freed automatically when a thread exits (prevents ASan/UBSan/TSan leak
 * reports on thread-local allocations that outlive the thread). */
typedef struct {
    char* msg;
    char* sql;
} corm_error_tls_t;

/* Lock-free atomic allocator hooks: corm_set_allocator may run concurrently
 * with allocation calls from pool/async worker threads without lock contention.
 */
static _Atomic(corm_malloc_fn)  g_malloc_fn = malloc;
static _Atomic(corm_realloc_fn) g_realloc_fn = realloc;
static _Atomic(corm_free_fn)    g_free_fn = free;
static _Atomic(corm_strdup_fn)  g_strdup_fn = strdup;

static pthread_key_t              corm_error_tls_key;
static pthread_once_t             corm_error_tls_key_once = PTHREAD_ONCE_INIT;
static _Thread_local corm_error_t corm_error_storage;

void
corm_set_allocator(corm_malloc_fn  malloc_fn,
                   corm_realloc_fn realloc_fn,
                   corm_free_fn    free_fn,
                   corm_strdup_fn  strdup_fn)
{
    atomic_store_explicit(&g_malloc_fn, malloc_fn ? malloc_fn : malloc, memory_order_release);
    atomic_store_explicit(&g_realloc_fn, realloc_fn ? realloc_fn : realloc, memory_order_release);
    atomic_store_explicit(&g_free_fn, free_fn ? free_fn : free, memory_order_release);
    atomic_store_explicit(&g_strdup_fn, strdup_fn ? strdup_fn : strdup, memory_order_release);
}

void*
corm_malloc(size_t size)
{
    corm_malloc_fn fn = atomic_load_explicit(&g_malloc_fn, memory_order_acquire);
    return fn(size);
}

void*
corm_realloc(void* ptr, size_t size)
{
    corm_realloc_fn fn = atomic_load_explicit(&g_realloc_fn, memory_order_acquire);
    return fn(ptr, size);
}

void
corm_free(void* ptr)
{
    if (ptr) {
        corm_free_fn fn = atomic_load_explicit(&g_free_fn, memory_order_acquire);
        fn(ptr);
    }
}

char*
corm_strdup(const char* s)
{
    if (!s) {
        return NULL;
    }
    corm_strdup_fn fn = atomic_load_explicit(&g_strdup_fn, memory_order_acquire);
    return fn(s);
}

void*
corm_calloc(size_t num, size_t size)
{
    if (size != 0 && num > SIZE_MAX / size) {
        return NULL;
    }
    size_t         total = num * size;
    corm_malloc_fn fn = atomic_load_explicit(&g_malloc_fn, memory_order_acquire);
    void*          ptr = fn(total);
    if (ptr) {
        memset(ptr, 0, total);
    }
    return ptr;
}

corm_err_t
corm_dsn_parse(const char* dsn, corm_backend_type_t* out_type, const char** out_body)
{
    if (!dsn || !out_type || !out_body) {
        return CORM_ERR_NULL;
    }

    if (strncmp(dsn, "sqlite3://", 10) == 0) {
        *out_type = CORM_BACKEND_SQLITE;
        *out_body = dsn + 10;
    } else if (strncmp(dsn, "sqlite://", 9) == 0) {
        *out_type = CORM_BACKEND_SQLITE;
        *out_body = dsn + 9;
    } else if (strncmp(dsn, "mysql://", 8) == 0) {
        *out_type = CORM_BACKEND_MYSQL;
        *out_body = dsn + 8;
    } else if (strncmp(dsn, "postgres://", 11) == 0) {
        *out_type = CORM_BACKEND_POSTGRES;
        *out_body = dsn + 11;
    } else if (strncmp(dsn, "postgresql://", 13) == 0) {
        *out_type = CORM_BACKEND_POSTGRES;
        *out_body = dsn + 13;
    } else if (strncmp(dsn, "mongodb://", 10) == 0 || strncmp(dsn, "mongodb+srv://", 14) == 0) {
        *out_type = CORM_BACKEND_MONGODB;
        *out_body = dsn; /* libmongoc consumes full URI */
    } else {
        *out_type = CORM_BACKEND_SQLITE;
        *out_body = dsn;
    }
    return CORM_OK;
}

/* ── Core API ── */

corm_err_t
corm_open(const char* dsn, corm_t** out)
{
    corm_config_t config = CORM_DEFAULT_CONFIG;
    return corm_open_with_config(dsn, config, out);
}

/* Serialize backend traffic on one handle: async workers and sync callers
 * share db->conn, db->stmt_cache and db error state. Recursive: backend
 * begin/commit call back into exec. */

static corm_err_t
corm_locked_exec(corm_t* db, const char* sql, corm_value_t* params, int param_count)
{
    if (!db || !db->backend_real || !db->backend_real->exec) {
        return CORM_ERR_NULL;
    }
    pthread_mutex_lock(&db->backend_lock);
    corm_err_t err = db->backend_real->exec(db, sql, params, param_count);
    pthread_mutex_unlock(&db->backend_lock);
    return err;
}

static corm_err_t
corm_locked_exec2(corm_t*       db,
                  const char*   sql,
                  corm_value_t* params,
                  int           param_count,
                  int64_t*      out_last_id,
                  int*          out_affected)
{
    if (!db || !db->backend_real || !db->backend_real->exec2) {
        return CORM_ERR_NULL;
    }
    pthread_mutex_lock(&db->backend_lock);
    corm_err_t err =
        db->backend_real->exec2(db, sql, params, param_count, out_last_id, out_affected);
    pthread_mutex_unlock(&db->backend_lock);
    return err;
}

static corm_err_t
corm_locked_query(
    corm_t* db, const char* sql, corm_value_t* params, int param_count, struct corm_result** out)
{
    if (!db || !db->backend_real || !db->backend_real->query) {
        return CORM_ERR_NULL;
    }
    pthread_mutex_lock(&db->backend_lock);
    corm_err_t err = db->backend_real->query(db, sql, params, param_count, out);
    pthread_mutex_unlock(&db->backend_lock);
    return err;
}

CORM_LOCKED_ERR_FUNC1(corm_locked_ping, ping);

/* Attribution getters run under the same lock so a value can never be read
 * while another thread's exec is in flight (see exec->getter pairing at the
 * call sites, which extends this critical section across both calls). */
CORM_LOCKED_VAL_FUNC1(corm_locked_last_id, int64_t, last_insert_id, 0);
CORM_LOCKED_VAL_FUNC1(corm_locked_affected, int, rows_affected, 0);

static corm_err_t
corm_locked_find_query(corm_t* db, const struct corm_query* q, struct corm_result** out)
{
    if (!db || !db->backend_real || !db->backend_real->find_query) {
        return CORM_ERR_NULL;
    }
    pthread_mutex_lock(&db->backend_lock);
    corm_err_t err = db->backend_real->find_query(db, q, out);
    pthread_mutex_unlock(&db->backend_lock);
    return err;
}

static corm_err_t
corm_locked_insert_record(corm_t*                  db,
                          const struct corm_model* model,
                          const void*              record,
                          int64_t*                 out_insert_id)
{
    if (!db || !db->backend_real || !db->backend_real->insert_record) {
        return CORM_ERR_NULL;
    }
    pthread_mutex_lock(&db->backend_lock);
    corm_err_t err = db->backend_real->insert_record(db, model, record, out_insert_id);
    pthread_mutex_unlock(&db->backend_lock);
    return err;
}

static corm_err_t
corm_locked_insert_batch(
    corm_t* db, const struct corm_model* model, const void* records, int count, int* out_inserted)
{
    if (!db || !db->backend_real || !db->backend_real->insert_batch) {
        return CORM_ERR_NULL;
    }
    pthread_mutex_lock(&db->backend_lock);
    corm_err_t err = db->backend_real->insert_batch(db, model, records, count, out_inserted);
    pthread_mutex_unlock(&db->backend_lock);
    return err;
}

static corm_err_t
corm_locked_update_query(corm_t* db, const struct corm_query* q, int* out_affected)
{
    if (!db || !db->backend_real || !db->backend_real->update_query) {
        return CORM_ERR_NULL;
    }
    pthread_mutex_lock(&db->backend_lock);
    corm_err_t err = db->backend_real->update_query(db, q, out_affected);
    pthread_mutex_unlock(&db->backend_lock);
    return err;
}

static corm_err_t
corm_locked_delete_query(corm_t* db, const struct corm_query* q, int* out_affected)
{
    if (!db || !db->backend_real || !db->backend_real->delete_query) {
        return CORM_ERR_NULL;
    }
    pthread_mutex_lock(&db->backend_lock);
    corm_err_t err = db->backend_real->delete_query(db, q, out_affected);
    pthread_mutex_unlock(&db->backend_lock);
    return err;
}

static corm_err_t
corm_locked_aggregate_query(corm_t*                  db,
                            const struct corm_query* q,
                            corm_agg_op_t            op,
                            const char*              field,
                            corm_value_t*            out_val)
{
    if (!db || !db->backend_real || !db->backend_real->aggregate_query) {
        return CORM_ERR_NULL;
    }
    pthread_mutex_lock(&db->backend_lock);
    corm_err_t err = db->backend_real->aggregate_query(db, q, op, field, out_val);
    pthread_mutex_unlock(&db->backend_lock);
    return err;
}

static corm_err_t
corm_locked_ensure_model(corm_t* db, const struct corm_model* model)
{
    if (!db || !db->backend_real || !db->backend_real->ensure_model) {
        return CORM_ERR_NULL;
    }
    pthread_mutex_lock(&db->backend_lock);
    corm_err_t err = db->backend_real->ensure_model(db, model);
    pthread_mutex_unlock(&db->backend_lock);
    return err;
}

CORM_LOCKED_ERR_FUNC1(corm_locked_begin, begin);
CORM_LOCKED_ERR_FUNC1(corm_locked_commit, commit);
CORM_LOCKED_ERR_FUNC1(corm_locked_rollback, rollback);

static size_t
corm_locked_escape_string(corm_t* db, char* dst, const char* src, size_t len)
{
    if (!db || !db->backend_real || !db->backend_real->escape_string) {
        return 0;
    }
    pthread_mutex_lock(&db->backend_lock);
    size_t n = db->backend_real->escape_string(db, dst, src, len);
    pthread_mutex_unlock(&db->backend_lock);
    return n;
}

static corm_err_t
corm_locked_describe_table(corm_t* db, const char* table_name, corm_column_info_t** out, int* count)
{
    if (!db || !db->backend_real || !db->backend_real->describe_table) {
        return CORM_ERR_NULL;
    }
    pthread_mutex_lock(&db->backend_lock);
    corm_err_t err = db->backend_real->describe_table(db, table_name, out, count);
    pthread_mutex_unlock(&db->backend_lock);
    return err;
}

static corm_err_t
corm_locked_describe_indexes(corm_t*             db,
                             const char*         table_name,
                             corm_index_info_t** out,
                             int*                count)
{
    if (!db || !db->backend_real || !db->backend_real->describe_indexes) {
        return CORM_ERR_NULL;
    }
    pthread_mutex_lock(&db->backend_lock);
    corm_err_t err = db->backend_real->describe_indexes(db, table_name, out, count);
    pthread_mutex_unlock(&db->backend_lock);
    return err;
}

static corm_err_t
corm_locked_advisory_lock(corm_t* db, int64_t lock_id)
{
    if (!db || !db->backend_real || !db->backend_real->advisory_lock) {
        return CORM_ERR_NULL;
    }
    pthread_mutex_lock(&db->backend_lock);
    corm_err_t err = db->backend_real->advisory_lock(db, lock_id);
    pthread_mutex_unlock(&db->backend_lock);
    return err;
}

static corm_err_t
corm_locked_advisory_unlock(corm_t* db, int64_t lock_id)
{
    if (!db || !db->backend_real || !db->backend_real->advisory_unlock) {
        return CORM_ERR_NULL;
    }
    pthread_mutex_lock(&db->backend_lock);
    corm_err_t err = db->backend_real->advisory_unlock(db, lock_id);
    pthread_mutex_unlock(&db->backend_lock);
    return err;
}

static corm_err_t
corm_locked_create_index(
    corm_t* db, const char* table, const char* column, const char* name, unsigned int flags)
{
    if (!db || !db->backend_real || !db->backend_real->create_index) {
        return CORM_ERR_NULL;
    }
    pthread_mutex_lock(&db->backend_lock);
    corm_err_t err = db->backend_real->create_index(db, table, column, name, flags);
    pthread_mutex_unlock(&db->backend_lock);
    return err;
}

static corm_err_t
corm_locked_drop_index(corm_t* db, const char* table, const char* name)
{
    if (!db || !db->backend_real || !db->backend_real->drop_index) {
        return CORM_ERR_NULL;
    }
    pthread_mutex_lock(&db->backend_lock);
    corm_err_t err = db->backend_real->drop_index(db, table, name);
    pthread_mutex_unlock(&db->backend_lock);
    return err;
}

corm_err_t
corm_open_with_config(const char* dsn, corm_config_t config, corm_t** out)
{
    if (!dsn || !out) {
        return CORM_ERR_NULL;
    }

    corm_t*    db = NULL;
    corm_err_t err = CORM_OK;
    bool       lock_init = false;
    bool       reg_init = false;
    bool       cache_created = false;

    db = (corm_t*)corm_calloc(1, sizeof(corm_t));
    if (!db) {
        return CORM_ERR_NOMEM;
    }

    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    if (pthread_mutex_init(&db->backend_lock, &attr) != 0) {
        corm_free(db);
        return CORM_ERR_NOMEM;
    }
    pthread_mutexattr_destroy(&attr);
    lock_init = true;

    db->config = config;
    db->abi_version = CORM_ABI_VERSION;
    db->last_err = CORM_OK;
    db->err_msg = NULL;
    db->err_sql = NULL;
    db->last_error_sql = NULL;
    db->os_errno = 0;

    /* Initialize per-connection allocators to global defaults */
    db->malloc_fn = atomic_load_explicit(&g_malloc_fn, memory_order_acquire);
    db->realloc_fn = atomic_load_explicit(&g_realloc_fn, memory_order_acquire);
    db->free_fn = atomic_load_explicit(&g_free_fn, memory_order_acquire);
    db->strdup_fn = atomic_load_explicit(&g_strdup_fn, memory_order_acquire);
    db->owning_pool = NULL;
    db->tx_depth = 0;
    db->sp_count = 0;
    db->sp_seq = 0;
    corm_sha256_bytes(dsn, strlen(dsn), db->dsn_hash);

    /* Init model registry */
    err = corm_model_registry_init(&db->registry);
    if (err != CORM_OK) {
        goto cleanup;
    }
    reg_init = true;

    /* Init statement cache (configurable size, default 64) */
    db->stmt_cache = NULL;
    size_t cache_size = (size_t)(db->config.stmt_cache_size > 0 ? db->config.stmt_cache_size : 64);
    err = corm_stmt_cache_create(cache_size, &db->stmt_cache);
    if (err != CORM_OK || !db->stmt_cache) {
        err = (err != CORM_OK) ? err : CORM_ERR_NOMEM;
        goto cleanup;
    }
    cache_created = true;

    /* Parse DSN and get backend */
    const char*         dsn_body;
    corm_backend_type_t backend_type;
    err = corm_dsn_parse(dsn, &backend_type, &dsn_body);
    if (err != CORM_OK) {
        goto cleanup;
    }

    db->backend = corm_get_backend(backend_type);
    if (!db->backend) {
        corm_set_err_msg(db,
                         "Backend '%s' not found",
                         backend_type == CORM_BACKEND_MYSQL      ? "mysql"
                         : backend_type == CORM_BACKEND_POSTGRES ? "postgres"
                         : backend_type == CORM_BACKEND_MONGODB  ? "mongodb"
                                                                 : "sqlite3");
        err = CORM_ERR_NOTFOUND;
        goto cleanup;
    }

    /* Per-handle ops copy: exec/query run under backend_lock so async
   * workers and sync callers cannot share conn/stmt_cache concurrently. */
    db->backend_real = db->backend;
    db->backend_ops = *db->backend;
    db->backend_ops.exec = db->backend_real->exec ? corm_locked_exec : NULL;
    db->backend_ops.exec2 = db->backend_real->exec2 ? corm_locked_exec2 : NULL;
    db->backend_ops.query = db->backend_real->query ? corm_locked_query : NULL;
    db->backend_ops.last_insert_id = db->backend_real->last_insert_id ? corm_locked_last_id : NULL;
    db->backend_ops.rows_affected = db->backend_real->rows_affected ? corm_locked_affected : NULL;
    db->backend_ops.find_query = db->backend_real->find_query ? corm_locked_find_query : NULL;
    db->backend_ops.insert_record =
        db->backend_real->insert_record ? corm_locked_insert_record : NULL;
    db->backend_ops.insert_batch = db->backend_real->insert_batch ? corm_locked_insert_batch : NULL;
    db->backend_ops.update_query = db->backend_real->update_query ? corm_locked_update_query : NULL;
    db->backend_ops.delete_query = db->backend_real->delete_query ? corm_locked_delete_query : NULL;
    db->backend_ops.aggregate_query =
        db->backend_real->aggregate_query ? corm_locked_aggregate_query : NULL;
    db->backend_ops.ensure_model = db->backend_real->ensure_model ? corm_locked_ensure_model : NULL;
    db->backend_ops.ping = db->backend_real->ping ? corm_locked_ping : NULL;
    db->backend_ops.begin = db->backend_real->begin ? corm_locked_begin : NULL;
    db->backend_ops.commit = db->backend_real->commit ? corm_locked_commit : NULL;
    db->backend_ops.rollback = db->backend_real->rollback ? corm_locked_rollback : NULL;
    db->backend_ops.escape_string =
        db->backend_real->escape_string ? corm_locked_escape_string : NULL;
    db->backend_ops.describe_table =
        db->backend_real->describe_table ? corm_locked_describe_table : NULL;
    db->backend_ops.describe_indexes =
        db->backend_real->describe_indexes ? corm_locked_describe_indexes : NULL;
    db->backend_ops.advisory_lock =
        db->backend_real->advisory_lock ? corm_locked_advisory_lock : NULL;
    db->backend_ops.advisory_unlock =
        db->backend_real->advisory_unlock ? corm_locked_advisory_unlock : NULL;
    db->backend_ops.create_index = db->backend_real->create_index ? corm_locked_create_index : NULL;
    db->backend_ops.drop_index = db->backend_real->drop_index ? corm_locked_drop_index : NULL;
    db->backend = &db->backend_ops;

    if (!db->backend->open) {
        err = CORM_ERR_NOBACKEND;
        goto cleanup;
    }

    /* Open connection */
    err = db->backend->open(db, dsn_body);
    if (err != CORM_OK) {
        goto cleanup;
    }

    /* Record creation time for conn_max_lifetime_ms enforcement */
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    db->created_at_ms = (int64_t)ts.tv_sec * 1000 + (int64_t)ts.tv_nsec / 1000000;

    *out = db;
    return CORM_OK;

cleanup:
    if (cache_created && db->stmt_cache) {
        corm_stmt_cache_destroy(db->stmt_cache);
    }
    if (reg_init) {
        corm_model_registry_free(&db->registry);
    }
    if (lock_init) {
        pthread_mutex_destroy(&db->backend_lock);
    }
    corm_free(db);
    return err;
}

corm_err_t
corm_close(corm_t* db)
{
    if (!db) {
        return CORM_ERR_NULL;
    }
    /* Fail closed while futures are in flight: the workers still touch
   * db (backend ops, backend_lock, conn). Free all futures first.
   * closing is set under the same lock so a concurrent submit cannot
   * slip in between this check and teardown. */
    pthread_mutex_lock(&db->backend_lock);
    if (db->async_inflight > 0) {
        corm_set_error(
            db, CORM_ERR_BUSY, "Cannot close: %d async operation(s) in flight", db->async_inflight);
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_ERR_BUSY;
    }
    if (db->tx_depth > 0) {
        corm_set_error(
            db, CORM_ERR_BUSY, "Cannot close: transaction still open, commit or roll back first");
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_ERR_BUSY;
    }
    db->closing = 1;
    pthread_mutex_unlock(&db->backend_lock);
    corm_stmt_cache_destroy(db->stmt_cache);
    if (db->backend && db->backend->close && db->conn) {
        db->backend->close(db);
    }
    db->stmt_cache = NULL;
    corm_cache_on_tx_rollback(db);
    corm_free(db->cache_dirty_tables);
    db->cache_dirty_tables = NULL;
    corm_model_registry_free(&db->registry);
    corm_free(db->err_msg);
    corm_free(db->err_sql);
    /* Scrub config (may contain sensitive data in future extensions) */
    corm_secure_zero(&db->config, sizeof(db->config));
    pthread_mutex_destroy(&db->backend_lock);
    corm_free(db);
    return CORM_OK;
}

corm_err_t
corm_ping(corm_t* db)
{
    if (!db || !db->backend) {
        return CORM_ERR_NULL;
    }
    if (!db->backend->ping) {
        pthread_mutex_lock(&db->backend_lock);
        corm_set_error(db, CORM_ERR_UNSUPPORTED, "Backend does not support ping");
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_ERR_UNSUPPORTED;
    }
    pthread_mutex_lock(&db->backend_lock);
    corm_record_op_begin_locked(db);
    corm_err_t rc = db->backend->ping(db);
    corm_record_op_finish_locked(db, rc, NULL, NULL, NULL);
    pthread_mutex_unlock(&db->backend_lock);
    return rc;
}

/* ── Transaction API ── */

static const char*
isolation_level_sql(corm_isolation_level_t level)
{
    switch (level) {
    case CORM_ISOLATION_READ_UNCOMMITTED:
        return "READ UNCOMMITTED";
    case CORM_ISOLATION_READ_COMMITTED:
        return "READ COMMITTED";
    case CORM_ISOLATION_REPEATABLE_READ:
        return "REPEATABLE READ";
    case CORM_ISOLATION_SERIALIZABLE:
        return "SERIALIZABLE";
    }
    return NULL;
}

corm_err_t
corm_begin(corm_t* db)
{
    if (!db || !db->backend) {
        return CORM_ERR_NULL;
    }
    pthread_mutex_lock(&db->backend_lock);
    if (db->async_inflight > 0) {
        corm_set_error(db,
                       CORM_ERR_BUSY,
                       "Cannot begin transaction: %d async operation(s) in flight",
                       db->async_inflight);
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_ERR_BUSY;
    }
    if (db->tx_depth != 0) {
        corm_set_error(db, CORM_ERR_NESTED, "Cannot begin transaction: transaction already active");
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_ERR_NESTED;
    }
    if (!db->backend->begin) {
        corm_set_error(db, CORM_ERR_UNSUPPORTED, "Backend does not support transactions");
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_ERR_UNSUPPORTED;
    }
    corm_record_op_begin_locked(db);
    corm_err_t err = db->backend->begin(db);
    if (err == CORM_OK) {
        db->tx_depth = 1;
        db->tx_seq++;
        if (db->has_pending_isolation) {
            const char* iso_sql = isolation_level_sql(db->pending_isolation);
            db->has_pending_isolation = 0;
            if (iso_sql && db->backend->type == CORM_BACKEND_POSTGRES && db->backend->exec) {
                char buf[256];
                snprintf(buf, sizeof(buf), "SET TRANSACTION ISOLATION LEVEL %s", iso_sql);
                err = db->backend->exec(db, buf, NULL, 0);
                if (err != CORM_OK) {
                    if (db->backend->rollback) {
                        (void)db->backend->rollback(db);
                    }
                    db->tx_depth = 0;
                }
            }
        }
    }
    corm_record_op_finish_locked(db, err, NULL, NULL, NULL);
    pthread_mutex_unlock(&db->backend_lock);
    return err;
}

corm_err_t
corm_commit(corm_t* db)
{
    if (!db || !db->backend) {
        return CORM_ERR_NULL;
    }
    pthread_mutex_lock(&db->backend_lock);
    if (!db->backend->commit) {
        corm_set_error(db, CORM_ERR_UNSUPPORTED, "Backend does not support transactions");
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_ERR_UNSUPPORTED;
    }
    corm_record_op_begin_locked(db);
    corm_err_t              err = db->backend->commit(db);
    corm_cache_dirty_snap_t snap = {0};
    if (err == CORM_OK) {
        db->tx_depth = 0;
        db->sp_count = 0;
        db->sp_seq = 0;
        corm_cache_take_dirty_locked(db, &snap);
    } else if (db->backend->type == CORM_BACKEND_MONGODB) {
        /* MongoDB commit aborts and clears mc->in_tx even on failure */
        db->tx_depth = 0;
        db->sp_count = 0;
        db->sp_seq = 0;
        corm_cache_on_tx_rollback(db);
    }
    corm_record_op_finish_locked(db, err, NULL, NULL, NULL);
    pthread_mutex_unlock(&db->backend_lock);
    if (err == CORM_OK) {
        corm_err_t inv_err = corm_cache_flush_dirty_unlocked(&snap);
        if (inv_err != CORM_OK) {
            corm_record_op_result(db, inv_err, NULL, 0);
            return inv_err;
        }
    }
    return err;
}

corm_err_t
corm_rollback(corm_t* db)
{
    if (!db || !db->backend) {
        return CORM_ERR_NULL;
    }
    pthread_mutex_lock(&db->backend_lock);
    if (!db->backend->rollback) {
        corm_set_error(db, CORM_ERR_UNSUPPORTED, "Backend does not support transactions");
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_ERR_UNSUPPORTED;
    }
    corm_record_op_begin_locked(db);
    corm_err_t err = db->backend->rollback(db);
    db->tx_depth = 0;
    db->sp_count = 0;
    db->sp_seq = 0;
    if (err != CORM_OK) {
        db->tx_poisoned = 1;
    }
    corm_cache_on_tx_rollback(db);
    corm_record_op_finish_locked(db, err, NULL, NULL, NULL);
    pthread_mutex_unlock(&db->backend_lock);
    return err;
}

void
corm_rollback_if_active(corm_t* db)
{
    if (!db) {
        return;
    }
    pthread_mutex_lock(&db->backend_lock);
    bool active = (db->tx_depth > 0);
    pthread_mutex_unlock(&db->backend_lock);
    if (active) {
        (void)corm_rollback(db);
    }
}

corm_err_t
corm_transaction(corm_t* db, corm_tx_fn fn, void* arg)
{
    if (!db || !fn) {
        return CORM_ERR_NULL;
    }

    corm_err_t err = corm_begin(db);
    if (err != CORM_OK) {
        return err;
    }

    err = fn(db, arg);
    if (err == CORM_OK) {
        corm_err_t cerr = corm_commit(db);
        if (cerr != CORM_OK) {
            corm_rollback_if_active(db);
            return cerr;
        }
        return CORM_OK;
    } else {
        corm_rollback(db);
        return err;
    }
}

corm_err_t
corm_set_isolation(corm_t* db, corm_isolation_level_t level)
{
    if (!db || !db->backend) {
        return CORM_ERR_NULL;
    }

    pthread_mutex_lock(&db->backend_lock);
    const char* sql = isolation_level_sql(level);
    if (!sql) {
        corm_set_error(db, CORM_ERR_TYPE, "Invalid isolation level: %d", (int)level);
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_ERR_TYPE;
    }

    if (db->backend->type == CORM_BACKEND_SQLITE) {
        corm_set_error(
            db, CORM_ERR_BACKEND, "SQLite does not support explicit isolation level setting");
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_ERR_BACKEND;
    }
    if (db->backend->type == CORM_BACKEND_MONGODB) {
        corm_set_error(
            db, CORM_ERR_UNSUPPORTED, "MongoDB does not support SQL isolation level setting");
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_ERR_UNSUPPORTED;
    }

    if (db->backend->type == CORM_BACKEND_POSTGRES && db->tx_depth == 0) {
        /* PostgreSQL ignores SET TRANSACTION outside a transaction block; apply it
     * right after BEGIN in corm_begin() / corm_tx_begin() for cross-DB parity.
     */
        db->has_pending_isolation = 1;
        db->pending_isolation = level;
        corm_record_op_begin_locked(db);
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_OK;
    }
    if (db->backend->type == CORM_BACKEND_MYSQL && db->tx_depth > 0) {
        corm_set_error(
            db, CORM_ERR_TX, "MySQL cannot change isolation level inside an active transaction");
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_ERR_TX;
    }

    char buf[256];
    snprintf(buf, sizeof(buf), "SET TRANSACTION ISOLATION LEVEL %s", sql);
    corm_record_op_begin_locked(db);
    corm_err_t err = db->backend->exec ? db->backend->exec(db, buf, NULL, 0) : CORM_ERR_UNSUPPORTED;
    corm_record_op_finish_locked(db, err, buf, NULL, NULL);
    pthread_mutex_unlock(&db->backend_lock);
    return err;
}

static int
is_valid_savepoint_name(const char* name)
{
    return corm_is_simple_identifier(name) && strlen(name) <= 128;
}

static corm_err_t
exec_savepoint_cmd(corm_t* db, const char* cmd, const char* name)
{
    if (!db || !name) {
        return CORM_ERR_NULL;
    }
    if (!is_valid_savepoint_name(name)) {
        pthread_mutex_lock(&db->backend_lock);
        corm_set_error(db, CORM_ERR_TYPE, "Invalid savepoint name: '%.64s'", name);
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_ERR_TYPE;
    }
    char sql[256];
    int  n = snprintf(sql, sizeof(sql), "%s %s", cmd, name);
    if (n < 0 || (size_t)n >= sizeof(sql)) {
        pthread_mutex_lock(&db->backend_lock);
        corm_set_error(db, CORM_ERR_BOUNDS, "Savepoint command too long");
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_ERR_BOUNDS;
    }
    return corm_exec(db, sql);
}

corm_err_t
corm_savepoint(corm_t* db, const char* name)
{
    return exec_savepoint_cmd(db, "SAVEPOINT", name);
}

corm_err_t
corm_rollback_to(corm_t* db, const char* name)
{
    return exec_savepoint_cmd(db, "ROLLBACK TO SAVEPOINT", name);
}

corm_err_t
corm_release_savepoint(corm_t* db, const char* name)
{
    return exec_savepoint_cmd(db, "RELEASE SAVEPOINT", name);
}

/* ── Nested Transaction API (corm_tx_t) ── */

struct corm_tx {
    corm_t* db;
    int     depth;    /**< Nesting depth at creation time */
    int     sp_idx;   /**< Index of the auto-savepoint for this level */
    int     sp_count; /**< Named savepoints created within this context */
    bool    finished; /**< True once committed or rolled back */
};

corm_err_t
corm_tx_begin(corm_t* db, corm_tx_t** out)
{
    if (!db || !out) {
        return CORM_ERR_NULL;
    }
    corm_tx_t* tx = (corm_tx_t*)corm_malloc(sizeof(corm_tx_t));
    if (!tx) {
        return CORM_ERR_NOMEM;
    }
    pthread_mutex_lock(&db->backend_lock);
    if (db->async_inflight > 0) {
        corm_set_error(db,
                       CORM_ERR_BUSY,
                       "Cannot begin transaction: %d async operation(s) in flight",
                       db->async_inflight);
        pthread_mutex_unlock(&db->backend_lock);
        corm_free(tx);
        return CORM_ERR_BUSY;
    }
    tx->db = db;
    tx->depth = db->tx_depth;
    tx->sp_idx = -1;
    tx->sp_count = 0;
    tx->finished = false;

    if (db->tx_depth == 0) {
        /* Top-level: issue BEGIN */
        if (!db->backend->begin) {
            corm_set_error(db, CORM_ERR_UNSUPPORTED, "Backend does not support transactions");
            pthread_mutex_unlock(&db->backend_lock);
            corm_free(tx);
            return CORM_ERR_UNSUPPORTED;
        }
        corm_record_op_begin_locked(db);
        corm_err_t err = db->backend->begin(db);
        if (err == CORM_OK && db->has_pending_isolation) {
            const char* iso_sql = isolation_level_sql(db->pending_isolation);
            db->has_pending_isolation = 0;
            if (iso_sql && db->backend->type == CORM_BACKEND_POSTGRES && db->backend->exec) {
                char buf[256];
                snprintf(buf, sizeof(buf), "SET TRANSACTION ISOLATION LEVEL %s", iso_sql);
                err = db->backend->exec(db, buf, NULL, 0);
                if (err != CORM_OK && db->backend->rollback) {
                    (void)db->backend->rollback(db);
                }
            }
        }
        corm_record_op_finish_locked(db, err, NULL, NULL, NULL);
        if (err != CORM_OK) {
            pthread_mutex_unlock(&db->backend_lock);
            corm_free(tx);
            return err;
        }
        db->tx_seq++;
    } else {
        /* Nested: issue SAVEPOINT with sequential name */
        char sp_name[64];
        int  sp_num = db->sp_seq++;
        snprintf(sp_name, sizeof(sp_name), "corm_sp_%d", sp_num);
        corm_err_t err = corm_savepoint(db, sp_name);
        if (err != CORM_OK) {
            pthread_mutex_unlock(&db->backend_lock);
            corm_free(tx);
            return err;
        }
        tx->sp_idx = sp_num;
        db->sp_count++;
    }
    db->tx_depth++;
    *out = tx;
    pthread_mutex_unlock(&db->backend_lock);
    return CORM_OK;
}

corm_err_t
corm_tx_commit(corm_tx_t* tx)
{
    if (!tx || !tx->db) {
        return CORM_ERR_NULL;
    }
    corm_t* db = tx->db;

    pthread_mutex_lock(&db->backend_lock);
    if (tx->finished || db->tx_depth <= 0) {
        corm_set_error(db, CORM_ERR_TX, "Transaction already finished or inactive");
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_ERR_TX;
    }
    if (db->tx_depth != tx->depth + 1) {
        corm_set_error(db,
                       CORM_ERR_TX,
                       "Out-of-order transaction commit (expected depth %d, got %d)",
                       tx->depth + 1,
                       db->tx_depth);
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_ERR_TX;
    }
    corm_err_t              err;
    corm_cache_dirty_snap_t snap = {0};
    if (db->tx_depth == 1) {
        /* Top-level: COMMIT */
        if (!db->backend->commit) {
            corm_set_error(db, CORM_ERR_UNSUPPORTED, "Backend does not support transactions");
            pthread_mutex_unlock(&db->backend_lock);
            return CORM_ERR_UNSUPPORTED;
        }
        corm_record_op_begin_locked(db);
        err = db->backend->commit(db);
        if (err == CORM_OK) {
            db->tx_depth = 0;
            db->sp_count = 0;
            db->sp_seq = 0;
            corm_cache_take_dirty_locked(db, &snap);
            tx->finished = true;
        } else if (db->backend->type == CORM_BACKEND_MONGODB) {
            /* MongoDB commit aborts and clears mc->in_tx even on failure */
            db->tx_depth = 0;
            db->sp_count = 0;
            db->sp_seq = 0;
            corm_cache_on_tx_rollback(db);
            tx->finished = true;
        }
        corm_record_op_finish_locked(db, err, NULL, NULL, NULL);
        /* For SQL backends, a failed COMMIT may leave the underlying tx open
     * (e.g. SQLite SQLITE_BUSY / deferred FK); keep tx_depth and
     * tx->finished = false so corm_tx_rollback / corm_tx_free / pool
     * release can still roll back cleanly. */
    } else {
        /* Nested: release our savepoint */
        char sp_name[64];
        snprintf(sp_name, sizeof(sp_name), "corm_sp_%d", tx->sp_idx);
        err = corm_release_savepoint(db, sp_name);
        if (err == CORM_OK) {
            db->tx_depth--;
            if (db->tx_depth == 0) {
                db->sp_count = 0;
                db->sp_seq = 0;
                corm_cache_take_dirty_locked(db, &snap);
            }
            tx->finished = true;
        }
    }
    pthread_mutex_unlock(&db->backend_lock);
    if (err == CORM_OK) {
        corm_err_t inv_err = corm_cache_flush_dirty_unlocked(&snap);
        if (inv_err != CORM_OK) {
            corm_record_op_result(db, inv_err, NULL, 0);
            return inv_err;
        }
    }
    return err;
}

corm_err_t
corm_tx_rollback(corm_tx_t* tx)
{
    if (!tx || !tx->db) {
        return CORM_ERR_NULL;
    }
    corm_t* db = tx->db;

    pthread_mutex_lock(&db->backend_lock);
    if (tx->finished || db->tx_depth <= 0) {
        corm_set_error(db, CORM_ERR_TX, "Transaction already finished or inactive");
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_ERR_TX;
    }
    if (db->tx_depth != tx->depth + 1) {
        corm_set_error(db,
                       CORM_ERR_TX,
                       "Out-of-order transaction rollback (expected depth %d, got %d)",
                       tx->depth + 1,
                       db->tx_depth);
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_ERR_TX;
    }
    corm_err_t err;
    if (db->tx_depth == 1) {
        /* Top-level: ROLLBACK */
        if (!db->backend->rollback) {
            corm_set_error(db, CORM_ERR_UNSUPPORTED, "Backend does not support transactions");
            pthread_mutex_unlock(&db->backend_lock);
            return CORM_ERR_UNSUPPORTED;
        }
        corm_record_op_begin_locked(db);
        err = db->backend->rollback(db);
        db->tx_depth = 0;
        db->sp_count = 0;
        db->sp_seq = 0;
        if (err != CORM_OK) {
            db->tx_poisoned = 1;
        }
        corm_cache_on_tx_rollback(db);
        corm_record_op_finish_locked(db, err, NULL, NULL, NULL);
    } else {
        /* Nested: rollback to our savepoint, then release it */
        char sp_name[64];
        snprintf(sp_name, sizeof(sp_name), "corm_sp_%d", tx->sp_idx);
        err = corm_rollback_to(db, sp_name);
        if (err == CORM_OK) {
            err = corm_release_savepoint(db, sp_name);
        }
        if (err != CORM_OK) {
            db->tx_poisoned = 1;
        }
        db->tx_depth--;
        if (db->tx_depth == 0) {
            db->sp_count = 0;
            db->sp_seq = 0;
            corm_cache_on_tx_rollback(db);
        }
    }
    tx->finished = true;
    pthread_mutex_unlock(&db->backend_lock);
    return err;
}

corm_err_t
corm_tx_savepoint(corm_tx_t* tx, const char* name)
{
    if (!tx || !tx->db || !name) {
        return CORM_ERR_NULL;
    }
    corm_t* db = tx->db;
    pthread_mutex_lock(&db->backend_lock);
    if (tx->finished || db->tx_depth <= 0) {
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_ERR_TX;
    }
    corm_err_t err = corm_savepoint(db, name);
    if (err == CORM_OK) {
        tx->sp_count++;
    }
    pthread_mutex_unlock(&db->backend_lock);
    return err;
}

corm_err_t
corm_tx_rollback_to(corm_tx_t* tx, const char* name)
{
    if (!tx || !tx->db || !name) {
        return CORM_ERR_NULL;
    }
    corm_t* db = tx->db;
    pthread_mutex_lock(&db->backend_lock);
    if (tx->finished || db->tx_depth <= 0) {
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_ERR_TX;
    }
    corm_err_t err = corm_rollback_to(db, name);
    pthread_mutex_unlock(&db->backend_lock);
    return err;
}

corm_err_t
corm_tx_release_savepoint(corm_tx_t* tx, const char* name)
{
    if (!tx || !tx->db || !name) {
        return CORM_ERR_NULL;
    }
    corm_t* db = tx->db;
    pthread_mutex_lock(&db->backend_lock);
    if (tx->finished || db->tx_depth <= 0) {
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_ERR_TX;
    }
    corm_err_t err = corm_release_savepoint(db, name);
    if (err == CORM_OK && tx->sp_count > 0) {
        tx->sp_count--;
    }
    pthread_mutex_unlock(&db->backend_lock);
    return err;
}

void
corm_tx_free(corm_tx_t* tx)
{
    if (!tx) {
        return;
    }
    /* Uncommitted active tx is safely checked and rolled back under backend_lock
   */
    if (tx->db) {
        (void)corm_tx_rollback(tx);
    }
    corm_free(tx);
}

/* ── Raw SQL ── */

void
corm_set_logger(corm_t* db, corm_logger_fn logger, void* user_data)
{
    if (!db) {
        return;
    }
    pthread_mutex_lock(&db->backend_lock);
    db->logger = logger;
    db->logger_user_data = user_data;
    pthread_mutex_unlock(&db->backend_lock);
}

typedef corm_err_t (*corm_backend_op_fn)(
    corm_t* db, const char* sql, corm_value_t* params, int param_count, void* out_arg);

void
corm_record_op_begin_locked(corm_t* db)
{
    if (!db) {
        return;
    }
    db->last_err = CORM_OK;
    corm_free(db->err_msg);
    db->err_msg = NULL;
    db->last_error_sql = NULL;
    db->os_errno = 0;
}

void
corm_record_op_finish_locked(
    corm_t* db, corm_err_t err, const char* sql, corm_logger_fn* out_fn, void** out_ud)
{
    if (!db) {
        if (out_fn) {
            *out_fn = NULL;
        }
        if (out_ud) {
            *out_ud = NULL;
        }
        return;
    }
    if (err != CORM_OK) {
        db->last_err = err;
        if (sql) {
            corm_set_err_sql(db, sql);
        }
        if (db->err_msg == NULL || db->err_msg[0] == '\0') {
            corm_set_err_msg(db, "%s", corm_err_string(err));
        }
    } else {
        db->last_err = CORM_OK;
        corm_free(db->err_msg);
        db->err_msg = NULL;
        db->last_error_sql = NULL;
        db->os_errno = 0;
    }
    if (out_fn) {
        *out_fn = db->logger;
    }
    if (out_ud) {
        *out_ud = db->logger_user_data;
    }
}

void
corm_record_op_begin(corm_t* db)
{
    if (!db) {
        return;
    }
    pthread_mutex_lock(&db->backend_lock);
    corm_record_op_begin_locked(db);
    pthread_mutex_unlock(&db->backend_lock);
}

void
corm_record_op_result(corm_t* db, corm_err_t err, const char* sql, uint64_t elapsed_us)
{
    if (!db) {
        return;
    }
    corm_logger_fn log_fn = NULL;
    void*          log_ud = NULL;
    pthread_mutex_lock(&db->backend_lock);
    corm_record_op_finish_locked(db, err, sql, &log_fn, &log_ud);
    pthread_mutex_unlock(&db->backend_lock);

    if (log_fn) {
        corm_log_level_t lvl = err ? CORM_LOG_ERROR : CORM_LOG_INFO;
        log_fn(lvl, sql, elapsed_us, log_ud);
    }
}

static corm_err_t
corm_exec_scaffold(corm_t*            db,
                   const char*        sql,
                   corm_value_t*      params,
                   int                param_count,
                   corm_backend_op_fn op,
                   void*              out_arg)
{
    if (!db || !db->backend) {
        return CORM_ERR_NULL;
    }

    struct timespec start, end;
    clock_gettime(CLOCK_MONOTONIC, &start);

    pthread_mutex_lock(&db->backend_lock);
    corm_record_op_begin_locked(db);
    corm_err_t err = op(db, sql, params, param_count, out_arg);
    clock_gettime(CLOCK_MONOTONIC, &end);
    uint64_t       elapsed_us = corm_elapsed_us_monot(start, end);
    corm_logger_fn log_fn = NULL;
    void*          log_ud = NULL;
    corm_record_op_finish_locked(db, err, sql, &log_fn, &log_ud);
    pthread_mutex_unlock(&db->backend_lock);

    if (log_fn) {
        corm_log_level_t lvl = err ? CORM_LOG_ERROR : CORM_LOG_INFO;
        log_fn(lvl, sql, elapsed_us, log_ud);
    }

    return err;
}

corm_err_t
corm_exec_write_recorded(corm_t*       db,
                         const char*   sql,
                         corm_value_t* params,
                         int           param_count,
                         int64_t*      out_last_id,
                         int*          out_affected)
{
    if (!db || !db->backend) {
        return CORM_ERR_NULL;
    }

    struct timespec start, end;
    clock_gettime(CLOCK_MONOTONIC, &start);

    pthread_mutex_lock(&db->backend_lock);
    corm_record_op_begin_locked(db);
    corm_err_t err;
    if (db->backend->exec2 != NULL) {
        err = db->backend->exec2(db, sql, params, param_count, out_last_id, out_affected);
    } else if (db->backend->exec != NULL) {
        err = db->backend->exec(db, sql, params, param_count);
        if (err == CORM_OK) {
            if (out_last_id && db->backend->last_insert_id) {
                *out_last_id = db->backend->last_insert_id(db);
            }
            if (out_affected && db->backend->rows_affected) {
                *out_affected = db->backend->rows_affected(db);
            }
        }
    } else {
        corm_set_err_msg(db, "Backend does not support SQL execution");
        err = CORM_ERR_UNSUPPORTED;
    }
    clock_gettime(CLOCK_MONOTONIC, &end);
    uint64_t       elapsed_us = corm_elapsed_us_monot(start, end);
    corm_logger_fn log_fn = NULL;
    void*          log_ud = NULL;
    corm_record_op_finish_locked(db, err, sql, &log_fn, &log_ud);
    pthread_mutex_unlock(&db->backend_lock);

    if (log_fn) {
        corm_log_level_t lvl = err ? CORM_LOG_ERROR : CORM_LOG_INFO;
        log_fn(lvl, sql, elapsed_us, log_ud);
    }

    return err;
}

corm_err_t
corm_exec_op_recorded(corm_t* db, corm_recorded_op_fn fn, void* ctx)
{
    if (!db || !db->backend || !fn) {
        return CORM_ERR_NULL;
    }

    struct timespec start, end;
    clock_gettime(CLOCK_MONOTONIC, &start);

    pthread_mutex_lock(&db->backend_lock);
    corm_record_op_begin_locked(db);
    corm_err_t err = fn(db, ctx);
    clock_gettime(CLOCK_MONOTONIC, &end);
    uint64_t       elapsed_us = corm_elapsed_us_monot(start, end);
    corm_logger_fn log_fn = NULL;
    void*          log_ud = NULL;
    corm_record_op_finish_locked(db, err, NULL, &log_fn, &log_ud);
    pthread_mutex_unlock(&db->backend_lock);

    if (log_fn) {
        corm_log_level_t lvl = err ? CORM_LOG_ERROR : CORM_LOG_INFO;
        log_fn(lvl, NULL, elapsed_us, log_ud);
    }

    return err;
}

static corm_err_t
op_exec_adaptor(corm_t* db, const char* sql, corm_value_t* params, int param_count, void* unused)
{
    (void)unused;
    if (!db->backend->exec) {
        corm_set_err_msg(db, "Backend does not support raw SQL execution");
        return CORM_ERR_UNSUPPORTED;
    }
    return db->backend->exec(db, sql, params, param_count);
}

static corm_err_t
op_query_adaptor(corm_t* db, const char* sql, corm_value_t* params, int param_count, void* out)
{
    if (!db->backend->query) {
        corm_set_err_msg(db, "Backend does not support raw SQL queries");
        return CORM_ERR_UNSUPPORTED;
    }
    if (out == NULL) {
        /* Result not wanted (e.g. corm_raw DDL): run and drop it so backends
     * can keep writing *out unconditionally. */
        corm_result_t* dropped = NULL;
        corm_err_t     err = db->backend->query(db, sql, params, param_count, &dropped);
        corm_result_release(dropped);
        return err;
    }
    return db->backend->query(db, sql, params, param_count, (corm_result_t**)out);
}

corm_err_t
corm_query_sql_recorded(
    corm_t* db, const char* sql, corm_value_t* params, int param_count, corm_result_t** out)
{
    return corm_exec_scaffold(db, sql, params, param_count, op_query_adaptor, out);
}

corm_err_t
corm_exec(corm_t* db, const char* sql)
{
    return corm_exec_scaffold(db, sql, NULL, 0, op_exec_adaptor, NULL);
}

corm_err_t
corm_exec_params(corm_t* db, const char* sql, corm_value_t* params, int param_count)
{
    return corm_exec_scaffold(db, sql, params, param_count, op_exec_adaptor, NULL);
}

corm_err_t
corm_raw(corm_t* db, const char* sql, corm_result_t** out)
{
    return corm_exec_scaffold(db, sql, NULL, 0, op_query_adaptor, out);
}

corm_err_t
corm_raw_params(
    corm_t* db, const char* sql, corm_value_t* params, int param_count, corm_result_t** out)
{
    return corm_exec_scaffold(db, sql, params, param_count, op_query_adaptor, out);
}

/* ── Utility ── */

static const char*
err_code_name(corm_err_t err)
{
    switch (err) {
    case CORM_OK:
        return "OK";
    case CORM_ERR_GENERIC:
        return "Generic error";
    case CORM_ERR_NOMEM:
        return "Out of memory";
    case CORM_ERR_CONN:
        return "Connection failed";
    case CORM_ERR_AUTH:
        return "Authentication failed";
    case CORM_ERR_RESET:
        return "Connection reset";
    case CORM_ERR_CLOSED:
        return "Connection already closed";
    case CORM_ERR_QUERY:
        return "Query execution error";
    case CORM_ERR_DUP:
        return "Duplicate key";
    case CORM_ERR_NOTNULL:
        return "NOT NULL constraint";
    case CORM_ERR_CONSTRAINT:
        return "Constraint violation";
    case CORM_ERR_TIMEOUT:
        return "Timeout";
    case CORM_ERR_NOTFOUND:
        return "Not found";
    case CORM_ERR_MISMATCH:
        return "Schema mismatch";
    case CORM_ERR_BACKEND:
        return "Backend unavailable";
    case CORM_ERR_NOBACKEND:
        return "Backend not compiled in";
    case CORM_ERR_UNSUPPORTED:
        return "Operation unsupported by backend";
    case CORM_ERR_TYPE:
        return "Type mismatch";
    case CORM_ERR_NULL:
        return "Null argument";
    case CORM_ERR_BOUNDS:
        return "Out of bounds";
    case CORM_ERR_NESTED:
        return "Nested transaction";
    case CORM_ERR_TX:
        return "Transaction error";
    case CORM_ERR_POOL:
        return "Pool error";
    case CORM_ERR_LOCK:
        return "Lock failed";
    case CORM_ERR_BUSY:
        return "Resource busy";
    case CORM_ERR_DRIVER:
        return "Driver error";
    case CORM_ERR_ABORTED:
        return "Operation aborted";
    default:
        return "Unknown error";
    }
}

const char*
corm_err_string(corm_err_t err)
{
    return err_code_name(err);
}

/* Redact string literals in SQL to prevent leaking sensitive data through
 * error messages. Replaces single-quoted, double-quoted, backtick-quoted,
 * and dollar-quoted (PostgreSQL) string contents with [REDACTED].
 * Returns a newly allocated buffer (caller must corm_free) or NULL on OOM. */
static char*
corm_sanitize_sql(const char* sql)
{
    if (!sql) {
        return NULL;
    }

    corm_strbuf_t sb;
    corm_strbuf_init(&sb);

    const char* p = sql;
    while (*p) {
        /* Line comment: copy until newline */
        if (p[0] == '-' && p[1] == '-') {
            const char* start = p;
            while (*p && *p != '\n') {
                p++;
            }
            if (corm_strbuf_appendn(&sb, start, (size_t)(p - start)) != CORM_OK) {
                goto oom;
            }
            continue;
        }
        /* Block comment: copy until close */
        if (p[0] == '/' && p[1] == '*') {
            const char* start = p;
            p += 2;
            while (*p && !(p[0] == '*' && p[1] == '/')) {
                p++;
            }
            if (*p) {
                p += 2;
            }
            if (corm_strbuf_appendn(&sb, start, (size_t)(p - start)) != CORM_OK) {
                goto oom;
            }
            continue;
        }
        /* Hash comment (MySQL) */
        if (*p == '#') {
            const char* start = p;
            while (*p && *p != '\n') {
                p++;
            }
            if (corm_strbuf_appendn(&sb, start, (size_t)(p - start)) != CORM_OK) {
                goto oom;
            }
            continue;
        }
        /* String literal: replace with [REDACTED] */
        if (*p == '\'' || *p == '"' || *p == '`') {
            char quote = *p++;
            if (corm_strbuf_append(&sb, "[REDACTED]") != CORM_OK) {
                goto oom;
            }
            while (*p && *p != quote) {
                if (*p == '\\' && p[1]) {
                    p += 2;
                } else {
                    p++;
                }
            }
            if (*p) {
                p++;
            }
            continue;
        }
        /* Dollar-quoted string (PostgreSQL): $tag$ ... $tag$ */
        if (*p == '$') {
            const char* tag_start = p;
            p++;
            while (*p && ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
                          (*p >= '0' && *p <= '9') || *p == '_')) {
                p++;
            }
            if (*p == '$') {
                /* Found opening tag, find closing tag */
                size_t      tag_len = (size_t)(p - tag_start);
                const char* close = p + 1;
                while (*close) {
                    if (close[0] == '$' && strncmp(close, tag_start, tag_len) == 0 &&
                        close[tag_len] == '$') {
                        /* Replace entire dollar-quoted block */
                        if (corm_strbuf_append(&sb, "[REDACTED]") != CORM_OK) {
                            goto oom;
                        }
                        p = close + tag_len + 1;
                        break;
                    }
                    close++;
                }
                if (!*close) {
                    /* Unterminated dollar-quote: preserve remaining text verbatim */
                    if (corm_strbuf_append(&sb, tag_start) != CORM_OK) {
                        goto oom;
                    }
                    break;
                }
                continue;
            }
            /* Not a dollar quote (e.g. $1, $2 placeholder), copy scanned span */
            if (corm_strbuf_appendn(&sb, tag_start, (size_t)(p - tag_start)) != CORM_OK) {
                goto oom;
            }
            continue;
        }
        if (corm_strbuf_appendn(&sb, p, 1) != CORM_OK) {
            goto oom;
        }
        p++;
    }

    char* out = corm_strdup(corm_strbuf_cstr(&sb));
    corm_strbuf_free(&sb);
    return out;

oom:
    corm_strbuf_free(&sb);
    return NULL;
}

static void
corm_error_tls_destroy(void* ptr)
{
    if (!ptr) {
        return;
    }
    corm_error_tls_t* tls = (corm_error_tls_t*)ptr;
    corm_free(tls->msg);
    corm_free(tls->sql);
    corm_free(tls);
}

static void
corm_error_tls_key_init(void)
{
    (void)pthread_key_create(&corm_error_tls_key, corm_error_tls_destroy);
}

/* Internal: builds the static corm_error_t result on first call per thread.
 * Returns thread-local copies of err_msg/err_sql so callers can safely read
 * them after the lock is released (the copies are freed on thread exit). */

const corm_error_t*
corm_get_error(const corm_t* db)
{
    if (!db) {
        return NULL;
    }

    pthread_once(&corm_error_tls_key_once, corm_error_tls_key_init);
    corm_error_tls_t* tls = (corm_error_tls_t*)pthread_getspecific(corm_error_tls_key);
    if (!tls) {
        tls = (corm_error_tls_t*)corm_malloc(sizeof(corm_error_tls_t));
        if (!tls) {
            return NULL;
        }
        tls->msg = NULL;
        tls->sql = NULL;
        pthread_setspecific(corm_error_tls_key, tls);
    }

    /* Free previous TLS copies to avoid leaking across calls */
    corm_free(tls->msg);
    corm_free(tls->sql);
    tls->msg = NULL;
    tls->sql = NULL;

    corm_error_t* e = &corm_error_storage;
    pthread_mutex_lock((pthread_mutex_t*)&db->backend_lock);
    e->code = db->last_err;
    e->message = NULL;
    e->sql = NULL;
    if (db->err_msg) {
        size_t len = strlen(db->err_msg) + 1;
        tls->msg = (char*)corm_malloc(len);
        if (tls->msg) {
            memcpy(tls->msg, db->err_msg, len);
            e->message = tls->msg;
        }
    }
    if (db->last_error_sql) {
        if (db->config.sanitize_errors) {
            char* redacted = corm_sanitize_sql(db->last_error_sql);
            if (redacted) {
                size_t len = strlen(redacted) + 1;
                tls->sql = (char*)corm_malloc(len);
                if (tls->sql) {
                    memcpy(tls->sql, redacted, len);
                    e->sql = tls->sql;
                }
                corm_free(redacted);
            }
        } else {
            size_t len = strlen(db->last_error_sql) + 1;
            tls->sql = (char*)corm_malloc(len);
            if (tls->sql) {
                memcpy(tls->sql, db->last_error_sql, len);
                e->sql = tls->sql;
            }
        }
    }
    e->backend = db->backend ? db->backend->name : NULL;
    e->os_errno = db->os_errno;
    pthread_mutex_unlock((pthread_mutex_t*)&db->backend_lock);
    return e;
}

corm_err_t
corm_last_error(corm_t* db, char* buf, size_t bufsz)
{
    if (!db || !buf) {
        return CORM_ERR_NULL;
    }
    if (bufsz == 0) {
        return CORM_ERR_BOUNDS;
    }
    const corm_error_t* e = corm_get_error(db);
    if (!e) {
        snprintf(buf, bufsz, "NULL database handle");
        return CORM_ERR_NULL;
    }
    const char* sql_str = e->sql ? e->sql : "none";
    const char* msg = e->message ? e->message : "no details";
    if (e->os_errno) {
        snprintf(buf,
                 bufsz,
                 "%s: %s (errno: %d, SQL: %s)",
                 err_code_name(e->code),
                 msg,
                 e->os_errno,
                 sql_str);
    } else {
        snprintf(buf, bufsz, "%s: %s (SQL: %s)", err_code_name(e->code), msg, sql_str);
    }
    return e->code;
}

uint32_t
corm_abi_version(const corm_t* db)
{
    return db ? db->abi_version : 0;
}

corm_err_t
corm_check_abi(const corm_t* db)
{
    if (!db) {
        return CORM_ERR_NULL;
    }
    return db->abi_version == CORM_ABI_VERSION ? CORM_OK : CORM_ERR_MISMATCH;
}

/** Set custom memory allocator for a specific connection.
 *  If any function is NULL, the corresponding global default is used. */
void
corm_set_connection_allocator(corm_t*         db,
                              corm_malloc_fn  malloc_fn,
                              corm_realloc_fn realloc_fn,
                              corm_free_fn    free_fn,
                              corm_strdup_fn  strdup_fn)
{
    if (!db) {
        return;
    }
    db->malloc_fn =
        malloc_fn ? malloc_fn : atomic_load_explicit(&g_malloc_fn, memory_order_acquire);
    db->realloc_fn =
        realloc_fn ? realloc_fn : atomic_load_explicit(&g_realloc_fn, memory_order_acquire);
    db->free_fn = free_fn ? free_fn : atomic_load_explicit(&g_free_fn, memory_order_acquire);
    db->strdup_fn =
        strdup_fn ? strdup_fn : atomic_load_explicit(&g_strdup_fn, memory_order_acquire);
}

/* ── Backend initialization ── */

extern corm_err_t corm_register_sqlite3_backend(void);
extern corm_err_t corm_register_mysql_backend(void);
extern corm_err_t corm_register_postgres_backend(void);
extern corm_err_t corm_register_mongodb_backend(void);

corm_err_t
corm_init(void)
{
    corm_err_t err;
    err = corm_register_sqlite3_backend();
    if (err) {
        return err;
    }
    err = corm_register_mysql_backend();
    if (err) {
        return err;
    }
    err = corm_register_postgres_backend();
    if (err) {
        return err;
    }
    err = corm_register_mongodb_backend();
    if (err) {
        return err;
    }
    return CORM_OK;
}
