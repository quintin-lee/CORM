/**
 * @file alloc.c
 * @brief Process-wide atomic allocator hooks and compatibility ctx wrappers.
 */
#include "corm/corm.h"
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "internal/corm_internal.h"

/* Lock-free atomic allocator hooks: corm_set_allocator may run concurrently
 * with allocation calls from pool/async worker threads without lock contention.
 */
static _Atomic(corm_malloc_fn)  g_malloc_fn = malloc;
static _Atomic(corm_realloc_fn) g_realloc_fn = realloc;
static _Atomic(corm_free_fn)    g_free_fn = free;
static _Atomic(corm_strdup_fn)  g_strdup_fn = strdup;

void
corm_set_allocator(corm_malloc_fn  malloc_fn,
                   corm_realloc_fn realloc_fn,
                   corm_free_fn    free_fn,
                   corm_strdup_fn  strdup_fn)
{
    atomic_store_explicit(&g_malloc_fn, malloc_fn ? malloc_fn : malloc, memory_order_release);
    atomic_store_explicit(&g_realloc_fn, realloc_fn ? realloc_fn : realloc, memory_order_release);
    atomic_store_explicit(&g_free_fn, free_fn ? free_fn : free, memory_order_release);
    atomic_store_explicit(&g_strdup_fn, strdup_fn ? strdup_fn : strdup, memory_order_release);
}

void*
corm_malloc(size_t size)
{
    corm_malloc_fn fn = atomic_load_explicit(&g_malloc_fn, memory_order_acquire);
    return fn(size);
}

void*
corm_realloc(void* ptr, size_t size)
{
    corm_realloc_fn fn = atomic_load_explicit(&g_realloc_fn, memory_order_acquire);
    return fn(ptr, size);
}

void
corm_free(void* ptr)
{
    if (ptr) {
        corm_free_fn fn = atomic_load_explicit(&g_free_fn, memory_order_acquire);
        fn(ptr);
    }
}

char*
corm_strdup(const char* s)
{
    if (!s) {
        return NULL;
    }
    corm_strdup_fn fn = atomic_load_explicit(&g_strdup_fn, memory_order_acquire);
    return fn(s);
}

void*
corm_calloc(size_t num, size_t size)
{
    if (size != 0 && num > SIZE_MAX / size) {
        return NULL;
    }
    size_t         total = num * size;
    corm_malloc_fn fn = atomic_load_explicit(&g_malloc_fn, memory_order_acquire);
    void*          ptr = fn(total);
    if (ptr) {
        memset(ptr, 0, total);
    }
    return ptr;
}

/* ── Global allocator routing wrappers ── */

void*
corm_ctx_alloc(corm_t* ctx, size_t size)
{
    (void)ctx;
    return corm_malloc(size);
}

void*
corm_ctx_realloc(corm_t* ctx, void* ptr, size_t size)
{
    (void)ctx;
    return corm_realloc(ptr, size);
}

void
corm_ctx_free(corm_t* ctx, void* ptr)
{
    (void)ctx;
    corm_free(ptr);
}

char*
corm_ctx_strdup(corm_t* ctx, const char* s)
{
    (void)ctx;
    return corm_strdup(s);
}

void*
corm_ctx_calloc(corm_t* ctx, size_t num, size_t size)
{
    (void)ctx;
    return corm_calloc(num, size);
}
