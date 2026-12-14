/**
 * @file query_exec.c
 * @brief Query execution, structured-backend dispatch, cache integration, and aggregations.
 */
#include "internal/corm_internal.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>

struct corm_find_op_ctx {
    const corm_query_t* q;
    corm_result_t**     out;
};

struct corm_insert_op_ctx {
    const corm_model_t* model;
    const void*         record;
    int64_t*            out_id;
};

struct corm_affected_op_ctx {
    const corm_query_t* q;
    int*                out_affected;
    bool                is_delete;
};

struct corm_agg_op_ctx {
    const corm_query_t* q;
    corm_agg_op_t       op;
    const char*         field;
    corm_value_t*       out_val;
};

/* ── Execution ── */

static corm_err_t
op_find_query_cb(corm_t* db, void* ctx)
{
    struct corm_find_op_ctx* c = (struct corm_find_op_ctx*)ctx;
    return db->backend->find_query(db, c->q, c->out);
}

static corm_err_t
op_insert_record_cb(corm_t* db, void* ctx)
{
    struct corm_insert_op_ctx* c = (struct corm_insert_op_ctx*)ctx;
    return db->backend->insert_record(db, c->model, c->record, c->out_id);
}

static corm_err_t
op_affected_query_cb(corm_t* db, void* ctx)
{
    struct corm_affected_op_ctx* c = (struct corm_affected_op_ctx*)ctx;
    if (c->is_delete) {
        return db->backend->delete_query(db, c->q, c->out_affected);
    }
    return db->backend->update_query(db, c->q, c->out_affected);
}

static corm_err_t
op_agg_query_cb(corm_t* db, void* ctx)
{
    struct corm_agg_op_ctx* c = (struct corm_agg_op_ctx*)ctx;
    return db->backend->aggregate_query(db, c->q, c->op, c->field, c->out_val);
}

static corm_err_t
exec_aggregate_recorded(corm_query_t* q, corm_agg_op_t op, const char* field, corm_value_t* out_val)
{
    if (q->build_err != CORM_OK) {
        corm_record_op_result(q->db, q->build_err, NULL, 0);
        return q->build_err;
    }
    if (field && !corm_is_valid_identifier(field)) {
        corm_record_op_result(q->db, CORM_ERR_TYPE, NULL, 0);
        return CORM_ERR_TYPE;
    }
    struct corm_agg_op_ctx ctx = {q, op, field, out_val};
    return corm_exec_op_recorded(q->db, op_agg_query_cb, &ctx);
}

/* ── Cache eligibility (query-private scan, lock-free) ── */

/* The query-private side of the cache-eligibility predicate: joins, CTEs and
 * subqueries make result caching unsafe. Every input here belongs to `q`
 * (owned by the calling thread), so this scan must run OUTSIDE
 * backend_lock — the shared fields (tx_depth, tx_seq) are read separately
 * under the lock. Keeping the O(text) scans off the global lock prevents
 * read-heavy workloads from serializing concurrent queries. */
static bool
query_is_cache_eligible(const corm_query_t* q)
{
    /* NOTE: db->cache is deliberately NOT read here — it is shared state
     * written by corm_attach_cache/corm_detach_cache under backend_lock, so
     * reading it outside the lock races TSan (see corm_find below). Every
     * field checked here belongs to `q` and is owned by the calling thread. */
    if (!q->model || q->no_cache || q->lock_mode != CORM_LOCK_NONE || q->preload_count > 0) {
        return false;
    }
    bool has_join_or_subq =
        (q->joins.len > 0 || q->cte_count > 0 ||
         (q->expr_where && corm_expr_has_subquery(q->expr_where)) ||
         (q->where.len > 0 && corm_contains_subquery_ci(corm_strbuf_cstr(&q->where))) ||
         (q->having.len > 0 && corm_contains_subquery_ci(corm_strbuf_cstr(&q->having))) ||
         (q->select_cols.len > 0 && corm_contains_subquery_ci(corm_strbuf_cstr(&q->select_cols))));
    return !has_join_or_subq;
}

static corm_err_t
query_exec(corm_query_t* q, corm_strbuf_t* sql)
{
    corm_backend_type_t bt = q->db ? q->db->backend->type : CORM_BACKEND_SQLITE;
    corm_err_t          err = corm_build_sql(q, sql, bt);
    if (err) {
        /* Attach last successfully built SQL as error context for debugging,
         * so developers can see the previous working query when a build fails. */
        corm_record_op_result(q->db, err, corm_strbuf_cstr(&q->last_build_sql), 0);
        return err;
    }
    /* Save the built SQL for execution error context */
    corm_strbuf_clear(&q->last_exec_sql);
    corm_strbuf_append(&q->last_exec_sql, corm_strbuf_cstr(sql));
    return CORM_OK;
}

corm_err_t
corm_find(corm_query_t* q, corm_result_t** out)
{
    if (!q || !q->db || !q->db->backend || !out) {
        return CORM_ERR_NULL;
    }
    if (q->build_err != CORM_OK) {
        corm_record_op_result(q->db, q->build_err, NULL, 0);
        return q->build_err;
    }
    q->op = CORM_OP_SELECT;
    /* Scan query-private text outside backend_lock: the eligibility predicate
     * reads only fields owned by `q`, so the global lock must not cover it.
     * The shared pointers (db->cache, tx_depth) are read under the lock below,
     * matching every writer that mutates them under backend_lock. */
    bool cache_eligible = query_is_cache_eligible(q);
    pthread_mutex_lock(&q->db->backend_lock);
    bool     use_cache = cache_eligible && q->db->cache != NULL && q->db->tx_depth == 0;
    uint64_t start_tx_seq = q->db->tx_seq;
    pthread_mutex_unlock(&q->db->backend_lock);
    char ver_snapshot[32] = "";
    if (use_cache) {
        corm_err_t cerr = corm_cache_query_get(q->db, q, out, ver_snapshot, sizeof(ver_snapshot));
        if (cerr == CORM_OK) {
            corm_record_op_begin(q->db);
            return CORM_OK;
        }
        if (cerr != CORM_ERR_NOTFOUND) {
            corm_record_op_result(q->db, cerr, NULL, 0);
            return cerr;
        }
    }

    corm_err_t err;
    if (q->db->backend->find_query != NULL) {
        struct corm_find_op_ctx ctx = {q, out};
        err = corm_exec_op_recorded(q->db, op_find_query_cb, &ctx);
    } else {
        corm_strbuf_t sql;
        corm_strbuf_init(&sql);
        err = query_exec(q, &sql);
        if (err) {
            corm_strbuf_free(&sql);
            corm_record_op_result(q->db, err, NULL, 0);
            return err;
        }

        /* Merge CTE params ahead of query params when CTEs are present */
        corm_value_t* all_params = q->params;
        int           all_count = q->param_count;
        corm_value_t* merged = NULL;
        if (q->cte_count > 0) {
            int cte_total = 0;
            for (int i = 0; i < q->cte_count; i++) {
                cte_total += q->ctes[i].param_count;
            }
            merged = (corm_value_t*)corm_ctx_alloc(
                q->db, (size_t)(cte_total + q->param_count) * sizeof(corm_value_t));
            if (!merged) {
                corm_strbuf_free(&sql);
                corm_record_op_result(q->db, CORM_ERR_NOMEM, NULL, 0);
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
            all_params = merged;
            all_count = pos;
        }

        err = corm_query_sql_recorded(q->db, corm_strbuf_cstr(&sql), all_params, all_count, out);
        corm_ctx_free(q->db, merged);
        corm_strbuf_free(&sql);
    }
    if (err != CORM_OK) {
        return err;
    }

    if (use_cache && *out && ver_snapshot[0]) {
        pthread_mutex_lock(&q->db->backend_lock);
        bool safe_to_cache = (q->db->tx_depth == 0 && q->db->tx_seq == start_tx_seq);
        pthread_mutex_unlock(&q->db->backend_lock);
        if (safe_to_cache) {
            corm_cache_query_put(q->db, q, *out, ver_snapshot);
        }
    }

    /* ── Preload relations (batch IN-clause — avoids N+1) ── */
    if (err == CORM_OK && *out && q->preload_count > 0 && q->model && q->model->relations &&
        q->model->relation_count > 0 && q->db->backend->query != NULL) {
        corm_err_t perr = corm_preload_execute_relation(q, *out);
        if (perr != CORM_OK) {
            corm_result_release(*out);
            *out = NULL;
            corm_record_op_result(q->db, perr, NULL, 0);
            return perr;
        }
    }

    return CORM_OK;
}

corm_err_t
corm_first(corm_query_t* q, void* record)
{
    if (!q || !q->model || !record) {
        return CORM_ERR_NULL;
    }
    corm_query_limit(q, 1);
    corm_result_t* res = NULL;
    corm_err_t     err = corm_find(q, &res);
    if (err != CORM_OK) {
        corm_result_release(res);
        return err;
    }
    if (!res || res->row_count == 0 || !res->rows || !res->rows[0] || !res->column_names) {
        corm_result_release(res);
        return CORM_ERR_NOTFOUND;
    }

    memset(record, 0, q->model->struct_size);
    for (int i = 0; i < res->column_count; i++) {
        if (!res->column_names[i]) {
            continue;
        }
        corm_field_t* field = corm_find_field(q->model, res->column_names[i]);
        if (field) {
            corm_field_set_value(record, field, &res->rows[0][i]);
        }
    }

    if (q && q->model && q->model->after_find) {
        q->model->after_find(q->db, record);
    }

    corm_result_release(res);
    return CORM_OK;
}

corm_err_t
corm_create(corm_query_t* q, void* record, int64_t* insert_id)
{
    if (!q || !q->db || !q->db->backend || !q->model || !record) {
        return CORM_ERR_NULL;
    }
    if (q->build_err != CORM_OK) {
        corm_record_op_result(q->db, q->build_err, NULL, 0);
        return q->build_err;
    }

    /* Initialize CORM_FLAG_VERSION field to 1 when unset (0) */
    for (int i = 0; i < q->model->field_count; i++) {
        corm_field_t* f = &q->model->fields[i];
        if (f->flags & CORM_FLAG_VERSION) {
            corm_value_t cur = corm_field_get_value(record, f);
            if (cur.v.i == 0) {
                corm_value_t init_v = {.type = f->type, .v.i = 1};
                corm_field_set_value(record, f, &init_v);
            }
            break;
        }
    }

    if (q->model->before_create) {
        corm_err_t hook_err = q->model->before_create(q->db, record);
        if (hook_err != CORM_OK) {
            corm_record_op_result(q->db, hook_err, NULL, 0);
            return hook_err;
        }
    }

    corm_err_t err;
    int64_t    got_id = 0;
    if (q->db->backend->insert_record != NULL) {
        struct corm_insert_op_ctx ctx = {q->model, record, &got_id};
        err = corm_exec_op_recorded(q->db, op_insert_record_cb, &ctx);
    } else {
        corm_strbuf_t sql;
        corm_strbuf_init(&sql);
        q->op = CORM_OP_INSERT;

        int pre_params = q->param_count;
        for (int i = 0; i < q->model->field_count; i++) {
            corm_field_t* f = &q->model->fields[i];
            if (f->flags & CORM_FLAG_AUTOINC) {
                continue;
            }
            corm_value_t val = corm_field_get_value(record, f);
            corm_query_bind(q, val);
            if (q->build_err != CORM_OK) {
                corm_strbuf_free(&sql);
                corm_record_op_result(q->db, q->build_err, NULL, 0);
                return q->build_err;
            }
        }
        /* Pre-bound upsert (ON CONFLICT DO UPDATE SET ?) params follow INSERT VALUES */
        int added_params = q->param_count - pre_params;
        if (pre_params > 0 && added_params > 0) {
            corm_value_t* saved =
                (corm_value_t*)corm_malloc((size_t)pre_params * sizeof(corm_value_t));
            if (!saved) {
                corm_strbuf_free(&sql);
                corm_record_op_result(q->db, CORM_ERR_NOMEM, NULL, 0);
                return CORM_ERR_NOMEM;
            }
            memcpy(saved, q->params, (size_t)pre_params * sizeof(corm_value_t));
            memmove(q->params, q->params + pre_params, (size_t)added_params * sizeof(corm_value_t));
            memcpy(q->params + added_params, saved, (size_t)pre_params * sizeof(corm_value_t));
            corm_free(saved);
        }

        err = query_exec(q, &sql);
        if (err) {
            corm_strbuf_free(&sql);
            corm_record_op_result(q->db, err, NULL, 0);
            return err;
        }

        err = corm_exec_write_recorded(
            q->db, corm_strbuf_cstr(&sql), q->params, q->param_count, &got_id, NULL);
        corm_strbuf_free(&sql);
    }

    if (err == CORM_OK) {
        int64_t id = got_id;
        if (insert_id) {
            *insert_id = id;
        }

        if (id > 0) {
            for (int i = 0; i < q->model->field_count; i++) {
                if (q->model->fields[i].flags & CORM_FLAG_AUTOINC) {
                    corm_value_t v = {.type = CORM_INT64, .is_null = false, .v.i = id};
                    corm_field_set_value(record, &q->model->fields[i], &v);
                    break;
                }
            }
        }

        if (q->model->after_create) {
            q->model->after_create(q->db, record);
        }
        corm_err_t inv_err = corm_cache_on_table_write(q->db, corm_query_effective_table(q));
        if (inv_err != CORM_OK) {
            corm_record_op_result(q->db, inv_err, NULL, 0);
            return inv_err;
        }
    }

    return err;
}

corm_err_t
corm_update_internal(corm_query_t* q, int* affected, void* record)
{
    if (!q || !q->db || !q->db->backend) {
        return CORM_ERR_NULL;
    }
    if (q->build_err != CORM_OK) {
        corm_record_op_result(q->db, q->build_err, NULL, 0);
        return q->build_err;
    }
    if (q->model && q->model->before_update) {
        corm_err_t hook_err = q->model->before_update(q->db, record);
        if (hook_err != CORM_OK) {
            corm_record_op_result(q->db, hook_err, NULL, 0);
            return hook_err;
        }
    }

    corm_err_t err;
    int        got_affected = 0;
    q->op = CORM_OP_UPDATE;
    if (q->db->backend->update_query != NULL) {
        struct corm_affected_op_ctx ctx = {q, &got_affected, false};
        err = corm_exec_op_recorded(q->db, op_affected_query_cb, &ctx);
    } else {
        corm_strbuf_t sql;
        corm_strbuf_init(&sql);
        err = query_exec(q, &sql);
        if (err) {
            corm_strbuf_free(&sql);
            corm_record_op_result(q->db, err, NULL, 0);
            return err;
        }

        err = corm_exec_write_recorded(
            q->db, corm_strbuf_cstr(&sql), q->params, q->param_count, NULL, &got_affected);
        corm_strbuf_free(&sql);
    }

    if (err == CORM_OK) {
        if (affected) {
            *affected = got_affected;
        }
        if (q && q->model && q->model->after_update) {
            q->model->after_update(q->db, record);
        }
        if (q && q->model) {
            corm_err_t inv_err = corm_cache_on_table_write(q->db, corm_query_effective_table(q));
            if (inv_err != CORM_OK) {
                corm_record_op_result(q->db, inv_err, NULL, 0);
                return inv_err;
            }
        }
    }

    return err;
}

corm_err_t
corm_update(corm_query_t* q, int* affected)
{
    return corm_update_internal(q, affected, NULL);
}

/* Apply soft-delete: convert DELETE to UPDATE setting the soft-delete field.
 * Sets *applied to true if a soft-delete field was found and the UPDATE was
 * executed. Returns CORM_OK on success, or error code on failure.
 * On success with *applied == true, *out_affected holds rows affected. */
static corm_err_t
apply_soft_delete(corm_query_t* q, void* record, bool* applied, int* out_affected)
{
    *applied = false;
    for (int i = 0; i < q->model->field_count; i++) {
        if (!(q->model->fields[i].flags & CORM_FLAG_SOFT_DELETE)) {
            continue;
        }
        *applied = true;
        if (q->model->before_delete) {
            corm_err_t hook_err = q->model->before_delete(q->db, record);
            if (hook_err != CORM_OK) {
                corm_record_op_result(q->db, hook_err, NULL, 0);
                return hook_err;
            }
        }

        corm_value_t sd_val;
        if (q->model->fields[i].type == CORM_DATETIME) {
            sd_val =
                (corm_value_t){.type = CORM_DATETIME, .is_null = false, .v.i = (int64_t)time(NULL)};
        } else if (q->model->fields[i].type == CORM_INT || q->model->fields[i].type == CORM_INT64) {
            sd_val = (corm_value_t){.type = q->model->fields[i].type, .is_null = false, .v.i = 1};
        } else {
            sd_val = (corm_value_t){.type = CORM_STRING, .is_null = false, .v.s = "deleted"};
        }

        int prev_params = q->param_count;
        corm_query_set(q, q->model->fields[i].name, sd_val);
        /* SET placeholders precede WHERE placeholders in UPDATE SQL */
        if (prev_params > 0 && q->param_count == prev_params + 1) {
            corm_value_t set_param = q->params[q->param_count - 1];
            memmove(&q->params[1], &q->params[0], (size_t)prev_params * sizeof(corm_value_t));
            q->params[0] = set_param;
        }

        int got_affected = 0;
        q->op = CORM_OP_UPDATE;
        if (q->db->backend->update_query != NULL) {
            struct corm_affected_op_ctx ctx = {q, &got_affected, false};
            corm_err_t err = corm_exec_op_recorded(q->db, op_affected_query_cb, &ctx);
            if (err != CORM_OK) {
                return err;
            }
        } else {
            corm_strbuf_t sql;
            corm_strbuf_init(&sql);
            corm_err_t err = query_exec(q, &sql);
            if (err) {
                corm_strbuf_free(&sql);
                corm_record_op_result(q->db, err, NULL, 0);
                return err;
            }

            err = corm_exec_write_recorded(
                q->db, corm_strbuf_cstr(&sql), q->params, q->param_count, NULL, &got_affected);
            corm_strbuf_free(&sql);
            if (err != CORM_OK) {
                return err;
            }
        }

        if (out_affected) {
            *out_affected = got_affected;
        }
        if (q->model->after_delete) {
            q->model->after_delete(q->db, record);
        }
        corm_err_t inv_err = corm_cache_on_table_write(q->db, corm_query_effective_table(q));
        if (inv_err != CORM_OK) {
            corm_record_op_result(q->db, inv_err, NULL, 0);
            return inv_err;
        }
        return CORM_OK;
    }
    return CORM_OK;
}

/* Finalize a write operation: record affected count, run after_delete hook,
 * and invalidate cache. Returns CORM_OK on success. */
static corm_err_t
finalize_write_op(corm_query_t* q, void* record, int got_affected, int* out_affected)
{
    if (out_affected) {
        *out_affected = got_affected;
    }
    if (q && q->model && q->model->after_delete) {
        q->model->after_delete(q->db, record);
    }
    if (q && q->model) {
        corm_err_t inv_err = corm_cache_on_table_write(q->db, corm_query_effective_table(q));
        if (inv_err != CORM_OK) {
            corm_record_op_result(q->db, inv_err, NULL, 0);
            return inv_err;
        }
    }
    return CORM_OK;
}

corm_err_t
corm_delete_internal(corm_query_t* q, int* affected, void* record)
{
    if (!q || !q->db || !q->db->backend) {
        return CORM_ERR_NULL;
    }
    if (q->build_err != CORM_OK) {
        corm_record_op_result(q->db, q->build_err, NULL, 0);
        return q->build_err;
    }

    if (q->model && !q->unscoped) {
        bool       applied = false;
        corm_err_t sd_err = apply_soft_delete(q, record, &applied, affected);
        if (sd_err != CORM_OK) {
            return sd_err;
        }
        if (applied) {
            return CORM_OK;
        }
    }

    if (q && q->model && q->model->before_delete) {
        corm_err_t hook_err = q->model->before_delete(q->db, record);
        if (hook_err != CORM_OK) {
            corm_record_op_result(q->db, hook_err, NULL, 0);
            return hook_err;
        }
    }

    corm_err_t err;
    int        got_affected = 0;
    q->op = CORM_OP_DELETE;
    if (q->db->backend->delete_query != NULL) {
        struct corm_affected_op_ctx ctx = {q, &got_affected, true};
        err = corm_exec_op_recorded(q->db, op_affected_query_cb, &ctx);
    } else {
        corm_strbuf_t sql;
        corm_strbuf_init(&sql);
        err = query_exec(q, &sql);
        if (err) {
            corm_strbuf_free(&sql);
            corm_record_op_result(q->db, err, NULL, 0);
            return err;
        }

        err = corm_exec_write_recorded(
            q->db, corm_strbuf_cstr(&sql), q->params, q->param_count, NULL, &got_affected);
        corm_strbuf_free(&sql);
    }

    if (err != CORM_OK) {
        return err;
    }

    return finalize_write_op(q, record, got_affected, affected);
}

corm_err_t
corm_delete(corm_query_t* q, int* affected)
{
    return corm_delete_internal(q, affected, NULL);
}

corm_err_t
corm_find_all(corm_t* db, corm_model_t* model, const char* where, void* records, int* count)
{
    if (!db || !model || (!records && !count)) {
        return CORM_ERR_NULL;
    }
    if (records && (!count || *count <= 0)) {
        return CORM_ERR_BOUNDS;
    }

    corm_query_t* q = corm_query_new(db, model);
    if (!q) {
        return CORM_ERR_NOMEM;
    }
    if (where) {
        corm_query_where(q, where);
    }
    if (records && count && *count > 0) {
        corm_query_limit(q, *count);
    }

    corm_result_t* res = NULL;
    corm_err_t     err = corm_find(q, &res);
    if (err) {
        corm_query_free(q);
        return err;
    }

    int max_capacity = (records && count) ? *count : -1;
    int total_rows = res ? res->row_count : 0;
    int copy_count = total_rows;
    if (max_capacity > 0 && copy_count > max_capacity) {
        copy_count = max_capacity;
    }

    if (res && count) {
        *count = copy_count;
    }

    /* Copy rows into records array */
    if (res && records && res->rows && res->column_names && model->fields) {
        uint8_t* ptr = (uint8_t*)records;
        for (int r = 0; r < copy_count; r++) {
            if (!res->rows[r]) {
                ptr += model->struct_size;
                continue;
            }
            memset(ptr, 0, model->struct_size);
            for (int i = 0; i < model->field_count; i++) {
                corm_field_t* f = &model->fields[i];
                for (int j = 0; j < res->column_count; j++) {
                    if (res->column_names[j] && f->name &&
                        strcmp(res->column_names[j], f->name) == 0) {
                        corm_field_set_value(ptr, f, &res->rows[r][j]);
                        break;
                    }
                }
            }
            if (model->after_find) {
                model->after_find(db, ptr);
            }
            ptr += model->struct_size;
        }
    }

    corm_result_release(res);
    corm_query_free(q);
    return CORM_OK;
}

corm_err_t
corm_create_one(corm_t* db, corm_model_t* model, void* record, int64_t* insert_id)
{
    if (!db || !model || !record) {
        return CORM_ERR_NULL;
    }
    corm_query_t* q = corm_query_new(db, model);
    if (!q) {
        return CORM_ERR_NOMEM;
    }
    corm_err_t err = corm_create(q, record, insert_id);
    corm_query_free(q);
    return err;
}

corm_err_t
corm_find_one(corm_t* db, corm_model_t* model, const char* where, void* record)
{
    if (!db || !model || !record) {
        return CORM_ERR_NULL;
    }
    corm_query_t* q = corm_query_new(db, model);
    if (!q) {
        return CORM_ERR_NOMEM;
    }
    if (where) {
        corm_query_where(q, where);
    }
    corm_err_t err = corm_first(q, record);
    corm_query_free(q);
    return err;
}

corm_err_t
corm_count(corm_t* db, corm_model_t* model, const char* where, int* count)
{
    if (count) {
        *count = 0;
    }
    if (!db || !model || !count) {
        return CORM_ERR_NULL;
    }
    corm_query_t* q = corm_query_new(db, model);
    if (!q) {
        return CORM_ERR_NOMEM;
    }
    if (where) {
        corm_query_where(q, where);
    }
    if (db && db->backend && db->backend->aggregate_query != NULL) {
        int64_t    c64 = 0;
        corm_err_t err = corm_query_count(q, &c64);
        if (err == CORM_OK) {
            if (c64 < 0 || c64 > INT_MAX) {
                err = CORM_ERR_BOUNDS;
                corm_record_op_result(db, err, NULL, 0);
            } else if (count) {
                *count = (int)c64;
            }
        }
        corm_query_free(q);
        return err;
    }
    corm_query_select(q, "COUNT(*)");
    corm_result_t* res = NULL;
    corm_err_t     err = corm_find(q, &res);
    if (err) {
        corm_result_release(res);
        corm_query_free(q);
        return err;
    }
    if (res && res->row_count > 0 && res->column_count > 0 && count) {
        int64_t c64 = corm_result_int(res, 0, 0);
        if (c64 < 0 || c64 > INT_MAX) {
            corm_result_release(res);
            corm_query_free(q);
            corm_record_op_result(db, CORM_ERR_BOUNDS, NULL, 0);
            return CORM_ERR_BOUNDS;
        }
        *count = (int)c64;
    }
    corm_result_release(res);
    corm_query_free(q);
    return CORM_OK;
}

/* ── Aggregate queries ── */

static int64_t
corm_value_as_i64(const corm_value_t* v)
{
    if (!v || v->is_null) {
        return 0;
    }
    if (v->type == CORM_DOUBLE || v->type == CORM_FLOAT) {
        return corm_safe_double_to_i64(v->v.f);
    }
    return v->v.i;
}

static double
corm_value_as_double(const corm_value_t* v)
{
    if (!v || v->is_null) {
        return 0.0;
    }
    if (v->type == CORM_INT || v->type == CORM_INT64 || v->type == CORM_DATETIME) {
        return (double)v->v.i;
    }
    return v->v.f;
}

corm_err_t
corm_query_count(corm_query_t* q, int64_t* out_count)
{
    if (!q || !out_count) {
        return CORM_ERR_NULL;
    }
    if (q->build_err != CORM_OK) {
        corm_record_op_result(q->db, q->build_err, NULL, 0);
        return q->build_err;
    }
    if (q->db && q->db->backend && q->db->backend->aggregate_query != NULL) {
        corm_value_t val = {0};
        corm_err_t   err = exec_aggregate_recorded(q, CORM_AGG_COUNT, NULL, &val);
        if (err != CORM_OK) {
            return err;
        }
        *out_count = corm_value_as_i64(&val);
        return CORM_OK;
    }
    corm_query_select(q, "COUNT(*)");
    corm_result_t* res = NULL;
    corm_err_t     err = corm_find(q, &res);
    if (err != CORM_OK) {
        return err;
    }
    if (!res || res->row_count == 0) {
        corm_result_release(res);
        corm_record_op_result(q->db, CORM_ERR_NOTFOUND, NULL, 0);
        return CORM_ERR_NOTFOUND;
    }
    *out_count = corm_result_int(res, 0, 0);
    corm_result_release(res);
    return CORM_OK;
}

static corm_err_t
corm_query_aggregate(corm_query_t* q, const char* func, const char* field, corm_result_t** out_res)
{
    if (!q || !func || !field || !out_res) {
        return CORM_ERR_NULL;
    }
    if (!corm_is_valid_identifier(field)) {
        corm_record_op_result(q->db, CORM_ERR_TYPE, NULL, 0);
        return CORM_ERR_TYPE;
    }
    char sel[128];
    int  n = snprintf(sel, sizeof(sel), "%s(%s)", func, field);
    if (n < 0 || (size_t)n >= sizeof(sel)) {
        corm_record_op_result(q->db, CORM_ERR_BOUNDS, NULL, 0);
        return CORM_ERR_BOUNDS;
    }
    corm_query_select(q, sel);
    return corm_find(q, out_res);
}

corm_err_t
corm_query_sum(corm_query_t* q, const char* field, double* out)
{
    if (!q || !field || !out) {
        return CORM_ERR_NULL;
    }
    if (q->db && q->db->backend && q->db->backend->aggregate_query != NULL) {
        corm_value_t val = {0};
        corm_err_t   err = exec_aggregate_recorded(q, CORM_AGG_SUM, field, &val);
        if (err != CORM_OK) {
            return err;
        }
        *out = corm_value_as_double(&val);
        return CORM_OK;
    }
    corm_result_t* res = NULL;
    corm_err_t     err = corm_query_aggregate(q, "SUM", field, &res);
    if (err != CORM_OK) {
        return err;
    }
    if (!res || res->row_count == 0 || corm_result_is_null(res, 0, 0)) {
        corm_result_release(res);
        *out = 0.0;
        return CORM_OK;
    }
    *out = corm_result_double(res, 0, 0);
    corm_result_release(res);
    return CORM_OK;
}

corm_err_t
corm_query_avg(corm_query_t* q, const char* field, double* out)
{
    if (!q || !field || !out) {
        return CORM_ERR_NULL;
    }
    if (q->db && q->db->backend && q->db->backend->aggregate_query != NULL) {
        corm_value_t val = {0};
        corm_err_t   err = exec_aggregate_recorded(q, CORM_AGG_AVG, field, &val);
        if (err != CORM_OK) {
            return err;
        }
        *out = corm_value_as_double(&val);
        return CORM_OK;
    }
    corm_result_t* res = NULL;
    corm_err_t     err = corm_query_aggregate(q, "AVG", field, &res);
    if (err != CORM_OK) {
        return err;
    }
    if (!res || res->row_count == 0 || corm_result_is_null(res, 0, 0)) {
        corm_result_release(res);
        *out = 0.0;
        return CORM_OK;
    }
    *out = corm_result_double(res, 0, 0);
    corm_result_release(res);
    return CORM_OK;
}

corm_err_t
corm_query_min(corm_query_t* q, const char* field, int64_t* out)
{
    if (!q || !field || !out) {
        return CORM_ERR_NULL;
    }
    if (q->db && q->db->backend && q->db->backend->aggregate_query != NULL) {
        corm_value_t val = {0};
        corm_err_t   err = exec_aggregate_recorded(q, CORM_AGG_MIN, field, &val);
        if (err != CORM_OK) {
            return err;
        }
        *out = corm_value_as_i64(&val);
        return CORM_OK;
    }
    corm_result_t* res = NULL;
    corm_err_t     err = corm_query_aggregate(q, "MIN", field, &res);
    if (err != CORM_OK) {
        return err;
    }
    if (!res || res->row_count == 0 || corm_result_is_null(res, 0, 0)) {
        corm_result_release(res);
        *out = 0;
        return CORM_OK;
    }
    *out = corm_result_int(res, 0, 0);
    corm_result_release(res);
    return CORM_OK;
}

corm_err_t
corm_query_max(corm_query_t* q, const char* field, int64_t* out)
{
    if (!q || !field || !out) {
        return CORM_ERR_NULL;
    }
    if (q->db && q->db->backend && q->db->backend->aggregate_query != NULL) {
        corm_value_t val = {0};
        corm_err_t   err = exec_aggregate_recorded(q, CORM_AGG_MAX, field, &val);
        if (err != CORM_OK) {
            return err;
        }
        *out = corm_value_as_i64(&val);
        return CORM_OK;
    }
    corm_result_t* res = NULL;
    corm_err_t     err = corm_query_aggregate(q, "MAX", field, &res);
    if (err != CORM_OK) {
        return err;
    }
    if (!res || res->row_count == 0 || corm_result_is_null(res, 0, 0)) {
        corm_result_release(res);
        *out = 0;
        return CORM_OK;
    }
    *out = corm_result_int(res, 0, 0);
    corm_result_release(res);
    return CORM_OK;
}

corm_err_t
corm_save(corm_t* db, corm_model_t* model, void* record)
{
    if (!db || !model || !record) {
        return CORM_ERR_NULL;
    }
    corm_field_t* pk = NULL;
    if (model->primary_key_count == 1) {
        pk = model->primary_keys[0];
    } else if (model->primary_key_count == 0 && model->primary_key) {
        pk = model->primary_key;
    }
    if (!pk) {
        return CORM_ERR_MISMATCH;
    }
    if (db->backend && db->backend->update_query != NULL) {
        return CORM_ERR_UNSUPPORTED;
    }

    corm_field_t* ver_field = NULL;
    for (int i = 0; i < model->field_count; i++) {
        if (model->fields[i].flags & CORM_FLAG_VERSION) {
            ver_field = &model->fields[i];
            break;
        }
    }

    corm_query_t* q = corm_query_new(db, model);
    if (!q) {
        return CORM_ERR_NOMEM;
    }

    int64_t old_ver = 0;
    for (int i = 0; i < model->field_count; i++) {
        corm_field_t* f = &model->fields[i];
        if (f == pk || (f->flags & CORM_FLAG_AUTOINC)) {
            continue;
        }
        if (f == ver_field) {
            corm_value_t cv = corm_field_get_value(record, f);
            old_ver = cv.v.i;
            corm_value_t nv = {.type = f->type, .v.i = old_ver + 1};
            corm_query_set(q, f->name, nv);
        } else {
            corm_query_set(q, f->name, corm_field_get_value(record, f));
        }
    }

    corm_strbuf_t where_buf;
    corm_strbuf_init(&where_buf);
    corm_err_t werr = corm_strbuf_appendf(&where_buf, "%s = ?", pk->name);
    if (werr == CORM_OK && ver_field) {
        werr = corm_strbuf_appendf(&where_buf, " AND %s = ?", ver_field->name);
    }
    if (werr != CORM_OK) {
        corm_strbuf_free(&where_buf);
        corm_query_free(q);
        return werr;
    }
    corm_query_where(q, corm_strbuf_cstr(&where_buf));
    corm_strbuf_free(&where_buf);

    corm_query_bind(q, corm_field_get_value(record, pk));
    if (ver_field) {
        corm_value_t ov = {.type = ver_field->type, .v.i = old_ver};
        corm_query_bind(q, ov);
    }

    int        affected = 0;
    corm_err_t err = corm_update_internal(q, &affected, record);
    corm_query_free(q);
    if (err != CORM_OK) {
        return err;
    }
    if (affected == 0) {
        return ver_field ? CORM_ERR_CONFLICT : CORM_ERR_NOTFOUND;
    }
    if (ver_field) {
        corm_value_t nv = {.type = ver_field->type, .v.i = old_ver + 1};
        corm_field_set_value(record, ver_field, &nv);
    }
    return CORM_OK;
}
