/**
 * @file query_preload.c
 * @brief Relation eager-loading (has_many, has_one, belongs_to) via chunked IN queries.
 */
#include "corm/corm_pub.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "internal/corm_internal.h"

#define PRELOAD_IN_CHUNK 500

/* ── Preload Helpers ── */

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

/* Copy matching child rows into parent row's `sub` result set using key coercion. */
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

/* Distribute fetched child-chunk rows into per-parent `result->preloaded[r]` slices. */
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

/* ── Preload Relation Execution ── */

/* Execute eager loading for `q->preloads[rel_idx]` via chunked `WHERE fk IN (...)` queries. */
corm_err_t
corm_preload_execute_relation(corm_query_t* q, corm_result_t* result)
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
