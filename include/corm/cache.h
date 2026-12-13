/**
 * @file cache.h
 * @brief Pluggable read-through query cache (in-memory LRU & Redis) and distributed fencing locks.
 */
#ifndef CORM_CACHE_H
#define CORM_CACHE_H

#include "corm/result.h"
#include "corm/types.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct corm;
struct corm_cache;

/** Query cache attachment policy for a database connection. */
typedef struct corm_cache_config {
    size_t      struct_size;    /**< sizeof(corm_cache_config_t) for ABI compatibility */
    int64_t     default_ttl_ms; /**< Cached query TTL in ms (<= 0 defaults to 60000 ms) */
    int64_t     lock_ttl_ms;    /**< Default lock lease TTL in ms (<= 0 defaults to 10000 ms) */
    const char* key_prefix;     /**< Namespace prefix for cache keys (NULL -> "corm") */
    bool        fail_open;      /**< When true, cache backend errors fall back to DB */
} corm_cache_config_t;

#define CORM_CACHE_DEFAULT_CONFIG {sizeof(corm_cache_config_t), 60000, 10000, "corm", true}

/** Initialize a corm_cache_config_t to CORM_CACHE_DEFAULT_CONFIG with struct_size populated. */
CORM_API void corm_cache_config_init(corm_cache_config_t* cfg);

/** Ownership token returned by corm_lock_acquire().
 *
 *  Distributed lock guarantees:
 *  - Single-instance Redis locks are best-effort advisory leases backed by
 *    server TTL (SET NX PX) and Lua compare-and-delete/pexpire CAS. They do
 *    NOT provide multi-node consensus (Redlock quorum) or linearizable safety
 *    across arbitrary process pauses without downstream fencing validation.
 *  - Always inspect fencing_token (monotonic per key when backend supports
 *    atomic fencing counters) and verify remaining lease time via
 *    corm_lock_remaining_ms() before performing critical side effects;
 *    propagate fencing_token to downstream storage so stale lease holders are
 *    rejected. */
typedef struct corm_lock_token {
    char     key[256];
    char     token[64];
    int64_t  acquired_at_ms; /**< Monotonic timestamp (ms) of last confirmed acquire/renew (0 if
                                unconfirmed) */
    int64_t  lease_ms;       /**< Requested lease duration in ms */
    uint64_t fencing_token;  /**< Monotonic fencing counter per lock key (0 if unavailable) */
    uint64_t _reserved[2];   /**< Reserved for 1.x ABI stability */
} corm_lock_token_t;

/** Virtual table implemented by cache/lock backends (in-memory, Redis, custom). */
typedef struct corm_cache_ops {
    size_t   struct_size; /**< sizeof(corm_cache_ops_t) — required for custom providers */
    uint32_t abi_version; /**< CORM_ABI_VERSION (or 0 to skip version check) */
    corm_err_t (*get)(void* impl, const char* key, void** out_data, size_t* out_len);
    corm_err_t (*set)(void* impl, const char* key, const void* data, size_t len, int64_t ttl_ms);
    corm_err_t (*del)(void* impl, const char* key);
    corm_err_t (*incr)(void* impl, const char* key, int64_t* out_val);
    corm_err_t (*lock_acquire)(
        void* impl, const char* key, const char* token, int64_t ttl_ms, uint64_t* out_fence);
    corm_err_t (*lock_release)(void* impl, const char* key, const char* token);
    corm_err_t (*lock_renew)(void* impl, const char* key, const char* token, int64_t ttl_ms);
    corm_err_t (*ping)(void* impl);
    void (*close)(void* impl);
} corm_cache_ops_t;

/** Opaque pluggable cache and distributed lock provider handle. */
typedef struct corm_cache corm_cache_t;

/* ── Cache & Lock Provider Lifecycle ── */

/** Create a thread-safe in-memory cache and lock provider (no external server). */
CORM_API corm_err_t corm_cache_memory_open(corm_cache_t** out);

/** Create a custom cache/lock provider wrapping a validated corm_cache_ops_t vtable. */
CORM_API corm_err_t corm_cache_custom_open(const char*             name,
                                           const corm_cache_ops_t* ops,
                                           void*                   impl,
                                           corm_cache_t**          out);

/** Adjust max entry count and max payload bytes of an in-memory cache (metadata tracked alongside). */
CORM_API void
corm_cache_memory_set_limits(corm_cache_t* cache, size_t max_entries, size_t max_bytes);

/** Connect to a Redis cache and distributed lock provider.
 *  Supported DSNs: "redis://[user:pass@]host[:port][/db]" or "host:port".
 *  Note: "rediss://" fails closed with CORM_ERR_UNSUPPORTED unless TLS is enabled.
 *  Returns CORM_ERR_NOBACKEND if built without hiredis. */
CORM_API corm_err_t corm_cache_redis_open(const char* dsn, corm_cache_t** out);

/** Verify connectivity to the cache backend. */
CORM_API corm_err_t corm_cache_ping(corm_cache_t* cache);

/** Close and free a cache handle. Detach from any corm_t handles first. */
CORM_API void corm_cache_close(corm_cache_t* cache);

/* ── Low-Level KV Cache API ── */

/** Fetch a raw byte value by key. Caller must free *out_data with corm_free(). */
CORM_API corm_err_t corm_cache_get(corm_cache_t* cache,
                                   const char*   key,
                                   void**        out_data,
                                   size_t*       out_len);

/** Store a raw byte value with TTL in ms (ttl_ms <= 0 means no expiration). */
CORM_API corm_err_t
corm_cache_set(corm_cache_t* cache, const char* key, const void* data, size_t len, int64_t ttl_ms);

/** Delete a key from the cache backend. */
CORM_API corm_err_t corm_cache_del(corm_cache_t* cache, const char* key);

/** Atomically increment an integer counter key by 1. */
CORM_API corm_err_t corm_cache_incr(corm_cache_t* cache, const char* key, int64_t* out_val);

/* ── Explicit Distributed Lock API ── */

/** Acquire a distributed lock with lease TTL in ms (<= 0 -> 10000 ms).
 *  Returns CORM_OK and populates out_token (including acquired_at_ms, lease_ms,
 *  and monotonic fencing_token) on success, or CORM_ERR_LOCK if currently held.
 *  On ambiguous transport failures (CORM_ERR_CONN / CORM_ERR_TIMEOUT), out_token->key
 *  and out_token->token are preserved (with acquired_at_ms = 0, fencing_token = 0)
 *  so the caller can invoke corm_lock_release() for idempotent cleanup. */
CORM_API corm_err_t corm_lock_acquire(corm_cache_t*      cache,
                                      const char*        key,
                                      int64_t            ttl_ms,
                                      corm_lock_token_t* out_token);

/** Release a distributed lock if and only if the token matches the current holder. */
CORM_API corm_err_t corm_lock_release(corm_cache_t* cache, const corm_lock_token_t* token);

/** Extend the lease TTL of an active lock and update token->acquired_at_ms /
 *  token->lease_ms on success. */
CORM_API corm_err_t corm_lock_renew(corm_cache_t* cache, corm_lock_token_t* token, int64_t ttl_ms);

/** Compute estimated remaining lease time in ms based on CLOCK_MONOTONIC
 *  (returns 0 if expired, unconfirmed, or token is NULL). */
CORM_API int64_t corm_lock_remaining_ms(const corm_lock_token_t* token);

/* ── Database Read-Through Query Cache Attachment ── */

/** Attach a cache handle to a database connection (caller retains cache ownership).
 *  Passing NULL for @p cfg applies CORM_CACHE_DEFAULT_CONFIG. */
CORM_API corm_err_t corm_attach_cache(struct corm*               db,
                                      corm_cache_t*              cache,
                                      const corm_cache_config_t* cfg);

/** Detach any cache handle from a database connection. */
CORM_API void corm_detach_cache(struct corm* db);

/** Bump the O(1) table version key to invalidate all cached queries for table_name. */
CORM_API corm_err_t corm_cache_invalidate_table(struct corm* db, const char* table_name);

#ifdef __cplusplus
}
#endif

#endif /* CORM_CACHE_H */
