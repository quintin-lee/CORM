/**
 * @file postgres_schema.c
 * @brief PostgreSQL schema introspection, advisory locks and index DDL (split from postgres.c).
 */
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "postgres_internal.h"

/* Every declaration below is behind #ifdef CORM_HAVE_POSTGRES, so this TU is empty
 * when the driver is disabled; the assertion keeps it a valid C11
 * translation unit without emitting a symbol. */
#if !defined(CORM_HAVE_POSTGRES)
_Static_assert(1, "postgres_schema has no symbols without CORM_HAVE_POSTGRES");
#endif

#ifdef CORM_HAVE_POSTGRES

int64_t
corm__pg_last_id(corm_t* db)
{
    if (!db) {
        return 0;
    }
    return db->last_insert_id_val;
}

corm_err_t
corm__pg_describe_table(corm_t* db, const char* table_name, corm_column_info_t** out, int* count)
{
    if (!db || !table_name || !out || !count) {
        return CORM_ERR_NULL;
    }
    pg_conn_t* pconn = (pg_conn_t*)db->conn;
    PGconn*    handle = pconn ? pconn->conn : NULL;
    if (!handle) {
        return CORM_ERR_BACKEND;
    }

    const char* sql = "SELECT c.column_name, c.data_type, c.is_nullable,"
                      "  CASE WHEN pk.col IS NOT NULL THEN 1 ELSE 0 END,"
                      "  c.column_default "
                      "FROM information_schema.columns c "
                      "LEFT JOIN ("
                      "  SELECT ku.column_name AS col"
                      "  FROM information_schema.table_constraints tc"
                      "  JOIN information_schema.key_column_usage ku"
                      "    ON tc.constraint_name = ku.constraint_name"
                      "    AND tc.table_schema = ku.table_schema"
                      "  WHERE tc.table_schema = current_schema()"
                      "    AND tc.table_name = $1"
                      "    AND tc.constraint_type = 'PRIMARY KEY'"
                      ") pk ON c.column_name = pk.col "
                      "WHERE c.table_schema = current_schema()"
                      "  AND c.table_name = $1 "
                      "ORDER BY c.ordinal_position";

    const char* param_values[1] = {table_name};
    PGresult*   pgres = PQexecParams(handle, sql, 1, NULL, param_values, NULL, NULL, 0);

    if (!pgres || PQresultStatus(pgres) != PGRES_TUPLES_OK) {
        if (pgres) {
            PQclear(pgres);
        }
        corm_set_err_msg(db, "%s", PQerrorMessage(handle));
        corm_set_err_sql(db, sql);
        return CORM_ERR_BACKEND;
    }

    int n = PQntuples(pgres);
    if (n <= 0) {
        PQclear(pgres);
        *out = NULL;
        *count = 0;
        return CORM_OK;
    }
    *out = (corm_column_info_t*)corm_calloc((size_t)n, sizeof(corm_column_info_t));
    if (!*out) {
        PQclear(pgres);
        return CORM_ERR_NOMEM;
    }

    for (int i = 0; i < n; i++) {
        corm_column_info_t* col = &(*out)[i];
        const char*         name = PQgetvalue(pgres, i, 0);
        const char*         type = PQgetvalue(pgres, i, 1);
        const char*         def = PQgetvalue(pgres, i, 4);
        col->name = corm_strdup(name);
        col->type_name = corm_strdup(type);
        col->not_null = (strcmp(PQgetvalue(pgres, i, 2), "NO") == 0) ? 1 : 0;
        col->is_pk = (PQgetvalue(pgres, i, 3)[0] == '1') ? 1 : 0;
        if (!col->name || !col->type_name ||
            (def && def[0] != '\0' && !(col->default_value = corm_strdup(def)))) {
            corm_column_info_free(*out, i + 1);
            *out = NULL;
            PQclear(pgres);
            return CORM_ERR_NOMEM;
        }
    }

    PQclear(pgres);
    *count = n;
    return CORM_OK;
}

int
corm__pg_affected(corm_t* db)
{
    if (!db || !db->conn) {
        return 0;
    }
    return db->rows_affected_val;
}

corm_err_t
corm__pg_describe_indexes(corm_t* db, const char* table_name, corm_index_info_t** out, int* count)
{
    if (!db || !table_name || !out || !count) {
        return CORM_ERR_NULL;
    }
    *out = NULL;
    *count = 0;

    pg_conn_t* pconn = (pg_conn_t*)db->conn;
    PGconn*    handle = pconn ? pconn->conn : NULL;
    if (!handle) {
        return CORM_ERR_BACKEND;
    }

    const char* sql =
        "SELECT "
        "  i.relname AS index_name,"
        "  a.attname AS column_name,"
        "  ix.indisunique AS unique "
        "FROM pg_class t "
        "JOIN pg_index ix ON t.oid = ix.indrelid "
        "JOIN pg_class i ON i.oid = ix.indexrelid "
        "LEFT JOIN LATERAL unnest(ix.indkey) WITH ORDINALITY AS k(attnum, ord) ON true "
        "LEFT JOIN pg_attribute a ON a.attrelid = t.oid "
        "  AND a.attnum = k.attnum "
        "  AND a.attnum > 0 "
        "WHERE t.relname = $1 "
        "  AND pg_table_is_visible(t.oid) "
        "ORDER BY i.relname ASC, k.ord ASC";

    const char* param_values[1] = {table_name};
    PGresult*   pgres = PQexecParams(handle, sql, 1, NULL, param_values, NULL, NULL, 0);

    if (!pgres || PQresultStatus(pgres) != PGRES_TUPLES_OK) {
        if (pgres) {
            PQclear(pgres);
        }
        corm_set_err_msg(db, "%s", PQerrorMessage(handle));
        corm_set_err_sql(db, sql);
        return CORM_ERR_BACKEND;
    }

    int nrows = PQntuples(pgres);
    if (nrows == 0) {
        PQclear(pgres);
        return CORM_OK;
    }

    int unique_cnt = 0;
    for (int r = 0; r < nrows; r++) {
        const char* iname = PQgetvalue(pgres, r, 0);
        if (r == 0 || strcmp(iname, PQgetvalue(pgres, r - 1, 0)) != 0) {
            unique_cnt++;
        }
    }

    corm_index_info_t* infos =
        (corm_index_info_t*)corm_calloc((size_t)unique_cnt, sizeof(corm_index_info_t));
    if (!infos) {
        PQclear(pgres);
        return CORM_ERR_NOMEM;
    }

    int cur = -1;
    for (int r = 0; r < nrows; r++) {
        const char* iname = PQgetvalue(pgres, r, 0);
        const char* cname = PQgetisnull(pgres, r, 1) ? NULL : PQgetvalue(pgres, r, 1);
        if (r == 0 || strcmp(iname, PQgetvalue(pgres, r - 1, 0)) != 0) {
            cur++;
            infos[cur].name = corm_strdup(iname ? iname : "");
            if (!infos[cur].name) {
                corm_index_info_free(infos, cur + 1);
                PQclear(pgres);
                return CORM_ERR_NOMEM;
            }
            infos[cur].unique = (PQgetvalue(pgres, r, 2)[0] == 't') ? 1 : 0;
        }
        corm_err_t aerr = corm_index_info_add_column(&infos[cur], cname);
        if (aerr != CORM_OK) {
            corm_index_info_free(infos, cur + 1);
            PQclear(pgres);
            return aerr;
        }
    }

    PQclear(pgres);
    *out = infos;
    *count = unique_cnt;
    return CORM_OK;
}

corm_err_t
corm__pg_advisory_lock(corm_t* db, int64_t lock_id)
{
    char buf[128];
    snprintf(buf, sizeof(buf), "SELECT pg_advisory_lock(%" PRId64 ")", lock_id);
    corm_result_t* res = NULL;
    corm_err_t     err = corm__pg_query(db, buf, NULL, 0, &res);
    corm_result_release(res);
    return err;
}

corm_err_t
corm__pg_advisory_unlock(corm_t* db, int64_t lock_id)
{
    char buf[128];
    snprintf(buf, sizeof(buf), "SELECT pg_advisory_unlock(%" PRId64 ")", lock_id);
    corm_result_t* res = NULL;
    corm_err_t     err = corm__pg_query(db, buf, NULL, 0, &res);
    if (err != CORM_OK) {
        corm_result_release(res);
        return err;
    }
    bool ok = (res && res->row_count > 0 && res->column_count > 0 &&
               !corm_result_is_null(res, 0, 0) && corm_result_bool(res, 0, 0));
    corm_result_release(res);
    return ok ? CORM_OK : CORM_ERR_LOCK;
}

corm_err_t
corm__pg_create_index(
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

    const char*   unique_str = (flags & CORM_FLAG_UNIQUE) ? "UNIQUE " : "";
    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    corm_err_t sb_err = corm_strbuf_appendf(&sql, "CREATE %sINDEX IF NOT EXISTS ", unique_str);
    if (sb_err == CORM_OK) {
        sb_err = corm_append_quoted_ident(&sql, CORM_BACKEND_POSTGRES, name);
    }
    if (sb_err == CORM_OK) {
        sb_err = corm_strbuf_append(&sql, " ON ");
    }
    if (sb_err == CORM_OK) {
        sb_err = corm_append_quoted_ident(&sql, CORM_BACKEND_POSTGRES, table);
    }
    if (sb_err == CORM_OK) {
        sb_err = corm_strbuf_append(&sql, "(");
    }
    if (sb_err == CORM_OK) {
        sb_err = corm_append_quoted_ident(&sql, CORM_BACKEND_POSTGRES, column);
    }
    if (sb_err == CORM_OK) {
        sb_err = corm_strbuf_append(&sql, ")");
    }
    if (sb_err != CORM_OK) {
        corm_strbuf_free(&sql);
        return sb_err;
    }

    corm_err_t err = corm__pg_exec(db, corm_strbuf_cstr(&sql), NULL, 0);
    corm_strbuf_free(&sql);
    return err;
}

corm_err_t
corm__pg_drop_index(corm_t* db, const char* table, const char* name)
{
    if (!db || !db->conn || !name) {
        return CORM_ERR_NULL;
    }
    if (!corm_is_simple_identifier(name) || (table && !corm_is_simple_identifier(table))) {
        return CORM_ERR_TYPE;
    }
    (void)table;

    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    corm_err_t sb_err = corm_strbuf_append(&sql, "DROP INDEX IF EXISTS ");
    if (sb_err == CORM_OK) {
        sb_err = corm_append_quoted_ident(&sql, CORM_BACKEND_POSTGRES, name);
    }
    if (sb_err != CORM_OK) {
        corm_strbuf_free(&sql);
        return sb_err;
    }

    corm_err_t err = corm__pg_exec(db, corm_strbuf_cstr(&sql), NULL, 0);
    corm_strbuf_free(&sql);
    return err;
}

#endif /* CORM_HAVE_POSTGRES */
