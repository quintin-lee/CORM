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

#define SQLITE_MAX_COLUMNS 64
#define SQLITE_MAX_NAME 256
#define SQL_MAX_FILE_BYTES (16u * 1024u * 1024u)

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
    TYPE_JSON,
    TYPE_JSONB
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
        char* sql = sqlite3_mprintf("PRAGMA table_info(\"%w\")", tables[i].name);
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
                char tname[SQLITE_MAX_NAME];
                snprintf(tname, sizeof(tname), "%s", tables[i].name);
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
            tables[i].col_count++;
        }
        sqlite3_finalize(cs);
        if (rc != SQLITE_DONE && tables[i].col_count < SQLITE_MAX_COLUMNS) {
            char msg[256];
            snprintf(msg, sizeof(msg), "%s", sqlite3_errmsg(db));
            free(tables);
            sqlite3_close(db);
            die_fmt("SQL error: %s", msg);
        }

        int pk_total = 0;
        for (int j = 0; j < tables[i].col_count; j++) {
            if (tables[i].cols[j].pk) {
                pk_total++;
            }
        }
        /* Detect AUTOINCREMENT: only valid when there is a single INTEGER/INT PK column. */
        if (pk_total == 1) {
            for (int j = 0; j < tables[i].col_count; j++) {
                if (tables[i].cols[j].pk) {
                    char* t = tables[i].cols[j].sql_type;
                    if (strcasecmp(t, "INTEGER") == 0 || strcasecmp(t, "INT") == 0) {
                        tables[i].cols[j].autoinc = 1;
                    }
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

    if (strstr(t, "bigint") != NULL || strstr(t, "bigserial") != NULL || strcmp(t, "int8") == 0 ||
        strcmp(t, "serial8") == 0) {
        return TYPE_INT64;
    }
    if (strcmp(t, "tinyint(1)") == 0 || strstr(t, "bool") != NULL) {
        return TYPE_BOOL;
    }
    if (strstr(t, "int") != NULL || strcmp(t, "serial") == 0 || strcmp(t, "serial4") == 0) {
        return TYPE_INT;
    }
    if (strstr(t, "float") != NULL) {
        return TYPE_FLOAT;
    }
    if (strstr(t, "double") != NULL || strstr(t, "real") != NULL || strstr(t, "numeric") != NULL ||
        strstr(t, "decimal") != NULL) {
        return TYPE_DOUBLE;
    }
    if (strstr(t, "date") != NULL || strstr(t, "time") != NULL || strstr(t, "datetime") != NULL ||
        strstr(t, "timestamp") != NULL) {
        return TYPE_DATETIME;
    }
    if (strstr(t, "jsonb") != NULL) {
        return TYPE_JSONB;
    }
    if (strstr(t, "json") != NULL) {
        return TYPE_JSON;
    }
    if (strstr(t, "blob") != NULL || strstr(t, "binary") != NULL || strstr(t, "bytea") != NULL) {
        return TYPE_BLOB;
    }
    if (strstr(t, "uuid") != NULL) {
        return TYPE_STRING;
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

static bool
is_ident_char(unsigned char ch)
{
    return isalnum(ch) || ch == '_';
}

static bool
match_kw(const char** pp, const char* kw)
{
    const char* p = *pp;
    size_t      klen = strlen(kw);
    if (strncasecmp(p, kw, klen) != 0) {
        return false;
    }
    if (is_ident_char((unsigned char)p[klen])) {
        return false;
    }
    *pp = p + klen;
    return true;
}

static bool
match_kw2(const char** pp, const char* kw1, const char* kw2)
{
    const char* save = *pp;
    if (!match_kw(&save, kw1)) {
        return false;
    }
    skip_whitespace(&save);
    if (!match_kw(&save, kw2)) {
        return false;
    }
    *pp = save;
    return true;
}

static void
skip_quoted_literal(const char** pp, char qch)
{
    const char* p = *pp;
    if (*p != qch) {
        return;
    }
    p++;
    while (*p) {
        if (*p == qch) {
            if (p[1] == qch) {
                p += 2;
                continue;
            }
            p++;
            break;
        }
        p++;
    }
    *pp = p;
}

static void
skip_balanced_parens(const char** pp)
{
    const char* p = *pp;
    if (*p != '(') {
        return;
    }
    int depth = 1;
    p++;
    while (*p && depth > 0) {
        if (*p == '\'' || *p == '"' || *p == '`') {
            skip_quoted_literal(&p, *p);
            continue;
        }
        if (*p == '(') {
            depth++;
        } else if (*p == ')') {
            depth--;
        }
        p++;
    }
    *pp = p;
}

static void
skip_until_comma_or_end(const char** pp)
{
    const char* p = *pp;
    int         depth = 0;
    while (*p) {
        if (*p == '\'' || *p == '"' || *p == '`') {
            skip_quoted_literal(&p, *p);
            continue;
        }
        if (*p == '(') {
            depth++;
            p++;
            continue;
        }
        if (*p == ')') {
            if (depth == 0) {
                break;
            }
            depth--;
            p++;
            continue;
        }
        if (*p == ',' && depth == 0) {
            p++;
            break;
        }
        p++;
    }
    *pp = p;
}

static void
read_sql_ident(const char** pp, char* out, size_t out_sz, const char* what)
{
    skip_whitespace(pp);
    const char* p = *pp;
    size_t      ni = 0;
    if (*p == '"' || *p == '`') {
        char q = *p++;
        while (*p) {
            if (*p == q) {
                if (p[1] == q) {
                    if (ni + 1 >= out_sz) {
                        die_fmt("%s too long (max %zu)", what, out_sz - 1);
                    }
                    out[ni++] = q;
                    p += 2;
                    continue;
                }
                p++;
                break;
            }
            if (ni + 1 >= out_sz) {
                die_fmt("%s too long (max %zu)", what, out_sz - 1);
            }
            out[ni++] = *p++;
        }
    } else {
        while (*p && !isspace((unsigned char)*p) && *p != ',' && *p != '(' && *p != ')' &&
               *p != ';') {
            if (ni + 1 >= out_sz) {
                die_fmt("%s too long (max %zu)", what, out_sz - 1);
            }
            out[ni++] = *p++;
        }
    }
    out[ni] = '\0';
    *pp = p;
}

static void
mark_table_pk_columns(tbl_t* tbl, const char** pp)
{
    skip_whitespace(pp);
    const char* p = *pp;
    if (*p != '(') {
        return;
    }
    p++;
    while (*p && *p != ')') {
        skip_whitespace(&p);
        if (*p == ')') {
            break;
        }
        char colname[SQLITE_MAX_NAME];
        read_sql_ident(&p, colname, sizeof(colname), "Constraint column name");
        for (int i = 0; i < tbl->col_count; i++) {
            if (strcmp(tbl->cols[i].name, colname) == 0) {
                tbl->cols[i].pk = 1;
            }
        }
        skip_whitespace(&p);
        while (*p && *p != ',' && *p != ')') {
            if (*p == '(') {
                skip_balanced_parens(&p);
            } else {
                p++;
            }
        }
        if (*p == ',') {
            p++;
        }
    }
    if (*p == ')') {
        p++;
    }
    *pp = p;
}

static void
mark_table_unique_if_single(tbl_t* tbl, const char** pp)
{
    skip_whitespace(pp);
    const char* p = *pp;
    if (*p != '(') {
        return;
    }
    p++;
    char first_col[SQLITE_MAX_NAME] = {0};
    int  col_cnt = 0;
    while (*p && *p != ')') {
        skip_whitespace(&p);
        if (*p == ')') {
            break;
        }
        char cname[SQLITE_MAX_NAME];
        read_sql_ident(&p, cname, sizeof(cname), "Unique column name");
        if (col_cnt == 0) {
            snprintf(first_col, sizeof(first_col), "%s", cname);
        }
        col_cnt++;
        skip_whitespace(&p);
        while (*p && *p != ',' && *p != ')') {
            if (*p == '(') {
                skip_balanced_parens(&p);
            } else {
                p++;
            }
        }
        if (*p == ',') {
            p++;
        }
    }
    if (*p == ')') {
        p++;
    }
    if (col_cnt == 1 && first_col[0]) {
        for (int i = 0; i < tbl->col_count; i++) {
            if (strcmp(tbl->cols[i].name, first_col) == 0) {
                tbl->cols[i].unique = 1;
            }
        }
    }
    *pp = p;
}

static char*
read_entire_sql_file(const char* path, size_t* out_len)
{
    FILE* fp = fopen(path, "rb");
    if (!fp) {
        die_fmt("Cannot open SQL file: %s", path);
    }

    size_t cap = 4096;
    size_t len = 0;
    char*  buf = (char*)malloc(cap);
    if (!buf) {
        fclose(fp);
        die_fmt("malloc failed");
    }

    for (;;) {
        if (len == cap - 1) {
            if (len >= SQL_MAX_FILE_BYTES) {
                /* Probe one extra byte to confirm overflow rather than exact limit. */
                int extra = fgetc(fp);
                if (extra != EOF) {
                    free(buf);
                    fclose(fp);
                    die_fmt("SQL file exceeds maximum supported size (%u bytes): %s",
                            (unsigned)SQL_MAX_FILE_BYTES,
                            path);
                }
                if (ferror(fp)) {
                    free(buf);
                    fclose(fp);
                    die_fmt("Error reading SQL file: %s", path);
                }
                break;
            }
            size_t new_cap = cap * 2;
            if (new_cap > SQL_MAX_FILE_BYTES + 1) {
                new_cap = SQL_MAX_FILE_BYTES + 1;
            }
            char* nb = (char*)realloc(buf, new_cap);
            if (!nb) {
                free(buf);
                fclose(fp);
                die_fmt("realloc failed");
            }
            buf = nb;
            cap = new_cap;
        }
        size_t chunk = fread(buf + len, 1, (cap - 1) - len, fp);
        len += chunk;
        if (chunk == 0) {
            if (ferror(fp)) {
                free(buf);
                fclose(fp);
                die_fmt("Error reading SQL file: %s", path);
            }
            break;
        }
    }

    fclose(fp);
    buf[len] = '\0';
    *out_len = len;
    return buf;
}

static void
read_schema_from_sql(const char* path, tbl_t** out_tables, int* out_count)
{
    size_t n = 0;
    char*  buf = read_entire_sql_file(path, &n);

    /* Strip SQL comments outside quoted literals/identifiers ('...', "...", `...`). */
    char* clean = (char*)malloc(n + 1);
    if (!clean) {
        free(buf);
        die_fmt("malloc failed");
    }
    size_t ci = 0;
    char   in_quote = 0;
    for (size_t i = 0; i < n;) {
        if (in_quote) {
            char ch = buf[i];
            clean[ci++] = ch;
            i++;
            if (ch == in_quote) {
                if (i < n && buf[i] == in_quote) {
                    clean[ci++] = buf[i++];
                } else {
                    in_quote = 0;
                }
            }
            continue;
        }
        if (buf[i] == '\'' || buf[i] == '"' || buf[i] == '`') {
            in_quote = buf[i];
            clean[ci++] = buf[i++];
            continue;
        }
        if (i + 1 < n && buf[i] == '-' && buf[i + 1] == '-') {
            while (i < n && buf[i] != '\n') {
                i++;
            }
            clean[ci++] = ' ';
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
            clean[ci++] = ' ';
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
        if (match_kw2(&p, "CREATE", "TABLE") ||
            (match_kw2(&p, "CREATE", "TEMP") && (skip_whitespace(&p), match_kw(&p, "TABLE"))) ||
            (match_kw2(&p, "CREATE", "TEMPORARY") &&
             (skip_whitespace(&p), match_kw(&p, "TABLE")))) {
            skip_whitespace(&p);

            /* Skip optional IF NOT EXISTS. */
            const char* ifp = p;
            if (match_kw(&ifp, "IF")) {
                skip_whitespace(&ifp);
                if (match_kw2(&ifp, "NOT", "EXISTS")) {
                    p = ifp;
                    skip_whitespace(&p);
                }
            }

            /* Read table name. */
            char tbl_name[SQLITE_MAX_NAME] = {0};
            read_sql_ident(&p, tbl_name, sizeof(tbl_name), "Table name");
            skip_whitespace(&p);
            if (*p != '(') {
                die_fmt("Expected '(' after table name in: %s", tbl_name);
            }
            p++;

            tbl_t* tbl = (tbl_t*)realloc(tables, (size_t)(tcount + 1) * sizeof(tbl_t));
            if (!tbl) {
                die_fmt("realloc failed");
            }
            tables = tbl;
            memset(&tables[tcount], 0, sizeof(tbl_t));
            snprintf(tables[tcount].name, sizeof(tables[tcount].name), "%s", tbl_name);

            /* Parse columns and constraints until matching ')'. */
            while (*p) {
                skip_whitespace(&p);
                if (*p == ')') {
                    p++;
                    break;
                }
                if (*p == ',') {
                    p++;
                    continue;
                }

                /* Optional table-level CONSTRAINT <name> prefix. */
                const char* csave = p;
                if (match_kw(&p, "CONSTRAINT")) {
                    char cname[SQLITE_MAX_NAME];
                    read_sql_ident(&p, cname, sizeof(cname), "Constraint name");
                    skip_whitespace(&p);
                    if (!cname[0]) {
                        p = csave;
                    }
                }

                const char* look = p;
                if (match_kw2(&look, "PRIMARY", "KEY") && (skip_whitespace(&look), *look == '(')) {
                    p = look;
                    mark_table_pk_columns(&tables[tcount], &p);
                    skip_until_comma_or_end(&p);
                    continue;
                }
                look = p;
                if (match_kw(&look, "UNIQUE") &&
                    (skip_whitespace(&look),
                     *look == '(' || match_kw(&look, "KEY") || match_kw(&look, "INDEX"))) {
                    if (*look != '(') {
                        char iname[SQLITE_MAX_NAME];
                        read_sql_ident(&look, iname, sizeof(iname), "Index name");
                        skip_whitespace(&look);
                    }
                    p = look;
                    mark_table_unique_if_single(&tables[tcount], &p);
                    skip_until_comma_or_end(&p);
                    continue;
                }
                look = p;
                if ((match_kw2(&look, "FOREIGN", "KEY") || match_kw(&look, "CHECK")) &&
                    (skip_whitespace(&look), *look == '(')) {
                    p = look;
                    skip_until_comma_or_end(&p);
                    continue;
                }
                look = p;
                if (match_kw(&look, "INDEX") || match_kw(&look, "KEY")) {
                    skip_whitespace(&look);
                    if (*look == '(') {
                        p = look;
                        skip_until_comma_or_end(&p);
                        continue;
                    }
                    if (*look == '"' || *look == '`' || isalpha((unsigned char)*look)) {
                        const char* id_start = look;
                        char        tok[SQLITE_MAX_NAME];
                        read_sql_ident(&look, tok, sizeof(tok), "Index name");
                        skip_whitespace(&look);
                        /* If tok followed by '(' is NOT a column type (VARCHAR, INT, etc.), it's
                         * MySQL KEY idx_name (col). Note if id was unquoted VARCHAR(...), skip. */
                        bool looks_like_type =
                            (*id_start != '"' && *id_start != '`') &&
                            (strcasecmp(tok, "VARCHAR") == 0 || strcasecmp(tok, "NVARCHAR") == 0 ||
                             strcasecmp(tok, "CHAR") == 0 || strcasecmp(tok, "NCHAR") == 0 ||
                             strcasecmp(tok, "VARBINARY") == 0 || strcasecmp(tok, "BINARY") == 0 ||
                             strcasecmp(tok, "DECIMAL") == 0 || strcasecmp(tok, "NUMERIC") == 0 ||
                             strcasecmp(tok, "INT") == 0 || strcasecmp(tok, "INTEGER") == 0 ||
                             strcasecmp(tok, "BIGINT") == 0 || strcasecmp(tok, "SMALLINT") == 0 ||
                             strcasecmp(tok, "TINYINT") == 0);
                        if (!looks_like_type && *look == '(') {
                            p = look;
                            skip_until_comma_or_end(&p);
                            continue;
                        }
                    }
                }
                p = csave;

                /* Column definition. */
                col_t col;
                memset(&col, 0, sizeof(col));
                read_sql_ident(&p, col.name, sizeof(col.name), "Column name");
                int ni = (int)strlen(col.name);

                /* Type. */
                skip_whitespace(&p);
                if (*p == '(') {
                    const char* tp_start = p;
                    skip_balanced_parens(&p);
                    size_t tl = (size_t)(p - tp_start);
                    if (tl >= sizeof(col.sql_type)) {
                        tl = sizeof(col.sql_type) - 1;
                    }
                    memcpy(col.sql_type, tp_start, tl);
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
                    memcpy(col.sql_type, tp_start, tl);
                    col.sql_type[tl] = '\0';
                    /* Append parenthesized size if present, e.g. VARCHAR(128). */
                    if (*p == '(') {
                        const char* ps = p;
                        skip_balanced_parens(&p);
                        size_t ps_len = (size_t)(p - ps);
                        if (ps_len < sizeof(col.sql_type) - tl) {
                            memcpy(col.sql_type + tl, ps, ps_len);
                            col.sql_type[tl + ps_len] = '\0';
                        }
                    }
                }

                /* Parse column constraints. */
                skip_whitespace(&p);
                while (*p && *p != ',' && *p != ')') {
                    if (match_kw2(&p, "NOT", "NULL")) {
                        col.not_null = 1;
                    } else if (match_kw(&p, "NULL")) {
                        /* nullable */
                    } else if (match_kw2(&p, "PRIMARY", "KEY")) {
                        col.pk = 1;
                    } else if (match_kw(&p, "UNIQUE")) {
                        col.unique = 1;
                    } else if (match_kw(&p, "AUTOINCREMENT") || match_kw(&p, "AUTO_INCREMENT")) {
                        col.autoinc = 1;
                    } else if (match_kw(&p, "DEFAULT")) {
                        skip_whitespace(&p);
                        if (*p == '\'') {
                            p++;
                            int di = 0;
                            while (*p) {
                                if (*p == '\'') {
                                    if (p[1] == '\'') {
                                        if (di < (int)sizeof(col.default_val) - 1) {
                                            col.default_val[di++] = '\'';
                                        }
                                        p += 2;
                                        continue;
                                    }
                                    p++;
                                    break;
                                }
                                if (di < (int)sizeof(col.default_val) - 1) {
                                    col.default_val[di++] = *p;
                                }
                                p++;
                            }
                            col.default_val[di] = '\0';
                            col.has_default = 1;
                            col.is_str_default = 1;
                        } else if (*p == '(') {
                            const char* ds = p;
                            skip_balanced_parens(&p);
                            size_t dlen = (size_t)(p - ds);
                            if (dlen >= sizeof(col.default_val)) {
                                dlen = sizeof(col.default_val) - 1;
                            }
                            memcpy(col.default_val, ds, dlen);
                            col.default_val[dlen] = '\0';
                            col.has_default = 1;
                        } else {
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
                    } else if (*p == '(') {
                        skip_balanced_parens(&p);
                    } else if (*p == '\'' || *p == '"' || *p == '`') {
                        skip_quoted_literal(&p, *p);
                    } else if (is_ident_char((unsigned char)*p)) {
                        while (is_ident_char((unsigned char)*p)) {
                            p++;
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
            /* Skip to next semicolon or newline, respecting quoted strings. */
            while (*p && *p != ';' && *p != '\n') {
                if (*p == '\'' || *p == '"' || *p == '`') {
                    skip_quoted_literal(&p, *p);
                } else {
                    p++;
                }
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

static bool
is_c_or_cxx_keyword(const char* s)
{
    static const char* const kws[] = {
        "alignas",  "alignof",   "auto",      "bool",     "break",    "case",     "char",
        "class",    "const",     "constexpr", "continue", "default",  "delete",   "do",
        "double",   "else",      "enum",      "explicit", "export",   "extern",   "false",
        "float",    "for",       "friend",    "goto",     "if",       "inline",   "int",
        "long",     "mutable",   "namespace", "new",      "noexcept", "nullptr",  "operator",
        "private",  "protected", "public",    "register", "restrict", "return",   "short",
        "signed",   "sizeof",    "static",    "struct",   "switch",   "template", "this",
        "throw",    "true",      "try",       "typedef",  "typeid",   "typename", "union",
        "unsigned", "using",     "virtual",   "void",     "volatile", "while",
    };
    for (size_t i = 0; i < sizeof(kws) / sizeof(kws[0]); i++) {
        if (strcmp(s, kws[i]) == 0) {
            return true;
        }
    }
    return false;
}

static bool
make_c_member_ident(const char* sql_name, char* out, size_t out_sz)
{
    if (is_c_or_cxx_keyword(sql_name)) {
        int n = snprintf(out, out_sz, "%s_", sql_name);
        if (n < 0 || (size_t)n >= out_sz) {
            die_fmt("Column identifier too long: %s", sql_name);
        }
        return true;
    }
    int n = snprintf(out, out_sz, "%s", sql_name);
    if (n < 0 || (size_t)n >= out_sz) {
        die_fmt("Column identifier too long: %s", sql_name);
    }
    return false;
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
    fprintf(fh, "#include <stdbool.h>\n");
    fprintf(fh, "#include <stddef.h>\n");
    fprintf(fh, "#include <stdint.h>\n\n");
    fprintf(fh, "#ifdef __cplusplus\nextern \"C\" {\n#endif\n\n");

    /* Struct typedef. */
    fprintf(fh, "typedef struct {\n");
    for (int i = 0; i < tbl->col_count; i++) {
        col_t*      c = &tbl->cols[i];
        corm_type_t ct = sql_type_to_corm(c->sql_type);
        char        member_name[SQLITE_MAX_NAME + 4];
        make_c_member_ident(c->name, member_name, sizeof(member_name));

        switch (ct) {
        case TYPE_INT:
            fprintf(fh, "    int%40s%s;\n", "", member_name);
            break;
        case TYPE_INT64:
            fprintf(fh, "    int64_t%34s%s;\n", "", member_name);
            break;
        case TYPE_FLOAT:
            fprintf(fh, "    float%40s%s;\n", "", member_name);
            break;
        case TYPE_DOUBLE:
            fprintf(fh, "    double%38s%s;\n", "", member_name);
            break;
        case TYPE_BOOL:
            fprintf(fh, "    bool%43s%s;\n", "", member_name);
            break;
        case TYPE_DATETIME:
            fprintf(fh, "    int64_t%34s%s;\n", "", member_name);
            break;
        case TYPE_BLOB:
            fprintf(fh, "    uint8_t%34s%s[256];\n", "", member_name);
            break;
        case TYPE_JSON:
        case TYPE_JSONB:
        case TYPE_TEXT:
            fprintf(fh, "    char*%37s%s;\n", "", member_name);
            break;
        case TYPE_STRING: {
            /* Determine string size (37 for UUID, or parenthesized size). */
            int arr_size = 256;
            if (strcasecmp(c->sql_type, "uuid") == 0) {
                arr_size = 37;
            } else if (strstr(c->sql_type, "(") != NULL) {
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
            fprintf(fh, "    char%38s%s[%d];\n", "", member_name, arr_size);
            break;
        }
        default:
            fprintf(fh, "    char%40s%s[%d];\n", "", member_name, 256);
            break;
        }
    }
    fprintf(fh, "} %s;\n\n", struct_name);

    /* Extern declarations (defined cleanly in the matching .c TU). */
    fprintf(fh, "extern corm_field_t %s_fields[];\n", struct_name);
    fprintf(fh, "extern corm_model_t %s_model;\n", struct_name);
    fprintf(fh, "\n#ifdef __cplusplus\n}\n#endif\n");
    fprintf(fh, "\n#endif /* %s */\n", guard);
    fclose(fh);

    /* Write .c file. */
    FILE* fs = fopen_nofollow_write(src_path);
    if (!fs) {
        die_fmt("Cannot write %s", src_path);
    }

    fprintf(fs, "/* Auto-generated by corm-gen — do not edit. */\n");
    fprintf(fs, "#include \"%s%s.h\"\n\n", pfx, tbl->name);

    fprintf(fs, "corm_field_t %s_fields[] = {\n", struct_name);
    for (int i = 0; i < tbl->col_count; i++) {
        col_t*       c = &tbl->cols[i];
        corm_type_t  ct = sql_type_to_corm(c->sql_type);
        char         member_name[SQLITE_MAX_NAME + 4];
        bool         is_kw = make_c_member_ident(c->name, member_name, sizeof(member_name));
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
        case TYPE_JSONB:
            type_str = "CORM_JSONB";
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

        if (is_kw) {
            fprintf(fs,
                    "    {.name = \"%s\", .type = %s, .offset = offsetof(%s, %s), "
                    ".size = sizeof(((%s*)0)->%s), .flags = %s, .default_value = ",
                    c->name,
                    type_str,
                    struct_name,
                    member_name,
                    struct_name,
                    member_name,
                    flags_str);
            if (c->has_default) {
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
                    emit_c_escaped_str(fs, qbuf);
                } else {
                    emit_c_escaped_str(fs, c->default_val);
                }
            } else {
                fputs("NULL", fs);
            }
            fprintf(fs, "},\n");
        } else if (c->has_default) {
            fprintf(
                fs, "    CORM_FIELD(%s, %s, %s, %s, ", struct_name, c->name, type_str, flags_str);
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
                emit_c_escaped_str(fs, qbuf);
            } else {
                emit_c_escaped_str(fs, c->default_val);
            }
            fprintf(fs, "),\n");
        } else {
            fprintf(fs,
                    "    CORM_FIELD(%s, %s, %s, %s, NULL),\n",
                    struct_name,
                    c->name,
                    type_str,
                    flags_str);
        }
    }
    fprintf(fs, "};\n\n");

    int pk_count = 0;
    for (int i = 0; i < tbl->col_count; i++) {
        if (tbl->cols[i].pk) {
            pk_count++;
        }
    }
    if (pk_count > 1) {
        fprintf(fs, "static corm_field_t* %s_pks[] = {\n", struct_name);
        for (int i = 0; i < tbl->col_count; i++) {
            if (tbl->cols[i].pk) {
                fprintf(fs, "    &%s_fields[%d],\n", struct_name, i);
            }
        }
        fprintf(fs, "};\n\n");
    }

    fprintf(fs, "corm_model_t %s_model = {\n", struct_name);
    fprintf(fs, "    .table_name = \"%s\",\n", tbl->name);
    fprintf(fs, "    .struct_size = sizeof(%s),\n", struct_name);
    fprintf(fs, "    .fields = %s_fields,\n", struct_name);
    fprintf(fs, "    .field_count = %d,\n", tbl->col_count);

    /* Set primary_key to first PK field, plus composite PK array if pk_count > 1. */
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
    if (pk_count > 1) {
        fprintf(fs, "    .primary_keys   = %s_pks,\n", struct_name);
        fprintf(fs, "    .primary_key_count = %d,\n", pk_count);
    } else {
        fprintf(fs, "    .primary_keys   = NULL,\n");
        fprintf(fs, "    .primary_key_count = 0,\n");
    }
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
