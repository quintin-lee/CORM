/**
 * @file pool.h
 * @brief Internal connection pool state, LRU idle/active lists, waiter condvar, and health thread.
 */
#ifndef CORM_POOL_H
#define CORM_POOL_H

#include "corm/corm_pub.h"
#include <pthread.h>
#include <stdatomic.h>

typedef struct corm_pool_node {
    corm_t*                db;
    int64_t                created_at_ms;
    int64_t                last_used_at_ms;
    struct corm_pool_node* prev; /**< Previous node in active list (doubly-linked) */
    struct corm_pool_node* next; /**< Next node in active/idle list */
} corm_pool_node_t;

struct corm_pool {
    char*         dsn;
    corm_config_t config;

    /* ── Metrics (thread-safe, lock-free reads) ── */
    atomic_int
        total_count; /**< Total open connections (incremented at open, decremented at close) */
    atomic_int active_count; /**< Connections currently acquired by callers */
    atomic_int waiter_count; /**< Threads currently blocked waiting for a connection */

    /* ── Shared state (protected by lock) ── */
    int               current_open;
    int               idle_count;
    corm_pool_node_t* idle_head;
    corm_pool_node_t* active_head; /**< Checked-out conns: destroy refuses while non-empty,
                                    * release rejects dbs not found here (double-release) */
    pthread_mutex_t   lock;
    pthread_cond_t    cond;
    pthread_cond_t    health_cond;
    pthread_cond_t    drain_cond; /**< Signaled when acquiring drops to 0 during destroy */
    bool              cond_monotonic;
    int               acquiring;  /**< Threads currently inside corm_pool_acquire() */

    /* ── Health checker ── */
    atomic_int   health_check_seq; /**< Incremented each wake cycle; waiters use it as epoch */
    _Atomic bool shutdown;         /**< Set by corm_pool_destroy to abort health checker */
    pthread_t    health_tid;
};

#endif
