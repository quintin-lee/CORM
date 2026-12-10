#include "corm/cache.h"
#include "internal/corm_internal.h"
#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

corm_err_t
corm_redis_parse_dsn(const char* dsn, corm_redis_dsn_t* out)
{
    if (!dsn || !dsn[0] || !out) {
        return CORM_ERR_NULL;
    }
    snprintf(out->host, sizeof(out->host), "127.0.0.1");
    out->port = 6379;
    out->user[0] = '\0';
    out->pass[0] = '\0';
    out->db_index = 0;
    out->use_tls = false;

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

    /* Separate [user:pass@] before authority boundary ('/' or '?') */
    char* auth_end = corm_find_authority_end(buf);
    char* host_part = buf;
    char* at = corm_find_last_at_before(buf, auth_end);
    if (at) {
        *at = '\0';
        host_part = at + 1;
        char* colon = strchr(buf, ':');
        if (colon) {
            *colon = '\0';
            if (buf[0]) {
                if (corm_copy_field(out->user, sizeof(out->user), buf, strlen(buf)) != CORM_OK) {
                    rc = CORM_ERR_BOUNDS;
                    goto cleanup;
                }
            }
            if (corm_copy_field(out->pass, sizeof(out->pass), colon + 1, strlen(colon + 1)) !=
                CORM_OK) {
                rc = CORM_ERR_BOUNDS;
                goto cleanup;
            }
        } else if (buf[0]) {
            if (corm_copy_field(out->pass, sizeof(out->pass), buf, strlen(buf)) != CORM_OK) {
                rc = CORM_ERR_BOUNDS;
                goto cleanup;
            }
        }
    }

    /* Strip optional ?query before parsing /db */
    char* qmark = strchr(host_part, '?');
    if (qmark) {
        *qmark = '\0';
    }

    /* Separate /db suffix */
    char* slash = strchr(host_part, '/');
    if (slash) {
        *slash = '\0';
        if (slash[1] != '\0') {
            out->db_index = atoi(slash + 1);
            if (out->db_index < 0) {
                out->db_index = 0;
            }
        }
    }

    if (host_part[0]) {
        char* pcolon = strrchr(host_part, ':');
        if (pcolon) {
            *pcolon = '\0';
            int p = atoi(pcolon + 1);
            if (p > 0 && p <= 65535) {
                out->port = p;
            }
        }
        if (host_part[0]) {
            if (corm_copy_field(out->host, sizeof(out->host), host_part, strlen(host_part)) !=
                CORM_OK) {
                rc = CORM_ERR_BOUNDS;
                goto cleanup;
            }
        }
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

#ifdef CORM_HAVE_REDIS
#include <hiredis/hiredis.h>
#include <sys/time.h>

typedef struct {
    pthread_mutex_t mu;
    redisContext*   ctx;
    char            host[256];
    int             port;
    char            user[128];
    char            pass[128];
    int             db_index;
} redis_cache_impl_t;

static corm_err_t
redis_parse_dsn(const char* dsn, redis_cache_impl_t* rc)
{
    corm_redis_dsn_t parsed;
    corm_err_t       err = corm_redis_parse_dsn(dsn, &parsed);
    if (err != CORM_OK) {
        return err;
    }
    if (parsed.use_tls) {
        /* Fail closed instead of silently downgrading rediss:// to plaintext TCP. */
        corm_secure_zero(&parsed, sizeof(parsed));
        return CORM_ERR_UNSUPPORTED;
    }
    memcpy(rc->host, parsed.host, sizeof(rc->host));
    rc->port = parsed.port;
    memcpy(rc->user, parsed.user, sizeof(rc->user));
    memcpy(rc->pass, parsed.pass, sizeof(rc->pass));
    rc->db_index = parsed.db_index;
    corm_secure_zero(&parsed, sizeof(parsed));
    return CORM_OK;
}

static void
redis_disconnect_locked(redis_cache_impl_t* rc)
{
    if (rc && rc->ctx) {
        redisFree(rc->ctx);
        rc->ctx = NULL;
    }
}

static corm_err_t
redis_connect_ctx(redis_cache_impl_t* rc)
{
    redis_disconnect_locked(rc);
    struct timeval tv = {.tv_sec = 3, .tv_usec = 0};
    redisContext*  ctx = redisConnectWithTimeout(rc->host, rc->port, tv);
    if (!ctx || ctx->err) {
        if (ctx) {
            redisFree(ctx);
        }
        return CORM_ERR_CONN;
    }
    redisSetTimeout(ctx, tv);

    if (rc->pass[0]) {
        redisReply* r = rc->user[0]
                            ? (redisReply*)redisCommand(ctx, "AUTH %s %s", rc->user, rc->pass)
                            : (redisReply*)redisCommand(ctx, "AUTH %s", rc->pass);
        if (!r || r->type == REDIS_REPLY_ERROR) {
            if (r) {
                freeReplyObject(r);
            }
            redisFree(ctx);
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
            redisFree(ctx);
            return CORM_ERR_CONN;
        }
        freeReplyObject(r);
    }

    rc->ctx = ctx;
    return CORM_OK;
}

/* Executes an argv command under rc->mu; allows single reconnect only for idempotent ops. */
static redisReply*
redis_exec_argv(
    redis_cache_impl_t* rc, int argc, const char** argv, const size_t* argvlen, bool allow_retry)
{
    int max_attempts = allow_retry ? 2 : 1;
    for (int attempt = 0; attempt < max_attempts; attempt++) {
        if (!rc->ctx && redis_connect_ctx(rc) != CORM_OK) {
            return NULL;
        }
        redisReply* reply = (redisReply*)redisCommandArgv(rc->ctx, argc, argv, argvlen);
        if (reply) {
            if (rc->ctx->err != 0) {
                freeReplyObject(reply);
                redis_disconnect_locked(rc);
                return NULL;
            }
            return reply;
        }
        int err = rc->ctx ? rc->ctx->err : 0;
        redis_disconnect_locked(rc);
        if (allow_retry && attempt == 0 &&
            (err == REDIS_ERR_IO || err == REDIS_ERR_EOF || err == 0)) {
            if (redis_connect_ctx(rc) == CORM_OK) {
                continue;
            }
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
    corm_err_t          kerr = corm_redis_format_key("kv", key, rkey, sizeof(rkey));
    if (kerr != CORM_OK) {
        return kerr;
    }
    const char*  argv[2] = {"GET", rkey};
    const size_t lens[2] = {3, strlen(rkey)};

    pthread_mutex_lock(&rc->mu);
    redisReply* r = redis_exec_argv(rc, 2, argv, lens, true);
    if (!r) {
        pthread_mutex_unlock(&rc->mu);
        return CORM_ERR_CONN;
    }
    if (r->type == REDIS_REPLY_NIL) {
        freeReplyObject(r);
        pthread_mutex_unlock(&rc->mu);
        return CORM_ERR_NOTFOUND;
    }
    if (r->type != REDIS_REPLY_STRING) {
        freeReplyObject(r);
        pthread_mutex_unlock(&rc->mu);
        return CORM_ERR_BACKEND;
    }
    void* copy = corm_malloc(r->len > 0 ? r->len : 1);
    if (!copy) {
        freeReplyObject(r);
        pthread_mutex_unlock(&rc->mu);
        return CORM_ERR_NOMEM;
    }
    if (r->len > 0) {
        memcpy(copy, r->str, r->len);
    }
    *out_data = copy;
    *out_len = r->len;
    freeReplyObject(r);
    pthread_mutex_unlock(&rc->mu);
    return CORM_OK;
}

static corm_err_t
rc_set(void* impl, const char* key, const void* data, size_t len, int64_t ttl_ms)
{
    redis_cache_impl_t* rc = (redis_cache_impl_t*)impl;
    char                rkey[512];
    corm_err_t          kerr = corm_redis_format_key("kv", key, rkey, sizeof(rkey));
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

    pthread_mutex_lock(&rc->mu);
    redisReply* r = redis_exec_argv(rc, argc, argv, lens, true);
    if (!r) {
        pthread_mutex_unlock(&rc->mu);
        return CORM_ERR_CONN;
    }
    bool ok = (r->type == REDIS_REPLY_STATUS && r->str && strcmp(r->str, "OK") == 0);
    freeReplyObject(r);
    pthread_mutex_unlock(&rc->mu);
    return ok ? CORM_OK : CORM_ERR_BACKEND;
}

static corm_err_t
rc_del(void* impl, const char* key)
{
    redis_cache_impl_t* rc = (redis_cache_impl_t*)impl;
    char                rkey[512];
    corm_err_t          kerr = corm_redis_format_key("kv", key, rkey, sizeof(rkey));
    if (kerr != CORM_OK) {
        return kerr;
    }
    const char*  argv[2] = {"DEL", rkey};
    const size_t lens[2] = {3, strlen(rkey)};

    pthread_mutex_lock(&rc->mu);
    redisReply* r = redis_exec_argv(rc, 2, argv, lens, true);
    if (!r) {
        pthread_mutex_unlock(&rc->mu);
        return CORM_ERR_CONN;
    }
    bool ok = (r->type != REDIS_REPLY_ERROR);
    freeReplyObject(r);
    pthread_mutex_unlock(&rc->mu);
    return ok ? CORM_OK : CORM_ERR_BACKEND;
}

static corm_err_t
rc_incr(void* impl, const char* key, int64_t* out_val)
{
    redis_cache_impl_t* rc = (redis_cache_impl_t*)impl;
    char                rkey[512];
    corm_err_t          kerr = corm_redis_format_key("kv", key, rkey, sizeof(rkey));
    if (kerr != CORM_OK) {
        return kerr;
    }
    const char*  argv[2] = {"INCR", rkey};
    const size_t lens[2] = {4, strlen(rkey)};

    pthread_mutex_lock(&rc->mu);
    /* Non-idempotent INCR must never auto-retry on transport error */
    redisReply* r = redis_exec_argv(rc, 2, argv, lens, false);
    if (!r) {
        pthread_mutex_unlock(&rc->mu);
        return CORM_ERR_CONN;
    }
    if (r->type != REDIS_REPLY_INTEGER) {
        freeReplyObject(r);
        pthread_mutex_unlock(&rc->mu);
        return CORM_ERR_BACKEND;
    }
    if (out_val) {
        *out_val = (int64_t)r->integer;
    }
    freeReplyObject(r);
    pthread_mutex_unlock(&rc->mu);
    return CORM_OK;
}

static corm_err_t
rc_lock_acquire(void* impl, const char* key, const char* token, int64_t ttl_ms)
{
    redis_cache_impl_t* rc = (redis_cache_impl_t*)impl;
    char                rkey[512];
    corm_err_t          kerr = corm_redis_format_key("lock", key, rkey, sizeof(rkey));
    if (kerr != CORM_OK) {
        return kerr;
    }
    char px_buf[32];
    snprintf(px_buf, sizeof(px_buf), "%" PRId64, ttl_ms);
    const char*  argv[6] = {"SET", rkey, token, "NX", "PX", px_buf};
    const size_t lens[6] = {3, strlen(rkey), strlen(token), 2, 2, strlen(px_buf)};

    pthread_mutex_lock(&rc->mu);
    /* Non-idempotent SET NX PX must never auto-retry on transport error */
    redisReply* r = redis_exec_argv(rc, 6, argv, lens, false);
    if (!r) {
        pthread_mutex_unlock(&rc->mu);
        return CORM_ERR_CONN;
    }
    corm_err_t res = CORM_ERR_BACKEND;
    if (r->type == REDIS_REPLY_STATUS && r->str && strcmp(r->str, "OK") == 0) {
        res = CORM_OK;
    } else if (r->type == REDIS_REPLY_NIL) {
        res = CORM_ERR_LOCK;
    }
    freeReplyObject(r);
    pthread_mutex_unlock(&rc->mu);
    return res;
}

static corm_err_t
rc_lock_release(void* impl, const char* key, const char* token)
{
    static const char*  lua = "if redis.call('get', KEYS[1]) == ARGV[1] then return "
                              "redis.call('del', KEYS[1]) else return 0 end";
    redis_cache_impl_t* rc = (redis_cache_impl_t*)impl;
    char                rkey[512];
    corm_err_t          kerr = corm_redis_format_key("lock", key, rkey, sizeof(rkey));
    if (kerr != CORM_OK) {
        return kerr;
    }
    const char*  argv[5] = {"EVAL", lua, "1", rkey, token};
    const size_t lens[5] = {4, strlen(lua), 1, strlen(rkey), strlen(token)};

    pthread_mutex_lock(&rc->mu);
    redisReply* r = redis_exec_argv(rc, 5, argv, lens, false);
    if (!r) {
        pthread_mutex_unlock(&rc->mu);
        return CORM_ERR_CONN;
    }
    corm_err_t res = (r->type == REDIS_REPLY_INTEGER && r->integer == 1) ? CORM_OK : CORM_ERR_LOCK;
    freeReplyObject(r);
    pthread_mutex_unlock(&rc->mu);
    return res;
}

static corm_err_t
rc_lock_renew(void* impl, const char* key, const char* token, int64_t ttl_ms)
{
    static const char*  lua = "if redis.call('get', KEYS[1]) == ARGV[1] then return "
                              "redis.call('pexpire', KEYS[1], ARGV[2]) else return 0 end";
    redis_cache_impl_t* rc = (redis_cache_impl_t*)impl;
    char                rkey[512];
    corm_err_t          kerr = corm_redis_format_key("lock", key, rkey, sizeof(rkey));
    if (kerr != CORM_OK) {
        return kerr;
    }
    char px_buf[32];
    snprintf(px_buf, sizeof(px_buf), "%" PRId64, ttl_ms);
    const char*  argv[6] = {"EVAL", lua, "1", rkey, token, px_buf};
    const size_t lens[6] = {4, strlen(lua), 1, strlen(rkey), strlen(token), strlen(px_buf)};

    pthread_mutex_lock(&rc->mu);
    redisReply* r = redis_exec_argv(rc, 6, argv, lens, false);
    if (!r) {
        pthread_mutex_unlock(&rc->mu);
        return CORM_ERR_CONN;
    }
    corm_err_t res = (r->type == REDIS_REPLY_INTEGER && r->integer == 1) ? CORM_OK : CORM_ERR_LOCK;
    freeReplyObject(r);
    pthread_mutex_unlock(&rc->mu);
    return res;
}

static corm_err_t
rc_ping(void* impl)
{
    redis_cache_impl_t* rc = (redis_cache_impl_t*)impl;
    const char*         argv[1] = {"PING"};
    const size_t        lens[1] = {4};

    pthread_mutex_lock(&rc->mu);
    redisReply* r = redis_exec_argv(rc, 1, argv, lens, true);
    if (!r) {
        pthread_mutex_unlock(&rc->mu);
        return CORM_ERR_CONN;
    }
    bool ok = (r->type != REDIS_REPLY_ERROR);
    freeReplyObject(r);
    pthread_mutex_unlock(&rc->mu);
    return ok ? CORM_OK : CORM_ERR_CONN;
}

static void
rc_close(void* impl)
{
    redis_cache_impl_t* rc = (redis_cache_impl_t*)impl;
    if (!rc) {
        return;
    }
    pthread_mutex_lock(&rc->mu);
    redis_disconnect_locked(rc);
    pthread_mutex_unlock(&rc->mu);
    pthread_mutex_destroy(&rc->mu);
    corm_secure_zero(rc->user, sizeof(rc->user));
    corm_secure_zero(rc->pass, sizeof(rc->pass));
    corm_free(rc);
}

static const corm_cache_ops_t g_redis_cache_ops = {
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

    corm_err_t perr = redis_parse_dsn(dsn, rc);
    if (perr != CORM_OK) {
        pthread_mutex_destroy(&rc->mu);
        corm_secure_zero(rc->user, sizeof(rc->user));
        corm_secure_zero(rc->pass, sizeof(rc->pass));
        corm_free(rc);
        corm_free(cache);
        return perr;
    }

    corm_err_t cerr = redis_connect_ctx(rc);
    if (cerr != CORM_OK) {
        pthread_mutex_destroy(&rc->mu);
        corm_secure_zero(rc->user, sizeof(rc->user));
        corm_secure_zero(rc->pass, sizeof(rc->pass));
        corm_free(rc);
        corm_free(cache);
        return cerr;
    }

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
