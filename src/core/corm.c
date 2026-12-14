/**
 * @file corm.c
 * @brief Core handle lifecycle (open/close/ping), DSN routing, allocators, and raw SQL execution.
 */
#include "corm/corm.h"
#include <ctype.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "internal/corm_internal.h"

/* Validate and bounded-copy caller config into dst (defaulting on NULL). */
static corm_err_t
corm_copy_config(const corm_config_t* src, corm_config_t* dst)
{
    corm_config_t def = CORM_DEFAULT_CONFIG;
    *dst = def;
    if (!src) {
        return CORM_OK;
    }
    if (src->struct_size < sizeof(size_t)) {
        return CORM_ERR_MISMATCH;
    }
    size_t copy_sz = src->struct_size < sizeof(*dst) ? src->struct_size : sizeof(*dst);
    memcpy(dst, src, copy_sz);
    dst->struct_size = sizeof(*dst);
    return CORM_OK;
}

/* Populate a freshly calloc'd handle with its config, ABI tag and DSN
 * fingerprint. Cannot fail. */
static void
corm_open_init_fields(corm_t* db, const char* dsn, const corm_config_t* config)
{
    db->config = *config;
    db->abi_version = CORM_ABI_VERSION;
    db->last_err = CORM_OK;
    corm_sha256_bytes(dsn, strlen(dsn), db->dsn_hash);
}

/* Initialise recursive backend_lock and async shutdown sync primitives. */
static corm_err_t
corm_open_init_locks(corm_t* db)
{
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    if (pthread_mutex_init(&db->backend_lock, &attr) != 0) {
        pthread_mutexattr_destroy(&attr);
        return CORM_ERR_NOMEM;
    }
    pthread_mutexattr_destroy(&attr);
    corm_err_t err = corm_async_db_init(db);
    if (err != CORM_OK) {
        pthread_mutex_destroy(&db->backend_lock);
        return err;
    }
    return CORM_OK;
}

corm_err_t
corm_open_with_config(const char* dsn, const corm_config_t* config, corm_t** out)
{
    if (!dsn || !out) {
        corm_error_set_open_msg("NULL dsn or output pointer");
        return CORM_ERR_NULL;
    }

    corm_config_t local_cfg;
    if (corm_copy_config(config, &local_cfg) != CORM_OK) {
        corm_error_set_open_msg("Invalid config->struct_size (call corm_config_init)");
        return CORM_ERR_MISMATCH;
    }

    corm_t*    db = NULL;
    corm_err_t err = CORM_OK;
    bool       locks_init = false;
    bool       reg_init = false;
    bool       cache_created = false;

    db = (corm_t*)corm_calloc(1, sizeof(corm_t));
    if (!db) {
        corm_error_set_open_msg("Out of memory allocating connection");
        return CORM_ERR_NOMEM;
    }

    err = corm_open_init_locks(db);
    if (err != CORM_OK) {
        corm_free(db);
        corm_error_set_open_msg("Failed to initialise connection mutex");
        return err;
    }
    locks_init = true;

    corm_open_init_fields(db, dsn, &local_cfg);

    err = corm_model_registry_init(&db->registry);
    if (err != CORM_OK) {
        goto cleanup;
    }
    reg_init = true;

    db->stmt_cache = NULL;
    if (db->config.stmt_cache_size >= 0) {
        size_t cache_size =
            (size_t)(db->config.stmt_cache_size > 0 ? db->config.stmt_cache_size : 64);
        err = corm_stmt_cache_create(cache_size, &db->stmt_cache);
        if (err != CORM_OK || !db->stmt_cache) {
            err = (err != CORM_OK) ? err : CORM_ERR_NOMEM;
            goto cleanup;
        }
        cache_created = true;
    }

    const char*         dsn_body;
    corm_backend_type_t backend_type;
    char                dsn_why[96];
    err = corm_dsn_parse_ex(dsn, &backend_type, &dsn_body, dsn_why, sizeof(dsn_why));
    if (err != CORM_OK) {
        corm_set_err_msg(db, "Invalid DSN: %s", dsn_why);
        goto cleanup;
    }

    db->backend = corm_get_backend(backend_type);
    if (!db->backend) {
        corm_set_err_msg(
            db, "Backend '%s' is not registered", corm_backend_type_name(backend_type));
        err = CORM_ERR_NOBACKEND;
        goto cleanup;
    }

    corm_init_locked_backend_ops(db);

    if (!db->backend->open) {
        corm_set_err_msg(
            db, "Backend '%s' was not compiled in", corm_backend_type_name(backend_type));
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

    corm_error_set_open_msg(NULL);
    *out = db;
    return CORM_OK;

cleanup:
    /* No handle survives a failed open: hand the reason to thread-local
     * storage, then release every buffer the error helpers allocated. */
    corm_error_set_open_msg(db->err_msg ? db->err_msg : corm_err_string(err));
    corm_ctx_free(db, db->err_msg);
    corm_ctx_free(db, db->err_sql);
    if (cache_created && db->stmt_cache) {
        corm_stmt_cache_destroy(db->stmt_cache);
    }
    if (reg_init) {
        corm_model_registry_free(&db->registry);
    }
    if (locks_init) {
        corm_async_db_destroy(db);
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
    /* Deterministic shutdown: refuse open tx, cancel & interrupt incomplete
     * in-flight futures, join all async worker threads, and drain inflight to 0. */
    corm_err_t cerr = corm_async_begin_close(db);
    if (cerr != CORM_OK) {
        return cerr;
    }
    corm_stmt_cache_destroy(db->stmt_cache);
    if (db->backend && db->backend->close && db->conn) {
        db->backend->close(db);
    }
    db->stmt_cache = NULL;
    corm_cache_on_tx_rollback(db);
    corm_free(db->cache_dirty_tables);
    db->cache_dirty_tables = NULL;
    corm_model_registry_free(&db->registry);
    corm_ctx_free(db, db->err_msg);
    corm_ctx_free(db, db->err_sql);
    /* Scrub config (may contain sensitive data in future extensions) */
    corm_secure_zero(&db->config, sizeof(db->config));
    corm_async_db_destroy(db);
    pthread_mutex_destroy(&db->backend_lock);
    corm_free(db);
    return CORM_OK;
}

corm_err_t
corm_close_ptr(corm_t** dbp)
{
    if (!dbp || !*dbp) {
        return CORM_OK;
    }
    corm_err_t err = corm_close(*dbp);
    if (err == CORM_OK) {
        *dbp = NULL;
    }
    return err;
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

corm_err_t
corm_backup(corm_t* db, const char* dst_path)
{
    if (!db || !db->backend || !dst_path) {
        return CORM_ERR_NULL;
    }
    if (dst_path[0] == '\0') {
        pthread_mutex_lock(&db->backend_lock);
        corm_set_error(db, CORM_ERR_TYPE, "Backup destination path cannot be empty");
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_ERR_TYPE;
    }
    pthread_mutex_lock(&db->backend_lock);
    if (!db->backend->backup) {
        corm_set_error(db, CORM_ERR_UNSUPPORTED, "Backend does not support online backup");
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_ERR_UNSUPPORTED;
    }
    corm_record_op_begin_locked(db);
    corm_err_t rc = db->backend->backup(db, dst_path);
    corm_record_op_finish_locked(db, rc, NULL, NULL, NULL);
    pthread_mutex_unlock(&db->backend_lock);
    return rc;
}

bool
corm_backend_supports_interrupt(const corm_t* db)
{
    return db != NULL && db->backend != NULL && db->backend->interrupt != NULL;
}

/* ── Raw SQL ── */

void
corm_set_logger(corm_t* db, corm_logger_fn logger, void* user_data)
{
    if (!db) {
        return;
    }
    pthread_mutex_lock(&db->backend_lock);
    atomic_store_explicit(&db->logger, logger, memory_order_release);
    atomic_store_explicit(&db->logger_user_data, user_data, memory_order_release);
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
    corm_ctx_free(db, db->err_msg);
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
        corm_ctx_free(db, db->err_msg);
        db->err_msg = NULL;
        db->last_error_sql = NULL;
        db->os_errno = 0;
    }
    if (out_fn) {
        *out_fn = atomic_load_explicit(&db->logger, memory_order_acquire);
    }
    if (out_ud) {
        *out_ud = atomic_load_explicit(&db->logger_user_data, memory_order_acquire);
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

static corm_err_t
rewrite_raw_placeholders(
    corm_t* db, const char* sql, int param_count, corm_strbuf_t* out, bool* out_rewritten)
{
    *out_rewritten = false;
    if (!db || !db->backend || !sql || param_count <= 0 || !db->config.rewrite_placeholders) {
        return CORM_OK;
    }
    corm_backend_type_t bt = db->backend->type;
    if (bt != CORM_BACKEND_POSTGRES && bt != CORM_BACKEND_ORACLE) {
        return CORM_OK;
    }
    const char* first = corm_find_next_placeholder(sql, bt);
    if (!first) {
        return CORM_OK;
    }
    corm_strbuf_init(out);
    int         pi = 0;
    char        ph_buf[16];
    const char* cur = sql;
    const char* qm = first;
    while (qm) {
        corm_err_t err = corm_strbuf_appendn(out, cur, (size_t)(qm - cur));
        if (err != CORM_OK) {
            corm_strbuf_free(out);
            return err;
        }
        corm_dialect_placeholder_str(bt, pi++, ph_buf, sizeof(ph_buf));
        err = corm_strbuf_append(out, ph_buf);
        if (err != CORM_OK) {
            corm_strbuf_free(out);
            return err;
        }
        cur = qm + 1;
        qm = corm_find_next_placeholder(cur, bt);
    }
    corm_err_t err = corm_strbuf_append(out, cur);
    if (err != CORM_OK) {
        corm_strbuf_free(out);
        return err;
    }
    *out_rewritten = true;
    return CORM_OK;
}

corm_err_t
corm_exec(corm_t* db, const char* sql)
{
    return corm_exec_scaffold(db, sql, NULL, 0, op_exec_adaptor, NULL);
}

corm_err_t
corm_exec_params(corm_t* db, const char* sql, corm_value_t* params, int param_count)
{
    corm_strbuf_t rewritten;
    bool          did_rewrite = false;
    corm_err_t    rerr = rewrite_raw_placeholders(db, sql, param_count, &rewritten, &did_rewrite);
    if (rerr != CORM_OK) {
        corm_record_op_result(db, rerr, sql, 0);
        return rerr;
    }
    const char* exec_sql = did_rewrite ? corm_strbuf_cstr(&rewritten) : sql;
    corm_err_t  err = corm_exec_scaffold(db, exec_sql, params, param_count, op_exec_adaptor, NULL);
    if (did_rewrite) {
        corm_strbuf_free(&rewritten);
    }
    return err;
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
    corm_strbuf_t rewritten;
    bool          did_rewrite = false;
    corm_err_t    rerr = rewrite_raw_placeholders(db, sql, param_count, &rewritten, &did_rewrite);
    if (rerr != CORM_OK) {
        corm_record_op_result(db, rerr, sql, 0);
        return rerr;
    }
    const char* exec_sql = did_rewrite ? corm_strbuf_cstr(&rewritten) : sql;
    corm_err_t  err = corm_exec_scaffold(db, exec_sql, params, param_count, op_query_adaptor, out);
    if (did_rewrite) {
        corm_strbuf_free(&rewritten);
    }
    return err;
}

/* ── Utility ── */

const char*
corm_version(void)
{
    return CORM_VERSION_STRING;
}

uint32_t
corm_library_abi_version(void)
{
    return CORM_ABI_VERSION;
}

uint32_t
corm_abi_version(const corm_t* db)
{
    return db ? db->abi_version : 0;
}

corm_err_t
corm_check_abi_version(const corm_t* db, uint32_t expected_abi)
{
    if (!db) {
        return CORM_ERR_NULL;
    }
    if (expected_abi != CORM_ABI_VERSION || db->abi_version != CORM_ABI_VERSION) {
        return CORM_ERR_MISMATCH;
    }
    return CORM_OK;
}

/* ── Backend initialization ── */

extern corm_err_t corm_register_sqlite3_backend(void);
extern corm_err_t corm_register_mysql_backend(void);
extern corm_err_t corm_register_postgres_backend(void);
extern corm_err_t corm_register_mongodb_backend(void);
extern corm_err_t corm_register_oracle_backend(void);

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
    err = corm_register_oracle_backend();
    if (err) {
        return err;
    }
    return CORM_OK;
}
