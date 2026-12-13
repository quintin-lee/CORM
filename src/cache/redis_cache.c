/**
 * @file redis_cache.c
 * @brief Redis (hiredis/TLS) cache provider, circuit breaker, and atomic Lua fencing locks.
 */
#include "corm/cache.h"
#include "internal/corm_internal.h"
#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef CORM_HAVE_REDIS
#include <hiredis/hiredis.h>
#ifdef CORM_HAVE_REDIS_SSL
#include <hiredis/hiredis_ssl.h>
#endif
#include <sys/time.h>

#define REDIS_POOL_MAX_CONNS 8

typedef struct redis_conn {
    redisContext* ctx;
#ifdef CORM_HAVE_REDIS_SSL
    redisSSLContext* ssl_ctx;
#endif
    struct redis_conn* next;
} redis_conn_t;

typedef struct {
    pthread_mutex_t mu;
    redis_conn_t*   idle_head;
    int             idle_count;
    corm_redis_cb_t cb;
    char            host[256];
    int             port;
    char            user[128];
    char            pass[128];
    int             db_index;
    bool            use_tls;
    int             connect_timeout_ms;
    int             io_timeout_ms;
    char            key_prefix[64];
    char            tls_ca_cert[256];
    char            tls_cert[256];
    char            tls_key[256];
    char            tls_sni[256];
} redis_cache_impl_t;

#ifdef CORM_HAVE_REDIS_SSL
static pthread_once_t g_redis_ssl_once = PTHREAD_ONCE_INIT;
#endif
#endif /* CORM_HAVE_REDIS */

static corm_err_t
redis_parse_dsn_authority(char* buf, corm_redis_dsn_t* out, char** out_host_part)
{
    char* auth_end = corm_find_authority_end(buf);
    char* at = corm_find_last_at_before(buf, auth_end);
    if (!at) {
        *out_host_part = buf;
        return CORM_OK;
    }
    *at = '\0';
    *out_host_part = at + 1;
    char* colon = strchr(buf, ':');
    if (colon) {
        *colon = '\0';
        if (buf[0]) {
            corm_err_t rc = corm_uri_percent_decode(buf, strlen(buf), out->user, sizeof(out->user));
            if (rc != CORM_OK) {
                return rc;
            }
        }
        if (colon[1] != '\0') {
            return corm_uri_percent_decode(
                colon + 1, strlen(colon + 1), out->pass, sizeof(out->pass));
        }
        return CORM_OK;
    }
    if (buf[0]) {
        return corm_uri_percent_decode(buf, strlen(buf), out->pass, sizeof(out->pass));
    }
    return CORM_OK;
}

static corm_err_t
redis_validate_key_prefix(const char* prefix)
{
    for (const char* p = prefix; *p; p++) {
        unsigned char ch = (unsigned char)*p;
        if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
              ch == '_' || ch == '-' || ch == '.')) {
            return CORM_ERR_TYPE;
        }
    }
    return CORM_OK;
}

static corm_err_t
redis_parse_dsn_query(char* query_str, corm_redis_dsn_t* out)
{
    bool  has_conn_to = false;
    bool  has_io_to = false;
    char* qp = query_str;

    while (*qp) {
        char* amp = strchr(qp, '&');
        if (amp) {
            *amp = '\0';
        }
        char* eq = strchr(qp, '=');
        if (eq) {
            *eq = '\0';
            const char* k = qp;
            const char* v = eq + 1;
            corm_err_t  rc = CORM_OK;
            if (strcmp(k, "timeout_ms") == 0) {
                int t = 0;
                rc = corm_parse_nonneg_int_strict(v, strlen(v), 1, 600000, &t);
                if (rc == CORM_OK) {
                    if (!has_conn_to) {
                        out->connect_timeout_ms = t;
                    }
                    if (!has_io_to) {
                        out->io_timeout_ms = t;
                    }
                }
            } else if (strcmp(k, "connect_timeout_ms") == 0) {
                rc =
                    corm_parse_nonneg_int_strict(v, strlen(v), 1, 600000, &out->connect_timeout_ms);
                has_conn_to = true;
            } else if (strcmp(k, "io_timeout_ms") == 0) {
                rc = corm_parse_nonneg_int_strict(v, strlen(v), 1, 600000, &out->io_timeout_ms);
                has_io_to = true;
            } else if (strcmp(k, "ssl_ca") == 0) {
                rc = corm_uri_percent_decode(
                    v, strlen(v), out->tls_ca_cert, sizeof(out->tls_ca_cert));
            } else if (strcmp(k, "ssl_cert") == 0) {
                rc = corm_uri_percent_decode(v, strlen(v), out->tls_cert, sizeof(out->tls_cert));
            } else if (strcmp(k, "ssl_key") == 0) {
                rc = corm_uri_percent_decode(v, strlen(v), out->tls_key, sizeof(out->tls_key));
            } else if (strcmp(k, "ssl_sni") == 0) {
                rc = corm_uri_percent_decode(v, strlen(v), out->tls_sni, sizeof(out->tls_sni));
            } else if (strcmp(k, "key_prefix") == 0 || strcmp(k, "prefix") == 0) {
                if (!v[0]) {
                    return CORM_ERR_TYPE;
                }
                rc =
                    corm_uri_percent_decode(v, strlen(v), out->key_prefix, sizeof(out->key_prefix));
                if (rc == CORM_OK) {
                    rc = redis_validate_key_prefix(out->key_prefix);
                }
            }
            if (rc != CORM_OK) {
                return rc;
            }
        }
        if (!amp) {
            break;
        }
        qp = amp + 1;
    }
    return CORM_OK;
}

corm_err_t
corm_redis_parse_dsn(const char* dsn, corm_redis_dsn_t* out)
{
    if (!dsn || !dsn[0] || !out) {
        return CORM_ERR_NULL;
    }
    memset(out, 0, sizeof(*out));
    snprintf(out->host, sizeof(out->host), "127.0.0.1");
    snprintf(out->key_prefix, sizeof(out->key_prefix), "corm");
    out->port = 6379;
    out->connect_timeout_ms = 3000;
    out->io_timeout_ms = 3000;

    const char* s = dsn;
    if (strncmp(s, "redis://", 8) == 0) {
        s += 8;
    } else if (strncmp(s, "rediss://", 9) == 0) {
        out->use_tls = true;
        s += 9;
    }

    corm_err_t rc = CORM_OK;
    char       buf[1024];
    if (strlen(s) >= sizeof(buf)) {
        corm_secure_zero(out, sizeof(*out));
        return CORM_ERR_BOUNDS;
    }
    snprintf(buf, sizeof(buf), "%s", s);

    char* host_part = buf;
    rc = redis_parse_dsn_authority(buf, out, &host_part);
    if (rc != CORM_OK) {
        goto cleanup;
    }

    char* qmark = strchr(host_part, '?');
    if (qmark) {
        *qmark = '\0';
        rc = redis_parse_dsn_query(qmark + 1, out);
        if (rc != CORM_OK) {
            goto cleanup;
        }
    }

    char* slash = strchr(host_part, '/');
    if (slash) {
        *slash = '\0';
        if (slash[1] != '\0') {
            int db_idx = 0;
            rc = corm_parse_nonneg_int_strict(slash + 1, strlen(slash + 1), 0, INT_MAX, &db_idx);
            if (rc != CORM_OK) {
                goto cleanup;
            }
            out->db_index = db_idx;
        }
    }

    if (host_part[0]) {
        rc = corm_split_host_port(
            host_part, strlen(host_part), out->host, sizeof(out->host), &out->port);
    }

cleanup:
    corm_secure_zero(buf, sizeof(buf));
    if (rc != CORM_OK) {
        corm_secure_zero(out, sizeof(*out));
    }
    return rc;
}

corm_err_t
corm_redis_format_key(const char* kind, const char* key, char* out, size_t out_sz)
{
    if (!kind || !key || !out) {
        return CORM_ERR_NULL;
    }
    if (!kind[0] || !key[0] || out_sz == 0) {
        return CORM_ERR_BOUNDS;
    }
    int n = snprintf(out, out_sz, "%s:%s", kind, key);
    if (n < 0 || (size_t)n >= out_sz) {
        out[0] = '\0';
        return CORM_ERR_BOUNDS;
    }
    return CORM_OK;
}

corm_err_t
corm_redis_format_ns_key(
    const char* prefix, const char* kind, const char* key, char* out, size_t out_sz)
{
    if (!kind || !key || !out) {
        return CORM_ERR_NULL;
    }
    if (!kind[0] || !key[0] || out_sz == 0) {
        return CORM_ERR_BOUNDS;
    }
    const char* ns = (prefix && prefix[0]) ? prefix : "corm";
    int         n = snprintf(out, out_sz, "%s:%s:%s", ns, kind, key);
    if (n < 0 || (size_t)n >= out_sz) {
        out[0] = '\0';
        return CORM_ERR_BOUNDS;
    }
    return CORM_OK;
}

void
corm_redis_cb_init(corm_redis_cb_t* cb)
{
    if (!cb) {
        return;
    }
    cb->consecutive_failures = 0;
    cb->open_until_ms = 0;
    cb->current_backoff_ms = 0;
    cb->failure_threshold = 3;
    cb->min_backoff_ms = 50;
    cb->max_backoff_ms = 5000;
}

bool
corm_redis_cb_allow(const corm_redis_cb_t* cb, int64_t now_ms)
{
    if (!cb || cb->open_until_ms <= 0) {
        return true;
    }
    return now_ms >= cb->open_until_ms;
}

void
corm_redis_cb_on_success(corm_redis_cb_t* cb)
{
    if (!cb) {
        return;
    }
    cb->consecutive_failures = 0;
    cb->open_until_ms = 0;
    cb->current_backoff_ms = 0;
}

void
corm_redis_cb_on_failure(corm_redis_cb_t* cb, int64_t now_ms)
{
    if (!cb) {
        return;
    }
    if (cb->failure_threshold <= 0) {
        cb->failure_threshold = 3;
    }
    if (cb->min_backoff_ms <= 0) {
        cb->min_backoff_ms = 50;
    }
    if (cb->max_backoff_ms < cb->min_backoff_ms) {
        cb->max_backoff_ms = cb->min_backoff_ms;
    }
    cb->consecutive_failures++;
    if (cb->consecutive_failures >= cb->failure_threshold) {
        int64_t next_bo =
            (cb->current_backoff_ms <= 0) ? cb->min_backoff_ms : cb->current_backoff_ms * 2;
        if (next_bo > cb->max_backoff_ms || next_bo < 0) {
            next_bo = cb->max_backoff_ms;
        }
        cb->current_backoff_ms = next_bo;
        cb->open_until_ms = now_ms + next_bo;
    }
}

#ifdef CORM_HAVE_REDIS

static const char*
redis_classify_kv_kind(const char* key)
{
    if (!key) {
        return "kv";
    }
    if (strncmp(key, "fence:", 6) == 0) {
        return "fence";
    }
    const char* colon = strchr(key, ':');
    if (colon && colon > key && strncmp(colon, ":ver:", 5) == 0 && colon[5] != '\0') {
        return "qver";
    }
    return "kv";
}

static int64_t
redis_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + (int64_t)ts.tv_nsec / 1000000;
}

static void
redis_conn_free(redis_conn_t* conn)
{
    if (!conn) {
        return;
    }
    if (conn->ctx) {
        redisFree(conn->ctx);
        conn->ctx = NULL;
    }
#ifdef CORM_HAVE_REDIS_SSL
    if (conn->ssl_ctx) {
        redisFreeSSLContext(conn->ssl_ctx);
        conn->ssl_ctx = NULL;
    }
#endif
    corm_free(conn);
}

#ifdef CORM_HAVE_REDIS_SSL
/* Referenced only by address via pthread_once — keep. */
static void
redis_ssl_init_once(void)
{
    redisInitOpenSSL();
}
#endif

static struct timeval
ms_to_timeval(int ms)
{
    if (ms <= 0) {
        ms = 3000;
    }
    return (struct timeval){.tv_sec = ms / 1000, .tv_usec = (suseconds_t)((ms % 1000) * 1000)};
}

static corm_err_t
redis_parse_dsn(const char* dsn, redis_cache_impl_t* rc)
{
    corm_redis_dsn_t parsed;
    corm_err_t       err = corm_redis_parse_dsn(dsn, &parsed);
    if (err != CORM_OK) {
        return err;
    }
#ifndef CORM_HAVE_REDIS_SSL
    if (parsed.use_tls) {
        /* Fail closed instead of silently downgrading rediss:// to plaintext TCP. */
        corm_secure_zero(&parsed, sizeof(parsed));
        return CORM_ERR_UNSUPPORTED;
    }
#endif
    memcpy(rc->host, parsed.host, sizeof(rc->host));
    rc->port = parsed.port;
    memcpy(rc->user, parsed.user, sizeof(rc->user));
    memcpy(rc->pass, parsed.pass, sizeof(rc->pass));
    rc->db_index = parsed.db_index;
    rc->use_tls = parsed.use_tls;
    rc->connect_timeout_ms = parsed.connect_timeout_ms;
    rc->io_timeout_ms = parsed.io_timeout_ms;
    memcpy(rc->key_prefix, parsed.key_prefix, sizeof(rc->key_prefix));
    memcpy(rc->tls_ca_cert, parsed.tls_ca_cert, sizeof(rc->tls_ca_cert));
    memcpy(rc->tls_cert, parsed.tls_cert, sizeof(rc->tls_cert));
    memcpy(rc->tls_key, parsed.tls_key, sizeof(rc->tls_key));
    memcpy(rc->tls_sni, parsed.tls_sni, sizeof(rc->tls_sni));
    corm_secure_zero(&parsed, sizeof(parsed));
    return CORM_OK;
}

static void
redis_disconnect_all_locked(redis_cache_impl_t* rc)
{
    if (!rc) {
        return;
    }
    while (rc->idle_head) {
        redis_conn_t* c = rc->idle_head;
        rc->idle_head = c->next;
        redis_conn_free(c);
    }
    rc->idle_count = 0;
}

static corm_err_t
redis_conn_connect(const redis_cache_impl_t* rc, redis_conn_t** out_conn)
{
    redis_conn_t* conn = (redis_conn_t*)corm_calloc(1, sizeof(redis_conn_t));
    if (!conn) {
        return CORM_ERR_NOMEM;
    }
    struct timeval conn_tv = ms_to_timeval(rc->connect_timeout_ms);
    struct timeval io_tv = ms_to_timeval(rc->io_timeout_ms);
    redisContext*  ctx = redisConnectWithTimeout(rc->host, rc->port, conn_tv);
    if (!ctx || ctx->err) {
        if (ctx) {
            redisFree(ctx);
        }
        corm_free(conn);
        return CORM_ERR_CONN;
    }
    if (redisSetTimeout(ctx, io_tv) != REDIS_OK) {
        redisFree(ctx);
        corm_free(conn);
        return CORM_ERR_CONN;
    }
    conn->ctx = ctx;

#ifdef CORM_HAVE_REDIS_SSL
    if (rc->use_tls) {
        pthread_once(&g_redis_ssl_once, redis_ssl_init_once);
        redisSSLContextError ssl_err = REDIS_SSL_CTX_NONE;
        const char*          ca = rc->tls_ca_cert[0] ? rc->tls_ca_cert : NULL;
        const char*          cert = rc->tls_cert[0] ? rc->tls_cert : NULL;
        const char*          key = rc->tls_key[0] ? rc->tls_key : NULL;
        const char*          sni = rc->tls_sni[0] ? rc->tls_sni : rc->host;
        redisSSLContext*     ssl_ctx = redisCreateSSLContext(ca, NULL, cert, key, sni, &ssl_err);
        if (!ssl_ctx) {
            redis_conn_free(conn);
            return CORM_ERR_CONN;
        }
        conn->ssl_ctx = ssl_ctx;
        if (redisInitiateSSLWithContext(ctx, ssl_ctx) != REDIS_OK) {
            redis_conn_free(conn);
            return CORM_ERR_CONN;
        }
    }
#endif

    if (rc->user[0] || rc->pass[0]) {
        const char*  auth_argv[3] = {"AUTH", rc->user[0] ? rc->user : rc->pass, rc->pass};
        const size_t auth_lens[3] = {4, strlen(auth_argv[1]), strlen(rc->pass)};
        int          auth_argc = rc->user[0] ? 3 : 2;
        redisReply*  r = (redisReply*)redisCommandArgv(ctx, auth_argc, auth_argv, auth_lens);
        if (!r) {
            redis_conn_free(conn);
            return CORM_ERR_CONN;
        }
        if (r->type == REDIS_REPLY_ERROR) {
            freeReplyObject(r);
            redis_conn_free(conn);
            return CORM_ERR_AUTH;
        }
        freeReplyObject(r);
    }

    if (rc->db_index > 0) {
        redisReply* r = (redisReply*)redisCommand(ctx, "SELECT %d", rc->db_index);
        if (!r || r->type == REDIS_REPLY_ERROR) {
            if (r) {
                freeReplyObject(r);
            }
            redis_conn_free(conn);
            return CORM_ERR_CONN;
        }
        freeReplyObject(r);
    }

    *out_conn = conn;
    return CORM_OK;
}

static corm_err_t
redis_pool_checkout(redis_cache_impl_t* rc, redis_conn_t** out_conn, bool fresh_only)
{
    int64_t now_ms = redis_now_ms();
    pthread_mutex_lock(&rc->mu);
    if (!corm_redis_cb_allow(&rc->cb, now_ms)) {
        pthread_mutex_unlock(&rc->mu);
        return CORM_ERR_BACKEND;
    }
    redis_conn_t* conn = NULL;
    if (!fresh_only) {
        conn = rc->idle_head;
        if (conn) {
            rc->idle_head = conn->next;
            conn->next = NULL;
            rc->idle_count--;
        }
    }
    pthread_mutex_unlock(&rc->mu);

    if (conn) {
        *out_conn = conn;
        return CORM_OK;
    }
    corm_err_t cerr = redis_conn_connect(rc, &conn);
    if (cerr != CORM_OK) {
        pthread_mutex_lock(&rc->mu);
        corm_redis_cb_on_failure(&rc->cb, redis_now_ms());
        pthread_mutex_unlock(&rc->mu);
        return cerr;
    }
    *out_conn = conn;
    return CORM_OK;
}

static void
redis_pool_checkin(redis_cache_impl_t* rc, redis_conn_t* conn)
{
    if (!conn) {
        return;
    }
    pthread_mutex_lock(&rc->mu);
    corm_redis_cb_on_success(&rc->cb);
    bool keep = (rc->idle_count < REDIS_POOL_MAX_CONNS);
    if (keep) {
        conn->next = rc->idle_head;
        rc->idle_head = conn;
        rc->idle_count++;
    }
    pthread_mutex_unlock(&rc->mu);
    if (!keep) {
        redis_conn_free(conn);
    }
}

/* Executes an argv command outside rc->mu using pooled connections & circuit breaker. */
static redisReply*
redis_exec_argv(redis_cache_impl_t* rc,
                int                 argc,
                const char**        argv,
                const size_t*       argvlen,
                bool                allow_retry,
                corm_err_t*         out_err)
{
    if (out_err) {
        *out_err = CORM_OK;
    }
    int max_attempts = allow_retry ? 2 : 1;
    for (int attempt = 0; attempt < max_attempts; attempt++) {
        redis_conn_t* conn = NULL;
        corm_err_t    cerr = redis_pool_checkout(rc, &conn, attempt > 0);
        if (cerr != CORM_OK) {
            if (out_err) {
                *out_err = cerr;
            }
            return NULL;
        }
        redisReply* reply = (redisReply*)redisCommandArgv(conn->ctx, argc, argv, argvlen);
        if (reply && conn->ctx->err == 0) {
            redis_pool_checkin(rc, conn);
            return reply;
        }
        if (reply) {
            freeReplyObject(reply);
        }
        int err = conn->ctx ? conn->ctx->err : 0;
        redis_conn_free(conn);

        if (allow_retry && attempt == 0 &&
            (err == REDIS_ERR_IO || err == REDIS_ERR_EOF || err == 0)) {
            continue;
        }
        pthread_mutex_lock(&rc->mu);
        corm_redis_cb_on_failure(&rc->cb, redis_now_ms());
        pthread_mutex_unlock(&rc->mu);
        if (out_err) {
            *out_err = CORM_ERR_CONN;
        }
        break;
    }
    return NULL;
}

static corm_err_t
rc_get(void* impl, const char* key, void** out_data, size_t* out_len)
{
    redis_cache_impl_t* rc = (redis_cache_impl_t*)impl;
    char                rkey[512];
    corm_err_t          kerr = corm_redis_format_ns_key(
        rc->key_prefix, redis_classify_kv_kind(key), key, rkey, sizeof(rkey));
    if (kerr != CORM_OK) {
        return kerr;
    }
    const char*  argv[2] = {"GET", rkey};
    const size_t lens[2] = {3, strlen(rkey)};

    corm_err_t  cerr = CORM_OK;
    redisReply* r = redis_exec_argv(rc, 2, argv, lens, true, &cerr);
    if (!r) {
        return cerr != CORM_OK ? cerr : CORM_ERR_CONN;
    }
    if (r->type == REDIS_REPLY_NIL) {
        freeReplyObject(r);
        return CORM_ERR_NOTFOUND;
    }
    if (r->type != REDIS_REPLY_STRING) {
        freeReplyObject(r);
        return CORM_ERR_BACKEND;
    }
    void* copy = corm_malloc(r->len > 0 ? r->len : 1);
    if (!copy) {
        freeReplyObject(r);
        return CORM_ERR_NOMEM;
    }
    if (r->len > 0) {
        memcpy(copy, r->str, r->len);
    }
    *out_data = copy;
    *out_len = r->len;
    freeReplyObject(r);
    return CORM_OK;
}

static corm_err_t
rc_set(void* impl, const char* key, const void* data, size_t len, int64_t ttl_ms)
{
    redis_cache_impl_t* rc = (redis_cache_impl_t*)impl;
    char                rkey[512];
    corm_err_t          kerr = corm_redis_format_ns_key(
        rc->key_prefix, redis_classify_kv_kind(key), key, rkey, sizeof(rkey));
    if (kerr != CORM_OK) {
        return kerr;
    }
    char        px_buf[32];
    const char* argv[5];
    size_t      lens[5];
    int         argc = 3;

    argv[0] = "SET";
    lens[0] = 3;
    argv[1] = rkey;
    lens[1] = strlen(rkey);
    argv[2] = len > 0 ? (const char*)data : "";
    lens[2] = len;

    if (ttl_ms > 0) {
        snprintf(px_buf, sizeof(px_buf), "%" PRId64, ttl_ms);
        argv[3] = "PX";
        lens[3] = 2;
        argv[4] = px_buf;
        lens[4] = strlen(px_buf);
        argc = 5;
    }

    corm_err_t  cerr = CORM_OK;
    redisReply* r = redis_exec_argv(rc, argc, argv, lens, false, &cerr);
    if (!r) {
        return cerr != CORM_OK ? cerr : CORM_ERR_CONN;
    }
    bool ok = (r->type == REDIS_REPLY_STATUS && r->str && strcmp(r->str, "OK") == 0);
    freeReplyObject(r);
    return ok ? CORM_OK : CORM_ERR_BACKEND;
}

static corm_err_t
rc_del(void* impl, const char* key)
{
    redis_cache_impl_t* rc = (redis_cache_impl_t*)impl;
    char                rkey[512];
    corm_err_t          kerr = corm_redis_format_ns_key(
        rc->key_prefix, redis_classify_kv_kind(key), key, rkey, sizeof(rkey));
    if (kerr != CORM_OK) {
        return kerr;
    }
    const char*  argv[2] = {"DEL", rkey};
    const size_t lens[2] = {3, strlen(rkey)};

    corm_err_t  cerr = CORM_OK;
    redisReply* r = redis_exec_argv(rc, 2, argv, lens, false, &cerr);
    if (!r) {
        return cerr != CORM_OK ? cerr : CORM_ERR_CONN;
    }
    bool ok = (r->type != REDIS_REPLY_ERROR);
    freeReplyObject(r);
    return ok ? CORM_OK : CORM_ERR_BACKEND;
}

static corm_err_t
rc_incr(void* impl, const char* key, int64_t* out_val)
{
    redis_cache_impl_t* rc = (redis_cache_impl_t*)impl;
    char                rkey[512];
    corm_err_t          kerr = corm_redis_format_ns_key(
        rc->key_prefix, redis_classify_kv_kind(key), key, rkey, sizeof(rkey));
    if (kerr != CORM_OK) {
        return kerr;
    }
    const char*  argv[2] = {"INCR", rkey};
    const size_t lens[2] = {4, strlen(rkey)};

    corm_err_t cerr = CORM_OK;
    /* Non-idempotent INCR must never auto-retry on transport error */
    redisReply* r = redis_exec_argv(rc, 2, argv, lens, false, &cerr);
    if (!r) {
        return cerr != CORM_OK ? cerr : CORM_ERR_CONN;
    }
    if (r->type != REDIS_REPLY_INTEGER) {
        freeReplyObject(r);
        return CORM_ERR_BACKEND;
    }
    if (out_val) {
        *out_val = (int64_t)r->integer;
    }
    freeReplyObject(r);
    return CORM_OK;
}

static corm_err_t
rc_lock_acquire(void* impl, const char* key, const char* token, int64_t ttl_ms, uint64_t* out_fence)
{
    static const char* lua = "if redis.call('SET', KEYS[1], ARGV[1], 'NX', 'PX', ARGV[2]) then "
                             "return redis.call('INCR', KEYS[2]) else return 0 end";
    if (out_fence) {
        *out_fence = 0;
    }
    redis_cache_impl_t* rc = (redis_cache_impl_t*)impl;
    char                rkey[512];
    corm_err_t kerr = corm_redis_format_ns_key(rc->key_prefix, "lock", key, rkey, sizeof(rkey));
    if (kerr != CORM_OK) {
        return kerr;
    }
    char fkey[512];
    kerr = corm_redis_format_ns_key(rc->key_prefix, "fence", key, fkey, sizeof(fkey));
    if (kerr != CORM_OK) {
        return kerr;
    }
    char px_buf[32];
    snprintf(px_buf, sizeof(px_buf), "%" PRId64, ttl_ms);
    const char*  argv[7] = {"EVAL", lua, "2", rkey, fkey, token, px_buf};
    const size_t lens[7] = {
        4, strlen(lua), 1, strlen(rkey), strlen(fkey), strlen(token), strlen(px_buf)};

    corm_err_t cerr = CORM_OK;
    /* Non-idempotent SET NX PX + INCR must never auto-retry on transport error */
    redisReply* r = redis_exec_argv(rc, 7, argv, lens, false, &cerr);
    if (!r) {
        return cerr != CORM_OK ? cerr : CORM_ERR_CONN;
    }
    corm_err_t res = CORM_ERR_BACKEND;
    if (r->type == REDIS_REPLY_INTEGER) {
        if (r->integer > 0) {
            if (out_fence) {
                *out_fence = (uint64_t)r->integer;
            }
            res = CORM_OK;
        } else {
            res = CORM_ERR_LOCK;
        }
    }
    freeReplyObject(r);
    return res;
}

static corm_err_t
rc_lock_release(void* impl, const char* key, const char* token)
{
    static const char*  lua = "if redis.call('get', KEYS[1]) == ARGV[1] then return "
                              "redis.call('del', KEYS[1]) else return 0 end";
    redis_cache_impl_t* rc = (redis_cache_impl_t*)impl;
    char                rkey[512];
    corm_err_t kerr = corm_redis_format_ns_key(rc->key_prefix, "lock", key, rkey, sizeof(rkey));
    if (kerr != CORM_OK) {
        return kerr;
    }
    const char*  argv[5] = {"EVAL", lua, "1", rkey, token};
    const size_t lens[5] = {4, strlen(lua), 1, strlen(rkey), strlen(token)};

    corm_err_t  cerr = CORM_OK;
    redisReply* r = redis_exec_argv(rc, 5, argv, lens, false, &cerr);
    if (!r) {
        return cerr != CORM_OK ? cerr : CORM_ERR_CONN;
    }
    corm_err_t res = CORM_ERR_BACKEND;
    if (r->type == REDIS_REPLY_INTEGER) {
        res = (r->integer == 1) ? CORM_OK : CORM_ERR_LOCK;
    }
    freeReplyObject(r);
    return res;
}

static corm_err_t
rc_lock_renew(void* impl, const char* key, const char* token, int64_t ttl_ms)
{
    static const char*  lua = "if redis.call('get', KEYS[1]) == ARGV[1] then return "
                              "redis.call('pexpire', KEYS[1], ARGV[2]) else return 0 end";
    redis_cache_impl_t* rc = (redis_cache_impl_t*)impl;
    char                rkey[512];
    corm_err_t kerr = corm_redis_format_ns_key(rc->key_prefix, "lock", key, rkey, sizeof(rkey));
    if (kerr != CORM_OK) {
        return kerr;
    }
    char px_buf[32];
    snprintf(px_buf, sizeof(px_buf), "%" PRId64, ttl_ms);
    const char*  argv[6] = {"EVAL", lua, "1", rkey, token, px_buf};
    const size_t lens[6] = {4, strlen(lua), 1, strlen(rkey), strlen(token), strlen(px_buf)};

    corm_err_t  cerr = CORM_OK;
    redisReply* r = redis_exec_argv(rc, 6, argv, lens, false, &cerr);
    if (!r) {
        return cerr != CORM_OK ? cerr : CORM_ERR_CONN;
    }
    corm_err_t res = CORM_ERR_BACKEND;
    if (r->type == REDIS_REPLY_INTEGER) {
        res = (r->integer == 1) ? CORM_OK : CORM_ERR_LOCK;
    }
    freeReplyObject(r);
    return res;
}

static corm_err_t
rc_ping(void* impl)
{
    redis_cache_impl_t* rc = (redis_cache_impl_t*)impl;
    const char*         argv[1] = {"PING"};
    const size_t        lens[1] = {4};

    corm_err_t  cerr = CORM_OK;
    redisReply* r = redis_exec_argv(rc, 1, argv, lens, true, &cerr);
    if (!r) {
        return cerr != CORM_OK ? cerr : CORM_ERR_CONN;
    }
    bool ok = (r->type != REDIS_REPLY_ERROR);
    freeReplyObject(r);
    return ok ? CORM_OK : CORM_ERR_BACKEND;
}

static void
rc_close(void* impl)
{
    redis_cache_impl_t* rc = (redis_cache_impl_t*)impl;
    if (!rc) {
        return;
    }
    pthread_mutex_lock(&rc->mu);
    redis_disconnect_all_locked(rc);
    pthread_mutex_unlock(&rc->mu);
    pthread_mutex_destroy(&rc->mu);
    corm_secure_zero(rc->user, sizeof(rc->user));
    corm_secure_zero(rc->pass, sizeof(rc->pass));
    corm_free(rc);
}

static const corm_cache_ops_t g_redis_cache_ops = {
    .struct_size = sizeof(corm_cache_ops_t),
    .abi_version = CORM_ABI_VERSION,
    .get = rc_get,
    .set = rc_set,
    .del = rc_del,
    .incr = rc_incr,
    .lock_acquire = rc_lock_acquire,
    .lock_release = rc_lock_release,
    .lock_renew = rc_lock_renew,
    .ping = rc_ping,
    .close = rc_close,
};

corm_err_t
corm_cache_redis_open(const char* dsn, corm_cache_t** out)
{
    if (!dsn || !out) {
        return CORM_ERR_NULL;
    }
    corm_cache_t* cache = (corm_cache_t*)corm_calloc(1, sizeof(corm_cache_t));
    if (!cache) {
        return CORM_ERR_NOMEM;
    }
    redis_cache_impl_t* rc = (redis_cache_impl_t*)corm_calloc(1, sizeof(redis_cache_impl_t));
    if (!rc) {
        corm_free(cache);
        return CORM_ERR_NOMEM;
    }
    pthread_mutex_init(&rc->mu, NULL);
    corm_redis_cb_init(&rc->cb);

    corm_err_t perr = redis_parse_dsn(dsn, rc);
    if (perr != CORM_OK) {
        pthread_mutex_destroy(&rc->mu);
        corm_secure_zero(rc->user, sizeof(rc->user));
        corm_secure_zero(rc->pass, sizeof(rc->pass));
        corm_free(rc);
        corm_free(cache);
        return perr;
    }

    redis_conn_t* initial = NULL;
    corm_err_t    cerr = redis_conn_connect(rc, &initial);
    if (cerr != CORM_OK) {
        pthread_mutex_destroy(&rc->mu);
        corm_secure_zero(rc->user, sizeof(rc->user));
        corm_secure_zero(rc->pass, sizeof(rc->pass));
        corm_free(rc);
        corm_free(cache);
        return cerr;
    }
    redis_pool_checkin(rc, initial);

    cache->name = "redis";
    cache->ops = &g_redis_cache_ops;
    cache->impl = rc;
    corm_cache_lifecycle_init(cache);
    *out = cache;
    return CORM_OK;
}

#else  /* CORM_HAVE_REDIS */

corm_err_t
corm_cache_redis_open(const char* dsn, corm_cache_t** out)
{
    (void)dsn;
    if (out) {
        *out = NULL;
    }
    return CORM_ERR_NOBACKEND;
}

#endif /* CORM_HAVE_REDIS */
