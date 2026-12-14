/**
 * @file migrator_dir.c
 * @brief Directory scanner for versioned SQL migration files (V<num>__<name>.sql).
 */
#define _POSIX_C_SOURCE 200809L

#include "migrator_internal.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define MIGRATOR_MAX_FILE_SIZE (16U * 1024U * 1024U)

typedef struct {
    int64_t version;
    char*   name;
    char*   filename;
} dir_migration_file_t;

/* ── Helpers ── */

static bool
is_existing_dir(const char* path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static bool
is_regular_file(const char* path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static void
resolve_dialect_dir(const corm_t* db, const char* base_dir, char* out, size_t out_sz)
{
    static const char* const sqlite_subs[] = {"sqlite3", "sqlite", NULL};
    static const char* const pg_subs[] = {"postgres", "postgresql", NULL};
    static const char* const mysql_subs[] = {"mysql", NULL};
    static const char* const oracle_subs[] = {"oracle", NULL};

    const char* const*  subs = NULL;
    corm_backend_type_t bt = (db && db->backend) ? db->backend->type : CORM_BACKEND_SQLITE;
    switch (bt) {
    case CORM_BACKEND_SQLITE:
        subs = sqlite_subs;
        break;
    case CORM_BACKEND_POSTGRES:
        subs = pg_subs;
        break;
    case CORM_BACKEND_MYSQL:
        subs = mysql_subs;
        break;
    case CORM_BACKEND_ORACLE:
        subs = oracle_subs;
        break;
    default:
        subs = NULL;
        break;
    }

    if (subs) {
        for (int i = 0; subs[i]; i++) {
            int n = snprintf(out, out_sz, "%s/%s", base_dir, subs[i]);
            if (n > 0 && (size_t)n < out_sz && is_existing_dir(out)) {
                return;
            }
        }
    }
    snprintf(out, out_sz, "%s", base_dir);
}

/* Parse `V<digits>__<desc>.sql` (excluding `*.down.sql`). Returns version > 0 on match. */
static int64_t
parse_up_filename(const char* fname, char* out_name, size_t out_name_sz)
{
    if (!fname || fname[0] != 'V') {
        return 0;
    }
    size_t len = strlen(fname);
    if (len <= 7 || strcmp(fname + len - 4, ".sql") != 0) {
        return 0;
    }
    if (len > 9 && strcmp(fname + len - 9, ".down.sql") == 0) {
        return 0;
    }
    size_t stem_len = len - 4;
    if (stem_len >= out_name_sz) {
        return 0;
    }
    memcpy(out_name, fname, stem_len);
    out_name[stem_len] = '\0';
    return corm_migrator_parse_version(out_name);
}

static corm_err_t
read_sql_file(const char* path, char** out_buf)
{
    *out_buf = NULL;
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        return CORM_ERR_NOTFOUND;
    }
    if (st.st_size < 0 || (uint64_t)st.st_size > MIGRATOR_MAX_FILE_SIZE) {
        return CORM_ERR_BOUNDS;
    }

    FILE* fp = fopen(path, "rb");
    if (!fp) {
        return CORM_ERR_GENERIC;
    }
    size_t sz = (size_t)st.st_size;
    /* Zeroed buffer: NUL terminator at buf[sz] comes for free (clang-analyzer-safe). */
    char* buf = (char*)corm_calloc(sz + 1, 1);
    if (!buf) {
        fclose(fp);
        return CORM_ERR_NOMEM;
    }
    size_t nread = sz > 0 ? fread(buf, 1, sz, fp) : 0;
    bool   read_err = ferror(fp) != 0;
    fclose(fp);
    if (read_err || nread != sz) {
        corm_free(buf);
        return CORM_ERR_GENERIC;
    }
    *out_buf = buf;
    return CORM_OK;
}

static corm_err_t
try_read_down_file(const char* dir_path, const char* up_stem, char** out_down)
{
    *out_down = NULL;
    char path[4096];

    /* 1. Try Flyway-style undo file: U<rest>.sql */
    int n = snprintf(path, sizeof(path), "%s/U%s.sql", dir_path, up_stem + 1);
    if (n > 0 && (size_t)n < sizeof(path) && is_regular_file(path)) {
        return read_sql_file(path, out_down);
    }

    /* 2. Try paired .down.sql file: V<rest>.down.sql */
    n = snprintf(path, sizeof(path), "%s/%s.down.sql", dir_path, up_stem);
    if (n > 0 && (size_t)n < sizeof(path) && is_regular_file(path)) {
        return read_sql_file(path, out_down);
    }

    return CORM_OK;
}

static int
cmp_dir_files(const void* a, const void* b)
{
    const dir_migration_file_t* fa = (const dir_migration_file_t*)a;
    const dir_migration_file_t* fb = (const dir_migration_file_t*)b;
    if (fa->version < fb->version) {
        return -1;
    }
    if (fa->version > fb->version) {
        return 1;
    }
    return strcmp(fa->name, fb->name);
}

static void
free_dir_files(dir_migration_file_t* files, int count)
{
    for (int i = 0; i < count; i++) {
        corm_free(files[i].name);
        corm_free(files[i].filename);
    }
    corm_free(files);
}

static bool
migrator_has_version(const corm_migrator_t* m, int64_t version)
{
    for (int i = 0; i < m->count; i++) {
        if (m->entries[i].version == version) {
            return true;
        }
    }
    return false;
}

static corm_err_t
collect_dir_files(corm_migrator_t*       m,
                  const char*            resolved_dir,
                  dir_migration_file_t** out_files,
                  int*                   out_count)
{
    *out_files = NULL;
    *out_count = 0;

    DIR* dp = opendir(resolved_dir);
    if (!dp) {
        corm_err_t err = (errno == ENOENT) ? CORM_ERR_NOTFOUND : CORM_ERR_GENERIC;
        corm_set_error(m->db, err, "Failed to open migration directory '%s'", resolved_dir);
        return err;
    }

    dir_migration_file_t* files = NULL;
    int                   count = 0;
    int                   cap = 0;
    corm_err_t            err = CORM_OK;

    struct dirent* ent;
    while ((ent = readdir(dp)) != NULL) {
        char    stem[256];
        int64_t ver = parse_up_filename(ent->d_name, stem, sizeof(stem));
        if (ver <= 0) {
            continue;
        }
        if (migrator_has_version(m, ver)) {
            err = CORM_ERR_DUP;
            corm_set_error(m->db, err, "Duplicate migration version %lld", (long long)ver);
            goto cleanup;
        }
        if (count >= cap) {
            int                   new_cap = cap == 0 ? 16 : cap * 2;
            dir_migration_file_t* grown = (dir_migration_file_t*)corm_realloc(
                files, (size_t)new_cap * sizeof(dir_migration_file_t));
            if (!grown) {
                err = CORM_ERR_NOMEM;
                goto cleanup;
            }
            files = grown;
            cap = new_cap;
        }
        files[count].version = ver;
        files[count].name = corm_strdup(stem);
        files[count].filename = corm_strdup(ent->d_name);
        if (!files[count].name || !files[count].filename) {
            corm_free(files[count].name);
            corm_free(files[count].filename);
            err = CORM_ERR_NOMEM;
            goto cleanup;
        }
        count++;
    }

    closedir(dp);
    if (count > 1) {
        qsort(files, (size_t)count, sizeof(dir_migration_file_t), cmp_dir_files);
        for (int i = 1; i < count; i++) {
            if (files[i].version == files[i - 1].version) {
                corm_set_error(m->db,
                               CORM_ERR_DUP,
                               "Duplicate migration version %lld in '%s'",
                               (long long)files[i].version,
                               resolved_dir);
                free_dir_files(files, count);
                return CORM_ERR_DUP;
            }
        }
    }

    *out_files = files;
    *out_count = count;
    return CORM_OK;

cleanup:
    closedir(dp);
    free_dir_files(files, count);
    return err;
}

static void
rollback_added_entries(corm_migrator_t* m, int initial_count)
{
    for (int i = initial_count; i < m->count; i++) {
        corm_free((void*)m->entries[i].desc.name);
        corm_free((void*)m->entries[i].desc.up_sql);
        corm_free((void*)m->entries[i].desc.down_sql);
        memset(&m->entries[i], 0, sizeof(m->entries[i]));
    }
    m->count = initial_count;
}

/* ── Public API ── */

corm_err_t
corm_migrator_load_dir(corm_migrator_t* m, const char* dir_path)
{
    if (!m || !dir_path) {
        return CORM_ERR_NULL;
    }
    if (dir_path[0] == '\0') {
        return CORM_ERR_TYPE;
    }

    char resolved_dir[4096];
    resolve_dialect_dir(m->db, dir_path, resolved_dir, sizeof(resolved_dir));

    dir_migration_file_t* files = NULL;
    int                   count = 0;
    corm_err_t            err = collect_dir_files(m, resolved_dir, &files, &count);
    if (err != CORM_OK) {
        return err;
    }

    int initial_count = m->count;
    for (int i = 0; i < count; i++) {
        char full_path[4096];
        int  n = snprintf(full_path, sizeof(full_path), "%s/%s", resolved_dir, files[i].filename);
        if (n < 0 || (size_t)n >= sizeof(full_path)) {
            err = CORM_ERR_BOUNDS;
            goto fail;
        }
        char* up_sql = NULL;
        err = read_sql_file(full_path, &up_sql);
        if (err != CORM_OK) {
            goto fail;
        }
        char* down_sql = NULL;
        err = try_read_down_file(resolved_dir, files[i].name, &down_sql);
        if (err != CORM_OK) {
            corm_free(up_sql);
            goto fail;
        }
        err = corm_migrator_add_entry(m, files[i].name, up_sql, down_sql, files[i].version);
        corm_free(up_sql);
        corm_free(down_sql);
        if (err != CORM_OK) {
            goto fail;
        }
    }

    free_dir_files(files, count);
    return CORM_OK;

fail:
    rollback_added_entries(m, initial_count);
    free_dir_files(files, count);
    return err;
}
