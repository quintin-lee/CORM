#include "corm_pub.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "internal/corm_internal.h"

/* Lock-free atomic allocator hooks: corm_set_allocator may run concurrently
 * with allocation calls from pool/async worker threads without lock contention. */
static _Atomic(corm_malloc_fn)  g_malloc_fn = malloc;
static _Atomic(corm_realloc_fn) g_realloc_fn = realloc;
static _Atomic(corm_free_fn)    g_free_fn = free;
static _Atomic(corm_strdup_fn)  g_strdup_fn = strdup;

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

static corm_err_t
corm_locked_ping(corm_t* db)
{
    if (!db || !db->backend_real || !db->backend_real->ping) {
        return CORM_ERR_NULL;
    }
    pthread_mutex_lock(&db->backend_lock);
    corm_err_t err = db->backend_real->ping(db);
    pthread_mutex_unlock(&db->backend_lock);
    return err;
}

/* Attribution getters run under the same lock so a value can never be read
 * while another thread's exec is in flight (see exec->getter pairing at the
 * call sites, which extends this critical section across both calls). */
static int64_t
corm_locked_last_id(corm_t* db)
{
    if (!db || !db->backend_real || !db->backend_real->last_insert_id) {
        return 0;
    }
    pthread_mutex_lock(&db->backend_lock);
    int64_t id = db->backend_real->last_insert_id(db);
    pthread_mutex_unlock(&db->backend_lock);
    return id;
}

static int
corm_locked_affected(corm_t* db)
{
    if (!db || !db->backend_real || !db->backend_real->rows_affected) {
        return 0;
    }
    pthread_mutex_lock(&db->backend_lock);
    int n = db->backend_real->rows_affected(db);
    pthread_mutex_unlock(&db->backend_lock);
    return n;
}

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

corm_err_t
corm_open_with_config(const char* dsn, corm_config_t config, corm_t** out)
{
    if (!dsn || !out) {
        return CORM_ERR_NULL;
    }

    corm_t* db = (corm_t*)corm_calloc(1, sizeof(corm_t));
    if (!db) {
        return CORM_ERR_NOMEM;
    }

    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&db->backend_lock, &attr);
    pthread_mutexattr_destroy(&attr);

    db->config = config;
    db->abi_version = CORM_ABI_VERSION;
    db->last_err = CORM_OK;
    db->err_msg[0] = '\0';
    db->err_sql[0] = '\0';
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

    /* Init model registry */
    corm_err_t err = corm_model_registry_init(&db->registry);
    if (err) {
        pthread_mutex_destroy(&db->backend_lock);
        corm_free(db);
        return err;
    }

    /* Init statement cache (configurable size, default 64) */
    db->stmt_cache = NULL;
    size_t cache_size = (size_t)(db->config.stmt_cache_size > 0 ? db->config.stmt_cache_size : 64);
    err = corm_stmt_cache_create(cache_size, &db->stmt_cache);
    if (err != CORM_OK || !db->stmt_cache) {
        corm_model_registry_free(&db->registry);
        pthread_mutex_destroy(&db->backend_lock);
        corm_free(db);
        return err != CORM_OK ? err : CORM_ERR_NOMEM;
    }

    /* Parse DSN and get backend */
    const char*         dsn_body;
    corm_backend_type_t backend_type;
    err = corm_dsn_parse(dsn, &backend_type, &dsn_body);
    if (err) {
        corm_model_registry_free(&db->registry);
        corm_stmt_cache_destroy(db->stmt_cache);
        pthread_mutex_destroy(&db->backend_lock);
        corm_free(db);
        return err;
    }
    db->backend = corm_get_backend(backend_type);
    if (!db->backend) {
        corm_set_err_msg(db,
                         "Backend '%s' not found",
                         backend_type == CORM_BACKEND_MYSQL      ? "mysql"
                         : backend_type == CORM_BACKEND_POSTGRES ? "postgres"
                         : backend_type == CORM_BACKEND_MONGODB  ? "mongodb"
                                                                 : "sqlite3");
        corm_model_registry_free(&db->registry);
        corm_stmt_cache_destroy(db->stmt_cache);
        pthread_mutex_destroy(&db->backend_lock);
        corm_free(db);
        return CORM_ERR_NOTFOUND;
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
    db->backend = &db->backend_ops;

    if (!db->backend->open) {
        corm_model_registry_free(&db->registry);
        corm_stmt_cache_destroy(db->stmt_cache);
        pthread_mutex_destroy(&db->backend_lock);
        corm_free(db);
        return CORM_ERR_NOBACKEND;
    }

    /* Open connection */
    err = db->backend->open(db, dsn_body);
    if (err) {
        corm_model_registry_free(&db->registry);
        corm_stmt_cache_destroy(db->stmt_cache);
        pthread_mutex_destroy(&db->backend_lock);
        corm_free(db);
        return err;
    }

    /* Record creation time for conn_max_lifetime_ms enforcement */
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    db->created_at_ms = (int64_t)ts.tv_sec * 1000 + (int64_t)ts.tv_nsec / 1000000;

    *out = db;
    return CORM_OK;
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
        corm_set_err_msg(db, "Cannot close: %d async operation(s) in flight", db->async_inflight);
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_ERR_BUSY;
    }
    if (db->tx_depth > 0) {
        corm_set_err_msg(db, "Cannot close: transaction still open, commit or roll back first");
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
        return CORM_ERR_UNSUPPORTED;
    }
    pthread_mutex_lock(&db->backend_lock);
    corm_err_t rc = db->backend->ping(db);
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
        corm_set_err_msg(
            db, "Cannot begin transaction: %d async operation(s) in flight", db->async_inflight);
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_ERR_BUSY;
    }
    if (db->tx_depth != 0) {
        corm_set_err_msg(db, "Cannot begin transaction: transaction already active");
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_ERR_NESTED;
    }
    if (!db->backend->begin) {
        corm_set_err_msg(db, "Backend does not support transactions");
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_ERR_UNSUPPORTED;
    }
    corm_err_t err = db->backend->begin(db);
    if (err == CORM_OK) {
        db->tx_depth = 1;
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
        corm_set_err_msg(db, "Backend does not support transactions");
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_ERR_UNSUPPORTED;
    }
    corm_err_t err = db->backend->commit(db);
    if (err == CORM_OK) {
        db->tx_depth = 0;
        db->sp_count = 0;
        db->sp_seq = 0;
        corm_cache_on_tx_commit(db);
    } else if (db->backend->type == CORM_BACKEND_MONGODB) {
        /* MongoDB commit aborts and clears mc->in_tx even on failure */
        db->tx_depth = 0;
        db->sp_count = 0;
        db->sp_seq = 0;
        corm_cache_on_tx_rollback(db);
    }
    pthread_mutex_unlock(&db->backend_lock);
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
        corm_set_err_msg(db, "Backend does not support transactions");
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_ERR_UNSUPPORTED;
    }
    corm_err_t err = db->backend->rollback(db);
    db->tx_depth = 0;
    db->sp_count = 0;
    db->sp_seq = 0;
    if (err != CORM_OK) {
        db->tx_poisoned = 1;
    }
    corm_cache_on_tx_rollback(db);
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
        corm_set_err_msg(db, "Invalid isolation level: %d", (int)level);
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_ERR_TYPE;
    }

    if (db->backend->type == CORM_BACKEND_SQLITE) {
        corm_set_err_msg(db, "SQLite does not support explicit isolation level setting");
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_ERR_BACKEND;
    }
    if (db->backend->type == CORM_BACKEND_MONGODB) {
        corm_set_err_msg(db, "MongoDB does not support SQL isolation level setting");
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_ERR_UNSUPPORTED;
    }

    if (db->backend->type == CORM_BACKEND_POSTGRES && db->tx_depth == 0) {
        /* PostgreSQL ignores SET TRANSACTION outside a transaction block; apply it
         * right after BEGIN in corm_begin() / corm_tx_begin() for cross-DB parity. */
        db->has_pending_isolation = 1;
        db->pending_isolation = level;
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_OK;
    }
    if (db->backend->type == CORM_BACKEND_MYSQL && db->tx_depth > 0) {
        corm_set_err_msg(db, "MySQL cannot change isolation level inside an active transaction");
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_ERR_TX;
    }

    char buf[256];
    snprintf(buf, sizeof(buf), "SET TRANSACTION ISOLATION LEVEL %s", sql);
    corm_err_t err = db->backend->exec ? db->backend->exec(db, buf, NULL, 0) : CORM_ERR_UNSUPPORTED;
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
        corm_set_err_msg(db, "Invalid savepoint name: '%.64s'", name);
        return CORM_ERR_TYPE;
    }
    char sql[256];
    int  n = snprintf(sql, sizeof(sql), "%s %s", cmd, name);
    if (n < 0 || (size_t)n >= sizeof(sql)) {
        corm_set_err_msg(db, "Savepoint command too long");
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
        corm_set_err_msg(
            db, "Cannot begin transaction: %d async operation(s) in flight", db->async_inflight);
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
            corm_set_err_msg(db, "Backend does not support transactions");
            pthread_mutex_unlock(&db->backend_lock);
            corm_free(tx);
            return CORM_ERR_UNSUPPORTED;
        }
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
        if (err != CORM_OK) {
            pthread_mutex_unlock(&db->backend_lock);
            corm_free(tx);
            return err;
        }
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
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_ERR_TX;
    }
    if (db->tx_depth != tx->depth + 1) {
        corm_set_err_msg(db,
                         "Out-of-order transaction commit (expected depth %d, got %d)",
                         tx->depth + 1,
                         db->tx_depth);
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_ERR_TX;
    }
    corm_err_t err;
    if (db->tx_depth == 1) {
        /* Top-level: COMMIT */
        if (!db->backend->commit) {
            corm_set_err_msg(db, "Backend does not support transactions");
            pthread_mutex_unlock(&db->backend_lock);
            return CORM_ERR_UNSUPPORTED;
        }
        err = db->backend->commit(db);
        if (err == CORM_OK) {
            db->tx_depth = 0;
            db->sp_count = 0;
            db->sp_seq = 0;
            corm_cache_on_tx_commit(db);
            tx->finished = true;
        } else if (db->backend->type == CORM_BACKEND_MONGODB) {
            /* MongoDB commit aborts and clears mc->in_tx even on failure */
            db->tx_depth = 0;
            db->sp_count = 0;
            db->sp_seq = 0;
            corm_cache_on_tx_rollback(db);
            tx->finished = true;
        }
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
                corm_cache_on_tx_commit(db);
            }
            tx->finished = true;
        }
    }
    pthread_mutex_unlock(&db->backend_lock);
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
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_ERR_TX;
    }
    if (db->tx_depth != tx->depth + 1) {
        corm_set_err_msg(db,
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
            corm_set_err_msg(db, "Backend does not support transactions");
            pthread_mutex_unlock(&db->backend_lock);
            return CORM_ERR_UNSUPPORTED;
        }
        err = db->backend->rollback(db);
        db->tx_depth = 0;
        db->sp_count = 0;
        db->sp_seq = 0;
        if (err != CORM_OK) {
            db->tx_poisoned = 1;
        }
        corm_cache_on_tx_rollback(db);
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
    /* Uncommitted active tx is safely checked and rolled back under backend_lock */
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

static inline uint64_t
corm_elapsed_us_monot(struct timespec start, struct timespec end)
{
    int64_t sec_diff = (int64_t)end.tv_sec - (int64_t)start.tv_sec;
    int64_t nsec_diff = (int64_t)end.tv_nsec - (int64_t)start.tv_nsec;
    if (sec_diff < 0) {
        return 0;
    }
    if (sec_diff > (INT64_MAX - 1000000) / 1000000) {
        return (uint64_t)INT64_MAX;
    }
    int64_t total_us = sec_diff * 1000000 + nsec_diff / 1000;
    return total_us > 0 ? (uint64_t)total_us : 0;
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

    corm_err_t err = op(db, sql, params, param_count, out_arg);

    clock_gettime(CLOCK_MONOTONIC, &end);
    uint64_t elapsed_us = corm_elapsed_us_monot(start, end);

    pthread_mutex_lock(&db->backend_lock);
    if (err) {
        db->last_err = err;
        db->os_errno = 0;
        if (sql) {
            corm_set_err_sql(db, sql);
        } else {
            db->last_error_sql = NULL;
        }
    } else {
        db->last_err = CORM_OK;
        db->err_msg[0] = '\0';
        db->last_error_sql = NULL;
        db->os_errno = 0;
    }
    corm_logger_fn log_fn = db->logger;
    void*          log_ud = db->logger_user_data;
    pthread_mutex_unlock(&db->backend_lock);

    if (log_fn) {
        corm_log_level_t lvl = err ? CORM_LOG_ERROR : CORM_LOG_INFO;
        log_fn(lvl, sql, elapsed_us, log_ud);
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
    default:
        return "Unknown error";
    }
}

const char*
corm_err_string(corm_err_t err)
{
    return err_code_name(err);
}

/* Internal: builds the static corm_error_t result on first call per thread.
 * Reuses a thread-local buffer to avoid allocation. */
static _Thread_local corm_error_t corm_error_storage;
static _Thread_local char         corm_error_msg_tls[512];
static _Thread_local char         corm_error_sql_tls[1024];

const corm_error_t*
corm_get_error(const corm_t* db)
{
    if (!db) {
        return NULL;
    }

    corm_error_t* e = &corm_error_storage;
    pthread_mutex_lock((pthread_mutex_t*)&db->backend_lock);
    e->code = db->last_err;
    if (db->err_msg[0]) {
        snprintf(corm_error_msg_tls, sizeof(corm_error_msg_tls), "%s", db->err_msg);
        e->message = corm_error_msg_tls;
    } else {
        corm_error_msg_tls[0] = '\0';
        e->message = NULL;
    }
    if (db->last_error_sql) {
        snprintf(corm_error_sql_tls, sizeof(corm_error_sql_tls), "%s", db->last_error_sql);
        e->sql = corm_error_sql_tls;
    } else {
        corm_error_sql_tls[0] = '\0';
        e->sql = NULL;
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
