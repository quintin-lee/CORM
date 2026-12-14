/**
 * @file corm_tx.c
 * @brief Transactions, savepoint nesting, isolation levels, and locked backend vtable wrappers.
 */
#include "corm/corm.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "internal/corm_internal.h"

struct corm_tx {
    corm_t* db;
    int     depth;    /**< Nesting depth at creation time */
    int     sp_idx;   /**< Index of the auto-savepoint for this level */
    int     sp_count; /**< Named savepoints created within this context */
    bool    finished; /**< True once committed or rolled back */
};

typedef struct {
    bool           has_err;
    corm_err_t     err;
    char*          msg;
    char*          sql;
    corm_logger_fn log_fn;
    void*          log_ud;
    char           sp_sql[256];
    uint64_t       elapsed_us;
} tx_sp_log_t;

/* ── Internal Transaction Helpers ── */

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

static int
is_valid_savepoint_name(const char* name)
{
    return corm_is_simple_identifier(name) && strlen(name) <= 128;
}

static void
tx_emit_log(
    corm_logger_fn log_fn, void* log_ud, corm_err_t err, const char* sql, uint64_t elapsed_us)
{
    if (log_fn) {
        corm_log_level_t lvl = err ? CORM_LOG_ERROR : CORM_LOG_INFO;
        log_fn(lvl, sql, elapsed_us, log_ud);
    }
}

static corm_err_t
exec_savepoint_cmd_locked(corm_t*         db,
                          const char*     cmd,
                          const char*     name,
                          corm_logger_fn* out_fn,
                          void**          out_ud,
                          char*           out_sql,
                          size_t          out_sql_sz,
                          uint64_t*       out_elapsed_us)
{
    if (out_fn) {
        *out_fn = NULL;
    }
    if (out_ud) {
        *out_ud = NULL;
    }
    if (out_elapsed_us) {
        *out_elapsed_us = 0;
    }
    if (!db || !db->backend || !name) {
        return CORM_ERR_NULL;
    }
    if (!is_valid_savepoint_name(name)) {
        corm_set_error(db, CORM_ERR_TYPE, "Invalid savepoint name: '%.64s'", name);
        return CORM_ERR_TYPE;
    }
    char sql[256];
    int  n = snprintf(sql, sizeof(sql), "%s %s", cmd, name);
    if (n < 0 || (size_t)n >= sizeof(sql)) {
        corm_set_error(db, CORM_ERR_BOUNDS, "Savepoint command too long");
        return CORM_ERR_BOUNDS;
    }
    if (!db->backend->exec) {
        corm_set_error(db, CORM_ERR_UNSUPPORTED, "Backend does not support SQL execution");
        return CORM_ERR_UNSUPPORTED;
    }
    if (out_sql && out_sql_sz > 0) {
        snprintf(out_sql, out_sql_sz, "%s", sql);
    }
    struct timespec start, end;
    clock_gettime(CLOCK_MONOTONIC, &start);
    corm_record_op_begin_locked(db);
    corm_err_t err = db->backend->exec(db, sql, NULL, 0);
    clock_gettime(CLOCK_MONOTONIC, &end);
    if (out_elapsed_us) {
        *out_elapsed_us = corm_elapsed_us_monot(start, end);
    }
    corm_record_op_finish_locked(db, err, sql, out_fn, out_ud);
    return err;
}

static corm_err_t
exec_savepoint_cmd(corm_t* db, const char* cmd, const char* name)
{
    if (!db || !name) {
        return CORM_ERR_NULL;
    }
    corm_logger_fn log_fn = NULL;
    void*          log_ud = NULL;
    char           sql[256] = "";
    uint64_t       elapsed_us = 0;
    pthread_mutex_lock(&db->backend_lock);
    corm_err_t err =
        exec_savepoint_cmd_locked(db, cmd, name, &log_fn, &log_ud, sql, sizeof(sql), &elapsed_us);
    pthread_mutex_unlock(&db->backend_lock);
    tx_emit_log(log_fn, log_ud, err, sql[0] ? sql : NULL, elapsed_us);
    return err;
}

/* ── Transaction API ── */

corm_err_t
corm_begin(corm_t* db)
{
    if (!db || !db->backend) {
        return CORM_ERR_NULL;
    }
    pthread_mutex_lock(&db->backend_lock);
    int        inflight = 0;
    corm_err_t gerr = corm_async_tx_guard(db, &inflight);
    if (gerr == CORM_ERR_CLOSED) {
        corm_set_error(db, CORM_ERR_CLOSED, "Cannot begin transaction: connection is closing");
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_ERR_CLOSED;
    }
    if (gerr == CORM_ERR_BUSY) {
        corm_set_error(db,
                       CORM_ERR_BUSY,
                       "Cannot begin transaction: %d async operation(s) in flight",
                       inflight);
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
            if (iso_sql &&
                (db->backend->type == CORM_BACKEND_POSTGRES ||
                 db->backend->type == CORM_BACKEND_ORACLE) &&
                db->backend->exec) {
                char buf[256];
                snprintf(buf, sizeof(buf), "SET TRANSACTION ISOLATION LEVEL %s", iso_sql);
                err = db->backend->exec(db, buf, NULL, 0);
                if (err != CORM_OK) {
                    /* Fail closed: without a usable rollback the server-side
                     * transaction stays open, so poison the handle to keep the
                     * pool from recycling it as a clean connection. */
                    if (!db->backend->rollback || db->backend->rollback(db) != CORM_OK) {
                        db->tx_poisoned = 1;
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
    if (db->tx_depth <= 0) {
        corm_set_error(db, CORM_ERR_TX, "Cannot commit: no active transaction");
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_ERR_TX;
    }
    if (db->tx_depth > 1) {
        corm_set_error(db,
                       CORM_ERR_TX,
                       "Cannot call corm_commit while nested savepoint transaction is active");
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_ERR_TX;
    }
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

static void
tx_snapshot_error(corm_t* db, tx_sp_log_t* snap)
{
    memset(snap, 0, sizeof(*snap));
    pthread_mutex_lock(&db->backend_lock);
    snap->err = db->last_err;
    if (snap->err != CORM_OK) {
        snap->has_err = true;
        snap->msg = db->err_msg ? corm_strdup(db->err_msg) : NULL;
        snap->sql = db->err_sql ? corm_strdup(db->err_sql) : NULL;
    }
    pthread_mutex_unlock(&db->backend_lock);
}

static void
tx_restore_error(corm_t* db, tx_sp_log_t* snap)
{
    if (snap->has_err) {
        pthread_mutex_lock(&db->backend_lock);
        if (!db->tx_poisoned) {
            corm_set_error_sql(
                db, snap->err, snap->sql, "%s", snap->msg ? snap->msg : "Transaction failed");
        }
        pthread_mutex_unlock(&db->backend_lock);
    }
    corm_free(snap->msg);
    corm_free(snap->sql);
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
            tx_sp_log_t snap;
            tx_snapshot_error(db, &snap);
            corm_rollback_if_active(db);
            tx_restore_error(db, &snap);
            return cerr;
        }
        return CORM_OK;
    }
    tx_sp_log_t snap;
    tx_snapshot_error(db, &snap);
    corm_rollback(db);
    tx_restore_error(db, &snap);
    return err;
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

    if (db->backend->type == CORM_BACKEND_ORACLE) {
        if (level != CORM_ISOLATION_READ_COMMITTED && level != CORM_ISOLATION_SERIALIZABLE) {
            corm_set_error(db,
                           CORM_ERR_UNSUPPORTED,
                           "Oracle only supports READ COMMITTED and SERIALIZABLE isolation levels");
            pthread_mutex_unlock(&db->backend_lock);
            return CORM_ERR_UNSUPPORTED;
        }
        if (db->tx_depth == 0) {
            db->has_pending_isolation = 1;
            db->pending_isolation = level;
            corm_record_op_begin_locked(db);
            pthread_mutex_unlock(&db->backend_lock);
            return CORM_OK;
        }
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
    if (!db || !name) {
        return CORM_ERR_NULL;
    }
    if (db->backend && db->backend->type == CORM_BACKEND_ORACLE) {
        if (!is_valid_savepoint_name(name)) {
            pthread_mutex_lock(&db->backend_lock);
            corm_set_error(db, CORM_ERR_TYPE, "Invalid savepoint name: '%.64s'", name);
            pthread_mutex_unlock(&db->backend_lock);
            return CORM_ERR_TYPE;
        }
        /* Oracle does not support RELEASE SAVEPOINT; savepoints are released automatically
         * when the enclosing transaction commits or rolls back. */
        return CORM_OK;
    }
    return exec_savepoint_cmd(db, "RELEASE SAVEPOINT", name);
}

/* ── Nested Transaction API (corm_tx_t) ── */

corm_err_t
corm_tx_begin(corm_t* db, corm_tx_t** out)
{
    if (!db || !db->backend || !out) {
        return CORM_ERR_NULL;
    }
    corm_tx_t* tx = (corm_tx_t*)corm_malloc(sizeof(corm_tx_t));
    if (!tx) {
        return CORM_ERR_NOMEM;
    }
    corm_logger_fn log_fn = NULL;
    void*          log_ud = NULL;
    char           sp_sql[256] = "";
    uint64_t       elapsed_us = 0;
    corm_err_t     err = CORM_OK;
    pthread_mutex_lock(&db->backend_lock);
    int        inflight = 0;
    corm_err_t gerr = corm_async_tx_guard(db, &inflight);
    if (gerr == CORM_ERR_CLOSED) {
        corm_set_error(db, CORM_ERR_CLOSED, "Cannot begin transaction: connection is closing");
        err = CORM_ERR_CLOSED;
        goto cleanup;
    }
    if (gerr == CORM_ERR_BUSY) {
        corm_set_error(db,
                       CORM_ERR_BUSY,
                       "Cannot begin transaction: %d async operation(s) in flight",
                       inflight);
        err = CORM_ERR_BUSY;
        goto cleanup;
    }
    tx->db = db;
    tx->depth = db->tx_depth;
    tx->sp_idx = -1;
    tx->sp_count = 0;
    tx->finished = false;

    if (db->tx_depth == 0) {
        if (!db->backend->begin) {
            corm_set_error(db, CORM_ERR_UNSUPPORTED, "Backend does not support transactions");
            err = CORM_ERR_UNSUPPORTED;
            goto cleanup;
        }
        corm_record_op_begin_locked(db);
        err = db->backend->begin(db);
        if (err == CORM_OK && db->has_pending_isolation) {
            const char* iso_sql = isolation_level_sql(db->pending_isolation);
            db->has_pending_isolation = 0;
            if (iso_sql &&
                (db->backend->type == CORM_BACKEND_POSTGRES ||
                 db->backend->type == CORM_BACKEND_ORACLE) &&
                db->backend->exec) {
                char buf[256];
                snprintf(buf, sizeof(buf), "SET TRANSACTION ISOLATION LEVEL %s", iso_sql);
                err = db->backend->exec(db, buf, NULL, 0);
                if (err != CORM_OK) {
                    /* Fail closed: without a usable rollback the server-side
                     * transaction stays open, so poison the handle to keep the
                     * pool from recycling it as a clean connection. */
                    if (!db->backend->rollback || db->backend->rollback(db) != CORM_OK) {
                        db->tx_poisoned = 1;
                    }
                }
            }
        }
        corm_record_op_finish_locked(db, err, NULL, NULL, NULL);
        if (err != CORM_OK) {
            goto cleanup;
        }
        db->tx_seq++;
    } else {
        char sp_name[64];
        int  sp_num = db->sp_seq++;
        snprintf(sp_name, sizeof(sp_name), "corm_sp_%d", sp_num);
        err = exec_savepoint_cmd_locked(
            db, "SAVEPOINT", sp_name, &log_fn, &log_ud, sp_sql, sizeof(sp_sql), &elapsed_us);
        if (err != CORM_OK) {
            goto cleanup;
        }
        tx->sp_idx = sp_num;
        db->sp_count++;
    }
    db->tx_depth++;
    *out = tx;
    pthread_mutex_unlock(&db->backend_lock);
    tx_emit_log(log_fn, log_ud, err, sp_sql[0] ? sp_sql : NULL, elapsed_us);
    return CORM_OK;

cleanup:
    pthread_mutex_unlock(&db->backend_lock);
    tx_emit_log(log_fn, log_ud, err, sp_sql[0] ? sp_sql : NULL, elapsed_us);
    corm_free(tx);
    return err;
}

corm_err_t
corm_tx_commit(corm_tx_t* tx)
{
    if (!tx || !tx->db || !tx->db->backend) {
        return CORM_ERR_NULL;
    }
    corm_t*        db = tx->db;
    corm_logger_fn log_fn = NULL;
    void*          log_ud = NULL;
    char           sp_sql[256] = "";
    uint64_t       elapsed_us = 0;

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
    corm_err_t              err = CORM_OK;
    corm_cache_dirty_snap_t snap = {0};
    if (db->tx_depth == 1) {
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
            db->tx_depth = 0;
            db->sp_count = 0;
            db->sp_seq = 0;
            corm_cache_on_tx_rollback(db);
            tx->finished = true;
        }
        corm_record_op_finish_locked(db, err, NULL, NULL, NULL);
    } else if (db->backend->type != CORM_BACKEND_ORACLE) {
        char sp_name[64];
        snprintf(sp_name, sizeof(sp_name), "corm_sp_%d", tx->sp_idx);
        err = exec_savepoint_cmd_locked(db,
                                        "RELEASE SAVEPOINT",
                                        sp_name,
                                        &log_fn,
                                        &log_ud,
                                        sp_sql,
                                        sizeof(sp_sql),
                                        &elapsed_us);
    }
    if (db->tx_depth > 1 && err == CORM_OK) {
        db->tx_depth--;
        tx->finished = true;
    }
    pthread_mutex_unlock(&db->backend_lock);
    tx_emit_log(log_fn, log_ud, err, sp_sql[0] ? sp_sql : NULL, elapsed_us);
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
    if (!tx || !tx->db || !tx->db->backend) {
        return CORM_ERR_NULL;
    }
    corm_t*        db = tx->db;
    corm_logger_fn log_fn1 = NULL, log_fn2 = NULL;
    void *         log_ud1 = NULL, *log_ud2 = NULL;
    char           sp_sql1[256] = "", sp_sql2[256] = "";
    uint64_t       elapsed1 = 0, elapsed2 = 0;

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
        char sp_name[64];
        snprintf(sp_name, sizeof(sp_name), "corm_sp_%d", tx->sp_idx);
        err = exec_savepoint_cmd_locked(db,
                                        "ROLLBACK TO SAVEPOINT",
                                        sp_name,
                                        &log_fn1,
                                        &log_ud1,
                                        sp_sql1,
                                        sizeof(sp_sql1),
                                        &elapsed1);
        if (err == CORM_OK && db->backend->type != CORM_BACKEND_ORACLE) {
            err = exec_savepoint_cmd_locked(db,
                                            "RELEASE SAVEPOINT",
                                            sp_name,
                                            &log_fn2,
                                            &log_ud2,
                                            sp_sql2,
                                            sizeof(sp_sql2),
                                            &elapsed2);
        }
        if (err != CORM_OK) {
            db->tx_poisoned = 1;
        }
        db->tx_depth--;
    }
    tx->finished = true;
    pthread_mutex_unlock(&db->backend_lock);
    tx_emit_log(log_fn1, log_ud1, err, sp_sql1[0] ? sp_sql1 : NULL, elapsed1);
    tx_emit_log(log_fn2, log_ud2, err, sp_sql2[0] ? sp_sql2 : NULL, elapsed2);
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
    /* Only uncommitted active transactions are rolled back; already committed
     * or rolled-back handles must not touch db (db may even be closed). */
    if (!tx->finished && tx->db) {
        (void)corm_tx_rollback(tx);
    }
    corm_free(tx);
}

bool
corm_in_transaction(const corm_t* db)
{
    return corm_tx_depth(db) > 0;
}

int
corm_tx_depth(const corm_t* db)
{
    if (!db) {
        return 0;
    }
    pthread_mutex_lock((pthread_mutex_t*)&db->backend_lock);
    int depth = db->tx_depth;
    pthread_mutex_unlock((pthread_mutex_t*)&db->backend_lock);
    return depth > 0 ? depth : 0;
}
