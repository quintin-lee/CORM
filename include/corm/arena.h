/**
 * @file arena.h
 * @brief Experimental bump-pointer arena allocator for short-lived query/result allocations.
 */
#ifndef CORM_ARENA_H
#define CORM_ARENA_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @experimental
 *
 * Arena allocator — O(1) bump-pointer allocation with bulk reset.
 *
 * NOT part of the libcorm library target; compiled only for test_arena.
 * API may change without notice. Do not use in production code.
 *
 * All allocations within an arena share a single underlying memory chunk.
 * Resetting the arena is O(1): simply advance the pointer back to the start.
 * This eliminates N individual malloc/free calls for objects that share a
 * lifecycle (e.g. a query builder's temporary strbufs and params).
 *
 * Thread safety: NOT thread-safe. Use one arena per thread.
 */
typedef struct corm_arena corm_arena_t;

/**
 * Create a new arena with the given initial capacity.
 * Returns CORM_OK on success, CORM_ERR_NOMEM on failure.
 */
int corm_arena_create(size_t initial_capacity, corm_arena_t** out_arena);

/**
 * Destroy the arena and free all underlying memory.
 */
void corm_arena_destroy(corm_arena_t* arena);

/**
 * Allocate `size` bytes from the arena, aligned to 8-byte boundaries.
 * Returns NULL on OOM.
 */
void* corm_arena_alloc(corm_arena_t* arena, size_t size);

/**
 * Allocate `n * size` bytes (zero-initialized), aligned to 8-byte boundaries.
 * Returns NULL on OOM.
 */
void* corm_arena_calloc(corm_arena_t* arena, size_t n, size_t size);

/**
 * Reset the arena to the beginning. All allocations are invalidated.
 * O(1). Does NOT free the underlying memory.
 */
void corm_arena_reset(corm_arena_t* arena);

/**
 * Returns the number of bytes allocated since last reset.
 */
size_t corm_arena_used(corm_arena_t* arena);

/**
 * Returns the total capacity of the arena's underlying buffer.
 */
size_t corm_arena_capacity(corm_arena_t* arena);

/**
 * Round-trip: create + alloc + destroy in one call.
 * Useful for one-shot allocations.
 */
void* corm_arena_alloc_once(size_t size);

#ifdef __cplusplus
}
#endif

#endif /* CORM_ARENA_H */
