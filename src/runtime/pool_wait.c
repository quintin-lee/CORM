/**
 * @file pool.c
 * @brief Thread-safe connection pool with LRU idle list, waiter queue, and health reaper thread.
 */
#include "internal/pool.h"
#include "internal/corm_internal.h"
#include <ctype.h>
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* ── Waiter queue, timeouts, and health reaper thread ── */

/* Thread-local seed for rand_r: rand() shares global state and is not
 * required to be thread-safe; concurrent pool acquires from multiple
 * threads must not race on the PRNG. */
static _Thread_local unsigned int corm_jitter_seed = 0;

/* EINTR-safe sleep: nanosleep may return early when a signal arrives;
 * resume with the remaining time instead of waking up early. */
static void
corm_sleep_ns(struct timespec req)
{
    struct timespec rem = req;
    while (nanosleep(&rem, &rem) == -1 && errno == EINTR) {
    }
}

/* Retry sleep with random jitter (50% of base_ns), clamped to the caller's
 * remaining deadline when has_deadline is true. Returns false if expired. */
bool
pool_retry_sleep_bounded(long                   base_ns,
                         clockid_t              wait_clk,
                         bool                   has_deadline,
                         const struct timespec* deadline)
{
    if (corm_jitter_seed == 0) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        corm_jitter_seed = (unsigned int)(now.tv_nsec ^ (intptr_t)&corm_jitter_seed);
        if (corm_jitter_seed == 0) {
            corm_jitter_seed = 0x9e3779b9u;
        }
    }
    long jitter = (long)(((double)rand_r(&corm_jitter_seed) / RAND_MAX) * (base_ns / 2));
    long sleep_ns = base_ns + jitter;

    if (has_deadline) {
        struct timespec now;
        clock_gettime(wait_clk, &now);
        int64_t dsec = (int64_t)deadline->tv_sec - (int64_t)now.tv_sec;
        int64_t dnsec = (int64_t)deadline->tv_nsec - (int64_t)now.tv_nsec;
        if (dsec < 0 || (dsec == 0 && dnsec <= 0)) {
            return false;
        }
        if (dsec == 0 && dnsec < sleep_ns) {
            sleep_ns = (long)dnsec;
        } else if (dsec == 1 && dnsec < 0) {
            int64_t rem = 1000000000LL + dnsec;
            if (rem <= 0) {
                return false;
            }
            if (rem < sleep_ns) {
                sleep_ns = (long)rem;
            }
        }
    }

    struct timespec ts = {.tv_sec = 0, .tv_nsec = sleep_ns};
    corm_sleep_ns(ts);
    return true;
}

struct timespec
pool_deadline_ms(clockid_t clk, int64_t ms)
{
    struct timespec ts;
    clock_gettime(clk, &ts);
    if (ms <= 0) {
        return ts;
    }
    int64_t add_sec = ms / 1000;
    int64_t add_nsec = (ms % 1000) * 1000000LL;
    if (ts.tv_nsec >= 1000000000L - add_nsec) {
        add_sec += 1;
        ts.tv_nsec -= (1000000000L - add_nsec);
    } else {
        ts.tv_nsec += add_nsec;
    }
    /* Clamp deadline cleanly (~100 years max) to prevent time_t signed overflow
   */
    const int64_t max_delta_sec = 3153600000LL;
    if (add_sec > max_delta_sec || (int64_t)ts.tv_sec > INT64_MAX - max_delta_sec) {
        ts.tv_sec = (time_t)((int64_t)ts.tv_sec <= INT64_MAX - max_delta_sec
                                 ? (int64_t)ts.tv_sec + max_delta_sec
                                 : INT64_MAX);
    } else {
        ts.tv_sec = (time_t)((int64_t)ts.tv_sec + add_sec);
    }
    return ts;
}

bool
pool_deadline_expired(clockid_t clk, const struct timespec* deadline)
{
    struct timespec now;
    clock_gettime(clk, &now);
    return (now.tv_sec > deadline->tv_sec) ||
           (now.tv_sec == deadline->tv_sec && now.tv_nsec >= deadline->tv_nsec);
}

/* ── FIFO waiter queue (all helpers require pool->lock) ── */

/* True when an acquirer could proceed right now: an idle connection exists or
 * another one may be opened under max_open_conns. */
static bool
pool_slot_available_locked(const corm_pool_t* pool)
{
    return pool->idle_head != NULL || pool->config.max_open_conns <= 0 ||
           pool->current_open < pool->config.max_open_conns;
}

/* Wake the oldest waiter (if any) so it can re-check for a slot. */
void
pool_wake_head_locked(corm_pool_t* pool)
{
    if (pool->wait_head) {
        pthread_cond_signal(&pool->wait_head->cond);
    }
}

/* Pass the baton: if capacity is still left after the caller took (or gave
 * up) its turn, the next waiter must not sleep through it. */
void
pool_pass_baton_locked(corm_pool_t* pool)
{
    if (pool->wait_head && pool_slot_available_locked(pool)) {
        pool_wake_head_locked(pool);
    }
}

/* Wake every waiter (shutdown). */
void
pool_wake_all_locked(corm_pool_t* pool)
{
    for (corm_pool_waiter_t* w = pool->wait_head; w; w = w->next) {
        pthread_cond_signal(&w->cond);
    }
}

/* Initialise a waiter's condvar on the same clock as the pool deadlines. */
static int
pool_waiter_init(const corm_pool_t* pool, corm_pool_waiter_t* w)
{
    w->prev = NULL;
    w->next = NULL;
#if !defined(__APPLE__) && !defined(_WIN32)
    if (pool->cond_monotonic) {
        pthread_condattr_t attr;
        if (pthread_condattr_init(&attr) != 0) {
            return -1;
        }
        int rc = pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
        if (rc == 0) {
            rc = pthread_cond_init(&w->cond, &attr);
        }
        pthread_condattr_destroy(&attr);
        return rc;
    }
#else
    (void)pool;
#endif
    return pthread_cond_init(&w->cond, NULL);
}

static void
pool_waiter_enqueue_locked(corm_pool_t* pool, corm_pool_waiter_t* w)
{
    w->prev = pool->wait_tail;
    w->next = NULL;
    if (pool->wait_tail) {
        pool->wait_tail->next = w;
    } else {
        pool->wait_head = w;
    }
    pool->wait_tail = w;
}

static void
pool_waiter_dequeue_locked(corm_pool_t* pool, corm_pool_waiter_t* w)
{
    if (w->prev) {
        w->prev->next = w->next;
    } else {
        pool->wait_head = w->next;
    }
    if (w->next) {
        w->next->prev = w->prev;
    } else {
        pool->wait_tail = w->prev;
    }
    w->prev = NULL;
    w->next = NULL;
}

/* ── Health checker thread ──

   Periodically scans the idle queue and closes stale connections so that
   subsequent acquire() calls see a fresher pool without having to block.
   Runs at roughly min(conn_max_lifetime_ms, idle_timeout_ms) / 4 intervals. */
void*
corm_pool_health_check(void* arg)
{
    corm_pool_t* pool = (corm_pool_t*)arg;
    long         min_ttl_ms = 0;
    if (pool->config.conn_max_lifetime_ms > 0) {
        min_ttl_ms = pool->config.conn_max_lifetime_ms;
    }
    if (pool->config.idle_timeout_ms > 0 &&
        (min_ttl_ms == 0 || pool->config.idle_timeout_ms < min_ttl_ms)) {
        min_ttl_ms = pool->config.idle_timeout_ms;
    }
    clockid_t wait_clk = pool->cond_monotonic ? CLOCK_MONOTONIC : CLOCK_REALTIME;

    while (!atomic_load_explicit(&pool->shutdown, memory_order_acquire)) {
        /* Dynamically adjust check interval based on idle connection count:
     * more idle connections -> check more frequently to reap stale ones;
     * fewer idle connections -> check less often to reduce overhead. */
        long base_interval_ms = 10000;
        if (min_ttl_ms > 0) {
            base_interval_ms = min_ttl_ms / 4;
            if (base_interval_ms < 50) {
                base_interval_ms = 50;
            } else if (base_interval_ms > 30000) {
                base_interval_ms = 30000;
            }
        }
        long interval_ms;
        pthread_mutex_lock(&pool->lock);
        int idle = pool->idle_count;
        pthread_mutex_unlock(&pool->lock);
        if (idle >= 10) {
            interval_ms = base_interval_ms / 2;
        } else if (idle >= 5) {
            interval_ms = base_interval_ms;
        } else if (idle >= 1) {
            interval_ms = base_interval_ms * 2;
        } else {
            interval_ms = base_interval_ms * 4;
        }
        if (interval_ms < 50) {
            interval_ms = 50;
        } else if (interval_ms > 30000) {
            interval_ms = 30000;
        }

        struct timespec deadline = pool_deadline_ms(wait_clk, interval_ms);

        pthread_mutex_lock(&pool->lock);
        while (!atomic_load_explicit(&pool->shutdown, memory_order_acquire)) {
            int rc = pthread_cond_timedwait(&pool->health_cond, &pool->lock, &deadline);
            if (rc != 0) {
                break;
            }
        }
        if (atomic_load_explicit(&pool->shutdown, memory_order_acquire)) {
            pthread_mutex_unlock(&pool->lock);
            break;
        }

        /* Evict stale connections from the idle queue. Collect under lock,
     * close after unlock (mirrors release path): corm_close may block
     * on backend I/O and must not stall acquirers. */
        corm_pool_node_t** pp = &pool->idle_head;
        corm_pool_node_t*  evict_list = NULL;
        int64_t            now_ms = 0;
        int                evicted = 0;
        while (*pp) {
            if (now_ms == 0) {
                struct timespec t;
                clock_gettime(CLOCK_MONOTONIC, &t);
                now_ms = (int64_t)t.tv_sec * 1000 + (int64_t)t.tv_nsec / 1000000;
            }
            corm_pool_node_t* n = *pp;
            bool              stale = false;
            if (pool->config.conn_max_lifetime_ms > 0 &&
                now_ms - n->created_at_ms >= pool->config.conn_max_lifetime_ms) {
                stale = true;
            }
            if (!stale && pool->config.idle_timeout_ms > 0 &&
                now_ms - n->last_used_at_ms >= pool->config.idle_timeout_ms) {
                stale = true;
            }
            if (stale) {
                *pp = n->next;
                pool->idle_count--;
                pool->current_open--;
                atomic_store_explicit(&pool->total_count, pool->current_open, memory_order_release);
                n->next = evict_list;
                evict_list = n;
                evicted++;
            } else {
                pp = &n->next;
            }
        }
        /* Evictions freed slots: hand one to the oldest waiter. */
        if (evicted > 0) {
            pool_wake_head_locked(pool);
        }
        pthread_mutex_unlock(&pool->lock);

        while (evict_list) {
            corm_pool_node_t* nxt = evict_list->next;
            corm_close(evict_list->db);
            free(evict_list);
            evict_list = nxt;
        }
    }
    return NULL;
}

corm_err_t
pool_wait_for_slot_locked(corm_pool_t*           pool,
                          clockid_t              wait_clk,
                          bool                   has_deadline,
                          const struct timespec* deadline)
{
    if (!pool->wait_head && pool_slot_available_locked(pool)) {
        return CORM_OK;
    }
    corm_pool_waiter_t self;
    if (pool_waiter_init(pool, &self) != 0) {
        return CORM_ERR_NOMEM;
    }
    pool_waiter_enqueue_locked(pool, &self);
    atomic_fetch_add_explicit(&pool->waiter_count, 1, memory_order_relaxed);

    corm_err_t err = CORM_OK;
    while (pool->wait_head != &self || !pool_slot_available_locked(pool)) {
        if (atomic_load_explicit(&pool->shutdown, memory_order_acquire)) {
            err = CORM_ERR_GENERIC;
            break;
        }
        if (!has_deadline) {
            pthread_cond_wait(&self.cond, &pool->lock);
            continue;
        }
        if (pool_deadline_expired(wait_clk, deadline)) {
            err = CORM_ERR_TIMEOUT;
            break;
        }
        int rc = pthread_cond_timedwait(&self.cond, &pool->lock, deadline);
        if (rc != 0 && rc != ETIMEDOUT) {
            err = CORM_ERR_GENERIC;
            break;
        }
    }
    /* A shutdown wake-up must never turn into a successful hand-off:
     * corm_pool_destroy only drains threads still inside acquire, so one
     * leaving with a connection would outlive the pool. */
    if (err == CORM_OK && atomic_load_explicit(&pool->shutdown, memory_order_acquire)) {
        err = CORM_ERR_GENERIC;
    }

    pool_waiter_dequeue_locked(pool, &self);
    atomic_fetch_sub_explicit(&pool->waiter_count, 1, memory_order_relaxed);
    pthread_cond_destroy(&self.cond);
    if (err != CORM_OK) {
        /* Giving up our turn must not strand a slot meant for us. */
        pool_pass_baton_locked(pool);
    }
    return err;
}

bool
pool_sanitize_released_conn_locked(corm_t* db)
{
    bool discard_conn = (db->tx_poisoned != 0);
    if (db->tx_depth > 0) {
        corm_err_t rerr = corm_rollback(db);
        if (rerr != CORM_OK || db->tx_depth > 0 || db->tx_poisoned != 0) {
            db->tx_depth = 0;
            db->sp_count = 0;
            db->sp_seq = 0;
            corm_cache_on_tx_rollback(db);
            discard_conn = true;
        }
    }
    if (!discard_conn) {
        db->last_err = CORM_OK;
        corm_ctx_free(db, db->err_msg);
        db->err_msg = NULL;
        corm_ctx_free(db, db->err_sql);
        db->err_sql = NULL;
        db->last_error_sql = NULL;
        db->os_errno = 0;
        db->has_pending_isolation = 0;
        db->tx_poisoned = 0;
        atomic_store_explicit(&db->logger, NULL, memory_order_release);
        atomic_store_explicit(&db->logger_user_data, NULL, memory_order_release);
        corm_detach_cache(db);
    }
    return discard_conn;
}

corm_pool_node_t*
pool_evict_stale_idle_locked(corm_pool_t* pool, int64_t* io_now_ms)
{
    corm_pool_node_t*  stale_list = NULL;
    corm_pool_node_t** pp = &pool->idle_head;

    while (*pp && (pool->config.conn_max_lifetime_ms > 0 || pool->config.idle_timeout_ms > 0)) {
        if (*io_now_ms == 0) {
            *io_now_ms = pool_now_ms();
        }
        corm_pool_node_t* cur = *pp;
        if (pool_conn_is_stale(pool, cur->created_at_ms, cur->last_used_at_ms, *io_now_ms)) {
            *pp = cur->next;
            pool->idle_count--;
            pool->current_open--;
            cur->next = stale_list;
            stale_list = cur;
        } else {
            pp = &cur->next;
        }
    }
    return stale_list;
}
