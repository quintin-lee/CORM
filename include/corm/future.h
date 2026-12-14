/**
 * @file future.h
 * @brief Asynchronous query execution handles (corm_future_t) with wait, timeout, and cancellation.
 */
#ifndef CORM_FUTURE_H
#define CORM_FUTURE_H

#include "corm/types.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct corm_query;
struct corm_result;
struct corm_future;

/** Future completion status. */
typedef enum {
    CORM_FUTURE_PENDING, /**< Query has not completed yet */
    CORM_FUTURE_DONE     /**< Query completed (success or error)       */
} corm_future_status_t;

/** Opaque async query future. Created by corm_query_async(); freed by corm_future_free(). */
typedef struct corm_future corm_future_t;

/** Submit a query for async execution. The query is deep-copied internally;
 * the caller may reuse or free the original query immediately after this
 * call. Blocks briefly while a worker thread is started.
 *
 * Relation preloading is not supported on the async path: a query with
 * corm_query_preload() / corm_query_preload_scoped() is rejected with
 * CORM_ERR_UNSUPPORTED on every backend and no future is created.
 *
 * @param query   Query builder to execute (deep-copied at submit time)
 * @param out_future Receives the new future handle (never NULL on success)
 * @return CORM_OK on success; CORM_ERR_UNSUPPORTED if the query has preloads;
 *         CORM_ERR_BUSY if a transaction is open, the handle is closing, or
 *         too many futures are in flight */
CORM_API corm_err_t corm_query_async(const struct corm_query* query, corm_future_t** out_future);

/** Block until the future completes. Returns immediately if already done.
 *  Establishes a happens-before edge with the async worker thread's completion
 *  so subsequent getters (corm_future_get_error, corm_future_get_result,
 *  corm_future_get_affected_rows) observe finalized results on the calling
 *  thread. Safe to call from any thread. */
CORM_API void corm_future_wait(corm_future_t* future);

/** Non-blocking check — returns non-zero when the query has completed.
 * Safe to call from any thread. */
CORM_API int corm_future_ready(corm_future_t* future);

/** Wait up to `timeout_ms` milliseconds for the future to complete.
 * Returns 1 if completed, 0 if timed out, -1 on error (e.g. NULL future).
 * Safe to call from any thread. */
CORM_API int corm_future_wait_timeout(corm_future_t* future, int64_t timeout_ms);

/** Request cancellation of the async query. The worker checks this flag
 * before executing the query; if already running, cancellation is
 * best-effort (depends on backend driver interrupt support). Returns
 * CORM_OK on success, CORM_ERR_NULL if future is NULL. */
CORM_API corm_err_t corm_future_cancel(corm_future_t* future);

/** Get completion status. */
CORM_API corm_future_status_t corm_future_status(corm_future_t* future);

/** Get the error code. CORM_OK means the query succeeded.
 * Must be called after the future is done. */
CORM_API corm_err_t corm_future_get_error(corm_future_t* future);

/** Get the result set. Valid only for SELECT queries. NULL if the
 * operation was INSERT/UPDATE/DELETE, canceled (CORM_ERR_ABORTED), or if an
 * error occurred.
 * After corm_future_wait() / corm_future_wait_timeout() == 1 returns, the
 * returned corm_result_t* is a newly retained reference belonging to the
 * calling thread (completely decoupled from corm_t and corm_future_t). The
 * caller MUST release it with corm_result_release(). */
CORM_API struct corm_result* corm_future_get_result(corm_future_t* future);

/** Get the number of affected rows (INSERT/UPDATE/DELETE).
 * Undefined for SELECT queries. */
CORM_API int64_t corm_future_get_affected_rows(corm_future_t* future);

/** Free the future and all associated resources. If the query is still
 * running, this blocks until the worker thread completes and joins it.
 * Safe to call before, concurrently with, or after corm_close() on the
 * originating connection: if corm_close() already joined the worker thread
 * and detached the future, corm_future_free() frees the future handle
 * without double-joining or touching the closed connection. Call at most
 * once per future handle. */
CORM_API void corm_future_free(corm_future_t* future);

#ifdef __cplusplus
}
#endif

#endif /* CORM_FUTURE_H */
