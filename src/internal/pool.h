/**
 * @file pool.h
 * @brief Internal connection pool state, LRU idle/active lists, waiter condvar, and health thread.
 */
#ifndef CORM_POOL_INTERNAL_H
#define CORM_POOL_INTERNAL_H

/* The prototypes below use POSIX clockid_t. Under strict -std=c11
 * (__STRICT_ANSI__) glibc/musl hide it unless a POSIX feature macro is set;
 * do that here, before any libc header, but only in that case so normal
 * gnu11 builds keep their default feature set (e.g. timegm() on Darwin). */
#if defined(__STRICT_ANSI__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "corm/corm.h"
#include "corm/pool.h"
#include <pthread.h>
#include <stdatomic.h>
#include <time.h>

typedef struct corm_pool_node {
    corm_t*                db;
    int64_t                created_at_ms;
    int64_t                last_used_at_ms;
    struct corm_pool_node* prev; /**< Previous node in active list (doubly-linked) */
    struct corm_pool_node* next; /**< Next node in active/idle list */
} corm_pool_node_t;

/** One thread blocked in corm_pool_acquire(). Lives on the waiter's stack and
 *  is linked into the pool's FIFO queue; only the queue head may take a
 *  connection, so a thread that just released cannot barge ahead of earlier
 *  waiters. Each waiter has its own condvar so a hand-off wakes exactly one. */
typedef struct corm_pool_waiter {
    pthread_cond_t           cond;
    struct corm_pool_waiter* prev;
    struct corm_pool_waiter* next;
} corm_pool_waiter_t;

struct corm_pool {
    char*         dsn;
    corm_config_t config;

    /* ── Metrics (thread-safe, lock-free reads) ── */
    atomic_int
        total_count; /**< Total open connections (incremented at open, decremented at close) */
    atomic_int active_count; /**< Connections currently acquired by callers */
    atomic_int waiter_count; /**< Threads currently blocked waiting for a connection */

    /* ── Shared state (protected by lock) ── */
    int                 current_open;
    int                 idle_count;
    corm_pool_node_t*   idle_head;
    corm_pool_node_t*   active_head; /**< Checked-out conns: destroy refuses while non-empty,
                                    * release rejects dbs not found here (double-release) */
    corm_pool_waiter_t* wait_head;   /**< FIFO of blocked acquirers (oldest first) */
    corm_pool_waiter_t* wait_tail;
    pthread_mutex_t     lock;
    pthread_cond_t      cond;        /**< Only probes CLOCK_MONOTONIC support; waiters use
                             * their own corm_pool_waiter_t.cond */
    pthread_cond_t      health_cond;
    pthread_cond_t      drain_cond;  /**< Signaled when acquiring drops to 0 during destroy */
    bool                cond_monotonic;
    int                 acquiring;   /**< Threads currently inside corm_pool_acquire() */

    /* On-open hook (swapped atomically under pool->lock by corm_pool_set_on_open) */
    corm_pool_on_open_fn on_open_fn;  /**< Invoked after a NEW connection is dialed */
    void*                on_open_ctx; /**< Opaque context forwarded to on_open_fn */

    /* ── Health checker ── */
    atomic_int   health_check_seq; /**< Incremented each wake cycle; waiters use it as epoch */
    _Atomic bool shutdown;         /**< Set by corm_pool_destroy to abort health checker */
    pthread_t    health_tid;
};

/* ── Shared helpers across pool.c / pool_wait.c ── */
bool              corm__pool_retry_sleep_bounded(long                   base_ns,
                                                 clockid_t              wait_clk,
                                                 bool                   has_deadline,
                                                 const struct timespec* deadline);
struct timespec   corm__pool_deadline_ms(clockid_t clk, int64_t ms);
bool              corm__pool_deadline_expired(clockid_t clk, const struct timespec* deadline);
void              corm__pool_wake_head_locked(corm_pool_t* pool);
void              corm__pool_pass_baton_locked(corm_pool_t* pool);
void              corm__pool_wake_all_locked(corm_pool_t* pool);
void*             corm__pool_health_check(void* arg);
corm_err_t        corm__pool_wait_for_slot_locked(corm_pool_t*           pool,
                                                  clockid_t              wait_clk,
                                                  bool                   has_deadline,
                                                  const struct timespec* deadline);
bool              corm__pool_sanitize_released_conn_locked(corm_t* db);
corm_pool_node_t* corm__pool_evict_stale_idle_locked(corm_pool_t* pool, int64_t* io_now_ms);
int64_t           corm__pool_now_ms(void);
bool              corm__pool_conn_is_stale(const corm_pool_t* pool,
                                           int64_t            created_at,
                                           int64_t            last_used_at,
                                           int64_t            now_ms);

#endif /* CORM_POOL_INTERNAL_H */
