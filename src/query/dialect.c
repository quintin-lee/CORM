/**
 * @file dialect.c
 * @brief Dialect-specific SQL placeholders, identifier quoting, autoinc, and DDL column types.
 */
#include "corm/corm_pub.h"
#include "internal/corm_internal.h"
#include <limits.h>
#include <locale.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ── SQL dialect abstraction (thread-safe: all functions write to
 * caller-supplied buffers) ── */

static const char*
dialect_sqlite_type_name(corm_field_type_t type)
{
    switch (type) {
    case CORM_INT:
    case CORM_INT64:
    case CORM_BOOL:
        return "INTEGER";
    case CORM_FLOAT:
    case CORM_DOUBLE:
        return "REAL";
    case CORM_BLOB:
        return "BLOB";
    case CORM_DATETIME:
        return "DATETIME";
    case CORM_STRING:
    case CORM_TEXT:
    case CORM_JSON:
    case CORM_JSONB:
    default:
        return "TEXT";
    }
}

static void
dialect_mysql_type_name(corm_field_type_t type, size_t size, char* buf, size_t bufsz)
{
    switch (type) {
    case CORM_INT:
        strncpy(buf, "INT", bufsz);
        break;
    case CORM_INT64:
        strncpy(buf, "BIGINT", bufsz);
        break;
    case CORM_FLOAT:
        strncpy(buf, "FLOAT", bufsz);
        break;
    case CORM_DOUBLE:
        strncpy(buf, "DOUBLE", bufsz);
        break;
    case CORM_STRING:
        snprintf(buf, bufsz, "VARCHAR(%zu)", size > 0 && size < 65535 ? size : 255);
        break;
    case CORM_BLOB:
        strncpy(buf, "BLOB", bufsz);
        break;
    case CORM_BOOL:
        strncpy(buf, "TINYINT(1)", bufsz);
        break;
    case CORM_DATETIME:
        strncpy(buf, "DATETIME", bufsz);
        break;
    case CORM_JSON:
    case CORM_JSONB:
        strncpy(buf, "JSON", bufsz);
        break;
    case CORM_TEXT:
    default:
        strncpy(buf, "TEXT", bufsz);
        break;
    }
}

static void
dialect_pg_type_name(corm_field_type_t type, size_t size, char* buf, size_t bufsz)
{
    switch (type) {
    case CORM_INT:
        strncpy(buf, "INTEGER", bufsz);
        break;
    case CORM_INT64:
        strncpy(buf, "BIGINT", bufsz);
        break;
    case CORM_FLOAT:
        strncpy(buf, "REAL", bufsz);
        break;
    case CORM_DOUBLE:
        strncpy(buf, "DOUBLE PRECISION", bufsz);
        break;
    case CORM_STRING:
        snprintf(buf, bufsz, "VARCHAR(%zu)", size > 0 && size < 65535 ? size : 255);
        break;
    case CORM_BLOB:
        strncpy(buf, "BYTEA", bufsz);
        break;
    case CORM_BOOL:
        strncpy(buf, "BOOLEAN", bufsz);
        break;
    case CORM_DATETIME:
        strncpy(buf, "TIMESTAMP", bufsz);
        break;
    case CORM_JSON:
    case CORM_JSONB:
        strncpy(buf, "JSONB", bufsz);
        break;
    case CORM_TEXT:
    default:
        strncpy(buf, "TEXT", bufsz);
        break;
    }
}

static void
dialect_oracle_type_name(corm_field_type_t type, size_t size, char* buf, size_t bufsz)
{
    switch (type) {
    case CORM_INT:
        strncpy(buf, "NUMBER(10)", bufsz);
        break;
    case CORM_INT64:
        strncpy(buf, "NUMBER(19)", bufsz);
        break;
    case CORM_FLOAT:
        strncpy(buf, "BINARY_FLOAT", bufsz);
        break;
    case CORM_DOUBLE:
        strncpy(buf, "BINARY_DOUBLE", bufsz);
        break;
    case CORM_STRING:
        if (size > 4000) {
            strncpy(buf, "CLOB", bufsz);
        } else {
            snprintf(buf, bufsz, "VARCHAR2(%zu)", size > 0 ? size : (size_t)255);
        }
        break;
    case CORM_BLOB:
        strncpy(buf, "BLOB", bufsz);
        break;
    case CORM_BOOL:
        strncpy(buf, "NUMBER(1)", bufsz);
        break;
    case CORM_DATETIME:
        strncpy(buf, "TIMESTAMP", bufsz);
        break;
    case CORM_JSON:
    case CORM_JSONB:
    case CORM_TEXT:
    default:
        strncpy(buf, "CLOB", bufsz);
        break;
    }
}

/* Write 0-indexed dialect bind placeholder ("?" for SQLite/MySQL, "$n" for PostgreSQL, ":n" for Oracle). */
void
corm_dialect_placeholder_str(corm_backend_type_t backend, int index, char* buf, size_t bufsz)
{
    if (!buf || bufsz == 0) {
        return;
    }
    if (index < 0 || index == INT_MAX) {
        buf[0] = '\0';
        return;
    }
    switch (backend) {
    case CORM_BACKEND_POSTGRES: {
        int n = snprintf(buf, bufsz, "$%d", index + 1);
        if (n < 0 || (size_t)n >= bufsz) {
            buf[0] = '\0';
        }
        break;
    }
    case CORM_BACKEND_ORACLE: {
        int n = snprintf(buf, bufsz, ":%d", index + 1);
        if (n < 0 || (size_t)n >= bufsz) {
            buf[0] = '\0';
        }
        break;
    }
    case CORM_BACKEND_MYSQL:
    case CORM_BACKEND_SQLITE:
    default:
        if (bufsz < 2) {
            buf[0] = '\0';
            return;
        }
        buf[0] = '?';
        buf[1] = '\0';
        break;
    }
}

/* Return opening/closing identifier quote character for SQL dialects (empty for MongoDB). */
const char*
corm_dialect_quote(corm_backend_type_t backend, const char* name)
{
    (void)name;
    switch (backend) {
    case CORM_BACKEND_POSTGRES:
    case CORM_BACKEND_ORACLE:
        return "\"";
    case CORM_BACKEND_MYSQL:
        return "`";
    case CORM_BACKEND_SQLITE:
        return "\"";
    case CORM_BACKEND_MONGODB:
        return "";
    }
    return "";
}

const char*
corm_dialect_autoinc(corm_backend_type_t backend)
{
    switch (backend) {
    case CORM_BACKEND_SQLITE:
        return "INTEGER PRIMARY KEY AUTOINCREMENT";
    case CORM_BACKEND_MYSQL:
        return "INTEGER AUTO_INCREMENT";
    case CORM_BACKEND_POSTGRES:
        return "BIGSERIAL PRIMARY KEY";
    case CORM_BACKEND_ORACLE:
        return "NUMBER(19) GENERATED BY DEFAULT AS IDENTITY PRIMARY KEY";
    case CORM_BACKEND_MONGODB:
        return "";
    }
    return "";
}

void
corm_dialect_type_name_str(
    corm_backend_type_t backend, corm_field_type_t type, size_t size, char* buf, size_t bufsz)
{
    if (!buf || bufsz == 0) {
        return;
    }
    buf[0] = '\0';
    switch (backend) {
    case CORM_BACKEND_SQLITE:
        strncpy(buf, dialect_sqlite_type_name(type), bufsz);
        break;
    case CORM_BACKEND_MYSQL:
        dialect_mysql_type_name(type, size, buf, bufsz);
        break;
    case CORM_BACKEND_POSTGRES:
        dialect_pg_type_name(type, size, buf, bufsz);
        break;
    case CORM_BACKEND_ORACLE:
        dialect_oracle_type_name(type, size, buf, bufsz);
        break;
    default:
        strncpy(buf, "TEXT", bufsz);
        break;
    }
    buf[bufsz - 1] = '\0';
}

/* Return CREATE TABLE IF NOT EXISTS clause fragment for SQL dialects. */
const char*
corm_dialect_if_not_exists(corm_backend_type_t backend)
{
    if (backend == CORM_BACKEND_ORACLE) {
        return "";
    }
    return "IF NOT EXISTS";
}

/* Format finite double using POSIX decimal notation regardless of LC_NUMERIC locale. */
bool
corm_format_double_c(double val, char* buf, size_t buf_sz)
{
    if (!buf || buf_sz == 0 || !isfinite(val)) {
        if (buf && buf_sz > 0) {
            buf[0] = '\0';
        }
        return false;
    }
    int n = snprintf(buf, buf_sz, "%.17g", val);
    if (n < 0 || (size_t)n >= buf_sz) {
        buf[0] = '\0';
        return false;
    }
    const struct lconv* lc = localeconv();
    const char*         dp = (lc && lc->decimal_point) ? lc->decimal_point : ".";
    if (dp[0] != '\0' && (dp[0] != '.' || dp[1] != '\0')) {
        size_t dp_len = strlen(dp);
        char*  hit = strstr(buf, dp);
        if (hit && dp_len >= 1) {
            *hit = '.';
            if (dp_len > 1) {
                memmove(hit + 1, hit + dp_len, strlen(hit + dp_len) + 1);
            }
        }
    }
    return true;
}

/* Parse ASCII floating-point string into double under POSIX '.' decimal rules. */
double
corm_parse_double_c(const char* s, bool* ok)
{
    if (ok) {
        *ok = false;
    }
    if (!s || s[0] == '\0') {
        return 0.0;
    }
    const struct lconv* lc = localeconv();
    const char*         dp = (lc && lc->decimal_point) ? lc->decimal_point : ".";
    if (dp[0] == '\0' || (dp[0] == '.' && dp[1] == '\0')) {
        char*  end = NULL;
        double v = strtod(s, &end);
        if (ok) {
            *ok = (end != s);
        }
        return v;
    }
    char* tmp = corm_strdup(s);
    if (!tmp) {
        return 0.0;
    }
    for (char* p = tmp; *p; p++) {
        if (*p == '.') {
            *p = dp[0];
        }
    }
    char*  end = NULL;
    double v = strtod(tmp, &end);
    if (ok) {
        *ok = (end != tmp);
    }
    corm_free(tmp);
    return v;
}
