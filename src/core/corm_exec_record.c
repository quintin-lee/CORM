/**
 * @file corm_exec_record.c
 * @brief Exec/record scaffolding: recorded op wrappers, backend dispatch
 *        adaptors, and raw placeholder rewrite helpers (extracted from corm.c).
 */
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "corm/corm.h"

#include "internal/corm_internal.h"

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
corm_exec_affected(corm_t* db, const char* sql, int64_t* out_affected)
{
    if (out_affected) {
        *out_affected = 0;
    }
    int        aff = 0;
    corm_err_t err = corm_exec_write_recorded(db, sql, NULL, 0, NULL, out_affected ? &aff : NULL);
    if (err == CORM_OK && out_affected) {
        *out_affected = (int64_t)aff;
    }
    return err;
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
corm_exec_params_affected(
    corm_t* db, const char* sql, corm_value_t* params, int param_count, int64_t* out_affected)
{
    if (out_affected) {
        *out_affected = 0;
    }
    corm_strbuf_t rewritten;
    bool          did_rewrite = false;
    corm_err_t    rerr = rewrite_raw_placeholders(db, sql, param_count, &rewritten, &did_rewrite);
    if (rerr != CORM_OK) {
        corm_record_op_result(db, rerr, sql, 0);
        return rerr;
    }
    const char* exec_sql = did_rewrite ? corm_strbuf_cstr(&rewritten) : sql;
    int         aff = 0;
    corm_err_t  err = corm_exec_write_recorded(
        db, exec_sql, params, param_count, NULL, out_affected ? &aff : NULL);
    if (did_rewrite) {
        corm_strbuf_free(&rewritten);
    }
    if (err == CORM_OK && out_affected) {
        *out_affected = (int64_t)aff;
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
