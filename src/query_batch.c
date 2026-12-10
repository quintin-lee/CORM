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

    /* Count non-AUTOINC fields */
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
        if (berr == CORM_OK) {
            corm_cache_on_table_write(db, model->table_name);
        }
        if (inserted_count) {
            *inserted_count = got_inserted;
        }
        return berr;
    }

    /* Cap batch_size to avoid hitting backend parameter limits */
    corm_backend_type_t bt = db->backend->type;
    int                 max_params;
    switch (bt) {
    case CORM_BACKEND_SQLITE:
        max_params = 900;   /* conservative: SQLite default is 999 */
        break;
    case CORM_BACKEND_MYSQL:
        max_params = 65535; /* MySQL has large limit */
        break;
    case CORM_BACKEND_POSTGRES:
        max_params = 10000; /* PostgreSQL practical limit */
        break;
    default:
        max_params = 500;
    }
    int max_batch_by_limit = max_params / val_count;
    if (max_batch_by_limit < 1) {
        max_batch_by_limit = 1;
    }
    if (batch_size > max_batch_by_limit) {
        batch_size = max_batch_by_limit;
    }
    uint8_t* bytes = (uint8_t*)records;
    int      total_inserted = 0;

    bool       started_tx = false;
    corm_err_t tx_err = batch_tx_begin(db, &started_tx);
    if (tx_err != CORM_OK) {
        return tx_err;
    }

    for (int i = 0; i < count; i += batch_size) {
        int                 current_batch = (i + batch_size > count) ? (count - i) : batch_size;
        corm_backend_type_t bt = db->backend->type;

        /* Build SQL: INSERT INTO t (c1,c2,...) VALUES (p,p,...),(p,p,...) */
        corm_strbuf_t sql;
        corm_strbuf_init(&sql);
        corm_strbuf_append(&sql, "INSERT INTO ");
        corm_append_quoted_ident(&sql, bt, model->table_name);
        corm_strbuf_append(&sql, " (");
        int ci = 0;
        for (int j = 0; j < model->field_count; j++) {
            corm_field_t* f = &model->fields[j];
            if (f->flags & CORM_FLAG_AUTOINC) {
                continue;
            }
            if (ci > 0) {
                corm_strbuf_append(&sql, ", ");
            }
            corm_append_quoted_ident(&sql, bt, f->name);
            ci++;
        }
        corm_strbuf_append(&sql, ") VALUES ");

        /* Build query for bind params (deep-copy behavior via corm_query_bind) */
        corm_query_t* q = corm_query_new(db, model);
        if (!q) {
            corm_strbuf_free(&sql);
            if (started_tx) {
                corm_rollback(db);
            }
            if (inserted_count) {
                *inserted_count = started_tx ? 0 : total_inserted;
            }
            return CORM_ERR_NOMEM;
        }

        int param_idx = 0;
        for (int r = 0; r < current_batch; r++) {
            if (r > 0) {
                corm_strbuf_append(&sql, ", (");
            } else {
                corm_strbuf_append(&sql, "(");
            }
            void* rec = bytes + (i + r) * model->struct_size;
            int   fi = 0;
            for (int j = 0; j < model->field_count; j++) {
                corm_field_t* f = &model->fields[j];
                if (f->flags & CORM_FLAG_AUTOINC) {
                    continue;
                }
                if (fi > 0) {
                    corm_strbuf_append(&sql, ", ");
                }
                char ph_buf[16];
                corm_dialect_placeholder_str(bt, param_idx++, ph_buf, sizeof(ph_buf));
                corm_strbuf_append(&sql, ph_buf);
                fi++;
            }
            corm_strbuf_append(&sql, ")");

            /* Bind params for this row */
            for (int j = 0; j < model->field_count; j++) {
                corm_field_t* f = &model->fields[j];
                if (f->flags & CORM_FLAG_AUTOINC) {
                    continue;
                }
                corm_value_t val = corm_field_get_value(rec, f);
                corm_query_bind(q, val);
            }
        }

        corm_err_t err = db->backend->exec(db, corm_strbuf_cstr(&sql), q->params, q->param_count);
        corm_strbuf_free(&sql);
        corm_query_free(q);

        if (err != CORM_OK) {
            if (started_tx) {
                corm_rollback(db);
            }
            if (inserted_count) {
                *inserted_count = started_tx ? 0 : total_inserted;
            }
            return err;
        }
        total_inserted += current_batch;
    }

    if (started_tx) {
        corm_err_t cerr = corm_commit(db);
        if (cerr != CORM_OK) {
            if (inserted_count) {
                *inserted_count = 0;
            }
            return cerr;
        }
    }

    if (inserted_count) {
        *inserted_count = total_inserted;
    }
    corm_cache_on_table_write(db, model->table_name);
    return CORM_OK;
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
    corm_backend_type_t bt = db->backend->type;
    int                 max_params;
    switch (bt) {
    case CORM_BACKEND_SQLITE:
        max_params = 900;
        break;
    case CORM_BACKEND_MYSQL:
        max_params = 65535;
        break;
    case CORM_BACKEND_POSTGRES:
        max_params = 10000;
        break;
    default:
        max_params = 500;
    }

    uint8_t* bytes = (uint8_t*)records;
    int      total_affected = 0;

    bool       started_tx = false;
    corm_err_t tx_err = batch_tx_begin(db, &started_tx);
    if (tx_err != CORM_OK) {
        return tx_err;
    }

    for (int i = 0; i < count; i += max_params) {
        int           current_batch = (i + max_params > count) ? (count - i) : max_params;
        corm_strbuf_t sql;
        corm_strbuf_init(&sql);

        if (soft_delete_idx >= 0) {
            char ph[16];
            corm_dialect_placeholder_str(bt, 0, ph, sizeof(ph));
            corm_strbuf_append(&sql, "UPDATE ");
            corm_append_quoted_ident(&sql, bt, model->table_name);
            corm_strbuf_append(&sql, " SET ");
            corm_append_quoted_ident(&sql, bt, model->fields[soft_delete_idx].name);
            corm_strbuf_appendf(&sql, " = %s WHERE ", ph);
            corm_append_quoted_ident(&sql, bt, model->fields[pk_field_idx].name);
            corm_strbuf_append(&sql, " IN (");
        } else {
            corm_strbuf_append(&sql, "DELETE FROM ");
            corm_append_quoted_ident(&sql, bt, model->table_name);
            corm_strbuf_append(&sql, " WHERE ");
            corm_append_quoted_ident(&sql, bt, model->fields[pk_field_idx].name);
            corm_strbuf_append(&sql, " IN (");
        }

        int           total_binds = current_batch + (soft_delete_idx >= 0 ? 1 : 0);
        corm_value_t* params =
            (corm_value_t*)corm_calloc((size_t)total_binds, sizeof(corm_value_t));
        if (!params) {
            corm_strbuf_free(&sql);
            if (started_tx) {
                corm_rollback(db);
            }
            if (affected_count) {
                *affected_count = total_affected;
            }
            return CORM_ERR_NOMEM;
        }

        int param_idx = 0;
        if (soft_delete_idx >= 0) {
            params[param_idx++] =
                (corm_value_t){.type = CORM_STRING, .is_null = false, .v.s = "deleted"};
        }

        for (int r = 0; r < current_batch; r++) {
            if (r > 0) {
                corm_strbuf_append(&sql, ", ");
            }
            char ph_buf[16];
            corm_dialect_placeholder_str(bt, param_idx, ph_buf, sizeof(ph_buf));
            corm_strbuf_append(&sql, ph_buf);

            void* rec = bytes + (i + r) * model->struct_size;
            params[param_idx++] = corm_field_get_value(rec, &model->fields[pk_field_idx]);
        }
        corm_strbuf_append(&sql, ")");

        pthread_mutex_lock(&db->backend_lock);
        int        got_affected = 0;
        corm_err_t err;
        if (db->backend->exec2 != NULL) {
            err = db->backend->exec2(
                db, corm_strbuf_cstr(&sql), params, param_idx, NULL, &got_affected);
        } else {
            err = db->backend->exec(db, corm_strbuf_cstr(&sql), params, param_idx);
            if (err == CORM_OK) {
                got_affected = db->backend->rows_affected(db);
            }
        }
        corm_strbuf_free(&sql);
        corm_free(params);

        if (err != CORM_OK) {
            pthread_mutex_unlock(&db->backend_lock);
            if (started_tx) {
                corm_rollback(db);
            }
            if (affected_count) {
                *affected_count = total_affected;
            }
            return err;
        }
        total_affected += got_affected;
        pthread_mutex_unlock(&db->backend_lock);
    }

    if (started_tx) {
        corm_err_t cerr = corm_commit(db);
        if (cerr != CORM_OK) {
            if (affected_count) {
                *affected_count = total_affected;
            }
            return cerr;
        }
    }
    if (affected_count) {
        *affected_count = total_affected;
    }
    corm_cache_on_table_write(db, model->table_name);
    return CORM_OK;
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
        void*         rec = bytes + i * model->struct_size;
        corm_query_t* q = corm_query_new(db, model);
        if (!q) {
            if (started_tx) {
                corm_rollback(db);
            }
            if (affected_count) {
                *affected_count = total_affected;
            }
            return CORM_ERR_NOMEM;
        }

        if (!is_delete) {
            for (int j = 0; j < model->field_count; j++) {
                corm_field_t* f = &model->fields[j];
                if (f->flags & CORM_FLAG_PRIMARY) {
                    continue;
                }
                corm_value_t val = corm_field_get_value(rec, f);
                corm_query_set(q, f->name, val);
            }
        } else if (soft_delete_idx >= 0) {
            corm_value_t ts = {.type = CORM_STRING, .is_null = false, .v.s = "deleted"};
            corm_query_set(q, model->fields[soft_delete_idx].name, ts);
        }

        if (db->backend->update_query != NULL || db->backend->delete_query != NULL) {
            corm_expr_t* where_expr = NULL;
            for (int k = 0; k < pk_count; k++) {
                corm_value_t pk_val = corm_field_get_value(rec, &model->fields[pk_fields[k]]);
                corm_expr_t* eq = corm_expr_eq(corm_expr_column(model->fields[pk_fields[k]].name),
                                               batch_expr_from_value(&pk_val));
                if (!eq) {
                    corm_expr_free(where_expr);
                    where_expr = NULL;
                    break;
                }
                corm_expr_t* next_expr = where_expr ? corm_expr_and(where_expr, eq) : eq;
                if (!next_expr) {
                    where_expr = NULL;
                    break;
                }
                where_expr = next_expr;
            }
            if (!where_expr) {
                corm_query_free(q);
                global_err = CORM_ERR_NOMEM;
                break;
            }
            corm_query_where_expr(q, where_expr);
        } else {
            corm_strbuf_t where;
            corm_strbuf_init(&where);
            corm_err_t werr = CORM_OK;
            for (int k = 0; k < pk_count; k++) {
                if (k > 0) {
                    werr = corm_strbuf_append(&where, " AND ");
                    if (werr != CORM_OK) {
                        break;
                    }
                }
                werr = corm_append_quoted_ident(
                    &where, db->backend->type, model->fields[pk_fields[k]].name);
                if (werr != CORM_OK) {
                    break;
                }
                werr = corm_strbuf_append(&where, " = ?");
                if (werr != CORM_OK) {
                    break;
                }
            }
            if (werr != CORM_OK || where.len == 0) {
                corm_strbuf_free(&where);
                corm_query_free(q);
                global_err = (werr != CORM_OK) ? werr : CORM_ERR_NOMEM;
                break;
            }
            corm_query_where(q, corm_strbuf_cstr(&where));
            corm_strbuf_free(&where);

            for (int k = 0; k < pk_count; k++) {
                corm_value_t pk_val = corm_field_get_value(rec, &model->fields[pk_fields[k]]);
                corm_query_bind(q, pk_val);
            }
        }
        if (q->build_err != CORM_OK) {
            corm_err_t berr = q->build_err;
            corm_query_free(q);
            global_err = berr;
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
        }
    } else if (started_tx) {
        global_err = corm_commit(db);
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

    return corm_batch_op_common(db,
                                model,
                                records,
                                count,
                                affected_count,
                                soft_delete_idx >= 0 ? corm_update_internal : corm_delete_internal,
                                true,
                                soft_delete_idx);
}
