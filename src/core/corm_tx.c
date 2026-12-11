/**
 * @file corm_tx.c
 * @brief Transactions, savepoint nesting, isolation levels, and locked backend vtable wrappers.
 */
#include "corm/corm_pub.h"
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

/* ── Transaction API ── */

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
            if (iso_sql &&
                (db->backend->type == CORM_BACKEND_POSTGRES ||
                 db->backend->type == CORM_BACKEND_ORACLE) &&
                db->backend->exec) {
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
            if (iso_sql &&
                (db->backend->type == CORM_BACKEND_POSTGRES ||
                 db->backend->type == CORM_BACKEND_ORACLE) &&
                db->backend->exec) {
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
    /* Uncommitted active tx is safely checked and rolled back under backend_lock */
    if (tx->db) {
        (void)corm_tx_rollback(tx);
    }
    corm_free(tx);
}
