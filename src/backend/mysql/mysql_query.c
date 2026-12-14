/**
 * @file mysql_query.c
 * @brief MySQL prepared statement parameter binding and result-buffer fetching.
 */
#include <inttypes.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mysql_internal.h"

/* Every declaration below is behind #ifdef CORM_HAVE_MYSQL, so this TU is empty
 * when the driver is disabled; the assertion keeps it a valid C11
 * translation unit without emitting a symbol. */
#if !defined(CORM_HAVE_MYSQL)
_Static_assert(1, "mysql_query has no symbols without CORM_HAVE_MYSQL");
#endif

#ifdef CORM_HAVE_MYSQL

/* ── MySQL Query Helpers ── */

/* Map a MYSQL_FIELD metadata descriptor to corm_field_type_t */
static corm_field_type_t
mysql_field_to_corm_type(const MYSQL_FIELD* field)
{
    if (!field) {
        return CORM_TEXT;
    }
    return corm_mysql_wire_type_to_corm((int)field->type, field->charsetnr);
}

/* Query using MySQL's simple (non-param) API */
static corm_err_t
mysql_simple_query(corm_t* db, MYSQL* handle, corm_result_t** out)
{
    MYSQL_RES* mysql_res = mysql_store_result(handle);
    if (!mysql_res) {
        if (mysql_field_count(handle) != 0 || mysql_errno(handle) != 0) {
            corm_set_err_msg(db, "%s", mysql_error(handle));
            *out = NULL;
            return CORM_ERR_BACKEND;
        }
        *out = NULL;
        return CORM_OK;
    }

    unsigned int raw_cols = mysql_num_fields(mysql_res);
    MYSQL_FIELD* fields = mysql_fetch_fields(mysql_res);
    if (raw_cols == 0 || raw_cols > (unsigned int)INT_MAX || !fields) {
        mysql_free_result(mysql_res);
        *out = NULL;
        return raw_cols == 0 ? CORM_OK : CORM_ERR_BOUNDS;
    }
    my_ulonglong raw_rows = mysql_num_rows(mysql_res);
    if (raw_rows > (my_ulonglong)INT_MAX) {
        mysql_free_result(mysql_res);
        return CORM_ERR_BOUNDS;
    }
    int col_count = (int)raw_cols;
    int row_count = (int)raw_rows;

    corm_result_t* res = corm_result_new(col_count, row_count);
    if (!res) {
        mysql_free_result(mysql_res);
        return CORM_ERR_NOMEM;
    }
    for (int i = 0; i < col_count; i++) {
        res->column_names[i] = corm_strdup(fields[i].name ? fields[i].name : "");
        if (!res->column_names[i]) {
            mysql_free_result(mysql_res);
            corm_result_release(res);
            return CORM_ERR_NOMEM;
        }
        res->column_types[i] = mysql_field_to_corm_type(&fields[i]);
    }

    MYSQL_ROW row;
    int       r = 0;
    while (r < row_count && (row = mysql_fetch_row(mysql_res))) {
        unsigned long* lengths = mysql_fetch_lengths(mysql_res);
        for (int i = 0; i < col_count; i++) {
            corm_value_t* v = &res->rows[r][i];
            v->type = res->column_types[i];
            if (row[i] == NULL) {
                v->is_null = true;
                continue;
            }
            switch (v->type) {
            case CORM_INT64:
                v->v.i = strtoll(row[i], NULL, 10);
                break;
            case CORM_DOUBLE:
                v->v.f = corm_parse_double_c(row[i], NULL);
                break;
            case CORM_TEXT:
            case CORM_JSON:
                v->v.s = corm_strdup(row[i]);
                if (!v->v.s) {
                    mysql_free_result(mysql_res);
                    corm_result_release(res);
                    return CORM_ERR_NOMEM;
                }
                break;
            case CORM_DATETIME:
                v->v.i = corm_datetime_from_iso(row[i], NULL);
                break;
            case CORM_BLOB:
                if (lengths && lengths[i] > 0) {
                    v->v.blob.data = corm_malloc(lengths[i]);
                    if (!v->v.blob.data) {
                        mysql_free_result(mysql_res);
                        corm_result_release(res);
                        return CORM_ERR_NOMEM;
                    }
                    memcpy(v->v.blob.data, row[i], lengths[i]);
                    v->v.blob.len = lengths[i];
                } else {
                    v->v.blob.data = NULL;
                    v->v.blob.len = 0;
                }
                break;
            default:
                v->v.s = corm_strdup(row[i]);
                if (!v->v.s) {
                    mysql_free_result(mysql_res);
                    corm_result_release(res);
                    return CORM_ERR_NOMEM;
                }
                v->type = CORM_TEXT;
                break;
            }
        }
        r++;
    }
    if (mysql_errno(handle) != 0) {
        corm_set_err_msg(db, "%s", mysql_error(handle));
        mysql_free_result(mysql_res);
        corm_result_release(res);
        return CORM_ERR_BACKEND;
    }

    mysql_free_result(mysql_res);
    *out = res;
    return CORM_OK;
}

static void
mysql_result_bind_spec(corm_field_type_t      type,
                       enum enum_field_types* out_type,
                       unsigned long*         out_len)
{
    switch (type) {
    case CORM_INT64:
        *out_type = MYSQL_TYPE_LONGLONG;
        *out_len = sizeof(long long);
        break;
    case CORM_DOUBLE:
        *out_type = MYSQL_TYPE_DOUBLE;
        *out_len = sizeof(double);
        break;
    case CORM_BLOB:
        *out_type = MYSQL_TYPE_BLOB;
        *out_len = CORM_MYSQL_STMT_BUF_CAP;
        break;
    default:
        *out_type = MYSQL_TYPE_STRING;
        *out_len = CORM_MYSQL_STMT_BUF_CAP;
        break;
    }
}

/* Bind output MYSQL_BIND buffers on `entry`, reusing cached buffers when layout matches. */
static corm_err_t
mysql_stmt_bind_result_buffers(corm_mysql_stmt_entry_t* entry,
                               const corm_result_t*     res,
                               int                      col_count)
{
    if (entry->res_bound && entry->res_cols == col_count) {
        bool layout_match = true;
        for (int i = 0; i < col_count; i++) {
            enum enum_field_types want_type;
            unsigned long         want_len = 0;
            mysql_result_bind_spec(res->column_types[i], &want_type, &want_len);
            if (entry->res_bind[i].buffer_type != want_type) {
                layout_match = false;
                break;
            }
        }
        if (layout_match) {
            memset(entry->res_is_null, 0, (size_t)col_count * sizeof(*entry->res_is_null));
            memset(entry->res_lengths, 0, (size_t)col_count * sizeof(*entry->res_lengths));
            memset(entry->res_errors, 0, (size_t)col_count * sizeof(*entry->res_errors));
            return mysql_stmt_bind_result(entry->stmt, entry->res_bind) == 0 ? CORM_OK
                                                                             : CORM_ERR_BACKEND;
        }
    }

    MYSQL_BIND*     new_bind = (MYSQL_BIND*)calloc((size_t)col_count, sizeof(MYSQL_BIND));
    corm_my_bool_t* new_is_null =
        (corm_my_bool_t*)calloc((size_t)col_count, sizeof(corm_my_bool_t));
    unsigned long*  new_lengths = (unsigned long*)calloc((size_t)col_count, sizeof(unsigned long));
    corm_my_bool_t* new_errors = (corm_my_bool_t*)calloc((size_t)col_count, sizeof(corm_my_bool_t));
    char**          new_buffers = (char**)calloc((size_t)col_count, sizeof(char*));
    unsigned long*  new_buf_lens = (unsigned long*)calloc((size_t)col_count, sizeof(unsigned long));

    if (!new_bind || !new_is_null || !new_lengths || !new_errors || !new_buffers || !new_buf_lens) {
        free(new_bind);
        free(new_is_null);
        free(new_lengths);
        free(new_errors);
        free(new_buffers);
        free(new_buf_lens);
        return CORM_ERR_NOMEM;
    }

    bool alloc_ok = true;
    for (int i = 0; i < col_count; i++) {
        enum enum_field_types btype;
        mysql_result_bind_spec(res->column_types[i], &btype, &new_buf_lens[i]);
        new_buffers[i] = (char*)calloc(1, new_buf_lens[i]);
        if (!new_buffers[i]) {
            alloc_ok = false;
            break;
        }
        new_bind[i].buffer_type = btype;
        new_bind[i].is_null = &new_is_null[i];
        new_bind[i].length = &new_lengths[i];
        new_bind[i].error = &new_errors[i];
        new_bind[i].buffer = new_buffers[i];
        new_bind[i].buffer_length = new_buf_lens[i];
    }

    if (!alloc_ok || mysql_stmt_bind_result(entry->stmt, new_bind) != 0) {
        free(new_bind);
        free(new_is_null);
        free(new_lengths);
        free(new_errors);
        for (int i = 0; i < col_count; i++) {
            free(new_buffers[i]);
        }
        free(new_buffers);
        free(new_buf_lens);
        return alloc_ok ? CORM_ERR_BACKEND : CORM_ERR_NOMEM;
    }

    corm_mysql_stmt_free_result_buffers(entry);
    entry->res_bind = new_bind;
    entry->res_is_null = new_is_null;
    entry->res_lengths = new_lengths;
    entry->res_errors = new_errors;
    entry->res_buffers = new_buffers;
    entry->res_buf_lens = new_buf_lens;
    entry->res_cols = col_count;
    entry->res_bound = true;
    return CORM_OK;
}

static corm_err_t
mysql_stmt_read_blob_cell(corm_t*                  db,
                          MYSQL_STMT*              stmt,
                          corm_mysql_stmt_entry_t* entry,
                          int                      col,
                          unsigned long            actual_len,
                          corm_value_t*            v)
{
    if (actual_len == 0) {
        v->v.blob.data = NULL;
        v->v.blob.len = 0;
        return CORM_OK;
    }
    v->v.blob.data = corm_malloc((size_t)actual_len);
    if (!v->v.blob.data) {
        return CORM_ERR_NOMEM;
    }
    if (actual_len > entry->res_buf_lens[col]) {
        MYSQL_BIND     refetch = {0};
        unsigned long  dummy_len = 0;
        corm_my_bool_t dummy_null = 0;
        corm_my_bool_t dummy_err = 0;
        refetch.buffer_type = MYSQL_TYPE_BLOB;
        refetch.buffer = v->v.blob.data;
        refetch.buffer_length = actual_len;
        refetch.length = &dummy_len;
        refetch.is_null = &dummy_null;
        refetch.error = &dummy_err;
        if (mysql_stmt_fetch_column(stmt, &refetch, (unsigned int)col, 0) != 0) {
            corm_free(v->v.blob.data);
            v->v.blob.data = NULL;
            corm_set_err_msg(db, "%s", mysql_stmt_error(stmt));
            return CORM_ERR_BACKEND;
        }
    } else {
        memcpy(v->v.blob.data, entry->res_buffers[col], (size_t)actual_len);
    }
    v->v.blob.len = (size_t)actual_len;
    return CORM_OK;
}

static corm_err_t
mysql_stmt_read_text_cell(corm_t*                  db,
                          MYSQL_STMT*              stmt,
                          corm_mysql_stmt_entry_t* entry,
                          int                      col,
                          unsigned long            actual_len,
                          corm_value_t*            v)
{
    char* str_val = NULL;
    if (actual_len >= entry->res_buf_lens[col]) {
        if (actual_len >= (unsigned long)SIZE_MAX) {
            return CORM_ERR_BOUNDS;
        }
        str_val = (char*)corm_malloc((size_t)actual_len + 1);
        if (!str_val) {
            return CORM_ERR_NOMEM;
        }
        MYSQL_BIND     refetch = {0};
        unsigned long  dummy_len = 0;
        corm_my_bool_t dummy_null = 0;
        corm_my_bool_t dummy_err = 0;
        refetch.buffer_type = MYSQL_TYPE_STRING;
        refetch.buffer = str_val;
        refetch.buffer_length = actual_len + 1;
        refetch.length = &dummy_len;
        refetch.is_null = &dummy_null;
        refetch.error = &dummy_err;
        if (mysql_stmt_fetch_column(stmt, &refetch, (unsigned int)col, 0) != 0) {
            corm_free(str_val);
            corm_set_err_msg(db, "%s", mysql_stmt_error(stmt));
            return CORM_ERR_BACKEND;
        }
        str_val[actual_len] = '\0';
    } else {
        entry->res_buffers[col][actual_len] = '\0';
        str_val = corm_strdup(entry->res_buffers[col]);
        if (!str_val) {
            return CORM_ERR_NOMEM;
        }
    }
    if (v->type == CORM_DATETIME) {
        v->v.i = corm_datetime_from_iso(str_val, NULL);
        corm_free(str_val);
    } else {
        if (v->type != CORM_TEXT && v->type != CORM_JSON) {
            v->type = CORM_TEXT;
        }
        v->v.s = str_val;
    }
    return CORM_OK;
}

static corm_err_t
mysql_stmt_read_cell(
    corm_t* db, MYSQL_STMT* stmt, corm_mysql_stmt_entry_t* entry, int col, corm_value_t* v)
{
    if (entry->res_is_null[col]) {
        v->is_null = true;
        return CORM_OK;
    }
    unsigned long actual_len = entry->res_lengths[col];
    switch (v->type) {
    case CORM_INT64:
        v->v.i = *(long long*)entry->res_buffers[col];
        return CORM_OK;
    case CORM_DOUBLE:
        v->v.f = *(double*)entry->res_buffers[col];
        return CORM_OK;
    case CORM_BLOB:
        return mysql_stmt_read_blob_cell(db, stmt, entry, col, actual_len, v);
    case CORM_TEXT:
    case CORM_JSON:
    case CORM_DATETIME:
    default:
        return mysql_stmt_read_text_cell(db, stmt, entry, col, actual_len, v);
    }
}

static corm_err_t
mysql_stmt_fetch_rows(corm_t*                  db,
                      MYSQL_STMT*              stmt,
                      corm_mysql_stmt_entry_t* entry,
                      corm_result_t*           res,
                      int                      col_count,
                      int                      row_count)
{
    int        r = 0;
    int        fetch_rc = 0;
    corm_err_t row_err = CORM_OK;

    while (r < row_count &&
           ((fetch_rc = mysql_stmt_fetch(stmt)) == 0 || fetch_rc == MYSQL_DATA_TRUNCATED)) {
        for (int i = 0; i < col_count; i++) {
            corm_value_t* v = &res->rows[r][i];
            v->type = res->column_types[i];
            row_err = mysql_stmt_read_cell(db, stmt, entry, i, v);
            if (row_err != CORM_OK) {
                return row_err;
            }
        }
        r++;
    }

    if (r < row_count && fetch_rc != MYSQL_NO_DATA) {
        corm_set_err_msg(db, "%s", mysql_stmt_error(stmt));
        return CORM_ERR_BACKEND;
    }
    return CORM_OK;
}

static corm_err_t
mysql_stmt_prepare_result(corm_t*         db,
                          MYSQL_STMT*     stmt,
                          MYSQL_RES*      meta,
                          int*            out_col_count,
                          int*            out_row_count,
                          corm_result_t** out_res)
{
    unsigned int raw_cols = mysql_num_fields(meta);
    MYSQL_FIELD* fields = mysql_fetch_fields(meta);
    if (raw_cols == 0 || raw_cols > (unsigned int)INT_MAX || !fields) {
        corm_set_err_msg(db, "Invalid MySQL prepared statement metadata");
        return CORM_ERR_BOUNDS;
    }
    int col_count = (int)raw_cols;

    my_ulonglong raw_rows = mysql_stmt_num_rows(stmt);
    if (raw_rows > (my_ulonglong)INT_MAX) {
        corm_set_err_msg(db, "MySQL result row count exceeds INT_MAX");
        return CORM_ERR_BOUNDS;
    }
    int row_count = (int)raw_rows;

    corm_result_t* res = corm_result_new(col_count, row_count);
    if (!res) {
        return CORM_ERR_NOMEM;
    }
    for (int i = 0; i < col_count; i++) {
        res->column_names[i] = corm_strdup(fields[i].name ? fields[i].name : "");
        if (!res->column_names[i]) {
            corm_result_release(res);
            return CORM_ERR_NOMEM;
        }
        res->column_types[i] = mysql_field_to_corm_type(&fields[i]);
    }
    *out_col_count = col_count;
    *out_row_count = row_count;
    *out_res = res;
    return CORM_OK;
}

static void
mysql_stmt_finish(corm_mysql_stmt_entry_t* entry, bool entry_owned)
{
    if (entry_owned) {
        corm_mysql_stmt_entry_destroy(entry);
    } else {
        mysql_stmt_reset(entry->stmt);
    }
}

static corm_err_t
mysql_stmt_record_err(corm_t* db, MYSQL_STMT* stmt, const char* sql, bool stored_result)
{
    unsigned int myerr = mysql_stmt_errno(stmt);
    db->os_errno = (int)myerr;
    corm_set_err_msg(db, "%s", mysql_stmt_error(stmt));
    if (!stored_result) {
        corm_set_err_sql(db, sql);
    }
    return corm_map_mysql_err(myerr);
}

/* Query using MySQL prepared statements (supports parameter binding) */
/* Prepare/execute parameterized `sql` via cached MYSQL_STMT and materialize `corm_result_t`. */
static corm_err_t
mysql_stmt_query(corm_t*         db,
                 MYSQL*          handle,
                 const char*     sql,
                 corm_value_t*   params,
                 int             param_count,
                 corm_result_t** out)
{
    corm_mysql_stmt_entry_t* entry = NULL;
    bool                     entry_owned = false;
    corm_err_t err = corm_mysql_get_or_prepare_stmt(db, handle, sql, &entry, &entry_owned);
    if (err != CORM_OK || !entry) {
        return err != CORM_OK ? err : CORM_ERR_BACKEND;
    }
    MYSQL_STMT*   stmt = entry->stmt;
    unsigned long expected = mysql_stmt_param_count(stmt);
    if (corm_mysql_check_param_count(expected, param_count) != CORM_OK) {
        corm_set_err_msg(
            db, "Parameter count mismatch: expected %lu, got %d", expected, param_count);
        corm_set_err_sql(db, sql);
        if (entry_owned) {
            corm_mysql_stmt_entry_destroy(entry);
        }
        return CORM_ERR_BOUNDS;
    }

    MYSQL_BIND* bind = NULL;
    MYSQL_RES*  meta = NULL;
    bool        evict_stmt = false;
    bool        stored_result = false;
    if (param_count > 0) {
        err = corm_mysql_bind_params(params, param_count, &bind);
        if (err != CORM_OK) {
            if (entry_owned) {
                corm_mysql_stmt_entry_destroy(entry);
            }
            return err;
        }
        if (mysql_stmt_bind_param(stmt, bind) != 0) {
            evict_stmt = true;
            goto stmt_err;
        }
    }
    if (mysql_stmt_execute(stmt) != 0) {
        evict_stmt = true;
        goto stmt_err;
    }
    if (mysql_stmt_field_count(stmt) == 0) {
        db->last_insert_id_val = (int64_t)mysql_stmt_insert_id(stmt);
        db->rows_affected_val = (int)mysql_stmt_affected_rows(stmt);
        mysql_stmt_finish(entry, entry_owned);
        corm_mysql_free_bind(bind, params, param_count);
        *out = NULL;
        return CORM_OK;
    }
    if (mysql_stmt_store_result(stmt) != 0) {
        evict_stmt = true;
        goto stmt_err;
    }
    stored_result = true;

    meta = mysql_stmt_result_metadata(stmt);
    if (!meta) {
        mysql_stmt_free_result(stmt);
        mysql_stmt_finish(entry, entry_owned);
        corm_mysql_free_bind(bind, params, param_count);
        *out = NULL;
        return CORM_OK;
    }

    int            col_count = 0;
    int            row_count = 0;
    corm_result_t* res = NULL;
    err = mysql_stmt_prepare_result(db, stmt, meta, &col_count, &row_count, &res);
    if (err != CORM_OK) {
        goto cleanup_meta;
    }

    if (row_count > 0) {
        err = mysql_stmt_bind_result_buffers(entry, res, col_count);
        if (err == CORM_ERR_BACKEND) {
            corm_result_release(res);
            res = NULL;
            evict_stmt = true;
            goto stmt_err;
        }
        if (err != CORM_OK) {
            corm_result_release(res);
            goto cleanup_meta;
        }
        err = mysql_stmt_fetch_rows(db, stmt, entry, res, col_count, row_count);
        if (err != CORM_OK) {
            corm_result_release(res);
            goto cleanup_meta;
        }
    }

    mysql_free_result(meta);
    mysql_stmt_free_result(stmt);
    mysql_stmt_finish(entry, entry_owned);
    corm_mysql_free_bind(bind, params, param_count);
    *out = res;
    return CORM_OK;

stmt_err:
    err = mysql_stmt_record_err(db, stmt, sql, stored_result);
cleanup_meta:
    if (meta) {
        mysql_free_result(meta);
    }
    if (stored_result) {
        mysql_stmt_free_result(stmt);
    }
    if (entry_owned) {
        corm_mysql_stmt_entry_destroy(entry);
    } else if (evict_stmt) {
        corm_mysql_evict_or_clear_stmt(db, entry, sql);
    } else {
        mysql_stmt_reset(stmt);
    }
    corm_mysql_free_bind(bind, params, param_count);
    return err;
}

/* ── MySQL Internal Query API ── */

corm_err_t
corm_mysql_query(
    corm_t* db, const char* sql, corm_value_t* params, int param_count, corm_result_t** out)
{
    if (!db || !sql || !out) {
        return CORM_ERR_NULL;
    }
    if (param_count < 0) {
        return CORM_ERR_BOUNDS;
    }
    MYSQL* handle = (MYSQL*)db->conn;
    if (!handle) {
        return CORM_ERR_BACKEND;
    }

    if (param_count == 0 && !corm_find_next_placeholder(sql, CORM_BACKEND_MYSQL)) {
        if (mysql_query(handle, sql) != 0) {
            unsigned int myerr = mysql_errno(handle);
            db->os_errno = (int)myerr;
            corm_set_err_msg(db, "%s", mysql_error(handle));
            corm_set_err_sql(db, sql);
            return corm_map_mysql_err(myerr);
        }
        corm_err_t qerr = mysql_simple_query(db, handle, out);
        if (qerr == CORM_OK) {
            while (mysql_more_results(handle)) {
                int nrc = mysql_next_result(handle);
                if (nrc > 0) {
                    unsigned int myerr = mysql_errno(handle);
                    db->os_errno = (int)myerr;
                    corm_set_err_msg(db, "%s", mysql_error(handle));
                    qerr = corm_map_mysql_err(myerr);
                    break;
                }
                if (nrc < 0) {
                    break;
                }
                MYSQL_RES* extra = mysql_store_result(handle);
                if (extra) {
                    mysql_free_result(extra);
                } else if (mysql_field_count(handle) != 0 || mysql_errno(handle) != 0) {
                    unsigned int myerr = mysql_errno(handle);
                    db->os_errno = (int)myerr;
                    corm_set_err_msg(db, "%s", mysql_error(handle));
                    qerr = corm_map_mysql_err(myerr);
                    break;
                }
            }
            /* Snapshot after draining so multi-statement calls report the
             * final statement's stats, matching corm_mysql_exec's behavior. */
            db->last_insert_id_val = (int64_t)mysql_insert_id(handle);
            db->rows_affected_val = (int)mysql_affected_rows(handle);
        }
        if (qerr != CORM_OK) {
            corm_set_err_sql(db, sql);
        }
        return qerr;
    }

    return mysql_stmt_query(db, handle, sql, params, param_count, out);
}

#endif /* CORM_HAVE_MYSQL */
