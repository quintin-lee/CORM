#include "corm/cache.h"
#include "internal/corm_internal.h"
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

/* ── In-memory cache & codec internal constants and types ── */

#define MEM_CACHE_BUCKETS 1024
#define MEM_VER_BUCKETS 256
#define MEM_LOCK_BUCKETS 256
#define MEM_LOCK_MAX_ENTRIES 4096
#define MEM_CACHE_MAX_ENTRIES 4096
#define MEM_CACHE_MAX_BYTES (64ULL * 1024ULL * 1024ULL)

#define SHA256_ROTR(a, b) (((a) >> (b)) | ((a) << (32 - (b))))

typedef struct mem_kv_blob {
    _Atomic int refs;
    size_t      len;
    uint8_t     data[];
} mem_kv_blob_t;

typedef struct mem_kv_entry {
    char*                key;
    mem_kv_blob_t*       blob;
    int64_t              expires_at_ms; /* 0 = no expiry */
    struct mem_kv_entry* hash_next;
    struct mem_kv_entry* lru_prev;
    struct mem_kv_entry* lru_next;
} mem_kv_entry_t;

typedef struct mem_lock_entry {
    char*                  key;
    char                   token[64];
    int64_t                expires_at_ms;
    struct mem_lock_entry* next;
} mem_lock_entry_t;

typedef struct {
    pthread_mutex_t   mu;
    mem_kv_entry_t*   buckets[MEM_CACHE_BUCKETS];
    mem_kv_entry_t*   ver_buckets[MEM_VER_BUCKETS];
    mem_kv_entry_t*   lru_head;
    mem_kv_entry_t*   lru_tail;
    size_t            entry_count;
    size_t            total_bytes;
    size_t            total_meta_bytes;
    size_t            max_entries;
    size_t            max_bytes;
    mem_lock_entry_t* lock_buckets[MEM_LOCK_BUCKETS];
    size_t            lock_count;
    size_t            lock_prune_cursor;
} mem_cache_impl_t;

typedef struct {
    uint8_t* buf;
    size_t   len;
    size_t   cap;
} byte_writer_t;

typedef struct {
    const uint8_t* buf;
    size_t         len;
    size_t         pos;
} byte_reader_t;

typedef struct {
    uint32_t state[8];
    uint64_t bitlen;
    uint8_t  data[64];
    size_t   datalen;
} corm_sha256_ctx_t;

static int64_t
cache_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + (int64_t)(ts.tv_nsec / 1000000);
}

static inline int64_t
cache_add_ttl_ms(int64_t now, int64_t ttl_ms)
{
    if (ttl_ms <= 0) {
        return 0;
    }
    if (now > 0 && ttl_ms > INT64_MAX - now) {
        return INT64_MAX;
    }
    return now + ttl_ms;
}

static bool
consttime_str_eq(const char* a, const char* b)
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

/* ── In-memory cache & distributed lock provider (bounded LRU + hash index) ── */

static mem_kv_blob_t*
mem_blob_alloc(const void* data, size_t len)
{
    if (len > SIZE_MAX - sizeof(mem_kv_blob_t) - 1) {
        return NULL;
    }
    mem_kv_blob_t* b = (mem_kv_blob_t*)corm_malloc(sizeof(mem_kv_blob_t) + (len > 0 ? len : 1));
    if (!b) {
        return NULL;
    }
    atomic_init(&b->refs, 1);
    b->len = len;
    if (len > 0 && data) {
        memcpy(b->data, data, len);
    }
    return b;
}

static void
mem_blob_release(mem_kv_blob_t* b)
{
    if (b && atomic_fetch_sub_explicit(&b->refs, 1, memory_order_acq_rel) == 1) {
        corm_free(b);
    }
}

static inline size_t
mem_kv_meta_size(const char* key)
{
    return strlen(key) + 1 + sizeof(mem_kv_entry_t);
}

static size_t
mem_hash_key_raw(const char* key)
{
    uint64_t h = 14695981039346656037ULL;
    for (const unsigned char* p = (const unsigned char*)key; *p; p++) {
        h ^= *p;
        h *= 1099511628211ULL;
    }
    return (size_t)h;
}

static size_t
mem_hash_key(const char* key)
{
    return mem_hash_key_raw(key) & (MEM_CACHE_BUCKETS - 1);
}

static bool
is_table_ver_key(const char* key)
{
    if (!key || !key[0]) {
        return false;
    }
    if (strncmp(key, "fence:", 6) == 0 && key[6] != '\0') {
        return true;
    }
    const char* colon = strchr(key, ':');
    return colon && colon > key && strncmp(colon, ":ver:", 5) == 0 && colon[5] != '\0';
}

static mem_kv_entry_t*
mem_find_ver(mem_cache_impl_t* mc, const char* key)
{
    size_t idx = mem_hash_key_raw(key) & (MEM_VER_BUCKETS - 1);
    for (mem_kv_entry_t* e = mc->ver_buckets[idx]; e; e = e->hash_next) {
        if (strcmp(e->key, key) == 0) {
            return e;
        }
    }
    return NULL;
}

static void
mem_del_ver(mem_cache_impl_t* mc, const char* key)
{
    size_t           idx = mem_hash_key_raw(key) & (MEM_VER_BUCKETS - 1);
    mem_kv_entry_t** pp = &mc->ver_buckets[idx];
    while (*pp) {
        if (strcmp((*pp)->key, key) == 0) {
            mem_kv_entry_t* doomed = *pp;
            *pp = doomed->hash_next;
            corm_free(doomed->key);
            mem_blob_release(doomed->blob);
            corm_free(doomed);
            return;
        }
        pp = &(*pp)->hash_next;
    }
}

static void
mem_lru_unlink(mem_cache_impl_t* mc, mem_kv_entry_t* e)
{
    if (e->lru_prev) {
        e->lru_prev->lru_next = e->lru_next;
    } else {
        mc->lru_head = e->lru_next;
    }
    if (e->lru_next) {
        e->lru_next->lru_prev = e->lru_prev;
    } else {
        mc->lru_tail = e->lru_prev;
    }
    e->lru_prev = NULL;
    e->lru_next = NULL;
}

static void
mem_lru_push_head(mem_cache_impl_t* mc, mem_kv_entry_t* e)
{
    e->lru_prev = NULL;
    e->lru_next = mc->lru_head;
    if (mc->lru_head) {
        mc->lru_head->lru_prev = e;
    } else {
        mc->lru_tail = e;
    }
    mc->lru_head = e;
}

static void
mem_evict_entry(mem_cache_impl_t* mc, mem_kv_entry_t* e)
{
    size_t           idx = mem_hash_key(e->key);
    mem_kv_entry_t** pp = &mc->buckets[idx];
    while (*pp) {
        if (*pp == e) {
            *pp = e->hash_next;
            break;
        }
        pp = &(*pp)->hash_next;
    }
    mem_lru_unlink(mc, e);
    mc->entry_count--;
    mc->total_bytes -= e->blob ? e->blob->len : 0;
    mc->total_meta_bytes -= mem_kv_meta_size(e->key);
    corm_free(e->key);
    mem_blob_release(e->blob);
    corm_free(e);
}

static size_t
mem_lock_bucket(const char* key)
{
    return mem_hash_key_raw(key) & (MEM_LOCK_BUCKETS - 1);
}

static void
mem_prune_lock_bucket(mem_cache_impl_t* mc, size_t b, int64_t now)
{
    mem_lock_entry_t** lp = &mc->lock_buckets[b];
    while (*lp) {
        mem_lock_entry_t* l = *lp;
        if (l->expires_at_ms > 0 && now >= l->expires_at_ms) {
            *lp = l->next;
            mc->lock_count--;
            corm_free(l->key);
            corm_free(l);
        } else {
            lp = &l->next;
        }
    }
}

static void
mem_prune_locks_all(mem_cache_impl_t* mc, int64_t now)
{
    for (size_t b = 0; b < MEM_LOCK_BUCKETS; b++) {
        mem_prune_lock_bucket(mc, b, now);
    }
}

static void
mem_prune_locks(mem_cache_impl_t* mc, int64_t now)
{
    for (size_t i = 0; i < 16; i++) {
        size_t b = mc->lock_prune_cursor;
        mc->lock_prune_cursor = (b + 1) & (MEM_LOCK_BUCKETS - 1);
        mem_prune_lock_bucket(mc, b, now);
    }
}

static void
mem_prune_expired_kv_tail(mem_cache_impl_t* mc, int64_t now)
{
    /* Sweep from tail opportunistically so expired tail entries leave first */
    mem_kv_entry_t* cur = mc->lru_tail;
    int             checked = 0;
    while (cur && checked < 64) {
        mem_kv_entry_t* prev = cur->lru_prev;
        if (cur->expires_at_ms > 0 && now >= cur->expires_at_ms) {
            mem_evict_entry(mc, cur);
        }
        cur = prev;
        checked++;
    }
}

static void
mem_prune_expired(mem_cache_impl_t* mc, int64_t now)
{
    mem_prune_expired_kv_tail(mc, now);
    mem_prune_locks(mc, now);
}

static mem_kv_entry_t*
mem_find_kv(mem_cache_impl_t* mc, const char* key)
{
    size_t idx = mem_hash_key(key);
    for (mem_kv_entry_t* e = mc->buckets[idx]; e; e = e->hash_next) {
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
    int64_t           now = cache_now_ms();
    mem_kv_blob_t*    blob = NULL;

    pthread_mutex_lock(&mc->mu);
    if (is_table_ver_key(key)) {
        mem_kv_entry_t* ve = mem_find_ver(mc, key);
        if (!ve || !ve->blob) {
            pthread_mutex_unlock(&mc->mu);
            return CORM_ERR_NOTFOUND;
        }
        blob = ve->blob;
        atomic_fetch_add_explicit(&blob->refs, 1, memory_order_relaxed);
        pthread_mutex_unlock(&mc->mu);
    } else {
        mem_kv_entry_t* e = mem_find_kv(mc, key);
        if (!e) {
            pthread_mutex_unlock(&mc->mu);
            return CORM_ERR_NOTFOUND;
        }
        if (e->expires_at_ms > 0 && now >= e->expires_at_ms) {
            mem_evict_entry(mc, e);
            pthread_mutex_unlock(&mc->mu);
            return CORM_ERR_NOTFOUND;
        }
        mem_lru_unlink(mc, e);
        mem_lru_push_head(mc, e);
        blob = e->blob;
        if (!blob) {
            pthread_mutex_unlock(&mc->mu);
            return CORM_ERR_NOTFOUND;
        }
        atomic_fetch_add_explicit(&blob->refs, 1, memory_order_relaxed);
        pthread_mutex_unlock(&mc->mu);
    }

    void* copy = corm_malloc(blob->len > 0 ? blob->len : 1);
    if (!copy) {
        mem_blob_release(blob);
        return CORM_ERR_NOMEM;
    }
    if (blob->len > 0) {
        memcpy(copy, blob->data, blob->len);
    }
    *out_data = copy;
    *out_len = blob->len;
    mem_blob_release(blob);
    return CORM_OK;
}

static corm_err_t
mem_set(void* impl, const char* key, const void* data, size_t len, int64_t ttl_ms)
{
    mem_cache_impl_t* mc = (mem_cache_impl_t*)impl;
    bool              is_ver = is_table_ver_key(key);
    mem_kv_blob_t*    blob = mem_blob_alloc(data, len);
    if (!blob) {
        return CORM_ERR_NOMEM;
    }

    int64_t now = cache_now_ms();
    int64_t exp = cache_add_ttl_ms(now, ttl_ms);

    pthread_mutex_lock(&mc->mu);
    if (is_ver) {
        mem_kv_entry_t* ve = mem_find_ver(mc, key);
        if (ve) {
            mem_blob_release(ve->blob);
            ve->blob = blob;
            ve->expires_at_ms = 0;
        } else {
            ve = (mem_kv_entry_t*)corm_calloc(1, sizeof(mem_kv_entry_t));
            char* kcopy = corm_strdup(key);
            if (!ve || !kcopy) {
                corm_free(ve);
                corm_free(kcopy);
                pthread_mutex_unlock(&mc->mu);
                mem_blob_release(blob);
                return CORM_ERR_NOMEM;
            }
            ve->key = kcopy;
            ve->blob = blob;
            size_t idx = mem_hash_key_raw(key) & (MEM_VER_BUCKETS - 1);
            ve->hash_next = mc->ver_buckets[idx];
            mc->ver_buckets[idx] = ve;
        }
        pthread_mutex_unlock(&mc->mu);
        return CORM_OK;
    }

    if (len > mc->max_bytes || mc->max_entries == 0) {
        pthread_mutex_unlock(&mc->mu);
        mem_blob_release(blob);
        return CORM_ERR_BOUNDS;
    }

    mem_prune_expired_kv_tail(mc, now);
    mem_kv_entry_t* e = mem_find_kv(mc, key);
    if (e) {
        mc->total_bytes -= e->blob ? e->blob->len : 0;
        mem_blob_release(e->blob);
        e->blob = blob;
        e->expires_at_ms = exp;
        mc->total_bytes += len;
        mem_lru_unlink(mc, e);
        mem_lru_push_head(mc, e);
        while (mc->total_bytes > mc->max_bytes && mc->lru_tail && mc->lru_tail != e) {
            mem_evict_entry(mc, mc->lru_tail);
        }
    } else {
        while ((mc->entry_count >= mc->max_entries || mc->total_bytes > mc->max_bytes ||
                len > mc->max_bytes - mc->total_bytes) &&
               mc->lru_tail) {
            mem_evict_entry(mc, mc->lru_tail);
        }
        e = (mem_kv_entry_t*)corm_calloc(1, sizeof(mem_kv_entry_t));
        char* kcopy = corm_strdup(key);
        if (!e || !kcopy) {
            corm_free(e);
            corm_free(kcopy);
            pthread_mutex_unlock(&mc->mu);
            mem_blob_release(blob);
            return CORM_ERR_NOMEM;
        }
        e->key = kcopy;
        e->blob = blob;
        e->expires_at_ms = exp;
        size_t idx = mem_hash_key(key);
        e->hash_next = mc->buckets[idx];
        mc->buckets[idx] = e;
        mem_lru_push_head(mc, e);
        mc->entry_count++;
        mc->total_bytes += len;
        mc->total_meta_bytes += mem_kv_meta_size(kcopy);
    }
    pthread_mutex_unlock(&mc->mu);
    return CORM_OK;
}

static corm_err_t
mem_del(void* impl, const char* key)
{
    mem_cache_impl_t* mc = (mem_cache_impl_t*)impl;
    pthread_mutex_lock(&mc->mu);
    if (is_table_ver_key(key)) {
        mem_del_ver(mc, key);
        pthread_mutex_unlock(&mc->mu);
        return CORM_OK;
    }
    mem_kv_entry_t* e = mem_find_kv(mc, key);
    if (e) {
        mem_evict_entry(mc, e);
    }
    pthread_mutex_unlock(&mc->mu);
    return CORM_OK;
}

static corm_err_t
mem_incr(void* impl, const char* key, int64_t* out_val)
{
    mem_cache_impl_t* mc = (mem_cache_impl_t*)impl;
    int64_t           now = cache_now_ms();
    bool              is_ver = is_table_ver_key(key);
    pthread_mutex_lock(&mc->mu);
    if (is_ver) {
        mem_kv_entry_t* ve = mem_find_ver(mc, key);
        int64_t         cur = 0;
        if (ve && ve->blob && ve->blob->len > 0 && ve->blob->len < 64) {
            char num_buf[64];
            memcpy(num_buf, ve->blob->data, ve->blob->len);
            num_buf[ve->blob->len] = '\0';
            cur = strtoll(num_buf, NULL, 10);
        }
        if (cur == INT64_MAX) {
            pthread_mutex_unlock(&mc->mu);
            return CORM_ERR_BOUNDS;
        }
        cur++;
        char next_str[32];
        int  slen = snprintf(next_str, sizeof(next_str), "%" PRId64, cur);
        if (slen <= 0) {
            pthread_mutex_unlock(&mc->mu);
            return CORM_ERR_BOUNDS;
        }
        mem_kv_blob_t* nblob = mem_blob_alloc(next_str, (size_t)slen);
        if (!nblob) {
            pthread_mutex_unlock(&mc->mu);
            return CORM_ERR_NOMEM;
        }
        if (ve) {
            mem_blob_release(ve->blob);
            ve->blob = nblob;
        } else {
            ve = (mem_kv_entry_t*)corm_calloc(1, sizeof(mem_kv_entry_t));
            char* kcopy = corm_strdup(key);
            if (!ve || !kcopy) {
                corm_free(ve);
                corm_free(kcopy);
                mem_blob_release(nblob);
                pthread_mutex_unlock(&mc->mu);
                return CORM_ERR_NOMEM;
            }
            ve->key = kcopy;
            ve->blob = nblob;
            size_t idx = mem_hash_key_raw(key) & (MEM_VER_BUCKETS - 1);
            ve->hash_next = mc->ver_buckets[idx];
            mc->ver_buckets[idx] = ve;
        }
        if (out_val) {
            *out_val = cur;
        }
        pthread_mutex_unlock(&mc->mu);
        return CORM_OK;
    }
    mem_prune_expired_kv_tail(mc, now);
    mem_kv_entry_t* e = mem_find_kv(mc, key);
    if (e && e->expires_at_ms > 0 && now >= e->expires_at_ms) {
        mem_evict_entry(mc, e);
        e = NULL;
    }
    int64_t cur = 0;
    if (e && e->blob && e->blob->len > 0 && e->blob->len < 64) {
        char num_buf[64];
        memcpy(num_buf, e->blob->data, e->blob->len);
        num_buf[e->blob->len] = '\0';
        cur = strtoll(num_buf, NULL, 10);
    }
    if (cur == INT64_MAX) {
        pthread_mutex_unlock(&mc->mu);
        return CORM_ERR_BOUNDS;
    }
    cur++;
    char next_str[32];
    int  slen = snprintf(next_str, sizeof(next_str), "%" PRId64, cur);
    if (slen <= 0 || (size_t)slen > mc->max_bytes || mc->max_entries == 0) {
        pthread_mutex_unlock(&mc->mu);
        return CORM_ERR_BOUNDS;
    }
    mem_kv_blob_t* nblob = mem_blob_alloc(next_str, (size_t)slen);
    if (!nblob) {
        pthread_mutex_unlock(&mc->mu);
        return CORM_ERR_NOMEM;
    }

    if (e) {
        mc->total_bytes -= e->blob ? e->blob->len : 0;
        mem_blob_release(e->blob);
        e->blob = nblob;
        e->expires_at_ms = 0;
        mc->total_bytes += (size_t)slen;
        mem_lru_unlink(mc, e);
        mem_lru_push_head(mc, e);
        while (mc->total_bytes > mc->max_bytes && mc->lru_tail && mc->lru_tail != e) {
            mem_evict_entry(mc, mc->lru_tail);
        }
    } else {
        while ((mc->entry_count >= mc->max_entries || mc->total_bytes > mc->max_bytes ||
                (size_t)slen > mc->max_bytes - mc->total_bytes) &&
               mc->lru_tail) {
            mem_evict_entry(mc, mc->lru_tail);
        }
        e = (mem_kv_entry_t*)corm_calloc(1, sizeof(mem_kv_entry_t));
        char* kcopy = corm_strdup(key);
        if (!e || !kcopy) {
            corm_free(e);
            corm_free(kcopy);
            mem_blob_release(nblob);
            pthread_mutex_unlock(&mc->mu);
            return CORM_ERR_NOMEM;
        }
        e->key = kcopy;
        e->blob = nblob;
        e->expires_at_ms = 0;
        size_t idx = mem_hash_key(key);
        e->hash_next = mc->buckets[idx];
        mc->buckets[idx] = e;
        mem_lru_push_head(mc, e);
        mc->entry_count++;
        mc->total_bytes += (size_t)slen;
        mc->total_meta_bytes += mem_kv_meta_size(kcopy);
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
    size_t            b = mem_lock_bucket(key);
    pthread_mutex_lock(&mc->mu);
    mem_prune_lock_bucket(mc, b, now);
    mem_prune_expired(mc, now);
    for (mem_lock_entry_t* l = mc->lock_buckets[b]; l; l = l->next) {
        if (strcmp(l->key, key) == 0) {
            pthread_mutex_unlock(&mc->mu);
            return CORM_ERR_LOCK;
        }
    }
    if (mc->lock_count >= MEM_LOCK_MAX_ENTRIES) {
        mem_prune_locks_all(mc, now);
        if (mc->lock_count >= MEM_LOCK_MAX_ENTRIES) {
            pthread_mutex_unlock(&mc->mu);
            return CORM_ERR_BOUNDS;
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
    nl->expires_at_ms = cache_add_ttl_ms(now, ttl_ms);
    nl->next = mc->lock_buckets[b];
    mc->lock_buckets[b] = nl;
    mc->lock_count++;
    pthread_mutex_unlock(&mc->mu);
    return CORM_OK;
}

static corm_err_t
mem_lock_release(void* impl, const char* key, const char* token)
{
    mem_cache_impl_t* mc = (mem_cache_impl_t*)impl;
    int64_t           now = cache_now_ms();
    size_t            b = mem_lock_bucket(key);
    pthread_mutex_lock(&mc->mu);
    mem_prune_lock_bucket(mc, b, now);
    mem_lock_entry_t** pp = &mc->lock_buckets[b];
    while (*pp) {
        mem_lock_entry_t* l = *pp;
        if (strcmp(l->key, key) == 0) {
            if (!consttime_str_eq(l->token, token)) {
                pthread_mutex_unlock(&mc->mu);
                return CORM_ERR_LOCK;
            }
            *pp = l->next;
            mc->lock_count--;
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
    size_t            b = mem_lock_bucket(key);
    pthread_mutex_lock(&mc->mu);
    mem_prune_lock_bucket(mc, b, now);
    for (mem_lock_entry_t* l = mc->lock_buckets[b]; l; l = l->next) {
        if (strcmp(l->key, key) == 0) {
            if (!consttime_str_eq(l->token, token)) {
                pthread_mutex_unlock(&mc->mu);
                return CORM_ERR_LOCK;
            }
            l->expires_at_ms = cache_add_ttl_ms(now, ttl_ms);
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
    mem_kv_entry_t* kv = mc->lru_head;
    while (kv) {
        mem_kv_entry_t* next = kv->lru_next;
        corm_free(kv->key);
        mem_blob_release(kv->blob);
        corm_free(kv);
        kv = next;
    }
    for (size_t b = 0; b < MEM_VER_BUCKETS; b++) {
        mem_kv_entry_t* ve = mc->ver_buckets[b];
        while (ve) {
            mem_kv_entry_t* next = ve->hash_next;
            corm_free(ve->key);
            mem_blob_release(ve->blob);
            corm_free(ve);
            ve = next;
        }
        mc->ver_buckets[b] = NULL;
    }
    for (size_t b = 0; b < MEM_LOCK_BUCKETS; b++) {
        mem_lock_entry_t* lk = mc->lock_buckets[b];
        while (lk) {
            mem_lock_entry_t* next = lk->next;
            corm_free(lk->key);
            corm_free(lk);
            lk = next;
        }
        mc->lock_buckets[b] = NULL;
    }
    memset(mc->buckets, 0, sizeof(mc->buckets));
    mc->lru_head = NULL;
    mc->lru_tail = NULL;
    mc->entry_count = 0;
    mc->total_bytes = 0;
    mc->total_meta_bytes = 0;
    mc->lock_count = 0;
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
    impl->max_entries = MEM_CACHE_MAX_ENTRIES;
    impl->max_bytes = MEM_CACHE_MAX_BYTES;
    cache->name = "memory";
    cache->ops = &g_mem_cache_ops;
    cache->impl = impl;
    corm_cache_lifecycle_init(cache);
    *out = cache;
    return CORM_OK;
}

void
corm_cache_memory_set_limits(corm_cache_t* cache, size_t max_entries, size_t max_bytes)
{
    if (!cache || cache->ops != &g_mem_cache_ops || !cache->impl) {
        return;
    }
    mem_cache_impl_t* mc = (mem_cache_impl_t*)cache->impl;
    pthread_mutex_lock(&mc->mu);
    mc->max_entries = max_entries;
    mc->max_bytes = max_bytes;
    while ((mc->entry_count > mc->max_entries || mc->total_bytes > mc->max_bytes) && mc->lru_tail) {
        mem_evict_entry(mc, mc->lru_tail);
    }
    pthread_mutex_unlock(&mc->mu);
}

/* ── Public Cache & Lock Wrapper API ── */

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
    corm_err_t err = cache->ops->lock_acquire(cache->impl, key, tok, lease);
    if (err == CORM_OK) {
        snprintf(out_token->key, sizeof(out_token->key), "%s", key);
        snprintf(out_token->token, sizeof(out_token->token), "%s", tok);
        out_token->acquired_at_ms = cache_now_ms();
        out_token->lease_ms = lease;
        out_token->fencing_token = 0;
        if (cache->ops->incr) {
            char fkey[300];
            int  fn = snprintf(fkey, sizeof(fkey), "fence:%s", key);
            if (fn > 0 && (size_t)fn < sizeof(fkey)) {
                int64_t fval = 0;
                if (cache->ops->incr(cache->impl, fkey, &fval) == CORM_OK && fval > 0) {
                    out_token->fencing_token = (uint64_t)fval;
                }
            }
        }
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
corm_lock_renew(corm_cache_t* cache, const corm_lock_token_t* token, int64_t ttl_ms)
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
    cache_release(cache);
    return err;
}

corm_err_t
corm_lock_renew_lease(corm_cache_t* cache, corm_lock_token_t* token, int64_t ttl_ms)
{
    int64_t    lease = ttl_ms > 0 ? ttl_ms : 10000;
    corm_err_t err = corm_lock_renew(cache, token, lease);
    if (err == CORM_OK && token) {
        token->acquired_at_ms = cache_now_ms();
        token->lease_ms = lease;
    }
    return err;
}

int64_t
corm_lock_remaining_ms(const corm_lock_token_t* token)
{
    if (!token || token->acquired_at_ms <= 0 || token->lease_ms <= 0) {
        return 0;
    }
    int64_t now = cache_now_ms();
    if (now < token->acquired_at_ms) {
        return token->lease_ms;
    }
    int64_t elapsed = now - token->acquired_at_ms;
    return (elapsed < token->lease_ms) ? (token->lease_ms - elapsed) : 0;
}

/* ── Binary Result Set Codec ── */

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
    if (!res || !out_buf || !out_len || res->column_count < 0 || res->column_count > 4096 ||
        res->row_count < 0 || res->row_count > 1000000) {
        return false;
    }
    if (res->column_count == 0 && res->row_count > 0) {
        return false;
    }
    if (res->column_count > 0 && (!res->column_names || !res->column_types)) {
        return false;
    }
    if (res->row_count > 0 && !res->rows) {
        return false;
    }
    byte_writer_t bw = {0};
    if (!bw_bytes(&bw, "CRMC", 4) || !bw_u32(&bw, 1) || !bw_u32(&bw, (uint32_t)res->column_count) ||
        !bw_u32(&bw, (uint32_t)res->row_count)) {
        corm_free(bw.buf);
        return false;
    }

    for (int c = 0; c < res->column_count; c++) {
        const char* cname = res->column_names[c] ? res->column_names[c] : "";
        size_t      clen_sz = strlen(cname);
        if (clen_sz > UINT32_MAX) {
            corm_free(bw.buf);
            return false;
        }
        uint32_t clen = (uint32_t)clen_sz;
        if (!bw_u32(&bw, clen) || !bw_bytes(&bw, cname, clen) ||
            !bw_u32(&bw, (uint32_t)res->column_types[c])) {
            corm_free(bw.buf);
            return false;
        }
    }

    for (int r = 0; r < res->row_count; r++) {
        if (!res->rows[r]) {
            corm_free(bw.buf);
            return false;
        }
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
                if (v->v.blob.data && v->v.blob.len > UINT32_MAX) {
                    corm_free(bw.buf);
                    return false;
                }
                uint32_t blen = v->v.blob.data ? (uint32_t)v->v.blob.len : 0;
                if (!bw_u32(&bw, blen) || !bw_bytes(&bw, v->v.blob.data, blen)) {
                    corm_free(bw.buf);
                    return false;
                }
                break;
            }
            default: {
                const char* s = v->v.s ? v->v.s : "";
                size_t      slen_sz = strlen(s);
                if (slen_sz > UINT32_MAX) {
                    corm_free(bw.buf);
                    return false;
                }
                uint32_t slen = (uint32_t)slen_sz;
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

    if (cols == 0 && rows > 0) {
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

/* ── Canonical Query Hashing (SHA-256) & Table Versioning ── */

static void
sha256_transform(corm_sha256_ctx_t* ctx, const uint8_t data[64])
{
    static const uint32_t k[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u,
        0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu,
        0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu,
        0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
        0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu,
        0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
        0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u,
        0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u,
        0xc67178f2u};

    uint32_t m[64];
    for (int i = 0, j = 0; i < 16; i++, j += 4) {
        m[i] = ((uint32_t)data[j] << 24) | ((uint32_t)data[j + 1] << 16) |
               ((uint32_t)data[j + 2] << 8) | (uint32_t)data[j + 3];
    }
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = SHA256_ROTR(m[i - 15], 7) ^ SHA256_ROTR(m[i - 15], 18) ^ (m[i - 15] >> 3);
        uint32_t s1 = SHA256_ROTR(m[i - 2], 17) ^ SHA256_ROTR(m[i - 2], 19) ^ (m[i - 2] >> 10);
        m[i] = m[i - 16] + s0 + m[i - 7] + s1;
    }

    uint32_t a = ctx->state[0], b = ctx->state[1], c = ctx->state[2], d = ctx->state[3];
    uint32_t e = ctx->state[4], f = ctx->state[5], g = ctx->state[6], h = ctx->state[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = SHA256_ROTR(e, 6) ^ SHA256_ROTR(e, 11) ^ SHA256_ROTR(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t temp1 = h + S1 + ch + k[i] + m[i];
        uint32_t S0 = SHA256_ROTR(a, 2) ^ SHA256_ROTR(a, 13) ^ SHA256_ROTR(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t temp2 = S0 + maj;
        h = g;
        g = f;
        f = e;
        e = d + temp1;
        d = c;
        c = b;
        b = a;
        a = temp1 + temp2;
    }
    ctx->state[0] += a;
    ctx->state[1] += b;
    ctx->state[2] += c;
    ctx->state[3] += d;
    ctx->state[4] += e;
    ctx->state[5] += f;
    ctx->state[6] += g;
    ctx->state[7] += h;
}

static void
sha256_init(corm_sha256_ctx_t* ctx)
{
    ctx->datalen = 0;
    ctx->bitlen = 0;
    ctx->state[0] = 0x6a09e667u;
    ctx->state[1] = 0xbb67ae85u;
    ctx->state[2] = 0x3c6ef372u;
    ctx->state[3] = 0xa54ff53au;
    ctx->state[4] = 0x510e527fu;
    ctx->state[5] = 0x9b05688cu;
    ctx->state[6] = 0x1f83d9abu;
    ctx->state[7] = 0x5be0cd19u;
}

static void
sha256_update(corm_sha256_ctx_t* ctx, const void* data, size_t len)
{
    const uint8_t* p = (const uint8_t*)data;
    for (size_t i = 0; i < len; i++) {
        ctx->data[ctx->datalen++] = p[i];
        if (ctx->datalen == 64) {
            sha256_transform(ctx, ctx->data);
            ctx->bitlen += 512;
            ctx->datalen = 0;
        }
    }
}

static void
sha256_final(corm_sha256_ctx_t* ctx, uint8_t hash[32])
{
    size_t i = ctx->datalen;
    if (ctx->datalen < 56) {
        ctx->data[i++] = 0x80;
        while (i < 56) {
            ctx->data[i++] = 0x00;
        }
    } else {
        ctx->data[i++] = 0x80;
        while (i < 64) {
            ctx->data[i++] = 0x00;
        }
        sha256_transform(ctx, ctx->data);
        memset(ctx->data, 0, 56);
    }
    ctx->bitlen += (uint64_t)ctx->datalen * 8;
    for (int j = 0; j < 8; j++) {
        ctx->data[63 - j] = (uint8_t)((ctx->bitlen >> (j * 8)) & 0xFF);
    }
    sha256_transform(ctx, ctx->data);
    for (int j = 0; j < 8; j++) {
        hash[j * 4 + 0] = (uint8_t)((ctx->state[j] >> 24) & 0xFF);
        hash[j * 4 + 1] = (uint8_t)((ctx->state[j] >> 16) & 0xFF);
        hash[j * 4 + 2] = (uint8_t)((ctx->state[j] >> 8) & 0xFF);
        hash[j * 4 + 3] = (uint8_t)(ctx->state[j] & 0xFF);
    }
}

static void
sha256_str(corm_sha256_ctx_t* ctx, const char* s)
{
    if (!s) {
        uint8_t tag = 0xFF;
        sha256_update(ctx, &tag, 1);
        return;
    }
    uint8_t  tag = 0x01;
    uint64_t len = (uint64_t)strlen(s);
    sha256_update(ctx, &tag, 1);
    sha256_update(ctx, &len, sizeof(len));
    sha256_update(ctx, s, (size_t)len);
}

static void
sha256_value(corm_sha256_ctx_t* ctx, const corm_value_t* v)
{
    if (!v) {
        uint8_t tag = 0xFE;
        sha256_update(ctx, &tag, 1);
        return;
    }
    uint8_t  is_null = v->is_null ? 1 : 0;
    uint32_t t = (uint32_t)v->type;
    sha256_update(ctx, &is_null, 1);
    sha256_update(ctx, &t, sizeof(t));
    if (is_null) {
        return;
    }
    switch (v->type) {
    case CORM_INT:
    case CORM_INT64:
    case CORM_DATETIME:
        sha256_update(ctx, &v->v.i, sizeof(v->v.i));
        break;
    case CORM_FLOAT:
    case CORM_DOUBLE:
        sha256_update(ctx, &v->v.f, sizeof(v->v.f));
        break;
    case CORM_BOOL: {
        uint8_t b = v->v.b ? 1 : 0;
        sha256_update(ctx, &b, 1);
        break;
    }
    case CORM_BLOB: {
        uint64_t blen = (uint64_t)v->v.blob.len;
        sha256_update(ctx, &blen, sizeof(blen));
        if (v->v.blob.data && v->v.blob.len > 0) {
            sha256_update(ctx, v->v.blob.data, v->v.blob.len);
        }
        break;
    }
    default:
        sha256_str(ctx, v->v.s);
        break;
    }
}

static bool
sha256_expr(corm_sha256_ctx_t* ctx, const corm_expr_t* e, int depth)
{
    if (depth > CORM_EXPR_MAX_DEPTH) {
        return false;
    }
    if (!e) {
        uint8_t tag = 0xFD;
        sha256_update(ctx, &tag, 1);
        return true;
    }
    uint32_t et = (uint32_t)e->type;
    sha256_update(ctx, &et, sizeof(et));
    switch (e->type) {
    case CORM_EXPR_COLUMN:
        sha256_str(ctx, e->data.col.name);
        break;
    case CORM_EXPR_LITERAL:
        sha256_value(ctx, &e->data.lit.value);
        break;
    case CORM_EXPR_BINOP: {
        uint32_t op = (uint32_t)e->data.bin.op;
        sha256_update(ctx, &op, sizeof(op));
        if (!sha256_expr(ctx, e->data.bin.left, depth + 1) ||
            !sha256_expr(ctx, e->data.bin.right, depth + 1)) {
            return false;
        }
        break;
    }
    case CORM_EXPR_UNOP:
    case CORM_EXPR_NOT: {
        uint32_t op = (uint32_t)e->data.unop.op;
        sha256_update(ctx, &op, sizeof(op));
        if (!sha256_expr(ctx, e->data.unop.operand, depth + 1)) {
            return false;
        }
        break;
    }
    case CORM_EXPR_LIST:
        sha256_update(ctx, &e->data.list.count, sizeof(e->data.list.count));
        for (int i = 0; i < e->data.list.count; i++) {
            sha256_value(ctx, &e->data.list.items[i]);
        }
        break;
    }
    return true;
}

static bool
hash_query_sha256(const corm_t* db, const corm_query_t* q, char out_hex[65])
{
    corm_sha256_ctx_t ctx;
    sha256_init(&ctx);
    if (db) {
        sha256_update(&ctx, db->dsn_hash, sizeof(db->dsn_hash));
    }
    uint32_t bt = (db && db->backend) ? (uint32_t)db->backend->type : 0xFFFFFFFFu;
    sha256_update(&ctx, &bt, sizeof(bt));
    sha256_str(&ctx, q->model ? q->model->table_name : NULL);
    uint32_t op = (uint32_t)q->op;
    sha256_update(&ctx, &op, sizeof(op));
    uint8_t flags = (uint8_t)((q->distinct ? 1 : 0) | (q->unscoped ? 2 : 0));
    sha256_update(&ctx, &flags, 1);
    sha256_update(&ctx, &q->limit, sizeof(q->limit));
    sha256_update(&ctx, &q->offset, sizeof(q->offset));
    sha256_str(&ctx, q->select_cols.len > 0 ? q->select_cols.buf : "");
    sha256_str(&ctx, q->where.len > 0 ? q->where.buf : "");
    sha256_str(&ctx, q->order.len > 0 ? q->order.buf : "");
    sha256_str(&ctx, q->group.len > 0 ? q->group.buf : "");
    sha256_str(&ctx, q->having.len > 0 ? q->having.buf : "");
    sha256_str(&ctx, q->joins.len > 0 ? q->joins.buf : "");
    sha256_update(&ctx, &q->select_field_count, sizeof(q->select_field_count));
    for (int i = 0; i < q->select_field_count; i++) {
        sha256_str(&ctx, q->select_fields[i]);
    }
    sha256_update(&ctx, &q->order_count, sizeof(q->order_count));
    for (int i = 0; i < q->order_count; i++) {
        uint8_t desc = q->order_items[i].desc ? 1 : 0;
        sha256_str(&ctx, q->order_items[i].field);
        sha256_update(&ctx, &desc, 1);
    }
    if (!sha256_expr(&ctx, q->expr_where, 0)) {
        return false;
    }
    sha256_update(&ctx, &q->param_count, sizeof(q->param_count));
    for (int i = 0; i < q->param_count; i++) {
        sha256_value(&ctx, &q->params[i]);
    }

    uint8_t digest[32];
    sha256_final(&ctx, digest);
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        out_hex[i * 2] = hex[(digest[i] >> 4) & 0xF];
        out_hex[i * 2 + 1] = hex[digest[i] & 0xF];
    }
    out_hex[64] = '\0';
    return true;
}

static corm_err_t
format_ver_key_prefix(const char* prefix, const char* table_name, char* buf, size_t bufsz)
{
    int n = snprintf(buf, bufsz, "%s:ver:%s", prefix, table_name);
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
    char ver_str[32] = "0";
    if (ver_override && ver_override[0]) {
        int vn = snprintf(ver_str, sizeof(ver_str), "%s", ver_override);
        if (vn < 0 || (size_t)vn >= sizeof(ver_str)) {
            return CORM_ERR_BOUNDS;
        }
    } else {
        corm_err_t verr =
            read_table_version(c, prefix, q->model->table_name, ver_str, sizeof(ver_str));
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
    if (!hash_query_sha256(db, q, qhex)) {
        return CORM_ERR_BOUNDS;
    }
    int n =
        snprintf(key_buf, key_bufsz, "%s:q:%s:v%s:%s", prefix, q->model->table_name, ver_str, qhex);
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
corm_attach_cache(corm_t* db, corm_cache_t* cache, corm_cache_config_t cfg)
{
    if (!db || !cache || !cache->ops) {
        return CORM_ERR_NULL;
    }
    const char* pfx = (cfg.key_prefix && cfg.key_prefix[0]) ? cfg.key_prefix : "corm";
    if (strlen(pfx) >= sizeof(db->cache_prefix)) {
        return CORM_ERR_BOUNDS;
    }
    if (!is_valid_cache_prefix(pfx)) {
        return CORM_ERR_TYPE;
    }
    pthread_mutex_lock(&db->backend_lock);
    db->cache = cache;
    db->cache_cfg = cfg;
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

void
corm_sha256_bytes(const void* data, size_t len, uint8_t out[32])
{
    corm_sha256_ctx_t ctx;
    sha256_init(&ctx);
    if (data && len > 0) {
        sha256_update(&ctx, data, len);
    }
    sha256_final(&ctx, out);
}

static bool
query_uses_uncacheable_multi_table(const corm_query_t* q)
{
    if (!q) {
        return true;
    }
    if (q->joins.len > 0) {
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
            corm_set_error(db,
                           err,
                           "Cache query key build failed for table '%s'",
                           q->model ? q->model->table_name : "unknown");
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
            corm_set_error(db,
                           err,
                           "Cache get failed for table '%s'",
                           q->model ? q->model->table_name : "unknown");
        }
        return fail_open ? CORM_ERR_NOTFOUND : err;
    }

    corm_err_t derr = result_decode((const uint8_t*)raw, raw_len, out);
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
    if (read_table_version(c, prefix, q->model->table_name, cur_ver, sizeof(cur_ver)) != CORM_OK ||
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
    if (!result_encode(res, &raw, &raw_len)) {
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
            corm_set_error(db, ierr, "Cache invalidation failed for table '%s'", table_name);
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
