/**
 * @file cache.c
 * @brief Cache facade, read-through query caching, tx dirty-table tracking, and invalidation.
 */
#include "corm/cache.h"
#include "internal/corm_internal.h"
#include "cache_internal.h"
#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __linux__
#include <sys/random.h>
#endif
#include <time.h>
#include <unistd.h>

/* ── Shared cache time, TTL, and constant-time comparison helpers ── */

int64_t
corm_cache_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + (int64_t)(ts.tv_nsec / 1000000);
}

int64_t
corm_cache_add_ttl_ms(int64_t now, int64_t ttl_ms)
{
    if (ttl_ms <= 0) {
        return 0;
    }
    if (now > 0 && ttl_ms > INT64_MAX - now) {
        return INT64_MAX;
    }
    return now + ttl_ms;
}

bool
corm_cache_consttime_str_eq(const char* a, const char* b)
{
    if (!a || !b) {
        return false;
    }
    size_t alen = strlen(a);
    size_t blen = strlen(b);
    if (alen != blen) {
        return false;
    }
    volatile unsigned char diff = 0;
    for (size_t i = 0; i < alen; i++) {
        diff |= (unsigned char)(a[i] ^ b[i]);
    }
    return diff == 0;
}

static bool
is_valid_cache_prefix(const char* pfx)
{
    if (!pfx || !pfx[0]) {
        return false;
    }
    size_t n = 0;
    for (const char* p = pfx; *p; p++, n++) {
        unsigned char c = (unsigned char)*p;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '_' || c == '-' || c == '.')) {
            return false;
        }
    }
    return n > 0 && n < 64;
}

/* ── Lock token generator (128-bit CSPRNG hex, fail-closed) ── */

static bool
generate_lock_token(char out[64])
{
    uint8_t bytes[16];
    size_t  filled = 0;

#ifdef __linux__
    while (filled < sizeof(bytes)) {
        ssize_t n = getrandom(bytes + filled, sizeof(bytes) - filled, 0);
        if (n > 0) {
            filled += (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && errno == ENOSYS) {
            break;
        } else {
            return false;
        }
    }
#endif

    if (filled < sizeof(bytes)) {
        FILE* fp = fopen("/dev/urandom", "rb");
        if (!fp) {
            return false;
        }
        size_t nr = fread(bytes + filled, 1, sizeof(bytes) - filled, fp);
        fclose(fp);
        filled += nr;
    }
    if (filled != sizeof(bytes)) {
        return false;
    }

    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 16; i++) {
        out[i * 2] = hex[(bytes[i] >> 4) & 0xF];
        out[i * 2 + 1] = hex[bytes[i] & 0xF];
    }
    out[32] = '\0';
    return true;
}

/* ── Cache Handle Lifecycle Management ── */

void
corm_cache_lifecycle_init(corm_cache_t* cache)
{
    if (!cache || cache->life_init) {
        return;
    }
    pthread_mutex_init(&cache->life_mu, NULL);
    pthread_cond_init(&cache->life_cond, NULL);
    cache->inflight = 0;
    cache->closing = false;
    cache->life_init = true;
}

static bool
cache_retain(corm_cache_t* cache)
{
    if (!cache || !cache->ops) {
        return false;
    }
    if (!cache->life_init) {
        return true; /* Caller/stack-allocated mock handle */
    }
    pthread_mutex_lock(&cache->life_mu);
    bool ok = !cache->closing;
    if (ok) {
        cache->inflight++;
    }
    pthread_mutex_unlock(&cache->life_mu);
    return ok;
}

static void
cache_release(corm_cache_t* cache)
{
    if (!cache || !cache->life_init) {
        return;
    }
    pthread_mutex_lock(&cache->life_mu);
    cache->inflight--;
    if (cache->inflight == 0 && cache->closing) {
        pthread_cond_broadcast(&cache->life_cond);
    }
    pthread_mutex_unlock(&cache->life_mu);
}

/* ── Public Cache & Lock Wrapper API ── */

void
corm_cache_config_init(corm_cache_config_t* cfg)
{
    if (!cfg) {
        return;
    }
    corm_cache_config_t def = CORM_CACHE_DEFAULT_CONFIG;
    *cfg = def;
}

corm_err_t
corm_cache_custom_open(const char*             name,
                       const corm_cache_ops_t* ops,
                       void*                   impl,
                       corm_cache_t**          out)
{
    if (!ops || !out) {
        return CORM_ERR_NULL;
    }
    if (ops->struct_size < sizeof(size_t)) {
        return CORM_ERR_MISMATCH;
    }
    if (ops->abi_version != 0 && ops->abi_version != CORM_ABI_VERSION) {
        return CORM_ERR_MISMATCH;
    }
    corm_cache_t* c = (corm_cache_t*)corm_calloc(1, sizeof(corm_cache_t));
    if (!c) {
        return CORM_ERR_NOMEM;
    }
    size_t copy_sz =
        ops->struct_size < sizeof(c->ops_copy) ? ops->struct_size : sizeof(c->ops_copy);
    memcpy(&c->ops_copy, ops, copy_sz);
    c->ops_copy.struct_size = sizeof(c->ops_copy);
    c->ops_copy.abi_version = CORM_ABI_VERSION;
    c->name = name ? name : "custom";
    c->ops = &c->ops_copy;
    c->impl = impl;
    c->owns_ops = true;
    corm_cache_lifecycle_init(c);
    *out = c;
    return CORM_OK;
}

corm_err_t
corm_cache_ping(corm_cache_t* cache)
{
    if (!cache || !cache->ops || !cache->ops->ping) {
        return CORM_ERR_NULL;
    }
    if (!cache_retain(cache)) {
        return CORM_ERR_CLOSED;
    }
    corm_err_t err = cache->ops->ping(cache->impl);
    cache_release(cache);
    return err;
}

void
corm_cache_close(corm_cache_t* cache)
{
    if (!cache) {
        return;
    }
    if (cache->life_init) {
        pthread_mutex_lock(&cache->life_mu);
        cache->closing = true;
        while (cache->inflight > 0) {
            pthread_cond_wait(&cache->life_cond, &cache->life_mu);
        }
        pthread_mutex_unlock(&cache->life_mu);
        pthread_mutex_destroy(&cache->life_mu);
        pthread_cond_destroy(&cache->life_cond);
        cache->life_init = false;
    }
    if (cache->ops && cache->ops->close && cache->impl) {
        cache->ops->close(cache->impl);
    }
    corm_free(cache);
}

corm_err_t
corm_cache_get(corm_cache_t* cache, const char* key, void** out_data, size_t* out_len)
{
    if (!cache || !cache->ops || !cache->ops->get || !key || !out_data || !out_len) {
        return CORM_ERR_NULL;
    }
    *out_data = NULL;
    *out_len = 0;
    if (!cache_retain(cache)) {
        return CORM_ERR_CLOSED;
    }
    corm_err_t err = cache->ops->get(cache->impl, key, out_data, out_len);
    cache_release(cache);
    return err;
}

corm_err_t
corm_cache_set(corm_cache_t* cache, const char* key, const void* data, size_t len, int64_t ttl_ms)
{
    if (!cache || !cache->ops || !cache->ops->set || !key || (len > 0 && !data)) {
        return CORM_ERR_NULL;
    }
    if (!cache_retain(cache)) {
        return CORM_ERR_CLOSED;
    }
    corm_err_t err = cache->ops->set(cache->impl, key, data, len, ttl_ms);
    cache_release(cache);
    return err;
}

corm_err_t
corm_cache_del(corm_cache_t* cache, const char* key)
{
    if (!cache || !cache->ops || !cache->ops->del || !key) {
        return CORM_ERR_NULL;
    }
    if (!cache_retain(cache)) {
        return CORM_ERR_CLOSED;
    }
    corm_err_t err = cache->ops->del(cache->impl, key);
    cache_release(cache);
    return err;
}

corm_err_t
corm_cache_incr(corm_cache_t* cache, const char* key, int64_t* out_val)
{
    if (!cache || !cache->ops || !key) {
        return CORM_ERR_NULL;
    }
    if (!key[0]) {
        return CORM_ERR_BOUNDS;
    }
    if (!cache->ops->incr) {
        return CORM_ERR_UNSUPPORTED;
    }
    if (!cache_retain(cache)) {
        return CORM_ERR_CLOSED;
    }
    corm_err_t err = cache->ops->incr(cache->impl, key, out_val);
    cache_release(cache);
    return err;
}

corm_err_t
corm_lock_acquire(corm_cache_t*      cache,
                  const char*        key,
                  int64_t            ttl_ms,
                  corm_lock_token_t* out_token)
{
    if (out_token) {
        memset(out_token, 0, sizeof(*out_token));
    }
    if (!cache || !cache->ops || !cache->ops->lock_acquire || !key || !key[0] || !out_token) {
        return CORM_ERR_NULL;
    }
    if (strlen(key) >= sizeof(out_token->key)) {
        return CORM_ERR_BOUNDS;
    }
    if (!cache_retain(cache)) {
        return CORM_ERR_CLOSED;
    }
    int64_t lease = ttl_ms > 0 ? ttl_ms : 10000;
    char    tok[64];
    if (!generate_lock_token(tok)) {
        cache_release(cache);
        return CORM_ERR_GENERIC;
    }
    uint64_t   fence = 0;
    corm_err_t err = cache->ops->lock_acquire(cache->impl, key, tok, lease, &fence);
    if (err == CORM_OK) {
        snprintf(out_token->key, sizeof(out_token->key), "%s", key);
        snprintf(out_token->token, sizeof(out_token->token), "%s", tok);
        out_token->acquired_at_ms = corm_cache_now_ms();
        out_token->lease_ms = lease;
        out_token->fencing_token = fence;
    } else if (err == CORM_ERR_CONN || err == CORM_ERR_TIMEOUT) {
        /* Preserve key/token so caller can release a lock that may have committed on timeout */
        snprintf(out_token->key, sizeof(out_token->key), "%s", key);
        snprintf(out_token->token, sizeof(out_token->token), "%s", tok);
        out_token->acquired_at_ms = 0;
        out_token->lease_ms = lease;
        out_token->fencing_token = 0;
    }
    cache_release(cache);
    return err;
}

corm_err_t
corm_lock_release(corm_cache_t* cache, const corm_lock_token_t* token)
{
    if (!cache || !cache->ops || !cache->ops->lock_release || !token || !token->key[0] ||
        !token->token[0]) {
        return CORM_ERR_NULL;
    }
    if (!cache_retain(cache)) {
        return CORM_ERR_CLOSED;
    }
    corm_err_t err = cache->ops->lock_release(cache->impl, token->key, token->token);
    cache_release(cache);
    return err;
}

corm_err_t
corm_lock_renew(corm_cache_t* cache, corm_lock_token_t* token, int64_t ttl_ms)
{
    if (!cache || !cache->ops || !cache->ops->lock_renew || !token || !token->key[0] ||
        !token->token[0]) {
        return CORM_ERR_NULL;
    }
    if (!cache_retain(cache)) {
        return CORM_ERR_CLOSED;
    }
    int64_t    lease = ttl_ms > 0 ? ttl_ms : 10000;
    corm_err_t err = cache->ops->lock_renew(cache->impl, token->key, token->token, lease);
    if (err == CORM_OK) {
        token->acquired_at_ms = corm_cache_now_ms();
        token->lease_ms = lease;
    }
    cache_release(cache);
    return err;
}

int64_t
corm_lock_remaining_ms(const corm_lock_token_t* token)
{
    if (!token || token->acquired_at_ms <= 0 || token->lease_ms <= 0) {
        return 0;
    }
    int64_t now = corm_cache_now_ms();
    if (now < token->acquired_at_ms) {
        return token->lease_ms;
    }
    int64_t elapsed = now - token->acquired_at_ms;
    return (elapsed < token->lease_ms) ? (token->lease_ms - elapsed) : 0;
}

/* ── Table Versioning & Query Cache Key Helpers ── */

static corm_err_t
format_ver_key_prefix(const char* prefix, const char* table_name, char* buf, size_t bufsz)
{
    char tbl_hex[65];
    corm_cache_hash_table_sha256(table_name, tbl_hex);
    int n = snprintf(buf, bufsz, "%s:ver:%s", prefix, tbl_hex);
    if (n < 0 || (size_t)n >= bufsz) {
        return CORM_ERR_BOUNDS;
    }
    return CORM_OK;
}

static corm_err_t
read_table_version(
    corm_cache_t* c, const char* prefix, const char* table_name, char* ver_str, size_t ver_sz)
{
    if (!c || !c->ops || !c->ops->get || !ver_str || ver_sz < 2) {
        return CORM_ERR_NULL;
    }
    char       ver_key[256];
    corm_err_t kerr = format_ver_key_prefix(prefix, table_name, ver_key, sizeof(ver_key));
    if (kerr != CORM_OK) {
        return kerr;
    }

    void*      vdata = NULL;
    size_t     vlen = 0;
    corm_err_t verr = c->ops->get(c->impl, ver_key, &vdata, &vlen);
    if (verr == CORM_OK && vdata && vlen > 0 && vlen < ver_sz) {
        memcpy(ver_str, vdata, vlen);
        ver_str[vlen] = '\0';
        corm_free(vdata);
        return CORM_OK;
    }
    corm_free(vdata);
    if (verr == CORM_ERR_NOTFOUND) {
        snprintf(ver_str, ver_sz, "0");
        return CORM_OK;
    }
    if (verr == CORM_OK) {
        return CORM_ERR_BOUNDS;
    }
    return verr;
}

static corm_err_t
build_query_cache_key_with(const corm_t*       db,
                           corm_cache_t*       c,
                           const char*         prefix,
                           const corm_query_t* q,
                           const char*         ver_override,
                           char*               ver_out,
                           size_t              ver_out_sz,
                           char*               key_buf,
                           size_t              key_bufsz)
{
    const char* eff_table = corm_query_effective_table(q);
    char        tbl_hex[65];
    corm_cache_hash_table_sha256(eff_table, tbl_hex);

    char ver_str[32] = "0";
    if (ver_override && ver_override[0]) {
        int vn = snprintf(ver_str, sizeof(ver_str), "%s", ver_override);
        if (vn < 0 || (size_t)vn >= sizeof(ver_str)) {
            return CORM_ERR_BOUNDS;
        }
    } else {
        corm_err_t verr = read_table_version(c, prefix, eff_table, ver_str, sizeof(ver_str));
        if (verr != CORM_OK) {
            return verr;
        }
    }

    if (ver_out && ver_out_sz > 0) {
        int vn = snprintf(ver_out, ver_out_sz, "%s", ver_str);
        if (vn < 0 || (size_t)vn >= ver_out_sz) {
            return CORM_ERR_BOUNDS;
        }
    }

    char qhex[65];
    if (!corm_cache_hash_query_sha256(db, q, qhex)) {
        return CORM_ERR_BOUNDS;
    }
    int n = snprintf(key_buf, key_bufsz, "%s:q:%s:v%s:%s", prefix, tbl_hex, ver_str, qhex);
    if (n < 0 || (size_t)n >= key_bufsz) {
        return CORM_ERR_BOUNDS;
    }
    return CORM_OK;
}

static corm_err_t
cache_invalidate_with_snapshot(corm_cache_t* c,
                               const char*   prefix,
                               bool          fail_open,
                               const char*   table_name)
{
    if (!c || !c->ops || !c->ops->incr) {
        return CORM_OK;
    }
    char ver_key[256];
    if (format_ver_key_prefix(prefix, table_name, ver_key, sizeof(ver_key)) != CORM_OK) {
        return CORM_ERR_BOUNDS;
    }
    int64_t    ver = 0;
    corm_err_t err = c->ops->incr(c->impl, ver_key, &ver);
    if (err != CORM_OK && fail_open) {
        return CORM_OK;
    }
    return err;
}

/* ── DB Attachment & Lifecycle Hooks ── */

corm_err_t
corm_attach_cache(corm_t* db, corm_cache_t* cache, const corm_cache_config_t* cfg)
{
    if (!db || !cache || !cache->ops) {
        return CORM_ERR_NULL;
    }
    corm_cache_config_t local_cfg = CORM_CACHE_DEFAULT_CONFIG;
    if (cfg) {
        if (cfg->struct_size < sizeof(size_t)) {
            return CORM_ERR_MISMATCH;
        }
        size_t copy_sz =
            cfg->struct_size < sizeof(local_cfg) ? cfg->struct_size : sizeof(local_cfg);
        memcpy(&local_cfg, cfg, copy_sz);
        local_cfg.struct_size = sizeof(local_cfg);
    }
    const char* pfx =
        (local_cfg.key_prefix && local_cfg.key_prefix[0]) ? local_cfg.key_prefix : "corm";
    if (strlen(pfx) >= sizeof(db->cache_prefix)) {
        return CORM_ERR_BOUNDS;
    }
    if (!is_valid_cache_prefix(pfx)) {
        return CORM_ERR_TYPE;
    }
    pthread_mutex_lock(&db->backend_lock);
    db->cache = cache;
    db->cache_cfg = local_cfg;
    if (db->cache_cfg.default_ttl_ms <= 0) {
        db->cache_cfg.default_ttl_ms = 60000;
    }
    if (db->cache_cfg.lock_ttl_ms <= 0) {
        db->cache_cfg.lock_ttl_ms = 10000;
    }
    snprintf(db->cache_prefix, sizeof(db->cache_prefix), "%s", pfx);
    pthread_mutex_unlock(&db->backend_lock);
    return CORM_OK;
}

void
corm_detach_cache(corm_t* db)
{
    if (!db) {
        return;
    }
    pthread_mutex_lock(&db->backend_lock);
    db->cache = NULL;
    corm_cache_on_tx_rollback(db);
    pthread_mutex_unlock(&db->backend_lock);
}

corm_err_t
corm_cache_invalidate_table(corm_t* db, const char* table_name)
{
    if (!db || !table_name) {
        return CORM_ERR_NULL;
    }
    pthread_mutex_lock(&db->backend_lock);
    corm_cache_t* c = db->cache;
    bool          fail_open = db->cache_cfg.fail_open;
    char          prefix[64];
    memcpy(prefix, db->cache_prefix, sizeof(prefix));
    bool retained = cache_retain(c);
    pthread_mutex_unlock(&db->backend_lock);

    if (!retained) {
        return CORM_OK;
    }
    corm_err_t err = cache_invalidate_with_snapshot(c, prefix, fail_open, table_name);
    cache_release(c);
    return err;
}

static int
ascii_tolower_ch(unsigned char c)
{
    return (c >= 'A' && c <= 'Z') ? (c + ('a' - 'A')) : c;
}

static bool
is_sql_word_ch(unsigned char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

bool
corm_contains_subquery_ci(const char* s)
{
    if (!s) {
        return false;
    }
    bool in_sq = false;
    for (size_t i = 0; s[i]; i++) {
        unsigned char c = (unsigned char)s[i];
        if (in_sq) {
            if (c == '\'' && s[i + 1] == '\'') {
                i++;
            } else if (c == '\'') {
                in_sq = false;
            }
            continue;
        }
        if (c == '\'') {
            in_sq = true;
            continue;
        }
        if (i == 0 || !is_sql_word_ch((unsigned char)s[i - 1])) {
            int lc = ascii_tolower_ch(c);
            if (lc == 's') {
                const char* kw = "select";
                size_t      k = 0;
                while (kw[k] && s[i + k] && ascii_tolower_ch((unsigned char)s[i + k]) == kw[k]) {
                    k++;
                }
                if (k == 6 && !is_sql_word_ch((unsigned char)s[i + 6])) {
                    return true;
                }
            } else if (lc == 'j') {
                const char* kw = "join";
                size_t      k = 0;
                while (kw[k] && s[i + k] && ascii_tolower_ch((unsigned char)s[i + k]) == kw[k]) {
                    k++;
                }
                if (k == 4 && !is_sql_word_ch((unsigned char)s[i + 4])) {
                    return true;
                }
            }
        }
    }
    return false;
}

static bool
query_uses_uncacheable_multi_table(const corm_query_t* q)
{
    if (!q) {
        return true;
    }
    if (q->joins.len > 0 || q->cte_count > 0 || q->lock_mode != CORM_LOCK_NONE) {
        return true;
    }
    if (q->expr_where && corm_expr_has_subquery(q->expr_where)) {
        return true;
    }
    if (q->where.len > 0 && corm_contains_subquery_ci(q->where.buf)) {
        return true;
    }
    if (q->having.len > 0 && corm_contains_subquery_ci(q->having.buf)) {
        return true;
    }
    if (q->select_cols.len > 0 && corm_contains_subquery_ci(q->select_cols.buf)) {
        return true;
    }
    return false;
}

corm_err_t
corm_cache_query_get(
    corm_t* db, const corm_query_t* q, corm_result_t** out, char* ver_snapshot, size_t ver_sz)
{
    if (ver_snapshot && ver_sz > 0) {
        ver_snapshot[0] = '\0';
    }
    if (!db || !q || !q->model || !out || query_uses_uncacheable_multi_table(q)) {
        return CORM_ERR_NOTFOUND;
    }
    pthread_mutex_lock(&db->backend_lock);
    corm_cache_t* c = db->cache;
    bool          fail_open = db->cache_cfg.fail_open;
    char          prefix[64];
    memcpy(prefix, db->cache_prefix, sizeof(prefix));
    bool retained = (c && c->ops && c->ops->get && cache_retain(c));
    pthread_mutex_unlock(&db->backend_lock);

    if (!retained) {
        return CORM_ERR_NOTFOUND;
    }

    char       qkey[320];
    corm_err_t err = build_query_cache_key_with(
        db, c, prefix, q, NULL, ver_snapshot, ver_sz, qkey, sizeof(qkey));
    if (err != CORM_OK) {
        if (ver_snapshot && ver_sz > 0) {
            ver_snapshot[0] = '\0';
        }
        cache_release(c);
        if (!fail_open) {
            pthread_mutex_lock(&db->backend_lock);
            corm_set_error(db,
                           err,
                           "Cache query key build failed for table '%s'",
                           corm_query_effective_table(q) ? corm_query_effective_table(q)
                                                         : "unknown");
            pthread_mutex_unlock(&db->backend_lock);
        }
        return fail_open ? CORM_ERR_NOTFOUND : err;
    }

    void*  raw = NULL;
    size_t raw_len = 0;
    err = c->ops->get(c->impl, qkey, &raw, &raw_len);
    cache_release(c);
    if (err != CORM_OK) {
        corm_free(raw);
        if (err == CORM_ERR_NOTFOUND) {
            return CORM_ERR_NOTFOUND;
        }
        if (!fail_open) {
            pthread_mutex_lock(&db->backend_lock);
            corm_set_error(db,
                           err,
                           "Cache get failed for table '%s'",
                           corm_query_effective_table(q) ? corm_query_effective_table(q)
                                                         : "unknown");
            pthread_mutex_unlock(&db->backend_lock);
        }
        return fail_open ? CORM_ERR_NOTFOUND : err;
    }

    corm_err_t derr = corm_cache_result_decode((const uint8_t*)raw, raw_len, out);
    corm_free(raw);
    if (derr != CORM_OK) {
        return fail_open ? CORM_ERR_NOTFOUND : derr;
    }
    return CORM_OK;
}

void
corm_cache_query_put(corm_t*              db,
                     const corm_query_t*  q,
                     const corm_result_t* res,
                     const char*          ver_snapshot)
{
    if (!db || !q || !q->model || !res || !ver_snapshot || !ver_snapshot[0] ||
        query_uses_uncacheable_multi_table(q)) {
        return;
    }
    pthread_mutex_lock(&db->backend_lock);
    if (db->tx_depth != 0) {
        pthread_mutex_unlock(&db->backend_lock);
        return;
    }
    corm_cache_t* c = db->cache;
    int64_t       ttl_ms = db->cache_cfg.default_ttl_ms;
    char          prefix[64];
    memcpy(prefix, db->cache_prefix, sizeof(prefix));
    bool retained = (c && c->ops && c->ops->get && c->ops->set && cache_retain(c));
    pthread_mutex_unlock(&db->backend_lock);

    if (!retained) {
        return;
    }

    /* Re-verify version matches pre-query snapshot so a concurrent write
     * invalidation between query read and cache put never poisons the new version. */
    char cur_ver[32];
    if (read_table_version(c, prefix, corm_query_effective_table(q), cur_ver, sizeof(cur_ver)) !=
            CORM_OK ||
        strcmp(cur_ver, ver_snapshot) != 0) {
        cache_release(c);
        return;
    }

    char qkey[320];
    if (build_query_cache_key_with(db, c, prefix, q, ver_snapshot, NULL, 0, qkey, sizeof(qkey)) !=
        CORM_OK) {
        cache_release(c);
        return;
    }
    uint8_t* raw = NULL;
    size_t   raw_len = 0;
    if (!corm_cache_result_encode(res, &raw, &raw_len)) {
        cache_release(c);
        return;
    }
    (void)c->ops->set(c->impl, qkey, raw, raw_len, ttl_ms);
    corm_free(raw);
    cache_release(c);
}

corm_err_t
corm_cache_on_table_write(corm_t* db, const char* table_name)
{
    if (!db || !table_name || !table_name[0]) {
        return CORM_OK;
    }
    pthread_mutex_lock(&db->backend_lock);
    if (!db->cache) {
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_OK;
    }
    bool fail_open = db->cache_cfg.fail_open;
    if (db->tx_depth == 0) {
        corm_cache_t* c = db->cache;
        char          prefix[64];
        memcpy(prefix, db->cache_prefix, sizeof(prefix));
        bool retained = cache_retain(c);
        pthread_mutex_unlock(&db->backend_lock);
        corm_err_t ierr = CORM_OK;
        if (retained) {
            ierr = cache_invalidate_with_snapshot(c, prefix, fail_open, table_name);
            cache_release(c);
        }
        if (ierr != CORM_OK && !fail_open) {
            pthread_mutex_lock(&db->backend_lock);
            corm_set_error(db, ierr, "Cache invalidation failed for table '%s'", table_name);
            pthread_mutex_unlock(&db->backend_lock);
        }
        return fail_open ? CORM_OK : ierr;
    }
    /* Defer invalidation until outer transaction commits */
    for (int i = 0; i < db->cache_dirty_count; i++) {
        if (strcmp(db->cache_dirty_tables[i], table_name) == 0) {
            pthread_mutex_unlock(&db->backend_lock);
            return CORM_OK;
        }
    }
    if (db->cache_dirty_count >= db->cache_dirty_cap) {
        int    ncap = db->cache_dirty_cap == 0 ? 4 : db->cache_dirty_cap * 2;
        char** next = (char**)corm_realloc(db->cache_dirty_tables, (size_t)ncap * sizeof(char*));
        if (!next) {
            pthread_mutex_unlock(&db->backend_lock);
            return fail_open ? CORM_OK : CORM_ERR_NOMEM;
        }
        db->cache_dirty_tables = next;
        db->cache_dirty_cap = ncap;
    }
    char* copy = corm_strdup(table_name);
    if (!copy) {
        pthread_mutex_unlock(&db->backend_lock);
        return fail_open ? CORM_OK : CORM_ERR_NOMEM;
    }
    db->cache_dirty_tables[db->cache_dirty_count++] = copy;
    pthread_mutex_unlock(&db->backend_lock);
    return CORM_OK;
}

corm_err_t
corm_cache_invalidate_all_registered(corm_t* db)
{
    if (!db) {
        return CORM_OK;
    }
    pthread_mutex_lock(&db->backend_lock);
    if (!db->cache || !db->registry.models_by_table.buckets ||
        db->registry.models_by_table.count == 0) {
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_OK;
    }
    bool   fail_open = db->cache_cfg.fail_open;
    size_t max_tables = db->registry.models_by_table.count;
    char** tables = (char**)corm_calloc(max_tables, sizeof(char*));
    size_t tcnt = 0;
    if (!tables) {
        pthread_mutex_unlock(&db->backend_lock);
        return fail_open ? CORM_OK : CORM_ERR_NOMEM;
    }
    for (size_t b = 0; b < db->registry.models_by_table.size; b++) {
        for (corm_hash_entry_t* e = db->registry.models_by_table.buckets[b]; e; e = e->next) {
            if (e->key && tcnt < max_tables) {
                tables[tcnt] = corm_strdup(e->key);
                if (tables[tcnt]) {
                    tcnt++;
                }
            }
        }
    }
    pthread_mutex_unlock(&db->backend_lock);

    corm_err_t first_err = CORM_OK;
    for (size_t i = 0; i < tcnt; i++) {
        corm_err_t werr = corm_cache_on_table_write(db, tables[i]);
        if (werr != CORM_OK && first_err == CORM_OK) {
            first_err = werr;
        }
        corm_free(tables[i]);
    }
    corm_free(tables);
    return fail_open ? CORM_OK : first_err;
}

void
corm_cache_take_dirty_locked(corm_t* db, corm_cache_dirty_snap_t* out)
{
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    if (!db) {
        return;
    }
    out->tables = db->cache_dirty_tables;
    out->count = db->cache_dirty_count;
    db->cache_dirty_tables = NULL;
    db->cache_dirty_count = 0;
    db->cache_dirty_cap = 0;
    out->fail_open = db->cache_cfg.fail_open;
    memcpy(out->prefix, db->cache_prefix, sizeof(out->prefix));
    if (out->count > 0 && cache_retain(db->cache)) {
        out->cache = db->cache;
    }
}

corm_err_t
corm_cache_flush_dirty_unlocked(corm_cache_dirty_snap_t* snap)
{
    if (!snap) {
        return CORM_OK;
    }
    corm_err_t first_err = CORM_OK;
    for (int i = 0; i < snap->count; i++) {
        if (snap->cache && snap->tables[i]) {
            corm_err_t err = cache_invalidate_with_snapshot(
                snap->cache, snap->prefix, snap->fail_open, snap->tables[i]);
            if (err != CORM_OK && first_err == CORM_OK) {
                first_err = err;
            }
        }
        corm_free(snap->tables[i]);
    }
    corm_free(snap->tables);
    if (snap->cache) {
        cache_release(snap->cache);
    }
    memset(snap, 0, sizeof(*snap));
    return first_err;
}

corm_err_t
corm_cache_on_tx_commit(corm_t* db)
{
    if (!db) {
        return CORM_OK;
    }
    corm_cache_dirty_snap_t snap = {0};
    pthread_mutex_lock(&db->backend_lock);
    corm_cache_take_dirty_locked(db, &snap);
    pthread_mutex_unlock(&db->backend_lock);
    return corm_cache_flush_dirty_unlocked(&snap);
}

void
corm_cache_on_tx_rollback(corm_t* db)
{
    if (!db) {
        return;
    }
    pthread_mutex_lock(&db->backend_lock);
    for (int i = 0; i < db->cache_dirty_count; i++) {
        corm_free(db->cache_dirty_tables[i]);
    }
    db->cache_dirty_count = 0;
    pthread_mutex_unlock(&db->backend_lock);
}
