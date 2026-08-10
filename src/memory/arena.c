#include "corm/arena.h"
#include <stdlib.h>
#include <string.h>

/* ── Arena ── */

struct corm_arena {
    char*  buffer;   /* Allocated memory region */
    size_t capacity; /* Total capacity of buffer */
    size_t used;     /* Bytes allocated so far */
    size_t align;    /* Alignment (always 8) */
};

#define CORM_ARENA_ALIGN 8
#define CORM_ARENA_MIN_CAP (4 * 1024) /* 4 KiB minimum */
#define CORM_ARENA_GROW_FACTOR 2      /* Double on resize */

static inline size_t
corm_align_up(size_t n, size_t align)
{
    return (n + align - 1) & ~(align - 1);
}

int
corm_arena_create(size_t initial_capacity, corm_arena_t** out_arena)
{
    if (!out_arena) {
        return -1;
    }
    if (initial_capacity == 0) {
        initial_capacity = CORM_ARENA_MIN_CAP;
    }

    corm_arena_t* arena = (corm_arena_t*)malloc(sizeof(corm_arena_t));
    if (!arena) {
        return -2;
    }

    arena->buffer = (char*)malloc(initial_capacity);
    if (!arena->buffer) {
        free(arena);
        return -2;
    }

    arena->capacity = initial_capacity;
    arena->used = 0;
    arena->align = CORM_ARENA_ALIGN;
    *out_arena = arena;
    return 0;
}

void
corm_arena_destroy(corm_arena_t* arena)
{
    if (!arena) {
        return;
    }
    free(arena->buffer);
    free(arena);
}

void*
corm_arena_alloc(corm_arena_t* arena, size_t size)
{
    if (!arena || size == 0) {
        return NULL;
    }

    size_t aligned = corm_align_up(size, arena->align);

    if (arena->used + aligned > arena->capacity) {
        /* Grow: try to allocate a larger buffer and copy */
        size_t new_cap = arena->capacity * CORM_ARENA_GROW_FACTOR;
        if (new_cap < arena->used + aligned) {
            new_cap = arena->used + aligned;
        }

        char* new_buf = (char*)realloc(arena->buffer, new_cap);
        if (!new_buf) {
            return NULL;
        }

        arena->buffer = new_buf;
        arena->capacity = new_cap;
    }

    void* ptr = arena->buffer + arena->used;
    arena->used += aligned;
    return ptr;
}

void*
corm_arena_calloc(corm_arena_t* arena, size_t n, size_t size)
{
    if (n == 0 || size == 0) {
        return NULL;
    }

    void* ptr = corm_arena_alloc(arena, n * size);
    if (!ptr) {
        return NULL;
    }
    memset(ptr, 0, n * size);
    return ptr;
}

void
corm_arena_reset(corm_arena_t* arena)
{
    if (!arena) {
        return;
    }
    arena->used = 0;
}

size_t
corm_arena_used(corm_arena_t* arena)
{
    return arena ? arena->used : 0;
}

size_t
corm_arena_capacity(corm_arena_t* arena)
{
    return arena ? arena->capacity : 0;
}

void*
corm_arena_alloc_once(size_t size)
{
    /* One-shot allocation: use malloc directly since arena is destroyed
   * immediately after. Caller must free() the returned pointer. */
    return malloc(size);
}
