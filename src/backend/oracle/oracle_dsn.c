/**
 * @file oracle_dsn.c
 * @brief Oracle URI/DSN parser, Easy Connect/TNS descriptor builder, and type mapper.
 */
#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "backend/oracle/oracle_internal.h"
#include "corm/corm.h"
#include "internal/corm_internal.h"

/* ── Oracle DSN Validation & Parsing Helpers ── */

static bool
oracle_is_safe_tns_value(const char* s)
{
    if (!s || !s[0]) {
        return false;
    }
    for (const unsigned char* p = (const unsigned char*)s; *p; p++) {
        if (*p <= 0x1F || *p == 0x7F || *p == '(' || *p == ')' || *p == '=' || *p == '"' ||
            *p == '\'' || *p == '\\') {
            return false;
        }
    }
    return true;
}

static corm_err_t
oracle_set_err(char* err_buf, size_t err_buf_sz, corm_err_t code, const char* msg)
{
    if (err_buf && err_buf_sz > 0 && msg) {
        snprintf(err_buf, err_buf_sz, "%s", msg);
    }
    return code;
}

/* Bounded copy of a decoded DSN value into a fixed-size field; fails with
 * CORM_ERR_BOUNDS and @p too_long_msg instead of truncating. */
static corm_err_t
oracle_copy_field(char*       dst,
                  size_t      dst_sz,
                  const char* src,
                  const char* too_long_msg,
                  char*       err_buf,
                  size_t      err_buf_sz)
{
    size_t n = strlen(src);
    if (n >= dst_sz) {
        return oracle_set_err(err_buf, err_buf_sz, CORM_ERR_BOUNDS, too_long_msg);
    }
    memcpy(dst, src, n + 1);
    return CORM_OK;
}

static corm_err_t
oracle_parse_authority(
    char* buf, corm_oracle_dsn_t* out, const char** out_rest, char* err_buf, size_t err_buf_sz)
{
    char* auth_end = corm_find_authority_end(buf);
    char* at = corm_find_last_at_before(buf, auth_end);
    if (!at) {
        *out_rest = buf;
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
            return oracle_set_err(err_buf,
                                  err_buf_sz,
                                  rc,
                                  rc == CORM_ERR_BOUNDS
                                      ? "Oracle DSN user/password too long"
                                      : "Malformed percent-encoding in Oracle DSN credentials");
        }
    } else {
        corm_err_t uerr = corm_uri_percent_decode(buf, strlen(buf), out->user, sizeof(out->user));
        if (uerr != CORM_OK) {
            return oracle_set_err(err_buf,
                                  err_buf_sz,
                                  uerr,
                                  uerr == CORM_ERR_BOUNDS
                                      ? "Oracle DSN user too long"
                                      : "Malformed percent-encoding in Oracle DSN user");
        }
    }
    *out_rest = at + 1;
    return CORM_OK;
}

static corm_err_t
oracle_parse_host_port(const char*        host_port,
                       corm_oracle_dsn_t* out,
                       char*              err_buf,
                       size_t             err_buf_sz)
{
    if (!host_port || !host_port[0]) {
        return oracle_set_err(err_buf, err_buf_sz, CORM_ERR_TYPE, "Oracle DSN missing host");
    }
    const char* port_str = NULL;
    if (host_port[0] == '[') {
        const char* rb = strchr(host_port + 1, ']');
        if (!rb || rb == host_port + 1) {
            return oracle_set_err(
                err_buf, err_buf_sz, CORM_ERR_TYPE, "Malformed IPv6 host in Oracle DSN");
        }
        size_t hlen = (size_t)(rb - (host_port + 1));
        if (hlen >= sizeof(out->host)) {
            return oracle_set_err(err_buf, err_buf_sz, CORM_ERR_BOUNDS, "Oracle DSN host too long");
        }
        memcpy(out->host, host_port + 1, hlen);
        out->host[hlen] = '\0';
        if (rb[1] == ':') {
            port_str = rb + 2;
        } else if (rb[1] != '\0') {
            return oracle_set_err(
                err_buf, err_buf_sz, CORM_ERR_TYPE, "Malformed host/port in Oracle DSN");
        }
    } else {
        const char* colon = strrchr(host_port, ':');
        size_t      hlen = colon ? (size_t)(colon - host_port) : strlen(host_port);
        if (hlen == 0) {
            return oracle_set_err(err_buf, err_buf_sz, CORM_ERR_TYPE, "Oracle DSN missing host");
        }
        if (hlen >= sizeof(out->host)) {
            return oracle_set_err(err_buf, err_buf_sz, CORM_ERR_BOUNDS, "Oracle DSN host too long");
        }
        memcpy(out->host, host_port, hlen);
        out->host[hlen] = '\0';
        if (colon) {
            port_str = colon + 1;
        }
    }

    if (port_str) {
        if (!port_str[0]) {
            return oracle_set_err(err_buf, err_buf_sz, CORM_ERR_TYPE, "Empty port in Oracle DSN");
        }
        char* end = NULL;
        long  p = strtol(port_str, &end, 10);
        if (!end || *end != '\0' || p < 1 || p > 65535) {
            return oracle_set_err(err_buf, err_buf_sz, CORM_ERR_TYPE, "Invalid port in Oracle DSN");
        }
        out->port = (int)p;
    }
    return CORM_OK;
}

static corm_err_t
oracle_parse_query_kv(
    const char* key, const char* val, corm_oracle_dsn_t* out, char* err_buf, size_t err_buf_sz)
{
    char       dec[512];
    corm_err_t derr = corm_uri_percent_decode(val, strlen(val), dec, sizeof(dec));
    if (derr != CORM_OK) {
        return oracle_set_err(err_buf, err_buf_sz, derr, "Malformed Oracle DSN query parameter");
    }
    if (strcmp(key, "sid") == 0) {
        return oracle_copy_field(
            out->sid, sizeof(out->sid), dec, "Oracle DSN sid too long", err_buf, err_buf_sz);
    } else if (strcmp(key, "service_name") == 0) {
        return oracle_copy_field(out->service_name,
                                 sizeof(out->service_name),
                                 dec,
                                 "Oracle DSN service_name too long",
                                 err_buf,
                                 err_buf_sz);
    } else if (strcmp(key, "protocol") == 0) {
        if (corm_ascii_strcasecmp(dec, "tcp") == 0) {
            snprintf(out->protocol, sizeof(out->protocol), "%s", "tcp");
        } else if (corm_ascii_strcasecmp(dec, "tcps") == 0) {
            snprintf(out->protocol, sizeof(out->protocol), "%s", "tcps");
        } else {
            return oracle_set_err(
                err_buf, err_buf_sz, CORM_ERR_TYPE, "Unsupported Oracle protocol (use tcp/tcps)");
        }
    } else if (strcmp(key, "wallet_dir") == 0) {
        return oracle_copy_field(out->wallet_dir,
                                 sizeof(out->wallet_dir),
                                 dec,
                                 "Oracle DSN wallet_dir too long",
                                 err_buf,
                                 err_buf_sz);
    } else if (strcmp(key, "edition") == 0) {
        return oracle_copy_field(out->edition,
                                 sizeof(out->edition),
                                 dec,
                                 "Oracle DSN edition too long",
                                 err_buf,
                                 err_buf_sz);
    } else if (strcmp(key, "encoding") == 0) {
        return oracle_copy_field(out->encoding,
                                 sizeof(out->encoding),
                                 dec,
                                 "Oracle DSN encoding too long",
                                 err_buf,
                                 err_buf_sz);
    } else if (strcmp(key, "ssl_server_dn_match") == 0) {
        if (corm_ascii_strcasecmp(dec, "true") == 0 || strcmp(dec, "1") == 0 ||
            corm_ascii_strcasecmp(dec, "yes") == 0) {
            out->ssl_server_dn_match = true;
        } else if (corm_ascii_strcasecmp(dec, "false") == 0 || strcmp(dec, "0") == 0 ||
                   corm_ascii_strcasecmp(dec, "no") == 0) {
            out->ssl_server_dn_match = false;
        } else {
            return oracle_set_err(
                err_buf, err_buf_sz, CORM_ERR_TYPE, "Invalid ssl_server_dn_match value");
        }
    } else if (strcmp(key, "connect_timeout") == 0) {
        char* end = NULL;
        long  sec = strtol(dec, &end, 10);
        if (!end || *end != '\0' || sec < 1 || sec > 3600) {
            return oracle_set_err(
                err_buf, err_buf_sz, CORM_ERR_TYPE, "Invalid Oracle connect_timeout");
        }
        out->connect_timeout_sec = (int)sec;
    } else if (strcmp(key, "stmt_cache_size") == 0) {
        char*         end = NULL;
        unsigned long sz = strtoul(dec, &end, 10);
        if (!end || *end != '\0' || sz > 10000UL) {
            return oracle_set_err(
                err_buf, err_buf_sz, CORM_ERR_TYPE, "Invalid Oracle stmt_cache_size");
        }
        out->stmt_cache_size = (uint32_t)sz;
    } else {
        if (err_buf && err_buf_sz > 0) {
            snprintf(err_buf, err_buf_sz, "Unsupported Oracle DSN parameter: %s", key);
        }
        return CORM_ERR_TYPE;
    }
    return CORM_OK;
}

static corm_err_t
oracle_parse_query(char* query_str, corm_oracle_dsn_t* out, char* err_buf, size_t err_buf_sz)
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
                return oracle_set_err(
                    err_buf, err_buf_sz, CORM_ERR_TYPE, "Malformed Oracle DSN query parameter");
            }
            *eq = '\0';
            corm_err_t err = oracle_parse_query_kv(cur, eq + 1, out, err_buf, err_buf_sz);
            if (err != CORM_OK) {
                return err;
            }
        }
        cur = amp ? amp + 1 : NULL;
    }
    return CORM_OK;
}

/* ── Public/Internal Oracle DSN, Connect String & Type API ── */

corm_err_t
corm_oracle_parse_dsn(const char* dsn, corm_oracle_dsn_t* out, char* err_buf, size_t err_buf_sz)
{
    if (!dsn || !out) {
        return CORM_ERR_NULL;
    }
    if (err_buf && err_buf_sz > 0) {
        err_buf[0] = '\0';
    }
    memset(out, 0, sizeof(*out));
    out->port = 1521;
    snprintf(out->protocol, sizeof(out->protocol), "%s", "tcp");
    snprintf(out->encoding, sizeof(out->encoding), "%s", "UTF-8");
    out->ssl_server_dn_match = true;
    out->stmt_cache_size = 20;

    if (strncmp(dsn, "oracle://", 9) == 0) {
        dsn += 9;
    } else if (strncmp(dsn, "oci://", 6) == 0) {
        dsn += 6;
    }

    size_t dsn_len = strlen(dsn);
    if (dsn_len == 0) {
        return oracle_set_err(err_buf, err_buf_sz, CORM_ERR_TYPE, "Empty Oracle DSN");
    }
    char* buf = (char*)corm_malloc(dsn_len + 1);
    if (!buf) {
        return CORM_ERR_NOMEM;
    }
    memcpy(buf, dsn, dsn_len + 1);

    corm_err_t  err = CORM_OK;
    const char* rest = NULL;
    err = oracle_parse_authority(buf, out, &rest, err_buf, err_buf_sz);
    if (err != CORM_OK) {
        goto cleanup;
    }

    char* work = (char*)rest;
    char* qmark = strchr(work, '?');
    if (qmark) {
        *qmark = '\0';
        err = oracle_parse_query(qmark + 1, out, err_buf, err_buf_sz);
        if (err != CORM_OK) {
            goto cleanup;
        }
    }

    char* slash = strchr(work, '/');
    if (slash) {
        *slash = '\0';
        const char* svc = slash + 1;
        if (svc[0] && !out->service_name[0]) {
            err = corm_uri_percent_decode(
                svc, strlen(svc), out->service_name, sizeof(out->service_name));
            if (err != CORM_OK) {
                oracle_set_err(err_buf,
                               err_buf_sz,
                               err,
                               err == CORM_ERR_BOUNDS
                                   ? "Oracle DSN service name too long"
                                   : "Malformed percent-encoding in Oracle service name");
                goto cleanup;
            }
        }
    }

    err = oracle_parse_host_port(work, out, err_buf, err_buf_sz);
    if (err != CORM_OK) {
        goto cleanup;
    }
    if (!out->service_name[0] && !out->sid[0]) {
        err = oracle_set_err(
            err_buf, err_buf_sz, CORM_ERR_TYPE, "Oracle DSN requires service name or sid");
        goto cleanup;
    }
    if (!oracle_is_safe_tns_value(out->host) ||
        (out->service_name[0] && !oracle_is_safe_tns_value(out->service_name)) ||
        (out->sid[0] && !oracle_is_safe_tns_value(out->sid)) ||
        (out->wallet_dir[0] && !oracle_is_safe_tns_value(out->wallet_dir))) {
        err = oracle_set_err(
            err_buf, err_buf_sz, CORM_ERR_TYPE, "Unsafe characters in Oracle DSN target");
        goto cleanup;
    }

cleanup:
    corm_secure_zero(buf, dsn_len);
    corm_free(buf);
    if (err != CORM_OK) {
        corm_secure_zero(out, sizeof(*out));
    }
    return err;
}

corm_err_t
corm_oracle_build_connect_str(const corm_oracle_dsn_t* dsn, char* out, size_t out_sz)
{
    if (!dsn || !out) {
        return CORM_ERR_NULL;
    }
    if (out_sz == 0) {
        return CORM_ERR_BOUNDS;
    }
    if (!oracle_is_safe_tns_value(dsn->host) || dsn->port < 1 || dsn->port > 65535) {
        out[0] = '\0';
        return CORM_ERR_TYPE;
    }
    bool need_tns = (corm_ascii_strcasecmp(dsn->protocol, "tcps") == 0) || dsn->sid[0] != '\0' ||
                    dsn->connect_timeout_sec > 0 || dsn->wallet_dir[0] != '\0';

    int n = 0;
    if (!need_tns) {
        if (!oracle_is_safe_tns_value(dsn->service_name)) {
            out[0] = '\0';
            return CORM_ERR_TYPE;
        }
        bool is_ipv6 = (strchr(dsn->host, ':') != NULL);
        if (is_ipv6) {
            n = snprintf(out, out_sz, "[%s]:%d/%s", dsn->host, dsn->port, dsn->service_name);
        } else {
            n = snprintf(out, out_sz, "%s:%d/%s", dsn->host, dsn->port, dsn->service_name);
        }
    } else {
        const char* proto = (corm_ascii_strcasecmp(dsn->protocol, "tcps") == 0) ? "TCPS" : "TCP";
        const char* cd_key = dsn->sid[0] ? "SID" : "SERVICE_NAME";
        const char* cd_val = dsn->sid[0] ? dsn->sid : dsn->service_name;
        if (!oracle_is_safe_tns_value(cd_val)) {
            out[0] = '\0';
            return CORM_ERR_TYPE;
        }
        char timeout_part[48] = {0};
        if (dsn->connect_timeout_sec > 0) {
            snprintf(timeout_part,
                     sizeof(timeout_part),
                     "(CONNECT_TIMEOUT=%d)",
                     dsn->connect_timeout_sec);
        }
        char sec_part[640] = {0};
        if (strcmp(proto, "TCPS") == 0) {
            if (dsn->wallet_dir[0]) {
                if (!oracle_is_safe_tns_value(dsn->wallet_dir)) {
                    out[0] = '\0';
                    return CORM_ERR_TYPE;
                }
                snprintf(sec_part,
                         sizeof(sec_part),
                         "(SECURITY=(SSL_SERVER_DN_MATCH=%s)(MY_WALLET_DIRECTORY=%s))",
                         dsn->ssl_server_dn_match ? "TRUE" : "FALSE",
                         dsn->wallet_dir);
            } else {
                snprintf(sec_part,
                         sizeof(sec_part),
                         "(SECURITY=(SSL_SERVER_DN_MATCH=%s))",
                         dsn->ssl_server_dn_match ? "TRUE" : "FALSE");
            }
        }
        n = snprintf(out,
                     out_sz,
                     "(DESCRIPTION=%s(ADDRESS=(PROTOCOL=%s)(HOST=%s)(PORT=%d))"
                     "(CONNECT_DATA=(%s=%s))%s)",
                     timeout_part,
                     proto,
                     dsn->host,
                     dsn->port,
                     cd_key,
                     cd_val,
                     sec_part);
    }

    if (n < 0 || (size_t)n >= out_sz) {
        out[0] = '\0';
        return CORM_ERR_BOUNDS;
    }
    return CORM_OK;
}

corm_field_type_t
corm_oracle_type_to_corm(uint32_t oracle_type_num, int scale)
{
    switch (oracle_type_num) {
    case CORM_ORA_TYPE_NATIVE_INT:
    case CORM_ORA_TYPE_NATIVE_UINT:
        return CORM_INT64;
    case CORM_ORA_TYPE_NUMBER:
        /* Unconstrained NUMBER reports scale == -127 in ODPI-C; treat non-zero scale as DOUBLE. */
        return (scale == 0) ? CORM_INT64 : CORM_DOUBLE;
    case CORM_ORA_TYPE_NATIVE_FLOAT:
        return CORM_FLOAT;
    case CORM_ORA_TYPE_NATIVE_DOUBLE:
        return CORM_DOUBLE;
    case CORM_ORA_TYPE_BOOLEAN:
        return CORM_BOOL;
    case CORM_ORA_TYPE_RAW:
    case CORM_ORA_TYPE_BLOB:
        return CORM_BLOB;
    case CORM_ORA_TYPE_DATE:
    case CORM_ORA_TYPE_TIMESTAMP:
    case CORM_ORA_TYPE_TIMESTAMP_TZ:
    case CORM_ORA_TYPE_TIMESTAMP_LTZ:
        return CORM_DATETIME;
    case CORM_ORA_TYPE_JSON:
        return CORM_JSON;
    case CORM_ORA_TYPE_CLOB:
    case CORM_ORA_TYPE_NCLOB:
        return CORM_TEXT;
    case CORM_ORA_TYPE_VARCHAR:
    case CORM_ORA_TYPE_NVARCHAR:
    case CORM_ORA_TYPE_CHAR:
    case CORM_ORA_TYPE_NCHAR:
    default:
        return CORM_STRING;
    }
}

corm_err_t
corm_map_oracle_error(int ora_code)
{
    switch (ora_code) {
    case 1:
        return CORM_ERR_DUP;
    case 1400:
        return CORM_ERR_NOTNULL;
    case 2290:
    case 2291:
    case 2292:
        return CORM_ERR_CONSTRAINT;
    case 54:
    case 60:
        return CORM_ERR_BUSY;
    case 1013:
        return CORM_ERR_TIMEOUT;
    case 1005:
    case 1017:
    case 28000:
        return CORM_ERR_AUTH;
    case 3113:
    case 3114:
    case 3135:
        return CORM_ERR_RESET;
    case 12154:
    case 12170:
    case 12514:
    case 12541:
        return CORM_ERR_CONN;
    case 942:
    case 1418:
        return CORM_ERR_NOTFOUND;
    default:
        return CORM_ERR_BACKEND;
    }
}

int64_t
corm_oracle_timestamp_to_epoch(int16_t year,
                               uint8_t month,
                               uint8_t day,
                               uint8_t hour,
                               uint8_t minute,
                               uint8_t second,
                               int8_t  tz_hour,
                               int8_t  tz_min)
{
    int64_t y = (int64_t)year - (month <= 2 ? 1 : 0);
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    int64_t yoe = y - era * 400;
    int64_t m = (int64_t)month;
    int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + (int64_t)day - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    int64_t days = era * 146097 + doe - 719468;
    int64_t epoch = days * 86400 + (int64_t)hour * 3600 + (int64_t)minute * 60 + (int64_t)second;
    epoch -= (int64_t)tz_hour * 3600 + (int64_t)tz_min * 60;
    return epoch;
}

static bool
oracle_is_sql_ws(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static const char*
oracle_skip_non_code(const char* p)
{
    if (*p == '\'' || *p == '"') {
        char q = *p++;
        while (*p) {
            if (*p == q) {
                if (p[1] == q) {
                    p += 2;
                    continue;
                }
                return p + 1;
            }
            p++;
        }
        return p;
    }
    if (p[0] == '-' && p[1] == '-') {
        p += 2;
        while (*p && *p != '\n') {
            p++;
        }
        return *p ? p + 1 : p;
    }
    if (p[0] == '/' && p[1] == '*') {
        p += 2;
        while (*p && !(p[0] == '*' && p[1] == '/')) {
            p++;
        }
        return (*p && p[1]) ? p + 2 : p;
    }
    return NULL;
}

bool
corm_oracle_has_returning_into(const char* sql)
{
    if (!sql) {
        return false;
    }
    const char* ret = NULL;
    const char* p = sql;
    while (*p) {
        const char* skipped = oracle_skip_non_code(p);
        if (skipped) {
            p = skipped;
            continue;
        }
        if ((p == sql || oracle_is_sql_ws(p[-1])) &&
            corm_ascii_strncasecmp(p, "RETURNING", 9) == 0 && oracle_is_sql_ws(p[9])) {
            ret = p + 10;
        }
        p++;
    }
    if (!ret) {
        return false;
    }
    const char* into = NULL;
    p = ret;
    while (*p) {
        const char* skipped = oracle_skip_non_code(p);
        if (skipped) {
            p = skipped;
            continue;
        }
        if (oracle_is_sql_ws(p[-1]) && corm_ascii_strncasecmp(p, "INTO", 4) == 0 &&
            oracle_is_sql_ws(p[4])) {
            into = p + 5;
            break;
        }
        p++;
    }
    if (!into) {
        return false;
    }
    while (oracle_is_sql_ws(*into)) {
        into++;
    }
    if (*into != ':') {
        return false;
    }
    into++;
    if (!isdigit((unsigned char)*into)) {
        return false;
    }
    while (isdigit((unsigned char)*into)) {
        into++;
    }
    while (oracle_is_sql_ws(*into)) {
        into++;
    }
    return *into == '\0';
}
