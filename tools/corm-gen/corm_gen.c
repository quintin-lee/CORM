/* corm-gen: Generate CORM model files from SQLite schema or SQL DDL.
 *
 * Usage:
 *   corm-gen --db database.sqlite [--table name] [--output dir] [--prefix pfx]
 *   corm-gen --sql schema.sql    [--table name] [--output dir] [--prefix pfx]
 *
 * Output per table:
 *   <prefix><table>.h  — struct typedef + field array declaration
 *   <prefix><table>.c  — corm_model_t definition
 */
#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <sqlite3.h>
#include "corm/model.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "corm_gen.h"

/* ── Global state ──────────────────────────────────────────────────── */

static const char* g_db_path = NULL;
static const char* g_sql_path = NULL;
static const char* g_filter = NULL;
static const char* g_output_dir = ".";
static const char* g_prefix = NULL;
static int         g_verbose = 0;

/* ── Helpers ───────────────────────────────────────────────────────── */

FILE*
fopen_nofollow_write(const char* path)
{
#ifdef _WIN32
    return fopen(path, "w");
#else
    int flags = O_WRONLY | O_CREAT | O_TRUNC;
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    int fd = open(path, flags, 0644);
    if (fd < 0) {
        return NULL;
    }
    FILE* f = fdopen(fd, "w");
    if (!f) {
        close(fd);
    }
    return f;
#endif
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 1, 2)))
#endif
void
die_fmt(const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(1);
}

/* ── SQLite DB schema reader ──────────────────────────────────────── */

static void
read_table_columns_from_db(sqlite3* db, tbl_t* tables, int idx)
{
    tbl_t* tbl = &tables[idx];
    char*  sql = sqlite3_mprintf("PRAGMA table_info(\"%w\")", tbl->name);
    if (!sql) {
        free(tables);
        sqlite3_close(db);
        die_fmt("Out of memory");
    }

    sqlite3_stmt* cs = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &cs, NULL) != SQLITE_OK) {
        char msg[256];
        snprintf(msg, sizeof(msg), "%s", sqlite3_errmsg(db));
        sqlite3_free(sql);
        free(tables);
        sqlite3_close(db);
        die_fmt("SQL error: %s", msg);
    }
    sqlite3_free(sql);

    int rc;
    while ((rc = sqlite3_step(cs)) == SQLITE_ROW) {
        if (tbl->col_count >= SQLITE_MAX_COLUMNS) {
            char tname[SQLITE_MAX_NAME];
            snprintf(tname, sizeof(tname), "%s", tbl->name);
            sqlite3_finalize(cs);
            free(tables);
            sqlite3_close(db);
            die_fmt("table %s exceeds the %d-column cap", tname, SQLITE_MAX_COLUMNS);
        }
        col_t* c = &tbl->cols[tbl->col_count];
        memset(c, 0, sizeof(*c));

        const unsigned char* nm = sqlite3_column_text(cs, 1);
        const unsigned char* tp = sqlite3_column_text(cs, 2);
        int                  nul = sqlite3_column_int(cs, 3);
        const unsigned char* dv = sqlite3_column_text(cs, 4);
        int                  pk = sqlite3_column_int(cs, 5);

        if (!nm || !((const char*)nm)[0]) {
            char tname[SQLITE_MAX_NAME];
            snprintf(tname, sizeof(tname), "%s", tbl->name);
            sqlite3_finalize(cs);
            free(tables);
            sqlite3_close(db);
            die_fmt("NULL or empty column name in table %s", tname);
        }
        strncpy(c->name, (const char*)nm, sizeof(c->name) - 1);
        if (tp) {
            strncpy(c->sql_type, (const char*)tp, sizeof(c->sql_type) - 1);
        }
        c->not_null = nul ? 1u : 0u;
        /* PRAGMA table_info returns 1,2,... for composite PK columns; normalize to 1 bit. */
        c->pk = (pk != 0) ? 1u : 0u;
        if (dv) {
            strncpy(c->default_val, (const char*)dv, sizeof(c->default_val) - 1);
            c->has_default = 1;
        }
        tbl->col_count++;
    }
    sqlite3_finalize(cs);
    if (rc != SQLITE_DONE && tbl->col_count < SQLITE_MAX_COLUMNS) {
        char msg[256];
        snprintf(msg, sizeof(msg), "%s", sqlite3_errmsg(db));
        free(tables);
        sqlite3_close(db);
        die_fmt("SQL error: %s", msg);
    }

    int pk_total = 0;
    for (int j = 0; j < tbl->col_count; j++) {
        if (tbl->cols[j].pk) {
            pk_total++;
        }
    }
    /* Detect AUTOINCREMENT: only valid when there is a single INTEGER/INT PK column. */
    if (pk_total == 1) {
        for (int j = 0; j < tbl->col_count; j++) {
            if (tbl->cols[j].pk) {
                char* t = tbl->cols[j].sql_type;
                if (strcasecmp(t, "INTEGER") == 0 || strcasecmp(t, "INT") == 0) {
                    tbl->cols[j].autoinc = 1;
                }
            }
        }
    }
}

static void
read_schema_from_db(const char* path, tbl_t** out_tables, int* out_count)
{
    sqlite3* db = NULL;
    int      rc = sqlite3_open_v2(path, &db, SQLITE_OPEN_READONLY, NULL);
    if (rc != SQLITE_OK) {
        char msg[256];
        snprintf(msg, sizeof(msg), "%s", db ? sqlite3_errmsg(db) : "out of memory");
        if (db) {
            sqlite3_close(db);
        }
        die_fmt("Cannot open database '%s': %s", path, msg);
    }

    /* Get all user table names. */
    const char* sql_tables = "SELECT name FROM sqlite_master "
                             "WHERE type='table' AND name NOT LIKE 'sqlite_%' "
                             "ORDER BY name";

    sqlite3_stmt* st = NULL;
    if (sqlite3_prepare_v2(db, sql_tables, -1, &st, NULL) != SQLITE_OK) {
        char msg[256];
        snprintf(msg, sizeof(msg), "%s", sqlite3_errmsg(db));
        sqlite3_close(db);
        die_fmt("SQL error: %s", msg);
    }

    int    count = 0;
    tbl_t* tables = NULL;

    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        const char* name = (const char*)sqlite3_column_text(st, 0);
        if (!name || !name[0]) {
            continue;
        }
        tbl_t* next = (tbl_t*)realloc(tables, (size_t)(count + 1) * sizeof(tbl_t));
        if (!next) {
            free(tables);
            sqlite3_finalize(st);
            sqlite3_close(db);
            die_fmt("realloc failed");
        }
        tables = next;
        memset(&tables[count], 0, sizeof(tbl_t));
        strncpy(tables[count].name, name, sizeof(tables[count].name) - 1);
        count++;
    }
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) {
        char msg[256];
        snprintf(msg, sizeof(msg), "%s", sqlite3_errmsg(db));
        free(tables);
        sqlite3_close(db);
        die_fmt("SQL error: %s", msg);
    }

    /* For each table, read column info via pragma_table_info. */
    for (int i = 0; i < count; i++) {
        read_table_columns_from_db(db, tables, i);
    }

    sqlite3_close(db);
    *out_tables = tables;
    *out_count = count;
}

/* ── Command-line parsing ─────────────────────────────────────────── */

static void
print_usage(const char* prog)
{
    fprintf(stderr,
            "Usage:\n"
            "  %s --db <sqlite.db>    [--table <name>] [--output <dir>] [--prefix <pfx>] [-v]\n"
            "  %s --sql <schema.sql>  [--table <name>] [--output <dir>] [--prefix <pfx>] [-v]\n"
            "\n"
            "Options:\n"
            "  --db <file>    Read schema from an existing SQLite database\n"
            "  --sql <file>   Parse CREATE TABLE statements from a SQL file\n"
            "  --table <name> Generate only this table (default: all)\n"
            "  --output <dir> Output directory (default: current directory)\n"
            "  --prefix <pfx> Struct/model prefix (default: empty)\n"
            "  -v             Verbose output\n"
            "  -h             Show this help\n",
            prog,
            prog);
}

/* ── Main ─────────────────────────────────────────────────────────── */

int
main(int argc, char* argv[])
{
    const char* prog = argv[0];

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--db") == 0 && i + 1 < argc) {
            g_db_path = argv[++i];
        } else if (strcmp(argv[i], "--sql") == 0 && i + 1 < argc) {
            g_sql_path = argv[++i];
        } else if (strcmp(argv[i], "--table") == 0 && i + 1 < argc) {
            g_filter = argv[++i];
        } else if (strcmp(argv[i], "--output") == 0 && i + 1 < argc) {
            g_output_dir = argv[++i];
        } else if (strcmp(argv[i], "--prefix") == 0 && i + 1 < argc) {
            g_prefix = argv[++i];
        } else if (strcmp(argv[i], "-v") == 0 || strcmp(argv[i], "--verbose") == 0) {
            g_verbose = 1;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage(prog);
            return 0;
        } else {
            fprintf(stderr, "Unknown option: %s\n", argv[i]);
            print_usage(prog);
            return 1;
        }
    }

    if (!g_db_path && !g_sql_path) {
        fprintf(stderr, "Error: specify --db or --sql\n");
        print_usage(prog);
        return 1;
    }
    if (g_db_path && g_sql_path) {
        fprintf(stderr, "Error: specify only one of --db or --sql\n");
        print_usage(prog);
        return 1;
    }

    /* Create output directory if needed. */
#ifdef _WIN32
    CreateDirectoryA(g_output_dir, NULL);
#else
    mkdir(g_output_dir, 0755);
#endif

    tbl_t* tables = NULL;
    int    count = 0;

    if (g_db_path) {
        read_schema_from_db(g_db_path, &tables, &count);
    } else {
        read_schema_from_sql(g_sql_path, &tables, &count);
    }

    if (count == 0) {
        free(tables);
        fprintf(stderr, "No tables found.\n");
        return 1;
    }

    if (g_verbose) {
        fprintf(stderr, "Found %d table(s) in %s.\n", count, g_db_path ? g_db_path : g_sql_path);
    }

    int generated = 0;
    for (int i = 0; i < count; i++) {
        if (g_filter && strcmp(tables[i].name, g_filter) != 0) {
            if (g_verbose) {
                fprintf(stderr, "  skipping table: %s\n", tables[i].name);
            }
            continue;
        }
        emit_header(&tables[i], g_output_dir, g_prefix, g_verbose);
        generated++;
    }

    free(tables);

    if (g_filter && generated == 0) {
        fprintf(stderr, "Error: table '%s' not found.\n", g_filter);
        return 1;
    }

    fprintf(stderr, "Generated %d model file(s) in %s/\n", generated, g_output_dir);
    return 0;
}
