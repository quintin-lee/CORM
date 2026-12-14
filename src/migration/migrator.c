/**
 * @file migrator.c
 * @brief Advisory-locked versioned schema migration runner, checksum verification, and baseline.
 */
#include "migrator_internal.h"
#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

/* ── Helpers ── */

static const char*
migrations_table_sql(const corm_migrator_t* m)
{
    return m->table_sql;
}

static corm_err_t
init_migrator_table_name(corm_migrator_t* m, const char* table_name)
{
    const char* name = table_name ? table_name : CORM_MIGRATIONS_TABLE;
    if (!corm_is_simple_identifier(name) || strlen(name) > CORM_MIGRATIONS_TABLE_MAX_LEN) {
        corm_set_error(m->db,
                       CORM_ERR_TYPE,
                       "Invalid migration table name '%.64s' (must match [A-Za-z_][A-Za-z0-9_]*, "
                       "max %d chars)",
                       name,
                       CORM_MIGRATIONS_TABLE_MAX_LEN);
        return CORM_ERR_TYPE;
    }
    snprintf(m->table_name, sizeof(m->table_name), "%s", name);
    if (m->db && m->db->backend && m->db->backend->type == CORM_BACKEND_ORACLE) {
        /* Oracle unquoted identifiers cannot begin with '_' and fold to uppercase. */
        snprintf(m->table_sql, sizeof(m->table_sql), "\"%s\"", m->table_name);
    } else {
        snprintf(m->table_sql, sizeof(m->table_sql), "%s", m->table_name);
    }
    return CORM_OK;
}

/* Parse a positive numeric version from `V<digits>__...` or `<digits>_...`. */
int64_t
corm_migrator_parse_version(const char* name)
{
    if (!name || !name[0]) {
        return 0;
    }
    const char* p = name;
    bool        v_prefix = false;
    if (*p == 'V') {
        v_prefix = true;
        p++;
    }
    if (!isdigit((unsigned char)*p)) {
        return 0;
    }
    int64_t val = 0;
    while (isdigit((unsigned char)*p)) {
        int d = *p - '0';
        if (val > (INT64_MAX - d) / 10) {
            return 0;
        }
        val = val * 10 + d;
        p++;
    }
    if (val <= 0) {
        return 0;
    }
    if (v_prefix) {
        return (p[0] == '_' && p[1] == '_' && p[2] != '\0') ? val : 0;
    }
    return (p[0] == '_' && p[1] != '\0') ? val : 0;
}

void
corm_migrator_compute_checksum(const char* sql, char out_hex[65])
{
    static const char hex[] = "0123456789abcdef";
    uint8_t           digest[32];
    const char*       s = sql ? sql : "";
    corm_sha256_bytes(s, strlen(s), digest);
    for (int i = 0; i < 32; i++) {
        out_hex[i * 2] = hex[(digest[i] >> 4) & 0x0F];
        out_hex[i * 2 + 1] = hex[digest[i] & 0x0F];
    }
    out_hex[64] = '\0';
}

static bool
table_has_checksum_column(const corm_migrator_t* m, bool* out_table_exists)
{
    *out_table_exists = false;
    corm_t* db = m ? m->db : NULL;
    if (!db || !db->backend || !db->backend->describe_table) {
        return false;
    }
    corm_column_info_t* cols = NULL;
    int                 col_cnt = 0;
    corm_err_t          derr = db->backend->describe_table(db, m->table_name, &cols, &col_cnt);
    bool                has_checksum = false;
    if (derr == CORM_OK && col_cnt > 0) {
        *out_table_exists = true;
        for (int i = 0; i < col_cnt; i++) {
            if (cols[i].name && strcmp(cols[i].name, "checksum") == 0) {
                has_checksum = true;
                break;
            }
            if (cols[i].name && strcmp(cols[i].name, "CHECKSUM") == 0) {
                has_checksum = true;
                break;
            }
        }
    }
    corm_column_info_free(cols, col_cnt);
    return has_checksum;
}

static corm_err_t
ensure_checksum_column(const corm_migrator_t* m, corm_backend_type_t bt)
{
    bool table_exists = false;
    if (table_has_checksum_column(m, &table_exists) || !table_exists) {
        return CORM_OK;
    }
    const char* alter_tail = (bt == CORM_BACKEND_ORACLE) ? "ADD (checksum VARCHAR2(64) DEFAULT '')"
                             : (bt == CORM_BACKEND_MYSQL)
                                 ? "ADD COLUMN checksum VARCHAR(64) NOT NULL DEFAULT ''"
                                 : "ADD COLUMN checksum TEXT NOT NULL DEFAULT ''";
    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    corm_err_t sb_err =
        corm_strbuf_appendf(&sql, "ALTER TABLE %s %s", migrations_table_sql(m), alter_tail);
    if (sb_err != CORM_OK) {
        corm_strbuf_free(&sql);
        return sb_err;
    }
    corm_err_t err = corm_exec(m->db, corm_strbuf_cstr(&sql));
    corm_strbuf_free(&sql);
    return err;
}

static corm_err_t
ensure_tracking_table(const corm_migrator_t* m)
{
    corm_t*             db = m->db;
    corm_backend_type_t bt = (db && db->backend) ? db->backend->type : CORM_BACKEND_SQLITE;
    corm_strbuf_t       sql;
    corm_strbuf_init(&sql);

    if (bt == CORM_BACKEND_ORACLE) {
        bool exists = false;
        bool has_cs = table_has_checksum_column(m, &exists);
        if (exists) {
            corm_strbuf_free(&sql);
            return has_cs ? CORM_OK : ensure_checksum_column(m, bt);
        }
        corm_err_t sb_err = corm_strbuf_appendf(
            &sql,
            "CREATE TABLE %s (name VARCHAR2(255) PRIMARY KEY, applied_at NUMBER(19) NOT NULL, "
            "checksum VARCHAR2(64) DEFAULT '')",
            migrations_table_sql(m));
        if (sb_err != CORM_OK) {
            corm_strbuf_free(&sql);
            return sb_err;
        }
        corm_err_t err = corm_exec(db, corm_strbuf_cstr(&sql));
        corm_strbuf_free(&sql);
        return err;
    }

    const char* cols_sql = (bt == CORM_BACKEND_MYSQL)
                               ? "name VARCHAR(255) PRIMARY KEY, applied_at BIGINT NOT NULL, "
                                 "checksum VARCHAR(64) NOT NULL DEFAULT ''"
                               : "name TEXT PRIMARY KEY, applied_at BIGINT NOT NULL, "
                                 "checksum TEXT NOT NULL DEFAULT ''";
    corm_err_t  sb_err = corm_strbuf_appendf(
        &sql, "CREATE TABLE IF NOT EXISTS %s (%s)", migrations_table_sql(m), cols_sql);
    if (sb_err != CORM_OK) {
        corm_strbuf_free(&sql);
        return sb_err;
    }
    corm_err_t err = corm_exec(db, corm_strbuf_cstr(&sql));
    corm_strbuf_free(&sql);
    if (err != CORM_OK) {
        return err;
    }
    return ensure_checksum_column(m, bt);
}

static corm_err_t
build_rollback_select_sql(const corm_migrator_t* m, corm_strbuf_t* sql, int steps)
{
    if (m->db->backend && m->db->backend->type == CORM_BACKEND_ORACLE) {
        return corm_strbuf_appendf(sql,
                                   "SELECT name FROM %s"
                                   " ORDER BY applied_at DESC, name DESC"
                                   " FETCH NEXT %d ROWS ONLY",
                                   migrations_table_sql(m),
                                   steps);
    }
    return corm_strbuf_appendf(sql,
                               "SELECT name FROM %s"
                               " ORDER BY applied_at DESC, name DESC LIMIT %d",
                               migrations_table_sql(m),
                               steps);
}

/* Build a dialect-aware placeholder string for index 0 (e.g. "?" or "$1"). */
static void
placeholder1(corm_t* db, char* buf, size_t bufsz)
{
    corm_dialect_placeholder_str(db->backend->type, 0, buf, bufsz);
}

static corm_err_t
build_insert_tracking_sql(const corm_migrator_t* m, corm_strbuf_t* out)
{
    char ph1[16], ph2[16], ph3[16];
    corm_dialect_placeholder_str(m->db->backend->type, 0, ph1, sizeof(ph1));
    corm_dialect_placeholder_str(m->db->backend->type, 1, ph2, sizeof(ph2));
    corm_dialect_placeholder_str(m->db->backend->type, 2, ph3, sizeof(ph3));
    return corm_strbuf_appendf(out,
                               "INSERT INTO %s (name, applied_at, checksum) VALUES (%s, %s, %s)",
                               migrations_table_sql(m),
                               ph1,
                               ph2,
                               ph3);
}

/* Query whether `name` is applied and (optionally) copy its stored checksum. */
static corm_err_t
lookup_migration_record(const corm_migrator_t* m,
                        const char*            name,
                        int*                   applied,
                        char*                  checksum_out,
                        size_t                 checksum_sz)
{
    corm_t* db = m->db;
    if (checksum_out && checksum_sz > 0) {
        checksum_out[0] = '\0';
    }
    char ph[16];
    placeholder1(db, ph, sizeof(ph));

    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    corm_err_t sb_err = corm_strbuf_appendf(
        &sql, "SELECT checksum FROM %s WHERE name = %s", migrations_table_sql(m), ph);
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
    if (res && res->row_count > 0) {
        *applied = 1;
        const char* cs = corm_result_string(res, 0, 0);
        if (cs && checksum_out && checksum_sz > 0) {
            snprintf(checksum_out, checksum_sz, "%s", cs);
        }
    } else {
        *applied = 0;
    }
    corm_result_release(res);
    return CORM_OK;
}

static corm_err_t
verify_entry_checksum(corm_t* db, const corm_migrator_entry_t* entry, const char* stored_cs)
{
    if (!stored_cs || stored_cs[0] == '\0') {
        return CORM_OK;
    }
    if (strcmp(stored_cs, entry->checksum) != 0) {
        corm_set_error(db,
                       CORM_ERR_MISMATCH,
                       "Migration checksum mismatch for '%s' (expected %.16s..., got %.16s...)",
                       entry->desc.name,
                       stored_cs,
                       entry->checksum);
        return CORM_ERR_MISMATCH;
    }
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
corm_migrator_add_entry(
    corm_migrator_t* m, const char* name, const char* up_sql, const char* down_sql, int64_t version)
{
    if (!m || !name || !up_sql) {
        return CORM_ERR_NULL;
    }
    if (m->count >= CORM_MAX_MIGRATIONS) {
        return CORM_ERR_BOUNDS;
    }

    int                    idx = m->count;
    corm_migrator_entry_t* e = &m->entries[idx];
    memset(e, 0, sizeof(*e));
    e->desc.struct_size = sizeof(corm_migration_t);
    e->desc.name = corm_strdup(name);
    e->desc.up_sql = corm_strdup(up_sql);
    e->desc.down_sql = down_sql ? corm_strdup(down_sql) : NULL;

    if (!e->desc.name || !e->desc.up_sql || (down_sql && !e->desc.down_sql)) {
        corm_free((void*)e->desc.name);
        corm_free((void*)e->desc.up_sql);
        corm_free((void*)e->desc.down_sql);
        memset(e, 0, sizeof(*e));
        return CORM_ERR_NOMEM;
    }
    e->version = version > 0 ? version : corm_migrator_parse_version(name);
    corm_migrator_compute_checksum(up_sql, e->checksum);
    m->count++;
    return CORM_OK;
}

/* ── Public API ── */

corm_err_t
corm_migrator_create_with_table(corm_t* db, const char* table_name, corm_migrator_t** out)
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

    corm_err_t err = init_migrator_table_name(m, table_name);
    if (err != CORM_OK) {
        corm_free(m);
        return err;
    }

    err = ensure_tracking_table(m);
    if (err != CORM_OK) {
        corm_free(m);
        return err;
    }

    *out = m;
    return CORM_OK;
}

corm_err_t
corm_migrator_create(corm_t* db, corm_migrator_t** out)
{
    return corm_migrator_create_with_table(db, NULL, out);
}

const char*
corm_migrator_table_name(const corm_migrator_t* m)
{
    return m ? m->table_name : NULL;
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
    const char* down_sql =
        (migration->struct_size == 0 || migration->struct_size >= sizeof(corm_migration_t))
            ? migration->down_sql
            : NULL;
    return corm_migrator_add_entry(m, migration->name, migration->up_sql, down_sql, 0);
}

corm_err_t
corm_migrator_verify(corm_migrator_t* m)
{
    if (!m) {
        return CORM_ERR_NULL;
    }
    for (int i = 0; i < m->count; i++) {
        int        applied = 0;
        char       stored_cs[65];
        corm_err_t err = lookup_migration_record(
            m, m->entries[i].desc.name, &applied, stored_cs, sizeof(stored_cs));
        if (err != CORM_OK) {
            return err;
        }
        if (applied) {
            err = verify_entry_checksum(m->db, &m->entries[i], stored_cs);
            if (err != CORM_OK) {
                return err;
            }
        }
    }
    return CORM_OK;
}

corm_err_t
corm_migrator_baseline(corm_migrator_t* m, int64_t baseline_version)
{
    if (!m) {
        return CORM_ERR_NULL;
    }
    if (baseline_version <= 0) {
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

    corm_strbuf_t insert_sql;
    corm_strbuf_init(&insert_sql);
    if (build_insert_tracking_sql(m, &insert_sql) != CORM_OK) {
        corm_strbuf_free(&insert_sql);
        corm_rollback(m->db);
        unlock_migrations(m->db);
        return CORM_ERR_NOMEM;
    }

    for (int i = 0; i < m->count; i++) {
        corm_migrator_entry_t* e = &m->entries[i];
        if (e->version <= 0 || e->version > baseline_version) {
            continue;
        }
        int  applied_now = 0;
        char stored_cs[65];
        err = lookup_migration_record(m, e->desc.name, &applied_now, stored_cs, sizeof(stored_cs));
        if (err != CORM_OK) {
            goto fail_tx;
        }
        if (applied_now) {
            continue;
        }
        corm_value_t params[3] = {
            {.type = CORM_STRING, .is_null = false, .v.s = (char*)e->desc.name},
            {.type = CORM_INT64,  .is_null = false, .v.i = (int64_t)time(NULL)},
            {.type = CORM_STRING, .is_null = false, .v.s = e->checksum        },
        };
        err = corm_exec_params(m->db, corm_strbuf_cstr(&insert_sql), params, 3);
        if (err != CORM_OK) {
            goto fail_tx;
        }
    }

    corm_strbuf_free(&insert_sql);
    corm_err_t commit_err = corm_commit(m->db);
    if (commit_err != CORM_OK) {
        corm_rollback_if_active(m->db);
    }
    unlock_migrations(m->db);
    return commit_err;

fail_tx:
    corm_strbuf_free(&insert_sql);
    corm_rollback(m->db);
    unlock_migrations(m->db);
    return err;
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

    corm_strbuf_t insert_sql;
    corm_strbuf_init(&insert_sql);
    if (build_insert_tracking_sql(m, &insert_sql) != CORM_OK) {
        corm_strbuf_free(&insert_sql);
        corm_rollback(m->db);
        unlock_migrations(m->db);
        return CORM_ERR_NOMEM;
    }

    int     applied = 0;
    int64_t last_ts = 0;
    for (int i = 0; i < m->count; i++) {
        corm_migrator_entry_t* e = &m->entries[i];
        int                    applied_now = 0;
        char                   stored_cs[65];
        err = lookup_migration_record(m, e->desc.name, &applied_now, stored_cs, sizeof(stored_cs));
        if (err != CORM_OK) {
            goto fail_tx;
        }
        if (applied_now) {
            err = verify_entry_checksum(m->db, e, stored_cs);
            if (err != CORM_OK) {
                goto fail_tx;
            }
            continue;
        }
        if (steps > 0 && applied >= steps) {
            continue;
        }

        err = corm_exec(m->db, e->desc.up_sql);
        if (err != CORM_OK) {
            goto fail_tx;
        }

        int64_t ts = (int64_t)time(NULL);
        if (ts <= last_ts) {
            ts = last_ts + 1;
        }
        last_ts = ts;

        corm_value_t params[3] = {
            {.type = CORM_STRING, .is_null = false, .v.s = (char*)e->desc.name},
            {.type = CORM_INT64,  .is_null = false, .v.i = ts                 },
            {.type = CORM_STRING, .is_null = false, .v.s = e->checksum        },
        };
        err = corm_exec_params(m->db, corm_strbuf_cstr(&insert_sql), params, 3);
        if (err != CORM_OK) {
            goto fail_tx;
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
        corm_err_t cerr = corm_cache_invalidate_all_registered(m->db);
        if (cerr != CORM_OK) {
            return cerr;
        }
    }
    return commit_err;

fail_tx:
    corm_strbuf_free(&insert_sql);
    corm_rollback(m->db);
    unlock_migrations(m->db);
    return err;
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

    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    if (build_rollback_select_sql(m, &sql, steps) != CORM_OK) {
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
        corm_err_t commit_err = corm_commit(m->db);
        unlock_migrations(m->db);
        return commit_err;
    }

    char ph[16];
    placeholder1(m->db, ph, sizeof(ph));
    corm_strbuf_t del_sql;
    corm_strbuf_init(&del_sql);
    if (corm_strbuf_appendf(
            &del_sql, "DELETE FROM %s WHERE name = %s", migrations_table_sql(m), ph) != CORM_OK) {
        corm_strbuf_free(&del_sql);
        corm_result_release(res);
        corm_rollback(m->db);
        unlock_migrations(m->db);
        return CORM_ERR_NOMEM;
    }

    for (int r = 0; r < res->row_count; r++) {
        const char* name = corm_result_string(res, r, 0);
        if (!name) {
            continue;
        }

        corm_migration_t* found = NULL;
        for (int i = 0; i < m->count; i++) {
            if (strcmp(m->entries[i].desc.name, name) == 0) {
                found = &m->entries[i].desc;
                break;
            }
        }

        if (!found || !found->down_sql) {
            corm_strbuf_free(&del_sql);
            corm_result_release(res);
            corm_rollback(m->db);
            unlock_migrations(m->db);
            return CORM_ERR_TYPE;
        }

        err = corm_exec(m->db, found->down_sql);
        if (err != CORM_OK) {
            corm_strbuf_free(&del_sql);
            corm_result_release(res);
            corm_rollback(m->db);
            unlock_migrations(m->db);
            return err;
        }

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
        corm_err_t cerr = corm_cache_invalidate_all_registered(m->db);
        if (cerr != CORM_OK) {
            return cerr;
        }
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

    char ph[16];
    placeholder1(m->db, ph, sizeof(ph));
    corm_strbuf_t at_sql;
    corm_strbuf_init(&at_sql);
    if (corm_strbuf_appendf(
            &at_sql, "SELECT applied_at FROM %s WHERE name = %s", migrations_table_sql(m), ph) !=
        CORM_OK) {
        corm_strbuf_free(&at_sql);
        corm_free(info);
        return CORM_ERR_NOMEM;
    }

    int written = 0;
    for (int i = 0; i < m->count; i++) {
        const char* mname = m->entries[i].desc.name;
        int         n = snprintf(info[written].name, sizeof(info[written].name), "%s", mname);
        if (n < 0 || n >= (int)sizeof(info[written].name)) {
            corm_strbuf_free(&at_sql);
            corm_free(info);
            return CORM_ERR_BOUNDS;
        }

        int        applied = 0;
        corm_err_t aerr = lookup_migration_record(m, mname, &applied, NULL, 0);
        if (aerr != CORM_OK) {
            corm_strbuf_free(&at_sql);
            corm_free(info);
            return aerr;
        }
        info[written].applied = applied;

        if (applied) {
            corm_value_t   param = {.type = CORM_STRING, .is_null = false, .v.s = (char*)mname};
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

    corm_err_t err = corm_migrator_down(m, CORM_MAX_MIGRATIONS);
    if (err != CORM_OK) {
        return err;
    }

    return corm_migrator_up(m, 0);
}

void
corm_migrator_free(corm_migrator_t* m)
{
    if (!m) {
        return;
    }
    for (int i = 0; i < m->count; i++) {
        corm_free((void*)m->entries[i].desc.name);
        corm_free((void*)m->entries[i].desc.up_sql);
        corm_free((void*)m->entries[i].desc.down_sql);
    }
    corm_free(m);
}
