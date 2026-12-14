/**
 * @file sql_parser.c
 * @brief SQL DDL tokenizer and CREATE TABLE column/constraint parser for corm-gen.
 */
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "corm_gen.h"

/* ── SQL DDL parser ───────────────────────────────────────────────── */

static void
skip_whitespace(const char** p)
{
    while (**p && isspace((unsigned char)**p)) {
        (*p)++;
    }
}

int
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

/* Map SQL column type name (e.g. VARCHAR(n), BIGINT, JSONB) onto corm-gen type enum. */
corm_type_t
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

static char*
strip_sql_comments(const char* buf, size_t n)
{
    char* clean = (char*)malloc(n + 1);
    if (!clean) {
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
            i = (i + 1 < n) ? (i + 2) : n;
            clean[ci++] = ' ';
        } else {
            clean[ci++] = buf[i++];
        }
    }
    clean[ci] = '\0';
    return clean;
}

/* Consume table-level PRIMARY KEY / UNIQUE constraints inside CREATE TABLE body. */
static bool
try_consume_table_constraint(tbl_t* tbl, const char** pp)
{
    const char* p = *pp;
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
        mark_table_pk_columns(tbl, &p);
        skip_until_comma_or_end(&p);
        *pp = p;
        return true;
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
        mark_table_unique_if_single(tbl, &p);
        skip_until_comma_or_end(&p);
        *pp = p;
        return true;
    }
    look = p;
    if ((match_kw2(&look, "FOREIGN", "KEY") || match_kw(&look, "CHECK")) &&
        (skip_whitespace(&look), *look == '(')) {
        p = look;
        skip_until_comma_or_end(&p);
        *pp = p;
        return true;
    }
    look = p;
    if (match_kw(&look, "INDEX") || match_kw(&look, "KEY")) {
        skip_whitespace(&look);
        if (*look == '(') {
            p = look;
            skip_until_comma_or_end(&p);
            *pp = p;
            return true;
        }
        if (*look == '"' || *look == '`' || isalpha((unsigned char)*look)) {
            const char* id_start = look;
            char        tok[SQLITE_MAX_NAME];
            read_sql_ident(&look, tok, sizeof(tok), "Index name");
            skip_whitespace(&look);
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
                *pp = p;
                return true;
            }
        }
    }
    *pp = csave;
    return false;
}

static void
parse_sql_column_default(col_t* col, const char** pp)
{
    const char* p = *pp;
    skip_whitespace(&p);
    if (*p == '\'') {
        p++;
        int di = 0;
        while (*p) {
            if (*p == '\'') {
                if (p[1] == '\'') {
                    if (di < (int)sizeof(col->default_val) - 1) {
                        col->default_val[di++] = '\'';
                    }
                    p += 2;
                    continue;
                }
                p++;
                break;
            }
            if (di < (int)sizeof(col->default_val) - 1) {
                col->default_val[di++] = *p;
            }
            p++;
        }
        col->default_val[di] = '\0';
        col->has_default = 1;
        col->is_str_default = 1;
    } else if (*p == '(') {
        const char* ds = p;
        skip_balanced_parens(&p);
        size_t dlen = (size_t)(p - ds);
        if (dlen >= sizeof(col->default_val)) {
            dlen = sizeof(col->default_val) - 1;
        }
        memcpy(col->default_val, ds, dlen);
        col->default_val[dlen] = '\0';
        col->has_default = 1;
    } else {
        int di = 0;
        while (*p && !isspace((unsigned char)*p) && *p != ',' && *p != ')') {
            if (di < (int)sizeof(col->default_val) - 1) {
                col->default_val[di++] = *p;
            }
            p++;
        }
        col->default_val[di] = '\0';
        col->has_default = 1;
    }
    *pp = p;
}

/* Parse a single column definition (name, SQL type, nullability, PK, default, unique). */
static void
parse_sql_column_def(tbl_t* tbl, const char** pp)
{
    const char* p = *pp;
    col_t       col;
    memset(&col, 0, sizeof(col));
    read_sql_ident(&p, col.name, sizeof(col.name), "Column name");
    int ni = (int)strlen(col.name);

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
        while (*p && !isspace((unsigned char)*p) && *p != ',' && *p != ')' && *p != '(') {
            p++;
        }
        size_t tl = (size_t)(p - tp_start);
        if (tl >= sizeof(col.sql_type)) {
            tl = sizeof(col.sql_type) - 1;
        }
        memcpy(col.sql_type, tp_start, tl);
        col.sql_type[tl] = '\0';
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
            parse_sql_column_default(&col, &p);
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

    if (ni > 0 && tbl->col_count < SQLITE_MAX_COLUMNS) {
        tbl->cols[tbl->col_count++] = col;
    } else if (ni > 0) {
        char tname[SQLITE_MAX_NAME];
        snprintf(tname, sizeof(tname), "%s", tbl->name);
        die_fmt("table %s exceeds the %d-column cap", tname, SQLITE_MAX_COLUMNS);
    }
    *pp = p;
}

/* Parse all CREATE TABLE statements from SQL DDL file `path` into `out_tables`. */
void
read_schema_from_sql(const char* path, tbl_t** out_tables, int* out_count)
{
    size_t n = 0;
    char*  raw = read_entire_sql_file(path, &n);
    char*  buf = strip_sql_comments(raw, n);
    free(raw);

    tbl_t*      tables = NULL;
    int         tcount = 0;
    const char* p = buf;
    while (*p) {
        skip_whitespace(&p);
        if (match_kw2(&p, "CREATE", "TABLE") ||
            (match_kw2(&p, "CREATE", "TEMP") && (skip_whitespace(&p), match_kw(&p, "TABLE"))) ||
            (match_kw2(&p, "CREATE", "TEMPORARY") &&
             (skip_whitespace(&p), match_kw(&p, "TABLE")))) {
            skip_whitespace(&p);
            const char* ifp = p;
            if (match_kw(&ifp, "IF")) {
                skip_whitespace(&ifp);
                if (match_kw2(&ifp, "NOT", "EXISTS")) {
                    p = ifp;
                    skip_whitespace(&p);
                }
            }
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
                if (!try_consume_table_constraint(&tables[tcount], &p)) {
                    parse_sql_column_def(&tables[tcount], &p);
                }
                skip_whitespace(&p);
                if (*p == ',') {
                    p++;
                }
            }
            tcount++;
        } else {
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
