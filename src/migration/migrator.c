#include "corm/corm.h"
#include "internal/corm_internal.h"
#include <string.h>

/* ── Migration Versioning System ── */

/* Internal tracking table name */
#define MIGRATIONS_TABLE "_corm_migrations"

/* Maximum number of registered migrations */
#define MAX_MIGRATIONS 1024

#define CORM_MIGRATION_LOCK_ID 0x434F524D /* 'CORM' */

struct corm_migrator {
    corm_t*          db;
    corm_migration_t migrations[MAX_MIGRATIONS];
    int              count;
};

/* ── Helpers ── */

static const char*
migrations_table_sql(const corm_t* db)
{
    if (db && db->backend && db->backend->type == CORM_BACKEND_ORACLE) {
        /* Oracle unquoted identifiers cannot begin with '_'. */
        return "\"" MIGRATIONS_TABLE "\"";
    }
    return MIGRATIONS_TABLE;
}

static corm_err_t
ensure_tracking_table(corm_t* db)
{
    corm_backend_type_t bt = (db && db->backend) ? db->backend->type : CORM_BACKEND_SQLITE;
    if (bt == CORM_BACKEND_ORACLE) {
        if (db->backend->describe_table) {
            corm_column_info_t* cols = NULL;
            int                 col_cnt = 0;
            corm_err_t derr = db->backend->describe_table(db, MIGRATIONS_TABLE, &cols, &col_cnt);
            corm_column_info_free(cols, col_cnt);
            if (derr == CORM_OK && col_cnt > 0) {
                return CORM_OK;
            }
        }
        return corm_exec(db,
                         "CREATE TABLE \"" MIGRATIONS_TABLE
                         "\" (name VARCHAR2(255) PRIMARY KEY, applied_at NUMBER(19) NOT NULL)");
    }

    const char* name_col =
        (bt == CORM_BACKEND_MYSQL) ? "name VARCHAR(255) PRIMARY KEY, " : "name TEXT PRIMARY KEY, ";
    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    corm_err_t sb_err = corm_strbuf_appendf(&sql,
                                            "CREATE TABLE IF NOT EXISTS " MIGRATIONS_TABLE " ("
                                            "%s"
                                            "applied_at BIGINT NOT NULL"
                                            ")",
                                            name_col);
    if (sb_err != CORM_OK) {
        corm_strbuf_free(&sql);
        return sb_err;
    }
    corm_err_t err = corm_exec(db, corm_strbuf_cstr(&sql));
    corm_strbuf_free(&sql);
    return err;
}

static corm_err_t
build_rollback_select_sql(const corm_t* db, corm_strbuf_t* sql, int steps)
{
    if (db->backend && db->backend->type == CORM_BACKEND_ORACLE) {
        return corm_strbuf_appendf(sql,
                                   "SELECT name FROM %s"
                                   " ORDER BY applied_at DESC, name DESC"
                                   " FETCH NEXT %d ROWS ONLY",
                                   migrations_table_sql(db),
                                   steps);
    }
    return corm_strbuf_appendf(sql,
                               "SELECT name FROM %s"
                               " ORDER BY applied_at DESC, name DESC LIMIT %d",
                               migrations_table_sql(db),
                               steps);
}

/* Build a dialect-aware placeholder string for index 0 (e.g. "?" or "$1"). */
static void
placeholder1(corm_t* db, char* buf, size_t bufsz)
{
    corm_dialect_placeholder_str(db->backend->type, 0, buf, bufsz);
}

/* Check if a migration name is already in the tracking table.
 * Returns CORM_OK with *applied set to 1/0, or the backend error. */
static corm_err_t
is_migration_applied(corm_t* db, const char* name, int* applied)
{
    char ph[16];
    placeholder1(db, ph, sizeof(ph));

    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    corm_err_t sb_err =
        corm_strbuf_appendf(&sql, "SELECT 1 FROM %s WHERE name = %s", migrations_table_sql(db), ph);
    if (sb_err != CORM_OK) {
        corm_strbuf_free(&sql);
        return sb_err;
    }

    corm_value_t   param = {.type = CORM_STRING, .is_null = false, .v.s = (char*)name};
    corm_result_t* res = NULL;
    corm_err_t     err = corm_raw_params(db, corm_strbuf_cstr(&sql), &param, 1, &res);
    corm_strbuf_free(&sql);
    if (err != CORM_OK) {
        corm_result_release(res);
        return err;
    }
    *applied = (res && res->row_count > 0 && !res->rows[0][0].is_null) ? 1 : 0;
    corm_result_release(res);
    return CORM_OK;
}

/* ── Public API ── */

corm_err_t
corm_migrator_create(corm_t* db, corm_migrator_t** out)
{
    if (!db || !out) {
        return CORM_ERR_NULL;
    }

    corm_migrator_t* m = (corm_migrator_t*)corm_calloc(1, sizeof(corm_migrator_t));
    if (!m) {
        return CORM_ERR_NOMEM;
    }
    m->db = db;
    m->count = 0;

    corm_err_t err = ensure_tracking_table(db);
    if (err != CORM_OK) {
        corm_free(m);
        return err;
    }

    *out = m;
    return CORM_OK;
}

corm_err_t
corm_migrator_add(corm_migrator_t* m, const corm_migration_t* migration)
{
    if (!m || !migration || !migration->name || !migration->up_sql) {
        return CORM_ERR_NULL;
    }
    if (migration->struct_size != 0 &&
        migration->struct_size < offsetof(corm_migration_t, up_sql) + sizeof(const char*)) {
        return CORM_ERR_MISMATCH;
    }
    if (m->count >= MAX_MIGRATIONS) {
        return CORM_ERR_BOUNDS;
    }

    const char* down_sql =
        (migration->struct_size == 0 || migration->struct_size >= sizeof(corm_migration_t))
            ? migration->down_sql
            : NULL;
    int idx = m->count;
    m->migrations[idx].struct_size = sizeof(corm_migration_t);
    m->migrations[idx].name = corm_strdup(migration->name);
    m->migrations[idx].up_sql = corm_strdup(migration->up_sql);
    m->migrations[idx].down_sql = down_sql ? corm_strdup(down_sql) : NULL;

    if (!m->migrations[idx].name || !m->migrations[idx].up_sql ||
        (down_sql && !m->migrations[idx].down_sql)) {
        corm_free((void*)m->migrations[idx].name);
        corm_free((void*)m->migrations[idx].up_sql);
        corm_free((void*)m->migrations[idx].down_sql);
        return CORM_ERR_NOMEM;
    }
    m->count++;
    return CORM_OK;
}

static corm_err_t
lock_migrations(corm_t* db)
{
    if (db && db->backend && db->backend->advisory_lock) {
        return db->backend->advisory_lock(db, CORM_MIGRATION_LOCK_ID);
    }
    return CORM_OK;
}

static void
unlock_migrations(corm_t* db)
{
    if (db && db->backend && db->backend->advisory_unlock) {
        db->backend->advisory_unlock(db, CORM_MIGRATION_LOCK_ID);
    }
}

corm_err_t
corm_migrator_up(corm_migrator_t* m, int steps)
{
    if (!m) {
        return CORM_ERR_NULL;
    }

    corm_err_t err = lock_migrations(m->db);
    if (err != CORM_OK) {
        return err;
    }

    err = corm_begin(m->db);
    if (err != CORM_OK) {
        unlock_migrations(m->db);
        return err;
    }

    /* Build parameterized INSERT SQL once */
    char ph1[16], ph2[16];
    corm_dialect_placeholder_str(m->db->backend->type, 0, ph1, sizeof(ph1));
    corm_dialect_placeholder_str(m->db->backend->type, 1, ph2, sizeof(ph2));
    corm_strbuf_t insert_sql;
    corm_strbuf_init(&insert_sql);
    if (corm_strbuf_appendf(&insert_sql,
                            "INSERT INTO %s (name, applied_at) VALUES (%s, %s)",
                            migrations_table_sql(m->db),
                            ph1,
                            ph2) != CORM_OK) {
        corm_strbuf_free(&insert_sql);
        corm_rollback(m->db);
        unlock_migrations(m->db);
        return CORM_ERR_NOMEM;
    }

    int applied = 0;
    for (int i = 0; i < m->count; i++) {
        if (steps > 0 && applied >= steps) {
            break;
        }

        int applied_now = 0;
        err = is_migration_applied(m->db, m->migrations[i].name, &applied_now);
        if (err != CORM_OK) {
            corm_strbuf_free(&insert_sql);
            corm_rollback(m->db);
            unlock_migrations(m->db);
            return err;
        }
        if (applied_now) {
            continue;
        }

        /* Run the up SQL */
        err = corm_exec(m->db, m->migrations[i].up_sql);
        if (err != CORM_OK) {
            corm_strbuf_free(&insert_sql);
            corm_rollback(m->db);
            unlock_migrations(m->db);
            return err;
        }

        /* Record in tracking table with parameterized query */
        corm_value_t params[2] = {
            {.type = CORM_STRING, .is_null = false, .v.s = (char*)m->migrations[i].name},
            {.type = CORM_INT64,  .is_null = false, .v.i = (int64_t)time(NULL)         },
        };
        err = corm_exec_params(m->db, corm_strbuf_cstr(&insert_sql), params, 2);
        if (err != CORM_OK) {
            corm_strbuf_free(&insert_sql);
            corm_rollback(m->db);
            unlock_migrations(m->db);
            return err;
        }

        applied++;
    }

    corm_strbuf_free(&insert_sql);
    corm_err_t commit_err = corm_commit(m->db);
    if (commit_err != CORM_OK) {
        corm_rollback_if_active(m->db);
    }
    unlock_migrations(m->db);
    if (commit_err == CORM_OK && applied > 0) {
        (void)corm_cache_invalidate_all_registered(m->db);
    }
    return commit_err;
}

corm_err_t
corm_migrator_down(corm_migrator_t* m, int steps)
{
    if (!m) {
        return CORM_ERR_NULL;
    }
    if (steps <= 0) {
        return CORM_ERR_BOUNDS;
    }

    corm_err_t err = lock_migrations(m->db);
    if (err != CORM_OK) {
        return err;
    }

    err = corm_begin(m->db);
    if (err != CORM_OK) {
        unlock_migrations(m->db);
        return err;
    }

    /* Query the most recently applied migration names, ordered most recent first.
     * Portable across backends: rowid is SQLite-only, so order by the
     * recorded timestamp (name breaks same-second ties deterministically). */
    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    if (build_rollback_select_sql(m->db, &sql, steps) != CORM_OK) {
        corm_strbuf_free(&sql);
        corm_rollback(m->db);
        unlock_migrations(m->db);
        return CORM_ERR_NOMEM;
    }
    corm_result_t* res = NULL;
    err = corm_raw(m->db, corm_strbuf_cstr(&sql), &res);
    corm_strbuf_free(&sql);
    if (err != CORM_OK) {
        corm_rollback(m->db);
        unlock_migrations(m->db);
        return err;
    }

    if (!res || res->row_count == 0) {
        corm_result_release(res);
        corm_commit(m->db);
        unlock_migrations(m->db);
        return CORM_OK; /* nothing to roll back */
    }

    /* Build parameterized DELETE SQL once */
    char ph[16];
    placeholder1(m->db, ph, sizeof(ph));
    corm_strbuf_t del_sql;
    corm_strbuf_init(&del_sql);
    if (corm_strbuf_appendf(
            &del_sql, "DELETE FROM %s WHERE name = %s", migrations_table_sql(m->db), ph) !=
        CORM_OK) {
        corm_strbuf_free(&del_sql);
        corm_result_release(res);
        corm_rollback(m->db);
        unlock_migrations(m->db);
        return CORM_ERR_NOMEM;
    }

    /* Roll back newest-first (LIFO; SELECT already orders DESC) */
    for (int r = 0; r < res->row_count; r++) {
        const char* name = corm_result_string(res, r, 0);
        if (!name) {
            continue;
        }

        /* Find the migration by name to get down_sql */
        corm_migration_t* found = NULL;
        for (int i = 0; i < m->count; i++) {
            if (strcmp(m->migrations[i].name, name) == 0) {
                found = &m->migrations[i];
                break;
            }
        }

        if (!found || !found->down_sql) {
            corm_strbuf_free(&del_sql);
            corm_result_release(res);
            corm_rollback(m->db);
            unlock_migrations(m->db);
            return CORM_ERR_TYPE; /* irreversible migration */
        }

        /* Run down SQL */
        err = corm_exec(m->db, found->down_sql);
        if (err != CORM_OK) {
            corm_strbuf_free(&del_sql);
            corm_result_release(res);
            corm_rollback(m->db);
            unlock_migrations(m->db);
            return err;
        }

        /* Remove from tracking table with parameterized query */
        corm_value_t param = {.type = CORM_STRING, .is_null = false, .v.s = (char*)name};
        err = corm_exec_params(m->db, corm_strbuf_cstr(&del_sql), &param, 1);
        if (err != CORM_OK) {
            corm_strbuf_free(&del_sql);
            corm_result_release(res);
            corm_rollback(m->db);
            unlock_migrations(m->db);
            return err;
        }
    }

    corm_strbuf_free(&del_sql);
    corm_result_release(res);
    corm_err_t commit_err = corm_commit(m->db);
    if (commit_err != CORM_OK) {
        corm_rollback_if_active(m->db);
    }
    unlock_migrations(m->db);
    if (commit_err == CORM_OK) {
        (void)corm_cache_invalidate_all_registered(m->db);
    }
    return commit_err;
}

corm_err_t
corm_migrator_status(corm_migrator_t* m, corm_migration_info_t** out, int* count)
{
    if (!m || !out || !count) {
        return CORM_ERR_NULL;
    }
    if (m->count == 0) {
        *out = NULL;
        *count = 0;
        return CORM_OK;
    }

    corm_migration_info_t* info =
        (corm_migration_info_t*)corm_calloc((size_t)m->count, sizeof(corm_migration_info_t));
    if (!info) {
        return CORM_ERR_NOMEM;
    }

    /* Build parameterized query for applied_at lookup once */
    char ph[16];
    placeholder1(m->db, ph, sizeof(ph));
    corm_strbuf_t at_sql;
    corm_strbuf_init(&at_sql);
    if (corm_strbuf_appendf(&at_sql,
                            "SELECT applied_at FROM %s WHERE name = %s",
                            migrations_table_sql(m->db),
                            ph) != CORM_OK) {
        corm_strbuf_free(&at_sql);
        corm_free(info);
        return CORM_ERR_NOMEM;
    }

    int written = 0;
    for (int i = 0; i < m->count; i++) {
        int n =
            snprintf(info[written].name, sizeof(info[written].name), "%s", m->migrations[i].name);
        if (n < 0 || n >= (int)sizeof(info[written].name)) {
            corm_strbuf_free(&at_sql);
            corm_free(info);
            return CORM_ERR_BOUNDS;
        }

        int        applied = 0;
        corm_err_t aerr = is_migration_applied(m->db, m->migrations[i].name, &applied);
        if (aerr != CORM_OK) {
            corm_strbuf_free(&at_sql);
            corm_free(info);
            return aerr;
        }
        info[written].applied = applied;

        if (applied) {
            /* Fetch applied_at timestamp with parameterized query */
            corm_value_t param = {
                .type = CORM_STRING, .is_null = false, .v.s = (char*)m->migrations[i].name};
            corm_result_t* res = NULL;
            corm_err_t     err = corm_raw_params(m->db, corm_strbuf_cstr(&at_sql), &param, 1, &res);
            if (err != CORM_OK) {
                corm_result_release(res);
                corm_strbuf_free(&at_sql);
                corm_free(info);
                return err;
            }
            if (res && res->row_count > 0) {
                info[written].applied_at = corm_result_int(res, 0, 0);
            }
            corm_result_release(res);
        } else {
            info[written].applied_at = 0;
        }

        written++;
    }

    corm_strbuf_free(&at_sql);
    *out = info;
    *count = written;
    return CORM_OK;
}

void
corm_migrator_info_free(corm_migration_info_t* info, int count)
{
    (void)count;
    corm_free(info);
}

corm_err_t
corm_migrator_reset(corm_migrator_t* m)
{
    if (!m) {
        return CORM_ERR_NULL;
    }

    /* Rollback everything (propagate irreversible-migration CORM_ERR_TYPE etc.) */
    corm_err_t err = corm_migrator_down(m, MAX_MIGRATIONS);
    if (err != CORM_OK) {
        return err;
    }

    /* Re-run all */
    return corm_migrator_up(m, 0);
}

void
corm_migrator_free(corm_migrator_t* m)
{
    if (!m) {
        return;
    }
    for (int i = 0; i < m->count; i++) {
        corm_free((void*)m->migrations[i].name);
        corm_free((void*)m->migrations[i].up_sql);
        corm_free((void*)m->migrations[i].down_sql);
    }
    corm_free(m);
}
