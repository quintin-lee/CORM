/**
 * @file oracle_query.c
 * @brief ODPI-C parameter binding, DML execution (with RETURNING INTO), and result-set fetching.
 */
#ifndef __APPLE__
#define _POSIX_C_SOURCE 200809L
#endif

#include "backend/oracle/oracle_internal.h"
#include "corm/corm.h"
#include "internal/corm_internal.h"

#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef CORM_HAVE_ORACLE

/* ── ODPI-C Error & Binding Helpers ── */

corm_err_t
corm_oracle_set_dpi_error(corm_t* db, dpiContext* ctx, const char* fallback_msg)
{
    if (!db) {
        return CORM_ERR_BACKEND;
    }
    if (ctx) {
        dpiErrorInfo ei;
        memset(&ei, 0, sizeof(ei));
        dpiContext_getError(ctx, &ei);
        if (ei.message && ei.messageLength > 0) {
            corm_err_t mapped = corm_map_oracle_error(ei.code);
            corm_set_error(db,
                           mapped,
                           "Oracle error (ORA-%05d): %.*s",
                           ei.code,
                           (int)ei.messageLength,
                           ei.message);
            db->os_errno = ei.code;
            return mapped;
        }
    }
    corm_set_error(db, CORM_ERR_BACKEND, "%s", fallback_msg ? fallback_msg : "Oracle error");
    return CORM_ERR_BACKEND;
}

static void
oracle_free_row_cells(corm_value_t* row, uint32_t col_count)
{
    if (!row) {
        return;
    }
    for (uint32_t c = 0; c < col_count; c++) {
        if (row[c].is_null) {
            continue;
        }
        if (row[c].type == CORM_BLOB) {
            corm_free(row[c].v.blob.data);
        } else if (row[c].type == CORM_STRING || row[c].type == CORM_TEXT ||
                   row[c].type == CORM_JSON || row[c].type == CORM_JSONB) {
            corm_free(row[c].v.s);
        }
    }
    corm_free(row);
}

static corm_err_t
oracle_bind_blob_var(corm_t*             db,
                     corm_oracle_conn_t* oconn,
                     dpiStmt*            stmt,
                     uint32_t            pos,
                     const corm_value_t* v,
                     dpiVar**            out_var)
{
    *out_var = NULL;
    if (v->v.blob.len > (size_t)UINT32_MAX) {
        return CORM_ERR_BOUNDS;
    }
    uint32_t cap = (v->v.blob.len > 0) ? (uint32_t)v->v.blob.len : 1U;
    dpiVar*  var = NULL;
    dpiData* var_data = NULL;
    if (dpiConn_newVar(oconn->conn,
                       DPI_ORACLE_TYPE_LONG_RAW,
                       DPI_NATIVE_TYPE_BYTES,
                       1,
                       cap,
                       1,
                       0,
                       NULL,
                       &var,
                       &var_data) != DPI_SUCCESS) {
        return corm_oracle_set_dpi_error(db, oconn->ctx, "Oracle newVar for BLOB failed");
    }
    if (v->is_null) {
        var_data->isNull = 1;
    } else if (v->v.blob.len > 0 && v->v.blob.data) {
        if (dpiVar_setFromBytes(var, 0, (const char*)v->v.blob.data, (uint32_t)v->v.blob.len) !=
            DPI_SUCCESS) {
            dpiVar_release(var);
            return corm_oracle_set_dpi_error(db, oconn->ctx, "Oracle setFromBytes for BLOB failed");
        }
    } else {
        if (dpiVar_setFromBytes(var, 0, "", 0) != DPI_SUCCESS) {
            dpiVar_release(var);
            return corm_oracle_set_dpi_error(db, oconn->ctx, "Oracle empty BLOB bind failed");
        }
    }
    if (dpiStmt_bindByPos(stmt, pos, var) != DPI_SUCCESS) {
        dpiVar_release(var);
        return corm_oracle_set_dpi_error(db, oconn->ctx, "Oracle bindByPos for BLOB failed");
    }
    *out_var = var;
    return CORM_OK;
}

static corm_err_t
oracle_bind_one(corm_t*             db,
                corm_oracle_conn_t* oconn,
                dpiStmt*            stmt,
                uint32_t            pos,
                const corm_value_t* v,
                dpiVar**            out_var)
{
    *out_var = NULL;
    corm_err_t bcheck = corm_validate_param_bounds(CORM_BACKEND_ORACLE, v);
    if (bcheck != CORM_OK) {
        corm_set_error(db, bcheck, "Oracle bind parameter %u exceeds bounds", pos);
        return bcheck;
    }
    if (v->type == CORM_BLOB) {
        return oracle_bind_blob_var(db, oconn, stmt, pos, v, out_var);
    }

    dpiData data;
    memset(&data, 0, sizeof(data));
    dpiNativeTypeNum native_type = DPI_NATIVE_TYPE_BYTES;

    if (v->is_null) {
        data.isNull = 1;
        switch (v->type) {
        case CORM_INT:
        case CORM_INT64:
        case CORM_BOOL:
            native_type = DPI_NATIVE_TYPE_INT64;
            break;
        case CORM_FLOAT:
            native_type = DPI_NATIVE_TYPE_FLOAT;
            break;
        case CORM_DOUBLE:
            native_type = DPI_NATIVE_TYPE_DOUBLE;
            break;
        case CORM_DATETIME:
            native_type = DPI_NATIVE_TYPE_TIMESTAMP;
            break;
        default:
            native_type = DPI_NATIVE_TYPE_BYTES;
            break;
        }
    } else {
        data.isNull = 0;
        switch (v->type) {
        case CORM_INT:
        case CORM_INT64:
            native_type = DPI_NATIVE_TYPE_INT64;
            data.value.asInt64 = v->v.i;
            break;
        case CORM_BOOL:
            native_type = DPI_NATIVE_TYPE_INT64;
            data.value.asInt64 = v->v.b ? 1 : 0;
            break;
        case CORM_FLOAT:
            if (!isfinite(v->v.f)) {
                return CORM_ERR_TYPE;
            }
            native_type = DPI_NATIVE_TYPE_FLOAT;
            data.value.asFloat = (float)v->v.f;
            break;
        case CORM_DOUBLE:
            if (!isfinite(v->v.f)) {
                return CORM_ERR_TYPE;
            }
            native_type = DPI_NATIVE_TYPE_DOUBLE;
            data.value.asDouble = v->v.f;
            break;
        case CORM_DATETIME: {
            struct tm tm_utc;
            time_t    t = (time_t)v->v.i;
            if (!gmtime_r(&t, &tm_utc)) {
                return CORM_ERR_TYPE;
            }
            native_type = DPI_NATIVE_TYPE_TIMESTAMP;
            data.value.asTimestamp.year = (int16_t)(tm_utc.tm_year + 1900);
            data.value.asTimestamp.month = (uint8_t)(tm_utc.tm_mon + 1);
            data.value.asTimestamp.day = (uint8_t)tm_utc.tm_mday;
            data.value.asTimestamp.hour = (uint8_t)tm_utc.tm_hour;
            data.value.asTimestamp.minute = (uint8_t)tm_utc.tm_min;
            data.value.asTimestamp.second = (uint8_t)tm_utc.tm_sec;
            data.value.asTimestamp.fsecond = 0;
            break;
        }
        case CORM_STRING:
        case CORM_TEXT:
        case CORM_JSON:
        case CORM_JSONB:
        default: {
            const char* s = v->v.s ? v->v.s : "";
            native_type = DPI_NATIVE_TYPE_BYTES;
            data.value.asBytes.ptr = (char*)s;
            data.value.asBytes.length = (uint32_t)strlen(s);
            break;
        }
        }
    }

    if (dpiStmt_bindValueByPos(stmt, pos, native_type, &data) != DPI_SUCCESS) {
        return corm_oracle_set_dpi_error(db, oconn->ctx, "Oracle bindValueByPos failed");
    }
    return CORM_OK;
}

static void
oracle_release_vars(dpiVar** vars, int count)
{
    if (!vars) {
        return;
    }
    for (int i = 0; i < count; i++) {
        if (vars[i]) {
            dpiVar_release(vars[i]);
        }
    }
    corm_free(vars);
}

static corm_err_t
oracle_bind_params(corm_t*             db,
                   corm_oracle_conn_t* oconn,
                   dpiStmt*            stmt,
                   corm_value_t*       params,
                   int                 param_count,
                   dpiVar***           out_vars,
                   int*                out_var_count)
{
    *out_vars = NULL;
    *out_var_count = 0;
    if (param_count < 0) {
        return CORM_ERR_BOUNDS;
    }
    if (param_count == 0) {
        return CORM_OK;
    }
    if (!params) {
        return CORM_ERR_NULL;
    }
    dpiVar** vars = (dpiVar**)corm_calloc((size_t)param_count, sizeof(dpiVar*));
    if (!vars) {
        return CORM_ERR_NOMEM;
    }
    for (int i = 0; i < param_count; i++) {
        dpiVar*    bvar = NULL;
        corm_err_t err = oracle_bind_one(db, oconn, stmt, (uint32_t)(i + 1), &params[i], &bvar);
        vars[i] = bvar;
        if (err != CORM_OK) {
            oracle_release_vars(vars, param_count);
            return err;
        }
    }
    *out_vars = vars;
    *out_var_count = param_count;
    return CORM_OK;
}

static corm_err_t
oracle_read_lob_cell(corm_t*             db,
                     corm_oracle_conn_t* oconn,
                     dpiLob*             lob,
                     corm_field_type_t   mapped,
                     corm_value_t*       cell)
{
    uint64_t lob_size = 0;
    if (dpiLob_getSize(lob, &lob_size) != DPI_SUCCESS) {
        return corm_oracle_set_dpi_error(db, oconn->ctx, "Oracle dpiLob_getSize failed");
    }
    uint64_t buf_size = 0;
    if (dpiLob_getBufferSize(lob, lob_size, &buf_size) != DPI_SUCCESS) {
        return corm_oracle_set_dpi_error(db, oconn->ctx, "Oracle dpiLob_getBufferSize failed");
    }
    if (buf_size > (uint64_t)(SIZE_MAX - 1)) {
        return CORM_ERR_BOUNDS;
    }
    char* buf = (char*)corm_malloc((size_t)buf_size + 1);
    if (!buf) {
        return CORM_ERR_NOMEM;
    }
    uint64_t bytes_read = buf_size;
    if (lob_size > 0 && dpiLob_readBytes(lob, 1, lob_size, buf, &bytes_read) != DPI_SUCCESS) {
        corm_free(buf);
        return corm_oracle_set_dpi_error(db, oconn->ctx, "Oracle dpiLob_readBytes failed");
    }
    buf[bytes_read] = '\0';

    if (mapped == CORM_BLOB) {
        cell->type = CORM_BLOB;
        cell->v.blob.data = (uint8_t*)buf;
        cell->v.blob.len = (size_t)bytes_read;
    } else if (mapped == CORM_JSON || mapped == CORM_JSONB) {
        cell->type = mapped;
        cell->v.s = buf;
    } else {
        cell->type = CORM_TEXT;
        cell->v.s = buf;
    }
    cell->is_null = false;
    return CORM_OK;
}

static corm_err_t
oracle_decode_cell(corm_t*             db,
                   corm_oracle_conn_t* oconn,
                   dpiStmt*            stmt,
                   uint32_t            col_pos,
                   const dpiQueryInfo* qinfo,
                   corm_value_t*       cell)
{
    dpiNativeTypeNum native_type = 0;
    dpiData*         data = NULL;
    if (dpiStmt_getQueryValue(stmt, col_pos, &native_type, &data) != DPI_SUCCESS) {
        return corm_oracle_set_dpi_error(db, oconn->ctx, "Oracle getQueryValue failed");
    }

    corm_field_type_t mapped =
        corm_oracle_type_to_corm(qinfo->typeInfo.oracleTypeNum, qinfo->typeInfo.scale);
    cell->type = mapped;
    if (!data || data->isNull) {
        cell->is_null = true;
        return CORM_OK;
    }
    cell->is_null = false;

    switch (native_type) {
    case DPI_NATIVE_TYPE_INT64:
        cell->type = CORM_INT64;
        cell->v.i = data->value.asInt64;
        return CORM_OK;
    case DPI_NATIVE_TYPE_UINT64:
        cell->type = CORM_INT64;
        cell->v.i = (int64_t)data->value.asUint64;
        return CORM_OK;
    case DPI_NATIVE_TYPE_FLOAT:
        cell->type = CORM_FLOAT;
        cell->v.f = (double)data->value.asFloat;
        return CORM_OK;
    case DPI_NATIVE_TYPE_DOUBLE:
        if (mapped == CORM_INT64 && qinfo->typeInfo.scale == 0 &&
            data->value.asDouble == floor(data->value.asDouble) &&
            data->value.asDouble >= (double)INT64_MIN &&
            data->value.asDouble < 9223372036854775808.0) {
            cell->type = CORM_INT64;
            cell->v.i = (int64_t)data->value.asDouble;
        } else {
            cell->type = CORM_DOUBLE;
            cell->v.f = data->value.asDouble;
        }
        return CORM_OK;
    case DPI_NATIVE_TYPE_BOOLEAN:
        cell->type = CORM_BOOL;
        cell->v.b = data->value.asBoolean ? true : false;
        return CORM_OK;
    case DPI_NATIVE_TYPE_TIMESTAMP:
        cell->type = CORM_DATETIME;
        cell->v.i = corm_oracle_timestamp_to_epoch(data->value.asTimestamp.year,
                                                   data->value.asTimestamp.month,
                                                   data->value.asTimestamp.day,
                                                   data->value.asTimestamp.hour,
                                                   data->value.asTimestamp.minute,
                                                   data->value.asTimestamp.second,
                                                   data->value.asTimestamp.tzHourOffset,
                                                   data->value.asTimestamp.tzMinuteOffset);
        return CORM_OK;
    case DPI_NATIVE_TYPE_LOB: {
        corm_field_type_t lob_type =
            (qinfo->typeInfo.oracleTypeNum == DPI_ORACLE_TYPE_BLOB) ? CORM_BLOB : mapped;
        return oracle_read_lob_cell(db, oconn, data->value.asLOB, lob_type, cell);
    }
    case DPI_NATIVE_TYPE_BYTES:
    default: {
        uint32_t blen = data->value.asBytes.length;
        if (mapped == CORM_BLOB) {
            uint8_t* copy = (uint8_t*)corm_malloc((size_t)blen + 1);
            if (!copy) {
                return CORM_ERR_NOMEM;
            }
            if (blen > 0 && data->value.asBytes.ptr) {
                memcpy(copy, data->value.asBytes.ptr, blen);
            }
            copy[blen] = 0;
            cell->type = CORM_BLOB;
            cell->v.blob.data = copy;
            cell->v.blob.len = blen;
            return CORM_OK;
        }
        char* copy = (char*)corm_malloc((size_t)blen + 1);
        if (!copy) {
            return CORM_ERR_NOMEM;
        }
        if (blen > 0 && data->value.asBytes.ptr) {
            memcpy(copy, data->value.asBytes.ptr, blen);
        }
        copy[blen] = '\0';
        cell->type = (mapped == CORM_JSON || mapped == CORM_JSONB || mapped == CORM_TEXT)
                         ? mapped
                         : CORM_STRING;
        cell->v.s = copy;
        return CORM_OK;
    }
    }
}

static corm_err_t
oracle_fetch_all_rows(corm_t*             db,
                      corm_oracle_conn_t* oconn,
                      dpiStmt*            stmt,
                      const dpiQueryInfo* qinfos,
                      uint32_t            num_cols,
                      corm_value_t***     out_rows,
                      int*                out_row_count)
{
    corm_value_t** rows = NULL;
    int            row_count = 0;
    int            row_cap = 0;
    corm_err_t     err = CORM_OK;
    int            found = 0;
    uint32_t       buf_row_idx = 0;

    while (true) {
        if (dpiStmt_fetch(stmt, &found, &buf_row_idx) != DPI_SUCCESS) {
            err = corm_oracle_set_dpi_error(db, oconn->ctx, "Oracle fetch failed");
            goto cleanup;
        }
        if (!found) {
            break;
        }
        if (row_count >= row_cap) {
            if (row_cap > INT_MAX / 2) {
                err = CORM_ERR_BOUNDS;
                goto cleanup;
            }
            int            new_cap = row_cap == 0 ? 16 : row_cap * 2;
            corm_value_t** grown =
                (corm_value_t**)corm_realloc(rows, (size_t)new_cap * sizeof(corm_value_t*));
            if (!grown) {
                err = CORM_ERR_NOMEM;
                goto cleanup;
            }
            rows = grown;
            row_cap = new_cap;
        }
        corm_value_t* row =
            num_cols > 0 ? (corm_value_t*)corm_calloc(num_cols, sizeof(corm_value_t)) : NULL;
        if (num_cols > 0 && !row) {
            err = CORM_ERR_NOMEM;
            goto cleanup;
        }
        for (uint32_t c = 0; c < num_cols; c++) {
            err = oracle_decode_cell(db, oconn, stmt, c + 1, &qinfos[c], &row[c]);
            if (err != CORM_OK) {
                oracle_free_row_cells(row, c);
                goto cleanup;
            }
        }
        rows[row_count++] = row;
    }

    *out_rows = rows;
    *out_row_count = row_count;
    return CORM_OK;

cleanup:
    for (int r = 0; r < row_count; r++) {
        oracle_free_row_cells(rows[r], num_cols);
    }
    corm_free(rows);
    return err;
}

/* ── Oracle Exec & Query Implementation ── */

corm_err_t
corm_oracle_exec(corm_t* db, const char* sql, corm_value_t* params, int param_count)
{
    if (!db || !sql) {
        return CORM_ERR_NULL;
    }
    corm_oracle_conn_t* oconn = (corm_oracle_conn_t*)db->conn;
    if (!oconn || !oconn->conn) {
        return CORM_ERR_BACKEND;
    }

    dpiStmt*   stmt = NULL;
    dpiVar*    ret_var = NULL;
    dpiVar**   bind_vars = NULL;
    int        bind_var_count = 0;
    dpiData*   ret_data = NULL;
    corm_err_t err = CORM_OK;
    bool       has_ret = corm_oracle_has_returning_into(sql);

    if (dpiConn_prepareStmt(oconn->conn, 0, sql, (uint32_t)strlen(sql), NULL, 0, &stmt) !=
        DPI_SUCCESS) {
        return corm_oracle_set_dpi_error(db, oconn->ctx, "Oracle prepareStmt failed");
    }

    err = oracle_bind_params(db, oconn, stmt, params, param_count, &bind_vars, &bind_var_count);
    if (err != CORM_OK) {
        goto cleanup;
    }

    if (has_ret) {
        if (dpiConn_newVar(oconn->conn,
                           DPI_ORACLE_TYPE_NUMBER,
                           DPI_NATIVE_TYPE_INT64,
                           1,
                           0,
                           0,
                           0,
                           NULL,
                           &ret_var,
                           &ret_data) != DPI_SUCCESS) {
            err = corm_oracle_set_dpi_error(db, oconn->ctx, "Oracle newVar for RETURNING failed");
            goto cleanup;
        }
        if (dpiStmt_bindByPos(stmt, (uint32_t)(param_count + 1), ret_var) != DPI_SUCCESS) {
            err =
                corm_oracle_set_dpi_error(db, oconn->ctx, "Oracle bindByPos for RETURNING failed");
            goto cleanup;
        }
    }

    dpiExecMode mode = oconn->in_tx ? DPI_MODE_EXEC_DEFAULT : DPI_MODE_EXEC_COMMIT_ON_SUCCESS;
    uint32_t    num_cols = 0;
    if (dpiStmt_execute(stmt, mode, &num_cols) != DPI_SUCCESS) {
        err = corm_oracle_set_dpi_error(db, oconn->ctx, "Oracle execute failed");
        goto cleanup;
    }

    uint64_t row_count = 0;
    if (dpiStmt_getRowCount(stmt, &row_count) == DPI_SUCCESS) {
        db->rows_affected_val = (row_count > (uint64_t)INT_MAX) ? INT_MAX : (int)row_count;
    } else {
        db->rows_affected_val = 0;
    }

    db->last_insert_id_val = 0;
    if (has_ret && ret_var) {
        uint32_t num_returned = 0;
        dpiData* out_vals = NULL;
        if (dpiVar_getReturnedData(ret_var, 0, &num_returned, &out_vals) == DPI_SUCCESS &&
            num_returned > 0 && out_vals && !out_vals[0].isNull) {
            db->last_insert_id_val = out_vals[0].value.asInt64;
        }
    }

cleanup:
    oracle_release_vars(bind_vars, bind_var_count);
    if (ret_var) {
        dpiVar_release(ret_var);
    }
    if (stmt) {
        dpiStmt_release(stmt);
    }
    return err;
}

corm_err_t
corm_oracle_query(
    corm_t* db, const char* sql, corm_value_t* params, int param_count, corm_result_t** out)
{
    if (!db || !sql || !out) {
        return CORM_ERR_NULL;
    }
    *out = NULL;
    corm_oracle_conn_t* oconn = (corm_oracle_conn_t*)db->conn;
    if (!oconn || !oconn->conn) {
        return CORM_ERR_BACKEND;
    }

    dpiStmt*       stmt = NULL;
    dpiVar**       bind_vars = NULL;
    int            bind_var_count = 0;
    dpiQueryInfo*  qinfos = NULL;
    corm_result_t* res = NULL;
    corm_value_t** rows = NULL;
    int            row_count = 0;
    corm_err_t     err = CORM_OK;
    uint32_t       num_cols = 0;

    if (dpiConn_prepareStmt(oconn->conn, 0, sql, (uint32_t)strlen(sql), NULL, 0, &stmt) !=
        DPI_SUCCESS) {
        return corm_oracle_set_dpi_error(db, oconn->ctx, "Oracle prepareStmt failed");
    }

    err = oracle_bind_params(db, oconn, stmt, params, param_count, &bind_vars, &bind_var_count);
    if (err != CORM_OK) {
        goto cleanup;
    }

    if (dpiStmt_execute(stmt, DPI_MODE_EXEC_DEFAULT, &num_cols) != DPI_SUCCESS) {
        err = corm_oracle_set_dpi_error(db, oconn->ctx, "Oracle query execute failed");
        goto cleanup;
    }

    if (num_cols > (uint32_t)INT_MAX) {
        err = CORM_ERR_BOUNDS;
        goto cleanup;
    }

    res = corm_result_new((int)num_cols, 0);
    if (!res) {
        err = CORM_ERR_NOMEM;
        goto cleanup;
    }

    if (num_cols > 0) {
        qinfos = (dpiQueryInfo*)corm_calloc(num_cols, sizeof(dpiQueryInfo));
        if (!qinfos) {
            err = CORM_ERR_NOMEM;
            goto cleanup;
        }
        for (uint32_t c = 0; c < num_cols; c++) {
            if (dpiStmt_getQueryInfo(stmt, c + 1, &qinfos[c]) != DPI_SUCCESS) {
                err = corm_oracle_set_dpi_error(db, oconn->ctx, "Oracle getQueryInfo failed");
                goto cleanup;
            }
            char* cname = (char*)corm_malloc((size_t)qinfos[c].nameLength + 1);
            if (!cname) {
                err = CORM_ERR_NOMEM;
                goto cleanup;
            }
            memcpy(cname, qinfos[c].name, qinfos[c].nameLength);
            cname[qinfos[c].nameLength] = '\0';
            res->column_names[c] = cname;
            res->column_types[c] = corm_oracle_type_to_corm(qinfos[c].typeInfo.oracleTypeNum,
                                                            qinfos[c].typeInfo.scale);
            /* Fetch NUMBER(<=19, 0) via DPI_NATIVE_TYPE_INT64 to avoid double 53-bit truncation */
            if (qinfos[c].typeInfo.oracleTypeNum == DPI_ORACLE_TYPE_NUMBER &&
                qinfos[c].typeInfo.scale == 0 && qinfos[c].typeInfo.precision > 0 &&
                qinfos[c].typeInfo.precision <= 19) {
                (void)dpiStmt_defineValue(
                    stmt, c + 1, DPI_ORACLE_TYPE_NUMBER, DPI_NATIVE_TYPE_INT64, 0, 0, NULL);
            }
        }
    }

    err = oracle_fetch_all_rows(db, oconn, stmt, qinfos, num_cols, &rows, &row_count);
    if (err != CORM_OK) {
        goto cleanup;
    }
    res->rows = rows;
    res->row_count = row_count;
    rows = NULL;
    *out = res;
    res = NULL;

cleanup:
    oracle_release_vars(bind_vars, bind_var_count);
    corm_free(qinfos);
    if (rows) {
        for (int r = 0; r < row_count; r++) {
            oracle_free_row_cells(rows[r], num_cols);
        }
        corm_free(rows);
    }
    if (res) {
        corm_result_release(res);
    }
    if (stmt) {
        dpiStmt_release(stmt);
    }
    return err;
}

#endif /* CORM_HAVE_ORACLE */
