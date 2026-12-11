/**
 * @file pool_alloc.h
 * @brief Experimental fixed-size object pool allocator (corm_objpool_t).
 */
#ifndef CORM_POOL_ALLOC_H
#define CORM_POOL_ALLOC_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @experimental
 *
 * Fixed-size object pool allocator — NOT part of libcorm library target.
 * API may change without notice. Do not use in production code.
 * (Avoid name clash with corm_pool_t in include/corm/pool.h which is
 * the connection pool.)
 *
 * Pre-allocates a pool of N objects of size `obj_size`. Each allocation is O(1)
 * from the free list. Deallocation is also O(1) — push back onto the free list.
 * No individual malloc/free during the pool's lifetime after creation.
 *
 * Thread safety: NOT thread-safe.
 */
typedef struct corm_objpool corm_objpool_t;

/**
 * Create a pool of `count` objects, each `obj_size` bytes.
 * Returns CORM_OK on success, CORM_ERR_NOMEM on failure.
 */
int corm_objpool_create(size_t obj_size, size_t count, corm_objpool_t** out_pool);

/**
 * Destroy the pool and free all memory.
 */
void corm_objpool_destroy(corm_objpool_t* pool);

/**
 * Allocate one object from the pool. Returns NULL if the pool is exhausted.
 */
void* corm_objpool_alloc(corm_objpool_t* pool);

/**
 * Return an object to the pool (push back onto free list).
 * The object must have been allocated from this pool.
 */
void corm_objpool_free(corm_objpool_t* pool, void* ptr);

/**
 * Reset the pool — return all objects to the free list at once. O(1).
 * Does NOT free underlying memory.
 */
void corm_objpool_reset(corm_objpool_t* pool);

/**
 * Returns the number of objects still allocated (not on the free list).
 */
size_t corm_objpool_used(const corm_objpool_t* pool);

#ifdef __cplusplus
}
#endif

#endif /* CORM_POOL_ALLOC_H */
