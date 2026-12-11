#include "internal/corm_internal.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define PRELOAD_IN_CHUNK 500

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

/** Compare two corm_value_t's for equality (by value, ignoring pointer).
 *  Used for PK deduplication and batch-result row matching in preload. */
static bool
corm_value_equal(const corm_value_t* a, const corm_value_t* b)
{
    if (a->is_null || b->is_null) {
        return a->is_null == b->is_null;
    }
    if (a->type != b->type) {
        return false;
    }
    switch (a->type) {
    case CORM_INT:
    case CORM_INT64:
    case CORM_DATETIME:
        return a->v.i == b->v.i;
    case CORM_FLOAT:
    case CORM_DOUBLE:
        return a->v.f == b->v.f;
    case CORM_STRING:
    case CORM_TEXT:
    case CORM_JSON:
    case CORM_JSONB:
        if (!a->v.s || !b->v.s) {
            return a->v.s == b->v.s;
        }
        return strcmp(a->v.s, b->v.s) == 0;
    case CORM_BLOB:
        if (a->v.blob.len != b->v.blob.len) {
            return false;
        }
        if (a->v.blob.len == 0) {
            return true;
        }
        if (!a->v.blob.data || !b->v.blob.data) {
            return a->v.blob.data == b->v.blob.data;
        }
        return memcmp(a->v.blob.data, b->v.blob.data, a->v.blob.len) == 0;
    case CORM_BOOL:
        return a->v.b == b->v.b;
    default:
        return false;
    }
}

/** Validate union payload compatibility before coercing a preload join key to
 *  target_type. Prevents interpreting integers as pointers (or pointers as ints)
 *  across SQLite dynamic typing or mismatched relation schemas. */
static bool
preload_coerce_key(const corm_value_t* src, corm_field_type_t target_type, corm_value_t* dst)
{
    if (!src || !dst || src->is_null) {
        return false;
    }
    memset(dst, 0, sizeof(*dst));
    dst->type = target_type;
    dst->is_null = false;

    bool src_int = (src->type == CORM_INT || src->type == CORM_INT64 || src->type == CORM_DATETIME);
    bool dst_int =
        (target_type == CORM_INT || target_type == CORM_INT64 || target_type == CORM_DATETIME);
    bool src_str = (src->type == CORM_STRING || src->type == CORM_TEXT || src->type == CORM_JSON ||
                    src->type == CORM_JSONB);
    bool dst_str = (target_type == CORM_STRING || target_type == CORM_TEXT ||
                    target_type == CORM_JSON || target_type == CORM_JSONB);
    bool src_flt = (src->type == CORM_FLOAT || src->type == CORM_DOUBLE);
    bool dst_flt = (target_type == CORM_FLOAT || target_type == CORM_DOUBLE);

    if (src_int && dst_int) {
        dst->v.i = src->v.i;
        return true;
    }
    if (src->type == CORM_BOOL && dst_int) {
        dst->v.i = src->v.b ? 1 : 0;
        return true;
    }
    if (src_int && target_type == CORM_BOOL) {
        dst->v.b = (src->v.i != 0);
        return true;
    }
    if (src->type == CORM_BOOL && target_type == CORM_BOOL) {
        dst->v.b = src->v.b;
        return true;
    }
    if (src_flt && dst_flt) {
        dst->v.f = src->v.f;
        return true;
    }
    if (src_str && dst_str) {
        dst->v.s = src->v.s;
        return true;
    }
    if (src->type == CORM_BLOB && target_type == CORM_BLOB) {
        dst->v.blob = src->v.blob;
        return true;
    }
    return false;
}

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

static bool
preload_copy_sub_rows(corm_result_t*        sub,
                      corm_result_t* const* chunks,
                      int                   num_chunks,
                      const int*            match_cols,
                      corm_field_type_t     target_type,
                      const corm_value_t*   src_coerced,
                      corm_err_t*           out_err)
{
    int dst = 0;
    for (int c = 0; c < num_chunks; c++) {
        const corm_result_t* batch = chunks[c];
        int                  mcol = match_cols[c];
        if (!batch || mcol < 0) {
            continue;
        }
        for (int b = 0; b < batch->row_count; b++) {
            if (batch->rows[b][mcol].is_null) {
                continue;
            }
            corm_value_t row_coerced;
            if (!preload_coerce_key(&batch->rows[b][mcol], target_type, &row_coerced)) {
                *out_err = CORM_ERR_TYPE;
                return false;
            }
            if (!corm_value_equal(&row_coerced, src_coerced)) {
                continue;
            }
            for (int j = 0; j < batch->column_count; j++) {
                sub->rows[dst][j] = batch->rows[b][j];
                if (!corm_param_deep_copy(&sub->rows[dst][j])) {
                    *out_err = CORM_ERR_NOMEM;
                    return false;
                }
            }
            dst++;
        }
    }
    return true;
}

static corm_err_t
preload_collect_keys(const corm_result_t* result,
                     int                  src_key_col,
                     corm_field_type_t    target_type,
                     corm_value_t**       out_vals,
                     int*                 out_count)
{
    corm_value_t* pk_vals = NULL;
    int           pk_count = 0;
    int           pk_cap = 0;

    for (int row = 0; row < result->row_count; row++) {
        corm_value_t* pk_val = &result->rows[row][src_key_col];
        if (pk_val->is_null) {
            continue;
        }
        corm_value_t coerced;
        if (!preload_coerce_key(pk_val, target_type, &coerced)) {
            goto fail_type;
        }
        bool found = false;
        for (int k = 0; k < pk_count; k++) {
            if (corm_value_equal(&pk_vals[k], &coerced)) {
                found = true;
                break;
            }
        }
        if (found) {
            continue;
        }
        if (pk_count >= pk_cap) {
            int           next_cap = pk_cap ? pk_cap * 2 : 32;
            corm_value_t* tmp =
                (corm_value_t*)corm_realloc(pk_vals, (size_t)next_cap * sizeof(corm_value_t));
            if (!tmp) {
                goto fail_nomem;
            }
            pk_vals = tmp;
            pk_cap = next_cap;
        }
        pk_vals[pk_count] = coerced;
        if (!corm_param_deep_copy(&pk_vals[pk_count])) {
            goto fail_nomem;
        }
        pk_count++;
    }

    *out_vals = pk_vals;
    *out_count = pk_count;
    return CORM_OK;

fail_type:
    for (int k = 0; k < pk_count; k++) {
        corm_param_free(&pk_vals[k]);
    }
    corm_free(pk_vals);
    return CORM_ERR_TYPE;

fail_nomem:
    for (int k = 0; k < pk_count; k++) {
        corm_param_free(&pk_vals[k]);
    }
    corm_free(pk_vals);
    return CORM_ERR_NOMEM;
}

static corm_err_t
preload_fetch_chunks(corm_query_t*          q,
                     const corm_relation_t* rel,
                     const corm_field_t*    target_match_field,
                     const corm_field_t*    target_sd,
                     corm_value_t*          pk_vals,
                     int                    pk_count,
                     int                    num_chunks,
                     corm_result_t**        chunks,
                     int*                   match_cols)
{
    corm_backend_type_t bt = q->db->backend->type;
    for (int c = 0; c < num_chunks; c++) {
        int offset = c * PRELOAD_IN_CHUNK;
        int cnt = pk_count - offset;
        if (cnt > PRELOAD_IN_CHUNK) {
            cnt = PRELOAD_IN_CHUNK;
        }
        corm_strbuf_t psql;
        corm_strbuf_init(&psql);
        corm_err_t sb_err = corm_strbuf_append(&psql, "SELECT * FROM ");
        if (sb_err == CORM_OK) {
            sb_err = corm_append_quoted_ident(&psql, bt, rel->target_table);
        }
        if (sb_err == CORM_OK) {
            sb_err = corm_strbuf_append(&psql, " WHERE ");
        }
        if (sb_err == CORM_OK) {
            sb_err = corm_append_quoted_ident(&psql, bt, target_match_field->name);
        }
        if (sb_err == CORM_OK) {
            sb_err = corm_strbuf_append(&psql, " IN (");
        }
        for (int k = 0; k < cnt && sb_err == CORM_OK; k++) {
            if (k > 0) {
                sb_err = corm_strbuf_append(&psql, ", ");
            }
            if (sb_err == CORM_OK) {
                char ph_buf[16];
                corm_dialect_placeholder_str(bt, k, ph_buf, sizeof(ph_buf));
                sb_err = corm_strbuf_append(&psql, ph_buf);
            }
        }
        if (sb_err == CORM_OK) {
            sb_err = corm_strbuf_append(&psql, ")");
        }
        if (sb_err == CORM_OK && target_sd) {
            sb_err = corm_strbuf_append(&psql, " AND ");
            if (sb_err == CORM_OK) {
                sb_err = corm_append_quoted_ident(&psql, bt, target_sd->name);
            }
            if (sb_err == CORM_OK) {
                sb_err = corm_strbuf_append(&psql, " IS NULL");
            }
        }
        if (sb_err != CORM_OK || !psql.buf) {
            corm_strbuf_free(&psql);
            return sb_err != CORM_OK ? sb_err : CORM_ERR_NOMEM;
        }
        corm_err_t berr = corm_query_sql_recorded(
            q->db, corm_strbuf_cstr(&psql), &pk_vals[offset], cnt, &chunks[c]);
        corm_strbuf_free(&psql);
        if (berr != CORM_OK) {
            return berr;
        }
        if (chunks[c]) {
            for (int j = 0; j < chunks[c]->column_count; j++) {
                if (strcmp(chunks[c]->column_names[j], target_match_field->name) == 0) {
                    match_cols[c] = j;
                    break;
                }
            }
            if (chunks[c]->column_count != chunks[0]->column_count) {
                return CORM_ERR_GENERIC;
            }
        }
    }
    return CORM_OK;
}

static corm_err_t
preload_count_matches(corm_result_t**     chunks,
                      int                 num_chunks,
                      const int*          match_cols,
                      corm_field_type_t   target_type,
                      const corm_value_t* src_coerced,
                      int*                out_count)
{
    int match_count = 0;
    for (int c = 0; c < num_chunks; c++) {
        const corm_result_t* batch = chunks[c];
        int                  mcol = match_cols[c];
        if (!batch || mcol < 0) {
            continue;
        }
        for (int b = 0; b < batch->row_count; b++) {
            if (batch->rows[b][mcol].is_null) {
                continue;
            }
            corm_value_t row_coerced;
            if (!preload_coerce_key(&batch->rows[b][mcol], target_type, &row_coerced)) {
                return CORM_ERR_TYPE;
            }
            if (corm_value_equal(&row_coerced, src_coerced)) {
                match_count++;
            }
        }
    }
    *out_count = match_count;
    return CORM_OK;
}

static corm_err_t
preload_distribute_rows(corm_result_t*    result,
                        int               src_key_col,
                        corm_field_type_t target_type,
                        corm_result_t**   chunks,
                        int               num_chunks,
                        const int*        match_cols)
{
    result->preloaded =
        (corm_result_t**)corm_calloc((size_t)result->row_count, sizeof(corm_result_t*));
    if (!result->preloaded) {
        return CORM_ERR_NOMEM;
    }

    for (int row = 0; row < result->row_count; row++) {
        corm_value_t* pk_val = &result->rows[row][src_key_col];
        if (pk_val->is_null) {
            continue;
        }
        corm_value_t src_coerced;
        if (!preload_coerce_key(pk_val, target_type, &src_coerced)) {
            return CORM_ERR_TYPE;
        }

        int        match_count = 0;
        corm_err_t cerr = preload_count_matches(
            chunks, num_chunks, match_cols, target_type, &src_coerced, &match_count);
        if (cerr != CORM_OK) {
            return cerr;
        }
        if (match_count == 0) {
            continue;
        }

        corm_result_t* sub = corm_result_new(chunks[0]->column_count, match_count);
        if (!sub) {
            return CORM_ERR_NOMEM;
        }
        for (int j = 0; j < chunks[0]->column_count; j++) {
            const char* cname = chunks[0]->column_names[j] ? chunks[0]->column_names[j] : "";
            sub->column_names[j] = corm_strdup(cname);
            if (!sub->column_names[j]) {
                corm_result_release(sub);
                return CORM_ERR_NOMEM;
            }
            sub->column_types[j] = chunks[0]->column_types[j];
        }

        corm_err_t copy_err = CORM_OK;
        if (!preload_copy_sub_rows(
                sub, chunks, num_chunks, match_cols, target_type, &src_coerced, &copy_err)) {
            corm_result_release(sub);
            return copy_err;
        }
        result->preloaded[row] = sub;
    }
    return CORM_OK;
}

static corm_err_t
preload_execute_relation(corm_query_t* q, corm_result_t* result)
{
    corm_relation_t* rel = NULL;
    for (int rel_idx = 0; rel_idx < q->model->relation_count; rel_idx++) {
        if (strcmp(q->model->relations[rel_idx].name, q->preload_rel) == 0) {
            rel = &q->model->relations[rel_idx];
            break;
        }
    }
    if (!rel || (rel->type != CORM_REL_HAS_ONE && rel->type != CORM_REL_HAS_MANY &&
                 rel->type != CORM_REL_BELONGS_TO)) {
        return CORM_OK;
    }

    corm_model_t* target = corm_find_model(q->db, rel->target_table);
    corm_field_t* src_key_field = NULL;
    corm_field_t* target_match_field = NULL;
    if (target) {
        if (rel->type == CORM_REL_BELONGS_TO) {
            src_key_field = corm_find_field(q->model, rel->foreign_key);
            target_match_field = target->primary_key;
        } else {
            src_key_field = q->model->primary_key;
            target_match_field = corm_find_field(target, rel->foreign_key);
        }
    }
    if (!target || !src_key_field || !target_match_field) {
        return CORM_OK;
    }

    int src_key_col = -1;
    for (int j = 0; j < result->column_count; j++) {
        if (strcmp(result->column_names[j], src_key_field->name) == 0) {
            src_key_col = j;
            break;
        }
    }
    if (src_key_col < 0) {
        return CORM_OK;
    }

    corm_value_t* pk_vals = NULL;
    int           pk_count = 0;
    corm_err_t    ret =
        preload_collect_keys(result, src_key_col, target_match_field->type, &pk_vals, &pk_count);
    if (ret != CORM_OK || pk_count == 0) {
        goto cleanup_pks;
    }

    const corm_field_t* target_sd = NULL;
    if (!q->unscoped) {
        for (int f = 0; f < target->field_count; f++) {
            if (target->fields[f].flags & CORM_FLAG_SOFT_DELETE) {
                target_sd = &target->fields[f];
                break;
            }
        }
    }

    int             num_chunks = (pk_count + PRELOAD_IN_CHUNK - 1) / PRELOAD_IN_CHUNK;
    corm_result_t** chunks =
        (corm_result_t**)corm_calloc((size_t)num_chunks, sizeof(corm_result_t*));
    int* match_cols = (int*)corm_calloc((size_t)num_chunks, sizeof(int));
    if (!chunks || !match_cols) {
        corm_free(chunks);
        corm_free(match_cols);
        ret = CORM_ERR_NOMEM;
        goto cleanup_pks;
    }
    for (int c = 0; c < num_chunks; c++) {
        match_cols[c] = -1;
    }

    ret = preload_fetch_chunks(
        q, rel, target_match_field, target_sd, pk_vals, pk_count, num_chunks, chunks, match_cols);
    if (ret == CORM_OK && chunks[0] && match_cols[0] >= 0) {
        ret = preload_distribute_rows(
            result, src_key_col, target_match_field->type, chunks, num_chunks, match_cols);
    }

    for (int c = 0; c < num_chunks; c++) {
        corm_result_release(chunks[c]);
    }
    corm_free(chunks);
    corm_free(match_cols);

cleanup_pks:
    for (int k = 0; k < pk_count; k++) {
        corm_param_free(&pk_vals[k]);
    }
    corm_free(pk_vals);
    return ret;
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
    pthread_mutex_lock(&q->db->backend_lock);
    bool has_join_or_subq =
        (q->joins.len > 0 ||
         (q->where.len > 0 && corm_contains_subquery_ci(corm_strbuf_cstr(&q->where))) ||
         (q->having.len > 0 && corm_contains_subquery_ci(corm_strbuf_cstr(&q->having))) ||
         (q->select_cols.len > 0 && corm_contains_subquery_ci(corm_strbuf_cstr(&q->select_cols))));
    bool     use_cache = (q->db->cache != NULL && q->model != NULL && !q->no_cache &&
                      !has_join_or_subq && q->db->tx_depth == 0 && q->preload_rel[0] == '\0');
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

        err =
            corm_query_sql_recorded(q->db, corm_strbuf_cstr(&sql), q->params, q->param_count, out);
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
    if (err == CORM_OK && *out && q->preload_rel[0] && q->model && q->model->relations &&
        q->model->relation_count > 0 && q->db->backend->query != NULL) {
        corm_err_t perr = preload_execute_relation(q, *out);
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
        corm_err_t inv_err = corm_cache_on_table_write(q->db, q->model->table_name);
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
            corm_err_t inv_err = corm_cache_on_table_write(q->db, q->model->table_name);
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
        corm_err_t inv_err = corm_cache_on_table_write(q->db, q->model->table_name);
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
        corm_err_t inv_err = corm_cache_on_table_write(q->db, q->model->table_name);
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
