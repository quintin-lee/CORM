#include "memory/arena.h"
#include "corm/types.h"
#include <stdalign.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* ── Chunked Arena (never invalidates existing pointers on growth) ── */

typedef struct corm_arena_chunk {
    struct corm_arena_chunk* next;
    size_t                   capacity;
    size_t                   used;
    max_align_t              data[];
} corm_arena_chunk_t;

struct corm_arena {
    corm_arena_chunk_t* head;    /* First chunk (retained across resets) */
    corm_arena_chunk_t* current; /* Active chunk for allocations */
    size_t              align;   /* Alignment (alignof(max_align_t)) */
    size_t              total_used;
    size_t              total_capacity;
};

#define CORM_ARENA_ALIGN (alignof(max_align_t))
#define CORM_ARENA_MIN_CAP (4 * 1024) /* 4 KiB minimum */
#define CORM_ARENA_GROW_FACTOR 2

static inline bool
corm_align_up_checked(size_t n, size_t align, size_t* out)
{
    if (align == 0 || (align & (align - 1)) != 0 || n > SIZE_MAX - (align - 1)) {
        return false;
    }
    *out = (n + align - 1) & ~(align - 1);
    return true;
}

static corm_arena_chunk_t*
arena_chunk_new(size_t cap)
{
    if (cap > SIZE_MAX - offsetof(corm_arena_chunk_t, data)) {
        return NULL;
    }
    corm_arena_chunk_t* ch = (corm_arena_chunk_t*)malloc(offsetof(corm_arena_chunk_t, data) + cap);
    if (!ch) {
        return NULL;
    }
    ch->next = NULL;
    ch->capacity = cap;
    ch->used = 0;
    return ch;
}

int
corm_arena_create(size_t initial_capacity, corm_arena_t** out_arena)
{
    if (!out_arena) {
        return CORM_ERR_NULL;
    }
    if (initial_capacity == 0) {
        initial_capacity = CORM_ARENA_MIN_CAP;
    }
    size_t aligned_cap = 0;
    if (!corm_align_up_checked(initial_capacity, CORM_ARENA_ALIGN, &aligned_cap)) {
        return CORM_ERR_BOUNDS;
    }

    corm_arena_t* arena = (corm_arena_t*)malloc(sizeof(corm_arena_t));
    if (!arena) {
        return CORM_ERR_NOMEM;
    }

    corm_arena_chunk_t* ch = arena_chunk_new(aligned_cap);
    if (!ch) {
        free(arena);
        return CORM_ERR_NOMEM;
    }

    arena->head = ch;
    arena->current = ch;
    arena->align = CORM_ARENA_ALIGN;
    arena->total_used = 0;
    arena->total_capacity = aligned_cap;
    *out_arena = arena;
    return CORM_OK;
}

void
corm_arena_destroy(corm_arena_t* arena)
{
    if (!arena) {
        return;
    }
    corm_arena_chunk_t* ch = arena->head;
    while (ch) {
        corm_arena_chunk_t* nxt = ch->next;
        free(ch);
        ch = nxt;
    }
    free(arena);
}

void*
corm_arena_alloc(corm_arena_t* arena, size_t size)
{
    if (!arena || size == 0 || !arena->current) {
        return NULL;
    }

    size_t aligned = 0;
    if (!corm_align_up_checked(size, arena->align, &aligned)) {
        return NULL;
    }

    corm_arena_chunk_t* ch = arena->current;
    if (aligned > ch->capacity - ch->used) {
        /* Try an existing subsequent chunk first if reset previously kept it */
        corm_arena_chunk_t* next = ch->next;
        while (next && aligned > next->capacity - next->used) {
            next = next->next;
        }
        if (next) {
            arena->current = next;
            ch = next;
        } else {
            size_t new_cap = ch->capacity;
            if (new_cap <= SIZE_MAX / CORM_ARENA_GROW_FACTOR) {
                new_cap *= CORM_ARENA_GROW_FACTOR;
            } else {
                new_cap = SIZE_MAX;
            }
            if (new_cap < aligned) {
                new_cap = aligned;
            }
            corm_arena_chunk_t* fresh = arena_chunk_new(new_cap);
            if (!fresh) {
                return NULL;
            }
            /* Append fresh chunk to tail without moving existing chunks */
            corm_arena_chunk_t* tail = ch;
            while (tail->next) {
                tail = tail->next;
            }
            tail->next = fresh;
            arena->current = fresh;
            if (arena->total_capacity <= SIZE_MAX - new_cap) {
                arena->total_capacity += new_cap;
            } else {
                arena->total_capacity = SIZE_MAX;
            }
            ch = fresh;
        }
    }

    void* ptr = (char*)ch->data + ch->used;
    ch->used += aligned;
    if (arena->total_used <= SIZE_MAX - aligned) {
        arena->total_used += aligned;
    }
    return ptr;
}

void*
corm_arena_calloc(corm_arena_t* arena, size_t n, size_t size)
{
    if (n == 0 || size == 0) {
        return NULL;
    }
    if (n > SIZE_MAX / size) {
        return NULL;
    }
    size_t total = n * size;
    void*  ptr = corm_arena_alloc(arena, total);
    if (!ptr) {
        return NULL;
    }
    memset(ptr, 0, total);
    return ptr;
}

void
corm_arena_reset(corm_arena_t* arena)
{
    if (!arena) {
        return;
    }
    for (corm_arena_chunk_t* ch = arena->head; ch; ch = ch->next) {
        ch->used = 0;
    }
    arena->current = arena->head;
    arena->total_used = 0;
}

size_t
corm_arena_used(corm_arena_t* arena)
{
    return arena ? arena->total_used : 0;
}

size_t
corm_arena_capacity(corm_arena_t* arena)
{
    return arena ? arena->total_capacity : 0;
}

void*
corm_arena_alloc_once(size_t size)
{
    /* One-shot allocation: use malloc directly since arena is destroyed
   * immediately after. Caller must free() the returned pointer. */
    return malloc(size);
}
