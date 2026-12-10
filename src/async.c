#include "internal/async.h"
#include <assert.h>
#include "internal/corm_internal.h"
#include "corm/query.h"
#include <string.h>
#include <stdlib.h>

#define CORM_ASYNC_MAX_INFLIGHT 64

/* ── strbuf clone ── */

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
    if (v->type == CORM_TEXT || v->type == CORM_STRING || v->type == CORM_JSON ||
        v->type == CORM_JSONB) {
        corm_free(v->v.s);
    } else if (v->type == CORM_BLOB) {
        corm_free(v->v.blob.data);
    }
}

static corm_err_t
clone_params(const corm_value_t* src, int count, corm_value_t** out, int* out_count)
{
    if (count <= 0) {
        *out = NULL;
        *out_count = 0;
        return CORM_OK;
    }
    corm_value_t* dst = (corm_value_t*)corm_malloc((size_t)count * sizeof(corm_value_t));
    if (!dst) {
        return CORM_ERR_NOMEM;
    }
    for (int i = 0; i < count; i++) {
        dst[i] = src[i];
        if (src[i].type == CORM_TEXT || src[i].type == CORM_STRING || src[i].type == CORM_JSON ||
            src[i].type == CORM_JSONB) {
            if (src[i].v.s) {
                dst[i].v.s = corm_strdup(src[i].v.s);
                if (!dst[i].v.s) {
                    for (int j = 0; j < i; j++) {
                        free_single_param(&dst[j]);
                    }
                    corm_free(dst);
                    return CORM_ERR_NOMEM;
                }
            }
        } else if (src[i].type == CORM_BLOB && src[i].v.blob.data) {
            dst[i].v.blob.data = (uint8_t*)corm_malloc(src[i].v.blob.len);
            if (!dst[i].v.blob.data) {
                for (int j = 0; j < i; j++) {
                    free_single_param(&dst[j]);
                }
                corm_free(dst);
                return CORM_ERR_NOMEM;
            }
            memcpy(dst[i].v.blob.data, src[i].v.blob.data, src[i].v.blob.len);
            dst[i].v.blob.len = src[i].v.blob.len;
        }
    }
    *out = dst;
    *out_count = count;
    return CORM_OK;
}

static void
free_params(corm_value_t* p, int n)
{
    if (!p) {
        return;
    }
    for (int i = 0; i < n; i++) {
        free_single_param(&p[i]);
    }
    corm_free(p);
}

/* ── Worker thread ── */

static void
async_release_slot(corm_t* db)
{
    pthread_mutex_lock(&db->backend_lock);
    db->async_inflight--;
    pthread_mutex_unlock(&db->backend_lock);
}

static void*
corm_future_worker(void* arg)
{
    corm_future_t*  f = (corm_future_t*)arg;
    corm_query_t*   q = f->query_copy;
    corm_backend_t* bt = q->db ? q->db->backend : NULL;
    corm_err_t      err = CORM_OK;
    corm_result_t*  res = NULL;
    int64_t         affected = 0;

    if (!bt) {
        err = CORM_ERR_NULL;
        goto done;
    }

    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    corm_backend_type_t bt_type = q->db ? q->db->backend->type : CORM_BACKEND_SQLITE;
    err = corm_build_sql(q, &sql, bt_type);
    if (err != CORM_OK) {
        corm_strbuf_free(&sql);
        goto done;
    }

    /* Sync params back to f in case corm_build_sql -> corm_expr_bind_params
     * reallocated q->params or appended expression literal bindings. */
    f->params_copy = q->params;
    f->param_count = q->param_count;

    switch (q->op) {
    case CORM_OP_SELECT:
        if (!bt->query) {
            err = CORM_ERR_UNSUPPORTED;
        } else {
            err = bt->query(q->db, corm_strbuf_cstr(&sql), q->params, q->param_count, &res);
        }
        break;
    case CORM_OP_INSERT:
        if (!bt->exec) {
            err = CORM_ERR_UNSUPPORTED;
        } else {
            err = bt->exec(q->db, corm_strbuf_cstr(&sql), q->params, q->param_count);
            affected = err == CORM_OK ? 1 : 0;
        }
        break;
    case CORM_OP_UPDATE:
    case CORM_OP_DELETE: {
        pthread_mutex_lock(&q->db->backend_lock);
        int got_affected = 0;
        if (bt->exec2 != NULL) {
            err = bt->exec2(
                q->db, corm_strbuf_cstr(&sql), q->params, q->param_count, NULL, &got_affected);
        } else if (bt->exec != NULL) {
            err = bt->exec(q->db, corm_strbuf_cstr(&sql), q->params, q->param_count);
            if (err == CORM_OK && q->db && bt->rows_affected) {
                got_affected = bt->rows_affected(q->db);
            }
        } else {
            err = CORM_ERR_UNSUPPORTED;
        }
        if (err == CORM_OK) {
            affected = (int64_t)got_affected;
        }
        pthread_mutex_unlock(&q->db->backend_lock);
        break;
    }
    }
    corm_strbuf_free(&sql);

    if (err == CORM_OK &&
        (q->op == CORM_OP_INSERT || q->op == CORM_OP_UPDATE || q->op == CORM_OP_DELETE) &&
        q->model && q->model->table_name) {
        corm_cache_on_table_write(q->db, q->model->table_name);
    }

done:
    if (q->db) {
        async_release_slot(q->db);
    }
    pthread_mutex_lock(&f->lock);
    f->err = err;
    f->result = res;
    f->affected_rows = affected;
    f->status = CORM_FUTURE_DONE;
    f->completed = 1;
    pthread_cond_broadcast(&f->cond);
    pthread_mutex_unlock(&f->lock);
    return NULL;
}

/* ── Public API ── */

corm_err_t
corm_query_async(const corm_query_t* query, corm_future_t** out_future)
{
    if (!query || !out_future) {
        return CORM_ERR_NULL;
    }
    if (!query->db) {
        return CORM_ERR_NULL;
    }

    /* Refuse overlap with an open transaction before cloning anything:
     * the worker would otherwise execute inside (or around) another
     * thread's tx. Callers get CORM_ERR_BUSY instead of silent mixing. */
    corm_t* db = query->db;
    pthread_mutex_lock(&db->backend_lock);
    if (db->closing || db->tx_depth > 0 || db->async_inflight >= CORM_ASYNC_MAX_INFLIGHT) {
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_ERR_BUSY;
    }
    db->async_inflight++;
    pthread_mutex_unlock(&db->backend_lock);

    corm_future_t* f = (corm_future_t*)corm_malloc(sizeof(corm_future_t));
    if (!f) {
        async_release_slot(db);
        return CORM_ERR_NOMEM;
    }
    memset(f, 0, sizeof(*f));
    f->status = CORM_FUTURE_PENDING;
    f->completed = 0;

    pthread_mutex_init(&f->lock, NULL);
    pthread_cond_init(&f->cond, NULL);

    /* Clone query — allocate a fresh corm_query_t on the heap */
    f->query_copy = (struct corm_query*)corm_malloc(sizeof(struct corm_query));
    if (!f->query_copy) {
        pthread_mutex_destroy(&f->lock);
        pthread_cond_destroy(&f->cond);
        corm_free(f);
        async_release_slot(db);
        return CORM_ERR_NOMEM;
    }
    memset(f->query_copy, 0, sizeof(*f->query_copy));
    f->query_copy->db = query->db;
    f->query_copy->model = query->model;
    f->query_copy->op = query->op;
    f->query_copy->limit = query->limit;
    f->query_copy->offset = query->offset;
    f->query_copy->unscoped = query->unscoped;
    f->query_copy->distinct = query->distinct;
    /* Deep-copy the expr tree; the worker owns the clone, so the caller may
     * mutate or free the original query immediately after submit. */
    f->query_copy->expr_where = corm_expr_clone(query->expr_where);
    if (query->expr_where && !f->query_copy->expr_where) {
        pthread_mutex_destroy(&f->lock);
        pthread_cond_destroy(&f->cond);
        corm_free(f->query_copy);
        corm_free(f);
        async_release_slot(db);
        return CORM_ERR_NOMEM;
    }
    /* Deep-copy params below; original query retains its own params so the
     * caller may mutate or free it immediately after submit. */
    f->query_copy->param_cap = 0;
    memcpy(f->query_copy->preload_rel, query->preload_rel, sizeof(f->query_copy->preload_rel));

    /* Clone strbufs */
    corm_strbuf_t* sbs[] = {
        &f->query_copy->select_cols,
        &f->query_copy->where,
        &f->query_copy->order,
        &f->query_copy->group,
        &f->query_copy->having,
        &f->query_copy->joins,
        &f->query_copy->set_clause,
        &f->query_copy->conflict_cols,
        &f->query_copy->conflict_action,
        &f->query_copy->returning,
    };
    const corm_strbuf_t* ssbs[] = {
        &query->select_cols,
        &query->where,
        &query->order,
        &query->group,
        &query->having,
        &query->joins,
        &query->set_clause,
        &query->conflict_cols,
        &query->conflict_action,
        &query->returning,
    };
    for (int i = 0; i < 10; i++) {
        strbuf_clone(sbs[i], ssbs[i]);
        if (!sbs[i]->buf && ssbs[i]->len > 0) {
            strbuf_free_all(sbs, i);
            corm_expr_free(f->query_copy->expr_where);
            pthread_mutex_destroy(&f->lock);
            pthread_cond_destroy(&f->cond);
            corm_free(f->query_copy);
            corm_free(f);
            async_release_slot(db);
            return CORM_ERR_NOMEM;
        }
    }

    /* Clone params */
    corm_err_t err =
        clone_params(query->params, query->param_count, &f->params_copy, &f->param_count);
    if (err != CORM_OK) {
        strbuf_free_all(sbs, 10);
        corm_expr_free(f->query_copy->expr_where);
        pthread_mutex_destroy(&f->lock);
        pthread_cond_destroy(&f->cond);
        corm_free(f->query_copy);
        corm_free(f);
        async_release_slot(db);
        return err;
    }
    f->query_copy->params = f->params_copy;
    f->query_copy->param_count = f->param_count;
    f->query_copy->param_cap = f->param_count;

    if (pthread_create(&f->tid, NULL, corm_future_worker, f) != 0) {
        free_params(f->params_copy, f->param_count);
        strbuf_free_all(sbs, 10);
        corm_expr_free(f->query_copy->expr_where);
        pthread_mutex_destroy(&f->lock);
        pthread_cond_destroy(&f->cond);
        corm_free(f->query_copy);
        corm_free(f);
        async_release_slot(db);
        return CORM_ERR_GENERIC;
    }

    *out_future = f;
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

const corm_result_t*
corm_future_get_result(corm_future_t* future)
{
    if (!future) {
        return NULL;
    }
    pthread_mutex_lock(&future->lock);
    const corm_result_t* r = future->result;
    if (r) {
        corm_result_retain((corm_result_t*)r);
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
    corm_future_wait(future);
    pthread_join(future->tid, NULL);
    if (future->result) {
        corm_result_release(future->result);
        future->result = NULL;
    }
    free_params(future->params_copy, future->param_count);
    corm_strbuf_t* sbs[] = {
        &future->query_copy->select_cols,
        &future->query_copy->where,
        &future->query_copy->order,
        &future->query_copy->group,
        &future->query_copy->having,
        &future->query_copy->joins,
        &future->query_copy->set_clause,
        &future->query_copy->conflict_cols,
        &future->query_copy->conflict_action,
        &future->query_copy->returning,
    };
    strbuf_free_all(sbs, 10);
    corm_expr_free(future->query_copy->expr_where);
    pthread_mutex_destroy(&future->lock);
    pthread_cond_destroy(&future->cond);
    corm_free(future->query_copy);
    corm_free(future);
}
