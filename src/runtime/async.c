/**
 * @file async.c
 * @brief Pthread-based asynchronous query execution futures with condvar wait and cancellation.
 */
#include "internal/async.h"
#include <assert.h>
#include "internal/corm_internal.h"
#include "corm/query.h"
#include <errno.h>
#include <sched.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>

static int
async_cond_init(pthread_cond_t* cond)
{
#if !defined(__APPLE__) && !defined(_WIN32)
    pthread_condattr_t attr;
    if (pthread_condattr_init(&attr) != 0) {
        return -1;
    }
    int rc = pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    if (rc == 0) {
        rc = pthread_cond_init(cond, &attr);
    }
    pthread_condattr_destroy(&attr);
    return rc;
#else
    return pthread_cond_init(cond, NULL);
#endif
}

static void
async_link_locked(corm_t* db, corm_future_t* f)
{
    f->owner_db = db;
    f->db_prev = NULL;
    f->db_next = db->async_head;
    if (db->async_head) {
        db->async_head->db_prev = f;
    }
    db->async_head = f;
}

void
corm__async_unlink_locked(corm_t* db, corm_future_t* f)
{
    if (f->owner_db != db) {
        return;
    }
    if (f->db_prev) {
        f->db_prev->db_next = f->db_next;
    } else if (db->async_head == f) {
        db->async_head = f->db_next;
    }
    if (f->db_next) {
        f->db_next->db_prev = f->db_prev;
    }
    f->db_prev = NULL;
    f->db_next = NULL;
    f->owner_db = NULL;
}

static corm_err_t
async_exec_structured(corm_future_t*  f,
                      corm_query_t*   q,
                      corm_backend_t* bt,
                      corm_result_t** out_res,
                      int64_t*        out_affected,
                      bool*           handled)
{
    *handled = false;
    corm_err_t err = CORM_OK;
    if (bt->find_query && q->op == CORM_OP_SELECT) {
        *handled = true;
        pthread_mutex_lock(&q->db->backend_lock);
        if (corm__future_is_canceled(f)) {
            pthread_mutex_unlock(&q->db->backend_lock);
            return CORM_ERR_ABORTED;
        }
        err = bt->find_query(q->db, q, out_res);
        pthread_mutex_unlock(&q->db->backend_lock);
        return err;
    }
    if (bt->update_query && q->op == CORM_OP_UPDATE) {
        *handled = true;
        pthread_mutex_lock(&q->db->backend_lock);
        if (corm__future_is_canceled(f)) {
            pthread_mutex_unlock(&q->db->backend_lock);
            return CORM_ERR_ABORTED;
        }
        int ga = 0;
        err = bt->update_query(q->db, q, &ga);
        if (err == CORM_OK) {
            *out_affected = (int64_t)ga;
        }
        pthread_mutex_unlock(&q->db->backend_lock);
        return err;
    }
    if (bt->delete_query && q->op == CORM_OP_DELETE) {
        *handled = true;
        pthread_mutex_lock(&q->db->backend_lock);
        if (corm__future_is_canceled(f)) {
            pthread_mutex_unlock(&q->db->backend_lock);
            return CORM_ERR_ABORTED;
        }
        int ga = 0;
        err = bt->delete_query(q->db, q, &ga);
        if (err == CORM_OK) {
            *out_affected = (int64_t)ga;
        }
        pthread_mutex_unlock(&q->db->backend_lock);
        return err;
    }
    return CORM_OK;
}

static corm_err_t
async_merge_cte_params(const corm_query_t* q,
                       corm_value_t**      out_merged,
                       corm_value_t**      out_params,
                       int*                out_count)
{
    *out_merged = NULL;
    *out_params = q->params;
    *out_count = q->param_count;
    if (q->cte_count <= 0) {
        return CORM_OK;
    }
    int cte_total = 0;
    for (int i = 0; i < q->cte_count; i++) {
        cte_total += q->ctes[i].param_count;
    }
    if (cte_total <= 0) {
        return CORM_OK;
    }
    corm_value_t* merged =
        (corm_value_t*)corm_malloc((size_t)(cte_total + q->param_count) * sizeof(corm_value_t));
    if (!merged) {
        return CORM_ERR_NOMEM;
    }
    int pos = 0;
    for (int i = 0; i < q->cte_count; i++) {
        for (int j = 0; j < q->ctes[i].param_count; j++) {
            merged[pos++] = q->ctes[i].params[j];
        }
    }
    for (int i = 0; i < q->param_count; i++) {
        merged[pos++] = q->params[i];
    }
    *out_merged = merged;
    *out_params = merged;
    *out_count = pos;
    return CORM_OK;
}

static corm_err_t
async_exec_sql(corm_future_t*  f,
               corm_query_t*   q,
               corm_backend_t* bt,
               corm_result_t** out_res,
               int64_t*        out_affected)
{
    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    corm_backend_type_t bt_type = q->db ? q->db->backend->type : CORM_BACKEND_SQLITE;
    corm_err_t          err = corm_build_sql(q, &sql, bt_type);

    /* Sync params back to f unconditionally: corm_build_sql may have dropped or
     * reallocated q->params via drop_tail_params / corm_expr_bind_params before
     * failing later in rendering. */
    f->params_copy = q->params;
    f->param_count = q->param_count;

    if (err != CORM_OK) {
        corm_strbuf_free(&sql);
        return err;
    }

    if (q->op == CORM_OP_SELECT) {
        if (!bt->query) {
            corm_strbuf_free(&sql);
            return CORM_ERR_UNSUPPORTED;
        }
        corm_value_t* all_params = q->params;
        int           all_count = q->param_count;
        corm_value_t* merged = NULL;
        err = async_merge_cte_params(q, &merged, &all_params, &all_count);
        if (err != CORM_OK) {
            corm_strbuf_free(&sql);
            return err;
        }
        pthread_mutex_lock(&q->db->backend_lock);
        if (corm__future_is_canceled(f)) {
            err = CORM_ERR_ABORTED;
        } else {
            err = bt->query(q->db, corm_strbuf_cstr(&sql), all_params, all_count, out_res);
        }
        pthread_mutex_unlock(&q->db->backend_lock);
        corm_free(merged);
    } else {
        pthread_mutex_lock(&q->db->backend_lock);
        int got_affected = 0;
        if (corm__future_is_canceled(f)) {
            err = CORM_ERR_ABORTED;
        } else if (bt->exec2 != NULL) {
            err = bt->exec2(
                q->db, corm_strbuf_cstr(&sql), q->params, q->param_count, NULL, &got_affected);
        } else if (bt->exec != NULL) {
            err = bt->exec(q->db, corm_strbuf_cstr(&sql), q->params, q->param_count);
            if (err == CORM_OK) {
                if (bt->rows_affected) {
                    got_affected = bt->rows_affected(q->db);
                } else if (q->op == CORM_OP_INSERT) {
                    got_affected = 1;
                }
            }
        } else {
            err = CORM_ERR_UNSUPPORTED;
        }
        if (err == CORM_OK) {
            *out_affected = (int64_t)got_affected;
        }
        pthread_mutex_unlock(&q->db->backend_lock);
    }

    corm_strbuf_free(&sql);
    return err;
}

/* ── Worker thread ── */

static void*
corm_future_worker(void* arg)
{
    corm_future_t*  f = (corm_future_t*)arg;
    corm_query_t*   q = f->query_copy;
    corm_t*         db = q->db;
    corm_backend_t* bt = db ? db->backend : NULL;
    corm_err_t      err = CORM_OK;
    corm_result_t*  res = NULL;
    int64_t         affected = 0;

    if (corm__future_is_canceled(f)) {
        err = CORM_ERR_ABORTED;
        goto done;
    }
    if (!bt) {
        err = CORM_ERR_NULL;
        goto done;
    }
    if (q->build_err != CORM_OK) {
        err = q->build_err;
        goto done;
    }

    bool handled = false;
    err = async_exec_structured(f, q, bt, &res, &affected, &handled);
    if (!handled) {
        err = async_exec_sql(f, q, bt, &res, &affected);
    }

    if (err == CORM_OK &&
        (q->op == CORM_OP_INSERT || q->op == CORM_OP_UPDATE || q->op == CORM_OP_DELETE) &&
        corm_query_effective_table(q) != NULL) {
        corm_err_t inv_err = corm_cache_on_table_write(db, corm_query_effective_table(q));
        if (inv_err != CORM_OK) {
            err = inv_err;
        }
    }

done:
    pthread_mutex_lock(&f->lock);
    if ((f->canceled & CORM_ASYNC_CANCEL_REQ) != 0) {
        if (res) {
            corm_result_release(res);
            res = NULL;
        }
        affected = 0;
        err = CORM_ERR_ABORTED;
    }
    f->err = err;
    f->result = res;
    f->affected_rows = affected;
    f->status = CORM_FUTURE_DONE;
    f->completed = 1;
    pthread_cond_broadcast(&f->cond);
    /* Hold the inflight slot until any concurrent backend->interrupt(db)
     * in corm_future_cancel() returns, preventing corm_close(db) UAF. */
    while (f->canceled & CORM_ASYNC_INTERRUPT) {
        pthread_cond_wait(&f->cond, &f->lock);
    }
    pthread_mutex_unlock(&f->lock);
    if (db) {
        corm__async_release_slot(db);
    }
    return NULL;
}

/* ── Public API ── */

corm_err_t
corm_async_db_init(corm_t* db)
{
    if (!db) {
        return CORM_ERR_NULL;
    }
    if (pthread_mutex_init(&db->async_lock, NULL) != 0) {
        return CORM_ERR_NOMEM;
    }
    if (pthread_cond_init(&db->async_cond, NULL) != 0) {
        pthread_mutex_destroy(&db->async_lock);
        return CORM_ERR_NOMEM;
    }
    db->async_head = NULL;
    return CORM_OK;
}

void
corm_async_db_destroy(corm_t* db)
{
    if (!db) {
        return;
    }
    pthread_cond_destroy(&db->async_cond);
    pthread_mutex_destroy(&db->async_lock);
}

int
corm_async_inflight_count(corm_t* db)
{
    if (!db) {
        return 0;
    }
    pthread_mutex_lock(&db->async_lock);
    int count = db->async_inflight;
    pthread_mutex_unlock(&db->async_lock);
    return count;
}

corm_err_t
corm_async_tx_guard(corm_t* db, int* out_inflight)
{
    if (!db) {
        return CORM_ERR_NULL;
    }
    pthread_mutex_lock(&db->async_lock);
    if (db->closing) {
        pthread_mutex_unlock(&db->async_lock);
        return CORM_ERR_CLOSED;
    }
    if (db->async_inflight > 0) {
        if (out_inflight) {
            *out_inflight = db->async_inflight;
        }
        pthread_mutex_unlock(&db->async_lock);
        return CORM_ERR_BUSY;
    }
    pthread_mutex_unlock(&db->async_lock);
    return CORM_OK;
}

corm_err_t
corm_async_begin_close(corm_t* db)
{
    if (!db) {
        return CORM_ERR_NULL;
    }

    pthread_mutex_lock(&db->async_lock);
    if (db->closing) {
        pthread_mutex_unlock(&db->async_lock);
        return CORM_ERR_CLOSED;
    }
    db->closing = 1;
    bool has_inflight = (db->async_inflight > 0);
    pthread_mutex_unlock(&db->async_lock);

    /* When no async worker is running, check tx_depth under backend_lock.
     * (When has_inflight is true, tx_depth is guaranteed 0 because tx and
     * async are mutually exclusive, and locking backend_lock before
     * interrupting a slow worker would stall cancellation.) */
    if (!has_inflight) {
        pthread_mutex_lock(&db->backend_lock);
        if (db->tx_depth > 0) {
            corm_set_error(db,
                           CORM_ERR_BUSY,
                           "Cannot close: transaction still open, commit or roll back first");
            pthread_mutex_lock(&db->async_lock);
            db->closing = 0;
            pthread_mutex_unlock(&db->async_lock);
            pthread_mutex_unlock(&db->backend_lock);
            return CORM_ERR_BUSY;
        }
        pthread_mutex_unlock(&db->backend_lock);
    }

    /* Detach every tracked future, mark unfinished ones canceled, and pin
     * each future via refs++ so concurrent corm_future_free() cannot UAF it. */
    corm_future_t* local_head = NULL;
    bool           need_interrupt = false;
    pthread_mutex_lock(&db->async_lock);
    while (db->async_head != NULL) {
        corm_future_t* f = db->async_head;
        if (pthread_mutex_trylock(&f->lock) != 0) {
            /* Respect f->lock -> db->async_lock order used by corm_future_free(). */
            pthread_mutex_unlock(&db->async_lock);
            sched_yield();
            pthread_mutex_lock(&db->async_lock);
            continue;
        }
        corm__async_unlink_locked(db, f);
        f->refs++;
        if (!f->completed) {
            f->canceled |= CORM_ASYNC_CANCEL_REQ;
            need_interrupt = true;
            pthread_cond_broadcast(&f->cond);
        }
        pthread_mutex_unlock(&f->lock);
        f->drain_next = local_head;
        local_head = f;
    }
    pthread_mutex_unlock(&db->async_lock);

    if (need_interrupt && db->backend && db->backend->interrupt) {
        db->backend->interrupt(db);
    }

    while (local_head != NULL) {
        corm_future_t* next = local_head->drain_next;
        local_head->drain_next = NULL;
        if (need_interrupt) {
            corm__async_wait_and_interrupt(db, local_head);
        }
        corm__future_join_once(local_head);
        corm__future_unref(local_head);
        local_head = next;
    }

    /* Wait for any in-flight submit or unlinked worker to release its slot. */
    pthread_mutex_lock(&db->async_lock);
    while (db->async_inflight > 0) {
        pthread_cond_wait(&db->async_cond, &db->async_lock);
    }
    pthread_mutex_unlock(&db->async_lock);
    return CORM_OK;
}

corm_err_t
corm_query_async(const corm_query_t* query, corm_future_t** out_future)
{
    if (!query || !out_future || !query->db) {
        return CORM_ERR_NULL;
    }
    /* The worker does not run relation preloads. Refuse at submit time on every
     * backend instead of silently returning rows without their relations. */
    if (query->preload_count > 0) {
        return CORM_ERR_UNSUPPORTED;
    }

    /* Refuse overlap with an open transaction before cloning anything:
     * the worker would otherwise execute inside (or around) another
     * thread's tx. Callers get CORM_ERR_BUSY instead of silent mixing.
     * When async_inflight > 0, tx_depth is already guaranteed 0, so we
     * reserve a slot under async_lock without blocking on backend_lock
     * (which an executing async worker may currently hold). */
    corm_t* db = query->db;
    pthread_mutex_lock(&db->async_lock);
    if (db->closing || db->async_inflight >= CORM_ASYNC_MAX_INFLIGHT) {
        pthread_mutex_unlock(&db->async_lock);
        return CORM_ERR_BUSY;
    }
    if (db->async_inflight > 0) {
        db->async_inflight++;
        pthread_mutex_unlock(&db->async_lock);
    } else {
        pthread_mutex_unlock(&db->async_lock);
        pthread_mutex_lock(&db->backend_lock);
        pthread_mutex_lock(&db->async_lock);
        if (db->closing || db->tx_depth > 0 || db->async_inflight >= CORM_ASYNC_MAX_INFLIGHT) {
            pthread_mutex_unlock(&db->async_lock);
            pthread_mutex_unlock(&db->backend_lock);
            return CORM_ERR_BUSY;
        }
        db->async_inflight++;
        pthread_mutex_unlock(&db->async_lock);
        pthread_mutex_unlock(&db->backend_lock);
    }

    corm_future_t* f = (corm_future_t*)corm_malloc(sizeof(corm_future_t));
    if (!f) {
        corm__async_release_slot(db);
        return CORM_ERR_NOMEM;
    }
    memset(f, 0, sizeof(*f));
    f->status = CORM_FUTURE_PENDING;
    f->refs = 1;
    f->completed = 0;
    if (pthread_mutex_init(&f->lock, NULL) != 0) {
        corm_free(f);
        corm__async_release_slot(db);
        return CORM_ERR_GENERIC;
    }
    if (async_cond_init(&f->cond) != 0) {
        pthread_mutex_destroy(&f->lock);
        corm_free(f);
        corm__async_release_slot(db);
        return CORM_ERR_GENERIC;
    }

    corm_err_t err = corm__async_clone_query(f, query);
    if (err != CORM_OK) {
        pthread_mutex_destroy(&f->lock);
        pthread_cond_destroy(&f->cond);
        corm_free(f);
        corm__async_release_slot(db);
        return err;
    }

    /* Spawn and publish into db->async_head under db->async_lock so
     * corm_close() either sees the live thread or aborts this submit cleanly. */
    pthread_mutex_lock(&db->async_lock);
    if (db->closing) {
        db->async_inflight--;
        if (db->async_inflight == 0) {
            pthread_cond_broadcast(&db->async_cond);
        }
        pthread_mutex_unlock(&db->async_lock);
        corm__future_destroy_final(f);
        return CORM_ERR_BUSY;
    }
    if (pthread_create(&f->tid, NULL, corm_future_worker, f) != 0) {
        db->async_inflight--;
        if (db->async_inflight == 0) {
            pthread_cond_broadcast(&db->async_cond);
        }
        pthread_mutex_unlock(&db->async_lock);
        corm__future_destroy_final(f);
        return CORM_ERR_GENERIC;
    }
    async_link_locked(db, f);
    pthread_mutex_unlock(&db->async_lock);

    *out_future = f;
    return CORM_OK;
}
