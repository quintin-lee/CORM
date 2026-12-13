/**
 * @file query_preload.c
 * @brief Relation eager-loading (has_many, has_one, belongs_to) via chunked IN queries.
 */
#include "corm/corm_pub.h"
#include "corm/expr.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "internal/corm_internal.h"

#define PRELOAD_IN_CHUNK 500
#define PRELOAD_MAX_DEPTH 4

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
                      corm_t*               ctx,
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
                if (!corm_param_deep_copy_ctx(ctx, &sub->rows[dst][j])) {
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
preload_fetch_chunks(corm_t*                db,
                     const corm_relation_t* rel,
                     const corm_field_t*    target_match_field,
                     const corm_field_t*    target_sd,
                     corm_value_t*          pk_vals,
                     int                    pk_count,
                     int                    num_chunks,
                     corm_result_t**        chunks,
                     int*                   match_cols)
{
    corm_backend_type_t bt = db->backend->type;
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
        corm_err_t berr =
            corm_query_sql_recorded(db, corm_strbuf_cstr(&psql), &pk_vals[offset], cnt, &chunks[c]);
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
preload_apply_scoped_in_filter(corm_query_t*       sub,
                               corm_t*             db,
                               const corm_field_t* match_field,
                               const corm_value_t* vals,
                               int                 cnt)
{
    if (sub->expr_where) {
        corm_expr_t* in_expr = corm_expr_in(corm_expr_column(match_field->name), vals, cnt);
        if (!in_expr) {
            return CORM_ERR_NOMEM;
        }
        corm_expr_t* combined = corm_expr_and(in_expr, sub->expr_where);
        if (!combined) {
            /* corm_expr_and() frees both in_expr and sub->expr_where on OOM */
            sub->expr_where = NULL;
            return CORM_ERR_NOMEM;
        }
        sub->expr_where = combined;
        sub->query_depth++;
        return CORM_OK;
    }

    corm_backend_type_t bt = db->backend ? db->backend->type : CORM_BACKEND_SQLITE;
    corm_strbuf_t       in_cond;
    corm_strbuf_init(&in_cond);
    corm_err_t sb_err = CORM_OK;
    if (sub->where.len > 0) {
        sb_err = corm_strbuf_appendf(&in_cond, "(%s) AND ", corm_strbuf_cstr(&sub->where));
    }
    if (sb_err == CORM_OK) {
        sb_err = corm_append_quoted_ident(&in_cond, bt, match_field->name);
    }
    if (sb_err == CORM_OK) {
        sb_err = corm_strbuf_append(&in_cond, " IN (");
    }
    for (int k = 0; k < cnt && sb_err == CORM_OK; k++) {
        sb_err = corm_strbuf_append(&in_cond, k > 0 ? ", ?" : "?");
    }
    if (sb_err == CORM_OK) {
        sb_err = corm_strbuf_append(&in_cond, ")");
    }
    if (sb_err != CORM_OK) {
        corm_strbuf_free(&in_cond);
        return sb_err;
    }
    corm_strbuf_clear(&sub->where);
    corm_query_where(sub, corm_strbuf_cstr(&in_cond));
    corm_strbuf_free(&in_cond);
    for (int k = 0; k < cnt; k++) {
        corm_query_bind(sub, vals[k]);
    }
    return sub->build_err;
}

static corm_err_t
preload_fetch_chunks_scoped(corm_t*             db,
                            corm_model_t*       target,
                            const corm_field_t* target_match_field,
                            bool                unscoped,
                            corm_scope_fn       scope,
                            void*               scope_ctx,
                            corm_value_t*       pk_vals,
                            int                 pk_count,
                            int                 num_chunks,
                            corm_result_t**     chunks,
                            int*                match_cols)
{
    for (int c = 0; c < num_chunks; c++) {
        int offset = c * PRELOAD_IN_CHUNK;
        int cnt = pk_count - offset;
        if (cnt > PRELOAD_IN_CHUNK) {
            cnt = PRELOAD_IN_CHUNK;
        }
        corm_query_t* sub = corm_query_new(db, target);
        if (!sub) {
            return CORM_ERR_NOMEM;
        }
        corm_query_no_cache(sub);
        if (unscoped) {
            corm_query_unscoped(sub);
        }
        if (scope) {
            corm_query_scope(sub, scope, scope_ctx);
            if (sub->build_err != CORM_OK) {
                corm_err_t serr = sub->build_err;
                corm_query_free(sub);
                return serr;
            }
        }
        corm_err_t perr =
            preload_apply_scoped_in_filter(sub, db, target_match_field, &pk_vals[offset], cnt);
        if (perr != CORM_OK) {
            corm_query_free(sub);
            return perr;
        }
        corm_err_t ferr = corm_find(sub, &chunks[c]);
        corm_query_free(sub);
        if (ferr != CORM_OK) {
            return ferr;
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
preload_find_or_add_slot(corm_result_t*   result,
                         const char*      rel_name,
                         corm_result_t*** out_rows,
                         bool*            out_existed)
{
    for (int s = 0; s < result->preloaded_slot_count; s++) {
        if (result->preloaded_slots[s].name &&
            strcmp(result->preloaded_slots[s].name, rel_name) == 0) {
            *out_rows = result->preloaded_slots[s].rows;
            *out_existed = true;
            return CORM_OK;
        }
    }
    int                    next_cnt = result->preloaded_slot_count + 1;
    corm_preloaded_slot_t* ns =
        (corm_preloaded_slot_t*)corm_ctx_realloc(result->_alloc_ctx,
                                                 result->preloaded_slots,
                                                 (size_t)next_cnt * sizeof(corm_preloaded_slot_t));
    if (!ns) {
        return CORM_ERR_NOMEM;
    }
    result->preloaded_slots = ns;

    char*           dup_name = corm_ctx_strdup(result->_alloc_ctx, rel_name);
    corm_result_t** rows = (corm_result_t**)corm_ctx_calloc(
        result->_alloc_ctx, (size_t)result->row_count, sizeof(corm_result_t*));
    if (!dup_name || !rows) {
        corm_ctx_free(result->_alloc_ctx, dup_name);
        corm_ctx_free(result->_alloc_ctx, rows);
        return CORM_ERR_NOMEM;
    }
    corm_preloaded_slot_t* slot = &result->preloaded_slots[result->preloaded_slot_count];
    slot->name = dup_name;
    slot->rows = rows;
    if (result->preloaded_slot_count == 0) {
        result->preloaded = rows;
    }
    result->preloaded_slot_count = next_cnt;
    *out_rows = rows;
    *out_existed = false;
    return CORM_OK;
}

/* Distribute fetched child-chunk rows into target slot `slot_rows[r]`. */
static corm_err_t
preload_distribute_rows(corm_t*           db,
                        corm_result_t*    result,
                        corm_result_t**   slot_rows,
                        int               src_key_col,
                        corm_field_type_t target_type,
                        corm_result_t**   chunks,
                        int               num_chunks,
                        const int*        match_cols)
{
    for (int row = 0; row < result->row_count; row++) {
        corm_value_t* pk_val = &result->rows[row][src_key_col];
        if (pk_val->is_null) {
            if (slot_rows[row]) {
                corm_result_release(slot_rows[row]);
                slot_rows[row] = NULL;
            }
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
        if (slot_rows[row]) {
            corm_result_release(slot_rows[row]);
            slot_rows[row] = NULL;
        }
        if (match_count == 0) {
            continue;
        }

        corm_result_t* sub = corm_result_new_ctx(db, chunks[0]->column_count, match_count);
        if (!sub) {
            return CORM_ERR_NOMEM;
        }
        for (int j = 0; j < chunks[0]->column_count; j++) {
            const char* cname = chunks[0]->column_names[j] ? chunks[0]->column_names[j] : "";
            sub->column_names[j] = corm_ctx_strdup(sub->_alloc_ctx, cname);
            if (!sub->column_names[j]) {
                corm_result_release(sub);
                return CORM_ERR_NOMEM;
            }
            sub->column_types[j] = chunks[0]->column_types[j];
        }

        corm_err_t copy_err = CORM_OK;
        if (!preload_copy_sub_rows(
                sub, db, chunks, num_chunks, match_cols, target_type, &src_coerced, &copy_err)) {
            corm_result_release(sub);
            return copy_err;
        }
        slot_rows[row] = sub;
    }
    return CORM_OK;
}

/* ── Preload Relation Execution ── */

static bool
preload_resolve_relation(corm_t*           db,
                         corm_model_t*     parent_model,
                         corm_result_t*    result,
                         const char*       rel_name,
                         corm_relation_t** out_rel,
                         corm_model_t**    out_target,
                         corm_field_t**    out_match_field,
                         int*              out_src_key_col)
{
    corm_relation_t* rel = NULL;
    for (int i = 0; i < parent_model->relation_count; i++) {
        if (strcmp(parent_model->relations[i].name, rel_name) == 0) {
            rel = &parent_model->relations[i];
            break;
        }
    }
    if (!rel || (rel->type != CORM_REL_HAS_ONE && rel->type != CORM_REL_HAS_MANY &&
                 rel->type != CORM_REL_BELONGS_TO)) {
        return false;
    }

    corm_model_t* target = corm_find_model(db, rel->target_table);
    corm_field_t* src_key_field = NULL;
    corm_field_t* target_match_field = NULL;
    if (target) {
        if (rel->type == CORM_REL_BELONGS_TO) {
            src_key_field = corm_find_field(parent_model, rel->foreign_key);
            target_match_field = target->primary_key;
        } else {
            src_key_field = parent_model->primary_key;
            target_match_field = corm_find_field(target, rel->foreign_key);
        }
    }
    if (!target || !src_key_field || !target_match_field) {
        return false;
    }

    int src_key_col = -1;
    for (int j = 0; j < result->column_count; j++) {
        if (strcmp(result->column_names[j], src_key_field->name) == 0) {
            src_key_col = j;
            break;
        }
    }
    if (src_key_col < 0) {
        return false;
    }

    *out_rel = rel;
    *out_target = target;
    *out_match_field = target_match_field;
    *out_src_key_col = src_key_col;
    return true;
}

/* Fetch one relation's rows and merge them into the parent result.
 *
 * Backend-driver parents arrive with no allocator owner; attaching the query's
 * connection here keeps preloaded-slot allocations (and their frees in
 * corm_result_release) on the same per-connection allocator as the rows. */
static corm_err_t
preload_execute_single(corm_t*          db,
                       corm_model_t*    parent_model,
                       corm_result_t*   result,
                       const char*      rel_name,
                       corm_scope_fn    scope,
                       void*            scope_ctx,
                       bool             unscoped,
                       corm_model_t**   out_target,
                       corm_result_t*** out_slot_rows)
{
    if (out_target) {
        *out_target = NULL;
    }
    if (out_slot_rows) {
        *out_slot_rows = NULL;
    }
    if (!db || !parent_model || !result || result->row_count == 0) {
        return CORM_OK;
    }

    corm_relation_t* rel = NULL;
    corm_model_t*    target = NULL;
    corm_field_t*    target_match_field = NULL;
    int              src_key_col = -1;
    if (!preload_resolve_relation(
            db, parent_model, result, rel_name, &rel, &target, &target_match_field, &src_key_col)) {
        return CORM_OK;
    }
    if (out_target) {
        *out_target = target;
    }

    /* The parent result keeps whatever _alloc_ctx it was created with
     * (NULL for backend-created results): its slot arrays are allocated and
     * released through that same field, so attaching an owner after the fact
     * would pair custom-hook frees with global allocations. */
    corm_result_t** slot_rows = NULL;
    bool            existed = false;
    corm_err_t      slot_err = preload_find_or_add_slot(result, rel_name, &slot_rows, &existed);
    if (slot_err != CORM_OK) {
        return slot_err;
    }
    if (out_slot_rows) {
        *out_slot_rows = slot_rows;
    }
    if (existed && scope == NULL) {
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
    if (!unscoped) {
        for (int f = 0; f < target->field_count; f++) {
            if (target->fields[f].flags & CORM_FLAG_SOFT_DELETE) {
                target_sd = &target->fields[f];
                break;
            }
        }
    }

    int             num_chunks = (pk_count + PRELOAD_IN_CHUNK - 1) / PRELOAD_IN_CHUNK;
    corm_result_t** chunks =
        (corm_result_t**)corm_ctx_calloc(db, (size_t)num_chunks, sizeof(corm_result_t*));
    int* match_cols = (int*)corm_ctx_calloc(db, (size_t)num_chunks, sizeof(int));
    if (!chunks || !match_cols) {
        corm_ctx_free(db, chunks);
        corm_ctx_free(db, match_cols);
        ret = CORM_ERR_NOMEM;
        goto cleanup_pks;
    }
    for (int c = 0; c < num_chunks; c++) {
        match_cols[c] = -1;
    }

    if (scope) {
        ret = preload_fetch_chunks_scoped(db,
                                          target,
                                          target_match_field,
                                          unscoped,
                                          scope,
                                          scope_ctx,
                                          pk_vals,
                                          pk_count,
                                          num_chunks,
                                          chunks,
                                          match_cols);
    } else {
        ret = preload_fetch_chunks(db,
                                   rel,
                                   target_match_field,
                                   target_sd,
                                   pk_vals,
                                   pk_count,
                                   num_chunks,
                                   chunks,
                                   match_cols);
    }
    if (ret == CORM_OK && chunks[0] && match_cols[0] >= 0) {
        ret = preload_distribute_rows(db,
                                      result,
                                      slot_rows,
                                      src_key_col,
                                      target_match_field->type,
                                      chunks,
                                      num_chunks,
                                      match_cols);
    }

    for (int c = 0; c < num_chunks; c++) {
        corm_result_release(chunks[c]);
    }
    corm_ctx_free(db, chunks);
    corm_ctx_free(db, match_cols);

cleanup_pks:
    for (int k = 0; k < pk_count; k++) {
        corm_param_free(&pk_vals[k]);
    }
    corm_free(pk_vals);
    return ret;
}

static corm_err_t
preload_execute_path(corm_t*        db,
                     corm_model_t*  parent_model,
                     corm_result_t* parent_result,
                     const char*    path,
                     corm_scope_fn  scope,
                     void*          scope_ctx,
                     bool           unscoped,
                     int            depth)
{
    if (depth >= PRELOAD_MAX_DEPTH) {
        return CORM_ERR_BOUNDS;
    }
    const char* dot = strchr(path, '.');
    if (!dot) {
        return preload_execute_single(
            db, parent_model, parent_result, path, scope, scope_ctx, unscoped, NULL, NULL);
    }

    size_t seg_len = (size_t)(dot - path);
    if (seg_len == 0 || seg_len >= 64) {
        return CORM_ERR_TYPE;
    }
    char seg[64];
    memcpy(seg, path, seg_len);
    seg[seg_len] = '\0';

    corm_model_t*   target_model = NULL;
    corm_result_t** slot_rows = NULL;
    corm_err_t      err = preload_execute_single(
        db, parent_model, parent_result, seg, NULL, NULL, unscoped, &target_model, &slot_rows);
    if (err != CORM_OK || !target_model || !slot_rows) {
        return err;
    }
    for (int row = 0; row < parent_result->row_count; row++) {
        if (!slot_rows[row]) {
            continue;
        }
        err = preload_execute_path(
            db, target_model, slot_rows[row], dot + 1, scope, scope_ctx, unscoped, depth + 1);
        if (err != CORM_OK) {
            return err;
        }
    }
    return CORM_OK;
}

static bool
preload_validate_path(const char* path)
{
    if (!path || !path[0]) {
        return false;
    }
    int         depth = 0;
    const char* p = path;
    while (*p) {
        depth++;
        if (depth > PRELOAD_MAX_DEPTH) {
            return false;
        }
        const char* dot = strchr(p, '.');
        size_t      len = dot ? (size_t)(dot - p) : strlen(p);
        if (len == 0 || len >= 64) {
            return false;
        }
        char seg[64];
        memcpy(seg, p, len);
        seg[len] = '\0';
        if (!corm_is_simple_identifier(seg)) {
            return false;
        }
        if (!dot) {
            break;
        }
        p = dot + 1;
        if (!*p) {
            return false;
        }
    }
    return true;
}

corm_query_t*
corm_query_preload_scoped(corm_query_t* q,
                          const char*   relation_path,
                          corm_scope_fn scope,
                          void*         scope_ctx)
{
    if (!q) {
        return NULL;
    }
    if (!relation_path) {
        if (q->build_err == CORM_OK) {
            q->build_err = CORM_ERR_NULL;
        }
        return q;
    }
    if (!preload_validate_path(relation_path)) {
        if (q->build_err == CORM_OK) {
            q->build_err = CORM_ERR_TYPE;
        }
        return q;
    }
    if (q->preload_count >= q->preload_cap) {
        int                  next_cap = q->preload_cap == 0 ? 4 : q->preload_cap * 2;
        corm_preload_spec_t* np = (corm_preload_spec_t*)corm_ctx_realloc(
            q->db, q->preloads, (size_t)next_cap * sizeof(corm_preload_spec_t));
        if (!np) {
            if (q->build_err == CORM_OK) {
                q->build_err = CORM_ERR_NOMEM;
            }
            return q;
        }
        q->preloads = np;
        q->preload_cap = next_cap;
    }
    char* dup = corm_ctx_strdup(q->db, relation_path);
    if (!dup) {
        if (q->build_err == CORM_OK) {
            q->build_err = CORM_ERR_NOMEM;
        }
        return q;
    }
    q->preloads[q->preload_count].path = dup;
    q->preloads[q->preload_count].scope = scope;
    q->preloads[q->preload_count].scope_ctx = scope_ctx;
    q->preload_count++;
    if (q->preload_rel[0] == '\0') {
        snprintf(q->preload_rel, sizeof(q->preload_rel), "%s", relation_path);
    }
    return q;
}

corm_err_t
corm_preload_execute_relation(corm_query_t* q, corm_result_t* result)
{
    if (!q || !q->db || !q->model || !result) {
        return CORM_OK;
    }
    if (q->preload_count > 0) {
        for (int i = 0; i < q->preload_count; i++) {
            corm_err_t err = preload_execute_path(q->db,
                                                  q->model,
                                                  result,
                                                  q->preloads[i].path,
                                                  q->preloads[i].scope,
                                                  q->preloads[i].scope_ctx,
                                                  q->unscoped,
                                                  0);
            if (err != CORM_OK) {
                return err;
            }
        }
        return CORM_OK;
    }
    if (q->preload_rel[0] != '\0') {
        return preload_execute_path(
            q->db, q->model, result, q->preload_rel, NULL, NULL, q->unscoped, 0);
    }
    return CORM_OK;
}
