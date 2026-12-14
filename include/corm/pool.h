/**
 * @file pool.h
 * @brief Thread-safe connection pool lifecycle, acquire/release API, and pool statistics.
 */
#ifndef CORM_POOL_H
#define CORM_POOL_H

#include "corm/config.h"
#include "corm/types.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct corm;
struct corm_pool;

/** Opaque connection pool handle. Created by corm_pool_create(). */
typedef struct corm_pool corm_pool_t;

/** Pool statistics — lock-free snapshot for Prometheus / observability. */
typedef struct corm_pool_stats {
    int      total;        /**< Total open connections (active + idle) */
    int      idle;         /**< Idle connections available for reuse */
    int      active;       /**< Connections currently in use */
    int      waiters;      /**< Number of threads blocked waiting for a connection */
    uint64_t _reserved[4]; /**< Reserved for 1.x ABI stability */
} corm_pool_stats_t;

/** Create a connection pool for the given DSN.
 *
 *  For isolated SQLite in-memory DSNs (e.g. `:memory:`, `sqlite3://:memory:`,
 *  or `file:...?mode=memory` without `cache=shared`), the pool automatically
 *  clamps `max_open_conns = 1` and `max_idle_conns = 1` so multiple borrows
 *  share the same in-memory database rather than creating isolated copies.
 *
 * @param dsn      Database DSN (e.g. "sqlite3://:memory:")
 * @param config   Pool configuration pointer (NULL = CORM_DEFAULT_CONFIG)
 * @param out_pool Receives the new pool handle
 * @return CORM_OK on success, or an error code */
CORM_API corm_err_t corm_pool_create(const char*          dsn,
                                     const corm_config_t* config,
                                     corm_pool_t**        out_pool);

/** Acquire a connection from the pool. Blocks up to config.timeout_ms.
 *
 * Blocked callers are served first-come-first-served: once anyone is queued,
 * new callers (including a thread that just released) queue behind them, so
 * no waiter can be starved past timeout_ms by faster competitors.
 *
 * @param pool   Pool handle from corm_pool_create()
 * @param out_db Receives a borrowed corm_t pointer (do NOT call corm_close)
 * @return CORM_OK on success; CORM_ERR_TIMEOUT when no connection became
 *         available within timeout_ms; CORM_ERR_GENERIC during shutdown */
CORM_API corm_err_t corm_pool_acquire(corm_pool_t* pool, struct corm** out_db);

/** Acquire an idle connection WITHOUT opening a new one or blocking.
 *
 * Never opens: when no idle connection is available the call returns
 * CORM_ERR_BUSY immediately instead of waiting (or dialing a new
 * connection). Safe to call concurrently with corm_pool_destroy(): the
 * call registers on the pool's drain barrier, so destroy waits for it.
 * An idle connection may be handed to a try_acquire caller ahead of
 * threads already queued in corm_pool_acquire(); releasing (or the next
 * acquire cycle) wakes those waiters, so the unfairness is transient.
 *
 * @param pool   Pool handle from corm_pool_create()
 * @param out_db Receives a borrowed corm_t pointer (do NOT call corm_close)
 * @return CORM_OK on success; CORM_ERR_NULL on NULL arguments;
 *         CORM_ERR_BUSY when no idle connection is available;
 *         CORM_ERR_GENERIC during shutdown */
CORM_API corm_err_t corm_pool_try_acquire(corm_pool_t* pool, struct corm** out_db);

/** Return a connection to the pool for reuse.
 *
 * @param pool Pool handle
 * @param db   Connection previously acquired via corm_pool_acquire() */
CORM_API corm_err_t corm_pool_release(corm_pool_t* pool, struct corm* db);

/** Callback function type for corm_pool_with_conn().
 *
 * @param db  Borrowed connection (do NOT call corm_close or corm_pool_release)
 * @param ctx Opaque caller context pointer
 * @return CORM_OK or an error code propagated back to the caller */
typedef corm_err_t (*corm_pool_conn_fn)(struct corm* db, void* ctx);

/** Borrow a connection from the pool, invoke @p fn(db, ctx), and always
 *  release the connection back to the pool before returning.
 *
 *  Prevents leaking pooled connections on early-return error paths.
 *
 * @param pool Pool handle from corm_pool_create()
 * @param fn   Callback to execute with the borrowed connection
 * @param ctx  Opaque context pointer forwarded to @p fn
 * @return CORM_OK on success, or an error code */
CORM_API corm_err_t corm_pool_with_conn(corm_pool_t* pool, corm_pool_conn_fn fn, void* ctx);

/** Get a snapshot of pool statistics — all reads are lock-free except
 * `idle` which is read under the pool mutex for consistency.
 *
 * @param pool      Pool handle
 * @param out_stats Receives the snapshot (never NULL) */
CORM_API void corm_pool_get_stats(const corm_pool_t* pool, corm_pool_stats_t* out_stats);

/** Destroy the pool and all idle connections.
 *
 * Refuses with CORM_ERR_BUSY while connections are checked out: the caller
 * releases everything and retries. Destroying under active borrowers would
 * leak connections and leave dangling corm_t pointers.
 *
 * @param pool Pool handle (may be NULL, returns CORM_OK)
 * @return CORM_OK on success, CORM_ERR_BUSY if connections are checked out */
CORM_API corm_err_t corm_pool_destroy(corm_pool_t* pool);

#if defined(__GNUC__) || defined(__clang__)
/** RAII scope guard cleanup function for corm_pool_t pointers. */
static inline void
corm_auto_pool_cleanup(corm_pool_t** pp)
{
    if (pp && *pp) {
        corm_pool_destroy(*pp);
        *pp = NULL;
    }
}
/** Automatic RAII cleanup macro for pool handles. */
#define CORM_AUTO_POOL corm_pool_t* __attribute__((cleanup(corm_auto_pool_cleanup)))
#endif

#ifdef __cplusplus
}
#endif

#endif /* CORM_POOL_H */
