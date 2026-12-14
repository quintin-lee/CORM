/* sqlite3.c — SQLite3 driver (prepared stmts, WAL, DDL introspection, error mapping). */
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef CORM_HAVE_SQLITE3
#include <sqlite3.h>
#endif

#include "corm/corm.h"

#include "internal/corm_internal.h"
#include "sqlite3_internal.h"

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
/* stmt-cache destroy callback (passed by address) — keep. */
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
        return sqlite3_bind_null(stmt, idx) == SQLITE_OK ? CORM_OK : CORM_ERR_BACKEND;
    }

    corm_err_t bcheck = corm_validate_param_bounds(CORM_BACKEND_SQLITE, val);
    if (bcheck != CORM_OK) {
        return bcheck;
    }

    int brc = SQLITE_OK;
    switch (val->type) {
    case CORM_INT:
    case CORM_INT64:
        brc = sqlite3_bind_int64(stmt, idx, val->v.i);
        break;
    case CORM_FLOAT:
    case CORM_DOUBLE:
        brc = sqlite3_bind_double(stmt, idx, val->v.f);
        break;
    case CORM_STRING:
    case CORM_TEXT:
    case CORM_JSON:
    case CORM_JSONB:
        brc = val->v.s ? sqlite3_bind_text(stmt, idx, val->v.s, -1, SQLITE_TRANSIENT)
                       : sqlite3_bind_null(stmt, idx);
        break;
    case CORM_DATETIME: {
        char iso_buf[32];
        if (!corm_datetime_to_iso(val->v.i, iso_buf, sizeof(iso_buf))) {
            return CORM_ERR_BOUNDS;
        }
        brc = sqlite3_bind_text(stmt, idx, iso_buf, -1, SQLITE_TRANSIENT);
        break;
    }
    case CORM_BOOL:
        brc = sqlite3_bind_int(stmt, idx, val->v.b ? 1 : 0);
        break;
    case CORM_BLOB: {
        static const unsigned char empty_blob = 0;
        if (val->v.blob.len > (size_t)INT_MAX) {
            return CORM_ERR_BOUNDS;
        }
        /* Pass a non-NULL sentinel for 0-byte BLOBs: sqlite3_bind_blob
         * treats NULL as SQL NULL regardless of byte length. */
        brc = (val->v.blob.len == 0)
                  ? sqlite3_bind_blob(stmt, idx, &empty_blob, 0, SQLITE_STATIC)
                  : sqlite3_bind_blob(
                        stmt, idx, val->v.blob.data, (int)val->v.blob.len, SQLITE_TRANSIENT);
        break;
    }
    default:
        return CORM_ERR_TYPE;
    }
    return (brc == SQLITE_OK) ? CORM_OK : CORM_ERR_BACKEND;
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

/* Fail closed when the caller-supplied param count does not match the number
 * of placeholders in the prepared statement: under-binding would silently
 * leave the remaining placeholders bound to SQL NULL. */
static corm_err_t
sqlite_check_param_count(corm_t* db, sqlite3_stmt* stmt, int param_count, const char* sql)
{
    int expected = sqlite3_bind_parameter_count(stmt);
    if (expected == param_count) {
        return CORM_OK;
    }
    corm_set_err_msg(db, "Parameter count mismatch: expected %d, got %d", expected, param_count);
    corm_set_err_sql(db, sql);
    return CORM_ERR_BOUNDS;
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

static void
sqlite_finish_stmt(corm_t* db, sqlite3_stmt* stmt, const char* sql, bool evict)
{
    if (!db->stmt_cache) {
        sqlite3_finalize(stmt);
    } else if (evict) {
        sqlite_cleanup_stmt(db, sql);
    } else {
        sqlite3_reset(stmt);
        sqlite3_clear_bindings(stmt);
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

corm_err_t
corm__sqlite_exec(corm_t* db, const char* sql, corm_value_t* params, int param_count)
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

        if (is_first) {
            corm_err_t pcerr = sqlite_check_param_count(db, stmt, param_count, cur);
            if (pcerr != CORM_OK) {
                if (cached) {
                    sqlite_cleanup_stmt(db, cur);
                } else {
                    sqlite3_finalize(stmt);
                }
                return pcerr;
            }
        }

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
sqlite_finalize_col_types(const corm_t*      db,
                          sqlite3_stmt*      stmt,
                          int                col_count,
                          corm_field_type_t* col_types,
                          const bool*        col_resolved,
                          corm_value_t**     rows,
                          int                row_count)
{
    for (int i = 0; i < col_count; i++) {
        if (!col_resolved[i]) {
            corm_field_type_t decl_type =
                corm__sqlite_resolve_decl_type(sqlite3_column_decltype(stmt, i));
            if (db->config.raw_datetime_as_text && decl_type == CORM_DATETIME) {
                decl_type = CORM_TEXT;
            }
            col_types[i] = decl_type;
        }
    }
    for (int r = 0; r < row_count; r++) {
        for (int i = 0; i < col_count; i++) {
            if (rows[r][i].is_null) {
                rows[r][i].type = col_types[i];
            }
        }
    }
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

    corm_err_t pcerr = sqlite_check_param_count(db, stmt, param_count, sql);
    if (pcerr != CORM_OK) {
        sqlite_finish_stmt(db, stmt, sql, true);
        return pcerr;
    }

    corm_err_t err = sqlite_bind_params(stmt, params, param_count);
    if (err != CORM_OK) {
        corm_set_err_msg(db,
                         "%s",
                         err == CORM_ERR_BOUNDS ? "blob or datetime parameter out of bounds"
                                                : sqlite3_errmsg(handle));
        corm_set_err_sql(db, sql);
        sqlite_finish_stmt(db, stmt, sql, true);
        return err;
    }

    int                col_count = sqlite3_column_count(stmt);
    int                row_count = 0;
    int                rows_to_free = 0;
    corm_value_t**     rows = NULL;
    corm_field_type_t* col_types =
        col_count > 0 ? corm_calloc((size_t)col_count, sizeof(corm_field_type_t)) : NULL;
    bool* col_resolved = col_count > 0 ? corm_calloc((size_t)col_count, sizeof(bool)) : NULL;
    corm_result_t* res = NULL;
    if (col_count > 0 && (!col_types || !col_resolved)) {
        err = CORM_ERR_NOMEM;
        goto cleanup;
    }

    err = corm__sqlite_step_query_rows(db,
                                       handle,
                                       stmt,
                                       sql,
                                       col_count,
                                       col_types,
                                       col_resolved,
                                       &rows,
                                       &row_count,
                                       &rows_to_free);
    if (err != CORM_OK) {
        goto cleanup;
    }

    sqlite_finalize_col_types(db, stmt, col_count, col_types, col_resolved, rows, row_count);

    res = corm_result_new(col_count, 0);
    if (!res) {
        err = CORM_ERR_NOMEM;
        goto cleanup;
    }
    res->row_count = row_count;
    res->rows = rows;
    rows = NULL;
    for (int i = 0; i < col_count; i++) {
        const char* cname = sqlite3_column_name(stmt, i);
        res->column_names[i] = corm_strdup(cname ? cname : "");
        if (!res->column_names[i]) {
            err = CORM_ERR_NOMEM;
            goto cleanup;
        }
        res->column_types[i] = col_types[i];
    }

    corm_free(col_types);
    corm_free(col_resolved);
    sqlite_finish_stmt(db, stmt, sql, false);
    *out = res;
    return CORM_OK;

cleanup:
    corm_result_release(res);
    if (rows) {
        corm__sqlite_free_rows(rows, rows_to_free, col_count);
    }
    corm_free(col_types);
    corm_free(col_resolved);
    sqlite_finish_stmt(db, stmt, sql, true);
    return err;
}

static corm_err_t
sqlite_begin(corm_t* db)
{
    if (!db || !db->conn) {
        return CORM_ERR_NULL;
    }
    sqlite3*    handle = (sqlite3*)db->conn;
    const char* sql = sqlite3_db_readonly(handle, "main") ? "BEGIN DEFERRED" : "BEGIN IMMEDIATE";
    return corm__sqlite_exec(db, sql, NULL, 0);
}

static corm_err_t
sqlite_commit(corm_t* db)
{
    return corm__sqlite_exec(db, "COMMIT", NULL, 0);
}

static corm_err_t
sqlite_rollback(corm_t* db)
{
    return corm__sqlite_exec(db, "ROLLBACK", NULL, 0);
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
    corm_err_t err = corm__sqlite_exec(db, sql, params, param_count);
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
sqlite_backup(corm_t* db, const char* dst_path)
{
    if (!db || !db->conn || !dst_path) {
        return CORM_ERR_NULL;
    }
    if (dst_path[0] == '\0') {
        corm_set_err_msg(db, "Backup destination path cannot be empty");
        return CORM_ERR_TYPE;
    }

    sqlite3* src = (sqlite3*)db->conn;
    sqlite3* dst = NULL;
    int      rc = sqlite3_open_v2(dst_path, &dst, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL);
    if (rc != SQLITE_OK) {
        int xrc = dst ? sqlite3_extended_errcode(dst) : rc;
        db->os_errno = xrc;
        corm_set_err_msg(db, "%s", dst ? sqlite3_errmsg(dst) : "sqlite3_open_v2 failed");
        sqlite3_close(dst);
        return corm_map_sqlite_err(xrc);
    }

    sqlite3_backup* bk = sqlite3_backup_init(dst, "main", src, "main");
    if (!bk) {
        int xrc = sqlite3_extended_errcode(dst);
        db->os_errno = xrc;
        corm_set_err_msg(db, "%s", sqlite3_errmsg(dst));
        sqlite3_close(dst);
        return corm_map_sqlite_err(xrc);
    }

    const int pages_per_step = 64;
    int       busy_ms = 5000;
    if (db->config.timeout_ms > 0) {
        busy_ms = db->config.timeout_ms > INT_MAX ? INT_MAX : db->config.timeout_ms;
    }
    int slept_ms = 0;
    do {
        rc = sqlite3_backup_step(bk, pages_per_step);
        if (rc == SQLITE_BUSY || rc == SQLITE_LOCKED) {
            if (slept_ms >= busy_ms) {
                break;
            }
            sqlite3_sleep(25);
            slept_ms += 25;
        } else {
            slept_ms = 0;
        }
    } while (rc == SQLITE_OK || rc == SQLITE_BUSY || rc == SQLITE_LOCKED);

    int finish_rc = sqlite3_backup_finish(bk);
    if (rc != SQLITE_DONE || finish_rc != SQLITE_OK) {
        int xrc = sqlite3_extended_errcode(dst);
        if (xrc == SQLITE_OK) {
            xrc = (rc != SQLITE_DONE) ? rc : finish_rc;
        }
        db->os_errno = xrc;
        corm_set_err_msg(db, "%s", sqlite3_errmsg(dst));
        sqlite3_close(dst);
        return corm_map_sqlite_err(xrc);
    }

    int close_rc = sqlite3_close(dst);
    if (close_rc != SQLITE_OK) {
        db->os_errno = close_rc;
        corm_set_err_msg(db, "sqlite3_close failed after backup");
        return corm_map_sqlite_err(close_rc);
    }
    return CORM_OK;
}

static corm_backend_t sqlite3_backend = {
    CORM_BACKEND_HEADER,
    .name = "sqlite3",
    .type = CORM_BACKEND_SQLITE,
    .open = sqlite_open,
    .close = sqlite_close,
    .ping = sqlite_ping,
    .exec = corm__sqlite_exec,
    .query = sqlite_query,
    .begin = sqlite_begin,
    .commit = sqlite_commit,
    .rollback = sqlite_rollback,
    .escape_string = corm__sqlite_escape,
    .last_insert_id = sqlite_last_id,
    .rows_affected = sqlite_affected,
    .describe_table = corm__sqlite_describe_table,
    .describe_indexes = corm__sqlite_describe_indexes,
    .advisory_lock = sqlite_advisory_lock,
    .advisory_unlock = sqlite_advisory_unlock,
    .exec2 = sqlite_exec2,
    .create_index = corm__sqlite_create_index,
    .drop_index = corm__sqlite_drop_index,
    .interrupt = sqlite_interrupt,
    .backup = sqlite_backup,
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
    CORM_BACKEND_HEADER,
    .name = "sqlite3 (unavailable)",
    .type = CORM_BACKEND_SQLITE,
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
