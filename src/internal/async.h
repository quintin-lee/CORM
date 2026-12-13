/**
 * @file async.h
 * @brief Internal forwarding header for asynchronous worker thread types.
 */
#ifndef CORM_INTERNAL_ASYNC_H
#define CORM_INTERNAL_ASYNC_H

#include "corm/future.h"
#include "corm/strbuf.h"
#include "corm/result.h"
#include "corm_query_internal.h"
#include <pthread.h>

/** Internal state for an asynchronous query future. */
struct corm_future {
    corm_future_status_t status;
    corm_err_t           err;
    struct corm_result*  result;    /**< SELECT result (caller releases) */
    int64_t              affected_rows;

    struct corm_query* query_copy;  /**< deep-copied query state for worker */
    corm_value_t*      params_copy; /**< deep-copied params (freed by worker) */
    int                param_count;

    pthread_mutex_t lock;
    pthread_cond_t  cond;
    pthread_t       tid;
    int             completed;
    int             canceled; /**< Set by corm_future_cancel(); worker checks before execution */
};

#endif                        /* CORM_INTERNAL_ASYNC_H */
