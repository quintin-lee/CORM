/**
 * @file arena_query.h
 * @brief Experimental arena-backed query state wrapper for O(1) bulk cleanup.
 */
#ifndef CORM_ARENA_QUERY_H
#define CORM_ARENA_QUERY_H

#include "memory/arena.h"
#include "internal/corm_query_internal.h"
#include "corm/types.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @experimental
 *
 * Arena-backed query builder — NOT part of libcorm library target.
 * API may change without notice. Do not use in production code.
 *
 * Opaque database connection handle.
 */
struct corm;

/*
 * Arena-backed query builder — all internal allocations (strbufs, params,
 * temporary buffers) come from a single arena. corm_arena_query_free() resets
 * the arena in O(1) instead of N individual free() calls.
 *
 * Lifecycle:
 *   q = corm_arena_query_new(db, model, initial_arena_cap);
 *   corm_arena_query_find(q, &result);
 *   corm_arena_query_free(q);  // resets arena, no per-field free()
 */
typedef struct corm_arena_query {
    corm_query_t  base; /* Embed the standard query for compatibility */
    corm_arena_t* arena;
} corm_arena_query_t;

/**
 * Create a new arena-backed query. The arena starts at `initial_arena_cap`
 * bytes and grows automatically.
 */
corm_arena_query_t*
corm_arena_query_new(struct corm* db, corm_model_t* model, size_t initial_arena_cap);

/**
 * Free the arena-backed query. Calls corm_arena_reset() to reclaim all memory
 * in O(1), then destroys the arena.
 */
void corm_arena_query_free(corm_arena_query_t* q);

/**
 * Reset the arena-backed query for reuse. All clauses and params are cleared;
 * the arena is not destroyed — it can be reused with a fresh query.
 */
void corm_arena_query_reset(corm_arena_query_t* q);

/**
 * Execute a SELECT and return a result set (arena-backed).
 */
corm_err_t corm_arena_query_find(corm_arena_query_t* q, corm_result_t** out);

#ifdef __cplusplus
}
#endif

#endif /* CORM_ARENA_QUERY_H */
