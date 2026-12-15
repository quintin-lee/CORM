/**
 * @file future.c
 * @brief Future reference counting, query deep-copy/clone, and slot release shared with async.c.
 */
#include "internal/async.h"
#include "internal/corm_internal.h"
#include "corm/query.h"
#include <stdint.h>
#include <string.h>
#include <time.h>

static void async_free_query_copy(corm_query_t* qc);

/* ── Future-side param/strbuf deep-copy helpers ── */

static void
strbuf_clone(corm_strbuf_t* dst, const corm_strbuf_t* src)
{
    dst->buf = NULL;
    dst->len = 0;
    dst->cap = 0;
    if (src && src->buf) {
        dst->buf = (char*)corm_malloc(src->len + 1);
        if (dst->buf) {
            memcpy(dst->buf, src->buf, src->len + 1);
            dst->len = src->len;
            dst->cap = src->len + 1;
        }
    }
}

static void
strbuf_free_all(corm_strbuf_t** sbs, int n)
{
    for (int i = 0; i < n; i++) {
        corm_strbuf_free(sbs[i]);
    }
}

/* ── Clone params ── */

static void
free_single_param(corm_value_t* v)
{
    corm_param_free(v);
}

static corm_err_t
clone_params(corm_t* ctx, const corm_value_t* src, int count, corm_value_t** out, int* out_count)
{
    if (count <= 0) {
        *out = NULL;
        *out_count = 0;
        return CORM_OK;
    }
    corm_value_t* dst = (corm_value_t*)corm_ctx_alloc(ctx, (size_t)count * sizeof(corm_value_t));
    if (!dst) {
        return CORM_ERR_NOMEM;
    }
    for (int i = 0; i < count; i++) {
        dst[i] = src[i];
        if (!corm_param_deep_copy(&dst[i])) {
            for (int j = 0; j < i; j++) {
                free_single_param(&dst[j]);
            }
            corm_ctx_free(ctx, dst);
            return CORM_ERR_NOMEM;
        }
    }
    *out = dst;
    *out_count = count;
    return CORM_OK;
}

static void
free_params(corm_t* ctx, corm_value_t* p, int n)
{
    if (!p) {
        return;
    }
    for (int i = 0; i < n; i++) {
        free_single_param(&p[i]);
    }
    corm_ctx_free(ctx, p);
}

bool
corm__future_is_canceled(corm_future_t* f)
{
    pthread_mutex_lock(&f->lock);
    bool canceled = (f->canceled & CORM_ASYNC_CANCEL_REQ) != 0;
    pthread_mutex_unlock(&f->lock);
    return canceled;
}

void
corm__future_destroy_final(corm_future_t* f)
{
    if (f->result) {
        corm_result_release(f->result);
        f->result = NULL;
    }
    if (f->query_copy) {
        async_free_query_copy(f->query_copy);
        f->query_copy = NULL;
        f->params_copy = NULL;
        f->param_count = 0;
    } else {
        free_params(NULL, f->params_copy, f->param_count);
        f->params_copy = NULL;
        f->param_count = 0;
    }
    pthread_mutex_destroy(&f->lock);
    pthread_cond_destroy(&f->cond);
    corm_free(f);
}

void
corm__future_unref(corm_future_t* f)
{
    pthread_mutex_lock(&f->lock);
    f->refs--;
    bool last = (f->refs == 0);
    pthread_mutex_unlock(&f->lock);
    if (last) {
        corm__future_destroy_final(f);
    }
}

/* Join the worker pthread exactly once and release query_copy while db is
 * still alive. Safe to invoke concurrently from corm_close() and
 * corm_future_free(). */
void
corm__future_join_once(corm_future_t* f)
{
    pthread_mutex_lock(&f->lock);
    while (!f->joined && f->joining) {
        pthread_cond_wait(&f->cond, &f->lock);
    }
    if (f->joined) {
        pthread_mutex_unlock(&f->lock);
        return;
    }
    f->joining = 1;
    pthread_t tid = f->tid;
    pthread_mutex_unlock(&f->lock);

    pthread_join(tid, NULL);

    pthread_mutex_lock(&f->lock);
    corm_query_t* qc = f->query_copy;
    f->query_copy = NULL;
    f->params_copy = NULL;
    f->param_count = 0;
    pthread_mutex_unlock(&f->lock);

    if (qc) {
        async_free_query_copy(qc);
    }

    pthread_mutex_lock(&f->lock);
    f->joined = 1;
    f->joining = 0;
    pthread_cond_broadcast(&f->cond);
    pthread_mutex_unlock(&f->lock);
}

/* Re-issue backend->interrupt(db) with bounded exponential backoff while
 * waiting for an incomplete future to finish. This closes the microsecond
 * race window where an initial interrupt fires before the worker enters
 * sqlite3_step / PQexec / etc., without flooding remote backends (PG
 * PQcancel TCP connections or MySQL KILL QUERY / mark-only warnings) if
 * a query cannot be interrupted immediately. */
void
corm__async_wait_and_interrupt(corm_t* db, corm_future_t* f)
{
    if (!db || !db->backend || !db->backend->interrupt) {
        return;
    }
    static const int64_t backoff_ms[] = {10, 20, 40, 80, 160};
    for (size_t i = 0; i < sizeof(backoff_ms) / sizeof(backoff_ms[0]); i++) {
        if (corm_future_wait_timeout(f, backoff_ms[i]) != 0) {
            return;
        }
        db->backend->interrupt(db);
    }
}

/* ── Slot release and query copy/clone helpers ── */

void
corm__async_release_slot(corm_t* db)
{
    pthread_mutex_lock(&db->async_lock);
    db->async_inflight--;
    if (db->async_inflight == 0) {
        pthread_cond_broadcast(&db->async_cond);
    }
    pthread_mutex_unlock(&db->async_lock);
}

static void
async_free_query_copy(corm_query_t* qc)
{
    if (!qc) {
        return;
    }
    for (int i = 0; i < qc->set_count; i++) {
        corm_free(qc->set_items[i].field);
        corm_param_free(&qc->set_items[i].value);
    }
    corm_free(qc->set_items);
    for (int i = 0; i < qc->order_count; i++) {
        corm_free(qc->order_items[i].field);
    }
    corm_free(qc->order_items);
    for (int i = 0; i < qc->select_field_count; i++) {
        corm_free(qc->select_fields[i]);
    }
    corm_free(qc->select_fields);

    corm_strbuf_t* sbs[12] = {
        &qc->select_cols,
        &qc->where,
        &qc->order,
        &qc->group,
        &qc->having,
        &qc->joins,
        &qc->set_clause,
        &qc->conflict_cols,
        &qc->conflict_action,
        &qc->returning,
        &qc->last_build_sql,
        &qc->last_exec_sql,
    };
    strbuf_free_all(sbs, 12);
    corm_expr_free(qc->expr_where);
    free_params(qc->db, qc->params, qc->param_count);
    for (int i = 0; i < qc->cte_count; i++) {
        corm_free(qc->ctes[i].name);
        corm_free(qc->ctes[i].sql);
        free_params(NULL, qc->ctes[i].params, qc->ctes[i].param_count);
    }
    corm_free(qc->ctes);
    corm_free(qc);
}

static corm_err_t
async_clone_structured_fields(corm_query_t* dst, const corm_query_t* src)
{
    if (src->set_count > 0 && src->set_items) {
        dst->set_items =
            (corm_set_item_t*)corm_calloc((size_t)src->set_count, sizeof(corm_set_item_t));
        if (!dst->set_items) {
            return CORM_ERR_NOMEM;
        }
        dst->set_cap = src->set_count;
        for (int i = 0; i < src->set_count; i++) {
            char* fld = src->set_items[i].field ? corm_strdup(src->set_items[i].field) : NULL;
            if (src->set_items[i].field && !fld) {
                return CORM_ERR_NOMEM;
            }
            corm_value_t val = src->set_items[i].value;
            if (!corm_param_deep_copy(&val)) {
                corm_free(fld);
                return CORM_ERR_NOMEM;
            }
            dst->set_items[i].field = fld;
            dst->set_items[i].value = val;
            dst->set_count++;
        }
    }
    if (src->order_count > 0 && src->order_items) {
        dst->order_items =
            (corm_order_item_t*)corm_calloc((size_t)src->order_count, sizeof(corm_order_item_t));
        if (!dst->order_items) {
            return CORM_ERR_NOMEM;
        }
        dst->order_cap = src->order_count;
        for (int i = 0; i < src->order_count; i++) {
            dst->order_items[i].field =
                src->order_items[i].field ? corm_strdup(src->order_items[i].field) : NULL;
            dst->order_items[i].desc = src->order_items[i].desc;
            if (src->order_items[i].field && !dst->order_items[i].field) {
                return CORM_ERR_NOMEM;
            }
            dst->order_count++;
        }
    }
    if (src->select_field_count > 0 && src->select_fields) {
        dst->select_fields = (char**)corm_calloc((size_t)src->select_field_count, sizeof(char*));
        if (!dst->select_fields) {
            return CORM_ERR_NOMEM;
        }
        dst->select_field_cap = src->select_field_count;
        for (int i = 0; i < src->select_field_count; i++) {
            dst->select_fields[i] =
                src->select_fields[i] ? corm_strdup(src->select_fields[i]) : NULL;
            if (src->select_fields[i] && !dst->select_fields[i]) {
                return CORM_ERR_NOMEM;
            }
            dst->select_field_count++;
        }
    }
    return CORM_OK;
}

static corm_err_t
async_clone_ctes(corm_query_t* dst, const corm_query_t* src)
{
    if (src->cte_count <= 0 || !src->ctes) {
        return CORM_OK;
    }
    dst->ctes = (corm_cte_entry_t*)corm_calloc((size_t)src->cte_count, sizeof(corm_cte_entry_t));
    if (!dst->ctes) {
        return CORM_ERR_NOMEM;
    }
    dst->cte_cap = src->cte_count;
    for (int i = 0; i < src->cte_count; i++) {
        char* name = src->ctes[i].name ? corm_strdup(src->ctes[i].name) : NULL;
        if (src->ctes[i].name && !name) {
            return CORM_ERR_NOMEM;
        }
        char* sql = src->ctes[i].sql ? corm_strdup(src->ctes[i].sql) : NULL;
        if (src->ctes[i].sql && !sql) {
            corm_free(name);
            return CORM_ERR_NOMEM;
        }
        corm_value_t* params = NULL;
        int           pcount = 0;
        corm_err_t    perr =
            clone_params(NULL, src->ctes[i].params, src->ctes[i].param_count, &params, &pcount);
        if (perr != CORM_OK) {
            corm_free(sql);
            corm_free(name);
            return perr;
        }
        dst->ctes[i].name = name;
        dst->ctes[i].sql = sql;
        dst->ctes[i].params = params;
        dst->ctes[i].param_count = pcount;
        dst->ctes[i].recursive = src->ctes[i].recursive;
        dst->cte_count++;
    }
    return CORM_OK;
}

corm_err_t
corm__async_clone_query(corm_future_t* f, const corm_query_t* src)
{
    corm_query_t* qc = (struct corm_query*)corm_malloc(sizeof(struct corm_query));
    if (!qc) {
        return CORM_ERR_NOMEM;
    }
    memset(qc, 0, sizeof(*qc));
    qc->db = src->db;
    qc->model = src->model;
    qc->op = src->op;
    qc->limit = src->limit;
    qc->offset = src->offset;
    qc->unscoped = src->unscoped;
    qc->distinct = src->distinct;
    qc->no_cache = src->no_cache;
    qc->lock_mode = src->lock_mode;
    qc->build_err = src->build_err;
    qc->expr_bound_count = src->expr_bound_count;
    qc->query_depth = src->query_depth;
    qc->join_count = src->join_count;
    qc->subquery_count = src->subquery_count;
    memcpy(qc->table_override, src->table_override, sizeof(qc->table_override));

    /* Deep-copy CTE entries */
    corm_err_t cte_err = async_clone_ctes(qc, src);
    if (cte_err != CORM_OK) {
        async_free_query_copy(qc);
        return cte_err;
    }

    qc->expr_where = corm_expr_clone(src->expr_where);
    if (src->expr_where && !qc->expr_where) {
        async_free_query_copy(qc);
        return CORM_ERR_NOMEM;
    }

    corm_strbuf_t* sbs[12] = {
        &qc->select_cols,
        &qc->where,
        &qc->order,
        &qc->group,
        &qc->having,
        &qc->joins,
        &qc->set_clause,
        &qc->conflict_cols,
        &qc->conflict_action,
        &qc->returning,
        &qc->last_build_sql,
        &qc->last_exec_sql,
    };
    const corm_strbuf_t* ssbs[12] = {
        &src->select_cols,
        &src->where,
        &src->order,
        &src->group,
        &src->having,
        &src->joins,
        &src->set_clause,
        &src->conflict_cols,
        &src->conflict_action,
        &src->returning,
        &src->last_build_sql,
        &src->last_exec_sql,
    };
    /* Keep in sync with async_free_query_copy(): all 12 strbufs are freed
     * there, so all 12 must be deep-copied here or the worker inherits
     * empty error context for last_build_sql/last_exec_sql. */
    for (int i = 0; i < 12; i++) {
        strbuf_clone(sbs[i], ssbs[i]);
        if (!sbs[i]->buf && ssbs[i]->len > 0) {
            async_free_query_copy(qc);
            return CORM_ERR_NOMEM;
        }
    }

    corm_err_t err =
        clone_params(qc->db, src->params, src->param_count, &f->params_copy, &f->param_count);
    if (err != CORM_OK) {
        async_free_query_copy(qc);
        return err;
    }
    qc->params = f->params_copy;
    qc->param_count = f->param_count;
    qc->param_cap = f->param_count;

    err = async_clone_structured_fields(qc, src);
    if (err != CORM_OK) {
        f->params_copy = NULL;
        f->param_count = 0;
        async_free_query_copy(qc);
        return err;
    }

    f->query_copy = qc;
    return CORM_OK;
}

void
corm_future_wait(corm_future_t* future)
{
    if (!future) {
        return;
    }
    pthread_mutex_lock(&future->lock);
    while (!future->completed) {
        pthread_cond_wait(&future->cond, &future->lock);
    }
    pthread_mutex_unlock(&future->lock);
}

int
corm_future_wait_timeout(corm_future_t* future, int64_t timeout_ms)
{
    if (!future) {
        return -1;
    }
    pthread_mutex_lock(&future->lock);
    if (future->completed) {
        pthread_mutex_unlock(&future->lock);
        return 1;
    }
    if (timeout_ms <= 0) {
        pthread_mutex_unlock(&future->lock);
        return 0;
    }
    const int64_t max_ms = INT64_C(315360000000);
    if (timeout_ms > max_ms) {
        timeout_ms = max_ms;
    }
    struct timespec ts;
#if !defined(__APPLE__) && !defined(_WIN32)
    clock_gettime(CLOCK_MONOTONIC, &ts);
#else
    clock_gettime(CLOCK_REALTIME, &ts);
#endif
    int64_t add_sec = timeout_ms / 1000;
    int64_t add_nsec = (timeout_ms % 1000) * 1000000LL;
    ts.tv_nsec += add_nsec;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += ts.tv_nsec / 1000000000L;
        ts.tv_nsec %= 1000000000L;
    }
    ts.tv_sec += add_sec;
    while (!future->completed) {
        int rc = pthread_cond_timedwait(&future->cond, &future->lock, &ts);
        if (rc != 0) {
            break;
        }
    }
    int result = future->completed ? 1 : 0;
    pthread_mutex_unlock(&future->lock);
    return result;
}

corm_err_t
corm_future_cancel(corm_future_t* future)
{
    if (!future) {
        return CORM_ERR_NULL;
    }
    pthread_mutex_lock(&future->lock);
    if (future->completed) {
        pthread_mutex_unlock(&future->lock);
        return CORM_OK; /* already done, nothing to cancel */
    }
    future->canceled |= CORM_ASYNC_CANCEL_REQ;
    /* If a query is in flight, ask the backend to interrupt it */
    if (!(future->canceled & CORM_ASYNC_INTERRUPT) && future->query_copy &&
        future->query_copy->db && future->query_copy->db->backend &&
        future->query_copy->db->backend->interrupt) {
        corm_t* db = future->query_copy->db;
        future->canceled |= CORM_ASYNC_INTERRUPT;
        /* Unlock future->lock before calling backend interrupt to avoid
         * potential deadlock if the backend callback tries to acquire
         * db->backend_lock which may be held by the worker thread. */
        pthread_mutex_unlock(&future->lock);
        db->backend->interrupt(db);
        pthread_mutex_lock(&future->lock);
        future->canceled &= ~CORM_ASYNC_INTERRUPT;
    }
    pthread_cond_broadcast(&future->cond);
    pthread_mutex_unlock(&future->lock);
    return CORM_OK;
}

int
corm_future_ready(corm_future_t* future)
{
    if (!future) {
        return 0;
    }
    pthread_mutex_lock(&future->lock);
    int r = future->completed;
    pthread_mutex_unlock(&future->lock);
    return r;
}

corm_future_status_t
corm_future_status(corm_future_t* future)
{
    if (!future) {
        return CORM_FUTURE_PENDING;
    }
    pthread_mutex_lock(&future->lock);
    corm_future_status_t s = future->status;
    pthread_mutex_unlock(&future->lock);
    return s;
}

corm_err_t
corm_future_get_error(corm_future_t* future)
{
    if (!future) {
        return CORM_ERR_NULL;
    }
    pthread_mutex_lock(&future->lock);
    corm_err_t e = future->err;
    pthread_mutex_unlock(&future->lock);
    return e;
}

corm_result_t*
corm_future_get_result(corm_future_t* future)
{
    if (!future) {
        return NULL;
    }
    pthread_mutex_lock(&future->lock);
    corm_result_t* r = future->result;
    if (r) {
        corm_result_retain(r);
    }
    pthread_mutex_unlock(&future->lock);
    return r;
}

int64_t
corm_future_get_affected_rows(corm_future_t* future)
{
    if (!future) {
        return 0;
    }
    pthread_mutex_lock(&future->lock);
    int64_t n = future->affected_rows;
    pthread_mutex_unlock(&future->lock);
    return n;
}

void
corm_future_free(corm_future_t* future)
{
    if (!future) {
        return;
    }
    corm__future_join_once(future);
    pthread_mutex_lock(&future->lock);
    corm_t* db = future->owner_db;
    if (db != NULL) {
        pthread_mutex_lock(&db->async_lock);
        corm__async_unlink_locked(db, future);
        pthread_mutex_unlock(&db->async_lock);
    }
    pthread_mutex_unlock(&future->lock);
    corm__future_unref(future);
}
