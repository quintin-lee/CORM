#include "corm/cache.h"
#include "internal/corm_internal.h"
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int64_t
cache_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + (int64_t)(ts.tv_nsec / 1000000);
}

/* ── Lock token generator (128-bit hex) ── */

static _Atomic uint64_t g_lock_seq = 0;

static void
generate_lock_token(char out[64])
{
    uint8_t bytes[16];
    bool    got_random = false;
    FILE*   fp = fopen("/dev/urandom", "rb");
    if (fp) {
        if (fread(bytes, 1, sizeof(bytes), fp) == sizeof(bytes)) {
            got_random = true;
        }
        fclose(fp);
    }
    if (!got_random) {
        uint64_t a = atomic_fetch_add_explicit(&g_lock_seq, 1, memory_order_relaxed) + 1;
        uint64_t b = ((uint64_t)cache_now_ms() << 16) ^ (uint64_t)getpid();
        memcpy(bytes, &a, 8);
        memcpy(bytes + 8, &b, 8);
    }
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 16; i++) {
        out[i * 2] = hex[(bytes[i] >> 4) & 0xF];
        out[i * 2 + 1] = hex[bytes[i] & 0xF];
    }
    out[32] = '\0';
}

/* ── In-memory cache & distributed lock provider ── */

typedef struct mem_kv_entry {
    char*                key;
    uint8_t*             data;
    size_t               len;
    int64_t              expires_at_ms; /* 0 = no expiry */
    struct mem_kv_entry* next;
} mem_kv_entry_t;

typedef struct mem_lock_entry {
    char*                  key;
    char                   token[64];
    int64_t                expires_at_ms;
    struct mem_lock_entry* next;
} mem_lock_entry_t;

typedef struct {
    pthread_mutex_t   mu;
    mem_kv_entry_t*   kv_head;
    mem_lock_entry_t* lock_head;
} mem_cache_impl_t;

static void
mem_prune_expired(mem_cache_impl_t* mc, int64_t now)
{
    mem_kv_entry_t** pp = &mc->kv_head;
    while (*pp) {
        mem_kv_entry_t* e = *pp;
        if (e->expires_at_ms > 0 && now >= e->expires_at_ms) {
            *pp = e->next;
            corm_free(e->key);
            corm_free(e->data);
            corm_free(e);
        } else {
            pp = &e->next;
        }
    }

    mem_lock_entry_t** lp = &mc->lock_head;
    while (*lp) {
        mem_lock_entry_t* l = *lp;
        if (l->expires_at_ms > 0 && now >= l->expires_at_ms) {
            *lp = l->next;
            corm_free(l->key);
            corm_free(l);
        } else {
            lp = &l->next;
        }
    }
}

static mem_kv_entry_t*
mem_find_kv(mem_cache_impl_t* mc, const char* key)
{
    for (mem_kv_entry_t* e = mc->kv_head; e; e = e->next) {
        if (strcmp(e->key, key) == 0) {
            return e;
        }
    }
    return NULL;
}

static corm_err_t
mem_get(void* impl, const char* key, void** out_data, size_t* out_len)
{
    mem_cache_impl_t* mc = (mem_cache_impl_t*)impl;
    pthread_mutex_lock(&mc->mu);
    mem_prune_expired(mc, cache_now_ms());
    mem_kv_entry_t* e = mem_find_kv(mc, key);
    if (!e) {
        pthread_mutex_unlock(&mc->mu);
        return CORM_ERR_NOTFOUND;
    }
    void* copy = corm_malloc(e->len > 0 ? e->len : 1);
    if (!copy) {
        pthread_mutex_unlock(&mc->mu);
        return CORM_ERR_NOMEM;
    }
    if (e->len > 0) {
        memcpy(copy, e->data, e->len);
    }
    *out_data = copy;
    *out_len = e->len;
    pthread_mutex_unlock(&mc->mu);
    return CORM_OK;
}

static corm_err_t
mem_set(void* impl, const char* key, const void* data, size_t len, int64_t ttl_ms)
{
    mem_cache_impl_t* mc = (mem_cache_impl_t*)impl;
    uint8_t*          buf = NULL;
    if (len > 0) {
        buf = (uint8_t*)corm_malloc(len);
        if (!buf) {
            return CORM_ERR_NOMEM;
        }
        memcpy(buf, data, len);
    }

    int64_t now = cache_now_ms();
    int64_t exp = ttl_ms > 0 ? now + ttl_ms : 0;

    pthread_mutex_lock(&mc->mu);
    mem_prune_expired(mc, now);
    mem_kv_entry_t* e = mem_find_kv(mc, key);
    if (e) {
        corm_free(e->data);
        e->data = buf;
        e->len = len;
        e->expires_at_ms = exp;
    } else {
        e = (mem_kv_entry_t*)corm_calloc(1, sizeof(mem_kv_entry_t));
        char* kcopy = corm_strdup(key);
        if (!e || !kcopy) {
            corm_free(e);
            corm_free(kcopy);
            corm_free(buf);
            pthread_mutex_unlock(&mc->mu);
            return CORM_ERR_NOMEM;
        }
        e->key = kcopy;
        e->data = buf;
        e->len = len;
        e->expires_at_ms = exp;
        e->next = mc->kv_head;
        mc->kv_head = e;
    }
    pthread_mutex_unlock(&mc->mu);
    return CORM_OK;
}

static corm_err_t
mem_del(void* impl, const char* key)
{
    mem_cache_impl_t* mc = (mem_cache_impl_t*)impl;
    pthread_mutex_lock(&mc->mu);
    mem_kv_entry_t** pp = &mc->kv_head;
    while (*pp) {
        mem_kv_entry_t* e = *pp;
        if (strcmp(e->key, key) == 0) {
            *pp = e->next;
            corm_free(e->key);
            corm_free(e->data);
            corm_free(e);
            break;
        }
        pp = &e->next;
    }
    pthread_mutex_unlock(&mc->mu);
    return CORM_OK;
}

static corm_err_t
mem_incr(void* impl, const char* key, int64_t* out_val)
{
    mem_cache_impl_t* mc = (mem_cache_impl_t*)impl;
    pthread_mutex_lock(&mc->mu);
    mem_prune_expired(mc, cache_now_ms());
    mem_kv_entry_t* e = mem_find_kv(mc, key);
    int64_t         cur = 0;
    if (e && e->data && e->len > 0 && e->len < 64) {
        char num_buf[64];
        memcpy(num_buf, e->data, e->len);
        num_buf[e->len] = '\0';
        cur = strtoll(num_buf, NULL, 10);
    }
    cur++;
    char     next_str[32];
    int      slen = snprintf(next_str, sizeof(next_str), "%" PRId64, cur);
    uint8_t* nbuf = (uint8_t*)corm_malloc((size_t)slen);
    if (!nbuf) {
        pthread_mutex_unlock(&mc->mu);
        return CORM_ERR_NOMEM;
    }
    memcpy(nbuf, next_str, (size_t)slen);

    if (e) {
        corm_free(e->data);
        e->data = nbuf;
        e->len = (size_t)slen;
        e->expires_at_ms = 0;
    } else {
        e = (mem_kv_entry_t*)corm_calloc(1, sizeof(mem_kv_entry_t));
        char* kcopy = corm_strdup(key);
        if (!e || !kcopy) {
            corm_free(e);
            corm_free(kcopy);
            corm_free(nbuf);
            pthread_mutex_unlock(&mc->mu);
            return CORM_ERR_NOMEM;
        }
        e->key = kcopy;
        e->data = nbuf;
        e->len = (size_t)slen;
        e->expires_at_ms = 0;
        e->next = mc->kv_head;
        mc->kv_head = e;
    }
    if (out_val) {
        *out_val = cur;
    }
    pthread_mutex_unlock(&mc->mu);
    return CORM_OK;
}

static corm_err_t
mem_lock_acquire(void* impl, const char* key, const char* token, int64_t ttl_ms)
{
    mem_cache_impl_t* mc = (mem_cache_impl_t*)impl;
    int64_t           now = cache_now_ms();
    pthread_mutex_lock(&mc->mu);
    mem_prune_expired(mc, now);
    for (mem_lock_entry_t* l = mc->lock_head; l; l = l->next) {
        if (strcmp(l->key, key) == 0) {
            pthread_mutex_unlock(&mc->mu);
            return CORM_ERR_LOCK;
        }
    }
    mem_lock_entry_t* nl = (mem_lock_entry_t*)corm_calloc(1, sizeof(mem_lock_entry_t));
    char*             kcopy = corm_strdup(key);
    if (!nl || !kcopy) {
        corm_free(nl);
        corm_free(kcopy);
        pthread_mutex_unlock(&mc->mu);
        return CORM_ERR_NOMEM;
    }
    nl->key = kcopy;
    snprintf(nl->token, sizeof(nl->token), "%s", token);
    nl->expires_at_ms = now + ttl_ms;
    nl->next = mc->lock_head;
    mc->lock_head = nl;
    pthread_mutex_unlock(&mc->mu);
    return CORM_OK;
}

static corm_err_t
mem_lock_release(void* impl, const char* key, const char* token)
{
    mem_cache_impl_t* mc = (mem_cache_impl_t*)impl;
    int64_t           now = cache_now_ms();
    pthread_mutex_lock(&mc->mu);
    mem_prune_expired(mc, now);
    mem_lock_entry_t** pp = &mc->lock_head;
    while (*pp) {
        mem_lock_entry_t* l = *pp;
        if (strcmp(l->key, key) == 0) {
            if (strcmp(l->token, token) != 0) {
                pthread_mutex_unlock(&mc->mu);
                return CORM_ERR_LOCK;
            }
            *pp = l->next;
            corm_free(l->key);
            corm_free(l);
            pthread_mutex_unlock(&mc->mu);
            return CORM_OK;
        }
        pp = &l->next;
    }
    pthread_mutex_unlock(&mc->mu);
    return CORM_ERR_LOCK;
}

static corm_err_t
mem_lock_renew(void* impl, const char* key, const char* token, int64_t ttl_ms)
{
    mem_cache_impl_t* mc = (mem_cache_impl_t*)impl;
    int64_t           now = cache_now_ms();
    pthread_mutex_lock(&mc->mu);
    mem_prune_expired(mc, now);
    for (mem_lock_entry_t* l = mc->lock_head; l; l = l->next) {
        if (strcmp(l->key, key) == 0) {
            if (strcmp(l->token, token) != 0) {
                pthread_mutex_unlock(&mc->mu);
                return CORM_ERR_LOCK;
            }
            l->expires_at_ms = now + ttl_ms;
            pthread_mutex_unlock(&mc->mu);
            return CORM_OK;
        }
    }
    pthread_mutex_unlock(&mc->mu);
    return CORM_ERR_LOCK;
}

static corm_err_t
mem_ping(void* impl)
{
    return impl ? CORM_OK : CORM_ERR_CLOSED;
}

static void
mem_close(void* impl)
{
    mem_cache_impl_t* mc = (mem_cache_impl_t*)impl;
    if (!mc) {
        return;
    }
    pthread_mutex_lock(&mc->mu);
    mem_kv_entry_t* kv = mc->kv_head;
    while (kv) {
        mem_kv_entry_t* next = kv->next;
        corm_free(kv->key);
        corm_free(kv->data);
        corm_free(kv);
        kv = next;
    }
    mem_lock_entry_t* lk = mc->lock_head;
    while (lk) {
        mem_lock_entry_t* next = lk->next;
        corm_free(lk->key);
        corm_free(lk);
        lk = next;
    }
    mc->kv_head = NULL;
    mc->lock_head = NULL;
    pthread_mutex_unlock(&mc->mu);
    pthread_mutex_destroy(&mc->mu);
    corm_free(mc);
}

static const corm_cache_ops_t g_mem_cache_ops = {
    .get = mem_get,
    .set = mem_set,
    .del = mem_del,
    .incr = mem_incr,
    .lock_acquire = mem_lock_acquire,
    .lock_release = mem_lock_release,
    .lock_renew = mem_lock_renew,
    .ping = mem_ping,
    .close = mem_close,
};

corm_err_t
corm_cache_memory_open(corm_cache_t** out)
{
    if (!out) {
        return CORM_ERR_NULL;
    }
    corm_cache_t* cache = (corm_cache_t*)corm_calloc(1, sizeof(corm_cache_t));
    if (!cache) {
        return CORM_ERR_NOMEM;
    }
    mem_cache_impl_t* impl = (mem_cache_impl_t*)corm_calloc(1, sizeof(mem_cache_impl_t));
    if (!impl) {
        corm_free(cache);
        return CORM_ERR_NOMEM;
    }
    pthread_mutex_init(&impl->mu, NULL);
    cache->name = "memory";
    cache->ops = &g_mem_cache_ops;
    cache->impl = impl;
    *out = cache;
    return CORM_OK;
}

/* ── Public Cache & Lock Wrapper API ── */

corm_err_t
corm_cache_ping(corm_cache_t* cache)
{
    if (!cache || !cache->ops || !cache->ops->ping) {
        return CORM_ERR_NULL;
    }
    return cache->ops->ping(cache->impl);
}

void
corm_cache_close(corm_cache_t* cache)
{
    if (!cache) {
        return;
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
    return cache->ops->get(cache->impl, key, out_data, out_len);
}

corm_err_t
corm_cache_set(corm_cache_t* cache, const char* key, const void* data, size_t len, int64_t ttl_ms)
{
    if (!cache || !cache->ops || !cache->ops->set || !key || (len > 0 && !data)) {
        return CORM_ERR_NULL;
    }
    return cache->ops->set(cache->impl, key, data, len, ttl_ms);
}

corm_err_t
corm_cache_del(corm_cache_t* cache, const char* key)
{
    if (!cache || !cache->ops || !cache->ops->del || !key) {
        return CORM_ERR_NULL;
    }
    return cache->ops->del(cache->impl, key);
}

corm_err_t
corm_lock_acquire(corm_cache_t*      cache,
                  const char*        key,
                  int64_t            ttl_ms,
                  corm_lock_token_t* out_token)
{
    if (!cache || !cache->ops || !cache->ops->lock_acquire || !key || !key[0] || !out_token) {
        return CORM_ERR_NULL;
    }
    if (strlen(key) >= sizeof(out_token->key)) {
        return CORM_ERR_BOUNDS;
    }
    int64_t lease = ttl_ms > 0 ? ttl_ms : 10000;
    char    tok[64];
    generate_lock_token(tok);
    corm_err_t err = cache->ops->lock_acquire(cache->impl, key, tok, lease);
    if (err == CORM_OK) {
        snprintf(out_token->key, sizeof(out_token->key), "%s", key);
        snprintf(out_token->token, sizeof(out_token->token), "%s", tok);
    }
    return err;
}

corm_err_t
corm_lock_release(corm_cache_t* cache, const corm_lock_token_t* token)
{
    if (!cache || !cache->ops || !cache->ops->lock_release || !token || !token->key[0] ||
        !token->token[0]) {
        return CORM_ERR_NULL;
    }
    return cache->ops->lock_release(cache->impl, token->key, token->token);
}

corm_err_t
corm_lock_renew(corm_cache_t* cache, const corm_lock_token_t* token, int64_t ttl_ms)
{
    if (!cache || !cache->ops || !cache->ops->lock_renew || !token || !token->key[0] ||
        !token->token[0]) {
        return CORM_ERR_NULL;
    }
    int64_t lease = ttl_ms > 0 ? ttl_ms : 10000;
    return cache->ops->lock_renew(cache->impl, token->key, token->token, lease);
}

/* ── Binary Result Set Codec ── */

typedef struct {
    uint8_t* buf;
    size_t   len;
    size_t   cap;
} byte_writer_t;

static bool
bw_reserve(byte_writer_t* bw, size_t add)
{
    if (add > SIZE_MAX - bw->len) {
        return false;
    }
    size_t need = bw->len + add;
    if (need <= bw->cap) {
        return true;
    }
    size_t ncap = bw->cap ? bw->cap : 256;
    while (ncap < need) {
        if (ncap > SIZE_MAX / 2) {
            return false;
        }
        ncap *= 2;
    }
    uint8_t* next = (uint8_t*)corm_realloc(bw->buf, ncap);
    if (!next) {
        return false;
    }
    bw->buf = next;
    bw->cap = ncap;
    return true;
}

static bool
bw_u8(byte_writer_t* bw, uint8_t v)
{
    if (!bw_reserve(bw, 1)) {
        return false;
    }
    bw->buf[bw->len++] = v;
    return true;
}

static bool
bw_u32(byte_writer_t* bw, uint32_t v)
{
    if (!bw_reserve(bw, 4)) {
        return false;
    }
    bw->buf[bw->len++] = (uint8_t)(v & 0xFF);
    bw->buf[bw->len++] = (uint8_t)((v >> 8) & 0xFF);
    bw->buf[bw->len++] = (uint8_t)((v >> 16) & 0xFF);
    bw->buf[bw->len++] = (uint8_t)((v >> 24) & 0xFF);
    return true;
}

static bool
bw_u64(byte_writer_t* bw, uint64_t v)
{
    if (!bw_reserve(bw, 8)) {
        return false;
    }
    for (int i = 0; i < 8; i++) {
        bw->buf[bw->len++] = (uint8_t)((v >> (i * 8)) & 0xFF);
    }
    return true;
}

static bool
bw_bytes(byte_writer_t* bw, const void* src, size_t n)
{
    if (!bw_reserve(bw, n)) {
        return false;
    }
    if (n > 0) {
        memcpy(bw->buf + bw->len, src, n);
        bw->len += n;
    }
    return true;
}

typedef struct {
    const uint8_t* buf;
    size_t         len;
    size_t         pos;
} byte_reader_t;

static bool
br_u8(byte_reader_t* br, uint8_t* out)
{
    if (1 > br->len - br->pos) {
        return false;
    }
    *out = br->buf[br->pos++];
    return true;
}

static bool
br_u32(byte_reader_t* br, uint32_t* out)
{
    if (4 > br->len - br->pos) {
        return false;
    }
    const uint8_t* p = br->buf + br->pos;
    *out = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    br->pos += 4;
    return true;
}

static bool
br_u64(byte_reader_t* br, uint64_t* out)
{
    if (8 > br->len - br->pos) {
        return false;
    }
    const uint8_t* p = br->buf + br->pos;
    uint64_t       v = 0;
    for (int i = 0; i < 8; i++) {
        v |= ((uint64_t)p[i]) << (i * 8);
    }
    *out = v;
    br->pos += 8;
    return true;
}

static bool
result_encode(const corm_result_t* res, uint8_t** out_buf, size_t* out_len)
{
    byte_writer_t bw = {0};
    if (!bw_bytes(&bw, "CRMC", 4) || !bw_u32(&bw, 1) || !bw_u32(&bw, (uint32_t)res->column_count) ||
        !bw_u32(&bw, (uint32_t)res->row_count)) {
        corm_free(bw.buf);
        return false;
    }

    for (int c = 0; c < res->column_count; c++) {
        const char* cname = res->column_names[c] ? res->column_names[c] : "";
        uint32_t    clen = (uint32_t)strlen(cname);
        if (!bw_u32(&bw, clen) || !bw_bytes(&bw, cname, clen) ||
            !bw_u32(&bw, (uint32_t)res->column_types[c])) {
            corm_free(bw.buf);
            return false;
        }
    }

    for (int r = 0; r < res->row_count; r++) {
        for (int c = 0; c < res->column_count; c++) {
            const corm_value_t* v = &res->rows[r][c];
            if (!bw_u8(&bw, v->is_null ? 1 : 0)) {
                corm_free(bw.buf);
                return false;
            }
            if (v->is_null) {
                continue;
            }
            if (!bw_u32(&bw, (uint32_t)v->type)) {
                corm_free(bw.buf);
                return false;
            }
            switch (v->type) {
            case CORM_INT:
            case CORM_INT64:
            case CORM_DATETIME:
                if (!bw_u64(&bw, (uint64_t)v->v.i)) {
                    corm_free(bw.buf);
                    return false;
                }
                break;
            case CORM_FLOAT:
            case CORM_DOUBLE: {
                uint64_t raw = 0;
                memcpy(&raw, &v->v.f, sizeof(raw));
                if (!bw_u64(&bw, raw)) {
                    corm_free(bw.buf);
                    return false;
                }
                break;
            }
            case CORM_BOOL:
                if (!bw_u8(&bw, v->v.b ? 1 : 0)) {
                    corm_free(bw.buf);
                    return false;
                }
                break;
            case CORM_BLOB: {
                uint32_t blen = v->v.blob.data ? (uint32_t)v->v.blob.len : 0;
                if (!bw_u32(&bw, blen) || !bw_bytes(&bw, v->v.blob.data, blen)) {
                    corm_free(bw.buf);
                    return false;
                }
                break;
            }
            default: {
                const char* s = v->v.s ? v->v.s : "";
                uint32_t    slen = (uint32_t)strlen(s);
                if (!bw_u32(&bw, slen) || !bw_bytes(&bw, s, slen)) {
                    corm_free(bw.buf);
                    return false;
                }
                break;
            }
            }
        }
    }

    *out_buf = bw.buf;
    *out_len = bw.len;
    return true;
}

static bool
is_valid_field_type(uint32_t t)
{
    return t <= (uint32_t)CORM_JSONB;
}

static corm_err_t
result_decode(const uint8_t* data, size_t len, corm_result_t** out)
{
    if (!data || len < 16) {
        return CORM_ERR_BOUNDS;
    }
    if (memcmp(data, "CRMC", 4) != 0) {
        return CORM_ERR_BOUNDS;
    }
    byte_reader_t br = {.buf = data, .len = len, .pos = 4};
    uint32_t      ver = 0, cols = 0, rows = 0;
    if (!br_u32(&br, &ver) || ver != 1 || !br_u32(&br, &cols) || !br_u32(&br, &rows) ||
        cols > 4096 || rows > 1000000) {
        return CORM_ERR_BOUNDS;
    }

    /* Prevent OOM DoS: cap total cells and verify remaining payload can hold at least
     * 1 byte (is_null) per cell plus column headers before allocating result buffers. */
    uint64_t cells = (uint64_t)cols * (uint64_t)rows;
    if (cells > 16777216ULL || cells > (uint64_t)(br.len - br.pos)) {
        return CORM_ERR_BOUNDS;
    }

    corm_result_t* res = corm_result_new((int)cols, (int)rows);
    if (!res) {
        return CORM_ERR_NOMEM;
    }

    for (uint32_t c = 0; c < cols; c++) {
        uint32_t clen = 0, ctype = 0;
        if (!br_u32(&br, &clen) || clen > 1024 || (size_t)clen > br.len - br.pos) {
            corm_result_release(res);
            return CORM_ERR_BOUNDS;
        }
        res->column_names[c] = (char*)corm_malloc((size_t)clen + 1);
        if (!res->column_names[c]) {
            corm_result_release(res);
            return CORM_ERR_NOMEM;
        }
        memcpy(res->column_names[c], br.buf + br.pos, clen);
        res->column_names[c][clen] = '\0';
        br.pos += clen;
        if (!br_u32(&br, &ctype) || !is_valid_field_type(ctype)) {
            corm_result_release(res);
            return CORM_ERR_BOUNDS;
        }
        res->column_types[c] = (corm_field_type_t)ctype;
    }

    for (uint32_t r = 0; r < rows; r++) {
        for (uint32_t c = 0; c < cols; c++) {
            uint8_t is_null = 0;
            if (!br_u8(&br, &is_null)) {
                corm_result_release(res);
                return CORM_ERR_BOUNDS;
            }
            corm_value_t* v = &res->rows[r][c];
            v->type = res->column_types[c];
            if (is_null) {
                v->is_null = true;
                continue;
            }
            uint32_t vt = 0;
            if (!br_u32(&br, &vt) || !is_valid_field_type(vt)) {
                corm_result_release(res);
                return CORM_ERR_BOUNDS;
            }
            v->type = (corm_field_type_t)vt;
            switch (v->type) {
            case CORM_INT:
            case CORM_INT64:
            case CORM_DATETIME: {
                uint64_t raw = 0;
                if (!br_u64(&br, &raw)) {
                    corm_result_release(res);
                    return CORM_ERR_BOUNDS;
                }
                v->v.i = (int64_t)raw;
                break;
            }
            case CORM_FLOAT:
            case CORM_DOUBLE: {
                uint64_t raw = 0;
                if (!br_u64(&br, &raw)) {
                    corm_result_release(res);
                    return CORM_ERR_BOUNDS;
                }
                memcpy(&v->v.f, &raw, sizeof(raw));
                break;
            }
            case CORM_BOOL: {
                uint8_t b = 0;
                if (!br_u8(&br, &b)) {
                    corm_result_release(res);
                    return CORM_ERR_BOUNDS;
                }
                v->v.b = b != 0;
                break;
            }
            case CORM_BLOB: {
                uint32_t blen = 0;
                if (!br_u32(&br, &blen) || (size_t)blen > br.len - br.pos) {
                    corm_result_release(res);
                    return CORM_ERR_BOUNDS;
                }
                if (blen > 0) {
                    v->v.blob.data = (uint8_t*)corm_malloc(blen);
                    if (!v->v.blob.data) {
                        corm_result_release(res);
                        return CORM_ERR_NOMEM;
                    }
                    memcpy(v->v.blob.data, br.buf + br.pos, blen);
                    v->v.blob.len = blen;
                    br.pos += blen;
                }
                break;
            }
            case CORM_STRING:
            case CORM_TEXT:
            case CORM_JSON:
            case CORM_JSONB: {
                uint32_t slen = 0;
                if (!br_u32(&br, &slen) || (size_t)slen > br.len - br.pos) {
                    corm_result_release(res);
                    return CORM_ERR_BOUNDS;
                }
                v->v.s = (char*)corm_malloc((size_t)slen + 1);
                if (!v->v.s) {
                    corm_result_release(res);
                    return CORM_ERR_NOMEM;
                }
                if (slen > 0) {
                    memcpy(v->v.s, br.buf + br.pos, slen);
                }
                v->v.s[slen] = '\0';
                br.pos += slen;
                break;
            }
            default:
                corm_result_release(res);
                return CORM_ERR_BOUNDS;
            }
        }
    }

    *out = res;
    return CORM_OK;
}

/* ── Canonical Query Hashing & Table Versioning ── */

static uint64_t
fnv1a_bytes(uint64_t h, const void* data, size_t len)
{
    const uint8_t* p = (const uint8_t*)data;
    for (size_t i = 0; i < len; i++) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static uint64_t
fnv1a_str(uint64_t h, const char* s)
{
    if (!s) {
        return fnv1a_bytes(h, "\xFF", 1);
    }
    size_t len = strlen(s);
    h = fnv1a_bytes(h, &len, sizeof(len));
    return fnv1a_bytes(h, s, len);
}

static uint64_t
fnv1a_value(uint64_t h, const corm_value_t* v)
{
    if (!v) {
        return fnv1a_bytes(h, "\xFE", 1);
    }
    uint8_t  is_null = v->is_null ? 1 : 0;
    uint32_t t = (uint32_t)v->type;
    h = fnv1a_bytes(h, &is_null, 1);
    h = fnv1a_bytes(h, &t, sizeof(t));
    if (is_null) {
        return h;
    }
    switch (v->type) {
    case CORM_INT:
    case CORM_INT64:
    case CORM_DATETIME:
        return fnv1a_bytes(h, &v->v.i, sizeof(v->v.i));
    case CORM_FLOAT:
    case CORM_DOUBLE:
        return fnv1a_bytes(h, &v->v.f, sizeof(v->v.f));
    case CORM_BOOL: {
        uint8_t b = v->v.b ? 1 : 0;
        return fnv1a_bytes(h, &b, 1);
    }
    case CORM_BLOB:
        h = fnv1a_bytes(h, &v->v.blob.len, sizeof(v->v.blob.len));
        return v->v.blob.data ? fnv1a_bytes(h, v->v.blob.data, v->v.blob.len) : h;
    default:
        return fnv1a_str(h, v->v.s);
    }
}

static uint64_t
fnv1a_expr(uint64_t h, const corm_expr_t* e)
{
    if (!e) {
        return fnv1a_bytes(h, "\xFD", 1);
    }
    uint32_t et = (uint32_t)e->type;
    h = fnv1a_bytes(h, &et, sizeof(et));
    switch (e->type) {
    case CORM_EXPR_COLUMN:
        return fnv1a_str(h, e->data.col.name);
    case CORM_EXPR_LITERAL:
        return fnv1a_value(h, &e->data.lit.value);
    case CORM_EXPR_BINOP: {
        uint32_t op = (uint32_t)e->data.bin.op;
        h = fnv1a_bytes(h, &op, sizeof(op));
        h = fnv1a_expr(h, e->data.bin.left);
        return fnv1a_expr(h, e->data.bin.right);
    }
    case CORM_EXPR_UNOP:
    case CORM_EXPR_NOT: {
        uint32_t op = (uint32_t)e->data.unop.op;
        h = fnv1a_bytes(h, &op, sizeof(op));
        return fnv1a_expr(h, e->data.unop.operand);
    }
    case CORM_EXPR_LIST:
        h = fnv1a_bytes(h, &e->data.list.count, sizeof(e->data.list.count));
        for (int i = 0; i < e->data.list.count; i++) {
            h = fnv1a_value(h, &e->data.list.items[i]);
        }
        return h;
    }
    return h;
}

static uint64_t
hash_query(const corm_query_t* q)
{
    uint64_t h = 14695981039346656037ULL;
    h = fnv1a_str(h, q->model ? q->model->table_name : NULL);
    uint32_t op = (uint32_t)q->op;
    h = fnv1a_bytes(h, &op, sizeof(op));
    uint8_t flags = (uint8_t)((q->distinct ? 1 : 0) | (q->unscoped ? 2 : 0));
    h = fnv1a_bytes(h, &flags, 1);
    h = fnv1a_bytes(h, &q->limit, sizeof(q->limit));
    h = fnv1a_bytes(h, &q->offset, sizeof(q->offset));
    h = fnv1a_str(h, q->select_cols.len > 0 ? q->select_cols.buf : "");
    h = fnv1a_str(h, q->where.len > 0 ? q->where.buf : "");
    h = fnv1a_str(h, q->order.len > 0 ? q->order.buf : "");
    h = fnv1a_str(h, q->group.len > 0 ? q->group.buf : "");
    h = fnv1a_str(h, q->having.len > 0 ? q->having.buf : "");
    h = fnv1a_str(h, q->joins.len > 0 ? q->joins.buf : "");
    h = fnv1a_expr(h, q->expr_where);
    h = fnv1a_bytes(h, &q->param_count, sizeof(q->param_count));
    for (int i = 0; i < q->param_count; i++) {
        h = fnv1a_value(h, &q->params[i]);
    }
    return h;
}

static void
format_ver_key(const corm_t* db, const char* table_name, char* buf, size_t bufsz)
{
    snprintf(buf, bufsz, "%s:ver:%s", db->cache_prefix, table_name);
}

static corm_err_t
build_query_cache_key(corm_t* db, const corm_query_t* q, char* key_buf, size_t key_bufsz)
{
    char ver_key[256];
    format_ver_key(db, q->model->table_name, ver_key, sizeof(ver_key));

    void*      vdata = NULL;
    size_t     vlen = 0;
    corm_err_t verr = db->cache->ops->get(db->cache->impl, ver_key, &vdata, &vlen);
    char       ver_str[32] = "0";
    if (verr == CORM_OK && vdata && vlen > 0 && vlen < sizeof(ver_str)) {
        memcpy(ver_str, vdata, vlen);
        ver_str[vlen] = '\0';
        corm_free(vdata);
    } else {
        corm_free(vdata);
        if (verr != CORM_OK && verr != CORM_ERR_NOTFOUND) {
            return verr;
        }
    }

    uint64_t qh = hash_query(q);
    snprintf(key_buf,
             key_bufsz,
             "%s:q:%s:v%s:%016" PRIx64,
             db->cache_prefix,
             q->model->table_name,
             ver_str,
             qh);
    return CORM_OK;
}

/* ── DB Attachment & Lifecycle Hooks ── */

corm_err_t
corm_attach_cache(corm_t* db, corm_cache_t* cache, corm_cache_config_t cfg)
{
    if (!db || !cache || !cache->ops) {
        return CORM_ERR_NULL;
    }
    db->cache = cache;
    db->cache_cfg = cfg;
    if (db->cache_cfg.default_ttl_ms <= 0) {
        db->cache_cfg.default_ttl_ms = 60000;
    }
    if (db->cache_cfg.lock_ttl_ms <= 0) {
        db->cache_cfg.lock_ttl_ms = 10000;
    }
    const char* pfx = (cfg.key_prefix && cfg.key_prefix[0]) ? cfg.key_prefix : "corm";
    snprintf(db->cache_prefix, sizeof(db->cache_prefix), "%s", pfx);
    return CORM_OK;
}

void
corm_detach_cache(corm_t* db)
{
    if (!db) {
        return;
    }
    db->cache = NULL;
    corm_cache_on_tx_rollback(db);
}

corm_err_t
corm_cache_invalidate_table(corm_t* db, const char* table_name)
{
    if (!db || !table_name) {
        return CORM_ERR_NULL;
    }
    if (!db->cache || !db->cache->ops || !db->cache->ops->incr) {
        return CORM_OK;
    }
    char ver_key[256];
    format_ver_key(db, table_name, ver_key, sizeof(ver_key));
    int64_t    ver = 0;
    corm_err_t err = db->cache->ops->incr(db->cache->impl, ver_key, &ver);
    if (err != CORM_OK && db->cache_cfg.fail_open) {
        return CORM_OK;
    }
    return err;
}

corm_err_t
corm_cache_query_get(corm_t* db, const corm_query_t* q, corm_result_t** out)
{
    if (!db || !db->cache || !q || !q->model || !out) {
        return CORM_ERR_NOTFOUND;
    }
    char       qkey[320];
    corm_err_t err = build_query_cache_key(db, q, qkey, sizeof(qkey));
    if (err != CORM_OK) {
        return db->cache_cfg.fail_open ? CORM_ERR_NOTFOUND : err;
    }

    void*  raw = NULL;
    size_t raw_len = 0;
    err = db->cache->ops->get(db->cache->impl, qkey, &raw, &raw_len);
    if (err != CORM_OK) {
        corm_free(raw);
        if (err == CORM_ERR_NOTFOUND) {
            return CORM_ERR_NOTFOUND;
        }
        return db->cache_cfg.fail_open ? CORM_ERR_NOTFOUND : err;
    }

    corm_err_t derr = result_decode((const uint8_t*)raw, raw_len, out);
    corm_free(raw);
    if (derr != CORM_OK) {
        return db->cache_cfg.fail_open ? CORM_ERR_NOTFOUND : derr;
    }
    return CORM_OK;
}

void
corm_cache_query_put(corm_t* db, const corm_query_t* q, const corm_result_t* res)
{
    if (!db || !db->cache || !db->cache->ops || !db->cache->ops->set || !q || !q->model || !res) {
        return;
    }
    char qkey[320];
    if (build_query_cache_key(db, q, qkey, sizeof(qkey)) != CORM_OK) {
        return;
    }
    uint8_t* raw = NULL;
    size_t   raw_len = 0;
    if (!result_encode(res, &raw, &raw_len)) {
        return;
    }
    (void)db->cache->ops->set(db->cache->impl, qkey, raw, raw_len, db->cache_cfg.default_ttl_ms);
    corm_free(raw);
}

void
corm_cache_on_table_write(corm_t* db, const char* table_name)
{
    if (!db || !db->cache || !table_name || !table_name[0]) {
        return;
    }
    if (db->tx_depth == 0) {
        (void)corm_cache_invalidate_table(db, table_name);
        return;
    }
    /* Defer invalidation until outer transaction commits */
    for (int i = 0; i < db->cache_dirty_count; i++) {
        if (strcmp(db->cache_dirty_tables[i], table_name) == 0) {
            return;
        }
    }
    if (db->cache_dirty_count >= db->cache_dirty_cap) {
        int    ncap = db->cache_dirty_cap == 0 ? 4 : db->cache_dirty_cap * 2;
        char** next = (char**)corm_realloc(db->cache_dirty_tables, (size_t)ncap * sizeof(char*));
        if (!next) {
            return;
        }
        db->cache_dirty_tables = next;
        db->cache_dirty_cap = ncap;
    }
    char* copy = corm_strdup(table_name);
    if (copy) {
        db->cache_dirty_tables[db->cache_dirty_count++] = copy;
    }
}

void
corm_cache_on_tx_commit(corm_t* db)
{
    if (!db) {
        return;
    }
    for (int i = 0; i < db->cache_dirty_count; i++) {
        if (db->cache) {
            (void)corm_cache_invalidate_table(db, db->cache_dirty_tables[i]);
        }
        corm_free(db->cache_dirty_tables[i]);
    }
    db->cache_dirty_count = 0;
}

void
corm_cache_on_tx_rollback(corm_t* db)
{
    if (!db) {
        return;
    }
    for (int i = 0; i < db->cache_dirty_count; i++) {
        corm_free(db->cache_dirty_tables[i]);
    }
    db->cache_dirty_count = 0;
}
