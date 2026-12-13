#include "memory/pool_alloc.h"
#include "corm/types.h"
#include <stdalign.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* ── Fixed-size object pool allocator (corm_objpool) ── */

struct corm_objpool {
    size_t   obj_size;     /* Size of each object (aligned) */
    size_t   count;        /* Total objects in pool */
    size_t   used;         /* Objects currently allocated */
    size_t   bitmap_bytes; /* Allocated byte count of alloc_bitmap */
    void*    memory;       /* Pre-allocated memory region */
    void**   free_list;    /* Free list of object pointers */
    uint8_t* alloc_bitmap; /* Per-slot allocation bitmask (prevents double-free) */
};

#define CORM_POOL_ALIGN (alignof(max_align_t))

static inline size_t
pool_align(size_t n)
{
    return (n + CORM_POOL_ALIGN - 1) & ~(CORM_POOL_ALIGN - 1);
}

int
corm_objpool_create(size_t obj_size, size_t count, corm_objpool_t** out_pool)
{
    if (!out_pool) {
        return CORM_ERR_NULL;
    }
    *out_pool = NULL;
    if (count == 0 || obj_size == 0) {
        return CORM_ERR_BOUNDS;
    }

    if (obj_size > SIZE_MAX - (CORM_POOL_ALIGN - 1)) {
        return CORM_ERR_BOUNDS;
    }
    size_t aligned_size = pool_align(obj_size);
    if (aligned_size == 0 || aligned_size > SIZE_MAX / count) {
        return CORM_ERR_BOUNDS;
    }
    if (count > SIZE_MAX / sizeof(void*)) {
        return CORM_ERR_BOUNDS;
    }
    size_t total_mem = aligned_size * count;

    corm_objpool_t* pool = (corm_objpool_t*)malloc(sizeof(corm_objpool_t));
    if (!pool) {
        return CORM_ERR_NOMEM;
    }

    pool->memory = malloc(total_mem);
    if (!pool->memory) {
        free(pool);
        return CORM_ERR_NOMEM;
    }

    pool->obj_size = aligned_size;
    pool->count = count;
    pool->used = 0;

    /* Build free list */
    pool->free_list = (void**)malloc(count * sizeof(void*));
    if (!pool->free_list) {
        free(pool->memory);
        free(pool);
        return CORM_ERR_NOMEM;
    }

    size_t bitmap_bytes = (count - 1) / 8 + 1;
    pool->bitmap_bytes = bitmap_bytes;
    pool->alloc_bitmap = (uint8_t*)calloc(bitmap_bytes, 1);
    if (!pool->alloc_bitmap) {
        free(pool->free_list);
        free(pool->memory);
        free(pool);
        return CORM_ERR_NOMEM;
    }

    for (size_t i = 0; i < count; i++) {
        pool->free_list[i] = (char*)pool->memory + i * aligned_size;
    }

    *out_pool = pool;
    return CORM_OK;
}

void
corm_objpool_destroy(corm_objpool_t* pool)
{
    if (!pool) {
        return;
    }
    free(pool->alloc_bitmap);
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

    void*  obj = pool->free_list[pool->used++];
    size_t idx = (size_t)(((uintptr_t)obj - (uintptr_t)pool->memory) / pool->obj_size);
    pool->alloc_bitmap[idx >> 3] |= (uint8_t)(1U << (idx & 7U));
    return obj;
}

void
corm_objpool_free(corm_objpool_t* pool, void* ptr)
{
    if (!pool || !ptr) {
        return;
    }

    /* Verify ptr is within our memory region using uintptr_t (no UB pointer cmp) */
    uintptr_t base = (uintptr_t)pool->memory;
    uintptr_t p = (uintptr_t)ptr;
    size_t    total = pool->obj_size * pool->count;
    if (p < base || p - base >= total) {
        return;
    }

    /* Check alignment */
    size_t offset = (size_t)(p - base);
    if (offset % pool->obj_size != 0) {
        return;
    }

    size_t  idx = offset / pool->obj_size;
    uint8_t mask = (uint8_t)(1U << (idx & 7U));
    if ((pool->alloc_bitmap[idx >> 3] & mask) == 0) {
        return; /* Already free (double-free guard) */
    }
    pool->alloc_bitmap[idx >> 3] &= (uint8_t)~mask;

    /* Push back onto free list */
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
    if (pool->alloc_bitmap && pool->bitmap_bytes > 0) {
        memset(pool->alloc_bitmap, 0, pool->bitmap_bytes);
    }
    for (size_t i = 0; i < pool->count; i++) {
        pool->free_list[i] = (char*)pool->memory + i * pool->obj_size;
    }
}

size_t
corm_objpool_used(const corm_objpool_t* pool)
{
    return pool ? pool->used : 0;
}
