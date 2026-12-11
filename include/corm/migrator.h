/**
 * @file migrator.h
 * @brief Advisory-locked versioned schema migration runner and status inspection API.
 */
#ifndef CORM_MIGRATOR_H
#define CORM_MIGRATOR_H

#ifdef __cplusplus
extern "C" {
#endif

#include "types.h"
#include <stdint.h>

struct corm;

/* ── Migration Descriptor ── */

/** A single migration step with up/down SQL.
 *  \p name must be unique (e.g. "001_create_users").
 *  \p down_sql may be NULL for irreversible migrations. */
typedef struct {
    const char* name;
    const char* up_sql;
    const char* down_sql;
} corm_migration_t;

/* ── Migration Status ── */

/** Status of a single migration entry. */
typedef struct {
    char    name[256];
    int     applied;    /**< 1 if applied, 0 if pending */
    int64_t applied_at; /**< Unix timestamp of apply (0 if pending) */
} corm_migration_info_t;

/* ── Opaque Migrator Handle ── */

struct corm_migrator;
typedef struct corm_migrator corm_migrator_t;

/* ── API ── */

/** Create a migrator for the given database connection.
 *  Automatically creates the \c _corm_migrations tracking table if it
 *  does not exist. */
extern corm_err_t corm_migrator_create(struct corm* db, corm_migrator_t** out);

/** Add a migration descriptor. Must be called in the order migrations
 *  should be applied (oldest first). \p migration data is deep-copied. */
extern corm_err_t corm_migrator_add(corm_migrator_t* m, corm_migration_t migration);

/** Run pending migrations inside a transaction with distributed advisory
 * locking.
 * \p steps limits the number of migrations to apply (0 = all pending).
 * \note On MySQL, DDL statements cause implicit transaction commits. */
extern corm_err_t corm_migrator_up(corm_migrator_t* m, int steps);

/** Rollback migrations inside a transaction with distributed advisory locking.
 * \p steps is the number of applied migrations to roll back (must be >0).
 * Migrations without down_sql return CORM_ERR_TYPE (irreversible). */
extern corm_err_t corm_migrator_down(corm_migrator_t* m, int steps);

/** Return the current migration status for all registered migrations.
 *  Caller must free via corm_migrator_info_free(). */
extern corm_err_t corm_migrator_status(corm_migrator_t* m, corm_migration_info_t** out, int* count);

/** Free an array of migration info returned by corm_migrator_status(). */
extern void corm_migrator_info_free(corm_migration_info_t* info, int count);

/** Rollback all applied migrations then re-run all (dangerous).
 *  Equivalent to corm_migrator_down(m, INT_MAX) then corm_migrator_up(m, 0). */
extern corm_err_t corm_migrator_reset(corm_migrator_t* m);

/** Free all resources owned by the migrator (does not alter the database). */
extern void corm_migrator_free(corm_migrator_t* m);

#ifdef __cplusplus
}
#endif

#endif /* CORM_MIGRATOR_H */
