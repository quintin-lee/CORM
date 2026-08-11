#ifndef CORM_FUTURE_H
#define CORM_FUTURE_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#include <pthread.h>
#include "types.h"

struct corm_query;
struct corm_result;

/** Future completion status. */
typedef enum {
    CORM_FUTURE_PENDING, /**< Query has not completed yet */
    CORM_FUTURE_DONE     /**< Query completed (success or error)       */
} corm_future_status_t;

/** Opaque async query future. Created by corm_query_async(); freed by
 * corm_future_free(). All fields accessed through the public API. */
typedef struct corm_future {
    corm_future_status_t status;
    corm_err_t           err;
    struct corm_result*  result;    /**< SELECT result (caller releases)    */
    int64_t              affected_rows;

    struct corm_query* query_copy;  /**< deep-copied query state for worker */
    corm_value_t*      params_copy; /**< deep-copied params (freed by worker) */
    int                param_count;

    pthread_mutex_t lock;
    pthread_cond_t  cond;
    pthread_t       tid;
    int             completed;
} corm_future_t;

/** Submit a query for async execution. The query is deep-copied internally;
 * the caller may reuse or free the original query immediately after this
 * call. Blocks briefly while a worker thread is started.
 *
 * @param query   Query builder to execute (must remain valid until
 *                corm_future_wait() or corm_future_free() completes)
 * @param out_future Receives the new future handle (never NULL on success)
 * @return CORM_OK on success */
extern corm_err_t corm_query_async(const struct corm_query* query, corm_future_t** out_future);

/** Block until the future completes. Returns immediately if already done. */
extern void corm_future_wait(corm_future_t* future);

/** Non-blocking check — returns true when the query has completed.
 * Safe to call from any thread. */
extern int corm_future_ready(corm_future_t* future);

/** Get completion status. */
extern corm_future_status_t corm_future_status(corm_future_t* future);

/** Get the error code. CORM_OK means the query succeeded.
 * Must be called after the future is done. */
extern corm_err_t corm_future_get_error(corm_future_t* future);

/** Get the result set. Valid only for SELECT queries. NULL if the
 * operation was INSERT/UPDATE/DELETE or if an error occurred.
 * The caller must call corm_result_release() when done. */
extern const struct corm_result* corm_future_get_result(corm_future_t* future);

/** Get the number of affected rows (INSERT/UPDATE/DELETE).
 * Undefined for SELECT queries. */
extern int64_t corm_future_get_affected_rows(corm_future_t* future);

/** Free the future and all associated resources. If the query is still
 * running, this blocks until it completes. */
extern void corm_future_free(corm_future_t* future);

#ifdef __cplusplus
}
#endif

#endif /* CORM_FUTURE_H */
