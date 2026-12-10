#include "corm/pool_alloc.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* ── Fixed-size object pool allocator (corm_objpool) ── */

struct corm_objpool {
    size_t obj_size;  /* Size of each object (aligned) */
    size_t count;     /* Total objects in pool */
    size_t used;      /* Objects currently allocated */
    void*  memory;    /* Pre-allocated memory region */
    void** free_list; /* Free list of object pointers */
};

#define CORM_POOL_ALIGN 8

static inline size_t
pool_align(size_t n)
{
    return (n + CORM_POOL_ALIGN - 1) & ~(CORM_POOL_ALIGN - 1);
}

int
corm_objpool_create(size_t obj_size, size_t count, corm_objpool_t** out_pool)
{
    if (!out_pool || count == 0 || obj_size == 0) {
        return -1;
    }
    *out_pool = NULL;

    if (obj_size > SIZE_MAX - (CORM_POOL_ALIGN - 1)) {
        return -1;
    }
    size_t aligned_size = pool_align(obj_size);
    if (aligned_size == 0 || aligned_size > SIZE_MAX / count) {
        return -1;
    }
    if (count > SIZE_MAX / sizeof(void*)) {
        return -1;
    }
    size_t total_mem = aligned_size * count;

    corm_objpool_t* pool = (corm_objpool_t*)malloc(sizeof(corm_objpool_t));
    if (!pool) {
        return -2;
    }

    pool->memory = malloc(total_mem);
    if (!pool->memory) {
        free(pool);
        return -2;
    }

    pool->obj_size = aligned_size;
    pool->count = count;
    pool->used = 0;

    /* Build free list */
    pool->free_list = (void**)malloc(count * sizeof(void*));
    if (!pool->free_list) {
        free(pool->memory);
        free(pool);
        return -2;
    }

    for (size_t i = 0; i < count; i++) {
        pool->free_list[i] = (char*)pool->memory + i * aligned_size;
    }

    *out_pool = pool;
    return 0;
}

void
corm_objpool_destroy(corm_objpool_t* pool)
{
    if (!pool) {
        return;
    }
    free(pool->free_list);
    free(pool->memory);
    free(pool);
}

void*
corm_objpool_alloc(corm_objpool_t* pool)
{
    if (!pool || pool->used >= pool->count) {
        return NULL;
    }

    void* obj = pool->free_list[pool->used++];
    return obj;
}

void
corm_objpool_free(corm_objpool_t* pool, void* ptr)
{
    if (!pool || !ptr) {
        return;
    }

    /* Verify ptr is within our memory region */
    char* base = (char*)pool->memory;
    char* p = (char*)ptr;
    if (p < base || p >= base + pool->obj_size * pool->count) {
        return;
    }

    /* Check alignment */
    size_t offset = (size_t)(p - base);
    if (offset % pool->obj_size != 0) {
        return;
    }

    /* Push back onto free list — only if not already at max */
    if (pool->used > 0) {
        pool->free_list[--pool->used] = ptr;
    }
}

void
corm_objpool_reset(corm_objpool_t* pool)
{
    if (!pool) {
        return;
    }
    pool->used = 0;
}

size_t
corm_objpool_used(const corm_objpool_t* pool)
{
    return pool ? pool->used : 0;
}
