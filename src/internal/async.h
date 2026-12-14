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
    corm_value_t*      params_copy; /**< deep-copied params (freed with query_copy) */
    int                param_count;

    struct corm*        owner_db;   /**< Non-NULL while linked into owner_db->async_head */
    struct corm_future* db_prev; /**< Prev link in owner_db->async_head (guarded by async_lock) */
    struct corm_future* db_next; /**< Next link in owner_db->async_head (guarded by async_lock) */
    struct corm_future* drain_next; /**< Local drain list used during corm_close() */

    pthread_mutex_t lock;
    pthread_cond_t  cond;
    pthread_t       tid;
    int             refs;     /**< 1 = caller handle, +1 while drained by corm_close() */
    int             joined;   /**< 1 once pthread_join + query_copy cleanup finished */
    int             joining;  /**< 1 while a thread is currently inside pthread_join */
    int             completed;
    int             canceled; /**< Set by corm_future_cancel() or corm_close() */
};

#endif                        /* CORM_INTERNAL_ASYNC_H */
