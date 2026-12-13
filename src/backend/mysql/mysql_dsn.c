/**
 * @file mysql_dsn.c
 * @brief MySQL URI/DSN parser, TLS option validator, wire-type mapper, and error mapping.
 */
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "corm/corm.h"
#include "internal/corm_internal.h"

/* ── MySQL DSN & Wire Helpers ── */

static bool
mysql_ci_eq(const char* a, const char* b)
{
    while (*a && *b) {
        unsigned char ca = (unsigned char)*a++;
        unsigned char cb = (unsigned char)*b++;
        if (ca >= 'A' && ca <= 'Z') {
            ca = (unsigned char)(ca - 'A' + 'a');
        }
        if (cb >= 'A' && cb <= 'Z') {
            cb = (unsigned char)(cb - 'A' + 'a');
        }
        if (ca != cb) {
            return false;
        }
    }
    return *a == '\0' && *b == '\0';
}

static corm_err_t
mysql_parse_dsn_authority(
    char* buf, corm_mysql_dsn_t* out, const char** out_rest, char* err_buf, size_t err_buf_sz)
{
    const char* p = buf;
    char*       auth_end = corm_find_authority_end(buf);
    char*       at = corm_find_last_at_before(buf, auth_end);
    if (!at) {
        *out_rest = p;
        return CORM_OK;
    }
    *at = '\0';
    char* colon = strchr(buf, ':');
    if (colon) {
        corm_err_t uerr =
            corm_uri_percent_decode(buf, (size_t)(colon - buf), out->user, sizeof(out->user));
        corm_err_t perr = (uerr == CORM_OK)
                              ? corm_uri_percent_decode(
                                    colon + 1, strlen(colon + 1), out->pass, sizeof(out->pass))
                              : CORM_OK;
        if (uerr != CORM_OK || perr != CORM_OK) {
            corm_err_t rc = (uerr != CORM_OK) ? uerr : perr;
            if (err_buf && err_buf_sz > 0) {
                snprintf(err_buf,
                         err_buf_sz,
                         rc == CORM_ERR_BOUNDS ? "DSN user/password too long"
                                               : "Malformed percent-encoding in DSN user/password");
            }
            return rc;
        }
    } else {
        corm_err_t uerr = corm_uri_percent_decode(buf, strlen(buf), out->user, sizeof(out->user));
        if (uerr != CORM_OK) {
            if (err_buf && err_buf_sz > 0) {
                snprintf(err_buf,
                         err_buf_sz,
                         uerr == CORM_ERR_BOUNDS ? "DSN user too long"
                                                 : "Malformed percent-encoding in DSN user");
            }
            return uerr;
        }
    }
    *out_rest = at + 1;
    return CORM_OK;
}

static corm_err_t
mysql_parse_dsn_ssl_mode(const char*            qval,
                         corm_mysql_ssl_mode_t* out_mode,
                         char*                  err_buf,
                         size_t                 err_buf_sz)
{
    char       ssl_dec[64];
    corm_err_t serr = corm_uri_percent_decode(qval, strlen(qval), ssl_dec, sizeof(ssl_dec));
    if (serr != CORM_OK) {
        if (err_buf && err_buf_sz > 0) {
            snprintf(err_buf, err_buf_sz, "Malformed MySQL ssl-mode encoding");
        }
        return serr;
    }
    if (mysql_ci_eq(ssl_dec, "disabled")) {
        *out_mode = CORM_MYSQL_SSL_DISABLED;
    } else if (mysql_ci_eq(ssl_dec, "preferred")) {
        *out_mode = CORM_MYSQL_SSL_PREFERRED;
    } else if (mysql_ci_eq(ssl_dec, "required")) {
        *out_mode = CORM_MYSQL_SSL_REQUIRED;
    } else if (mysql_ci_eq(ssl_dec, "verify_ca")) {
        *out_mode = CORM_MYSQL_SSL_VERIFY_CA;
    } else if (mysql_ci_eq(ssl_dec, "verify_identity")) {
        *out_mode = CORM_MYSQL_SSL_VERIFY_IDENTITY;
    } else {
        if (err_buf && err_buf_sz > 0) {
            snprintf(err_buf, err_buf_sz, "Unsupported MySQL ssl-mode: %s", ssl_dec);
        }
        return CORM_ERR_TYPE;
    }
    return CORM_OK;
}

static corm_err_t
mysql_parse_dsn_ssl_path(
    const char* qkey, const char* qval, char* dst, size_t dst_sz, char* err_buf, size_t err_buf_sz)
{
    corm_err_t perr = corm_uri_percent_decode(qval, strlen(qval), dst, dst_sz);
    if (perr != CORM_OK && err_buf && err_buf_sz > 0) {
        snprintf(err_buf,
                 err_buf_sz,
                 perr == CORM_ERR_BOUNDS ? "MySQL DSN %s path too long" : "Malformed MySQL DSN %s",
                 qkey);
    }
    return perr;
}

static corm_err_t
mysql_parse_dsn_query(char* query_str, corm_mysql_dsn_t* out, char* err_buf, size_t err_buf_sz)
{
    char* cur = query_str;
    while (cur && *cur) {
        char* amp = strchr(cur, '&');
        if (amp) {
            *amp = '\0';
        }
        if (*cur) {
            char* eq = strchr(cur, '=');
            if (!eq || eq == cur || !eq[1]) {
                if (err_buf && err_buf_sz > 0) {
                    snprintf(err_buf, err_buf_sz, "Malformed MySQL DSN query parameter");
                }
                return CORM_ERR_TYPE;
            }
            *eq = '\0';
            const char* qkey = cur;
            const char* qval = eq + 1;
            corm_err_t  qerr = CORM_OK;
            if (strcmp(qkey, "ssl-mode") == 0) {
                qerr = mysql_parse_dsn_ssl_mode(qval, &out->ssl_mode, err_buf, err_buf_sz);
            } else if (strcmp(qkey, "ssl-ca") == 0) {
                qerr = mysql_parse_dsn_ssl_path(
                    qkey, qval, out->ssl_ca, sizeof(out->ssl_ca), err_buf, err_buf_sz);
            } else if (strcmp(qkey, "ssl-cert") == 0) {
                qerr = mysql_parse_dsn_ssl_path(
                    qkey, qval, out->ssl_cert, sizeof(out->ssl_cert), err_buf, err_buf_sz);
            } else if (strcmp(qkey, "ssl-key") == 0) {
                qerr = mysql_parse_dsn_ssl_path(
                    qkey, qval, out->ssl_key, sizeof(out->ssl_key), err_buf, err_buf_sz);
            } else {
                if (err_buf && err_buf_sz > 0) {
                    snprintf(err_buf, err_buf_sz, "Unsupported MySQL DSN parameter: %s", qkey);
                }
                return CORM_ERR_TYPE;
            }
            if (qerr != CORM_OK) {
                return qerr;
            }
        }
        cur = amp ? amp + 1 : NULL;
    }
    return CORM_OK;
}

/* ── Public/Internal MySQL DSN & Wire API ── */

corm_err_t
corm_mysql_escape_ident(const char* name, char* out, size_t out_sz)
{
    if (!name || !out) {
        return CORM_ERR_NULL;
    }
    if (!name[0] || out_sz == 0) {
        return CORM_ERR_BOUNDS;
    }
    size_t j = 0;
    for (const char* p = name; *p; p++) {
        size_t need = (*p == '`') ? 2 : 1;
        if (j + need >= out_sz) {
            out[0] = '\0';
            return CORM_ERR_BOUNDS;
        }
        if (*p == '`') {
            out[j++] = '`';
        }
        out[j++] = *p;
    }
    out[j] = '\0';
    return CORM_OK;
}

corm_err_t
corm_mysql_check_param_count(unsigned long expected, int param_count)
{
    if (param_count < 0 || expected != (unsigned long)param_count) {
        return CORM_ERR_BOUNDS;
    }
    return CORM_OK;
}

unsigned int
corm_mysql_timeout_sec(int timeout_ms)
{
    if (timeout_ms <= 0) {
        return 30;
    }
    uint64_t secs = ((uint64_t)timeout_ms + 999ULL) / 1000ULL;
    return secs > UINT_MAX ? UINT_MAX : (unsigned int)secs;
}

corm_field_type_t
corm_mysql_wire_type_to_corm(int field_type, unsigned int charsetnr)
{
    /* Wire protocol type IDs matching MySQL enum_field_types (usable even
     * when libmysqlclient headers are absent in stub builds). */
    switch (field_type) {
    case 1:   /* MYSQL_TYPE_TINY */
    case 2:   /* MYSQL_TYPE_SHORT */
    case 3:   /* MYSQL_TYPE_LONG */
    case 8:   /* MYSQL_TYPE_LONGLONG */
    case 9:   /* MYSQL_TYPE_INT24 */
        return CORM_INT64;
    case 0:   /* MYSQL_TYPE_DECIMAL */
    case 4:   /* MYSQL_TYPE_FLOAT */
    case 5:   /* MYSQL_TYPE_DOUBLE */
    case 246: /* MYSQL_TYPE_NEWDECIMAL */
        return CORM_DOUBLE;
    case 15:  /* MYSQL_TYPE_VARCHAR */
    case 249: /* MYSQL_TYPE_TINY_BLOB */
    case 250: /* MYSQL_TYPE_MEDIUM_BLOB */
    case 251: /* MYSQL_TYPE_LONG_BLOB */
    case 252: /* MYSQL_TYPE_BLOB */
    case 253: /* MYSQL_TYPE_VAR_STRING (VARBINARY when charsetnr == 63) */
    case 254: /* MYSQL_TYPE_STRING (BINARY when charsetnr == 63) */
        /* MySQL/MariaDB send TEXT types and VARCHAR/CHAR/BINARY/VARBINARY using
         * string or BLOB wire types; binary collation always has charsetnr 63. */
        return charsetnr == 63 ? CORM_BLOB : CORM_TEXT;
    case 7:   /* MYSQL_TYPE_TIMESTAMP */
    case 12:  /* MYSQL_TYPE_DATETIME */
    case 17:  /* MYSQL_TYPE_TIMESTAMP2 */
        return CORM_DATETIME;
    case 245: /* MYSQL_TYPE_JSON */
        return CORM_JSON;
    default:
        return CORM_TEXT;
    }
}

corm_err_t
corm_mysql_parse_dsn(const char* dsn, corm_mysql_dsn_t* out, char* err_buf, size_t err_buf_sz)
{
    if (!dsn || !out) {
        return CORM_ERR_NULL;
    }
    corm_secure_zero(out, sizeof(*out));
    snprintf(out->user, sizeof(out->user), "root");
    snprintf(out->host, sizeof(out->host), "127.0.0.1");
    out->port = 3306;
    if (err_buf && err_buf_sz > 0) {
        err_buf[0] = '\0';
    }

    char   buf[1024];
    size_t dsn_len = strlen(dsn);
    if (dsn_len >= sizeof(buf)) {
        if (err_buf && err_buf_sz > 0) {
            snprintf(err_buf, err_buf_sz, "DSN too long (%zu bytes)", dsn_len);
        }
        corm_secure_zero(out, sizeof(*out));
        return CORM_ERR_BOUNDS;
    }

    memcpy(buf, dsn, dsn_len + 1);
    const char* p = buf;
    corm_err_t  rc = mysql_parse_dsn_authority(buf, out, &p, err_buf, err_buf_sz);
    if (rc != CORM_OK) {
        goto cleanup;
    }

    char* query_str = strchr(p, '?');
    if (query_str) {
        *query_str = '\0';
        query_str++;
    }

    char*  slash = strchr(p, '/');
    size_t host_part_len = slash ? (size_t)(slash - p) : strlen(p);
    if (slash) {
        rc =
            corm_uri_percent_decode(slash + 1, strlen(slash + 1), out->dbname, sizeof(out->dbname));
        if (rc != CORM_OK) {
            if (err_buf && err_buf_sz > 0) {
                snprintf(err_buf,
                         err_buf_sz,
                         rc == CORM_ERR_BOUNDS ? "DSN dbname too long"
                                               : "Malformed percent-encoding in DSN dbname");
            }
            goto cleanup;
        }
    }
    if (host_part_len > 0) {
        rc = corm_split_host_port(p, host_part_len, out->host, sizeof(out->host), &out->port);
        if (rc != CORM_OK) {
            if (err_buf && err_buf_sz > 0) {
                snprintf(err_buf,
                         err_buf_sz,
                         rc == CORM_ERR_BOUNDS ? "DSN host/port out of bounds"
                                               : "Malformed DSN host/port");
            }
            goto cleanup;
        }
        char host_dec[sizeof(out->host)];
        rc = corm_uri_percent_decode(out->host, strlen(out->host), host_dec, sizeof(host_dec));
        if (rc != CORM_OK) {
            corm_secure_zero(host_dec, sizeof(host_dec));
            if (err_buf && err_buf_sz > 0) {
                snprintf(err_buf, err_buf_sz, "Malformed percent-encoding in DSN host");
            }
            goto cleanup;
        }
        snprintf(out->host, sizeof(out->host), "%s", host_dec);
        corm_secure_zero(host_dec, sizeof(host_dec));
    }

    if (query_str && query_str[0]) {
        rc = mysql_parse_dsn_query(query_str, out, err_buf, err_buf_sz);
    }

cleanup:
    corm_secure_zero(buf, sizeof(buf));
    if (rc != CORM_OK) {
        corm_secure_zero(out, sizeof(*out));
    }
    return rc;
}

corm_err_t
corm_map_mysql_err(unsigned int myerr)
{
    switch (myerr) {
    case 1062: /* ER_DUP_ENTRY */
    case 1022: /* ER_DUP_KEY */
    case 1586: /* ER_DUP_ENTRY_WITH_KEY_NAME */
        return CORM_ERR_DUP;
    case 1048: /* ER_BAD_NULL_ERROR */
    case 1364: /* ER_NO_DEFAULT_FOR_FIELD */
        return CORM_ERR_NOTNULL;
    case 1451: /* ER_ROW_IS_REFERENCED_2 */
    case 1452: /* ER_NO_REFERENCED_ROW_2 */
    case 1216: /* ER_NO_REFERENCED_ROW */
    case 1217: /* ER_ROW_IS_REFERENCED */
    case 3819: /* ER_CHECK_CONSTRAINT_VIOLATED */
        return CORM_ERR_CONSTRAINT;
    case 1205: /* ER_LOCK_WAIT_TIMEOUT */
    case 1213: /* ER_LOCK_DEADLOCK */
        return CORM_ERR_BUSY;
    case 2006: /* CR_SERVER_GONE_ERROR */
    case 2013: /* CR_SERVER_LOST */
    case 2055: /* CR_SERVER_LOST_EXTENDED */
        return CORM_ERR_RESET;
    case 2002: /* CR_CONNECTION_ERROR */
    case 2003: /* CR_CONN_HOST_ERROR */
    case 2005: /* CR_UNKNOWN_HOST */
        return CORM_ERR_CONN;
    case 1044: /* ER_DBACCESS_DENIED_ERROR */
    case 1045: /* ER_ACCESS_DENIED_ERROR */
        return CORM_ERR_AUTH;
    case 1317: /* ER_QUERY_INTERRUPTED */
    case 3024: /* ER_QUERY_TIMEOUT */
    case 2062: /* CR_NET_READ_INTERRUPTED */
        return CORM_ERR_TIMEOUT;
    default:
        return CORM_ERR_BACKEND;
    }
}
