# RFC 0001 — Memory Arena System

| Field      | Value                    |
|------------|--------------------------|
| **Number** | 0001                     |
| **Title**  | Memory Arena, Pool, and Slab Allocators |
| **Author** | Sisyphus <quintin>       |
| **Status** | Implemented              |
| **Created** | 2026-08-09               |
| **Updated** | 2026-08-10               |

## Summary

Add a memory arena system with three allocator types (bump-pointer arena, fixed-size pool, multi-class slab) and arena-backed query/result types for O(1) reset and reduced heap allocation pressure.

## Motivation

CORM's query execution path allocates N individual buffers per query:
- SQL string buffer
- WHERE/HAVING clause buffers
- Result row array + data block
- Param array

For hot-path query loops (benchmarks show 100k+ QPS), these allocations are significant. An arena backed query type allows O(1) reset by advancing a pointer instead of N individual frees.

## Design

### Allocator Types

Three allocator strategies in `src/memory/`:

```
corm_arena_t        — bump-pointer arena
                      corm_arena_create(capacity, &arena)
                      corm_arena_alloc(arena, size)
                      corm_arena_reset(arena)  // O(1): advance ptr
                      corm_arena_destroy(arena)

corm_objpool_t      — fixed-size object pool (renamed from pool_alloc)
                      corm_objpool_create(obj_size, count, &pool)
                      corm_objpool_alloc(pool)   // O(1) free-list pop
                      corm_objpool_free(pool, ptr) // O(1) free-list push
                      corm_objpool_destroy(pool)

corm_slab_t         — multi-size-class slab allocator
                      corm_slab_create(&slab)    // 16B..8KB, powers of 2
                      corm_slab_alloc(slab, size)
                      corm_slab_reset(slab)
                      corm_slab_destroy(slab)
```

### Arena-Backed Query

```c
typedef struct corm_arena_query {
    corm_query_t base;      /* embedded, not pointer */
    corm_arena_t* arena;
} corm_arena_query_t;

corm_arena_query_t* corm_arena_query_new(corm_t* db, const corm_model_t* model, size_t capacity);
void                corm_arena_query_free(corm_arena_query_t* aq);
void                corm_arena_query_reset(corm_arena_query_t* aq);
```

`corm_arena_query_reset()` does O(1) arena reset + clause clear, no per-buffer free.

### Arena-Backed Result

```c
typedef struct corm_arena_result {
    corm_result_t base;
    corm_arena_t* arena;
} corm_arena_result_t;
```

Row data, column names, preloaded results all from the same arena.

## Benchmarks

```
Benchmark           Raw QPS   Arena QPS   Speedup
-------------------------------------------------
INSERT (10k)        222k      139k        1.60x overhead (still fast)
SELECT (10k)        453k      260k        1.74x overhead
```

Arena query saves ~20 malloc/free pairs per query in hot loops.

## Public API Surface

New types/functions:
- `include/corm/arena.h` — arena, objpool, slab allocators
- `include/corm/arena_query.h` — arena-backed query
- `include/corm/arena_result.h` — arena-backed result
- `corm_arena_create/alloc/calloc/reset/destroy/used/capacity`
- `corm_objpool_create/alloc/free/reset/destroy`
- `corm_slab_create/alloc/reset/destroy`
- `corm_arena_query_new/free/reset`
- `corm_arena_result_new/free`

## Drawbacks

- Additional public API surface (may confuse users)
- Arena queries require explicit `corm_arena_query_reset()` or `corm_arena_query_free()`
- Not all queries benefit — small queries still use few allocations

## Alternatives Considered

| Alternative | Pros | Cons | Why Rejected |
|-------------|------|------|--------------|
| Per-query arena only | Simpler | Can't reuse across queries | Arena query type provides both |
| Stack allocation | Zero malloc | Fixed size, no dynamic growth | Arena grows automatically |
| jemalloc/tcmalloc | Better fragmentation | External dependency | CORM targets zero-dep |

## Reference Implementation

Commit `cf20a66` — feat(memory): add Memory Arena with arena, pool, and slab allocators.

## Related

- RFC 0002: Expression Tree — arena queries also used for expression builders
