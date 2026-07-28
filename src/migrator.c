#include "corm_pub.h"
#include "internal/corm_internal.h"
#include <string.h>

/* ── Migration Versioning System ── */

/* Internal tracking table name */
#define MIGRATIONS_TABLE "_corm_migrations"

/* Maximum number of registered migrations */
#define MAX_MIGRATIONS 1024

struct corm_migrator {
  corm_t *db;
  corm_migration_t migrations[MAX_MIGRATIONS];
  int count;
};

/* ── Helpers ── */

static corm_err_t ensure_tracking_table(corm_t *db) {
  return corm_exec(db, "CREATE TABLE IF NOT EXISTS " MIGRATIONS_TABLE " ("
                       "name TEXT PRIMARY KEY, "
                       "applied_at INTEGER NOT NULL"
                       ")");
}

/* Check if a migration name is already in the tracking table.
 * Returns 1 if found, 0 if not, negative on error. */
static int is_migration_applied(corm_t *db, const char *name) {
  corm_strbuf_t sql;
  corm_strbuf_init(&sql);
  corm_strbuf_appendf(
      &sql, "SELECT 1 FROM " MIGRATIONS_TABLE " WHERE name = '%s'", name);
  corm_result_t *res = NULL;
  corm_err_t err = corm_raw(db, corm_strbuf_cstr(&sql), &res);
  corm_strbuf_free(&sql);
  if (err != CORM_OK) {
    corm_result_release(res);
    return -1;
  }
  int found = (res && res->row_count > 0 && !res->rows[0][0].is_null) ? 1 : 0;
  corm_result_release(res);
  return found;
}

/* ── Public API ── */

corm_err_t corm_migrator_create(corm_t *db, corm_migrator_t **out) {
  if (!db || !out)
    return CORM_ERR_NULL;

  corm_migrator_t *m =
      (corm_migrator_t *)corm_calloc(1, sizeof(corm_migrator_t));
  if (!m)
    return CORM_ERR_NOMEM;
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

corm_err_t corm_migrator_add(corm_migrator_t *m, corm_migration_t migration) {
  if (!m || !migration.name || !migration.up_sql)
    return CORM_ERR_NULL;
  if (m->count >= MAX_MIGRATIONS)
    return CORM_ERR_NOMEM;

  int idx = m->count;
  m->migrations[idx].name = corm_strdup(migration.name);
  m->migrations[idx].up_sql = corm_strdup(migration.up_sql);
  m->migrations[idx].down_sql =
      migration.down_sql ? corm_strdup(migration.down_sql) : NULL;

  if (!m->migrations[idx].name || !m->migrations[idx].up_sql) {
    corm_free((void *)m->migrations[idx].name);
    corm_free((void *)m->migrations[idx].up_sql);
    return CORM_ERR_NOMEM;
  }
  m->count++;
  return CORM_OK;
}

corm_err_t corm_migrator_up(corm_migrator_t *m, int steps) {
  if (!m)
    return CORM_ERR_NULL;

  corm_err_t err = corm_begin(m->db);
  if (err != CORM_OK)
    return err;

  int applied = 0;
  for (int i = 0; i < m->count; i++) {
    if (steps > 0 && applied >= steps)
      break;

    int already = is_migration_applied(m->db, m->migrations[i].name);
    if (already < 0) {
      corm_rollback(m->db);
      return CORM_ERR_GENERIC;
    }
    if (already)
      continue;

    /* Run the up SQL */
    err = corm_exec(m->db, m->migrations[i].up_sql);
    if (err != CORM_OK) {
      corm_rollback(m->db);
      return err;
    }

    /* Record in tracking table */
    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    corm_strbuf_appendf(
        &sql,
        "INSERT INTO " MIGRATIONS_TABLE
        " (name, applied_at) VALUES ('%s', strftime('%%s','now'))",
        m->migrations[i].name);
    err = corm_exec(m->db, corm_strbuf_cstr(&sql));
    corm_strbuf_free(&sql);
    if (err != CORM_OK) {
      corm_rollback(m->db);
      return err;
    }

    applied++;
  }

  return corm_commit(m->db);
}

corm_err_t corm_migrator_down(corm_migrator_t *m, int steps) {
  if (!m || steps <= 0)
    return CORM_ERR_NULL;

  corm_err_t err = corm_begin(m->db);
  if (err != CORM_OK)
    return err;

  /* Query the most recently applied migration names, ordered most recent first
   */
  corm_strbuf_t sql;
  corm_strbuf_init(&sql);
  corm_strbuf_appendf(&sql,
                      "SELECT name FROM " MIGRATIONS_TABLE
                      " ORDER BY rowid DESC LIMIT %d",
                      steps);
  corm_result_t *res = NULL;
  err = corm_raw(m->db, corm_strbuf_cstr(&sql), &res);
  corm_strbuf_free(&sql);
  if (err != CORM_OK) {
    corm_rollback(m->db);
    return err;
  }

  if (!res || res->row_count == 0) {
    corm_result_release(res);
    corm_commit(m->db);
    return CORM_OK; /* nothing to roll back */
  }

  /* Roll back each in reverse order (oldest rollback first,
   * they come from the DB newest-first) */
  for (int r = res->row_count - 1; r >= 0; r--) {
    const char *name = corm_result_string(res, r, 0);
    if (!name)
      continue;

    /* Find the migration by name to get down_sql */
    corm_migration_t *found = NULL;
    for (int i = 0; i < m->count; i++) {
      if (strcmp(m->migrations[i].name, name) == 0) {
        found = &m->migrations[i];
        break;
      }
    }

    if (!found || !found->down_sql) {
      corm_result_release(res);
      corm_rollback(m->db);
      return CORM_ERR_TYPE; /* irreversible migration */
    }

    /* Run down SQL */
    err = corm_exec(m->db, found->down_sql);
    if (err != CORM_OK) {
      corm_result_release(res);
      corm_rollback(m->db);
      return err;
    }

    /* Remove from tracking table */
    corm_strbuf_t del;
    corm_strbuf_init(&del);
    corm_strbuf_appendf(
        &del, "DELETE FROM " MIGRATIONS_TABLE " WHERE name = '%s'", name);
    err = corm_exec(m->db, corm_strbuf_cstr(&del));
    corm_strbuf_free(&del);
    if (err != CORM_OK) {
      corm_result_release(res);
      corm_rollback(m->db);
      return err;
    }
  }

  corm_result_release(res);
  return corm_commit(m->db);
}

corm_err_t corm_migrator_status(corm_migrator_t *m, corm_migration_info_t **out,
                                int *count) {
  if (!m || !out || !count)
    return CORM_ERR_NULL;

  corm_migration_info_t *info = (corm_migration_info_t *)corm_calloc(
      (size_t)m->count, sizeof(corm_migration_info_t));
  if (!info)
    return CORM_ERR_NOMEM;

  int written = 0;
  for (int i = 0; i < m->count; i++) {
    snprintf(info[written].name, sizeof(info[written].name), "%s",
             m->migrations[i].name);

    int applied = is_migration_applied(m->db, m->migrations[i].name);
    if (applied < 0) {
      corm_free(info);
      return CORM_ERR_GENERIC;
    }
    info[written].applied = applied;

    if (applied) {
      /* Fetch applied_at timestamp */
      corm_strbuf_t sql;
      corm_strbuf_init(&sql);
      corm_strbuf_appendf(
          &sql, "SELECT applied_at FROM " MIGRATIONS_TABLE " WHERE name = '%s'",
          m->migrations[i].name);
      corm_result_t *res = NULL;
      corm_err_t err = corm_raw(m->db, corm_strbuf_cstr(&sql), &res);
      corm_strbuf_free(&sql);
      if (err == CORM_OK && res && res->row_count > 0) {
        info[written].applied_at = res->rows[0][0].v.i;
      }
      corm_result_release(res);
    } else {
      info[written].applied_at = 0;
    }

    written++;
  }

  *out = info;
  *count = written;
  return CORM_OK;
}

void corm_migrator_info_free(corm_migration_info_t *info, int count) {
  (void)count;
  corm_free(info);
}

corm_err_t corm_migrator_reset(corm_migrator_t *m) {
  if (!m)
    return CORM_ERR_NULL;

  /* Rollback everything */
  corm_err_t err = corm_migrator_down(m, MAX_MIGRATIONS);
  if (err != CORM_OK && err != CORM_ERR_TYPE)
    return err;

  /* Re-run all */
  return corm_migrator_up(m, 0);
}

void corm_migrator_free(corm_migrator_t *m) {
  if (!m)
    return;
  for (int i = 0; i < m->count; i++) {
    corm_free((void *)m->migrations[i].name);
    corm_free((void *)m->migrations[i].up_sql);
    corm_free((void *)m->migrations[i].down_sql);
  }
  corm_free(m);
}
