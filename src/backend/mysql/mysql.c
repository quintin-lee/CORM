/**
 * @file mysql.c
 * @brief MySQL / MariaDB connection lifecycle, prepared statement execution, and transactions.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>

#ifdef CORM_HAVE_MYSQL
#include <pthread.h>
#endif

#include "mysql_internal.h"

/* ── MySQL backend ── */

#ifdef CORM_HAVE_MYSQL

static pthread_once_t  g_mysql_lib_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t g_mysql_init_mu = PTHREAD_MUTEX_INITIALIZER;
static int             g_mysql_lib_init_rc = 0;

#endif /* CORM_HAVE_MYSQL */

#ifdef CORM_HAVE_MYSQL

void
corm_mysql_stmt_free_result_buffers(corm_mysql_stmt_entry_t* entry)
{
    if (!entry) {
        return;
    }
    free(entry->res_bind);
    free(entry->res_is_null);
    free(entry->res_lengths);
    free(entry->res_errors);
    if (entry->res_buffers) {
        for (int i = 0; i < entry->res_cols; i++) {
            free(entry->res_buffers[i]);
        }
        free(entry->res_buffers);
    }
    free(entry->res_buf_lens);
    entry->res_bind = NULL;
    entry->res_is_null = NULL;
    entry->res_lengths = NULL;
    entry->res_errors = NULL;
    entry->res_buffers = NULL;
    entry->res_buf_lens = NULL;
    entry->res_cols = 0;
    entry->res_bound = false;
}

/* Adapter matching corm_stmt_cache destroy_fn signature; closes stmt BEFORE
 * freeing bound result buffers so mysql_stmt_close never touches freed ptrs. */
void
corm_mysql_stmt_entry_destroy(void* ptr)
{
    corm_mysql_stmt_entry_t* entry = (corm_mysql_stmt_entry_t*)ptr;
    if (!entry) {
        return;
    }
    if (entry->stmt) {
        mysql_stmt_close(entry->stmt);
        entry->stmt = NULL;
    }
    corm_mysql_stmt_free_result_buffers(entry);
    free(entry);
}

/* Referenced only by address via pthread_once — keep. */
static void
mysql_lib_init_once(void)
{
    g_mysql_lib_init_rc = mysql_library_init(0, NULL, NULL);
}

static corm_err_t
mysql_apply_ssl_options(corm_t* db, MYSQL* handle, const corm_mysql_dsn_t* parsed)
{
    if (parsed->ssl_mode != CORM_MYSQL_SSL_UNSET) {
#if !defined(MARIADB_BASE_VERSION)
        unsigned int mode = SSL_MODE_PREFERRED;
        switch (parsed->ssl_mode) {
        case CORM_MYSQL_SSL_DISABLED:
            mode = SSL_MODE_DISABLED;
            break;
        case CORM_MYSQL_SSL_PREFERRED:
            mode = SSL_MODE_PREFERRED;
            break;
        case CORM_MYSQL_SSL_REQUIRED:
            mode = SSL_MODE_REQUIRED;
            break;
        case CORM_MYSQL_SSL_VERIFY_CA:
            mode = SSL_MODE_VERIFY_CA;
            break;
        case CORM_MYSQL_SSL_VERIFY_IDENTITY:
            mode = SSL_MODE_VERIFY_IDENTITY;
            break;
        default:
            break;
        }
        if (mysql_options(handle, MYSQL_OPT_SSL_MODE, &mode) != 0) {
            corm_set_err_msg(db, "Failed to set MySQL SSL mode");
            return CORM_ERR_BACKEND;
        }
#else
        if (parsed->ssl_mode == CORM_MYSQL_SSL_DISABLED) {
            bool disable = false;
            mysql_options(handle, MYSQL_OPT_SSL_ENFORCE, &disable);
            mysql_options(handle, MYSQL_OPT_SSL_VERIFY_SERVER_CERT, &disable);
        } else if (parsed->ssl_mode != CORM_MYSQL_SSL_PREFERRED) {
            bool enforce = true;
            if (mysql_options(handle, MYSQL_OPT_SSL_ENFORCE, &enforce) != 0) {
                corm_set_err_msg(db, "Failed to enforce MariaDB TLS");
                return CORM_ERR_BACKEND;
            }
            if ((parsed->ssl_mode == CORM_MYSQL_SSL_VERIFY_CA ||
                 parsed->ssl_mode == CORM_MYSQL_SSL_VERIFY_IDENTITY) &&
                mysql_options(handle, MYSQL_OPT_SSL_VERIFY_SERVER_CERT, &enforce) != 0) {
                corm_set_err_msg(db, "Failed to enable MariaDB server cert verification");
                return CORM_ERR_BACKEND;
            }
        }
#endif
    }
    if (parsed->ssl_ca[0] && mysql_options(handle, MYSQL_OPT_SSL_CA, parsed->ssl_ca) != 0) {
        corm_set_err_msg(db, "Failed to set MySQL SSL CA");
        return CORM_ERR_BACKEND;
    }
    if (parsed->ssl_cert[0] && mysql_options(handle, MYSQL_OPT_SSL_CERT, parsed->ssl_cert) != 0) {
        corm_set_err_msg(db, "Failed to set MySQL SSL cert");
        return CORM_ERR_BACKEND;
    }
    if (parsed->ssl_key[0] && mysql_options(handle, MYSQL_OPT_SSL_KEY, parsed->ssl_key) != 0) {
        corm_set_err_msg(db, "Failed to set MySQL SSL key");
        return CORM_ERR_BACKEND;
    }
    return CORM_OK;
}

static corm_err_t
mysql_open(corm_t* db, const char* dsn)
{
    pthread_once(&g_mysql_lib_once, mysql_lib_init_once);
    if (g_mysql_lib_init_rc != 0) {
        corm_set_err_msg(db, "mysql_library_init failed");
        return CORM_ERR_DRIVER;
    }

    corm_mysql_dsn_t parsed;
    char             err_buf[256] = "";
    corm_err_t       rc = corm_mysql_parse_dsn(dsn, &parsed, err_buf, sizeof(err_buf));
    if (rc != CORM_OK) {
        corm_set_err_msg(db, "%s", err_buf[0] ? err_buf : "Invalid MySQL DSN");
        corm_secure_zero(&parsed, sizeof(parsed));
        return rc;
    }

    pthread_mutex_lock(&g_mysql_init_mu);
    MYSQL* handle = mysql_init(NULL);
    pthread_mutex_unlock(&g_mysql_init_mu);
    if (!handle) {
        corm_set_err_msg(db, "mysql_init failed");
        rc = CORM_ERR_NOMEM;
        goto cleanup;
    }

    unsigned int conn_timeout = corm_mysql_timeout_sec(db->config.timeout_ms);
    mysql_options(handle, MYSQL_OPT_CONNECT_TIMEOUT, &conn_timeout);
    mysql_options(handle, MYSQL_OPT_READ_TIMEOUT, &conn_timeout);
    mysql_options(handle, MYSQL_OPT_WRITE_TIMEOUT, &conn_timeout);
    mysql_options(handle, MYSQL_SET_CHARSET_NAME, "utf8mb4");

    rc = mysql_apply_ssl_options(db, handle, &parsed);
    if (rc != CORM_OK) {
        mysql_close(handle);
        goto cleanup;
    }

    if (!mysql_real_connect(handle,
                            parsed.host,
                            parsed.user,
                            parsed.pass,
                            parsed.dbname[0] ? parsed.dbname : NULL,
                            (unsigned int)parsed.port,
                            NULL,
                            0)) {
        unsigned int myerr = mysql_errno(handle);
        db->os_errno = (int)myerr;
        corm_set_err_msg(db, "%s", mysql_error(handle));
        mysql_close(handle);
        rc = corm_map_mysql_err(myerr);
        goto cleanup;
    }

    db->conn = handle;
    atomic_store_explicit(
        &db->backend_conn_tid, (uint64_t)mysql_thread_id(handle), memory_order_release);

    /* Set up statement cache destroy function */
    if (db->stmt_cache) {
        corm_stmt_cache_set_destroy_fn(db->stmt_cache, corm_mysql_stmt_entry_destroy);
    }

cleanup:
    corm_secure_zero(&parsed, sizeof(parsed));
    return rc;
}

static corm_err_t
corm_mysql_close(corm_t* db)
{
    if (!db) {
        return CORM_ERR_NULL;
    }
    atomic_store_explicit(&db->backend_conn_tid, 0, memory_order_release);
    MYSQL* handle = (MYSQL*)db->conn;
    if (handle) {
        mysql_close(handle);
        db->conn = NULL;
    }
    return CORM_OK;
}

static corm_err_t
corm_mysql_ping(corm_t* db)
{
    if (!db) {
        return CORM_ERR_NULL;
    }
    MYSQL* handle = (MYSQL*)db->conn;
    if (!handle) {
        return CORM_ERR_BACKEND;
    }
    return mysql_ping(handle) == 0 ? CORM_OK : CORM_ERR_BACKEND;
}

/* Free a MYSQL_BIND array from corm_mysql_bind_params, releasing the
 * per-param DATETIME string buffers (all other buffers are borrowed). */
void
corm_mysql_free_bind(MYSQL_BIND* bind, corm_value_t* params, int param_count)
{
    if (!bind) {
        return;
    }
    for (int i = 0; i < param_count; i++) {
        if (!params[i].is_null && params[i].type == CORM_DATETIME) {
            free(bind[i].buffer);
        }
    }
    free(bind);
}

/* Bind corm_value_t params into a MYSQL_BIND array (caller frees with
 * corm_mysql_free_bind, which also releases DATETIME string buffers) */
corm_err_t
corm_mysql_bind_params(corm_value_t* params, int param_count, MYSQL_BIND** out_bind)
{
    if (!params || param_count <= 0 || !out_bind) {
        return CORM_ERR_NULL;
    }
    *out_bind = NULL;

    MYSQL_BIND* bind = (MYSQL_BIND*)calloc((size_t)param_count, sizeof(MYSQL_BIND));
    if (!bind) {
        return CORM_ERR_NOMEM;
    }
    for (int i = 0; i < param_count; i++) {
        if (params[i].is_null) {
            bind[i].buffer_type = MYSQL_TYPE_NULL;
        } else {
            corm_err_t bcheck = corm_validate_param_bounds(CORM_BACKEND_MYSQL, &params[i]);
            if (bcheck != CORM_OK) {
                corm_mysql_free_bind(bind, params, i);
                return bcheck;
            }
            switch (params[i].type) {
            case CORM_INT:
            case CORM_INT64:
                bind[i].buffer_type = MYSQL_TYPE_LONGLONG;
                bind[i].buffer = (char*)&params[i].v.i;
                break;
            case CORM_FLOAT:
            case CORM_DOUBLE:
                bind[i].buffer_type = MYSQL_TYPE_DOUBLE;
                bind[i].buffer = (char*)&params[i].v.f;
                break;
            case CORM_STRING:
            case CORM_TEXT:
            case CORM_JSON:
            case CORM_JSONB:
                if (!params[i].v.s) {
                    bind[i].buffer_type = MYSQL_TYPE_NULL;
                } else {
                    bind[i].buffer_type = MYSQL_TYPE_STRING;
                    bind[i].buffer = params[i].v.s;
                    bind[i].buffer_length = (unsigned long)strlen(params[i].v.s);
                }
                break;
            case CORM_DATETIME: {
                MYSQL_TIME* mt = (MYSQL_TIME*)calloc(1, sizeof(MYSQL_TIME));
                if (!mt) {
                    corm_mysql_free_bind(bind, params, i);
                    return CORM_ERR_NOMEM;
                }
                if (!corm_datetime_to_parts(params[i].v.i,
                                            &mt->year,
                                            &mt->month,
                                            &mt->day,
                                            &mt->hour,
                                            &mt->minute,
                                            &mt->second)) {
                    free(mt);
                    corm_mysql_free_bind(bind, params, i);
                    return CORM_ERR_BOUNDS;
                }
                mt->time_type = MYSQL_TIMESTAMP_DATETIME;
                bind[i].buffer_type = MYSQL_TYPE_DATETIME;
                bind[i].buffer = mt;
                bind[i].buffer_length = sizeof(*mt);
                break;
            }
            case CORM_BOOL:
                bind[i].buffer_type = MYSQL_TYPE_TINY;
                bind[i].buffer = (char*)&params[i].v.b;
                break;
            case CORM_BLOB: {
                static unsigned char empty_blob = 0;
                bind[i].buffer_type = MYSQL_TYPE_BLOB;
                bind[i].buffer = (params[i].v.blob.len > 0) ? params[i].v.blob.data : &empty_blob;
                bind[i].buffer_length = (unsigned long)params[i].v.blob.len;
                break;
            }
            default:
                corm_mysql_free_bind(bind, params, i);
                return CORM_ERR_TYPE;
            }
        }
    }
    *out_bind = bind;
    return CORM_OK;
}

corm_err_t
corm_mysql_get_or_prepare_stmt(corm_t*                   db,
                               MYSQL*                    handle,
                               const char*               sql,
                               corm_mysql_stmt_entry_t** out_entry,
                               bool*                     out_owned)
{
    if (out_owned) {
        *out_owned = false;
    }
    corm_mysql_stmt_entry_t* entry =
        db->stmt_cache ? (corm_mysql_stmt_entry_t*)corm_stmt_cache_get(db->stmt_cache, sql) : NULL;
    if (!entry) {
        entry = (corm_mysql_stmt_entry_t*)calloc(1, sizeof(corm_mysql_stmt_entry_t));
        if (!entry) {
            corm_set_err_msg(db, "Out of memory allocating MySQL statement entry");
            corm_set_err_sql(db, sql);
            return CORM_ERR_NOMEM;
        }
        entry->stmt = mysql_stmt_init(handle);
        if (!entry->stmt) {
            corm_mysql_stmt_entry_destroy(entry);
            corm_set_err_msg(db, "mysql_stmt_init failed");
            corm_set_err_sql(db, sql);
            return CORM_ERR_NOMEM;
        }

        if (mysql_stmt_prepare(entry->stmt, sql, (unsigned long)strlen(sql)) != 0) {
            unsigned int myerr = mysql_stmt_errno(entry->stmt);
            db->os_errno = (int)myerr;
            corm_set_err_msg(db, "%s", mysql_stmt_error(entry->stmt));
            corm_set_err_sql(db, sql);
            corm_mysql_stmt_entry_destroy(entry);
            return corm_map_mysql_err(myerr);
        }

        if (db->stmt_cache) {
            corm_err_t cerr = corm_stmt_cache_put(db->stmt_cache, sql, entry);
            if (cerr != CORM_OK) {
                corm_mysql_stmt_entry_destroy(entry);
                corm_set_err_msg(db, "Failed to cache prepared statement");
                corm_set_err_sql(db, sql);
                return cerr == CORM_ERR_NOMEM ? CORM_ERR_NOMEM : CORM_ERR_BACKEND;
            }
        } else if (out_owned) {
            *out_owned = true;
        }
    } else {
        mysql_stmt_reset(entry->stmt);
    }
    *out_entry = entry;
    return CORM_OK;
}

void
corm_mysql_evict_or_clear_stmt(corm_t* db, corm_mysql_stmt_entry_t* entry, const char* sql)
{
    if (!db->stmt_cache) {
        corm_mysql_stmt_entry_destroy(entry);
        return;
    }
    unsigned int myerr = (entry && entry->stmt) ? mysql_stmt_errno(entry->stmt) : 0;
    if (myerr == 2006 || myerr == 2013) {
        /* CR_SERVER_GONE_ERROR / CR_SERVER_LOST: clear stale statements across session */
        corm_stmt_cache_clear(db->stmt_cache);
    } else {
        void* evicted = corm_stmt_cache_remove(db->stmt_cache, sql);
        if (evicted) {
            corm_mysql_stmt_entry_destroy(evicted);
        }
    }
}

corm_err_t
corm_mysql_exec(corm_t* db, const char* sql, corm_value_t* params, int param_count)
{
    if (!db || !sql) {
        return CORM_ERR_NULL;
    }
    if (param_count < 0) {
        return CORM_ERR_BOUNDS;
    }
    MYSQL* handle = (MYSQL*)db->conn;
    if (!handle) {
        return CORM_ERR_BACKEND;
    }

    if (param_count == 0 && !corm_find_next_placeholder(sql, CORM_BACKEND_MYSQL)) {
        if (mysql_query(handle, sql) != 0) {
            unsigned int myerr = mysql_errno(handle);
            db->os_errno = (int)myerr;
            corm_set_err_msg(db, "%s", mysql_error(handle));
            corm_set_err_sql(db, sql);
            return corm_map_mysql_err(myerr);
        }
        db->last_insert_id_val = (int64_t)mysql_insert_id(handle);
        db->rows_affected_val = (int)mysql_affected_rows(handle);

        /* Drain any returned or trailing multi-statement result sets so the
         * connection never wedges in Commands out of sync (error 2014). */
        int nrc = 0;
        do {
            MYSQL_RES* extra = mysql_store_result(handle);
            if (extra) {
                mysql_free_result(extra);
            } else if (mysql_field_count(handle) != 0 || mysql_errno(handle) != 0) {
                unsigned int myerr = mysql_errno(handle);
                db->os_errno = (int)myerr;
                corm_set_err_msg(db, "%s", mysql_error(handle));
                corm_set_err_sql(db, sql);
                return corm_map_mysql_err(myerr);
            }
            nrc = mysql_next_result(handle);
        } while (nrc == 0);
        if (nrc > 0) {
            unsigned int myerr = mysql_errno(handle);
            db->os_errno = (int)myerr;
            corm_set_err_msg(db, "%s", mysql_error(handle));
            corm_set_err_sql(db, sql);
            return corm_map_mysql_err(myerr);
        }
        return CORM_OK;
    }

    corm_mysql_stmt_entry_t* entry = NULL;
    bool                     entry_owned = false;
    corm_err_t perr = corm_mysql_get_or_prepare_stmt(db, handle, sql, &entry, &entry_owned);
    if (perr != CORM_OK || !entry) {
        return perr != CORM_OK ? perr : CORM_ERR_BACKEND;
    }
    MYSQL_STMT* stmt = entry->stmt;

    unsigned long expected = mysql_stmt_param_count(stmt);
    if (corm_mysql_check_param_count(expected, param_count) != CORM_OK) {
        corm_set_err_msg(
            db, "Parameter count mismatch: expected %lu, got %d", expected, param_count);
        corm_set_err_sql(db, sql);
        if (entry_owned) {
            corm_mysql_stmt_entry_destroy(entry);
        }
        return CORM_ERR_BOUNDS;
    }

    MYSQL_BIND* bind = NULL;
    corm_err_t  berr = corm_mysql_bind_params(params, param_count, &bind);
    if (berr != CORM_OK) {
        if (entry_owned) {
            corm_mysql_stmt_entry_destroy(entry);
        }
        return berr;
    }

    if (mysql_stmt_bind_param(stmt, bind) != 0) {
        unsigned int myerr = mysql_stmt_errno(stmt);
        db->os_errno = (int)myerr;
        corm_set_err_msg(db, "%s", mysql_stmt_error(stmt));
        corm_set_err_sql(db, sql);
        if (entry_owned) {
            corm_mysql_stmt_entry_destroy(entry);
        } else {
            corm_mysql_evict_or_clear_stmt(db, entry, sql);
        }
        corm_mysql_free_bind(bind, params, param_count);
        return corm_map_mysql_err(myerr);
    }

    if (mysql_stmt_execute(stmt) != 0) {
        unsigned int myerr = mysql_stmt_errno(stmt);
        db->os_errno = (int)myerr;
        corm_set_err_msg(db, "%s", mysql_stmt_error(stmt));
        corm_set_err_sql(db, sql);
        if (entry_owned) {
            corm_mysql_stmt_entry_destroy(entry);
        } else {
            corm_mysql_evict_or_clear_stmt(db, entry, sql);
        }
        corm_mysql_free_bind(bind, params, param_count);
        return corm_map_mysql_err(myerr);
    }

    db->last_insert_id_val = (int64_t)mysql_stmt_insert_id(stmt);
    db->rows_affected_val = (int)mysql_stmt_affected_rows(stmt);

    if (entry_owned) {
        corm_mysql_stmt_entry_destroy(entry);
    } else {
        mysql_stmt_reset(stmt);
    }
    corm_mysql_free_bind(bind, params, param_count);
    return CORM_OK;
}

static corm_err_t
corm_mysql_begin(corm_t* db)
{
    return corm_mysql_exec(db, "START TRANSACTION", NULL, 0);
}

static corm_err_t
corm_mysql_commit(corm_t* db)
{
    return corm_mysql_exec(db, "COMMIT", NULL, 0);
}

static corm_err_t
corm_mysql_rollback(corm_t* db)
{
    return corm_mysql_exec(db, "ROLLBACK", NULL, 0);
}

static size_t
mysql_escape(corm_t* db, char* dst, const char* src, size_t len)
{
    if (!src) {
        if (dst) {
            dst[0] = '\0';
        }
        return 0;
    }
    MYSQL* handle = db ? (MYSQL*)db->conn : NULL;
    if (!dst) {
        return (len > (SIZE_MAX - 1) / 2) ? 0 : (len * 2 + 1);
    }
    if (!handle) {
        dst[0] = '\0';
        return 0;
    }
    if (len == 0) {
        dst[0] = '\0';
        return 0;
    }
#if SIZE_MAX > ULONG_MAX
    if (len > (size_t)ULONG_MAX) {
        dst[0] = '\0';
        return 0;
    }
#endif
    unsigned long written = mysql_real_escape_string(handle, dst, src, (unsigned long)len);
    if (written == (unsigned long)-1) {
        dst[0] = '\0';
        return 0;
    }
    return (size_t)written;
}

static int64_t
mysql_last_id(corm_t* db)
{
    return db ? db->last_insert_id_val : 0;
}

static int
mysql_affected(corm_t* db)
{
    return db ? db->rows_affected_val : 0;
}

static corm_err_t
mysql_exec2(corm_t*       db,
            const char*   sql,
            corm_value_t* params,
            int           param_count,
            int64_t*      out_last_id,
            int*          out_affected)
{
    corm_err_t err = corm_mysql_exec(db, sql, params, param_count);
    if (err == CORM_OK) {
        if (out_last_id != NULL) {
            *out_last_id = mysql_last_id(db);
        }
        if (out_affected != NULL) {
            *out_affected = mysql_affected(db);
        }
    }
    return err;
}

/* Interrupt a query in flight on db by issuing KILL QUERY <thread id> on a
 * control connection borrowed from db's owning pool. The pool connection is
 * already authenticated, so no plaintext credentials are retained. When the
 * pool is exhausted (or db is not pooled) the call degrades to a no-op: the
 * caller's own query stays interruptible only via server-side timeouts.
 *
 * CRITICAL: this runs while the query it interrupts still holds
 * db->backend_lock (the caller typically signals from another thread), so
 * nothing here may take that lock — the logger snapshot is read atomically
 * (see the _Atomic logger fields in corm_internal.h). */
static void
mysql_interrupt(corm_t* db)
{
    if (!db) {
        return;
    }
    uint64_t tid = atomic_load_explicit(&db->backend_conn_tid, memory_order_acquire);
    if (tid == 0) {
        return;
    }

    corm_logger_fn logger = atomic_load_explicit(&db->logger, memory_order_acquire);
    void*          logger_ud = atomic_load_explicit(&db->logger_user_data, memory_order_acquire);

    if (!db->owning_pool) {
        if (logger) {
            logger(CORM_LOG_WARN,
                   "mysql_interrupt: no owning pool; degrade to mark-only",
                   0,
                   logger_ud);
        }
        return;
    }
    corm_t*    ctrl = NULL;
    corm_err_t rc = corm_pool_try_acquire(db->owning_pool, &ctrl);
    if (rc != CORM_OK || !ctrl) {
        if (logger) {
            logger(CORM_LOG_WARN,
                   "mysql_interrupt: pool exhausted; degrade to mark-only",
                   0,
                   logger_ud);
        }
        return;
    }
    char stmt[64];
    int  stmt_len = snprintf(stmt, sizeof(stmt), "KILL QUERY %" PRIu64, tid);
    if (stmt_len <= 0 || (size_t)stmt_len >= sizeof(stmt) || !ctrl->conn ||
        mysql_real_query((MYSQL*)ctrl->conn, stmt, (unsigned long)stmt_len) != 0) {
        if (logger) {
            logger(CORM_LOG_WARN, "mysql_interrupt: KILL QUERY failed", 0, logger_ud);
        }
    } else if (logger) {
        char msg[64];
        snprintf(msg, sizeof(msg), "mysql_interrupt: KILL QUERY %" PRIu64 " issued", tid);
        logger(CORM_LOG_INFO, msg, 0, logger_ud);
    }
    corm_pool_release(db->owning_pool, ctrl);
}

static corm_backend_t mysql_backend = {
    CORM_BACKEND_HEADER,
    .name = "mysql",
    .type = CORM_BACKEND_MYSQL,
    .open = mysql_open,
    .close = corm_mysql_close,
    .ping = corm_mysql_ping,
    .exec = corm_mysql_exec,
    .query = corm_mysql_query,
    .begin = corm_mysql_begin,
    .commit = corm_mysql_commit,
    .rollback = corm_mysql_rollback,
    .escape_string = mysql_escape,
    .last_insert_id = mysql_last_id,
    .rows_affected = mysql_affected,
    .describe_table = corm_mysql_describe_table,
    .describe_indexes = corm_mysql_describe_indexes,
    .advisory_lock = corm_mysql_advisory_lock,
    .advisory_unlock = corm_mysql_advisory_unlock,
    .exec2 = mysql_exec2,
    .create_index = corm_mysql_create_index,
    .drop_index = corm_mysql_drop_index,
    .interrupt = mysql_interrupt,
};

__attribute__((constructor)) static void
mysql_register(void)
{
    corm_register_backend(CORM_BACKEND_MYSQL, &mysql_backend);
}

corm_err_t
corm_register_mysql_backend(void)
{
    return corm_register_backend(CORM_BACKEND_MYSQL, &mysql_backend);
}

#else  /* CORM_HAVE_MYSQL */

static corm_backend_t mysql_stub_backend = {
    CORM_BACKEND_HEADER,
    .name = "mysql (unavailable)",
    .type = CORM_BACKEND_MYSQL,
};

__attribute__((constructor)) static void
mysql_stub_register(void)
{
    corm_register_backend(CORM_BACKEND_MYSQL, &mysql_stub_backend);
}

corm_err_t
corm_register_mysql_backend(void)
{
    return corm_register_backend(CORM_BACKEND_MYSQL, &mysql_stub_backend);
}

#endif /* CORM_HAVE_MYSQL */
