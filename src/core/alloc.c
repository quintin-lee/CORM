/**
 * @file alloc.c
 * @brief Allocator hooks: process-wide atomics and per-connection (ctx) routing.
 */
#include "corm/corm_pub.h"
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
corm_db_snapshot_allocators(corm_t* db)
{
    if (!db) {
        return;
    }
    atomic_store_explicit(&db->malloc_fn,
                          atomic_load_explicit(&g_malloc_fn, memory_order_acquire),
                          memory_order_release);
    atomic_store_explicit(&db->realloc_fn,
                          atomic_load_explicit(&g_realloc_fn, memory_order_acquire),
                          memory_order_release);
    atomic_store_explicit(
        &db->free_fn, atomic_load_explicit(&g_free_fn, memory_order_acquire), memory_order_release);
    atomic_store_explicit(&db->strdup_fn,
                          atomic_load_explicit(&g_strdup_fn, memory_order_acquire),
                          memory_order_release);
}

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

/* ── Per-connection (ctx) allocator routing ──
 *
 * The four per-connection hooks are _Atomic fields on struct corm, written
 * lock-free by corm_set_connection_allocator (after a global-atomic snapshot)
 * and corm_db_snapshot_allocators (at open time). Reading them is therefore
 * lock-free too — the allocation hot path must not pay a mutex per call.
 * A NULL ctx, or a NULL hook (impossible after open), falls back to the
 * global atomic hook, so NULL ctx is byte-for-byte the pre-T3 behavior. */

void*
corm_ctx_alloc(corm_t* ctx, size_t size)
{
    if (ctx) {
        corm_malloc_fn fn = atomic_load_explicit(&ctx->malloc_fn, memory_order_acquire);
        if (fn) {
            return fn(size);
        }
    }
    return corm_malloc(size);
}

void*
corm_ctx_realloc(corm_t* ctx, void* ptr, size_t size)
{
    if (ctx) {
        corm_realloc_fn fn = atomic_load_explicit(&ctx->realloc_fn, memory_order_acquire);
        if (fn) {
            return fn(ptr, size);
        }
    }
    return corm_realloc(ptr, size);
}

void
corm_ctx_free(corm_t* ctx, void* ptr)
{
    if (!ptr) {
        return;
    }
    if (ctx) {
        corm_free_fn fn = atomic_load_explicit(&ctx->free_fn, memory_order_acquire);
        if (fn) {
            fn(ptr);
            return;
        }
    }
    corm_free(ptr);
}

char*
corm_ctx_strdup(corm_t* ctx, const char* s)
{
    if (!s) {
        return NULL;
    }
    if (ctx) {
        corm_strdup_fn fn = atomic_load_explicit(&ctx->strdup_fn, memory_order_acquire);
        if (fn) {
            return fn(s);
        }
    }
    return corm_strdup(s);
}

void*
corm_ctx_calloc(corm_t* ctx, size_t num, size_t size)
{
    if (size != 0 && num > SIZE_MAX / size) {
        return NULL;
    }
    size_t total = num * size;
    void*  ptr = corm_ctx_alloc(ctx, total);
    if (ptr) {
        memset(ptr, 0, total);
    }
    return ptr;
}
