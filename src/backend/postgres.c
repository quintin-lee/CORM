#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef CORM_HAVE_POSTGRES
#include <libpq-fe.h>
#include <pthread.h>
#include <stdatomic.h>
#endif

#include "corm/corm_pub.h"

#include "../internal/corm_internal.h"

/* ── PostgreSQL backend ── */

#ifdef CORM_HAVE_POSTGRES

typedef struct {
    PGconn*         conn;
    char**          pending_dealloc;
    int             pending_count;
    int             pending_cap;
    pthread_mutex_t cancel_lock;
    PGcancel*       cancel;
} pg_conn_t;

typedef struct {
    pg_conn_t* pconn;
    char*      name;
} pg_cached_stmt_t;

typedef struct {
    const char** values;
    int*         lengths;
    int*         formats;
    char**       tmp_strs;
    int          count;
} pg_prepared_params_t;

static _Atomic uint64_t g_pg_stmt_seq = 0;

#endif /* CORM_HAVE_POSTGRES */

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

    char user[256] = "";
    char pass[256] = "";
    char host[256] = "localhost";
    int  port = 5432;
    char dbname[256] = "";

    char   buf[1024];
    size_t dsn_len = strlen(dsn);
    if (dsn_len >= sizeof(buf)) {
        if (err_buf && err_buf_sz > 0) {
            snprintf(err_buf, err_buf_sz, "DSN too long (%zu bytes)", dsn_len);
        }
        return CORM_ERR_BOUNDS;
    }
    corm_err_t rc = CORM_OK;
    memcpy(buf, dsn, dsn_len + 1);

    /* Strip optional ?query before parsing /dbname so ?sslmode=... is not folded into dbname. */
    char* query_str = strchr(buf, '?');
    if (query_str) {
        *query_str = '\0';
        query_str++;
    }

    const char* s = buf;
    char*       auth_end = corm_find_authority_end(buf);
    char*       at = corm_find_last_at_before(buf, auth_end);
    if (at) {
        *at = '\0';
        char* colon = strchr(buf, ':');
        if (colon) {
            corm_err_t uerr =
                corm_uri_percent_decode(buf, (size_t)(colon - buf), user, sizeof(user));
            corm_err_t perr =
                (uerr == CORM_OK)
                    ? corm_uri_percent_decode(colon + 1, strlen(colon + 1), pass, sizeof(pass))
                    : CORM_OK;
            if (uerr != CORM_OK || perr != CORM_OK) {
                rc = (uerr != CORM_OK) ? uerr : perr;
                if (err_buf && err_buf_sz > 0) {
                    snprintf(err_buf,
                             err_buf_sz,
                             rc == CORM_ERR_BOUNDS
                                 ? "DSN user/password too long"
                                 : "Malformed percent-encoding in DSN user/password");
                }
                goto cleanup;
            }
        } else {
            corm_err_t uerr = corm_uri_percent_decode(buf, strlen(buf), user, sizeof(user));
            if (uerr != CORM_OK) {
                rc = uerr;
                if (err_buf && err_buf_sz > 0) {
                    snprintf(err_buf,
                             err_buf_sz,
                             rc == CORM_ERR_BOUNDS ? "DSN user too long"
                                                   : "Malformed percent-encoding in DSN user");
                }
                goto cleanup;
            }
        }
        s = at + 1;
    }

    char*  slash = strchr(s, '/');
    size_t host_part_len = slash ? (size_t)(slash - s) : strlen(s);
    if (slash) {
        corm_err_t derr =
            corm_uri_percent_decode(slash + 1, strlen(slash + 1), dbname, sizeof(dbname));
        if (derr != CORM_OK) {
            rc = derr;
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
        rc = corm_split_host_port(s, host_part_len, host, sizeof(host), &port);
        if (rc != CORM_OK) {
            if (err_buf && err_buf_sz > 0) {
                snprintf(err_buf,
                         err_buf_sz,
                         rc == CORM_ERR_BOUNDS ? "DSN host/port out of bounds"
                                               : "Malformed DSN host/port");
            }
            goto cleanup;
        }
        char       host_dec[sizeof(host)];
        corm_err_t herr = corm_uri_percent_decode(host, strlen(host), host_dec, sizeof(host_dec));
        if (herr != CORM_OK) {
            rc = herr;
            if (err_buf && err_buf_sz > 0) {
                snprintf(err_buf, err_buf_sz, "Malformed percent-encoding in DSN host");
            }
            goto cleanup;
        }
        snprintf(host, sizeof(host), "%s", host_dec);
    }

    char*      p = conninfo;
    char*      end = conninfo + conninfo_sz;
    corm_err_t kv_err = CORM_OK;
    {
        int n = snprintf(p, (size_t)(end - p), "port=%d", port);
        if (n < 0 || (size_t)n >= (size_t)(end - p)) {
            kv_err = CORM_ERR_BOUNDS;
        } else {
            p += n;
        }
    }
    if (kv_err == CORM_OK) {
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

    bool has_connect_timeout = false;
    bool has_client_encoding = false;
    bool has_keepalives = false;
    bool has_keepalives_idle = false;
    bool has_keepalives_interval = false;
    bool has_keepalives_count = false;
    bool has_tcp_user_timeout = false;

    if (query_str && query_str[0]) {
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
                    rc = CORM_ERR_TYPE;
                    goto cleanup;
                }
                *eq = '\0';
                const char* qkey = cur;
                const char* qval = eq + 1;
                if (!pg_is_allowed_query_param(qkey)) {
                    if (err_buf && err_buf_sz > 0) {
                        snprintf(err_buf, err_buf_sz, "Unsupported DSN parameter: %s", qkey);
                    }
                    rc = CORM_ERR_TYPE;
                    goto cleanup;
                }
                if (strcmp(qkey, "connect_timeout") == 0) {
                    has_connect_timeout = true;
                } else if (strcmp(qkey, "client_encoding") == 0) {
                    has_client_encoding = true;
                } else if (strcmp(qkey, "keepalives") == 0) {
                    has_keepalives = true;
                } else if (strcmp(qkey, "keepalives_idle") == 0) {
                    has_keepalives_idle = true;
                } else if (strcmp(qkey, "keepalives_interval") == 0) {
                    has_keepalives_interval = true;
                } else if (strcmp(qkey, "keepalives_count") == 0) {
                    has_keepalives_count = true;
                } else if (strcmp(qkey, "tcp_user_timeout") == 0) {
                    has_tcp_user_timeout = true;
                }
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
                    rc = qerr;
                    goto cleanup;
                }
                kv_err = pg_conninfo_kv(&p, end, qkey, qval_dec);
                corm_secure_zero(qval_dec, sizeof(qval_dec));
                if (kv_err != CORM_OK) {
                    if (err_buf && err_buf_sz > 0) {
                        snprintf(err_buf, err_buf_sz, "DSN too long");
                    }
                    rc = kv_err;
                    goto cleanup;
                }
            }
            cur = amp ? amp + 1 : NULL;
        }
    }

    if (kv_err == CORM_OK && !has_client_encoding) {
        kv_err = pg_conninfo_kv(&p, end, "client_encoding", "UTF8");
    }
    if (kv_err == CORM_OK && !has_keepalives) {
        kv_err = pg_conninfo_kv(&p, end, "keepalives", "1");
    }
    if (kv_err == CORM_OK && !has_keepalives_idle) {
        kv_err = pg_conninfo_kv(&p, end, "keepalives_idle", "30");
    }
    if (kv_err == CORM_OK && !has_keepalives_interval) {
        kv_err = pg_conninfo_kv(&p, end, "keepalives_interval", "10");
    }
    if (kv_err == CORM_OK && !has_keepalives_count) {
        kv_err = pg_conninfo_kv(&p, end, "keepalives_count", "3");
    }
    if (kv_err == CORM_OK && !has_connect_timeout) {
        unsigned int ct = corm_mysql_timeout_sec(timeout_ms);
        char         ct_buf[16];
        snprintf(ct_buf, sizeof(ct_buf), "%u", ct);
        kv_err = pg_conninfo_kv(&p, end, "connect_timeout", ct_buf);
    }
    if (kv_err == CORM_OK && !has_tcp_user_timeout && timeout_ms > 0) {
        char tu_buf[16];
        snprintf(tu_buf, sizeof(tu_buf), "%d", timeout_ms);
        kv_err = pg_conninfo_kv(&p, end, "tcp_user_timeout", tu_buf);
    }
    if (kv_err != CORM_OK) {
        if (err_buf && err_buf_sz > 0) {
            snprintf(err_buf, err_buf_sz, "DSN too long");
        }
        rc = kv_err;
        goto cleanup;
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

#ifdef CORM_HAVE_POSTGRES

static void
pg_queue_pending_dealloc(pg_conn_t* pconn, const char* name)
{
    if (!pconn || !name || pconn->pending_count >= 1024) {
        return;
    }
    if (pconn->pending_count >= pconn->pending_cap) {
        int    ncap = pconn->pending_cap > 0 ? pconn->pending_cap * 2 : 16;
        char** tmp = (char**)corm_realloc(pconn->pending_dealloc, (size_t)ncap * sizeof(char*));
        if (!tmp) {
            return;
        }
        pconn->pending_dealloc = tmp;
        pconn->pending_cap = ncap;
    }
    char* copy = corm_strdup(name);
    if (!copy) {
        return;
    }
    pconn->pending_dealloc[pconn->pending_count++] = copy;
}

static void
pg_flush_pending_dealloc(pg_conn_t* pconn)
{
    if (!pconn || !pconn->conn || pconn->pending_count == 0) {
        return;
    }
    if (PQstatus(pconn->conn) != CONNECTION_OK ||
        PQtransactionStatus(pconn->conn) == PQTRANS_INERROR) {
        return;
    }
    for (int i = 0; i < pconn->pending_count; i++) {
        char dealloc[96];
        snprintf(dealloc, sizeof(dealloc), "DEALLOCATE %s", pconn->pending_dealloc[i]);
        PGresult* dr = PQexec(pconn->conn, dealloc);
        if (dr) {
            PQclear(dr);
        }
        corm_free(pconn->pending_dealloc[i]);
    }
    pconn->pending_count = 0;
}

static void
pg_free_pending_dealloc(pg_conn_t* pconn)
{
    if (!pconn) {
        return;
    }
    for (int i = 0; i < pconn->pending_count; i++) {
        corm_free(pconn->pending_dealloc[i]);
    }
    corm_free(pconn->pending_dealloc);
    pconn->pending_dealloc = NULL;
    pconn->pending_count = 0;
    pconn->pending_cap = 0;
}

static void
pg_deallocate_stmt_name(pg_conn_t* pconn, const char* name)
{
    if (!pconn || !pconn->conn || !name || PQstatus(pconn->conn) != CONNECTION_OK) {
        return;
    }
    if (PQtransactionStatus(pconn->conn) == PQTRANS_INERROR) {
        pg_queue_pending_dealloc(pconn, name);
        return;
    }
    char dealloc[96];
    snprintf(dealloc, sizeof(dealloc), "DEALLOCATE %s", name);
    PGresult* dr = PQexec(pconn->conn, dealloc);
    if (dr) {
        PQclear(dr);
    }
}

static void
pg_destroy_cached_stmt(void* p)
{
    pg_cached_stmt_t* entry = (pg_cached_stmt_t*)p;
    if (!entry) {
        return;
    }
    pg_deallocate_stmt_name(entry->pconn, entry->name);
    corm_free(entry->name);
    corm_free(entry);
}

static void
pg_handle_exec_failure(corm_t* db, pg_conn_t* pconn, PGresult* pgres, const char* sql)
{
    const char* sqlstate = pgres ? PQresultErrorField(pgres, PG_DIAG_SQLSTATE) : NULL;
    if (PQstatus(pconn->conn) != CONNECTION_OK || (sqlstate && strncmp(sqlstate, "08", 2) == 0)) {
        corm_stmt_cache_clear(db->stmt_cache);
        return;
    }
    if (sql) {
        void* evicted = corm_stmt_cache_remove(db->stmt_cache, sql);
        if (evicted) {
            pg_cached_stmt_t* entry = (pg_cached_stmt_t*)evicted;
            if (sqlstate && strcmp(sqlstate, "26000") == 0) {
                /* Server reports prepared statement does not exist; skip DEALLOCATE */
                corm_free(entry->name);
                corm_free(entry);
            } else {
                pg_destroy_cached_stmt(entry);
            }
        }
    }
}

static corm_err_t
pg_get_or_prepare_stmt(
    corm_t* db, pg_conn_t* pconn, const char* sql, int param_count, const char** out_name)
{
    pg_flush_pending_dealloc(pconn);
    pg_cached_stmt_t* cached = (pg_cached_stmt_t*)corm_stmt_cache_get(db->stmt_cache, sql);
    if (cached) {
        *out_name = cached->name;
        return CORM_OK;
    }

    PGconn*  handle = pconn->conn;
    uint64_t seq = atomic_fetch_add_explicit(&g_pg_stmt_seq, 1, memory_order_relaxed) + 1;
    char     stmt_name[64];
    snprintf(stmt_name, sizeof(stmt_name), "corm_s_%" PRIu64, seq);

    PGresult* pp = PQprepare(handle, stmt_name, sql, param_count, NULL);
    if (!pp || PQresultStatus(pp) != PGRES_COMMAND_OK) {
        const char* sqlstate = pp ? PQresultErrorField(pp, PG_DIAG_SQLSTATE) : NULL;
        corm_err_t  mapped =
            (PQstatus(handle) != CONNECTION_OK) ? CORM_ERR_RESET : corm_map_pg_sqlstate(sqlstate);
        corm_set_err_msg(db, "%s", PQerrorMessage(handle));
        corm_set_err_sql(db, sql);
        if (pp) {
            PQclear(pp);
        }
        return mapped;
    }
    PQclear(pp);

    pg_cached_stmt_t* entry = (pg_cached_stmt_t*)corm_malloc(sizeof(pg_cached_stmt_t));
    if (!entry) {
        pg_deallocate_stmt_name(pconn, stmt_name);
        return CORM_ERR_NOMEM;
    }
    entry->pconn = pconn;
    entry->name = corm_strdup(stmt_name);
    if (!entry->name) {
        corm_free(entry);
        pg_deallocate_stmt_name(pconn, stmt_name);
        return CORM_ERR_NOMEM;
    }

    corm_err_t cerr = corm_stmt_cache_put(db->stmt_cache, sql, entry);
    if (cerr != CORM_OK) {
        pg_destroy_cached_stmt(entry);
        return cerr;
    }

    *out_name = entry->name;
    return CORM_OK;
}

static corm_err_t
pg_open(corm_t* db, const char* dsn)
{
    if (!db || !dsn) {
        return CORM_ERR_NULL;
    }
    char       conninfo[4096] = "";
    char       err_buf[256] = "";
    corm_err_t kv_err = corm_pg_build_conninfo_ex(
        dsn, db->config.timeout_ms, conninfo, sizeof(conninfo), err_buf, sizeof(err_buf));
    if (kv_err != CORM_OK) {
        corm_secure_zero(conninfo, sizeof(conninfo));
        corm_set_err_msg(db, "%s", err_buf[0] ? err_buf : "Invalid PostgreSQL DSN");
        return kv_err;
    }

    PGconn* handle = PQconnectdb(conninfo);
    corm_secure_zero(conninfo, sizeof(conninfo));
    if (PQstatus(handle) != CONNECTION_OK) {
        corm_set_err_msg(db, "%s", PQerrorMessage(handle));
        PQfinish(handle);
        return CORM_ERR_BACKEND;
    }

    if (db->config.timeout_ms > 0) {
        char stmt_sql[96];
        snprintf(stmt_sql,
                 sizeof(stmt_sql),
                 "SET statement_timeout = %d; SET lock_timeout = %d",
                 db->config.timeout_ms,
                 db->config.timeout_ms);
        PGresult* tr = PQexec(handle, stmt_sql);
        if (!tr || PQresultStatus(tr) != PGRES_COMMAND_OK) {
            corm_set_err_msg(db, "%s", PQerrorMessage(handle));
            corm_set_err_sql(db, stmt_sql);
            if (tr) {
                PQclear(tr);
            }
            PQfinish(handle);
            return CORM_ERR_BACKEND;
        }
        PQclear(tr);
    }

    pg_conn_t* pconn = (pg_conn_t*)corm_calloc(1, sizeof(pg_conn_t));
    if (!pconn) {
        PQfinish(handle);
        return CORM_ERR_NOMEM;
    }
    if (pthread_mutex_init(&pconn->cancel_lock, NULL) != 0) {
        corm_free(pconn);
        PQfinish(handle);
        return CORM_ERR_LOCK;
    }
    pconn->cancel = PQgetCancel(handle);
    pconn->conn = handle;
    db->conn = pconn;
    /* Wire up statement cache: on eviction, DEALLOCATE and free entry */
    if (db->stmt_cache) {
        corm_stmt_cache_set_destroy_fn(db->stmt_cache, pg_destroy_cached_stmt);
    }
    return CORM_OK;
}

static corm_err_t
pg_close(corm_t* db)
{
    if (!db) {
        return CORM_ERR_NULL;
    }
    pg_conn_t* pconn = (pg_conn_t*)db->conn;
    if (pconn) {
        pg_free_pending_dealloc(pconn);
        pthread_mutex_lock(&pconn->cancel_lock);
        PGcancel* cancel = pconn->cancel;
        pconn->cancel = NULL;
        pthread_mutex_unlock(&pconn->cancel_lock);
        if (cancel) {
            PQfreeCancel(cancel);
        }
        pthread_mutex_destroy(&pconn->cancel_lock);
        if (pconn->conn) {
            PQfinish(pconn->conn);
            pconn->conn = NULL;
        }
        corm_free(pconn);
        db->conn = NULL;
    }
    return CORM_OK;
}

/* Cancel an in-flight PostgreSQL query using a preallocated PGcancel object. */
static void
pg_interrupt(corm_t* db)
{
    if (!db || !db->conn) {
        return;
    }
    pg_conn_t* pconn = (pg_conn_t*)db->conn;
    pthread_mutex_lock(&pconn->cancel_lock);
    if (pconn->cancel) {
        char errbuf[256];
        (void)PQcancel(pconn->cancel, errbuf, (int)sizeof(errbuf));
    }
    pthread_mutex_unlock(&pconn->cancel_lock);
}

static corm_err_t
pg_ping(corm_t* db)
{
    if (!db) {
        return CORM_ERR_NULL;
    }
    pg_conn_t* pconn = (pg_conn_t*)db->conn;
    PGconn*    handle = pconn ? pconn->conn : NULL;
    if (!handle || PQstatus(handle) != CONNECTION_OK) {
        return CORM_ERR_BACKEND;
    }
    PGresult* pr = PQexec(handle, "SELECT 1");
    if (!pr || PQresultStatus(pr) != PGRES_TUPLES_OK) {
        if (pr) {
            PQclear(pr);
        }
        return CORM_ERR_BACKEND;
    }
    PQclear(pr);
    return CORM_OK;
}

static void
pg_free_params(pg_prepared_params_t* p)
{
    if (!p) {
        return;
    }
    if (p->tmp_strs) {
        for (int i = 0; i < p->count; i++) {
            if (p->tmp_strs[i]) {
                corm_free(p->tmp_strs[i]);
            }
        }
        corm_free(p->tmp_strs);
    }
    if (p->values) {
        corm_free((void*)p->values);
    }
    if (p->lengths) {
        corm_free(p->lengths);
    }
    if (p->formats) {
        corm_free(p->formats);
    }
    memset(p, 0, sizeof(*p));
}

static corm_err_t
pg_bind_params(const corm_value_t* params, int count, pg_prepared_params_t* out)
{
    out->count = count;
    out->values = (const char**)corm_calloc((size_t)count, sizeof(char*));
    out->lengths = (int*)corm_calloc((size_t)count, sizeof(int));
    out->formats = (int*)corm_calloc((size_t)count, sizeof(int));
    out->tmp_strs = (char**)corm_calloc((size_t)count, sizeof(char*));

    if (!out->values || !out->lengths || !out->formats || !out->tmp_strs) {
        pg_free_params(out);
        return CORM_ERR_NOMEM;
    }

    for (int i = 0; i < count; i++) {
        out->formats[i] = 0; /* text format by default */
        if (params[i].is_null) {
            out->values[i] = NULL;
            out->lengths[i] = 0;
        } else {
            corm_err_t bcheck = corm_validate_param_bounds(CORM_BACKEND_POSTGRES, &params[i]);
            if (bcheck != CORM_OK) {
                pg_free_params(out);
                return bcheck;
            }
            switch (params[i].type) {
            case CORM_INT:
            case CORM_INT64: {
                char buf[32];
                snprintf(buf, sizeof(buf), "%" PRId64, params[i].v.i);
                out->tmp_strs[i] = corm_strdup(buf);
                if (!out->tmp_strs[i]) {
                    pg_free_params(out);
                    return CORM_ERR_NOMEM;
                }
                out->values[i] = out->tmp_strs[i];
                out->lengths[i] = (int)strlen(out->tmp_strs[i]);
                break;
            }
            case CORM_FLOAT:
            case CORM_DOUBLE: {
                char buf[64];
                if (!corm_format_double_c(params[i].v.f, buf, sizeof(buf))) {
                    pg_free_params(out);
                    return CORM_ERR_TYPE;
                }
                out->tmp_strs[i] = corm_strdup(buf);
                if (!out->tmp_strs[i]) {
                    pg_free_params(out);
                    return CORM_ERR_NOMEM;
                }
                out->values[i] = out->tmp_strs[i];
                out->lengths[i] = (int)strlen(out->tmp_strs[i]);
                break;
            }
            case CORM_STRING:
            case CORM_TEXT:
            case CORM_JSON:
            case CORM_JSONB:
                out->values[i] = params[i].v.s;
                out->lengths[i] = params[i].v.s ? (int)strlen(params[i].v.s) : 0;
                break;
            case CORM_DATETIME: {
                char iso_buf[32];
                if (!corm_datetime_to_iso(params[i].v.i, iso_buf, sizeof(iso_buf))) {
                    pg_free_params(out);
                    return CORM_ERR_BOUNDS;
                }
                out->tmp_strs[i] = corm_strdup(iso_buf);
                if (!out->tmp_strs[i]) {
                    pg_free_params(out);
                    return CORM_ERR_NOMEM;
                }
                out->values[i] = out->tmp_strs[i];
                out->lengths[i] = (int)strlen(out->tmp_strs[i]);
                break;
            }
            case CORM_BOOL:
                out->values[i] = params[i].v.b ? "t" : "f";
                out->lengths[i] = 1;
                break;
            case CORM_BLOB: {
                static const char empty_blob = 0;
                out->formats[i] = 1; /* binary format */
                out->values[i] =
                    (params[i].v.blob.len > 0) ? (const char*)params[i].v.blob.data : &empty_blob;
                out->lengths[i] = (int)params[i].v.blob.len;
                break;
            }
            default:
                pg_free_params(out);
                return CORM_ERR_TYPE;
            }
        }
    }
    return CORM_OK;
}

static corm_err_t
pg_exec(corm_t* db, const char* sql, corm_value_t* params, int param_count)
{
    if (!db || !sql) {
        return CORM_ERR_NULL;
    }
    if (param_count < 0) {
        return CORM_ERR_BOUNDS;
    }
    pg_conn_t* pconn = (pg_conn_t*)db->conn;
    PGconn*    handle = pconn ? pconn->conn : NULL;
    if (!handle) {
        return CORM_ERR_BACKEND;
    }
    db->last_insert_id_val = 0;
    db->rows_affected_val = 0;

    if (param_count > 0) {
        if (!params) {
            return CORM_ERR_NULL;
        }
        pg_prepared_params_t p = {0};
        corm_err_t           berr = pg_bind_params(params, param_count, &p);
        if (berr != CORM_OK) {
            return berr;
        }

        const char* stmt_name = NULL;
        corm_err_t  perr = pg_get_or_prepare_stmt(db, pconn, sql, param_count, &stmt_name);
        if (perr != CORM_OK) {
            pg_free_params(&p);
            return perr;
        }

        PGresult* pgres =
            PQexecPrepared(handle, stmt_name, param_count, p.values, p.lengths, p.formats, 0);

        pg_free_params(&p);

        ExecStatusType status = PQresultStatus(pgres);
        if (status != PGRES_COMMAND_OK && status != PGRES_TUPLES_OK) {
            const char* sqlstate = pgres ? PQresultErrorField(pgres, PG_DIAG_SQLSTATE) : NULL;
            corm_err_t  mapped = (PQstatus(handle) != CONNECTION_OK)
                                     ? CORM_ERR_RESET
                                     : corm_map_pg_sqlstate(sqlstate);
            corm_set_err_msg(db, "%s", PQerrorMessage(handle));
            corm_set_err_sql(db, sql);
            pg_handle_exec_failure(db, pconn, pgres, sql);
            PQclear(pgres);
            return mapped;
        }
        db->rows_affected_val = PQcmdTuples(pgres) ? atoi(PQcmdTuples(pgres)) : 0;
        if (PQntuples(pgres) == 1 && PQnfields(pgres) >= 1 && !PQgetisnull(pgres, 0, 0)) {
            const char* oid_str = PQgetvalue(pgres, 0, 0);
            if (oid_str && oid_str[0]) {
                char*   end = NULL;
                int64_t parsed_id = strtoll(oid_str, &end, 10);
                if (end != oid_str && *end == '\0') {
                    db->last_insert_id_val = parsed_id;
                }
            }
        }
        PQclear(pgres);
    } else {
        PGresult*      pgres = PQexec(handle, sql);
        ExecStatusType status = PQresultStatus(pgres);
        if (status != PGRES_COMMAND_OK && status != PGRES_TUPLES_OK) {
            const char* sqlstate = pgres ? PQresultErrorField(pgres, PG_DIAG_SQLSTATE) : NULL;
            corm_err_t  mapped = (PQstatus(handle) != CONNECTION_OK)
                                     ? CORM_ERR_RESET
                                     : corm_map_pg_sqlstate(sqlstate);
            corm_set_err_msg(db, "%s", PQerrorMessage(handle));
            corm_set_err_sql(db, sql);
            PQclear(pgres);
            return mapped;
        }
        db->rows_affected_val = PQcmdTuples(pgres) ? atoi(PQcmdTuples(pgres)) : 0;
        if (PQntuples(pgres) == 1 && PQnfields(pgres) >= 1 && !PQgetisnull(pgres, 0, 0)) {
            const char* oid_str = PQgetvalue(pgres, 0, 0);
            if (oid_str && oid_str[0]) {
                char*   end = NULL;
                int64_t parsed_id = strtoll(oid_str, &end, 10);
                if (end != oid_str && *end == '\0') {
                    db->last_insert_id_val = parsed_id;
                }
            }
        }
        PQclear(pgres);
    }

    return CORM_OK;
}

static corm_err_t
pg_query(corm_t* db, const char* sql, corm_value_t* params, int param_count, corm_result_t** out)
{
    if (!db || !sql || !out) {
        return CORM_ERR_NULL;
    }
    *out = NULL;
    if (param_count < 0) {
        return CORM_ERR_BOUNDS;
    }
    pg_conn_t* pconn = (pg_conn_t*)db->conn;
    PGconn*    handle = pconn ? pconn->conn : NULL;
    if (!handle) {
        return CORM_ERR_BACKEND;
    }
    PGresult* pgres;

    if (param_count > 0) {
        if (!params) {
            return CORM_ERR_NULL;
        }
        pg_prepared_params_t p = {0};
        corm_err_t           berr = pg_bind_params(params, param_count, &p);
        if (berr != CORM_OK) {
            return berr;
        }

        const char* stmt_name = NULL;
        corm_err_t  perr = pg_get_or_prepare_stmt(db, pconn, sql, param_count, &stmt_name);
        if (perr != CORM_OK) {
            pg_free_params(&p);
            return perr;
        }

        pgres = PQexecPrepared(handle, stmt_name, param_count, p.values, p.lengths, p.formats, 0);

        pg_free_params(&p);
    } else {
        pgres = PQexec(handle, sql);
    }

    if (!pgres ||
        (PQresultStatus(pgres) != PGRES_TUPLES_OK && PQresultStatus(pgres) != PGRES_COMMAND_OK)) {
        const char* sqlstate = pgres ? PQresultErrorField(pgres, PG_DIAG_SQLSTATE) : NULL;
        corm_err_t  mapped =
            (PQstatus(handle) != CONNECTION_OK) ? CORM_ERR_RESET : corm_map_pg_sqlstate(sqlstate);
        corm_set_err_msg(db, "%s", PQerrorMessage(handle));
        corm_set_err_sql(db, sql);
        if (param_count > 0) {
            pg_handle_exec_failure(db, pconn, pgres, sql);
        }
        PQclear(pgres);
        return mapped;
    }

    int col_count = PQnfields(pgres);
    int row_count = PQntuples(pgres);

    corm_result_t* res = corm_result_new(col_count, row_count);
    if (!res) {
        PQclear(pgres);
        return CORM_ERR_NOMEM;
    }

    /* Column info */
    for (int i = 0; i < col_count; i++) {
        const char* cname = PQfname(pgres, i);
        res->column_names[i] = corm_strdup(cname ? cname : "");
        if (!res->column_names[i]) {
            PQclear(pgres);
            corm_result_release(res);
            return CORM_ERR_NOMEM;
        }
        res->column_types[i] = corm_pg_oid_to_corm_type((unsigned int)PQftype(pgres, i));
    }

    /* Rows */
    for (int r = 0; r < row_count; r++) {
        for (int i = 0; i < col_count; i++) {
            corm_value_t* v = &res->rows[r][i];
            v->type = res->column_types[i];
            if (PQgetisnull(pgres, r, i)) {
                v->is_null = true;
                continue;
            }
            switch (v->type) {
            case CORM_INT64:
                v->v.i = strtoll(PQgetvalue(pgres, r, i), NULL, 10);
                break;
            case CORM_DOUBLE:
                v->v.f = corm_parse_double_c(PQgetvalue(pgres, r, i), NULL);
                break;
            case CORM_BOOL:
                v->v.b = (PQgetvalue(pgres, r, i)[0] == 't');
                break;
            case CORM_DATETIME: {
                corm_err_t derr = CORM_OK;
                v->v.i = corm_datetime_from_iso(PQgetvalue(pgres, r, i), &derr);
                if (derr != CORM_OK) {
                    PQclear(pgres);
                    corm_result_release(res);
                    return derr;
                }
                break;
            }
            case CORM_JSON:
                v->v.s = corm_strdup(PQgetvalue(pgres, r, i));
                if (!v->v.s) {
                    PQclear(pgres);
                    corm_result_release(res);
                    return CORM_ERR_NOMEM;
                }
                break;
            case CORM_BLOB: {
                size_t         len = 0;
                unsigned char* blob =
                    PQunescapeBytea((unsigned char*)PQgetvalue(pgres, r, i), &len);
                if (!blob) {
                    PQclear(pgres);
                    corm_result_release(res);
                    return CORM_ERR_NOMEM;
                }
                if (len > 0) {
                    v->v.blob.data = corm_malloc(len);
                    if (!v->v.blob.data) {
                        PQfreemem(blob);
                        PQclear(pgres);
                        corm_result_release(res);
                        return CORM_ERR_NOMEM;
                    }
                    memcpy(v->v.blob.data, blob, len);
                    v->v.blob.len = len;
                } else {
                    v->v.blob.data = NULL;
                    v->v.blob.len = 0;
                }
                PQfreemem(blob);
                break;
            }
            default:
                v->v.s = corm_strdup(PQgetvalue(pgres, r, i));
                if (!v->v.s) {
                    PQclear(pgres);
                    corm_result_release(res);
                    return CORM_ERR_NOMEM;
                }
                break;
            }
        }
    }

    PQclear(pgres);
    *out = res;
    return CORM_OK;
}

static corm_err_t
pg_begin(corm_t* db)
{
    return pg_exec(db, "BEGIN", NULL, 0);
}

static corm_err_t
pg_commit(corm_t* db)
{
    corm_err_t err = pg_exec(db, "COMMIT", NULL, 0);
    if (db && db->conn) {
        pg_flush_pending_dealloc((pg_conn_t*)db->conn);
    }
    return err;
}

static corm_err_t
pg_rollback(corm_t* db)
{
    corm_err_t err = pg_exec(db, "ROLLBACK", NULL, 0);
    if (db && db->conn) {
        pg_flush_pending_dealloc((pg_conn_t*)db->conn);
    }
    return err;
}

static size_t
pg_escape(corm_t* db, char* dst, const char* src, size_t len)
{
    if (!src) {
        if (dst) {
            dst[0] = '\0';
        }
        return 0;
    }
    pg_conn_t* pconn = db ? (pg_conn_t*)db->conn : NULL;
    PGconn*    handle = pconn ? pconn->conn : NULL;
    if (!dst) {
        return (len > (SIZE_MAX - 1) / 2) ? 0 : (len * 2 + 1);
    }
    if (!handle) {
        dst[0] = '\0';
        return 0;
    }
    if (len == 0) {
        dst[0] = '\0';
        return 0;
    }
    int    pg_err = 0;
    size_t written = PQescapeStringConn(handle, dst, src, len, &pg_err);
    if (pg_err != 0) {
        dst[0] = '\0';
        return 0;
    }
    return written;
}

static int64_t
pg_last_id(corm_t* db)
{
    if (!db) {
        return 0;
    }
    return db->last_insert_id_val;
}

static int pg_affected(corm_t* db);

static corm_err_t
pg_exec2(corm_t*       db,
         const char*   sql,
         corm_value_t* params,
         int           param_count,
         int64_t*      out_last_id,
         int*          out_affected)
{
    corm_err_t err = pg_exec(db, sql, params, param_count);
    if (err == CORM_OK) {
        if (out_last_id != NULL) {
            *out_last_id = pg_last_id(db);
        }
        if (out_affected != NULL) {
            *out_affected = pg_affected(db);
        }
    }
    return err;
}

static corm_err_t
pg_describe_table(corm_t* db, const char* table_name, corm_column_info_t** out, int* count)
{
    if (!db || !table_name || !out || !count) {
        return CORM_ERR_NULL;
    }
    pg_conn_t* pconn = (pg_conn_t*)db->conn;
    PGconn*    handle = pconn ? pconn->conn : NULL;
    if (!handle) {
        return CORM_ERR_BACKEND;
    }

    const char* sql = "SELECT c.column_name, c.data_type, c.is_nullable,"
                      "  CASE WHEN pk.col IS NOT NULL THEN 1 ELSE 0 END,"
                      "  c.column_default "
                      "FROM information_schema.columns c "
                      "LEFT JOIN ("
                      "  SELECT ku.column_name AS col"
                      "  FROM information_schema.table_constraints tc"
                      "  JOIN information_schema.key_column_usage ku"
                      "    ON tc.constraint_name = ku.constraint_name"
                      "    AND tc.table_schema = ku.table_schema"
                      "  WHERE tc.table_schema = current_schema()"
                      "    AND tc.table_name = $1"
                      "    AND tc.constraint_type = 'PRIMARY KEY'"
                      ") pk ON c.column_name = pk.col "
                      "WHERE c.table_schema = current_schema()"
                      "  AND c.table_name = $1 "
                      "ORDER BY c.ordinal_position";

    const char* param_values[1] = {table_name};
    PGresult*   pgres = PQexecParams(handle, sql, 1, NULL, param_values, NULL, NULL, 0);

    if (!pgres || PQresultStatus(pgres) != PGRES_TUPLES_OK) {
        if (pgres) {
            PQclear(pgres);
        }
        corm_set_err_msg(db, "%s", PQerrorMessage(handle));
        corm_set_err_sql(db, sql);
        return CORM_ERR_BACKEND;
    }

    int n = PQntuples(pgres);
    *out = (corm_column_info_t*)corm_calloc((size_t)(n > 0 ? n : 0), sizeof(corm_column_info_t));
    if (!*out && n > 0) {
        PQclear(pgres);
        return CORM_ERR_NOMEM;
    }

    for (int i = 0; i < n; i++) {
        corm_column_info_t* col = &(*out)[i];
        col->name = corm_strdup(PQgetvalue(pgres, i, 0));
        col->type_name = corm_strdup(PQgetvalue(pgres, i, 1));
        col->not_null = (strcmp(PQgetvalue(pgres, i, 2), "NO") == 0) ? 1 : 0;
        col->is_pk = (PQgetvalue(pgres, i, 3)[0] == '1') ? 1 : 0;
        const char* def = PQgetvalue(pgres, i, 4);
        col->default_value = (def && def[0] != '\0') ? corm_strdup(def) : NULL;
    }

    PQclear(pgres);
    *count = n;
    return CORM_OK;
}

static int
pg_affected(corm_t* db)
{
    if (!db || !db->conn) {
        return 0;
    }
    return db->rows_affected_val;
}

static corm_err_t
pg_describe_indexes(corm_t* db, const char* table_name, corm_index_info_t** out, int* count)
{
    if (!db || !table_name || !out || !count) {
        return CORM_ERR_NULL;
    }
    *out = NULL;
    *count = 0;

    pg_conn_t* pconn = (pg_conn_t*)db->conn;
    PGconn*    handle = pconn ? pconn->conn : NULL;
    if (!handle) {
        return CORM_ERR_BACKEND;
    }

    const char* sql =
        "SELECT "
        "  i.relname AS index_name,"
        "  a.attname AS column_name,"
        "  ix.indisunique AS unique "
        "FROM pg_class t "
        "JOIN pg_index ix ON t.oid = ix.indrelid "
        "JOIN pg_class i ON i.oid = ix.indexrelid "
        "LEFT JOIN LATERAL unnest(ix.indkey) WITH ORDINALITY AS k(attnum, ord) ON true "
        "LEFT JOIN pg_attribute a ON a.attrelid = t.oid "
        "  AND a.attnum = k.attnum "
        "  AND a.attnum > 0 "
        "WHERE t.relname = $1 "
        "  AND pg_table_is_visible(t.oid) "
        "ORDER BY i.relname ASC, k.ord ASC";

    const char* param_values[1] = {table_name};
    PGresult*   pgres = PQexecParams(handle, sql, 1, NULL, param_values, NULL, NULL, 0);

    if (!pgres || PQresultStatus(pgres) != PGRES_TUPLES_OK) {
        if (pgres) {
            PQclear(pgres);
        }
        corm_set_err_msg(db, "%s", PQerrorMessage(handle));
        corm_set_err_sql(db, sql);
        return CORM_ERR_BACKEND;
    }

    int nrows = PQntuples(pgres);
    if (nrows == 0) {
        PQclear(pgres);
        return CORM_OK;
    }

    int unique_cnt = 0;
    for (int r = 0; r < nrows; r++) {
        const char* iname = PQgetvalue(pgres, r, 0);
        if (r == 0 || strcmp(iname, PQgetvalue(pgres, r - 1, 0)) != 0) {
            unique_cnt++;
        }
    }

    corm_index_info_t* infos =
        (corm_index_info_t*)corm_calloc((size_t)unique_cnt, sizeof(corm_index_info_t));
    if (!infos) {
        PQclear(pgres);
        return CORM_ERR_NOMEM;
    }

    int cur = -1;
    for (int r = 0; r < nrows; r++) {
        const char* iname = PQgetvalue(pgres, r, 0);
        const char* cname = PQgetisnull(pgres, r, 1) ? NULL : PQgetvalue(pgres, r, 1);
        if (r == 0 || strcmp(iname, PQgetvalue(pgres, r - 1, 0)) != 0) {
            cur++;
            infos[cur].name = corm_strdup(iname ? iname : "");
            if (!infos[cur].name) {
                corm_index_info_free(infos, cur + 1);
                PQclear(pgres);
                return CORM_ERR_NOMEM;
            }
            infos[cur].unique = (PQgetvalue(pgres, r, 2)[0] == 't') ? 1 : 0;
        }
        corm_err_t aerr = corm_index_info_add_column(&infos[cur], cname);
        if (aerr != CORM_OK) {
            corm_index_info_free(infos, cur + 1);
            PQclear(pgres);
            return aerr;
        }
    }

    PQclear(pgres);
    *out = infos;
    *count = unique_cnt;
    return CORM_OK;
}

static corm_err_t
pg_advisory_lock(corm_t* db, int64_t lock_id)
{
    char buf[128];
    snprintf(buf, sizeof(buf), "SELECT pg_advisory_lock(%" PRId64 ")", lock_id);
    corm_result_t* res = NULL;
    corm_err_t     err = pg_query(db, buf, NULL, 0, &res);
    corm_result_release(res);
    return err;
}

static corm_err_t
pg_advisory_unlock(corm_t* db, int64_t lock_id)
{
    char buf[128];
    snprintf(buf, sizeof(buf), "SELECT pg_advisory_unlock(%" PRId64 ")", lock_id);
    corm_result_t* res = NULL;
    corm_err_t     err = pg_query(db, buf, NULL, 0, &res);
    if (err != CORM_OK) {
        corm_result_release(res);
        return err;
    }
    bool ok = (res && res->row_count > 0 && res->column_count > 0 &&
               !corm_result_is_null(res, 0, 0) && corm_result_bool(res, 0, 0));
    corm_result_release(res);
    return ok ? CORM_OK : CORM_ERR_LOCK;
}

static corm_err_t
pg_create_index(
    corm_t* db, const char* table, const char* column, const char* name, unsigned int flags)
{
    if (!db || !db->conn || !table || !column) {
        return CORM_ERR_NULL;
    }
    if (!corm_is_simple_identifier(table) || !corm_is_simple_identifier(column)) {
        return CORM_ERR_TYPE;
    }
    if (name && !corm_is_simple_identifier(name)) {
        return CORM_ERR_TYPE;
    }

    char name_buf[256];
    if (!name) {
        const char* prefix = (flags & CORM_FLAG_UNIQUE) ? "uidx" : "idx";
        int         n = snprintf(name_buf, sizeof(name_buf), "%s_%s_%s", prefix, table, column);
        if (n < 0 || (size_t)n >= sizeof(name_buf)) {
            return CORM_ERR_BOUNDS;
        }
        name = name_buf;
    }

    const char*   unique_str = (flags & CORM_FLAG_UNIQUE) ? "UNIQUE " : "";
    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    corm_err_t sb_err = corm_strbuf_appendf(&sql, "CREATE %sINDEX IF NOT EXISTS ", unique_str);
    if (sb_err == CORM_OK) {
        sb_err = corm_append_quoted_ident(&sql, CORM_BACKEND_POSTGRES, name);
    }
    if (sb_err == CORM_OK) {
        sb_err = corm_strbuf_append(&sql, " ON ");
    }
    if (sb_err == CORM_OK) {
        sb_err = corm_append_quoted_ident(&sql, CORM_BACKEND_POSTGRES, table);
    }
    if (sb_err == CORM_OK) {
        sb_err = corm_strbuf_append(&sql, "(");
    }
    if (sb_err == CORM_OK) {
        sb_err = corm_append_quoted_ident(&sql, CORM_BACKEND_POSTGRES, column);
    }
    if (sb_err == CORM_OK) {
        sb_err = corm_strbuf_append(&sql, ")");
    }
    if (sb_err != CORM_OK) {
        corm_strbuf_free(&sql);
        return sb_err;
    }

    corm_err_t err = pg_exec(db, corm_strbuf_cstr(&sql), NULL, 0);
    corm_strbuf_free(&sql);
    return err;
}

static corm_err_t
pg_drop_index(corm_t* db, const char* table, const char* name)
{
    if (!db || !db->conn || !name) {
        return CORM_ERR_NULL;
    }
    if (!corm_is_simple_identifier(name) || (table && !corm_is_simple_identifier(table))) {
        return CORM_ERR_TYPE;
    }
    (void)table;

    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    corm_err_t sb_err = corm_strbuf_append(&sql, "DROP INDEX IF EXISTS ");
    if (sb_err == CORM_OK) {
        sb_err = corm_append_quoted_ident(&sql, CORM_BACKEND_POSTGRES, name);
    }
    if (sb_err != CORM_OK) {
        corm_strbuf_free(&sql);
        return sb_err;
    }

    corm_err_t err = pg_exec(db, corm_strbuf_cstr(&sql), NULL, 0);
    corm_strbuf_free(&sql);
    return err;
}

static corm_backend_t postgres_backend = {
    .name = "postgres",
    .type = CORM_BACKEND_POSTGRES,
    .open = pg_open,
    .close = pg_close,
    .ping = pg_ping,
    .exec = pg_exec,
    .query = pg_query,
    .begin = pg_begin,
    .commit = pg_commit,
    .rollback = pg_rollback,
    .escape_string = pg_escape,
    .last_insert_id = pg_last_id,
    .rows_affected = pg_affected,
    .describe_table = pg_describe_table,
    .describe_indexes = pg_describe_indexes,
    .advisory_lock = pg_advisory_lock,
    .advisory_unlock = pg_advisory_unlock,
    .exec2 = pg_exec2,
    .create_index = pg_create_index,
    .drop_index = pg_drop_index,
    .interrupt = pg_interrupt,
};

__attribute__((constructor)) static void
pg_register(void)
{
    corm_register_backend(CORM_BACKEND_POSTGRES, &postgres_backend);
}

corm_err_t
corm_register_postgres_backend(void)
{
    return corm_register_backend(CORM_BACKEND_POSTGRES, &postgres_backend);
}

#else  /* CORM_HAVE_POSTGRES */

static corm_backend_t postgres_stub_backend = {
    .name = "postgres (unavailable)",
    .type = CORM_BACKEND_POSTGRES,
};

__attribute__((constructor)) static void
pg_stub_register(void)
{
    corm_register_backend(CORM_BACKEND_POSTGRES, &postgres_stub_backend);
}

corm_err_t
corm_register_postgres_backend(void)
{
    return corm_register_backend(CORM_BACKEND_POSTGRES, &postgres_stub_backend);
}

#endif /* CORM_HAVE_POSTGRES */
