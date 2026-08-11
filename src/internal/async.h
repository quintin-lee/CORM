#ifndef CORM_INTERNAL_ASYNC_H
#define CORM_INTERNAL_ASYNC_H

#include <pthread.h>
#include "corm/future.h"
#include "internal/strbuf.h"
#include "corm/query.h"
#include "corm/result.h"

/* ── Internal future state ── */

struct corm_future {
    corm_future_status_t status;
    corm_err_t           err;
    corm_result_t*       result; /**< SELECT result (caller releases) */
    int64_t              affected_rows;

    /* Deep-copied query state for the worker thread */
    struct corm_query query_copy;
    corm_value_t*     params_copy; /**< deep-copied params (freed by worker) */
    int               param_count;

    pthread_mutex_t lock;
    pthread_cond_t  cond;
    pthread_t       tid;
    int             completed;
};

#endif /* CORM_INTERNAL_ASYNC_H */
