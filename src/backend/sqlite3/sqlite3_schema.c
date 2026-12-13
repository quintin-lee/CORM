/**
 * @file sqlite3_schema.c
 * @brief SQLite3 schema/DDL introspection and index management (split from sqlite3.c).
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "sqlite3_internal.h"

/* Every declaration below is behind #ifdef CORM_HAVE_SQLITE3, so this TU is empty
 * when the driver is disabled; the assertion keeps it a valid C11
 * translation unit without emitting a symbol. */
#if !defined(CORM_HAVE_SQLITE3)
_Static_assert(1, "sqlite3_schema has no symbols without CORM_HAVE_SQLITE3");
#endif

#ifdef CORM_HAVE_SQLITE3

size_t
corm__sqlite_escape(corm_t* db, char* dst, const char* src, size_t len)
{
    (void)db;
    if (!src) {
        if (dst) {
            dst[0] = '\0';
        }
        return 0;
    }
    /* SQLite: double single quotes, stopping before embedded NUL */
    size_t j = 0;
    for (size_t i = 0; i < len && src[i]; i++) {
        size_t need = (src[i] == '\'') ? 2u : 1u;
        if (j > SIZE_MAX - 1u - need) {
            if (dst) {
                dst[0] = '\0';
            }
            return 0;
        }
        if (src[i] == '\'') {
            if (dst) {
                dst[j] = '\'';
            }
            j++;
        }
        if (dst) {
            dst[j] = src[i];
        }
        j++;
    }
    if (dst) {
        dst[j] = '\0';
    }
    return j;
}

static corm_err_t
sqlite_prepare_mprintf(sqlite3* handle, char* sql, sqlite3_stmt** out_stmt)
{
    if (!sql) {
        return CORM_ERR_NOMEM;
    }
    int prep = sqlite3_prepare_v2(handle, sql, -1, out_stmt, NULL);
    sqlite3_free(sql);
    return (prep == SQLITE_OK) ? CORM_OK : CORM_ERR_BACKEND;
}

corm_err_t
corm__sqlite_describe_table(corm_t*              db,
                            const char*          table_name,
                            corm_column_info_t** out,
                            int*                 count)
{
    if (!db || !db->conn || !table_name || !out || !count) {
        return CORM_ERR_NULL;
    }
    sqlite3*      handle = (sqlite3*)db->conn;
    sqlite3_stmt* stmt = NULL;
    corm_err_t    err = sqlite_prepare_mprintf(
        handle, sqlite3_mprintf("PRAGMA table_info(\"%w\")", table_name), &stmt);
    if (err != CORM_OK) {
        return err;
    }

    int cap = 16;
    *out = (corm_column_info_t*)corm_calloc((size_t)cap, sizeof(corm_column_info_t));
    if (!*out) {
        sqlite3_finalize(stmt);
        return CORM_ERR_NOMEM;
    }
    int n = 0;

    int step_rc;
    while ((step_rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        if (n >= cap) {
            err = corm__sqlite_grow_array((void**)out, &cap, sizeof(corm_column_info_t));
            if (err != CORM_OK) {
                goto fail;
            }
        }
        corm_column_info_t* col = &(*out)[n++];
        memset(col, 0, sizeof(*col));
        const char* name = (const char*)sqlite3_column_text(stmt, 1);
        const char* type = (const char*)sqlite3_column_text(stmt, 2);
        const char* def = (const char*)sqlite3_column_text(stmt, 4);
        col->not_null = sqlite3_column_int(stmt, 3);
        col->is_pk = sqlite3_column_int(stmt, 5);
        if (name) {
            col->name = corm_strdup(name);
            if (!col->name) {
                err = CORM_ERR_NOMEM;
                goto fail;
            }
        }
        if (type) {
            col->type_name = corm_strdup(type);
            if (!col->type_name) {
                err = CORM_ERR_NOMEM;
                goto fail;
            }
        }
        if (def) {
            col->default_value = corm_strdup(def);
            if (!col->default_value) {
                err = CORM_ERR_NOMEM;
                goto fail;
            }
        }
    }
    if (step_rc != SQLITE_DONE) {
        err = CORM_ERR_BACKEND;
        goto fail;
    }
    sqlite3_finalize(stmt);
    *count = n;
    return CORM_OK;

fail:
    sqlite3_finalize(stmt);
    corm_column_info_free(*out, n);
    *out = NULL;
    return err;
}

static corm_err_t
sqlite_populate_index_columns(sqlite3* handle, corm_index_info_t* infos, int n)
{
    sqlite3_stmt* stmt = NULL;
    for (int i = 0; i < n; i++) {
        if (!infos[i].name) {
            continue;
        }
        /* Index names come from the db itself; %q keeps a hostile db file
         * from breaking out of the string literal. */
        corm_err_t err = sqlite_prepare_mprintf(
            handle,
            sqlite3_mprintf("SELECT name FROM pragma_index_info('%q') ORDER BY seqno ASC",
                            infos[i].name),
            &stmt);
        if (err != CORM_OK) {
            return err;
        }
        int idx_rc;
        while ((idx_rc = sqlite3_step(stmt)) == SQLITE_ROW) {
            const char* col = (const char*)sqlite3_column_text(stmt, 0);
            corm_err_t  aerr = corm_index_info_add_column(&infos[i], col);
            if (aerr != CORM_OK) {
                sqlite3_finalize(stmt);
                return aerr;
            }
        }
        sqlite3_finalize(stmt);
        if (idx_rc != SQLITE_DONE) {
            return CORM_ERR_BACKEND;
        }
    }
    return CORM_OK;
}

corm_err_t
corm__sqlite_describe_indexes(corm_t*             db,
                              const char*         table_name,
                              corm_index_info_t** out,
                              int*                count)
{
    if (!db || !db->conn || !table_name || !out || !count) {
        return CORM_ERR_NULL;
    }
    sqlite3*      handle = (sqlite3*)db->conn;
    sqlite3_stmt* stmt = NULL;
    /* %q doubles single-quotes: table_name sits inside a string literal,
     * where %w (identifier quoting) would be wrong. */
    corm_err_t err = sqlite_prepare_mprintf(
        handle,
        sqlite3_mprintf("SELECT name, \"unique\" FROM pragma_index_list('%q') "
                        "WHERE name NOT LIKE 'sqlite_%%' ORDER BY name ASC",
                        table_name),
        &stmt);
    if (err != CORM_OK) {
        return err;
    }

    int cap = 16;
    *out = (corm_index_info_t*)corm_calloc((size_t)cap, sizeof(corm_index_info_t));
    if (!*out) {
        sqlite3_finalize(stmt);
        return CORM_ERR_NOMEM;
    }
    int n = 0;

    int step_rc;
    while ((step_rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        if (n >= cap) {
            err = corm__sqlite_grow_array((void**)out, &cap, sizeof(corm_index_info_t));
            if (err != CORM_OK) {
                goto fail;
            }
        }
        corm_index_info_t* info = &(*out)[n++];
        memset(info, 0, sizeof(*info));
        const char* idx_name = (const char*)sqlite3_column_text(stmt, 0);
        if (idx_name) {
            info->name = corm_strdup(idx_name);
            if (!info->name) {
                err = CORM_ERR_NOMEM;
                goto fail;
            }
        }
        info->unique = sqlite3_column_int(stmt, 1);
    }
    sqlite3_finalize(stmt);
    stmt = NULL;
    if (step_rc != SQLITE_DONE) {
        err = CORM_ERR_BACKEND;
        goto fail;
    }

    if (n == 0) {
        corm_index_info_free(*out, 0);
        *out = NULL;
        *count = 0;
        return CORM_OK;
    }

    err = sqlite_populate_index_columns(handle, *out, n);
    if (err != CORM_OK) {
        goto fail;
    }

    *count = n;
    return CORM_OK;

fail:
    if (stmt) {
        sqlite3_finalize(stmt);
    }
    corm_index_info_free(*out, n);
    *out = NULL;
    return err;
}

corm_err_t
corm__sqlite_create_index(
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
    if (sb_err != CORM_OK ||
        (sb_err = corm_append_quoted_ident(&sql, CORM_BACKEND_SQLITE, name)) != CORM_OK ||
        (sb_err = corm_strbuf_append(&sql, " ON ")) != CORM_OK ||
        (sb_err = corm_append_quoted_ident(&sql, CORM_BACKEND_SQLITE, table)) != CORM_OK ||
        (sb_err = corm_strbuf_append(&sql, "(")) != CORM_OK ||
        (sb_err = corm_append_quoted_ident(&sql, CORM_BACKEND_SQLITE, column)) != CORM_OK ||
        (sb_err = corm_strbuf_append(&sql, ")")) != CORM_OK) {
        corm_strbuf_free(&sql);
        return sb_err;
    }

    corm_err_t err = corm__sqlite_exec(db, corm_strbuf_cstr(&sql), NULL, 0);
    corm_strbuf_free(&sql);
    return err;
}

corm_err_t
corm__sqlite_drop_index(corm_t* db, const char* table, const char* name)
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
    if (sb_err != CORM_OK ||
        (sb_err = corm_append_quoted_ident(&sql, CORM_BACKEND_SQLITE, name)) != CORM_OK) {
        corm_strbuf_free(&sql);
        return sb_err;
    }

    corm_err_t err = corm__sqlite_exec(db, corm_strbuf_cstr(&sql), NULL, 0);
    corm_strbuf_free(&sql);
    return err;
}
#endif /* CORM_HAVE_SQLITE3 */
