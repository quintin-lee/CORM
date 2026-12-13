/**
 * @file mysql_ddl.c
 * @brief MySQL schema/index introspection, advisory locks, and index DDL helpers.
 */
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mysql_internal.h"

/* Every declaration below is behind #ifdef CORM_HAVE_MYSQL, so this TU is empty
 * when the driver is disabled; the assertion keeps it a valid C11
 * translation unit without emitting a symbol. */
#if !defined(CORM_HAVE_MYSQL)
_Static_assert(1, "mysql_ddl has no symbols without CORM_HAVE_MYSQL");
#endif

#ifdef CORM_HAVE_MYSQL

typedef struct {
    char* key_name;
    char* col_name;
    int   seq;
    int   unique;
} mysql_idx_row_t;

/* ── MySQL Index Sorting & Memory Helpers ── */

static void
mysql_idx_rows_free(mysql_idx_row_t* rows, int count)
{
    if (!rows) {
        return;
    }
    for (int i = 0; i < count; i++) {
        corm_free(rows[i].key_name);
        corm_free(rows[i].col_name);
    }
    corm_free(rows);
}

/* qsort comparator (passed by address) — keep. */
static int
mysql_cmp_idx_row(const void* a, const void* b)
{
    const mysql_idx_row_t* ra = (const mysql_idx_row_t*)a;
    const mysql_idx_row_t* rb = (const mysql_idx_row_t*)b;
    const char*            na = ra->key_name ? ra->key_name : "";
    const char*            nb = rb->key_name ? rb->key_name : "";
    int                    c = strcmp(na, nb);
    if (c != 0) {
        return c;
    }
    if (ra->seq != rb->seq) {
        return (ra->seq < rb->seq) ? -1 : 1;
    }
    const char* ca = ra->col_name ? ra->col_name : "";
    const char* cb = rb->col_name ? rb->col_name : "";
    return strcmp(ca, cb);
}

static corm_err_t
mysql_quote_table_ident(const char* table_name, char* out, size_t out_sz)
{
    if (!table_name || !out) {
        return CORM_ERR_NULL;
    }
    const char* dot = strchr(table_name, '.');
    if (!dot) {
        char       escaped[256];
        corm_err_t err = corm_mysql_escape_ident(table_name, escaped, sizeof(escaped));
        if (err != CORM_OK) {
            return err;
        }
        int n = snprintf(out, out_sz, "`%s`", escaped);
        return (n < 0 || (size_t)n >= out_sz) ? CORM_ERR_BOUNDS : CORM_OK;
    }

    size_t      schema_len = (size_t)(dot - table_name);
    const char* tbl_part = dot + 1;
    if (schema_len == 0 || schema_len >= 256 || !tbl_part[0] || strchr(tbl_part, '.') != NULL) {
        return CORM_ERR_TYPE;
    }

    char schema[256];
    memcpy(schema, table_name, schema_len);
    schema[schema_len] = '\0';

    char       esc_schema[512];
    char       esc_tbl[512];
    corm_err_t err = corm_mysql_escape_ident(schema, esc_schema, sizeof(esc_schema));
    if (err != CORM_OK) {
        return err;
    }
    err = corm_mysql_escape_ident(tbl_part, esc_tbl, sizeof(esc_tbl));
    if (err != CORM_OK) {
        return err;
    }
    int n = snprintf(out, out_sz, "`%s`.`%s`", esc_schema, esc_tbl);
    return (n < 0 || (size_t)n >= out_sz) ? CORM_ERR_BOUNDS : CORM_OK;
}

static corm_err_t
mysql_collect_index_rows(corm_t*           db,
                         MYSQL*            handle,
                         const char*       sql,
                         MYSQL_RES*        mysql_res,
                         mysql_idx_row_t** out_rows,
                         int*              out_cnt)
{
    int              row_cap = 32;
    int              row_cnt = 0;
    mysql_idx_row_t* rows = (mysql_idx_row_t*)corm_calloc((size_t)row_cap, sizeof(mysql_idx_row_t));
    if (!rows) {
        return CORM_ERR_NOMEM;
    }

    /* SHOW INDEX columns: 0=Table, 1=Non_unique, 2=Key_name, 3=Seq_in_index, 4=Column_name */
    MYSQL_ROW row;
    while ((row = mysql_fetch_row(mysql_res))) {
        if (row_cnt >= row_cap) {
            if (row_cap > INT_MAX / 2) {
                mysql_idx_rows_free(rows, row_cnt);
                return CORM_ERR_BOUNDS;
            }
            row_cap *= 2;
            mysql_idx_row_t* tmp =
                (mysql_idx_row_t*)corm_realloc(rows, (size_t)row_cap * sizeof(mysql_idx_row_t));
            if (!tmp) {
                mysql_idx_rows_free(rows, row_cnt);
                return CORM_ERR_NOMEM;
            }
            rows = tmp;
        }

        mysql_idx_row_t* r = &rows[row_cnt++];
        memset(r, 0, sizeof(*r));
        r->key_name = corm_strdup(row[2] ? row[2] : "");
        r->col_name = (row[4] && row[4][0]) ? corm_strdup(row[4]) : NULL;
        r->seq = row[3] ? atoi(row[3]) : 0;
        r->unique = (row[1] && strcmp(row[1], "0") == 0) ? 1 : 0;
        if (!r->key_name || ((row[4] && row[4][0]) && !r->col_name)) {
            mysql_idx_rows_free(rows, row_cnt);
            return CORM_ERR_NOMEM;
        }
    }
    if (mysql_errno(handle) != 0) {
        corm_set_err_msg(db, "%s", mysql_error(handle));
        corm_set_err_sql(db, sql);
        mysql_idx_rows_free(rows, row_cnt);
        return CORM_ERR_BACKEND;
    }
    *out_rows = rows;
    *out_cnt = row_cnt;
    return CORM_OK;
}

static corm_err_t
mysql_build_index_infos(const mysql_idx_row_t* rows,
                        int                    row_cnt,
                        corm_index_info_t**    out,
                        int*                   count)
{
    int unique_cnt = 0;
    for (int i = 0; i < row_cnt; i++) {
        if (i == 0 || strcmp(rows[i].key_name, rows[i - 1].key_name) != 0) {
            unique_cnt++;
        }
    }

    corm_index_info_t* infos =
        (corm_index_info_t*)corm_calloc((size_t)unique_cnt, sizeof(corm_index_info_t));
    if (!infos) {
        return CORM_ERR_NOMEM;
    }

    int cur = -1;
    for (int i = 0; i < row_cnt; i++) {
        if (i == 0 || strcmp(rows[i].key_name, rows[i - 1].key_name) != 0) {
            cur++;
            infos[cur].name = corm_strdup(rows[i].key_name);
            if (!infos[cur].name) {
                corm_index_info_free(infos, cur + 1);
                return CORM_ERR_NOMEM;
            }
            infos[cur].unique = rows[i].unique;
        }
        corm_err_t aerr = corm_index_info_add_column(&infos[cur], rows[i].col_name);
        if (aerr != CORM_OK) {
            corm_index_info_free(infos, cur + 1);
            return aerr;
        }
    }

    *out = infos;
    *count = unique_cnt;
    return CORM_OK;
}

/* ── MySQL Schema Inspection, Advisory Locks & Index DDL ── */

/* Inspect table columns via `SHOW FULL COLUMNS` (capturing column types and PK flags). */
corm_err_t
corm_mysql_describe_table(corm_t* db, const char* table_name, corm_column_info_t** out, int* count)
{
    if (!db || !table_name || !out || !count) {
        return CORM_ERR_NULL;
    }
    MYSQL* handle = (MYSQL*)db->conn;
    if (!handle) {
        return CORM_ERR_BACKEND;
    }
    if (!corm_is_valid_identifier(table_name)) {
        corm_set_err_msg(db, "invalid table identifier");
        return CORM_ERR_TYPE;
    }

    char       quoted[512];
    corm_err_t eerr = mysql_quote_table_ident(table_name, quoted, sizeof(quoted));
    if (eerr != CORM_OK) {
        corm_set_err_msg(
            db, eerr == CORM_ERR_TYPE ? "invalid table identifier" : "table name too long");
        return eerr;
    }

    char sql[640];
    int  sn = snprintf(sql, sizeof(sql), "SHOW COLUMNS FROM %s", quoted);
    if (sn < 0 || (size_t)sn >= sizeof(sql)) {
        return CORM_ERR_BOUNDS;
    }

    if (mysql_query(handle, sql) != 0) {
        corm_set_err_msg(db, "%s", mysql_error(handle));
        corm_set_err_sql(db, sql);
        return CORM_ERR_BACKEND;
    }

    MYSQL_RES* mysql_res = mysql_store_result(handle);
    if (!mysql_res) {
        if (mysql_field_count(handle) != 0 || mysql_errno(handle) != 0) {
            corm_set_err_msg(db, "%s", mysql_error(handle));
            corm_set_err_sql(db, sql);
            return CORM_ERR_BACKEND;
        }
        *out = NULL;
        *count = 0;
        return CORM_OK;
    }

    int n = 0, cap = 32;
    *out = (corm_column_info_t*)corm_calloc((size_t)cap, sizeof(corm_column_info_t));
    if (!*out) {
        mysql_free_result(mysql_res);
        return CORM_ERR_NOMEM;
    }

    MYSQL_ROW row;
    while ((row = mysql_fetch_row(mysql_res))) {
        if (n >= cap) {
            if (cap > INT_MAX / 2) {
                corm_column_info_free(*out, n);
                *out = NULL;
                mysql_free_result(mysql_res);
                return CORM_ERR_BOUNDS;
            }
            cap *= 2;
            corm_column_info_t* tmp =
                (corm_column_info_t*)corm_realloc(*out, (size_t)cap * sizeof(corm_column_info_t));
            if (!tmp) {
                corm_column_info_free(*out, n);
                *out = NULL;
                mysql_free_result(mysql_res);
                return CORM_ERR_NOMEM;
            }
            *out = tmp;
        }
        corm_column_info_t* col = &(*out)[n++];
        col->name = row[0] ? corm_strdup(row[0]) : NULL;
        col->type_name = row[1] ? corm_strdup(row[1]) : NULL;
        col->not_null = (row[2] && strcmp(row[2], "YES") != 0) ? 1 : 0;
        col->is_pk = (row[3] && strcmp(row[3], "PRI") == 0) ? 1 : 0;
        col->default_value = row[4] ? corm_strdup(row[4]) : NULL;
        if ((row[0] && !col->name) || (row[1] && !col->type_name) ||
            (row[4] && !col->default_value)) {
            corm_column_info_free(*out, n);
            *out = NULL;
            mysql_free_result(mysql_res);
            return CORM_ERR_NOMEM;
        }
    }
    if (mysql_errno(handle) != 0) {
        corm_set_err_msg(db, "%s", mysql_error(handle));
        corm_set_err_sql(db, sql);
        corm_column_info_free(*out, n);
        *out = NULL;
        mysql_free_result(mysql_res);
        return CORM_ERR_BACKEND;
    }

    mysql_free_result(mysql_res);
    *count = n;
    return CORM_OK;
}

/* Inspect multi-column indexes via `SHOW INDEX`, grouping columns by `Seq_in_index`. */
corm_err_t
corm_mysql_describe_indexes(corm_t* db, const char* table_name, corm_index_info_t** out, int* count)
{
    if (!db || !table_name || !out || !count) {
        return CORM_ERR_NULL;
    }
    *out = NULL;
    *count = 0;

    MYSQL* handle = (MYSQL*)db->conn;
    if (!handle) {
        return CORM_ERR_BACKEND;
    }
    if (!corm_is_valid_identifier(table_name)) {
        corm_set_err_msg(db, "invalid table identifier");
        return CORM_ERR_TYPE;
    }

    char       quoted[512];
    corm_err_t eerr = mysql_quote_table_ident(table_name, quoted, sizeof(quoted));
    if (eerr != CORM_OK) {
        corm_set_err_msg(
            db, eerr == CORM_ERR_TYPE ? "invalid table identifier" : "table name too long");
        return eerr;
    }

    char sql[640];
    int  sn = snprintf(sql, sizeof(sql), "SHOW INDEX FROM %s", quoted);
    if (sn < 0 || (size_t)sn >= sizeof(sql)) {
        return CORM_ERR_BOUNDS;
    }

    if (mysql_query(handle, sql) != 0) {
        corm_set_err_msg(db, "%s", mysql_error(handle));
        corm_set_err_sql(db, sql);
        return CORM_ERR_BACKEND;
    }

    MYSQL_RES* mysql_res = mysql_store_result(handle);
    if (!mysql_res) {
        if (mysql_field_count(handle) != 0 || mysql_errno(handle) != 0) {
            corm_set_err_msg(db, "%s", mysql_error(handle));
            corm_set_err_sql(db, sql);
            return CORM_ERR_BACKEND;
        }
        return CORM_OK;
    }

    if (mysql_num_fields(mysql_res) < 5) {
        mysql_free_result(mysql_res);
        return CORM_ERR_BACKEND;
    }

    mysql_idx_row_t* rows = NULL;
    int              row_cnt = 0;
    corm_err_t       cerr = mysql_collect_index_rows(db, handle, sql, mysql_res, &rows, &row_cnt);
    mysql_free_result(mysql_res);
    if (cerr != CORM_OK) {
        return cerr;
    }

    if (row_cnt == 0) {
        mysql_idx_rows_free(rows, row_cnt);
        return CORM_OK;
    }

    if (row_cnt > 1) {
        qsort(rows, (size_t)row_cnt, sizeof(mysql_idx_row_t), mysql_cmp_idx_row);
    }

    cerr = mysql_build_index_infos(rows, row_cnt, out, count);
    mysql_idx_rows_free(rows, row_cnt);
    return cerr;
}

/* Acquire MySQL session-scoped advisory lock via `GET_LOCK('corm_<id>', timeout)`. */
corm_err_t
corm_mysql_advisory_lock(corm_t* db, int64_t lock_id)
{
    char buf[128];
    snprintf(buf, sizeof(buf), "SELECT GET_LOCK('corm_lock_%" PRId64 "', 30)", lock_id);
    corm_result_t* res = NULL;
    corm_err_t     err = corm_mysql_query(db, buf, NULL, 0, &res);
    if (err != CORM_OK) {
        corm_result_release(res);
        return err;
    }
    bool ok = (res && res->row_count > 0 && !corm_result_is_null(res, 0, 0) &&
               corm_result_int(res, 0, 0) == 1);
    corm_result_release(res);
    return ok ? CORM_OK : CORM_ERR_LOCK;
}

corm_err_t
corm_mysql_advisory_unlock(corm_t* db, int64_t lock_id)
{
    char buf[128];
    snprintf(buf, sizeof(buf), "SELECT RELEASE_LOCK('corm_lock_%" PRId64 "')", lock_id);
    corm_result_t* res = NULL;
    corm_err_t     err = corm_mysql_query(db, buf, NULL, 0, &res);
    if (err != CORM_OK) {
        corm_result_release(res);
        return err;
    }
    bool ok = (res && res->row_count > 0 && !corm_result_is_null(res, 0, 0) &&
               corm_result_int(res, 0, 0) == 1);
    corm_result_release(res);
    return ok ? CORM_OK : CORM_ERR_LOCK;
}

corm_err_t
corm_mysql_create_index(
    corm_t* db, const char* table, const char* column, const char* name, unsigned int flags)
{
    if (!db || !db->conn || !table || !column) {
        return CORM_ERR_NULL;
    }
    if (!corm_is_simple_identifier(table) || !corm_is_simple_identifier(column)) {
        return CORM_ERR_TYPE;
    }
    if (name && !corm_is_simple_identifier(name)) {
        return CORM_ERR_TYPE;
    }

    char name_buf[256];
    if (!name) {
        const char* prefix = (flags & CORM_FLAG_UNIQUE) ? "uidx" : "idx";
        int         n = snprintf(name_buf, sizeof(name_buf), "%s_%s_%s", prefix, table, column);
        if (n < 0 || (size_t)n >= sizeof(name_buf)) {
            return CORM_ERR_BOUNDS;
        }
        name = name_buf;
    }

    /* Idempotent CREATE INDEX check because MySQL lacks CREATE INDEX IF NOT EXISTS. */
    corm_value_t check_params[2] = {
        {.type = CORM_STRING, .is_null = false, .v.s = (char*)table},
        {.type = CORM_STRING, .is_null = false, .v.s = (char*)name },
    };
    corm_result_t* exists_res = NULL;
    corm_err_t     qerr =
        corm_mysql_query(db,
                         "SELECT 1 FROM information_schema.STATISTICS "
                         "WHERE TABLE_SCHEMA = DATABASE() AND TABLE_NAME = ? AND INDEX_NAME = ? "
                         "LIMIT 1",
                         check_params,
                         2,
                         &exists_res);
    if (qerr != CORM_OK) {
        corm_result_release(exists_res);
        return qerr;
    }
    if (exists_res && exists_res->row_count > 0) {
        corm_result_release(exists_res);
        return CORM_OK;
    }
    corm_result_release(exists_res);

    const char*   unique_str = (flags & CORM_FLAG_UNIQUE) ? "UNIQUE " : "";
    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    corm_err_t sb_err = corm_strbuf_appendf(&sql, "CREATE %sINDEX ", unique_str);
    if (sb_err == CORM_OK) {
        sb_err = corm_append_quoted_ident(&sql, CORM_BACKEND_MYSQL, name);
    }
    if (sb_err == CORM_OK) {
        sb_err = corm_strbuf_append(&sql, " ON ");
    }
    if (sb_err == CORM_OK) {
        sb_err = corm_append_quoted_ident(&sql, CORM_BACKEND_MYSQL, table);
    }
    if (sb_err == CORM_OK) {
        sb_err = corm_strbuf_append(&sql, "(");
    }
    if (sb_err == CORM_OK) {
        sb_err = corm_append_quoted_ident(&sql, CORM_BACKEND_MYSQL, column);
    }
    if (sb_err == CORM_OK) {
        sb_err = corm_strbuf_append(&sql, ")");
    }
    if (sb_err != CORM_OK) {
        corm_strbuf_free(&sql);
        return sb_err;
    }

    corm_err_t err = corm_mysql_exec(db, corm_strbuf_cstr(&sql), NULL, 0);
    corm_strbuf_free(&sql);
    return err;
}

corm_err_t
corm_mysql_drop_index(corm_t* db, const char* table, const char* name)
{
    if (!db || !db->conn || !name) {
        return CORM_ERR_NULL;
    }
    if (!corm_is_simple_identifier(name) || (table && !corm_is_simple_identifier(table))) {
        return CORM_ERR_TYPE;
    }

    char*       tbl_copy = NULL;
    const char* target_tbl = table;
    if (!target_tbl) {
        corm_value_t   param = {.type = CORM_STRING, .is_null = false, .v.s = (char*)name};
        corm_result_t* res = NULL;
        corm_err_t     qerr =
            corm_mysql_query(db,
                             "SELECT TABLE_NAME FROM information_schema.STATISTICS "
                             "WHERE TABLE_SCHEMA = DATABASE() AND INDEX_NAME = ? LIMIT 1",
                             &param,
                             1,
                             &res);
        if (qerr != CORM_OK) {
            corm_result_release(res);
            return qerr;
        }
        if (!res || res->row_count == 0) {
            corm_result_release(res);
            return CORM_ERR_NOTFOUND;
        }
        const char* tbl_s = corm_result_string(res, 0, 0);
        tbl_copy = tbl_s ? corm_strdup(tbl_s) : NULL;
        corm_result_release(res);
        if (!tbl_copy) {
            return CORM_ERR_NOMEM;
        }
        if (!corm_is_simple_identifier(tbl_copy)) {
            corm_free(tbl_copy);
            return CORM_ERR_TYPE;
        }
        target_tbl = tbl_copy;
    }

    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    corm_err_t sb_err = corm_strbuf_append(&sql, "DROP INDEX ");
    if (sb_err == CORM_OK) {
        sb_err = corm_append_quoted_ident(&sql, CORM_BACKEND_MYSQL, name);
    }
    if (sb_err == CORM_OK) {
        sb_err = corm_strbuf_append(&sql, " ON ");
    }
    if (sb_err == CORM_OK) {
        sb_err = corm_append_quoted_ident(&sql, CORM_BACKEND_MYSQL, target_tbl);
    }
    corm_free(tbl_copy);
    if (sb_err != CORM_OK) {
        corm_strbuf_free(&sql);
        return sb_err;
    }

    corm_err_t err = corm_mysql_exec(db, corm_strbuf_cstr(&sql), NULL, 0);
    corm_strbuf_free(&sql);
    if (err != CORM_OK && db->os_errno == 1091) { /* ER_CANT_DROP_FIELD_OR_KEY */
        return CORM_ERR_NOTFOUND;
    }
    return err;
}

#endif /* CORM_HAVE_MYSQL */
