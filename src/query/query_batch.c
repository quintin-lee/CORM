/**
 * @file src/query/query_batch.c
 * @brief Chunked batch find/delete helpers (keyset pagination and bounded-memory deletes).
 */
#include "internal/corm_internal.h"
#include <stdlib.h>
#include <string.h>

/* ── Batch Operations ── */

static corm_err_t
batch_tx_begin(corm_t* db, bool* started_tx)
{
    *started_tx = false;
    corm_err_t err = corm_begin(db);
    if (err == CORM_OK) {
        *started_tx = true;
        return CORM_OK;
    }
    if (err == CORM_ERR_NESTED || err == CORM_ERR_UNSUPPORTED) {
        return CORM_OK; /* caller already owns an outer tx or backend has no tx */
    }
    return err;
}

static int
batch_max_params(corm_backend_type_t bt)
{
    switch (bt) {
    case CORM_BACKEND_SQLITE:
        return 900;   /* conservative: SQLite default is 999 */
    case CORM_BACKEND_MYSQL:
        return 65534; /* MySQL protocol limit is uint16 (65535) */
    case CORM_BACKEND_POSTGRES:
        return 10000; /* PostgreSQL practical limit */
    case CORM_BACKEND_ORACLE:
        return 1000;  /* Oracle bind limit per statement */
    default:
        return 500;
    }
}

static corm_err_t
batch_exec_oracle_insert_chunk(
    corm_t* db, corm_model_t* model, uint8_t* bytes, int start_idx, int current_batch)
{
    /* Oracle 12c-21c does not support multi-row VALUES (...), (...) and restricts
     * INSERT ALL on IDENTITY columns. Reuse one parameterized INSERT per row inside
     * the batch transaction so ODPI-C statement caching handles it safely. */
    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    corm_err_t sb_err = corm_strbuf_append(&sql, "INSERT INTO ");
    if (sb_err == CORM_OK) {
        sb_err = corm_append_quoted_ident(&sql, CORM_BACKEND_ORACLE, model->table_name);
    }
    if (sb_err == CORM_OK) {
        sb_err = corm_strbuf_append(&sql, " (");
    }
    int ci = 0;
    for (int j = 0; sb_err == CORM_OK && j < model->field_count; j++) {
        corm_field_t* f = &model->fields[j];
        if (f->flags & CORM_FLAG_AUTOINC) {
            continue;
        }
        if (ci > 0) {
            sb_err = corm_strbuf_append(&sql, ", ");
        }
        if (sb_err == CORM_OK) {
            sb_err = corm_append_quoted_ident(&sql, CORM_BACKEND_ORACLE, f->name);
        }
        ci++;
    }
    if (sb_err == CORM_OK) {
        sb_err = corm_strbuf_append(&sql, ") VALUES (");
    }
    for (int p = 0; sb_err == CORM_OK && p < ci; p++) {
        if (p > 0) {
            sb_err = corm_strbuf_append(&sql, ", ");
        }
        if (sb_err == CORM_OK) {
            char ph_buf[16];
            corm_dialect_placeholder_str(CORM_BACKEND_ORACLE, p, ph_buf, sizeof(ph_buf));
            sb_err = corm_strbuf_append(&sql, ph_buf);
        }
    }
    if (sb_err == CORM_OK) {
        sb_err = corm_strbuf_append(&sql, ")");
    }
    if (sb_err != CORM_OK) {
        corm_strbuf_free(&sql);
        corm_record_op_result(db, sb_err, NULL, 0);
        return sb_err;
    }

    corm_err_t err = CORM_OK;
    for (int r = 0; r < current_batch; r++) {
        corm_query_t* q = corm_query_new(db, model);
        if (!q) {
            err = CORM_ERR_NOMEM;
            corm_record_op_result(db, err, NULL, 0);
            break;
        }
        void* rec = bytes + ((size_t)start_idx + (size_t)r) * model->struct_size;
        for (int j = 0; j < model->field_count; j++) {
            corm_field_t* f = &model->fields[j];
            if (f->flags & CORM_FLAG_AUTOINC) {
                continue;
            }
            corm_query_bind(q, corm_field_get_value(rec, f));
            if (q->build_err != CORM_OK) {
                err = q->build_err;
                break;
            }
        }
        if (err == CORM_OK) {
            err = corm_exec_write_recorded(
                db, corm_strbuf_cstr(&sql), q->params, q->param_count, NULL, NULL);
        } else {
            corm_record_op_result(db, err, NULL, 0);
        }
        corm_query_free(q);
        if (err != CORM_OK) {
            break;
        }
    }
    corm_strbuf_free(&sql);
    return err;
}

static corm_err_t
batch_exec_insert_chunk(
    corm_t* db, corm_model_t* model, uint8_t* bytes, int start_idx, int current_batch)
{
    corm_backend_type_t bt = db->backend->type;
    if (bt == CORM_BACKEND_ORACLE) {
        return batch_exec_oracle_insert_chunk(db, model, bytes, start_idx, current_batch);
    }
    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    corm_err_t sb_err = corm_strbuf_append(&sql, "INSERT INTO ");
    if (sb_err == CORM_OK) {
        sb_err = corm_append_quoted_ident(&sql, bt, model->table_name);
    }
    if (sb_err == CORM_OK) {
        sb_err = corm_strbuf_append(&sql, " (");
    }
    int ci = 0;
    for (int j = 0; sb_err == CORM_OK && j < model->field_count; j++) {
        corm_field_t* f = &model->fields[j];
        if (f->flags & CORM_FLAG_AUTOINC) {
            continue;
        }
        if (ci > 0) {
            sb_err = corm_strbuf_append(&sql, ", ");
        }
        if (sb_err == CORM_OK) {
            sb_err = corm_append_quoted_ident(&sql, bt, f->name);
        }
        ci++;
    }
    if (sb_err == CORM_OK) {
        sb_err = corm_strbuf_append(&sql, ") VALUES ");
    }

    corm_query_t* q = (sb_err == CORM_OK) ? corm_query_new(db, model) : NULL;
    if (!q || sb_err != CORM_OK) {
        corm_strbuf_free(&sql);
        if (q) {
            corm_query_free(q);
        }
        return sb_err != CORM_OK ? sb_err : CORM_ERR_NOMEM;
    }

    int param_idx = 0;
    for (int r = 0; sb_err == CORM_OK && r < current_batch; r++) {
        sb_err = corm_strbuf_append(&sql, r > 0 ? ", (" : "(");
        void* rec = bytes + ((size_t)start_idx + (size_t)r) * model->struct_size;
        int   fi = 0;
        for (int j = 0; sb_err == CORM_OK && j < model->field_count; j++) {
            corm_field_t* f = &model->fields[j];
            if (f->flags & CORM_FLAG_AUTOINC) {
                continue;
            }
            if (fi > 0) {
                sb_err = corm_strbuf_append(&sql, ", ");
            }
            if (sb_err == CORM_OK) {
                char ph_buf[16];
                corm_dialect_placeholder_str(bt, param_idx++, ph_buf, sizeof(ph_buf));
                sb_err = corm_strbuf_append(&sql, ph_buf);
            }
            fi++;
        }
        if (sb_err == CORM_OK) {
            sb_err = corm_strbuf_append(&sql, ")");
        }
        for (int j = 0; sb_err == CORM_OK && j < model->field_count; j++) {
            corm_field_t* f = &model->fields[j];
            if (f->flags & CORM_FLAG_AUTOINC) {
                continue;
            }
            corm_query_bind(q, corm_field_get_value(rec, f));
            if (q->build_err != CORM_OK) {
                sb_err = q->build_err;
            }
        }
    }

    corm_err_t err;
    if (sb_err == CORM_OK) {
        err = corm_exec_write_recorded(
            db, corm_strbuf_cstr(&sql), q->params, q->param_count, NULL, NULL);
    } else {
        err = sb_err;
        corm_record_op_result(db, err, NULL, 0);
    }
    corm_strbuf_free(&sql);
    corm_query_free(q);
    return err;
}

corm_err_t
corm_create_batch(
    corm_t* db, corm_model_t* model, void* records, int count, int batch_size, int* inserted_count)
{
    if (!db || !db->backend || !model || !records || count <= 0 ||
        (!model->fields && model->field_count > 0)) {
        return CORM_ERR_NULL;
    }
    if (batch_size <= 0) {
        batch_size = 100;
    }

    int val_count = 0;
    for (int i = 0; i < model->field_count; i++) {
        if (!(model->fields[i].flags & CORM_FLAG_AUTOINC)) {
            val_count++;
        }
    }
    if (val_count <= 0) {
        return CORM_ERR_MISMATCH;
    }

    if (db->backend->insert_batch != NULL) {
        int        got_inserted = 0;
        corm_err_t berr = db->backend->insert_batch(db, model, records, count, &got_inserted);
        if (berr == CORM_OK || got_inserted > 0) {
            corm_err_t inv_err = corm_cache_on_table_write(db, model->table_name);
            if (berr == CORM_OK && inv_err != CORM_OK) {
                berr = inv_err;
            }
        }
        if (inserted_count) {
            *inserted_count = got_inserted;
        }
        return berr;
    }

    int max_batch_by_limit = batch_max_params(db->backend->type) / val_count;
    if (max_batch_by_limit < 1) {
        max_batch_by_limit = 1;
    }
    if (batch_size > max_batch_by_limit) {
        batch_size = max_batch_by_limit;
    }

    uint8_t*   bytes = (uint8_t*)records;
    int        total_inserted = 0;
    bool       started_tx = false;
    corm_err_t tx_err = batch_tx_begin(db, &started_tx);
    if (tx_err != CORM_OK) {
        return tx_err;
    }

    for (int i = 0; i < count;) {
        int        remaining = count - i;
        int        current_batch = (batch_size > remaining) ? remaining : batch_size;
        corm_err_t err = batch_exec_insert_chunk(db, model, bytes, i, current_batch);
        if (err != CORM_OK) {
            if (started_tx) {
                corm_rollback(db);
            } else if (total_inserted > 0) {
                (void)corm_cache_on_table_write(db, model->table_name);
            }
            if (inserted_count) {
                *inserted_count = started_tx ? 0 : total_inserted;
            }
            return err;
        }
        total_inserted += current_batch;
        i += current_batch;
    }

    if (started_tx) {
        corm_err_t cerr = corm_commit(db);
        if (cerr != CORM_OK) {
            corm_rollback_if_active(db);
            if (inserted_count) {
                *inserted_count = 0;
            }
            return cerr;
        }
    }

    if (inserted_count) {
        *inserted_count = total_inserted;
    }
    return corm_cache_on_table_write(db, model->table_name);
}

static corm_err_t
batch_exec_delete_chunk(corm_t*       db,
                        corm_model_t* model,
                        uint8_t*      bytes,
                        int           start_idx,
                        int           current_batch,
                        int           pk_field_idx,
                        int           soft_delete_idx,
                        int*          out_affected)
{
    corm_backend_type_t bt = db->backend->type;
    corm_strbuf_t       sql;
    corm_strbuf_init(&sql);
    corm_err_t sb_err = CORM_OK;

    if (soft_delete_idx >= 0) {
        char ph[16];
        corm_dialect_placeholder_str(bt, 0, ph, sizeof(ph));
        sb_err = corm_strbuf_append(&sql, "UPDATE ");
        if (sb_err == CORM_OK) {
            sb_err = corm_append_quoted_ident(&sql, bt, model->table_name);
        }
        if (sb_err == CORM_OK) {
            sb_err = corm_strbuf_append(&sql, " SET ");
        }
        if (sb_err == CORM_OK) {
            sb_err = corm_append_quoted_ident(&sql, bt, model->fields[soft_delete_idx].name);
        }
        if (sb_err == CORM_OK) {
            sb_err = corm_strbuf_appendf(&sql, " = %s WHERE ", ph);
        }
    } else {
        sb_err = corm_strbuf_append(&sql, "DELETE FROM ");
        if (sb_err == CORM_OK) {
            sb_err = corm_append_quoted_ident(&sql, bt, model->table_name);
        }
        if (sb_err == CORM_OK) {
            sb_err = corm_strbuf_append(&sql, " WHERE ");
        }
    }
    if (sb_err == CORM_OK) {
        sb_err = corm_append_quoted_ident(&sql, bt, model->fields[pk_field_idx].name);
    }
    if (sb_err == CORM_OK) {
        sb_err = corm_strbuf_append(&sql, " IN (");
    }

    int           total_binds = current_batch + (soft_delete_idx >= 0 ? 1 : 0);
    corm_value_t* params =
        (sb_err == CORM_OK)
            ? (corm_value_t*)corm_ctx_calloc(db, (size_t)total_binds, sizeof(corm_value_t))
            : NULL;
    if (!params || sb_err != CORM_OK) {
        corm_strbuf_free(&sql);
        corm_ctx_free(db, params);
        return sb_err != CORM_OK ? sb_err : CORM_ERR_NOMEM;
    }

    int param_idx = 0;
    if (soft_delete_idx >= 0) {
        corm_field_type_t sd_type = model->fields[soft_delete_idx].type;
        if (sd_type == CORM_DATETIME) {
            params[param_idx++] =
                (corm_value_t){.type = CORM_DATETIME, .is_null = false, .v.i = (int64_t)time(NULL)};
        } else if (sd_type == CORM_INT || sd_type == CORM_INT64) {
            params[param_idx++] = (corm_value_t){.type = sd_type, .is_null = false, .v.i = 1};
        } else {
            params[param_idx++] =
                (corm_value_t){.type = CORM_STRING, .is_null = false, .v.s = "deleted"};
        }
    }
    for (int r = 0; sb_err == CORM_OK && r < current_batch; r++) {
        if (r > 0) {
            sb_err = corm_strbuf_append(&sql, ", ");
        }
        if (sb_err == CORM_OK) {
            char ph_buf[16];
            corm_dialect_placeholder_str(bt, param_idx, ph_buf, sizeof(ph_buf));
            sb_err = corm_strbuf_append(&sql, ph_buf);
        }
        void* rec = bytes + ((size_t)start_idx + (size_t)r) * model->struct_size;
        params[param_idx++] = corm_field_get_value(rec, &model->fields[pk_field_idx]);
    }
    if (sb_err == CORM_OK) {
        sb_err = corm_strbuf_append(&sql, ")");
    }
    if (sb_err == CORM_OK && soft_delete_idx >= 0) {
        sb_err = corm_strbuf_append(&sql, " AND ");
        if (sb_err == CORM_OK) {
            sb_err = corm_append_quoted_ident(&sql, bt, model->fields[soft_delete_idx].name);
        }
        if (sb_err == CORM_OK) {
            sb_err = corm_strbuf_append(&sql, " IS NULL");
        }
    }
    if (sb_err != CORM_OK) {
        corm_strbuf_free(&sql);
        corm_ctx_free(db, params);
        corm_record_op_result(db, sb_err, NULL, 0);
        return sb_err;
    }

    corm_err_t err =
        corm_exec_write_recorded(db, corm_strbuf_cstr(&sql), params, param_idx, NULL, out_affected);
    corm_strbuf_free(&sql);
    corm_ctx_free(db, params);
    return err;
}

static corm_err_t
corm_delete_batch_fast(corm_t*       db,
                       corm_model_t* model,
                       void*         records,
                       int           count,
                       int           pk_field_idx,
                       int           soft_delete_idx,
                       int*          affected_count)
{
    int      max_params = batch_max_params(db->backend->type);
    uint8_t* bytes = (uint8_t*)records;
    int      total_affected = 0;

    bool       started_tx = false;
    corm_err_t tx_err = batch_tx_begin(db, &started_tx);
    if (tx_err != CORM_OK) {
        return tx_err;
    }

    for (int i = 0; i < count;) {
        int remaining = count - i;
        int current_batch = (max_params > remaining) ? remaining : max_params;
        if (soft_delete_idx >= 0 && current_batch == max_params && current_batch > 1) {
            current_batch--; /* Reserve 1 bind slot for 'deleted' SET value */
        }
        int        got_affected = 0;
        corm_err_t err = batch_exec_delete_chunk(
            db, model, bytes, i, current_batch, pk_field_idx, soft_delete_idx, &got_affected);
        if (err != CORM_OK) {
            if (started_tx) {
                corm_rollback(db);
                total_affected = 0;
            } else if (total_affected > 0) {
                (void)corm_cache_on_table_write(db, model->table_name);
            }
            if (affected_count) {
                *affected_count = total_affected;
            }
            return err;
        }
        total_affected += got_affected;
        i += current_batch;
    }

    if (started_tx) {
        corm_err_t cerr = corm_commit(db);
        if (cerr != CORM_OK) {
            corm_rollback_if_active(db);
            if (affected_count) {
                *affected_count = 0;
            }
            return cerr;
        }
    }
    if (affected_count) {
        *affected_count = total_affected;
    }
    return corm_cache_on_table_write(db, model->table_name);
}

static corm_expr_t*
batch_expr_from_value(const corm_value_t* v)
{
    if (!v || v->is_null) {
        return corm_expr_null();
    }
    switch (v->type) {
    case CORM_INT:
    case CORM_INT64:
    case CORM_DATETIME:
        return corm_expr_int(v->v.i);
    case CORM_FLOAT:
    case CORM_DOUBLE:
        return corm_expr_double(v->v.f);
    case CORM_BOOL:
        return corm_expr_bool(v->v.b);
    case CORM_STRING:
    case CORM_TEXT:
    case CORM_JSON:
    case CORM_JSONB:
        return corm_expr_text(v->v.s);
    case CORM_BLOB:
        return corm_expr_blob(v->v.blob.data, v->v.blob.len);
    default:
        return corm_expr_null();
    }
}

static corm_err_t
batch_apply_pk_where(
    corm_t* db, corm_model_t* model, corm_query_t* q, void* rec, const int* pk_fields, int pk_count)
{
    if (db->backend->update_query != NULL || db->backend->delete_query != NULL) {
        corm_expr_t* where_expr = NULL;
        for (int k = 0; k < pk_count; k++) {
            corm_value_t pk_val = corm_field_get_value(rec, &model->fields[pk_fields[k]]);
            corm_expr_t* eq = corm_expr_eq(corm_expr_column(model->fields[pk_fields[k]].name),
                                           batch_expr_from_value(&pk_val));
            if (!eq) {
                corm_expr_free(where_expr);
                return CORM_ERR_NOMEM;
            }
            if (where_expr) {
                corm_expr_t* next_expr = corm_expr_and(where_expr, eq);
                if (!next_expr) {
                    /* corm_expr_and() already freed both where_expr and eq on OOM. */
                    return CORM_ERR_NOMEM;
                }
                where_expr = next_expr;
            } else {
                where_expr = eq;
            }
        }
        corm_query_where_expr(q, where_expr);
        return CORM_OK;
    }

    corm_strbuf_t where;
    corm_strbuf_init(&where);
    corm_err_t werr = CORM_OK;
    for (int k = 0; k < pk_count && werr == CORM_OK; k++) {
        if (k > 0) {
            werr = corm_strbuf_append(&where, " AND ");
        }
        if (werr == CORM_OK) {
            werr = corm_append_quoted_ident(
                &where, db->backend->type, model->fields[pk_fields[k]].name);
        }
        if (werr == CORM_OK) {
            werr = corm_strbuf_append(&where, " = ?");
        }
    }
    if (werr != CORM_OK || where.len == 0) {
        corm_strbuf_free(&where);
        return (werr != CORM_OK) ? werr : CORM_ERR_NOMEM;
    }
    corm_query_where(q, corm_strbuf_cstr(&where));
    corm_strbuf_free(&where);

    for (int k = 0; k < pk_count; k++) {
        corm_value_t pk_val = corm_field_get_value(rec, &model->fields[pk_fields[k]]);
        corm_query_bind(q, pk_val);
    }
    return CORM_OK;
}

static corm_err_t
corm_batch_op_common(corm_t*       db,
                     corm_model_t* model,
                     void*         records,
                     int           count,
                     int*          affected_count,
                     corm_err_t (*single_op_fn)(corm_query_t* q, int* aff, void* rec),
                     bool is_delete,
                     int  soft_delete_idx)
{
    int pk_fields[64];
    int pk_count = 0;
    for (int j = 0; j < model->field_count && pk_count < 64; j++) {
        if (model->fields[j].flags & CORM_FLAG_PRIMARY) {
            pk_fields[pk_count++] = j;
        }
    }
    if (pk_count == 0) {
        return CORM_ERR_MISMATCH;
    }

    uint8_t*   bytes = (uint8_t*)records;
    int        total_affected = 0;
    corm_err_t global_err = CORM_OK;
    bool       started_tx = false;
    corm_err_t tx_err = batch_tx_begin(db, &started_tx);
    if (tx_err != CORM_OK) {
        return tx_err;
    }

    for (int i = 0; i < count; i++) {
        void*         rec = bytes + (size_t)i * model->struct_size;
        corm_query_t* q = corm_query_new(db, model);
        if (!q) {
            global_err = CORM_ERR_NOMEM;
            break;
        }
        if (!is_delete) {
            for (int j = 0; j < model->field_count; j++) {
                corm_field_t* f = &model->fields[j];
                if (!(f->flags & CORM_FLAG_PRIMARY)) {
                    corm_query_set(q, f->name, corm_field_get_value(rec, f));
                }
            }
        }
        (void)soft_delete_idx;

        corm_err_t werr = batch_apply_pk_where(db, model, q, rec, pk_fields, pk_count);
        if (werr != CORM_OK || q->build_err != CORM_OK) {
            global_err = (werr != CORM_OK) ? werr : q->build_err;
            corm_query_free(q);
            break;
        }

        int        aff = 0;
        corm_err_t err = single_op_fn(q, &aff, rec);
        total_affected += aff;
        corm_query_free(q);
        if (err != CORM_OK) {
            global_err = err;
            break;
        }
    }

    if (global_err != CORM_OK) {
        if (started_tx) {
            corm_rollback(db);
            total_affected = 0;
        }
    } else if (started_tx) {
        global_err = corm_commit(db);
        if (global_err != CORM_OK) {
            corm_rollback_if_active(db);
            total_affected = 0;
        }
    }

    if (affected_count) {
        *affected_count = total_affected;
    }
    return global_err;
}

corm_err_t
corm_update_batch(corm_t* db, corm_model_t* model, void* records, int count, int* affected_count)
{
    if (!db || !db->backend || !model || !records || count <= 0) {
        return CORM_ERR_NULL;
    }
    return corm_batch_op_common(
        db, model, records, count, affected_count, corm_update_internal, false, -1);
}

corm_err_t
corm_delete_batch(corm_t* db, corm_model_t* model, void* records, int count, int* affected_count)
{
    if (!db || !db->backend || !model || !records || count <= 0 ||
        (!model->fields && model->field_count > 0)) {
        return CORM_ERR_NULL;
    }

    int pk_fields[64];
    int pk_count = 0;
    for (int j = 0; j < model->field_count && pk_count < 64; j++) {
        if (model->fields[j].flags & CORM_FLAG_PRIMARY) {
            pk_fields[pk_count++] = j;
        }
    }
    if (pk_count == 0) {
        return CORM_ERR_MISMATCH;
    }

    int soft_delete_idx = -1;
    for (int j = 0; j < model->field_count; j++) {
        if (model->fields[j].flags & CORM_FLAG_SOFT_DELETE) {
            soft_delete_idx = j;
            break;
        }
    }

    /* Fast path: single PK and no delete hooks (SQL backends only) */
    if (pk_count == 1 && !model->before_delete && !model->after_delete &&
        db->backend->delete_query == NULL && db->backend->update_query == NULL) {
        return corm_delete_batch_fast(
            db, model, records, count, pk_fields[0], soft_delete_idx, affected_count);
    }

    return corm_batch_op_common(
        db, model, records, count, affected_count, corm_delete_internal, true, soft_delete_idx);
}

/* ── Streaming batch iteration (corm_find_in_batches) ── */

static const corm_field_t*
batch_find_single_int_pk(const corm_model_t* m)
{
    if (!m) {
        return NULL;
    }
    const corm_field_t* pk = NULL;
    if (m->primary_key_count == 1) {
        pk = m->primary_keys[0];
    } else if (m->primary_key_count == 0 && m->primary_key) {
        pk = m->primary_key;
    }
    if (!pk || (pk->type != CORM_INT && pk->type != CORM_INT64)) {
        return NULL;
    }
    return pk;
}

static int
batch_find_pk_col(corm_result_t* res, const char* pk_name)
{
    int cols = corm_result_col_count(res);
    for (int i = 0; i < cols; i++) {
        const char* cname = corm_result_col_name(res, i);
        if (cname && corm_ascii_strcasecmp(cname, pk_name) == 0) {
            return i;
        }
    }
    return -1;
}

static corm_err_t
find_in_batches_keyset(
    corm_query_t* q, const corm_field_t* pk, int batch_size, corm_batch_cb cb, void* ctx)
{
    corm_strbuf_t saved_where;
    corm_strbuf_init(&saved_where);
    if (q->where.len > 0 &&
        corm_strbuf_append(&saved_where, corm_strbuf_cstr(&q->where)) != CORM_OK) {
        corm_strbuf_free(&saved_where);
        return CORM_ERR_NOMEM;
    }

    int                 saved_param_count = q->param_count;
    corm_err_t          err = CORM_OK;
    bool                has_last_pk = false;
    int64_t             last_pk = 0;
    corm_backend_type_t bt = q->db->backend ? q->db->backend->type : CORM_BACKEND_SQLITE;

    if (corm_append_quoted_ident(&q->order, bt, pk->name) != CORM_OK ||
        corm_strbuf_append(&q->order, " ASC") != CORM_OK) {
        corm_strbuf_free(&saved_where);
        return CORM_ERR_NOMEM;
    }

    for (int batch_idx = 0;; batch_idx++) {
        corm_strbuf_clear(&q->where);
        if (saved_where.len > 0) {
            if (has_last_pk) {
                err = corm_strbuf_appendf(&q->where, "(%s) AND ", corm_strbuf_cstr(&saved_where));
            } else {
                err = corm_strbuf_append(&q->where, corm_strbuf_cstr(&saved_where));
            }
            if (err != CORM_OK) {
                break;
            }
        }
        while (q->param_count > saved_param_count) {
            q->param_count--;
            corm_param_free(&q->params[q->param_count]);
        }

        if (has_last_pk) {
            err = corm_append_quoted_ident(&q->where, bt, pk->name);
            if (err == CORM_OK) {
                err = corm_strbuf_append(&q->where, " > ?");
            }
            if (err != CORM_OK) {
                break;
            }
            corm_value_t v = {.type = CORM_INT64, .v.i = last_pk};
            corm_query_bind(q, v);
            if (q->build_err != CORM_OK) {
                err = q->build_err;
                break;
            }
        }

        q->limit = batch_size;
        q->offset = 0;
        corm_result_t* res = NULL;
        err = corm_find(q, &res);
        if (err != CORM_OK) {
            corm_result_release(res);
            break;
        }
        int rows = res ? corm_result_row_count(res) : 0;
        if (rows == 0) {
            corm_result_release(res);
            break;
        }
        int pk_col = batch_find_pk_col(res, pk->name);
        if (pk_col < 0) {
            corm_result_release(res);
            err = CORM_ERR_MISMATCH;
            break;
        }
        last_pk = corm_result_int(res, rows - 1, pk_col);
        has_last_pk = true;

        corm_err_t cb_err = cb(res, batch_idx, ctx);
        corm_result_release(res);
        if (cb_err == CORM_ERR_ABORTED) {
            err = CORM_OK;
            break;
        }
        if (cb_err != CORM_OK) {
            err = cb_err;
            break;
        }
        if (rows < batch_size) {
            break;
        }
    }

    while (q->param_count > saved_param_count) {
        q->param_count--;
        corm_param_free(&q->params[q->param_count]);
    }
    corm_strbuf_clear(&q->where);
    if (saved_where.len > 0) {
        (void)corm_strbuf_append(&q->where, corm_strbuf_cstr(&saved_where));
    }
    corm_strbuf_clear(&q->order);
    corm_strbuf_free(&saved_where);
    return err;
}

corm_err_t
corm_find_in_batches(corm_query_t* q, int batch_size, corm_batch_cb cb, void* ctx)
{
    if (!q || !q->db || !q->model || !cb) {
        return CORM_ERR_NULL;
    }
    if (batch_size <= 0) {
        return CORM_ERR_BOUNDS;
    }
    if (q->build_err != CORM_OK) {
        return q->build_err;
    }

    int  saved_limit = q->limit;
    int  saved_offset = q->offset;
    bool saved_no_cache = q->no_cache;
    q->no_cache = true;

    const corm_field_t* pk = batch_find_single_int_pk(q->model);
    bool                can_keyset =
        (pk != NULL && q->db->backend && q->db->backend->find_query == NULL && q->order.len == 0 &&
         q->group.len == 0 && q->having.len == 0 && q->joins.len == 0 && q->expr_where == NULL &&
         saved_offset == 0 && q->select_cols.len == 0);

    corm_err_t err = CORM_OK;
    if (can_keyset) {
        err = find_in_batches_keyset(q, pk, batch_size, cb, ctx);
    } else {
        int cur_offset = saved_offset;
        for (int batch_idx = 0;; batch_idx++) {
            q->limit = batch_size;
            q->offset = cur_offset;
            corm_result_t* res = NULL;
            err = corm_find(q, &res);
            if (err != CORM_OK) {
                corm_result_release(res);
                break;
            }
            int rows = res ? corm_result_row_count(res) : 0;
            if (rows == 0) {
                corm_result_release(res);
                break;
            }
            corm_err_t cb_err = cb(res, batch_idx, ctx);
            corm_result_release(res);
            if (cb_err == CORM_ERR_ABORTED) {
                err = CORM_OK;
                break;
            }
            if (cb_err != CORM_OK) {
                err = cb_err;
                break;
            }
            if (rows < batch_size) {
                break;
            }
            cur_offset += rows;
        }
    }

    q->limit = saved_limit;
    q->offset = saved_offset;
    q->no_cache = saved_no_cache;
    return err;
}
