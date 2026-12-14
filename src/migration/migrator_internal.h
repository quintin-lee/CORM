/**
 * @file migrator_internal.h
 * @brief Internal shared declarations for versioned migration runner and directory loader.
 */
#ifndef CORM_MIGRATOR_INTERNAL_H
#define CORM_MIGRATOR_INTERNAL_H

#include "corm/corm.h"
#include "internal/corm_internal.h"
#include <stdint.h>

/* Internal tracking table name (default) and max custom identifier length */
#define CORM_MIGRATIONS_TABLE "_corm_migrations"
#define CORM_MIGRATIONS_TABLE_MAX_LEN 128

/* Maximum number of registered migrations */
#define CORM_MAX_MIGRATIONS 1024

#define CORM_MIGRATION_LOCK_ID 0x434F524D /* 'CORM' */

typedef struct {
    corm_migration_t desc;
    int64_t          version;      /**< Parsed numeric version (>0 if versioned, 0 otherwise) */
    char             checksum[65]; /**< Lowercase SHA-256 hex digest of up_sql */
} corm_migrator_entry_t;

struct corm_migrator {
    corm_t*               db;
    char                  table_name[CORM_MIGRATIONS_TABLE_MAX_LEN + 1];
    char                  table_sql[CORM_MIGRATIONS_TABLE_MAX_LEN + 4];
    corm_migrator_entry_t entries[CORM_MAX_MIGRATIONS];
    int                   count;
};

int64_t    corm_migrator_parse_version(const char* name);
void       corm_migrator_compute_checksum(const char* sql, char out_hex[65]);
corm_err_t corm_migrator_add_entry(corm_migrator_t* m,
                                   const char*      name,
                                   const char*      up_sql,
                                   const char*      down_sql,
                                   int64_t          version);

#endif /* CORM_MIGRATOR_INTERNAL_H */
