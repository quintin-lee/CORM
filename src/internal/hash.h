/**
 * @file hash.h
 * @brief String-keyed open-chained hash table using djb2 hashing.
 *
 * Ownership contract: keys are strdup'd/freed internally via CORM allocator hooks;
 * values are borrowed opaque pointers whose lifetime is managed by the caller.
 */
#ifndef CROM_HASH_H
#define CROM_HASH_H

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "corm/corm_pub.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Single hash bucket chain node (owns heap-allocated `key`, borrows `value`). */
typedef struct corm_hash_entry {
    char*                   key;
    void*                   value;
    struct corm_hash_entry* next;
} corm_hash_entry_t;

/** Dynamically resized string-keyed hash table (rehashes at >= 75% load). */
typedef struct {
    corm_hash_entry_t** buckets;
    size_t              size;
    size_t              count;
} corm_hash_t;

#define CORM_HASH_INIT {.buckets = NULL, .size = 0, .count = 0}

/** Initialize `ht` with `initial_size` buckets (defaults to 32 when 0). */
static inline corm_err_t
corm_hash_init(corm_hash_t* ht, size_t initial_size)
{
    if (!ht) {
        return CORM_ERR_NULL;
    }
    if (initial_size == 0) {
        initial_size = 32;
    }
    if (initial_size > SIZE_MAX / sizeof(corm_hash_entry_t*)) {
        return CORM_ERR_BOUNDS;
    }
    ht->buckets = (corm_hash_entry_t**)corm_calloc(initial_size, sizeof(corm_hash_entry_t*));
    if (!ht->buckets) {
        return CORM_ERR_NOMEM;
    }
    ht->size = initial_size;
    ht->count = 0;
    return CORM_OK;
}

/** Compute djb2 hash modulo `bucket_count` (caller must ensure `bucket_count > 0`). */
static inline size_t
corm_hash_str(const char* key, size_t bucket_count)
{
    size_t h = 5381;
    while (*key) {
        h = ((h << 5) + h) + (unsigned char)*key++;
    }
    return h % bucket_count;
}

/** Reallocate bucket array to `new_size` and re-link all existing entries. */
static inline corm_err_t
corm_hash_rehash(corm_hash_t* ht, size_t new_size)
{
    if (!ht) {
        return CORM_ERR_NULL;
    }
    if (new_size == 0 || new_size > SIZE_MAX / sizeof(corm_hash_entry_t*)) {
        return CORM_ERR_BOUNDS;
    }
    corm_hash_entry_t** new_buckets =
        (corm_hash_entry_t**)corm_calloc(new_size, sizeof(corm_hash_entry_t*));
    if (!new_buckets) {
        return CORM_ERR_NOMEM;
    }

    if (ht->buckets) {
        for (size_t i = 0; i < ht->size; i++) {
            corm_hash_entry_t* entry = ht->buckets[i];
            while (entry) {
                corm_hash_entry_t* next = entry->next;
                size_t             new_idx = corm_hash_str(entry->key, new_size);
                entry->next = new_buckets[new_idx];
                new_buckets[new_idx] = entry;
                entry = next;
            }
        }
        corm_free(ht->buckets);
    }

    ht->buckets = new_buckets;
    ht->size = new_size;
    return CORM_OK;
}

/** Insert or overwrite `(key, value)` (copies `key`, borrows `value`); auto-grows at 75% load. */
static inline corm_err_t
corm_hash_insert(corm_hash_t* ht, const char* key, void* value)
{
    if (!ht || !key) {
        return CORM_ERR_NULL;
    }
    if (ht->size == 0 || !ht->buckets) {
        corm_err_t err = corm_hash_init(ht, 32);
        if (err != CORM_OK) {
            return err;
        }
    }
    size_t idx = corm_hash_str(key, ht->size);
    for (corm_hash_entry_t* e = ht->buckets[idx]; e; e = e->next) {
        if (strcmp(e->key, key) == 0) {
            e->value = value;
            return CORM_OK;
        }
    }
    if (ht->count >= ht->size - (ht->size / 4) && ht->size <= SIZE_MAX / 2) {
        (void)corm_hash_rehash(ht, ht->size * 2);
        idx = corm_hash_str(key, ht->size);
    }
    corm_hash_entry_t* entry = (corm_hash_entry_t*)corm_malloc(sizeof(corm_hash_entry_t));
    if (!entry) {
        return CORM_ERR_NOMEM;
    }
    entry->key = corm_strdup(key);
    if (!entry->key) {
        corm_free(entry);
        return CORM_ERR_NOMEM;
    }
    entry->value = value;
    entry->next = ht->buckets[idx];
    ht->buckets[idx] = entry;
    ht->count++;
    return CORM_OK;
}

/** Look up `key` in `ht`; returns borrowed `value` pointer or NULL if absent. */
static inline void*
corm_hash_find(corm_hash_t* ht, const char* key)
{
    if (!ht || !key || ht->size == 0 || !ht->buckets) {
        return NULL;
    }
    size_t             idx = corm_hash_str(key, ht->size);
    corm_hash_entry_t* entry = ht->buckets[idx];
    while (entry) {
        if (strcmp(entry->key, key) == 0) {
            return entry->value;
        }
        entry = entry->next;
    }
    return NULL;
}

/** Remove `key` and free its internal key/node storage (does NOT free `value`). */
static inline void
corm_hash_remove(corm_hash_t* ht, const char* key)
{
    if (!ht || !key || ht->size == 0 || !ht->buckets) {
        return;
    }
    size_t              idx = corm_hash_str(key, ht->size);
    corm_hash_entry_t** pp = &ht->buckets[idx];
    while (*pp) {
        corm_hash_entry_t* entry = *pp;
        if (strcmp(entry->key, key) == 0) {
            *pp = entry->next;
            corm_free(entry->key);
            corm_free(entry);
            ht->count--;
            return;
        }
        pp = &entry->next;
    }
}

/** Free all bucket chains and the bucket array (does NOT free stored `value` pointers). */
static inline void
corm_hash_free(corm_hash_t* ht)
{
    if (!ht) {
        return;
    }
    if (ht->buckets) {
        for (size_t i = 0; i < ht->size; i++) {
            corm_hash_entry_t* entry = ht->buckets[i];
            while (entry) {
                corm_hash_entry_t* next = entry->next;
                corm_free(entry->key);
                corm_free(entry);
                entry = next;
            }
        }
        corm_free(ht->buckets);
    }
    ht->buckets = NULL;
    ht->size = 0;
    ht->count = 0;
}

#ifdef __cplusplus
}
#endif

#endif /* CROM_HASH_H */
