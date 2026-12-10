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

static FILE*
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

#define SQLITE_MAX_COLUMNS 64
#define SQLITE_MAX_NAME 256
#define SQL_BUF_SIZE (256 * 1024)

/* ── Types ─────────────────────────────────────────────────────────── */

typedef enum {
    TYPE_INT,
    TYPE_INT64,
    TYPE_FLOAT,
    TYPE_DOUBLE,
    TYPE_STRING,
    TYPE_TEXT,
    TYPE_BLOB,
    TYPE_BOOL,
    TYPE_DATETIME,
    TYPE_JSON
} corm_type_t;

typedef struct {
    char         name[SQLITE_MAX_NAME];
    char         sql_type[64];
    unsigned int not_null : 1;
    unsigned int pk : 1;
    unsigned int autoinc : 1;
    unsigned int unique : 1;
    char         default_val[256];
    unsigned int has_default : 1;
    unsigned int is_str_default : 1; /* 1 if default is a quoted string literal */
} col_t;

typedef struct {
    char  name[SQLITE_MAX_NAME];
    col_t cols[SQLITE_MAX_COLUMNS];
    int   col_count;
} tbl_t;

/* ── Global state ──────────────────────────────────────────────────── */

static const char* g_db_path = NULL;
static const char* g_sql_path = NULL;
static const char* g_filter = NULL;
static const char* g_output_dir = ".";
static const char* g_prefix = NULL;
static int         g_verbose = 0;

/* ── Helpers ───────────────────────────────────────────────────────── */

#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 1, 2)))
#endif
static void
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
read_schema_from_db(const char* path, tbl_t** out_tables, int* out_count)
{
    sqlite3* db = NULL;
    int      rc = sqlite3_open(path, &db);
    if (rc != SQLITE_OK) {
        die_fmt("Cannot open database: %s", sqlite3_errmsg(db));
    }

    /* Get all user table names. */
    const char* sql_tables = "SELECT name FROM sqlite_master "
                             "WHERE type='table' AND name NOT LIKE 'sqlite_%' "
                             "ORDER BY name";

    sqlite3_stmt* st = NULL;
    if (sqlite3_prepare_v2(db, sql_tables, -1, &st, NULL) != SQLITE_OK) {
        die_fmt("SQL error: %s", sqlite3_errmsg(db));
    }

    int    count = 0;
    tbl_t* tables = NULL;

    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        const char* name = (const char*)sqlite3_column_text(st, 0);
        if (!name || !name[0]) {
            continue;
        }
        tables = (tbl_t*)realloc(tables, (size_t)(count + 1) * sizeof(tbl_t));
        if (!tables) {
            die_fmt("realloc failed");
        }
        memset(&tables[count], 0, sizeof(tbl_t));
        strncpy(tables[count].name, name, sizeof(tables[count].name) - 1);
        count++;
    }
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) {
        die_fmt("SQL error: %s", sqlite3_errmsg(db));
    }

    /* For each table, read column info via pragma_table_info. */
    for (int i = 0; i < count; i++) {
        char* sql = sqlite3_mprintf("PRAGMA table_info(\"%w\")", tables[i].name);
        if (!sql) {
            die_fmt("Out of memory");
        }

        sqlite3_stmt* cs = NULL;
        if (sqlite3_prepare_v2(db, sql, -1, &cs, NULL) != SQLITE_OK) {
            sqlite3_free(sql);
            die_fmt("SQL error: %s", sqlite3_errmsg(db));
        }
        sqlite3_free(sql);

        while ((rc = sqlite3_step(cs)) == SQLITE_ROW) {
            if (tables[i].col_count >= SQLITE_MAX_COLUMNS) {
                break;
            }
            col_t* c = &tables[i].cols[tables[i].col_count];
            memset(c, 0, sizeof(*c));

            const unsigned char* nm = sqlite3_column_text(cs, 1);
            const unsigned char* tp = sqlite3_column_text(cs, 2);
            int                  nul = sqlite3_column_int(cs, 3);
            const unsigned char* dv = sqlite3_column_text(cs, 4);
            int                  pk = sqlite3_column_int(cs, 5);

            if (!nm || !((const char*)nm)[0]) {
                sqlite3_finalize(cs);
                die_fmt("NULL or empty column name in table %s", tables[i].name);
            }
            strncpy(c->name, (const char*)nm, sizeof(c->name) - 1);
            if (tp) {
                strncpy(c->sql_type, (const char*)tp, sizeof(c->sql_type) - 1);
            }
            c->not_null = nul;
            c->pk = pk;
            if (dv) {
                strncpy(c->default_val, (const char*)dv, sizeof(c->default_val) - 1);
                c->has_default = 1;
            }
            tables[i].col_count++;
        }
        sqlite3_finalize(cs);

        /* Detect AUTOINCREMENT: only valid when the PK column is INTEGER. */
        for (int j = 0; j < tables[i].col_count; j++) {
            if (tables[i].cols[j].pk) {
                char* t = tables[i].cols[j].sql_type;
                if (strcasecmp(t, "INTEGER") == 0 || strcasecmp(t, "INT") == 0) {
                    tables[i].cols[j].autoinc = 1;
                }
            }
        }
    }

    sqlite3_close(db);
    *out_tables = tables;
    *out_count = count;
}

/* ── SQL DDL parser ───────────────────────────────────────────────── */

static void
skip_whitespace(const char** p)
{
    while (**p && isspace((unsigned char)**p)) {
        (*p)++;
    }
}

static int
parse_positive_int_strict(const char* s, int max_val)
{
    if (!s) {
        return 0;
    }
    while (*s == ' ' || *s == '\t') {
        s++;
    }
    const char* end = s + strlen(s);
    while (end > s && (end[-1] == ' ' || end[-1] == '\t')) {
        end--;
    }
    if (end == s || (size_t)(end - s) > 10) {
        return 0;
    }
    char buf[12];
    for (const char* p = s; p < end; p++) {
        if (*p < '0' || *p > '9') {
            return 0;
        }
        buf[p - s] = *p;
    }
    buf[end - s] = '\0';
    errno = 0;
    char* endp = NULL;
    long  v = strtol(buf, &endp, 10);
    if (errno != 0 || endp != buf + (end - s) || v <= 0 || v > max_val) {
        return 0;
    }
    return (int)v;
}

static corm_type_t
sql_type_to_corm(const char* type_str)
{
    if (!type_str || !*type_str) {
        return TYPE_TEXT;
    }
    char t[64];
    strncpy(t, type_str, sizeof(t) - 1);
    t[sizeof(t) - 1] = '\0';
    for (char* q = t; *q; q++) {
        *q = (char)tolower((unsigned char)*q);
    }

    if (strstr(t, "bigint") != NULL) {
        return TYPE_INT64;
    }
    if (strstr(t, "int") != NULL) {
        return TYPE_INT;
    }
    if (strstr(t, "float") != NULL) {
        return TYPE_FLOAT;
    }
    if (strstr(t, "double") != NULL || strstr(t, "real") != NULL) {
        return TYPE_DOUBLE;
    }
    if (strstr(t, "bool") != NULL || strstr(t, "boolean") != NULL) {
        return TYPE_BOOL;
    }
    if (strstr(t, "date") != NULL || strstr(t, "time") != NULL || strstr(t, "datetime") != NULL ||
        strstr(t, "timestamp") != NULL) {
        return TYPE_DATETIME;
    }
    if (strstr(t, "json") != NULL) {
        return TYPE_JSON;
    }
    if (strstr(t, "blob") != NULL || strstr(t, "binary") != NULL || strstr(t, "bytea") != NULL) {
        return TYPE_BLOB;
    }
    if (strstr(t, "text") != NULL) {
        return TYPE_TEXT;
    }
    if (strstr(t, "char") != NULL || strstr(t, "varchar") != NULL || strstr(t, "clob") != NULL) {
        /* Determine array size from parenthesized size, e.g. VARCHAR(256) */
        char* paren = strchr(t, '(');
        if (paren) {
            char* end = strchr(paren + 1, ')');
            if (end) {
                *end = '\0';
                if (parse_positive_int_strict(paren + 1, 65535) > 0) {
                    return TYPE_STRING;
                }
            }
        }
        return TYPE_TEXT;
    }
    return TYPE_TEXT;
}

static void
read_schema_from_sql(const char* path, tbl_t** out_tables, int* out_count)
{
    FILE* fp = fopen(path, "r");
    if (!fp) {
        die_fmt("Cannot open SQL file: %s", path);
    }

    char* buf = (char*)malloc(SQL_BUF_SIZE);
    if (!buf) {
        die_fmt("malloc failed");
    }
    size_t n = fread(buf, 1, SQL_BUF_SIZE - 1, fp);
    buf[n] = '\0';
    fclose(fp);

    /* Remove SQL comments. */
    char* clean = (char*)malloc(n + 1);
    if (!clean) {
        die_fmt("malloc failed");
    }
    size_t ci = 0;
    for (size_t i = 0; i < n;) {
        if (i + 1 < n && buf[i] == '-' && buf[i + 1] == '-') {
            while (i < n && buf[i] != '\n') {
                i++;
            }
        } else if (i + 1 < n && buf[i] == '/' && buf[i + 1] == '*') {
            i += 2;
            while (i + 1 < n && !(buf[i] == '*' && buf[i + 1] == '/')) {
                i++;
            }
            if (i + 1 < n) {
                i += 2;
            } else {
                i = n;
            }
        } else {
            clean[ci++] = buf[i++];
        }
    }
    clean[ci] = '\0';
    free(buf);
    buf = clean;

    tbl_t* tables = NULL;
    int    tcount = 0;

    const char* p = buf;
    while (*p) {
        skip_whitespace(&p);
        if (!strncasecmp(p, "CREATE TABLE", 12)) {
            p += 12;
            skip_whitespace(&p);

            /* Skip optional IF NOT EXISTS. */
            if (strncasecmp(p, "IF", 2) == 0 && isspace((unsigned char)p[2])) {
                p += 2;
                skip_whitespace(&p);
                if (strncasecmp(p, "NOT", 3) == 0 && isspace((unsigned char)p[3])) {
                    p += 3;
                    skip_whitespace(&p);
                    if (strncasecmp(p, "EXISTS", 6) == 0 &&
                        (isspace((unsigned char)p[6]) || p[6] == '"' || p[6] == '`')) {
                        p += 6;
                        skip_whitespace(&p);
                    }
                }
            }

            /* Read table name. */
            char tbl_name[SQLITE_MAX_NAME] = {0};
            skip_whitespace(&p);
            int ni = 0;
            if (*p == '"') {
                p++;
                while (*p && *p != '"') {
                    if (ni >= (int)sizeof(tbl_name) - 1) {
                        die_fmt("Table name too long (max %u)", (unsigned)sizeof(tbl_name) - 1);
                    }
                    tbl_name[ni++] = *p++;
                }
                if (*p) {
                    p++;
                }
            } else {
                while (*p && !isspace((unsigned char)*p) && *p != '(' && *p != ',') {
                    if (ni >= (int)sizeof(tbl_name) - 1) {
                        die_fmt("Table name too long (max %u)", (unsigned)sizeof(tbl_name) - 1);
                    }
                    tbl_name[ni++] = *p++;
                }
            }
            tbl_name[ni] = '\0';
            skip_whitespace(&p);
            if (*p != '(') {
                die_fmt("Expected '(' after table name in: %s", tbl_name);
                break;
            }
            p++;

            tbl_t* tbl = (tbl_t*)realloc(tables, (size_t)(tcount + 1) * sizeof(tbl_t));
            if (!tbl) {
                die_fmt("realloc failed");
            }
            tables = tbl;
            memset(&tables[tcount], 0, sizeof(tbl_t));
            strncpy(tables[tcount].name, tbl_name, sizeof(tables[tcount].name) - 1);

            /* Parse columns and constraints until matching ')'. */
            int paren_depth = 1;
            while (paren_depth > 0 && *p) {
                skip_whitespace(&p);
                if (*p == ')') {
                    paren_depth--;
                    p++;
                    continue;
                }
                if (*p == '(') {
                    paren_depth++;
                    p++;
                    continue;
                }

                /* Detect table-level CONSTRAINT ... PRIMARY KEY (...) — skip it. */
                if (strncasecmp(p, "CONSTRAINT", 10) == 0) {
                    while (*p && *p != ';') {
                        p++;
                    }
                    continue;
                }

                /* Check for PRIMARY KEY at table level (not column-level). */
                if (strncasecmp(p, "PRIMARY KEY", 11) == 0) {
                    p += 11;
                    skip_whitespace(&p);
                    if (*p == '(') {
                        p++;
                        int d = 1;
                        while (*p && d > 0) {
                            if (*p == '(') {
                                d++;
                            } else if (*p == ')') {
                                d--;
                            }
                            p++;
                        }
                    }
                    continue;
                }
                if (strncasecmp(p, "UNIQUE", 6) == 0) {
                    p += 6;
                    skip_whitespace(&p);
                    if (*p == '(') {
                        p++;
                        int depth = 1;
                        while (*p && depth > 0) {
                            if (*p == '(') {
                                depth++;
                            } else if (*p == ')') {
                                depth--;
                            }
                            p++;
                        }
                    }
                    continue;
                }
                if (strncasecmp(p, "FOREIGN KEY", 11) == 0) {
                    p += 11;
                    skip_whitespace(&p);
                    if (*p == '(') {
                        p++;
                        int depth = 1;
                        while (*p && depth > 0) {
                            if (*p == '(') {
                                depth++;
                            } else if (*p == ')') {
                                depth--;
                            }
                            p++;
                        }
                    }
                    continue;
                }

                /* Column definition. */
                col_t col;
                memset(&col, 0, sizeof(col));

                /* Column name (possibly quoted). */
                int ni = 0;
                if (*p == '"') {
                    p++;
                    while (*p && *p != '"') {
                        if (ni >= (int)sizeof(col.name) - 1) {
                            die_fmt("Column name too long (max %u)",
                                    (unsigned)sizeof(col.name) - 1);
                        }
                        col.name[ni++] = *p++;
                    }
                    if (*p) {
                        p++;
                    }
                } else {
                    while (*p && !isspace((unsigned char)*p) && *p != ',' && *p != '(' &&
                           *p != ')') {
                        if (ni >= (int)sizeof(col.name) - 1) {
                            die_fmt("Column name too long (max %u)",
                                    (unsigned)sizeof(col.name) - 1);
                        }
                        col.name[ni++] = *p++;
                    }
                }
                col.name[ni] = '\0';

                /* Type. */
                skip_whitespace(&p);
                if (*p == '(') {
                    /* Type with size, e.g. VARCHAR(256) */
                    const char* tp_start = p;
                    int         depth = 1;
                    p++;
                    while (*p && depth > 0) {
                        if (*p == '(') {
                            depth++;
                        } else if (*p == ')') {
                            depth--;
                        }
                        p++;
                    }
                    size_t tl = (size_t)(p - tp_start);
                    if (tl >= sizeof(col.sql_type)) {
                        tl = sizeof(col.sql_type) - 1;
                    }
                    strncpy(col.sql_type, tp_start, tl);
                    col.sql_type[tl] = '\0';
                } else {
                    const char* tp_start = p;
                    while (*p && !isspace((unsigned char)*p) && *p != ',' && *p != ')' &&
                           *p != '(') {
                        p++;
                    }
                    size_t tl = (size_t)(p - tp_start);
                    if (tl >= sizeof(col.sql_type)) {
                        tl = sizeof(col.sql_type) - 1;
                    }
                    strncpy(col.sql_type, tp_start, tl);
                    col.sql_type[tl] = '\0';
                    /* Append parenthesized size if present, e.g. VARCHAR(128). */
                    if (*p == '(') {
                        const char* ps = p;
                        int         depth = 1;
                        p++;
                        while (*p && depth > 0) {
                            if (*p == '(') {
                                depth++;
                            } else if (*p == ')') {
                                depth--;
                            }
                            p++;
                        }
                        size_t ps_len = (size_t)(p - ps);
                        if (ps_len < sizeof(col.sql_type) - tl) {
                            /* Copy ps to a temp buffer first since ps may overlap
                             * with col.sql_type after strncat. */
                            char ps_buf[64];
                            if (ps_len >= sizeof(ps_buf)) {
                                ps_len = sizeof(ps_buf) - 1;
                            }
                            memcpy(ps_buf, ps, ps_len);
                            ps_buf[ps_len] = '\0';
                            strncat(col.sql_type, ps_buf, sizeof(col.sql_type) - tl - 1);
                        }
                    }
                }

                /* Parse column constraints. */
                skip_whitespace(&p);
                while (*p && *p != ',' && *p != ')') {
                    if (strncasecmp(p, "NOT NULL", 8) == 0) {
                        col.not_null = 1;
                        p += 8;
                    } else if (strncasecmp(p, "NULL", 4) == 0) {
                        p += 4;
                    } else if (strncasecmp(p, "PRIMARY KEY", 11) == 0) {
                        col.pk = 1;
                        p += 11;
                    } else if (strncasecmp(p, "UNIQUE", 6) == 0) {
                        col.unique = 1;
                        p += 6;
                    } else if (strncasecmp(p, "AUTOINCREMENT", 13) == 0) {
                        col.autoinc = 1;
                        p += 13;
                    } else if (strncasecmp(p, "DEFAULT", 7) == 0) {
                        p += 7;
                        skip_whitespace(&p);
                        if (*p == '\'') {
                            p++;
                            int di = 0;
                            while (*p && *p != '\'') {
                                if (di < (int)sizeof(col.default_val) - 1) {
                                    col.default_val[di++] = *p;
                                }
                                p++;
                            }
                            if (*p) {
                                p++;
                            }
                            col.default_val[di] = '\0';
                            col.has_default = 1;
                            col.is_str_default = 1;
                        } else {
                            /* Numeric default. */
                            int di = 0;
                            while (*p && !isspace((unsigned char)*p) && *p != ',' && *p != ')') {
                                if (di < (int)sizeof(col.default_val) - 1) {
                                    col.default_val[di++] = *p;
                                }
                                p++;
                            }
                            col.default_val[di] = '\0';
                            col.has_default = 1;
                        }
                    } else {
                        p++;
                    }
                    skip_whitespace(&p);
                }

                if (ni > 0) {
                    if (tables[tcount].col_count < SQLITE_MAX_COLUMNS) {
                        tables[tcount].cols[tables[tcount].col_count++] = col;
                    }
                }

                skip_whitespace(&p);
                if (*p == ',') {
                    p++;
                }
            }

            tcount++;
        } else {
            /* Skip to next semicolon or newline. */
            while (*p && *p != ';' && *p != '\n') {
                p++;
            }
            if (*p == ';') {
                p++;
            }
        }
    }

    free(buf);
    *out_tables = tables;
    *out_count = tcount;
}

/* ── Code generators ──────────────────────────────────────────────── */

static int
is_safe_c_ident(const char* s)
{
    if (!s || !s[0]) {
        return 0;
    }
    if (!isalpha((unsigned char)s[0]) && s[0] != '_') {
        return 0;
    }
    size_t len = 1;
    for (const char* p = s + 1; *p; p++, len++) {
        if (len >= 128) {
            return 0;
        }
        if (!isalnum((unsigned char)*p) && *p != '_') {
            return 0;
        }
    }
    return 1;
}

static void
emit_c_escaped_str(FILE* f, const char* s)
{
    fputc('"', f);
    for (const unsigned char* p = (const unsigned char*)s; p && *p; p++) {
        unsigned char ch = *p;
        if (ch == '\\') {
            fputs("\\\\", f);
        } else if (ch == '"') {
            fputs("\\\"", f);
        } else if (ch == '\n') {
            fputs("\\n", f);
        } else if (ch == '\r') {
            fputs("\\r", f);
        } else if (ch == '\t') {
            fputs("\\t", f);
        } else if (ch < 0x20 || ch == 0x7f) {
            /* 3-digit octal prevents greedy hex digit absorption across adjacent literals */
            fprintf(f, "\\%03o", ch);
        } else {
            fputc((int)ch, f);
        }
    }
    fputc('"', f);
}

static void
emit_header(tbl_t* tbl, const char* output_dir, const char* prefix, int verbose)
{
    const char* pfx = prefix ? prefix : "";
    if (!is_safe_c_ident(tbl->name)) {
        die_fmt("Unsafe table identifier: %s", tbl->name);
    }
    if (pfx[0] != '\0' && !is_safe_c_ident(pfx)) {
        die_fmt("Unsafe prefix identifier: %s", pfx);
    }
    for (int i = 0; i < tbl->col_count; i++) {
        if (!is_safe_c_ident(tbl->cols[i].name)) {
            die_fmt("Unsafe column identifier: %s", tbl->cols[i].name);
        }
    }

    char hdr_path[1024], src_path[1024];
    int  hn = snprintf(hdr_path, sizeof(hdr_path), "%s/%s%s.h", output_dir, pfx, tbl->name);
    int  sn = snprintf(src_path, sizeof(src_path), "%s/%s%s.c", output_dir, pfx, tbl->name);
    if (hn < 0 || (size_t)hn >= sizeof(hdr_path) || sn < 0 || (size_t)sn >= sizeof(src_path)) {
        die_fmt("Output file path too long: %s%s", pfx, tbl->name);
    }

    /* Build the C struct type name (fail closed on overflow). */
    char struct_name[512];
    if (strlen(pfx) + strlen(tbl->name) >= sizeof(struct_name)) {
        die_fmt("Table name too long: %s%s", pfx, tbl->name);
    }
    snprintf(struct_name, sizeof(struct_name), "%s%s", pfx, tbl->name);
    /* Convert first letter to uppercase. */
    if (struct_name[0] >= 'a' && struct_name[0] <= 'z') {
        struct_name[0] -= 32;
    }

    /* Build include guard. Sized so truncation is impossible by construction
     * (struct_name < 512 by the check above, suffix is 13 chars). */
    char guard[sizeof(struct_name) + 16];
    snprintf(guard, sizeof(guard), "CORM_MODEL_%s_H", struct_name);
    for (char* q = guard; *q; q++) {
        if (!isalnum((unsigned char)*q) && *q != '_') {
            *q = '_';
        }
    }

    /* Write .h file. */
    FILE* fh = fopen_nofollow_write(hdr_path);
    if (!fh) {
        die_fmt("Cannot write %s", hdr_path);
    }

    fprintf(fh, "/* Auto-generated by corm-gen — do not edit. */\n");
    fprintf(fh, "#ifndef %s\n#define %s\n\n", guard, guard);
    fprintf(fh, "#include \"corm/model.h\"\n");
    fprintf(fh, "#include <stddef.h>\n\n");

    /* Struct typedef. */
    fprintf(fh, "typedef struct {\n");
    for (int i = 0; i < tbl->col_count; i++) {
        col_t*      c = &tbl->cols[i];
        corm_type_t ct = sql_type_to_corm(c->sql_type);

        switch (ct) {
        case TYPE_INT:
            fprintf(fh, "    int%40s%s;\n", "", c->name);
            break;
        case TYPE_INT64:
            fprintf(fh, "    int64_t%34s%s;\n", "", c->name);
            break;
        case TYPE_FLOAT:
            fprintf(fh, "    float%40s%s;\n", "", c->name);
            break;
        case TYPE_DOUBLE:
            fprintf(fh, "    double%38s%s;\n", "", c->name);
            break;
        case TYPE_BOOL:
            fprintf(fh, "    bool%43s%s;\n", "", c->name);
            break;
        case TYPE_DATETIME:
            fprintf(fh, "    int64_t%34s%s;\n", "", c->name);
            break;
        case TYPE_BLOB:
            fprintf(fh, "    uint8_t%34s%s[256];\n", "", c->name);
            break;
        case TYPE_JSON:
        case TYPE_TEXT:
            fprintf(fh, "    char*%37s%s;\n", "", c->name);
            break;
        case TYPE_STRING: {
            /* Determine string size. */
            int arr_size = 256;
            if (strstr(c->sql_type, "(") != NULL) {
                char tmp[64];
                strncpy(tmp, c->sql_type, sizeof(tmp) - 1);
                tmp[sizeof(tmp) - 1] = '\0';
                char* sep = strchr(tmp, '(');
                char* eop = strchr(sep, ')');
                if (eop) {
                    *eop = '\0';
                    int sz = parse_positive_int_strict(sep + 1, 65535);
                    if (sz > 0) {
                        arr_size = sz;
                    }
                }
            }
            fprintf(fh, "    char%38s%s[%d];\n", "", c->name, arr_size);
            break;
        }
        default:
            fprintf(fh, "    char%40s%s[%d];\n", "", c->name, 256);
            break;
        }
    }
    fprintf(fh, "} %s;\n\n", struct_name);

    /* Field array. */
    fprintf(fh, "static corm_field_t %s_fields[] = {\n", struct_name);
    for (int i = 0; i < tbl->col_count; i++) {
        col_t*       c = &tbl->cols[i];
        corm_type_t  ct = sql_type_to_corm(c->sql_type);
        unsigned int flags = 0;
        if (c->pk) {
            flags |= CORM_FLAG_PRIMARY;
        }
        if (c->autoinc) {
            flags |= CORM_FLAG_AUTOINC;
        }
        if (c->not_null) {
            flags |= CORM_FLAG_NOT_NULL;
        }
        if (c->unique) {
            flags |= CORM_FLAG_UNIQUE;
        }

        const char* type_str = NULL;
        switch (ct) {
        case TYPE_INT:
            type_str = "CORM_INT";
            break;
        case TYPE_INT64:
            type_str = "CORM_INT64";
            break;
        case TYPE_FLOAT:
            type_str = "CORM_FLOAT";
            break;
        case TYPE_DOUBLE:
            type_str = "CORM_DOUBLE";
            break;
        case TYPE_BOOL:
            type_str = "CORM_BOOL";
            break;
        case TYPE_DATETIME:
            type_str = "CORM_DATETIME";
            break;
        case TYPE_BLOB:
            type_str = "CORM_BLOB";
            break;
        case TYPE_JSON:
            type_str = "CORM_JSON";
            break;
        case TYPE_TEXT:
            type_str = "CORM_TEXT";
            break;
        case TYPE_STRING:
            type_str = "CORM_STRING";
            break;
        default:
            type_str = "CORM_TEXT";
            break;
        }

        char flags_str[128] = "";
        int  fi = 0;
        if (flags & CORM_FLAG_PRIMARY) {
            if (fi) {
                strcat(flags_str, " | ");
            }
            strcat(flags_str, "CORM_FLAG_PRIMARY");
            fi++;
        }
        if (flags & CORM_FLAG_AUTOINC) {
            if (fi) {
                strcat(flags_str, " | ");
            }
            strcat(flags_str, "CORM_FLAG_AUTOINC");
            fi++;
        }
        if (flags & CORM_FLAG_NOT_NULL) {
            if (fi) {
                strcat(flags_str, " | ");
            }
            strcat(flags_str, "CORM_FLAG_NOT_NULL");
            fi++;
        }
        if (flags & CORM_FLAG_UNIQUE) {
            if (fi) {
                strcat(flags_str, " | ");
            }
            strcat(flags_str, "CORM_FLAG_UNIQUE");
            fi++;
        }
        if (fi == 0) {
            strcpy(flags_str, "0");
        }
        if (c->has_default) {
            fprintf(
                fh, "    CORM_FIELD(%s, %s, %s, %s, ", struct_name, c->name, type_str, flags_str);
            if (c->is_str_default) {
                char   qbuf[sizeof(c->default_val) * 2 + 4];
                size_t qi = 0;
                qbuf[qi++] = '\'';
                for (const char* dp = c->default_val; *dp && qi + 3 < sizeof(qbuf); dp++) {
                    if (*dp == '\'') {
                        qbuf[qi++] = '\'';
                    }
                    qbuf[qi++] = *dp;
                }
                qbuf[qi++] = '\'';
                qbuf[qi] = '\0';
                emit_c_escaped_str(fh, qbuf);
            } else {
                emit_c_escaped_str(fh, c->default_val);
            }
            fprintf(fh, "),\n");
        } else {
            fprintf(fh,
                    "    CORM_FIELD(%s, %s, %s, %s, NULL),\n",
                    struct_name,
                    c->name,
                    type_str,
                    flags_str);
        }
    }
    fprintf(fh, "};\n\n");

    /* Extern model declaration. */
    fprintf(fh, "extern corm_model_t %s_model;\n", struct_name);
    fprintf(fh, "\n#endif /* %s */\n", guard);
    fclose(fh);

    /* Write .c file. */
    FILE* fs = fopen_nofollow_write(src_path);
    if (!fs) {
        die_fmt("Cannot write %s", src_path);
    }

    fprintf(fs, "/* Auto-generated by corm-gen — do not edit. */\n");
    fprintf(fs, "#include \"%s%s.h\"\n\n", pfx, tbl->name);
    fprintf(fs, "corm_model_t %s_model = {\n", struct_name);
    fprintf(fs, "    .table_name = \"%s\",\n", tbl->name);
    fprintf(fs, "    .struct_size = sizeof(%s),\n", struct_name);
    fprintf(fs, "    .fields = %s_fields,\n", struct_name);
    fprintf(fs, "    .field_count = %d,\n", tbl->col_count);

    /* Set primary_key to first PK field. */
    for (int i = 0; i < tbl->col_count; i++) {
        if (tbl->cols[i].pk) {
            fprintf(fs, "    .primary_key = &%s_fields[%d],\n", struct_name, i);
            break;
        }
    }
    fprintf(fs, "    .before_create = NULL,\n");
    fprintf(fs, "    .after_create  = NULL,\n");
    fprintf(fs, "    .before_update = NULL,\n");
    fprintf(fs, "    .after_update  = NULL,\n");
    fprintf(fs, "    .before_delete = NULL,\n");
    fprintf(fs, "    .after_delete  = NULL,\n");
    fprintf(fs, "    .relations     = NULL,\n");
    fprintf(fs, "    .relation_count = 0,\n");
    fprintf(fs, "    .primary_keys   = NULL,\n");
    fprintf(fs, "    .primary_key_count = 0,\n");
    fprintf(fs, "};\n");
    fclose(fs);

    if (verbose) {
        fprintf(stderr, "  generated: %s, %s\n", hdr_path, src_path);
    }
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

    fprintf(stderr, "Generated %d model file(s) in %s/\n", generated, g_output_dir);
    return 0;
}
