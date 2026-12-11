#include "internal/stmt_cache.h"
#include <stdlib.h>
#include <string.h>

/* djb2 hash — fast, good distribution for SQL strings */
static inline size_t
stmt_hash(const char* sql)
{
    size_t h = 5381;
    while (*sql) {
        h = h * 33 + (unsigned char)*sql++;
    }
    return h & (CORM_STMT_HASH_BUCKETS - 1);
}

/* Insert entry into hash bucket chain */
static inline void
hash_insert(corm_stmt_cache_t* cache, corm_stmt_entry_t* entry)
{
    size_t idx = stmt_hash(entry->sql);
    entry->hash_next = cache->buckets[idx];
    cache->buckets[idx] = entry;
}

/* Remove entry from hash bucket chain */
static inline void
hash_remove(corm_stmt_cache_t* cache, corm_stmt_entry_t* entry)
{
    size_t              idx = stmt_hash(entry->sql);
    corm_stmt_entry_t** pp = &cache->buckets[idx];
    while (*pp) {
        if (*pp == entry) {
            *pp = entry->hash_next;
            entry->hash_next = NULL;
            return;
        }
        pp = &(*pp)->hash_next;
    }
}

/* Find entry in hash bucket — O(1) amortized */
static inline corm_stmt_entry_t*
hash_find(corm_stmt_cache_t* cache, const char* sql)
{
    size_t             idx = stmt_hash(sql);
    corm_stmt_entry_t* e = cache->buckets[idx];
    while (e) {
        if (strcmp(e->sql, sql) == 0) {
            return e;
        }
        e = e->hash_next;
    }
    return NULL;
}

/* Unlink entry from LRU doubly-linked list */
static inline void
lru_unlink(corm_stmt_cache_t* cache, corm_stmt_entry_t* entry)
{
    if (entry->prev) {
        entry->prev->next = entry->next;
    }
    if (entry->next) {
        entry->next->prev = entry->prev;
    }
    if (cache->head == entry) {
        cache->head = entry->next;
    }
    if (cache->tail == entry) {
        cache->tail = entry->prev;
    }
    entry->prev = NULL;
    entry->next = NULL;
}

/* Move entry to head of LRU list (most recently used) */
static inline void
lru_move_to_head(corm_stmt_cache_t* cache, corm_stmt_entry_t* entry)
{
    if (cache->head == entry) {
        return;
    }
    lru_unlink(cache, entry);
    entry->next = cache->head;
    if (cache->head) {
        cache->head->prev = entry;
    }
    cache->head = entry;
    if (!cache->tail) {
        cache->tail = entry;
    }
}

corm_err_t
corm_stmt_cache_create(size_t capacity, corm_stmt_cache_t** out_cache)
{
    if (!out_cache) {
        return CORM_ERR_NULL;
    }
    *out_cache = NULL;
    if (capacity == 0) {
        return CORM_ERR_NULL;
    }

    corm_stmt_cache_t* cache = NULL;
    corm_err_t         err = CORM_OK;

    cache = calloc(1, sizeof(corm_stmt_cache_t));
    if (!cache) {
        return CORM_ERR_NOMEM;
    }

    cache->capacity = capacity;

    if (pthread_mutex_init(&cache->lock, NULL) != 0) {
        err = CORM_ERR_NOMEM;
        goto cleanup;
    }

    *out_cache = cache;
    return CORM_OK;

cleanup:
    free(cache);
    return err;
}

static void*
corm_stmt_cache_get_unlocked(corm_stmt_cache_t* cache, const char* sql)
{
    if (!cache || !sql) {
        return NULL;
    }
    corm_stmt_entry_t* entry = hash_find(cache, sql);
    if (entry) {
        lru_move_to_head(cache, entry);
        return entry->stmt;
    }
    return NULL;
}

void*
corm_stmt_cache_get(corm_stmt_cache_t* cache, const char* sql)
{
    if (!cache || !sql) {
        return NULL;
    }
    pthread_mutex_lock(&cache->lock);
    void* res = corm_stmt_cache_get_unlocked(cache, sql);
    pthread_mutex_unlock(&cache->lock);
    return res;
}

corm_err_t
corm_stmt_cache_put(corm_stmt_cache_t* cache, const char* sql, void* stmt)
{
    if (!cache || !sql || !stmt) {
        return CORM_ERR_NULL;
    }

    pthread_mutex_lock(&cache->lock);

    if (cache->capacity == 0) {
        pthread_mutex_unlock(&cache->lock);
        return CORM_ERR_BOUNDS;
    }

    /* Update existing key cleanly without leaking old or new stmt. */
    corm_stmt_entry_t* existing = hash_find(cache, sql);
    if (existing) {
        lru_move_to_head(cache, existing);
        if (existing->stmt != stmt) {
            if (cache->entry_destroy_fn && existing->stmt) {
                cache->entry_destroy_fn(existing->stmt);
            }
            existing->stmt = stmt;
        }
        pthread_mutex_unlock(&cache->lock);
        return CORM_OK;
    }

    /* Allocate before eviction so OOM leaves existing entries intact. */
    corm_stmt_entry_t* entry = calloc(1, sizeof(corm_stmt_entry_t));
    if (!entry) {
        pthread_mutex_unlock(&cache->lock);
        return CORM_ERR_NOMEM;
    }

    size_t sql_len = strlen(sql);
    entry->sql = malloc(sql_len + 1);
    if (!entry->sql) {
        free(entry);
        pthread_mutex_unlock(&cache->lock);
        return CORM_ERR_NOMEM;
    }
    memcpy(entry->sql, sql, sql_len + 1);
    entry->stmt = stmt;

    /* Evict tail if full */
    while (cache->size >= cache->capacity && cache->tail) {
        corm_stmt_entry_t* evict = cache->tail;
        lru_unlink(cache, evict);
        hash_remove(cache, evict);

        if (cache->entry_destroy_fn && evict->stmt) {
            cache->entry_destroy_fn(evict->stmt);
        }
        free(evict->sql);
        free(evict);
        cache->size--;
    }

    /* Insert at LRU head */
    entry->next = cache->head;
    if (cache->head) {
        cache->head->prev = entry;
    }
    cache->head = entry;
    if (!cache->tail) {
        cache->tail = entry;
    }

    /* Insert into hash index */
    hash_insert(cache, entry);

    cache->size++;
    pthread_mutex_unlock(&cache->lock);
    return CORM_OK;
}

void
corm_stmt_cache_set_destroy_fn(corm_stmt_cache_t* cache, void (*fn)(void*))
{
    if (!cache) {
        return;
    }
    pthread_mutex_lock(&cache->lock);
    cache->entry_destroy_fn = fn;
    pthread_mutex_unlock(&cache->lock);
}

void*
corm_stmt_cache_remove(corm_stmt_cache_t* cache, const char* sql)
{
    if (!cache || !sql) {
        return NULL;
    }
    pthread_mutex_lock(&cache->lock);

    corm_stmt_entry_t* entry = hash_find(cache, sql);
    if (entry) {
        void* stmt = entry->stmt;
        lru_unlink(cache, entry);
        hash_remove(cache, entry);
        free(entry->sql);
        free(entry);
        cache->size--;
        pthread_mutex_unlock(&cache->lock);
        return stmt;
    }

    pthread_mutex_unlock(&cache->lock);
    return NULL;
}

void
corm_stmt_cache_clear(corm_stmt_cache_t* cache)
{
    if (!cache) {
        return;
    }
    pthread_mutex_lock(&cache->lock);
    corm_stmt_entry_t* curr = cache->head;
    void (*destroy_fn)(void*) = cache->entry_destroy_fn;
    cache->head = NULL;
    cache->tail = NULL;
    cache->size = 0;
    memset(cache->buckets, 0, sizeof(cache->buckets));
    pthread_mutex_unlock(&cache->lock);

    while (curr) {
        corm_stmt_entry_t* next = curr->next;
        if (destroy_fn && curr->stmt) {
            destroy_fn(curr->stmt);
        }
        free(curr->sql);
        free(curr);
        curr = next;
    }
}

void
corm_stmt_cache_destroy(corm_stmt_cache_t* cache)
{
    if (!cache) {
        return;
    }
    pthread_mutex_lock(&cache->lock);
    corm_stmt_entry_t* curr = cache->head;
    void (*destroy_fn)(void*) = cache->entry_destroy_fn;
    cache->head = NULL;
    cache->tail = NULL;
    cache->size = 0;
    memset(cache->buckets, 0, sizeof(cache->buckets));
    while (curr) {
        corm_stmt_entry_t* next = curr->next;
        if (destroy_fn && curr->stmt) {
            destroy_fn(curr->stmt);
        }
        free(curr->sql);
        free(curr);
        curr = next;
    }
    pthread_mutex_unlock(&cache->lock);
    pthread_mutex_destroy(&cache->lock);
    free(cache);
}
