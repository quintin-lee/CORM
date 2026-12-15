/**
 * @file async.h
 * @brief Internal forwarding header for asynchronous worker thread types.
 */
#ifndef CORM_INTERNAL_ASYNC_H
#define CORM_INTERNAL_ASYNC_H

#include "corm/corm.h"
#include "corm/future.h"
#include "corm/strbuf.h"
#include "corm/result.h"
#include "corm_query_internal.h"
#include <pthread.h>

/** Maximum in-flight futures per connection (async slot capacity). */
#define CORM_ASYNC_MAX_INFLIGHT 64
/** future->canceled flag bit: cancellation requested by user/corm_close(). */
#define CORM_ASYNC_CANCEL_REQ 0x1
/** future->canceled flag bit: backend interrupt already issued. */
#define CORM_ASYNC_INTERRUPT 0x2

/* ── Shared helpers across async.c / future.c ── */
bool       corm__future_is_canceled(corm_future_t* f);
void       corm__future_destroy_final(corm_future_t* f);
void       corm__future_unref(corm_future_t* f);
void       corm__future_join_once(corm_future_t* f);
void       corm__async_wait_and_interrupt(corm_t* db, corm_future_t* f);
void       corm__async_release_slot(corm_t* db);
void       corm__async_unlink_locked(corm_t* db, corm_future_t* f);
corm_err_t corm__async_clone_query(corm_future_t* f, const corm_query_t* src);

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
