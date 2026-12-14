/**
 * @file migrator.h
 * @brief Advisory-locked versioned schema migration runner and status inspection API.
 */
#ifndef CORM_MIGRATOR_H
#define CORM_MIGRATOR_H

#include "corm/types.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct corm;

/* ── Migration Descriptor ── */

/** A single migration step with up/down SQL.
 *  \p name must be unique (e.g. "001_create_users").
 *  \p down_sql may be NULL for irreversible migrations. */
typedef struct {
    size_t      struct_size; /**< sizeof(corm_migration_t) (0 accepted for zero-init literals) */
    const char* name;
    const char* up_sql;
    const char* down_sql;
} corm_migration_t;

/* ── Migration Status ── */

/** Status of a single migration entry. */
typedef struct {
    char     name[256];
    int      applied;    /**< 1 if applied, 0 if pending */
    int64_t  applied_at; /**< Unix timestamp of apply (0 if pending) */
    uint64_t _reserved[2];
} corm_migration_info_t;

/* ── Opaque Migrator Handle ── */

struct corm_migrator;
typedef struct corm_migrator corm_migrator_t;

/* ── API ── */

/** Create a migrator for the given database connection.
 *  Automatically creates the \c _corm_migrations tracking table if it
 *  does not exist. */
CORM_API corm_err_t corm_migrator_create(struct corm* db, corm_migrator_t** out);

/** Create a migrator using a custom tracking table name.
 *  If @p table_name is NULL, defaults to `_corm_migrations`.
 *  Otherwise @p table_name must be a valid SQL simple identifier matching
 *  `[A-Za-z_][A-Za-z0-9_]*` (1..128 chars); invalid names return CORM_ERR_TYPE.
 *  Automatically creates the tracking table if it does not exist. */
CORM_API corm_err_t corm_migrator_create_with_table(struct corm*      db,
                                                    const char*       table_name,
                                                    corm_migrator_t** out);

/** Return the tracking table name used by @p m (e.g. "_corm_migrations" or
 *  the custom name passed to corm_migrator_create_with_table()), or NULL if @p m is NULL. */
CORM_API const char* corm_migrator_table_name(const corm_migrator_t* m);

/** Add a migration descriptor. Must be called in the order migrations
 *  should be applied (oldest first). \p migration data is deep-copied. */
CORM_API corm_err_t corm_migrator_add(corm_migrator_t* m, const corm_migration_t* migration);

/** Scan @p dir_path for versioned SQL migration files matching
 *  `V<version>__<description>.sql` (e.g. `V1__init.sql`, `V002__add_users.sql`)
 *  and register them in ascending numeric version order.
 *
 *  If a dialect-specific subdirectory exists under @p dir_path (e.g. `sqlite3`,
 *  `sqlite`, `postgres`, `postgresql`, `mysql`, `oracle`), files are loaded from
 *  that subdirectory; otherwise files are loaded directly from @p dir_path.
 *  Optional rollback files (`U<version>__<description>.sql` or
 *  `V<version>__<description>.down.sql`) are paired automatically as down_sql.
 *
 *  Returns CORM_ERR_DUP if two files share the same numeric version. */
CORM_API corm_err_t corm_migrator_load_dir(corm_migrator_t* m, const char* dir_path);

/** Verify that all already-applied registered migrations match the SHA-256
 *  checksums stored in `_corm_migrations`. Returns CORM_ERR_MISMATCH if any
 *  applied migration's SQL was modified after being applied. */
CORM_API corm_err_t corm_migrator_verify(corm_migrator_t* m);

/** Mark all registered migrations with version <= @p baseline_version as
 *  already applied in `_corm_migrations` without executing their SQL.
 *  Already-recorded migrations are left untouched (idempotent).
 *  Returns CORM_ERR_BOUNDS if @p baseline_version <= 0. */
CORM_API corm_err_t corm_migrator_baseline(corm_migrator_t* m, int64_t baseline_version);

/** Run pending migrations inside a transaction with distributed advisory
 * locking.
 * \p steps limits the number of migrations to apply (0 = all pending).
 * \note On MySQL, DDL statements cause implicit transaction commits. */
CORM_API corm_err_t corm_migrator_up(corm_migrator_t* m, int steps);

/** Rollback migrations inside a transaction with distributed advisory locking.
 * \p steps is the number of applied migrations to roll back (must be >0).
 * Migrations without down_sql return CORM_ERR_TYPE (irreversible). */
CORM_API corm_err_t corm_migrator_down(corm_migrator_t* m, int steps);

/** Return the current migration status for all registered migrations.
 *  Caller must free via corm_migrator_info_free(). */
CORM_API corm_err_t corm_migrator_status(corm_migrator_t*        m,
                                         corm_migration_info_t** out,
                                         int*                    count);

/** Free an array of migration info returned by corm_migrator_status(). */
CORM_API void corm_migrator_info_free(corm_migration_info_t* info, int count);

/** Rollback all applied migrations then re-run all (dangerous).
 *  Equivalent to corm_migrator_down(m, INT_MAX) then corm_migrator_up(m, 0). */
CORM_API corm_err_t corm_migrator_reset(corm_migrator_t* m);

/** Free all resources owned by the migrator (does not alter the database). */
CORM_API void corm_migrator_free(corm_migrator_t* m);

#ifdef __cplusplus
}
#endif

#endif /* CORM_MIGRATOR_H */
