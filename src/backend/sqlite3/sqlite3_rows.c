/**
 * @file sqlite3_rows.c
 * @brief SQLite3 row/cell fetching and type resolution (split from sqlite3.c).
 */
#include <limits.h>
#include <string.h>

#include "sqlite3_internal.h"

/* Every declaration below is behind #ifdef CORM_HAVE_SQLITE3, so this TU is empty
 * when the driver is disabled; the assertion keeps it a valid C11
 * translation unit without emitting a symbol. */
#if !defined(CORM_HAVE_SQLITE3)
_Static_assert(1, "sqlite3_rows has no symbols without CORM_HAVE_SQLITE3");
#endif

#ifdef CORM_HAVE_SQLITE3

void
corm__sqlite_free_rows(corm_value_t** rows, int row_count, int col_count)
{
    if (!rows) {
        return;
    }
    for (int r = 0; r < row_count; r++) {
        if (!rows[r]) {
            continue;
        }
        for (int c = 0; c < col_count; c++) {
            corm_value_t* v = &rows[r][c];
            if ((v->type == CORM_TEXT || v->type == CORM_STRING || v->type == CORM_JSON ||
                 v->type == CORM_JSONB) &&
                v->v.s) {
                corm_free(v->v.s);
            } else if (v->type == CORM_BLOB && v->v.blob.data) {
                corm_free(v->v.blob.data);
            }
        }
        corm_free(rows[r]);
    }
    corm_free(rows);
}

corm_field_type_t
corm__sqlite_resolve_decl_type(const char* decl)
{
    if (!decl) {
        return CORM_TEXT;
    }
    if (corm_ascii_strcasecmp(decl, "DATETIME") == 0 ||
        corm_ascii_strncasecmp(decl, "TIMESTAMP", 9) == 0) {
        return CORM_DATETIME;
    }
    if (corm_ascii_strcasecmp(decl, "JSON") == 0) {
        return CORM_JSON;
    }
    if (corm_ascii_strcasecmp(decl, "INTEGER") == 0 || corm_ascii_strcasecmp(decl, "INT") == 0 ||
        corm_ascii_strcasecmp(decl, "BIGINT") == 0 || corm_ascii_strcasecmp(decl, "BOOLEAN") == 0 ||
        corm_ascii_strcasecmp(decl, "BOOL") == 0) {
        return CORM_INT64;
    }
    if (corm_ascii_strcasecmp(decl, "REAL") == 0 || corm_ascii_strcasecmp(decl, "DOUBLE") == 0 ||
        corm_ascii_strcasecmp(decl, "FLOAT") == 0) {
        return CORM_DOUBLE;
    }
    if (corm_ascii_strcasecmp(decl, "BLOB") == 0) {
        return CORM_BLOB;
    }
    return CORM_TEXT;
}

static corm_field_type_t
sqlite_resolve_runtime_type(sqlite3_stmt* stmt, int col, int stype, bool raw_datetime_as_text)
{
    switch (stype) {
    case SQLITE_INTEGER:
        return CORM_INT64;
    case SQLITE_FLOAT:
        return CORM_DOUBLE;
    case SQLITE_BLOB:
        return CORM_BLOB;
    default: {
        const char* decl = sqlite3_column_decltype(stmt, col);
        if (decl) {
            if (!raw_datetime_as_text && (corm_ascii_strcasecmp(decl, "DATETIME") == 0 ||
                                          corm_ascii_strncasecmp(decl, "TIMESTAMP", 9) == 0)) {
                return CORM_DATETIME;
            }
            if (corm_ascii_strcasecmp(decl, "JSON") == 0) {
                return CORM_JSON;
            }
        }
        return CORM_TEXT;
    }
    }
}

static corm_err_t
sqlite_read_cell(
    sqlite3* handle, sqlite3_stmt* stmt, int col, corm_field_type_t col_type, corm_value_t* v)
{
    switch (col_type) {
    case CORM_INT64:
        v->v.i = sqlite3_column_int64(stmt, col);
        return CORM_OK;
    case CORM_DOUBLE:
        v->v.f = sqlite3_column_double(stmt, col);
        return CORM_OK;
    case CORM_TEXT:
    case CORM_JSON: {
        const char* txt = (const char*)sqlite3_column_text(stmt, col);
        if (!txt) {
            if (sqlite3_errcode(handle) == SQLITE_NOMEM) {
                return CORM_ERR_NOMEM;
            }
            v->v.s = NULL;
            return CORM_OK;
        }
        v->v.s = corm_strdup(txt);
        return v->v.s ? CORM_OK : CORM_ERR_NOMEM;
    }
    case CORM_DATETIME: {
        const char* txt = (const char*)sqlite3_column_text(stmt, col);
        if (!txt && sqlite3_errcode(handle) == SQLITE_NOMEM) {
            return CORM_ERR_NOMEM;
        }
        v->v.i = txt ? corm_datetime_from_iso(txt, NULL) : 0;
        return CORM_OK;
    }
    case CORM_BLOB: {
        const void* bdata = sqlite3_column_blob(stmt, col);
        int         n = sqlite3_column_bytes(stmt, col);
        if (n <= 0) {
            v->v.blob.data = NULL;
            v->v.blob.len = 0;
            return CORM_OK;
        }
        if (!bdata) {
            return CORM_ERR_NOMEM;
        }
        v->v.blob.data = corm_malloc((size_t)n);
        if (!v->v.blob.data) {
            return CORM_ERR_NOMEM;
        }
        memcpy(v->v.blob.data, bdata, (size_t)n);
        v->v.blob.len = (size_t)n;
        return CORM_OK;
    }
    default:
        return CORM_OK;
    }
}

static corm_err_t
sqlite_fetch_row(sqlite3*           handle,
                 sqlite3_stmt*      stmt,
                 int                col_count,
                 bool               raw_datetime_as_text,
                 corm_field_type_t* col_types,
                 bool*              col_resolved,
                 corm_value_t*      row)
{
    for (int i = 0; i < col_count; i++) {
        corm_value_t* v = &row[i];
        int           stype = sqlite3_column_type(stmt, i);
        v->is_null = (stype == SQLITE_NULL);

        corm_field_type_t cell_type = col_types[i];
        if (stype != SQLITE_NULL) {
            if (raw_datetime_as_text) {
                cell_type = sqlite_resolve_runtime_type(stmt, i, stype, true);
                if (!col_resolved[i]) {
                    col_types[i] = cell_type;
                    col_resolved[i] = true;
                }
            } else {
                if (!col_resolved[i]) {
                    col_types[i] = sqlite_resolve_runtime_type(stmt, i, stype, false);
                    col_resolved[i] = true;
                }
                cell_type = col_types[i];
            }
        }

        v->type = cell_type;
        if (v->is_null) {
            continue;
        }

        corm_err_t cerr = sqlite_read_cell(handle, stmt, i, cell_type, v);
        if (cerr != CORM_OK) {
            return cerr;
        }
    }
    return CORM_OK;
}

corm_err_t
corm__sqlite_grow_array(void** buf, int* cap, size_t elem_sz)
{
    if (*cap > INT_MAX / 2) {
        return CORM_ERR_BOUNDS;
    }
    int   new_cap = *cap * 2;
    void* tmp = corm_realloc(*buf, (size_t)new_cap * elem_sz);
    if (!tmp) {
        return CORM_ERR_NOMEM;
    }
    *buf = tmp;
    *cap = new_cap;
    return CORM_OK;
}

corm_err_t
corm__sqlite_step_query_rows(corm_t*            db,
                             sqlite3*           handle,
                             sqlite3_stmt*      stmt,
                             const char*        sql,
                             int                col_count,
                             corm_field_type_t* col_types,
                             bool*              col_resolved,
                             corm_value_t***    out_rows,
                             int*               out_row_count,
                             int*               out_rows_to_free)
{
    int            row_cap = 16;
    int            row_count = 0;
    int            rows_to_free = 0;
    corm_value_t** rows = corm_calloc((size_t)row_cap, sizeof(corm_value_t*));
    if (!rows) {
        return CORM_ERR_NOMEM;
    }

    int        rc;
    corm_err_t err = CORM_OK;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        if (row_count >= row_cap) {
            err = corm__sqlite_grow_array((void**)&rows, &row_cap, sizeof(corm_value_t*));
            if (err != CORM_OK) {
                goto fail;
            }
        }
        rows[row_count] = corm_calloc((size_t)col_count, sizeof(corm_value_t));
        if (!rows[row_count]) {
            err = CORM_ERR_NOMEM;
            goto fail;
        }
        rows_to_free = row_count + 1;
        err = sqlite_fetch_row(handle,
                               stmt,
                               col_count,
                               db->config.raw_datetime_as_text,
                               col_types,
                               col_resolved,
                               rows[row_count]);
        if (err != CORM_OK) {
            goto fail;
        }
        row_count++;
    }

    if (rc != SQLITE_DONE) {
        int xrc = sqlite3_extended_errcode(handle);
        db->os_errno = xrc;
        corm_set_err_msg(db, "%s", sqlite3_errmsg(handle));
        corm_set_err_sql(db, sql);
        err = corm_map_sqlite_err(xrc);
        goto fail;
    }

    *out_rows = rows;
    *out_row_count = row_count;
    *out_rows_to_free = rows_to_free;
    return CORM_OK;

fail:
    *out_rows = rows;
    *out_rows_to_free = rows_to_free;
    return err;
}

#endif /* CORM_HAVE_SQLITE3 */
