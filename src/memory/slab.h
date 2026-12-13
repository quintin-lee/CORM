/**
 * @file slab.h
 * @brief Experimental multi-size-class slab allocator (16B–8KB size classes).
 */
#ifndef CORM_SLAB_H
#define CORM_SLAB_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @experimental
 *
 * Slab allocator — NOT part of libcorm library target.
 * API may change without notice. Do not use in production code.
 *
 * Slab allocator — fixed-size object allocator with multiple size classes.
 *
 * Pre-allocates slabs for each supported size class. Allocation is O(1) from
 * the appropriate free list. Deallocation is O(1) push onto the free list.
 *
 * Supported sizes are power-of-two aligned: 16, 32, 64, 128, 256, 512, 1024,
 * 2048, 4096, 8192. For sizes larger than 8192, falls back to arena.
 *
 * Thread safety: NOT thread-safe.
 */
typedef struct corm_slab corm_slab_t;

/** Default number of objects per slab per size class. */
#define CORM_SLAB_DEFAULT_OBJECTS 256

/**
 * Create a new slab allocator.
 */
int corm_slab_create(corm_slab_t** out_slab);

/**
 * Destroy the slab allocator and free all memory.
 */
void corm_slab_destroy(corm_slab_t* slab);

/**
 * Allocate an object of at least `size` bytes from the smallest fitting
 * size class. Returns NULL on OOM.
 */
void* corm_slab_alloc(corm_slab_t* slab, size_t size);

/**
 * Free an object back to its size-class free list.
 */
void corm_slab_free(corm_slab_t* slab, void* ptr);

/**
 * Reset all free lists — all objects return to pools at once. O(1).
 * Does NOT free underlying memory.
 */
void corm_slab_reset(corm_slab_t* slab);

/**
 * Returns total number of objects currently allocated across all size classes.
 */
size_t corm_slab_used(const corm_slab_t* slab);

#ifdef __cplusplus
}
#endif

#endif /* CORM_SLAB_H */
