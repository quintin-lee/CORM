/**
 * @file postgres_dsn.c
 * @brief PostgreSQL URI/DSN conninfo builder, OID-to-type mapping, and SQLSTATE translation.
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "corm/corm_pub.h"
#include "internal/corm_internal.h"

/* ── PostgreSQL DSN & OID Mapping Types ── */

typedef struct {
    bool connect_timeout;
    bool client_encoding;
    bool keepalives;
    bool keepalives_idle;
    bool keepalives_interval;
    bool keepalives_count;
    bool tcp_user_timeout;
} pg_conninfo_flags_t;

/* ── PostgreSQL DSN Helpers ── */

/* Append " key='value'" with libpq keyword/value quoting: backslash and
 * single-quote are backslash-escaped so values cannot break out into
 * adjacent keywords. Returns CORM_OK or CORM_ERR_BOUNDS on overflow. */
static corm_err_t
pg_conninfo_kv(char** pp, char* end, const char* key, const char* val)
{
    char* p = *pp;
    int   n = snprintf(p, (size_t)(end - p), " %s='", key);
    if (n < 0 || (size_t)n >= (size_t)(end - p)) {
        return CORM_ERR_BOUNDS;
    }
    p += n;
    for (const char* s = val; *s; s++) {
        if ((size_t)(end - p) < 3) {
            return CORM_ERR_BOUNDS;
        }
        if (*s == '\'' || *s == '\\') {
            *p++ = '\\';
        }
        *p++ = *s;
    }
    if ((size_t)(end - p) < 2) {
        return CORM_ERR_BOUNDS;
    }
    *p++ = '\'';
    *p = '\0';
    *pp = p;
    return CORM_OK;
}

static bool
pg_is_allowed_query_param(const char* key)
{
    static const char* const k_allowed[] = {
        "sslmode",
        "sslrootcert",
        "sslcert",
        "sslkey",
        "sslcrl",
        "connect_timeout",
        "application_name",
        "keepalives",
        "keepalives_idle",
        "keepalives_interval",
        "keepalives_count",
        "tcp_user_timeout",
        "target_session_attrs",
        "client_encoding",
    };
    for (size_t i = 0; i < sizeof(k_allowed) / sizeof(k_allowed[0]); i++) {
        if (strcmp(key, k_allowed[i]) == 0) {
            return true;
        }
    }
    return false;
}

static corm_err_t
pg_parse_dsn_authority(char*        buf,
                       char*        user,
                       size_t       user_sz,
                       char*        pass,
                       size_t       pass_sz,
                       const char** out_rest,
                       char*        err_buf,
                       size_t       err_buf_sz)
{
    const char* s = buf;
    char*       auth_end = corm_find_authority_end(buf);
    char*       at = corm_find_last_at_before(buf, auth_end);
    if (!at) {
        *out_rest = s;
        return CORM_OK;
    }
    *at = '\0';
    char* colon = strchr(buf, ':');
    if (colon) {
        corm_err_t uerr = corm_uri_percent_decode(buf, (size_t)(colon - buf), user, user_sz);
        corm_err_t perr = (uerr == CORM_OK)
                              ? corm_uri_percent_decode(colon + 1, strlen(colon + 1), pass, pass_sz)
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
        corm_err_t uerr = corm_uri_percent_decode(buf, strlen(buf), user, user_sz);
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

static void
pg_record_query_flag(const char* qkey, pg_conninfo_flags_t* flags)
{
    if (strcmp(qkey, "connect_timeout") == 0) {
        flags->connect_timeout = true;
    } else if (strcmp(qkey, "client_encoding") == 0) {
        flags->client_encoding = true;
    } else if (strcmp(qkey, "keepalives") == 0) {
        flags->keepalives = true;
    } else if (strcmp(qkey, "keepalives_idle") == 0) {
        flags->keepalives_idle = true;
    } else if (strcmp(qkey, "keepalives_interval") == 0) {
        flags->keepalives_interval = true;
    } else if (strcmp(qkey, "keepalives_count") == 0) {
        flags->keepalives_count = true;
    } else if (strcmp(qkey, "tcp_user_timeout") == 0) {
        flags->tcp_user_timeout = true;
    }
}

static corm_err_t
pg_parse_dsn_query(char*                query_str,
                   char**               pp,
                   char*                end,
                   pg_conninfo_flags_t* flags,
                   char*                err_buf,
                   size_t               err_buf_sz)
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
                    snprintf(err_buf, err_buf_sz, "Malformed DSN query parameter");
                }
                return CORM_ERR_TYPE;
            }
            *eq = '\0';
            const char* qkey = cur;
            const char* qval = eq + 1;
            if (!pg_is_allowed_query_param(qkey)) {
                if (err_buf && err_buf_sz > 0) {
                    snprintf(err_buf, err_buf_sz, "Unsupported DSN parameter: %s", qkey);
                }
                return CORM_ERR_TYPE;
            }
            pg_record_query_flag(qkey, flags);

            char       qval_dec[512];
            corm_err_t qerr =
                corm_uri_percent_decode(qval, strlen(qval), qval_dec, sizeof(qval_dec));
            if (qerr != CORM_OK) {
                corm_secure_zero(qval_dec, sizeof(qval_dec));
                if (err_buf && err_buf_sz > 0) {
                    snprintf(err_buf,
                             err_buf_sz,
                             qerr == CORM_ERR_BOUNDS ? "DSN parameter value too long"
                                                     : "Malformed percent-encoding in DSN");
                }
                return qerr;
            }
            corm_err_t kv_err = pg_conninfo_kv(pp, end, qkey, qval_dec);
            corm_secure_zero(qval_dec, sizeof(qval_dec));
            if (kv_err != CORM_OK) {
                if (err_buf && err_buf_sz > 0) {
                    snprintf(err_buf, err_buf_sz, "DSN too long");
                }
                return kv_err;
            }
        }
        cur = amp ? amp + 1 : NULL;
    }
    return CORM_OK;
}

static corm_err_t
pg_append_default_conninfo(char** pp, char* end, const pg_conninfo_flags_t* flags, int timeout_ms)
{
    corm_err_t kv_err = CORM_OK;
    if (!flags->client_encoding) {
        kv_err = pg_conninfo_kv(pp, end, "client_encoding", "UTF8");
    }
    if (kv_err == CORM_OK && !flags->keepalives) {
        kv_err = pg_conninfo_kv(pp, end, "keepalives", "1");
    }
    if (kv_err == CORM_OK && !flags->keepalives_idle) {
        kv_err = pg_conninfo_kv(pp, end, "keepalives_idle", "30");
    }
    if (kv_err == CORM_OK && !flags->keepalives_interval) {
        kv_err = pg_conninfo_kv(pp, end, "keepalives_interval", "10");
    }
    if (kv_err == CORM_OK && !flags->keepalives_count) {
        kv_err = pg_conninfo_kv(pp, end, "keepalives_count", "3");
    }
    if (kv_err == CORM_OK && !flags->connect_timeout) {
        unsigned int ct = corm_mysql_timeout_sec(timeout_ms);
        char         ct_buf[16];
        snprintf(ct_buf, sizeof(ct_buf), "%u", ct);
        kv_err = pg_conninfo_kv(pp, end, "connect_timeout", ct_buf);
    }
    if (kv_err == CORM_OK && !flags->tcp_user_timeout && timeout_ms > 0) {
        char tu_buf[16];
        snprintf(tu_buf, sizeof(tu_buf), "%d", timeout_ms);
        kv_err = pg_conninfo_kv(pp, end, "tcp_user_timeout", tu_buf);
    }
    return kv_err;
}

static corm_err_t
pg_resolve_host_and_dbname(const char* s,
                           char*       host,
                           size_t      host_sz,
                           int*        port,
                           char*       dbname,
                           size_t      dbname_sz,
                           char*       err_buf,
                           size_t      err_buf_sz)
{
    const char* slash = strchr(s, '/');
    size_t      host_part_len = slash ? (size_t)(slash - s) : strlen(s);
    if (slash) {
        corm_err_t rc = corm_uri_percent_decode(slash + 1, strlen(slash + 1), dbname, dbname_sz);
        if (rc != CORM_OK) {
            if (err_buf && err_buf_sz > 0) {
                snprintf(err_buf,
                         err_buf_sz,
                         rc == CORM_ERR_BOUNDS ? "DSN dbname too long"
                                               : "Malformed percent-encoding in DSN dbname");
            }
            return rc;
        }
    }
    if (host_part_len > 0) {
        corm_err_t rc = corm_split_host_port(s, host_part_len, host, host_sz, port);
        if (rc != CORM_OK) {
            if (err_buf && err_buf_sz > 0) {
                snprintf(err_buf,
                         err_buf_sz,
                         rc == CORM_ERR_BOUNDS ? "DSN host/port out of bounds"
                                               : "Malformed DSN host/port");
            }
            return rc;
        }
        char host_dec[256];
        if (host_sz > sizeof(host_dec)) {
            return CORM_ERR_BOUNDS;
        }
        rc = corm_uri_percent_decode(host, strlen(host), host_dec, sizeof(host_dec));
        if (rc != CORM_OK) {
            if (err_buf && err_buf_sz > 0) {
                snprintf(err_buf, err_buf_sz, "Malformed percent-encoding in DSN host");
            }
            return rc;
        }
        snprintf(host, host_sz, "%s", host_dec);
    }
    return CORM_OK;
}

/* ── PostgreSQL Conninfo, OID & SQLSTATE API ── */

corm_err_t
corm_pg_build_conninfo_ex(const char* dsn,
                          int         timeout_ms,
                          char*       conninfo,
                          size_t      conninfo_sz,
                          char*       err_buf,
                          size_t      err_buf_sz)
{
    if (!dsn || !conninfo || conninfo_sz == 0) {
        return CORM_ERR_NULL;
    }
    conninfo[0] = '\0';
    if (err_buf && err_buf_sz > 0) {
        err_buf[0] = '\0';
    }

    char   user[256] = "";
    char   pass[256] = "";
    char   host[256] = "localhost";
    int    port = 5432;
    char   dbname[256] = "";
    char   buf[1024];
    size_t dsn_len = strlen(dsn);
    if (dsn_len >= sizeof(buf)) {
        if (err_buf && err_buf_sz > 0) {
            snprintf(err_buf, err_buf_sz, "DSN too long (%zu bytes)", dsn_len);
        }
        return CORM_ERR_BOUNDS;
    }
    memcpy(buf, dsn, dsn_len + 1);

    char* query_str = strchr(buf, '?');
    if (query_str) {
        *query_str = '\0';
        query_str++;
    }

    const char* s = buf;
    corm_err_t  rc = pg_parse_dsn_authority(
        buf, user, sizeof(user), pass, sizeof(pass), &s, err_buf, err_buf_sz);
    if (rc != CORM_OK) {
        goto cleanup;
    }

    rc = pg_resolve_host_and_dbname(
        s, host, sizeof(host), &port, dbname, sizeof(dbname), err_buf, err_buf_sz);
    if (rc != CORM_OK) {
        goto cleanup;
    }

    char*      p = conninfo;
    char*      end = conninfo + conninfo_sz;
    int        n = snprintf(p, (size_t)(end - p), "port=%d", port);
    corm_err_t kv_err = (n < 0 || (size_t)n >= (size_t)(end - p)) ? CORM_ERR_BOUNDS : CORM_OK;
    pg_conninfo_flags_t flags = {0};

    if (kv_err == CORM_OK) {
        p += n;
        kv_err = pg_conninfo_kv(&p, end, "host", host);
    }
    if (kv_err == CORM_OK && dbname[0]) {
        kv_err = pg_conninfo_kv(&p, end, "dbname", dbname);
    }
    if (kv_err == CORM_OK && user[0]) {
        kv_err = pg_conninfo_kv(&p, end, "user", user);
    }
    if (kv_err == CORM_OK && pass[0]) {
        kv_err = pg_conninfo_kv(&p, end, "password", pass);
    }
    if (kv_err != CORM_OK) {
        if (err_buf && err_buf_sz > 0) {
            snprintf(err_buf, err_buf_sz, "DSN too long");
        }
        rc = kv_err;
        goto cleanup;
    }

    if (query_str && query_str[0]) {
        rc = pg_parse_dsn_query(query_str, &p, end, &flags, err_buf, err_buf_sz);
        if (rc != CORM_OK) {
            goto cleanup;
        }
    }

    kv_err = pg_append_default_conninfo(&p, end, &flags, timeout_ms);
    if (kv_err != CORM_OK) {
        if (err_buf && err_buf_sz > 0) {
            snprintf(err_buf, err_buf_sz, "DSN too long");
        }
        rc = kv_err;
    }

cleanup:
    corm_secure_zero(buf, sizeof(buf));
    corm_secure_zero(pass, sizeof(pass));
    corm_secure_zero(user, sizeof(user));
    if (rc != CORM_OK) {
        corm_secure_zero(conninfo, conninfo_sz);
    }
    return rc;
}

corm_err_t
corm_pg_build_conninfo(
    const char* dsn, char* conninfo, size_t conninfo_sz, char* err_buf, size_t err_buf_sz)
{
    return corm_pg_build_conninfo_ex(dsn, 0, conninfo, conninfo_sz, err_buf, err_buf_sz);
}

corm_field_type_t
corm_pg_oid_to_corm_type(unsigned int pgtype)
{
    switch (pgtype) {
    case 20:
    case 21:
    case 23:
    case 26:   /* int8, int2, int4, oid */
        return CORM_INT64;
    case 700:
    case 701:  /* float4, float8 */
    case 1700: /* numeric / decimal (also returned by SUM(bigint), AVG(int/bigint)) */
        return CORM_DOUBLE;
    case 16:   /* bool */
        return CORM_BOOL;
    case 17:   /* bytea */
        return CORM_BLOB;
    case 1114: /* timestamp */
    case 1184: /* timestamptz */
        return CORM_DATETIME;
    case 114:  /* json */
    case 3802: /* jsonb */
        return CORM_JSON;
    default:
        return CORM_TEXT;
    }
}

corm_err_t
corm_map_pg_sqlstate(const char* sqlstate)
{
    if (!sqlstate || !sqlstate[0]) {
        return CORM_ERR_BACKEND;
    }
    if (strcmp(sqlstate, "23505") == 0) {
        return CORM_ERR_DUP;
    }
    if (strcmp(sqlstate, "23502") == 0) {
        return CORM_ERR_NOTNULL;
    }
    if (strcmp(sqlstate, "23503") == 0 || strcmp(sqlstate, "23514") == 0 ||
        strcmp(sqlstate, "23P01") == 0 || strcmp(sqlstate, "23000") == 0 ||
        strcmp(sqlstate, "23001") == 0) {
        return CORM_ERR_CONSTRAINT;
    }
    if (strcmp(sqlstate, "40P01") == 0 || strcmp(sqlstate, "40001") == 0 ||
        strcmp(sqlstate, "55P03") == 0) {
        return CORM_ERR_BUSY;
    }
    if (strcmp(sqlstate, "57014") == 0) {
        return CORM_ERR_TIMEOUT;
    }
    if (strcmp(sqlstate, "28000") == 0 || strcmp(sqlstate, "28P01") == 0) {
        return CORM_ERR_AUTH;
    }
    if (strcmp(sqlstate, "53200") == 0) {
        return CORM_ERR_NOMEM;
    }
    if (strncmp(sqlstate, "08", 2) == 0) {
        return CORM_ERR_RESET;
    }
    return CORM_ERR_BACKEND;
}
