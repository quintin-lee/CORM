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
 *  SQLite clamping defaults:
 *  - Isolated SQLite in-memory DSNs (e.g. `:memory:`, `sqlite3://:memory:`,
 *    or `file:...?mode=memory` without `cache=shared`) are ALWAYS clamped to
 *    `max_open_conns = 1` and `max_idle_conns = 1` so multiple borrows share
 *    the same in-memory database rather than creating isolated copies.
 *  - Writable file-based SQLite DSNs (e.g. `sqlite3:///path/to/app.db`,
 *    `/path/to/app.db`, `sqlite3://file:/path/to/app.db`) are clamped to
 *    `max_open_conns = 1` and `max_idle_conns = 1` by default
 *    (`config->sqlite_single_writer >= 0`, i.e. DEFAULT or ON) so concurrent
 *    writers serialize fairly on the pool FIFO instead of hitting
 *    SQLITE_BUSY / `database is locked` starvation. Set
 *    `config->sqlite_single_writer = CORM_SQLITE_SINGLE_WRITER_OFF` to opt
 *    out, or open a separate read-only pool with `mode=ro` / `immutable=1`
 *    (read-only URIs and shared-cache in-memory URIs are never clamped).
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

/** Acquire a connection from the pool with a per-call timeout.
 *
 *  Same FIFO fairness and shutdown semantics as corm_pool_acquire(), but
 *  @p timeout_ms overrides config.timeout_ms for this single call, so one
 *  caller can demand a tighter (or looser) deadline than the pool default
 *  without affecting other acquirers.
 *
 * @param pool       Pool handle from corm_pool_create()
 * @param out_db     Receives a borrowed corm_t pointer (do NOT call corm_close)
 * @param timeout_ms Per-call timeout in ms; negative = use the pool's
 *                   configured timeout, 0 = block indefinitely
 * @return CORM_OK on success; CORM_ERR_TIMEOUT when no connection became
 *         available within timeout_ms; CORM_ERR_GENERIC during shutdown */
CORM_API corm_err_t corm_pool_acquire_timeout(corm_pool_t*  pool,
                                              struct corm** out_db,
                                              int64_t       timeout_ms);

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

/** Callback function type for corm_pool_set_on_open().
 *
 *  Invoked after the pool dials a NEW connection, before the connection is
 *  tracked/handed to the acquirer. Idle-connection reuse never invokes it.
 *  The hook runs OUTSIDE the pool mutex, so blocking I/O is allowed — the
 *  typical use is applying per-connection dialect setup (PRAGMA / SET).
 *
 * @param pool  Pool that opened the connection
 * @param db    Freshly opened connection (borrowed; do NOT call corm_close)
 * @param ctx   Opaque context pointer passed to corm_pool_set_on_open() */
typedef void (*corm_pool_on_open_fn)(corm_pool_t* pool, struct corm* db, void* ctx);

/** Register an on-open hook that runs after the pool dials a new connection.
 *
 *  Lets callers apply per-connection setup (dialect PRAGMAs, SET statements)
 *  at dial time instead of re-applying it on every borrow. The hook fires
 *  once per physical connection: subsequent acquires that reuse an idle
 *  connection do not re-invoke it. Passing @p fn == NULL clears the hook.
 *  The (fn, ctx) pair is swapped atomically under the pool lock; an
 *  in-flight acquire that snapshotted the old pair keeps using it, so
 *  clearing via @p fn == NULL does NOT wait for already-running invocations
 *  to finish — @p ctx must remain valid until corm_pool_destroy() returns
 *  (or be managed with external synchronization). The hook must NOT re-enter
 *  corm_pool_acquire*() on the same @p pool (would self-deadlock on a
 *  single-connection pool).
 *
 * @param pool Pool handle (NULL is ignored)
 * @param fn   Callback, or NULL to clear
 * @param ctx  Opaque context forwarded to @p fn */
CORM_API void corm_pool_set_on_open(corm_pool_t* pool, corm_pool_on_open_fn fn, void* ctx);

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

/** Destroy the pool, join its health-checker thread, and close all idle connections.
 *
 * Concurrency & shutdown safety:
 * - Refuses with CORM_ERR_BUSY (without toggling shutdown) while any
 *   connection is checked out or being dialed (`active > 0`): release all
 *   borrowed handles via corm_pool_release() and retry.
 * - Safe to call concurrently with in-flight corm_pool_acquire(),
 *   corm_pool_acquire_timeout(), corm_pool_try_acquire(), and
 *   corm_pool_get_stats() calls: once shutdown begins, queued waiters and
 *   in-flight acquirers wake immediately with CORM_ERR_GENERIC, and
 *   corm_pool_destroy() blocks on its drain barrier until all in-flight
 *   acquire calls have exited (`acquiring == 0`).
 * - Joins the background health-reaper pthread before closing idle
 *   connections via corm_close() (outside the pool lock) and freeing @p pool,
 *   leaving zero background threads behind on return.
 * - Do NOT call corm_pool_destroy() concurrently with itself on the same
 *   pool, and do NOT invoke any pool API after corm_pool_destroy() returns
 *   CORM_OK. See docs/THREAD_SAFETY.md for the full concurrency matrix.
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
