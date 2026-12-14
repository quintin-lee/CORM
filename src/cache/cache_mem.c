/**
 * @file cache_mem.c
 * @brief Thread-safe in-memory LRU cache provider with table version counters and locks.
 */
#include "corm/cache.h"
#include "internal/corm_internal.h"
#include "cache_internal.h"

#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ── In-memory cache & distributed lock constants and types ── */

#define MEM_CACHE_BUCKETS 1024
#define MEM_VER_BUCKETS 256
#define MEM_LOCK_BUCKETS 256
#define MEM_LOCK_MAX_ENTRIES 4096
#define MEM_CACHE_MAX_ENTRIES 4096
#define MEM_CACHE_MAX_BYTES (64ULL * 1024ULL * 1024ULL)
/* Table-version keys bypass the LRU path, so their entry count is capped
 * separately to keep ver_buckets bounded against the public corm_cache_set API. */
#define MEM_VER_MAX_ENTRIES 4096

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

typedef struct mem_fence_entry {
    char*                   key;
    uint64_t                seq;
    struct mem_fence_entry* next;
} mem_fence_entry_t;

typedef struct {
    pthread_mutex_t    mu;
    mem_kv_entry_t*    buckets[MEM_CACHE_BUCKETS];
    mem_kv_entry_t*    ver_buckets[MEM_VER_BUCKETS];
    mem_kv_entry_t*    lru_head;
    mem_kv_entry_t*    lru_tail;
    size_t             entry_count;
    size_t             total_bytes;
    size_t             total_meta_bytes;
    size_t             ver_count;
    size_t             max_entries;
    size_t             max_bytes;
    mem_lock_entry_t*  lock_buckets[MEM_LOCK_BUCKETS];
    mem_fence_entry_t* fence_buckets[MEM_LOCK_BUCKETS];
    size_t             lock_count;
    size_t             lock_prune_cursor;
} mem_cache_impl_t;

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
            mc->ver_count--;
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

/* Look up a key in either the separate table-version map or the LRU KV cache. */
static corm_err_t
mem_get(void* impl, const char* key, void** out_data, size_t* out_len)
{
    mem_cache_impl_t* mc = (mem_cache_impl_t*)impl;
    int64_t           now = corm_cache_now_ms();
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

/* Store/overwrite a KV entry (evicting expired or LRU-tail items to stay within caps). */
static corm_err_t
mem_set(void* impl, const char* key, const void* data, size_t len, int64_t ttl_ms)
{
    mem_cache_impl_t* mc = (mem_cache_impl_t*)impl;
    bool              is_ver = is_table_ver_key(key);
    mem_kv_blob_t*    blob = mem_blob_alloc(data, len);
    if (!blob) {
        return CORM_ERR_NOMEM;
    }

    int64_t now = corm_cache_now_ms();
    int64_t exp = corm_cache_add_ttl_ms(now, ttl_ms);

    pthread_mutex_lock(&mc->mu);
    if (is_ver) {
        if (len > mc->max_bytes) {
            pthread_mutex_unlock(&mc->mu);
            mem_blob_release(blob);
            return CORM_ERR_BOUNDS;
        }
        mem_kv_entry_t* ve = mem_find_ver(mc, key);
        if (ve) {
            mem_blob_release(ve->blob);
            ve->blob = blob;
            ve->expires_at_ms = 0;
        } else if (mc->ver_count >= MEM_VER_MAX_ENTRIES) {
            pthread_mutex_unlock(&mc->mu);
            mem_blob_release(blob);
            return CORM_ERR_BOUNDS;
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
            mc->ver_count++;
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

/* Atomically increment a table-version counter under `mc->mu` (eviction-exempt map). */
static corm_err_t
mem_incr_ver_locked(mem_cache_impl_t* mc, const char* key, int64_t* out_val)
{
    mem_kv_entry_t* ve = mem_find_ver(mc, key);
    int64_t         cur = 0;
    if (ve && ve->blob && ve->blob->len > 0 && ve->blob->len < 64) {
        char num_buf[64];
        memcpy(num_buf, ve->blob->data, ve->blob->len);
        num_buf[ve->blob->len] = '\0';
        cur = strtoll(num_buf, NULL, 10);
    }
    if (cur == INT64_MAX) {
        return CORM_ERR_BOUNDS;
    }
    cur++;
    char next_str[32];
    int  slen = snprintf(next_str, sizeof(next_str), "%" PRId64, cur);
    if (slen <= 0) {
        return CORM_ERR_BOUNDS;
    }
    mem_kv_blob_t* nblob = mem_blob_alloc(next_str, (size_t)slen);
    if (!nblob) {
        return CORM_ERR_NOMEM;
    }
    if (ve) {
        mem_blob_release(ve->blob);
        ve->blob = nblob;
    } else if (mc->ver_count >= MEM_VER_MAX_ENTRIES) {
        mem_blob_release(nblob);
        return CORM_ERR_BOUNDS;
    } else {
        ve = (mem_kv_entry_t*)corm_calloc(1, sizeof(mem_kv_entry_t));
        char* kcopy = corm_strdup(key);
        if (!ve || !kcopy) {
            corm_free(ve);
            corm_free(kcopy);
            mem_blob_release(nblob);
            return CORM_ERR_NOMEM;
        }
        ve->key = kcopy;
        ve->blob = nblob;
        mc->ver_count++;
        size_t idx = mem_hash_key_raw(key) & (MEM_VER_BUCKETS - 1);
        ve->hash_next = mc->ver_buckets[idx];
        mc->ver_buckets[idx] = ve;
    }
    if (out_val) {
        *out_val = cur;
    }
    return CORM_OK;
}

/* Atomically increment numeric counter for either version keys or normal KV keys. */
static corm_err_t
mem_incr(void* impl, const char* key, int64_t* out_val)
{
    mem_cache_impl_t* mc = (mem_cache_impl_t*)impl;
    int64_t           now = corm_cache_now_ms();
    bool              is_ver = is_table_ver_key(key);
    pthread_mutex_lock(&mc->mu);
    if (is_ver) {
        corm_err_t vrc = mem_incr_ver_locked(mc, key, out_val);
        pthread_mutex_unlock(&mc->mu);
        return vrc;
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

/* Acquire an exclusive TTL lease lock if absent or expired, and assign an
 * atomic monotonic per-key fencing token under mc->mu. */
static corm_err_t
mem_lock_acquire(
    void* impl, const char* key, const char* token, int64_t ttl_ms, uint64_t* out_fence)
{
    if (out_fence) {
        *out_fence = 0;
    }
    mem_cache_impl_t* mc = (mem_cache_impl_t*)impl;
    int64_t           now = corm_cache_now_ms();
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
    mem_fence_entry_t* fe = NULL;
    for (mem_fence_entry_t* cur = mc->fence_buckets[b]; cur; cur = cur->next) {
        if (strcmp(cur->key, key) == 0) {
            fe = cur;
            break;
        }
    }
    mem_fence_entry_t* new_fe = NULL;
    if (!fe) {
        new_fe = (mem_fence_entry_t*)corm_calloc(1, sizeof(mem_fence_entry_t));
        char* fk = corm_strdup(key);
        if (!new_fe || !fk) {
            corm_free(new_fe);
            corm_free(fk);
            pthread_mutex_unlock(&mc->mu);
            return CORM_ERR_NOMEM;
        }
        new_fe->key = fk;
        new_fe->seq = 0;
    }
    mem_lock_entry_t* nl = (mem_lock_entry_t*)corm_calloc(1, sizeof(mem_lock_entry_t));
    char*             kcopy = corm_strdup(key);
    if (!nl || !kcopy) {
        if (new_fe) {
            corm_free(new_fe->key);
            corm_free(new_fe);
        }
        corm_free(nl);
        corm_free(kcopy);
        pthread_mutex_unlock(&mc->mu);
        return CORM_ERR_NOMEM;
    }
    if (new_fe) {
        new_fe->next = mc->fence_buckets[b];
        mc->fence_buckets[b] = new_fe;
        fe = new_fe;
    }
    fe->seq++;
    if (out_fence) {
        *out_fence = fe->seq;
    }
    nl->key = kcopy;
    snprintf(nl->token, sizeof(nl->token), "%s", token);
    nl->expires_at_ms = corm_cache_add_ttl_ms(now, ttl_ms);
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
    int64_t           now = corm_cache_now_ms();
    size_t            b = mem_lock_bucket(key);
    pthread_mutex_lock(&mc->mu);
    mem_prune_lock_bucket(mc, b, now);
    mem_lock_entry_t** pp = &mc->lock_buckets[b];
    while (*pp) {
        mem_lock_entry_t* l = *pp;
        if (strcmp(l->key, key) == 0) {
            if (!corm_cache_consttime_str_eq(l->token, token)) {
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
    int64_t           now = corm_cache_now_ms();
    size_t            b = mem_lock_bucket(key);
    pthread_mutex_lock(&mc->mu);
    mem_prune_lock_bucket(mc, b, now);
    for (mem_lock_entry_t* l = mc->lock_buckets[b]; l; l = l->next) {
        if (strcmp(l->key, key) == 0) {
            if (!corm_cache_consttime_str_eq(l->token, token)) {
                pthread_mutex_unlock(&mc->mu);
                return CORM_ERR_LOCK;
            }
            l->expires_at_ms = corm_cache_add_ttl_ms(now, ttl_ms);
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
        mem_fence_entry_t* fe = mc->fence_buckets[b];
        while (fe) {
            mem_fence_entry_t* next = fe->next;
            corm_free(fe->key);
            corm_free(fe);
            fe = next;
        }
        mc->fence_buckets[b] = NULL;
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
    .struct_size = sizeof(corm_cache_ops_t),
    .abi_version = CORM_ABI_VERSION,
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

/* ── Public In-Memory Cache Constructor & Configuration ── */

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
