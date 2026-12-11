#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef CORM_HAVE_SQLITE3
#include <sqlite3.h>
#endif

#include "corm/corm_pub.h"

#include "../internal/corm_internal.h"

/* ── SQLite backend ── */

corm_err_t
corm_map_sqlite_err(int extended_rc)
{
    if (extended_rc == 21 || extended_rc == 0) {
        return CORM_ERR_BACKEND;
    }
    if (extended_rc == 7) { /* SQLITE_NOMEM */
        return CORM_ERR_NOMEM;
    }
    int primary = extended_rc & 0xFF;
    if (primary == 5 || primary == 6) { /* SQLITE_BUSY / SQLITE_LOCKED */
        return CORM_ERR_BUSY;
    }
    if (primary == 9) {                 /* SQLITE_INTERRUPT */
        return CORM_ERR_TIMEOUT;
    }
    if (extended_rc == (19 | (6 << 8)) || extended_rc == (19 | (8 << 8))) {
        /* SQLITE_CONSTRAINT_PRIMARYKEY / SQLITE_CONSTRAINT_UNIQUE */
        return CORM_ERR_DUP;
    }
    if (extended_rc == (19 | (5 << 8))) {
        /* SQLITE_CONSTRAINT_NOTNULL */
        return CORM_ERR_NOTNULL;
    }
    if (primary == 19) { /* SQLITE_CONSTRAINT */
        return CORM_ERR_CONSTRAINT;
    }
    return CORM_ERR_BACKEND;
}

#ifdef CORM_HAVE_SQLITE3

/* Statement cache helpers */
static void
sqlite_finalize_stmt(void* s)
{
    sqlite3_finalize((sqlite3_stmt*)s);
}

/* Bind a single corm_value_t to a prepared statement parameter at index idx.
 * Returns CORM_OK on success, or an error code on failure. */
static corm_err_t
sqlite_bind_value(sqlite3_stmt* stmt, int idx, corm_value_t* val)
{
    if (val->is_null) {
        if (sqlite3_bind_null(stmt, idx) != SQLITE_OK) {
            return CORM_ERR_BACKEND;
        }
        return CORM_OK;
    }

    corm_err_t bcheck = corm_validate_param_bounds(CORM_BACKEND_SQLITE, val);
    if (bcheck != CORM_OK) {
        return bcheck;
    }

    switch (val->type) {
    case CORM_INT:
    case CORM_INT64:
        if (sqlite3_bind_int64(stmt, idx, val->v.i) != SQLITE_OK) {
            return CORM_ERR_BACKEND;
        }
        break;
    case CORM_FLOAT:
    case CORM_DOUBLE:
        if (sqlite3_bind_double(stmt, idx, val->v.f) != SQLITE_OK) {
            return CORM_ERR_BACKEND;
        }
        break;
    case CORM_STRING:
    case CORM_TEXT:
    case CORM_JSON:
    case CORM_JSONB:
        if (!val->v.s) {
            if (sqlite3_bind_null(stmt, idx) != SQLITE_OK) {
                return CORM_ERR_BACKEND;
            }
        } else if (sqlite3_bind_text(stmt, idx, val->v.s, -1, SQLITE_TRANSIENT) != SQLITE_OK) {
            return CORM_ERR_BACKEND;
        }
        break;
    case CORM_DATETIME: {
        char iso_buf[32];
        if (!corm_datetime_to_iso(val->v.i, iso_buf, sizeof(iso_buf))) {
            return CORM_ERR_BOUNDS;
        }
        if (sqlite3_bind_text(stmt, idx, iso_buf, -1, SQLITE_TRANSIENT) != SQLITE_OK) {
            return CORM_ERR_BACKEND;
        }
        break;
    }
    case CORM_BOOL:
        if (sqlite3_bind_int(stmt, idx, val->v.b ? 1 : 0) != SQLITE_OK) {
            return CORM_ERR_BACKEND;
        }
        break;
    case CORM_BLOB: {
        static const unsigned char empty_blob = 0;
        if (val->v.blob.len > (size_t)INT_MAX) {
            return CORM_ERR_BOUNDS;
        }
        /* Pass a non-NULL sentinel for 0-byte BLOBs: sqlite3_bind_blob
         * treats NULL as SQL NULL regardless of byte length. */
        if (val->v.blob.len == 0) {
            if (sqlite3_bind_blob(stmt, idx, &empty_blob, 0, SQLITE_STATIC) != SQLITE_OK) {
                return CORM_ERR_BACKEND;
            }
        } else if (sqlite3_bind_blob(
                       stmt, idx, val->v.blob.data, (int)val->v.blob.len, SQLITE_TRANSIENT) !=
                   SQLITE_OK) {
            return CORM_ERR_BACKEND;
        }
        break;
    }
    default:
        return CORM_ERR_TYPE;
    }
    return CORM_OK;
}

static corm_err_t
sqlite_bind_params(sqlite3_stmt* stmt, corm_value_t* params, int param_count)
{
    for (int i = 0; i < param_count; i++) {
        corm_err_t err = sqlite_bind_value(stmt, i + 1, &params[i]);
        if (err != CORM_OK) {
            return err;
        }
    }
    return CORM_OK;
}

static bool
sqlite_has_more_sql(const char* tail)
{
    if (!tail) {
        return false;
    }
    const char* p = tail;
    while (*p) {
        if (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' || *p == ';') {
            p++;
        } else if (p[0] == '-' && p[1] == '-') {
            p += 2;
            while (*p && *p != '\n') {
                p++;
            }
        } else if (p[0] == '/' && p[1] == '*') {
            p += 2;
            while (*p && !(p[0] == '*' && p[1] == '/')) {
                p++;
            }
            if (*p == '*') {
                p += 2;
            }
        } else {
            return true;
        }
    }
    return false;
}

static corm_err_t
sqlite_get_stmt(corm_t*        db,
                sqlite3*       handle,
                const char*    sql,
                bool           allow_cached,
                sqlite3_stmt** out_stmt,
                const char**   out_tail)
{
    *out_stmt = NULL;
    if (out_tail) {
        *out_tail = NULL;
    }
    if (allow_cached && db->stmt_cache) {
        sqlite3_stmt* cached = (sqlite3_stmt*)corm_stmt_cache_get(db->stmt_cache, sql);
        if (cached) {
            sqlite3_reset(cached);
            sqlite3_clear_bindings(cached);
            *out_stmt = cached;
            return CORM_OK;
        }
    }
    sqlite3_stmt* stmt = NULL;
    const char*   tail = NULL;
    int           rc = sqlite3_prepare_v2(handle, sql, -1, &stmt, &tail);
    if (rc != SQLITE_OK) {
        int xrc = sqlite3_extended_errcode(handle);
        db->os_errno = xrc;
        corm_set_err_msg(db, "%s", sqlite3_errmsg(handle));
        corm_set_err_sql(db, sql);
        return corm_map_sqlite_err(xrc);
    }
    if (out_tail) {
        *out_tail = tail;
    }
    if (!stmt) {
        /* Empty or comment-only SQL */
        return CORM_OK;
    }
    bool has_more = sqlite_has_more_sql(tail);
    if (allow_cached && !has_more && db->stmt_cache) {
        corm_err_t cerr = corm_stmt_cache_put(db->stmt_cache, sql, stmt);
        if (cerr != CORM_OK) {
            sqlite3_finalize(stmt);
            corm_set_err_msg(db, "Failed to cache prepared statement");
            corm_set_err_sql(db, sql);
            return cerr;
        }
    }
    *out_stmt = stmt;
    return CORM_OK;
}

static void
sqlite_cleanup_stmt(corm_t* db, const char* sql)
{
    if (!db || !db->stmt_cache || !sql) {
        return;
    }
    void* s = corm_stmt_cache_remove(db->stmt_cache, sql);
    if (s) {
        sqlite3_finalize((sqlite3_stmt*)s);
    }
}

static corm_err_t
sqlite_open(corm_t* db, const char* dsn)
{
    if (!db || !dsn) {
        return CORM_ERR_NULL;
    }
    sqlite3* handle = NULL;
    int      flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_URI;
    int      rc = sqlite3_open_v2(dsn, &handle, flags, NULL);
    if (rc != SQLITE_OK) {
        corm_set_err_msg(db, "%s", handle ? sqlite3_errmsg(handle) : "sqlite3_open_v2 failed");
        sqlite3_close(handle);
        return CORM_ERR_BACKEND;
    }

    int busy_ms = 5000;
    if (db->config.timeout_ms > 0) {
        busy_ms = db->config.timeout_ms > INT_MAX ? INT_MAX : (int)db->config.timeout_ms;
    }
    sqlite3_busy_timeout(handle, busy_ms);

    /* Enable WAL mode for writable DBs; skip on read-only DBs opened via URI. */
    char* errmsg = NULL;
    if (!sqlite3_db_readonly(handle, "main")) {
        rc = sqlite3_exec(handle, "PRAGMA journal_mode=WAL", NULL, NULL, &errmsg);
        if (rc != SQLITE_OK) {
            corm_set_err_msg(db, "%s", errmsg ? errmsg : "PRAGMA journal_mode failed");
            corm_set_err_sql(db, "PRAGMA journal_mode=WAL");
            sqlite3_free(errmsg);
            sqlite3_close(handle);
            return CORM_ERR_BACKEND;
        }
    }
    /* Enable foreign keys */
    rc = sqlite3_exec(handle, "PRAGMA foreign_keys=ON", NULL, NULL, &errmsg);
    if (rc != SQLITE_OK) {
        corm_set_err_msg(db, "%s", errmsg ? errmsg : "PRAGMA foreign_keys failed");
        corm_set_err_sql(db, "PRAGMA foreign_keys=ON");
        sqlite3_free(errmsg);
        sqlite3_close(handle);
        return CORM_ERR_BACKEND;
    }
    db->conn = handle;
    /* Wire up statement cache cleanup */
    if (db->stmt_cache) {
        corm_stmt_cache_set_destroy_fn(db->stmt_cache, sqlite_finalize_stmt);
    }
    return CORM_OK;
}

static corm_err_t
sqlite_close(corm_t* db)
{
    if (!db) {
        return CORM_ERR_NULL;
    }
    sqlite3* handle = (sqlite3*)db->conn;
    if (handle) {
        sqlite3_close(handle);
        db->conn = NULL;
    }
    return CORM_OK;
}

/* Interrupt a currently executing SQLite query. Thread-safe and non-blocking. */
static void
sqlite_interrupt(corm_t* db)
{
    if (!db || !db->conn) {
        return;
    }
    sqlite3_interrupt((sqlite3*)db->conn);
}

static corm_err_t
sqlite_ping(corm_t* db)
{
    if (!db || !db->conn) {
        return CORM_ERR_NULL;
    }
    sqlite3* handle = (sqlite3*)db->conn;
    int      rc = sqlite3_exec(handle, "SELECT 1", NULL, NULL, NULL);
    return rc == SQLITE_OK ? CORM_OK : CORM_ERR_BACKEND;
}

static corm_err_t
sqlite_exec(corm_t* db, const char* sql, corm_value_t* params, int param_count)
{
    if (!db || !db->conn || !sql) {
        return CORM_ERR_NULL;
    }
    if (param_count < 0) {
        return CORM_ERR_BOUNDS;
    }
    sqlite3* handle = (sqlite3*)db->conn;

    /* For unparameterized multi-statement SQL (e.g. migrations), iterate all
     * prepared statements rather than silently truncating after the first. */
    const char* cur = sql;
    bool        is_first = true;
    while (cur && *cur != '\0') {
        sqlite3_stmt* stmt = NULL;
        const char*   tail = NULL;
        corm_err_t    gerr = sqlite_get_stmt(db, handle, cur, is_first, &stmt, &tail);
        if (gerr != CORM_OK) {
            return gerr;
        }
        if (!stmt) {
            if (!tail || tail == cur || !sqlite_has_more_sql(tail)) {
                return CORM_OK;
            }
            cur = tail;
            is_first = false;
            continue;
        }

        bool has_more = sqlite_has_more_sql(tail);
        if (is_first && param_count > 0 && has_more) {
            sqlite3_finalize(stmt);
            corm_set_err_msg(db, "Parameterized query cannot contain multiple statements");
            corm_set_err_sql(db, cur);
            return CORM_ERR_BOUNDS;
        }

        bool cached = (is_first && !has_more && db->stmt_cache != NULL);

        if (is_first && param_count > 0) {
            corm_err_t berr = sqlite_bind_params(stmt, params, param_count);
            if (berr != CORM_OK) {
                corm_set_err_msg(db,
                                 "%s",
                                 berr == CORM_ERR_BOUNDS
                                     ? "blob or datetime parameter out of bounds"
                                     : sqlite3_errmsg(handle));
                corm_set_err_sql(db, cur);
                if (cached) {
                    sqlite_cleanup_stmt(db, cur);
                } else {
                    sqlite3_finalize(stmt);
                }
                return berr;
            }
        }

        int rc = sqlite3_step(stmt);
        /* Drain remaining rows if any (e.g. INSERT ... RETURNING) or reach DONE */
        while (rc == SQLITE_ROW) {
            rc = sqlite3_step(stmt);
        }

        if (rc != SQLITE_DONE) {
            int xrc = sqlite3_extended_errcode(handle);
            db->os_errno = xrc;
            corm_set_err_msg(db, "%s", sqlite3_errmsg(handle));
            corm_set_err_sql(db, cur);
            if (cached) {
                sqlite_cleanup_stmt(db, cur);
            } else {
                sqlite3_finalize(stmt);
            }
            return corm_map_sqlite_err(xrc);
        }

        if (cached) {
            sqlite3_reset(stmt);
            sqlite3_clear_bindings(stmt);
            return CORM_OK;
        }
        sqlite3_finalize(stmt);
        if (!has_more) {
            return CORM_OK;
        }
        cur = tail;
        is_first = false;
    }
    return CORM_OK;
}

static void
sqlite_free_rows(corm_value_t** rows, int row_count, int col_count)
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

static corm_err_t
sqlite_query(
    corm_t* db, const char* sql, corm_value_t* params, int param_count, corm_result_t** out)
{
    if (!db || !db->conn || !sql || !out) {
        return CORM_ERR_NULL;
    }
    *out = NULL;
    if (param_count < 0) {
        return CORM_ERR_BOUNDS;
    }
    sqlite3* handle = (sqlite3*)db->conn;
    int      rc;

    sqlite3_stmt* stmt = NULL;
    const char*   tail = NULL;
    corm_err_t    gerr = sqlite_get_stmt(db, handle, sql, true, &stmt, &tail);
    if (gerr != CORM_OK) {
        return gerr;
    }
    if (!stmt) {
        *out = corm_result_new(0, 0);
        return *out ? CORM_OK : CORM_ERR_NOMEM;
    }
    if (sqlite_has_more_sql(tail)) {
        sqlite3_finalize(stmt);
        corm_set_err_msg(db, "Query cannot contain multiple statements");
        corm_set_err_sql(db, sql);
        return CORM_ERR_BOUNDS;
    }

    corm_err_t berr = sqlite_bind_params(stmt, params, param_count);
    if (berr != CORM_OK) {
        corm_set_err_msg(db,
                         "%s",
                         berr == CORM_ERR_BOUNDS ? "blob or datetime parameter out of bounds"
                                                 : sqlite3_errmsg(handle));
        corm_set_err_sql(db, sql);
        sqlite_cleanup_stmt(db, sql);
        return berr;
    }

    int col_count = sqlite3_column_count(stmt);

    /* Allocate row-pointer array and column types using corm_* allocators so
     * corm_result_release() frees with the matching allocator. */
    int                row_cap = 16;
    corm_value_t**     rows = corm_calloc((size_t)row_cap, sizeof(corm_value_t*));
    corm_field_type_t* col_types = calloc((size_t)col_count, sizeof(corm_field_type_t));
    bool*              col_resolved = calloc((size_t)col_count, sizeof(bool));
    if (!rows || !col_types || !col_resolved) {
        corm_free(rows);
        free(col_types);
        free(col_resolved);
        sqlite_cleanup_stmt(db, sql);
        return CORM_ERR_NOMEM;
    }

    int row_count = 0;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        if (row_count >= row_cap) {
            if (row_cap > INT_MAX / 2) {
                sqlite_free_rows(rows, row_count, col_count);
                free(col_types);
                free(col_resolved);
                sqlite_cleanup_stmt(db, sql);
                return CORM_ERR_BOUNDS;
            }
            row_cap *= 2;
            corm_value_t** tmp = corm_realloc(rows, (size_t)row_cap * sizeof(corm_value_t*));
            if (!tmp) {
                sqlite_free_rows(rows, row_count, col_count);
                free(col_types);
                free(col_resolved);
                sqlite_cleanup_stmt(db, sql);
                return CORM_ERR_NOMEM;
            }
            rows = tmp;
        }
        /* Allocate this row's buffer (always needed, even on first insert) */
        rows[row_count] = corm_calloc((size_t)col_count, sizeof(corm_value_t));
        if (!rows[row_count]) {
            sqlite_free_rows(rows, row_count, col_count);
            free(col_types);
            free(col_resolved);
            sqlite_cleanup_stmt(db, sql);
            return CORM_ERR_NOMEM;
        }
        for (int i = 0; i < col_count; i++) {
            corm_value_t* v = &rows[row_count][i];
            int           stype = sqlite3_column_type(stmt, i);
            v->is_null = (stype == SQLITE_NULL);

            if (stype != SQLITE_NULL && !col_resolved[i]) {
                switch (stype) {
                case SQLITE_INTEGER:
                    col_types[i] = CORM_INT64;
                    break;
                case SQLITE_FLOAT:
                    col_types[i] = CORM_DOUBLE;
                    break;
                case SQLITE_BLOB:
                    col_types[i] = CORM_BLOB;
                    break;
                default: {
                    const char* decl = sqlite3_column_decltype(stmt, i);
                    if (decl) {
                        if (corm_ascii_strcasecmp(decl, "DATETIME") == 0 ||
                            corm_ascii_strncasecmp(decl, "TIMESTAMP", 9) == 0) {
                            col_types[i] = CORM_DATETIME;
                        } else if (corm_ascii_strcasecmp(decl, "JSON") == 0) {
                            col_types[i] = CORM_JSON;
                        } else {
                            col_types[i] = CORM_TEXT;
                        }
                    } else {
                        col_types[i] = CORM_TEXT;
                    }
                    break;
                }
                }
                col_resolved[i] = true;
            }

            v->type = col_types[i];
            if (v->is_null) {
                continue;
            }

            switch (col_types[i]) {
            case CORM_INT64:
                v->v.i = sqlite3_column_int64(stmt, i);
                break;
            case CORM_DOUBLE:
                v->v.f = sqlite3_column_double(stmt, i);
                break;
            case CORM_TEXT: {
                const char* txt = (const char*)sqlite3_column_text(stmt, i);
                if (!txt) {
                    if (sqlite3_errcode(handle) == SQLITE_NOMEM) {
                        sqlite_free_rows(rows, row_count + 1, col_count);
                        free(col_types);
                        free(col_resolved);
                        sqlite_cleanup_stmt(db, sql);
                        return CORM_ERR_NOMEM;
                    }
                    v->v.s = NULL;
                } else {
                    v->v.s = corm_strdup(txt);
                    if (!v->v.s) {
                        sqlite_free_rows(rows, row_count + 1, col_count);
                        free(col_types);
                        free(col_resolved);
                        sqlite_cleanup_stmt(db, sql);
                        return CORM_ERR_NOMEM;
                    }
                }
                break;
            }
            case CORM_DATETIME: {
                const char* txt = (const char*)sqlite3_column_text(stmt, i);
                if (!txt && sqlite3_errcode(handle) == SQLITE_NOMEM) {
                    sqlite_free_rows(rows, row_count + 1, col_count);
                    free(col_types);
                    free(col_resolved);
                    sqlite_cleanup_stmt(db, sql);
                    return CORM_ERR_NOMEM;
                }
                v->v.i = txt ? corm_datetime_from_iso(txt, NULL) : 0;
                break;
            }
            case CORM_JSON: {
                const char* txt = (const char*)sqlite3_column_text(stmt, i);
                if (!txt) {
                    if (sqlite3_errcode(handle) == SQLITE_NOMEM) {
                        sqlite_free_rows(rows, row_count + 1, col_count);
                        free(col_types);
                        free(col_resolved);
                        sqlite_cleanup_stmt(db, sql);
                        return CORM_ERR_NOMEM;
                    }
                    v->v.s = NULL;
                } else {
                    v->v.s = corm_strdup(txt);
                    if (!v->v.s) {
                        sqlite_free_rows(rows, row_count + 1, col_count);
                        free(col_types);
                        free(col_resolved);
                        sqlite_cleanup_stmt(db, sql);
                        return CORM_ERR_NOMEM;
                    }
                }
                break;
            }
            case CORM_BLOB: {
                const void* bdata = sqlite3_column_blob(stmt, i);
                int         n = sqlite3_column_bytes(stmt, i);
                if (n > 0) {
                    if (!bdata) {
                        sqlite_free_rows(rows, row_count + 1, col_count);
                        free(col_types);
                        free(col_resolved);
                        sqlite_cleanup_stmt(db, sql);
                        return CORM_ERR_NOMEM;
                    }
                    v->v.blob.data = corm_malloc((size_t)n);
                    if (!v->v.blob.data) {
                        sqlite_free_rows(rows, row_count + 1, col_count);
                        free(col_types);
                        free(col_resolved);
                        sqlite_cleanup_stmt(db, sql);
                        return CORM_ERR_NOMEM;
                    }
                    memcpy(v->v.blob.data, bdata, (size_t)n);
                    v->v.blob.len = (size_t)n;
                } else {
                    v->v.blob.data = NULL;
                    v->v.blob.len = 0;
                }
                break;
            }
            default:
                break;
            }
        }
        row_count++;
    }

    if (rc != SQLITE_DONE) {
        int xrc = sqlite3_extended_errcode(handle);
        db->os_errno = xrc;
        sqlite_free_rows(rows, row_count, col_count);
        free(col_types);
        free(col_resolved);
        sqlite_cleanup_stmt(db, sql);
        corm_set_err_msg(db, "%s", sqlite3_errmsg(handle));
        corm_set_err_sql(db, sql);
        return corm_map_sqlite_err(xrc);
    }

    /* Resolve any column whose rows were all NULL (or 0-row result) from declared
     * SQLite column type, then backfill earlier NULL cells' discriminator type. */
    for (int i = 0; i < col_count; i++) {
        if (!col_resolved[i]) {
            const char* decl = sqlite3_column_decltype(stmt, i);
            if (decl) {
                if (corm_ascii_strcasecmp(decl, "DATETIME") == 0 ||
                    corm_ascii_strncasecmp(decl, "TIMESTAMP", 9) == 0) {
                    col_types[i] = CORM_DATETIME;
                } else if (corm_ascii_strcasecmp(decl, "JSON") == 0) {
                    col_types[i] = CORM_JSON;
                } else if (corm_ascii_strcasecmp(decl, "INTEGER") == 0 ||
                           corm_ascii_strcasecmp(decl, "INT") == 0 ||
                           corm_ascii_strcasecmp(decl, "BIGINT") == 0 ||
                           corm_ascii_strcasecmp(decl, "BOOLEAN") == 0 ||
                           corm_ascii_strcasecmp(decl, "BOOL") == 0) {
                    col_types[i] = CORM_INT64;
                } else if (corm_ascii_strcasecmp(decl, "REAL") == 0 ||
                           corm_ascii_strcasecmp(decl, "DOUBLE") == 0 ||
                           corm_ascii_strcasecmp(decl, "FLOAT") == 0) {
                    col_types[i] = CORM_DOUBLE;
                } else if (corm_ascii_strcasecmp(decl, "BLOB") == 0) {
                    col_types[i] = CORM_BLOB;
                } else {
                    col_types[i] = CORM_TEXT;
                }
            } else {
                col_types[i] = CORM_TEXT;
            }
        }
    }
    for (int r = 0; r < row_count; r++) {
        for (int i = 0; i < col_count; i++) {
            if (rows[r][i].is_null) {
                rows[r][i].type = col_types[i];
            }
        }
    }

    /* Build result from collected rows (no intermediate flat copy) */
    corm_result_t* res = corm_result_new(col_count, 0);
    if (!res) {
        sqlite_free_rows(rows, row_count, col_count);
        free(col_types);
        free(col_resolved);
        sqlite_cleanup_stmt(db, sql);
        return CORM_ERR_NOMEM;
    }
    res->row_count = row_count;
    res->rows = rows;
    for (int i = 0; i < col_count; i++) {
        const char* cname = sqlite3_column_name(stmt, i);
        res->column_names[i] = corm_strdup(cname ? cname : "");
        if (!res->column_names[i]) {
            corm_result_release(res);
            free(col_types);
            free(col_resolved);
            sqlite_cleanup_stmt(db, sql);
            return CORM_ERR_NOMEM;
        }
        res->column_types[i] = col_types[i];
    }

    free(col_types);
    free(col_resolved);
    sqlite3_reset(stmt);
    sqlite3_clear_bindings(stmt);
    *out = res;
    return CORM_OK;
}

static corm_err_t
sqlite_begin(corm_t* db)
{
    if (!db || !db->conn) {
        return CORM_ERR_NULL;
    }
    sqlite3*    handle = (sqlite3*)db->conn;
    const char* sql = sqlite3_db_readonly(handle, "main") ? "BEGIN DEFERRED" : "BEGIN IMMEDIATE";
    return sqlite_exec(db, sql, NULL, 0);
}

static corm_err_t
sqlite_commit(corm_t* db)
{
    return sqlite_exec(db, "COMMIT", NULL, 0);
}

static corm_err_t
sqlite_rollback(corm_t* db)
{
    return sqlite_exec(db, "ROLLBACK", NULL, 0);
}

static size_t
sqlite_escape(corm_t* db, char* dst, const char* src, size_t len)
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
sqlite_describe_table(corm_t* db, const char* table_name, corm_column_info_t** out, int* count)
{
    if (!db || !db->conn || !table_name || !out || !count) {
        return CORM_ERR_NULL;
    }
    sqlite3* handle = (sqlite3*)db->conn;
    char*    sql = sqlite3_mprintf("PRAGMA table_info(\"%w\")", table_name);
    if (!sql) {
        return CORM_ERR_NOMEM;
    }

    sqlite3_stmt* stmt;
    int           prep = sqlite3_prepare_v2(handle, sql, -1, &stmt, NULL);
    sqlite3_free(sql);
    if (prep != SQLITE_OK) {
        return CORM_ERR_BACKEND;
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
            if (cap > INT_MAX / 2) {
                corm_column_info_free(*out, n);
                *out = NULL;
                sqlite3_finalize(stmt);
                return CORM_ERR_BOUNDS;
            }
            cap *= 2;
            corm_column_info_t* tmp =
                (corm_column_info_t*)corm_realloc(*out, (size_t)cap * sizeof(corm_column_info_t));
            if (!tmp) {
                corm_column_info_free(*out, n);
                *out = NULL;
                sqlite3_finalize(stmt);
                return CORM_ERR_NOMEM;
            }
            *out = tmp;
        }
        corm_column_info_t* col = &(*out)[n++];
        const char*         name = (const char*)sqlite3_column_text(stmt, 1);
        const char*         type = (const char*)sqlite3_column_text(stmt, 2);
        col->name = name ? corm_strdup(name) : NULL;
        col->type_name = type ? corm_strdup(type) : NULL;
        col->not_null = sqlite3_column_int(stmt, 3);
        col->is_pk = sqlite3_column_int(stmt, 5);
        const char* def = (const char*)sqlite3_column_text(stmt, 4);
        col->default_value = def ? corm_strdup(def) : NULL;
    }
    sqlite3_finalize(stmt);
    if (step_rc != SQLITE_DONE) {
        corm_column_info_free(*out, n);
        *out = NULL;
        return CORM_ERR_BACKEND;
    }
    *count = n;
    return CORM_OK;
}

static corm_err_t
sqlite_describe_indexes(corm_t* db, const char* table_name, corm_index_info_t** out, int* count)
{
    if (!db || !db->conn || !table_name || !out || !count) {
        return CORM_ERR_NULL;
    }
    sqlite3* handle = (sqlite3*)db->conn;

    /* %q doubles single-quotes: table_name sits inside a string literal,
     * where %w (identifier quoting) would be wrong. */
    char* sql = sqlite3_mprintf("SELECT name, \"unique\" FROM pragma_index_list('%q') "
                                "WHERE name NOT LIKE 'sqlite_%%' ORDER BY name ASC",
                                table_name);
    if (!sql) {
        return CORM_ERR_NOMEM;
    }

    sqlite3_stmt* stmt;
    int           prep = sqlite3_prepare_v2(handle, sql, -1, &stmt, NULL);
    sqlite3_free(sql);
    if (prep != SQLITE_OK) {
        return CORM_ERR_BACKEND;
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
            if (cap > INT_MAX / 2) {
                corm_index_info_free(*out, n);
                *out = NULL;
                sqlite3_finalize(stmt);
                return CORM_ERR_BOUNDS;
            }
            cap *= 2;
            corm_index_info_t* tmp =
                (corm_index_info_t*)corm_realloc(*out, (size_t)cap * sizeof(corm_index_info_t));
            if (!tmp) {
                corm_index_info_free(*out, n);
                *out = NULL;
                sqlite3_finalize(stmt);
                return CORM_ERR_NOMEM;
            }
            *out = tmp;
        }
        corm_index_info_t* info = &(*out)[n++];
        memset(info, 0, sizeof(*info));
        const char* idx_name = (const char*)sqlite3_column_text(stmt, 0);
        if (idx_name) {
            info->name = corm_strdup(idx_name);
            if (!info->name) {
                sqlite3_finalize(stmt);
                corm_index_info_free(*out, n);
                *out = NULL;
                return CORM_ERR_NOMEM;
            }
        }
        info->unique = sqlite3_column_int(stmt, 1);
    }
    sqlite3_finalize(stmt);
    if (step_rc != SQLITE_DONE) {
        corm_index_info_free(*out, n);
        *out = NULL;
        return CORM_ERR_BACKEND;
    }

    if (n == 0) {
        corm_index_info_free(*out, 0);
        *out = NULL;
        *count = 0;
        return CORM_OK;
    }

    /* Step 2: get all columns for each index in key sequence order */
    for (int i = 0; i < n; i++) {
        if (!(*out)[i].name) {
            continue;
        }
        /* Index names come from the db itself; %q keeps a hostile db file
         * from breaking out of the string literal. */
        char* idx_sql = sqlite3_mprintf(
            "SELECT name FROM pragma_index_info('%q') ORDER BY seqno ASC", (*out)[i].name);
        if (!idx_sql) {
            corm_index_info_free(*out, n);
            *out = NULL;
            return CORM_ERR_NOMEM;
        }
        if (sqlite3_prepare_v2(handle, idx_sql, -1, &stmt, NULL) != SQLITE_OK) {
            sqlite3_free(idx_sql);
            corm_index_info_free(*out, n);
            *out = NULL;
            return CORM_ERR_BACKEND;
        }
        sqlite3_free(idx_sql);
        int idx_rc;
        while ((idx_rc = sqlite3_step(stmt)) == SQLITE_ROW) {
            const char* col = (const char*)sqlite3_column_text(stmt, 0);
            corm_err_t  aerr = corm_index_info_add_column(&(*out)[i], col);
            if (aerr != CORM_OK) {
                sqlite3_finalize(stmt);
                corm_index_info_free(*out, n);
                *out = NULL;
                return aerr;
            }
        }
        if (idx_rc != SQLITE_DONE) {
            sqlite3_finalize(stmt);
            corm_index_info_free(*out, n);
            *out = NULL;
            return CORM_ERR_BACKEND;
        }
        sqlite3_finalize(stmt);
    }

    *count = n;
    return CORM_OK;
}

static int64_t
sqlite_last_id(corm_t* db)
{
    if (!db || !db->conn) {
        return 0;
    }
    sqlite3* handle = (sqlite3*)db->conn;
    return (int64_t)sqlite3_last_insert_rowid(handle);
}

static int
sqlite_affected(corm_t* db)
{
    if (!db || !db->conn) {
        return 0;
    }
    sqlite3* handle = (sqlite3*)db->conn;
    return sqlite3_changes(handle);
}

static corm_err_t
sqlite_exec2(corm_t*       db,
             const char*   sql,
             corm_value_t* params,
             int           param_count,
             int64_t*      out_last_id,
             int*          out_affected)
{
    if (!db || !db->conn || !sql) {
        return CORM_ERR_NULL;
    }
    corm_err_t err = sqlite_exec(db, sql, params, param_count);
    if (err == CORM_OK) {
        if (out_last_id != NULL) {
            *out_last_id = sqlite_last_id(db);
        }
        if (out_affected != NULL) {
            *out_affected = sqlite_affected(db);
        }
    }
    return err;
}

/* SQLite has no cross-process advisory locks: this is a documented no-op.
 * Multi-process migrations on SQLite must be externally serialized. */
static corm_err_t
sqlite_advisory_lock(corm_t* db, int64_t lock_id)
{
    (void)db;
    (void)lock_id;
    return CORM_OK;
}

static corm_err_t
sqlite_advisory_unlock(corm_t* db, int64_t lock_id)
{
    (void)db;
    (void)lock_id;
    return CORM_OK;
}

static corm_err_t
sqlite_create_index(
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
        sb_err = corm_append_quoted_ident(&sql, CORM_BACKEND_SQLITE, name);
    }
    if (sb_err == CORM_OK) {
        sb_err = corm_strbuf_append(&sql, " ON ");
    }
    if (sb_err == CORM_OK) {
        sb_err = corm_append_quoted_ident(&sql, CORM_BACKEND_SQLITE, table);
    }
    if (sb_err == CORM_OK) {
        sb_err = corm_strbuf_append(&sql, "(");
    }
    if (sb_err == CORM_OK) {
        sb_err = corm_append_quoted_ident(&sql, CORM_BACKEND_SQLITE, column);
    }
    if (sb_err == CORM_OK) {
        sb_err = corm_strbuf_append(&sql, ")");
    }
    if (sb_err != CORM_OK) {
        corm_strbuf_free(&sql);
        return sb_err;
    }

    corm_err_t err = sqlite_exec(db, corm_strbuf_cstr(&sql), NULL, 0);
    corm_strbuf_free(&sql);
    return err;
}

static corm_err_t
sqlite_drop_index(corm_t* db, const char* table, const char* name)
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
        sb_err = corm_append_quoted_ident(&sql, CORM_BACKEND_SQLITE, name);
    }
    if (sb_err != CORM_OK) {
        corm_strbuf_free(&sql);
        return sb_err;
    }

    corm_err_t err = sqlite_exec(db, corm_strbuf_cstr(&sql), NULL, 0);
    corm_strbuf_free(&sql);
    return err;
}

static corm_backend_t sqlite3_backend = {
    .name = "sqlite3",
    .type = CORM_BACKEND_SQLITE,
    .open = sqlite_open,
    .close = sqlite_close,
    .ping = sqlite_ping,
    .exec = sqlite_exec,
    .query = sqlite_query,
    .begin = sqlite_begin,
    .commit = sqlite_commit,
    .rollback = sqlite_rollback,
    .escape_string = sqlite_escape,
    .last_insert_id = sqlite_last_id,
    .rows_affected = sqlite_affected,
    .describe_table = sqlite_describe_table,
    .describe_indexes = sqlite_describe_indexes,
    .advisory_lock = sqlite_advisory_lock,
    .advisory_unlock = sqlite_advisory_unlock,
    .exec2 = sqlite_exec2,
    .create_index = sqlite_create_index,
    .drop_index = sqlite_drop_index,
    .interrupt = sqlite_interrupt,
};

/* Constructor — auto-register on load */
__attribute__((constructor)) static void
sqlite_register(void)
{
    corm_register_backend(CORM_BACKEND_SQLITE, &sqlite3_backend);
}

corm_err_t
corm_register_sqlite3_backend(void)
{
    return corm_register_backend(CORM_BACKEND_SQLITE, &sqlite3_backend);
}

#else  /* CORM_HAVE_SQLITE3 */

/* Stub — no SQLite support */
static corm_backend_t sqlite3_stub_backend = {
    .name = "sqlite3 (unavailable)",
    .type = CORM_BACKEND_SQLITE,
    .open = NULL,
    .close = NULL,
    .ping = NULL,
    .exec = NULL,
    .exec2 = NULL,
    .query = NULL,
    .begin = NULL,
    .commit = NULL,
    .rollback = NULL,
    .escape_string = NULL,
    .last_insert_id = NULL,
    .rows_affected = NULL,
    .describe_table = NULL,
};

__attribute__((constructor)) static void
sqlite_stub_register(void)
{
    corm_register_backend(CORM_BACKEND_SQLITE, &sqlite3_stub_backend);
}

corm_err_t
corm_register_sqlite3_backend(void)
{
    return corm_register_backend(CORM_BACKEND_SQLITE, &sqlite3_stub_backend);
}

#endif /* CORM_HAVE_SQLITE3 */
