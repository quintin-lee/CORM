/**
 * @file stmt_cache.h
 * @brief Internal thread-safe O(1) hash + O(1) LRU prepared statement cache interface.
 */
#ifndef CORM_STMT_CACHE_H
#define CORM_STMT_CACHE_H

#include "corm/types.h"
#include <pthread.h>
#include <stddef.h>

/* Hash bucket count for O(1) lookup — must be power of 2 */
#define CORM_STMT_HASH_BUCKETS 64

typedef struct corm_stmt_entry {
    char*                   sql;
    void*                   stmt;
    struct corm_stmt_entry* prev;      /* LRU doubly-linked list */
    struct corm_stmt_entry* next;      /* LRU doubly-linked list */
    struct corm_stmt_entry* hash_next; /* hash bucket chain */
} corm_stmt_entry_t;

typedef struct {
    size_t             capacity;
    size_t             size;
    corm_stmt_entry_t* head;                            /* LRU list: most recently used */
    corm_stmt_entry_t* tail;                            /* LRU list: least recently used */
    void (*entry_destroy_fn)(void* stmt);
    pthread_mutex_t    lock;
    corm_stmt_entry_t* buckets[CORM_STMT_HASH_BUCKETS]; /* hash index */
} corm_stmt_cache_t;

/* ── Memory ownership rules ── */
/*
 * corm_stmt_cache_put(): The cache takes ownership of `stmt`. The caller must
 * NOT free `stmt` after a successful put. The cache will call entry_destroy_fn
 * (if set) or free() when the entry is evicted or the cache is destroyed.
 *
 * corm_stmt_cache_get(): Returns the cached stmt pointer. Ownership remains
 * with the cache; the caller must NOT free the returned pointer.
 *
 * corm_stmt_cache_remove(): Removes the entry from the cache and transfers
 * ownership of `stmt` to the caller. The caller is responsible for freeing
 * the returned pointer (using entry_destroy_fn semantics or free()).
 *
 * entry_destroy_fn: Called by the cache when an entry is evicted or destroyed.
 * If NULL, the cache will call free() on the stmt pointer.
 */

corm_err_t corm_stmt_cache_create(size_t capacity, corm_stmt_cache_t** out_cache);
void       corm_stmt_cache_set_destroy_fn(corm_stmt_cache_t* cache, void (*fn)(void*));
void*      corm_stmt_cache_get(corm_stmt_cache_t* cache, const char* sql);
corm_err_t corm_stmt_cache_put(corm_stmt_cache_t* cache, const char* sql, void* stmt);
void*      corm_stmt_cache_remove(corm_stmt_cache_t* cache, const char* sql);
void       corm_stmt_cache_clear(corm_stmt_cache_t* cache);
void       corm_stmt_cache_destroy(corm_stmt_cache_t* cache);

#endif /* CORM_STMT_CACHE_H */
