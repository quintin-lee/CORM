/**
 * @file arena_result.h
 * @brief Experimental arena-backed result set wrapper for O(1) bulk cleanup.
 */
#ifndef CORM_ARENA_RESULT_H
#define CORM_ARENA_RESULT_H

#include "memory/arena.h"
#include "internal/corm_result_internal.h"
#include "corm/types.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @experimental
 *
 * Arena-backed result set — NOT part of libcorm library target.
 * API may change without notice. Do not use in production code.
 *
 * Arena-backed result set — all row data, column names, and preloaded
 * results are allocated from a single arena. corm_arena_result_free() resets
 * the arena in O(1) instead of N individual free() calls.
 *
 * Lifecycle:
 *   r = corm_arena_result_new(column_count, row_count, initial_arena_cap);
 *   corm_arena_result_next(r); ...
 *   corm_arena_result_free(r);  // resets arena, no per-row free()
 */
typedef struct corm_arena_result {
    corm_result_t base; /* Embed the standard result for compatibility */
    corm_arena_t* arena;
} corm_arena_result_t;

/**
 * Create a new arena-backed result set.
 */
corm_arena_result_t*
corm_arena_result_new(int column_count, int row_count, size_t initial_arena_cap);

/**
 * Free the arena-backed result. Resets the arena in O(1).
 */
void corm_arena_result_free(corm_arena_result_t* r);

#ifdef __cplusplus
}
#endif

#endif /* CORM_ARENA_RESULT_H */
