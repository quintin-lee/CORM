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
#include <time.h>

typedef enum {
    POOL_SQLITE_NONE = 0,
    POOL_SQLITE_ISOLATED_MEM,
    POOL_SQLITE_SHARED_MEM,
    POOL_SQLITE_FILE_RO,
    POOL_SQLITE_FILE_RW
} pool_sqlite_dsn_kind_t;

/* ── Create / destroy ── */

/* Track a freshly handed-out connection. Caller must hold pool->lock.
 * Returns CORM_OK or CORM_ERR_NOMEM (list unchanged). */
static corm_err_t
pool_track_active(corm_pool_t* pool, corm_t* db)
{
    corm_pool_node_t* node = malloc(sizeof(corm_pool_node_t));
    if (!node) {
        return CORM_ERR_NOMEM;
    }
    node->db = db;
    node->created_at_ms = 0;
    node->last_used_at_ms = 0;
    node->prev = NULL;
    node->next = pool->active_head;
    if (pool->active_head) {
        pool->active_head->prev = node;
    }
    pool->active_head = node;
    db->pool_node = node;
    return CORM_OK;
}

/* Untrack a released connection. Caller must hold pool->lock.
 * Returns true iff db was checked out (false = double-release / foreign db).
 * Uses db->pool_node for O(1) lookup instead of linear scan. */
static bool
pool_untrack_active(corm_pool_t* pool, corm_t* db)
{
    corm_pool_node_t* node = db->pool_node;
    if (!node || node->db != db) {
        return false;
    }

    /* Unlink from doubly-linked active list */
    if (node->prev) {
        node->prev->next = node->next;
    } else {
        pool->active_head = node->next;
    }
    if (node->next) {
        node->next->prev = node->prev;
    }

    db->pool_node = NULL;
    free(node);
    return true;
}

static bool
pool_has_file_uri_prefix(const char* s)
{
    static const char prefix[] = "file:";
    for (size_t i = 0; i < 5; i++) {
        if (s[i] == '\0' || tolower((unsigned char)s[i]) != (unsigned char)prefix[i]) {
            return false;
        }
    }
    return true;
}

/* Classify a SQLite DSN for pool connection-count clamping:
 * - ISOLATED_MEM (`:memory:`, `file::memory:`, empty `file:` temp DB, or
 *   `file:...?mode=memory` without `cache=shared`): always clamp to 1/1
 *   (separate handles would see empty DBs).
 * - SHARED_MEM (`mode=memory` with `cache=shared`): do not clamp.
 * - FILE_RO (`file:...?mode=ro` or `immutable=1`): read-only file URI; do not
 *   clamp so concurrent WAL readers can share a read pool.
 * - FILE_RW (any other SQLite file path / URI): writable file DB; clamp to 1/1
 *   when config->sqlite_single_writer >= 0 to prevent SQLITE_BUSY starvation. */
static pool_sqlite_dsn_kind_t
pool_dsn_classify_sqlite(const char* dsn)
{
    corm_backend_type_t bt;
    const char*         body = NULL;
    if (corm_dsn_parse(dsn, &bt, &body) != CORM_OK || bt != CORM_BACKEND_SQLITE || !body) {
        return POOL_SQLITE_NONE;
    }
    if (strcmp(body, ":memory:") == 0) {
        return POOL_SQLITE_ISOLATED_MEM;
    }
    if (!pool_has_file_uri_prefix(body)) {
        return POOL_SQLITE_FILE_RW;
    }
    const char* path = body + 5;
    const char* q = strchr(path, '?');
    const char* frag = strchr(path, '#');
    const char* path_end = q ? q : (frag ? frag : path + strlen(path));
    size_t      path_len = (size_t)(path_end - path);
    bool is_mem_path = (path_len == 0) || (path_len == 8 && strncmp(path, ":memory:", 8) == 0);
    bool has_mode_memory = false;
    bool has_mode_ro = false;
    bool has_immutable = false;
    bool has_cache_shared = false;

    if (q) {
        const char* p = q + 1;
        while (*p && *p != '#') {
            const char* end = p;
            while (*end && *end != '&' && *end != '#') {
                end++;
            }
            size_t len = (size_t)(end - p);
            if (len == 11 && strncmp(p, "mode=memory", 11) == 0) {
                has_mode_memory = true;
            } else if (len == 7 && strncmp(p, "mode=ro", 7) == 0) {
                has_mode_ro = true;
            } else if (len == 11 && strncmp(p, "immutable=1", 11) == 0) {
                has_immutable = true;
            } else if (len == 12 && strncmp(p, "cache=shared", 12) == 0) {
                has_cache_shared = true;
            }
            p = (*end == '&') ? end + 1 : end;
        }
    }
    if (is_mem_path || has_mode_memory) {
        return has_cache_shared ? POOL_SQLITE_SHARED_MEM : POOL_SQLITE_ISOLATED_MEM;
    }
    if (has_mode_ro || has_immutable) {
        return POOL_SQLITE_FILE_RO;
    }
    return POOL_SQLITE_FILE_RW;
}

static corm_err_t
pool_init_condvars(corm_pool_t* pool, bool* cond_init, bool* health_cond_init)
{
#if !defined(__APPLE__) && !defined(_WIN32)
    pthread_condattr_t cattr;
    if (pthread_condattr_init(&cattr) == 0) {
        if (pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC) == 0 &&
            pthread_cond_init(&pool->cond, &cattr) == 0) {
            if (pthread_cond_init(&pool->health_cond, &cattr) == 0) {
                pool->cond_monotonic = true;
                *cond_init = true;
                *health_cond_init = true;
            } else {
                pthread_cond_destroy(&pool->cond);
                pool->cond_monotonic = false;
            }
        } else {
            pool->cond_monotonic = false;
        }
        pthread_condattr_destroy(&cattr);
    }
#else
    pool->cond_monotonic = false;
#endif

    if (!*cond_init) {
        if (pthread_cond_init(&pool->cond, NULL) != 0) {
            return CORM_ERR_NOMEM;
        }
        *cond_init = true;
        if (pthread_cond_init(&pool->health_cond, NULL) != 0) {
            return CORM_ERR_NOMEM;
        }
        *health_cond_init = true;
    }
    return CORM_OK;
}

corm_err_t
corm_pool_create(const char* dsn, const corm_config_t* config, corm_pool_t** out_pool)
{
    if (!dsn || !out_pool) {
        return CORM_ERR_NULL;
    }

    corm_config_t local_cfg = CORM_DEFAULT_CONFIG;
    if (config) {
        if (config->struct_size < sizeof(size_t)) {
            return CORM_ERR_MISMATCH;
        }
        size_t copy_sz =
            config->struct_size < sizeof(local_cfg) ? config->struct_size : sizeof(local_cfg);
        memcpy(&local_cfg, config, copy_sz);
        local_cfg.struct_size = sizeof(local_cfg);
    }
    pool_sqlite_dsn_kind_t sqlite_kind = pool_dsn_classify_sqlite(dsn);
    if (sqlite_kind == POOL_SQLITE_ISOLATED_MEM ||
        (sqlite_kind == POOL_SQLITE_FILE_RW && local_cfg.sqlite_single_writer >= 0)) {
        local_cfg.max_open_conns = 1;
        local_cfg.max_idle_conns = 1;
    }

    corm_pool_t* pool = NULL;
    corm_err_t   err = CORM_OK;
    bool         lock_init = false;
    bool         cond_init = false;
    bool         health_cond_init = false;
    bool         drain_cond_init = false;

    pool = calloc(1, sizeof(corm_pool_t));
    if (!pool) {
        return CORM_ERR_NOMEM;
    }

    pool->dsn = corm_strdup(dsn);
    if (!pool->dsn) {
        err = CORM_ERR_NOMEM;
        goto cleanup;
    }
    pool->config = local_cfg;
    atomic_store_explicit(&pool->total_count, 0, memory_order_relaxed);
    atomic_store_explicit(&pool->active_count, 0, memory_order_relaxed);
    atomic_store_explicit(&pool->waiter_count, 0, memory_order_relaxed);
    atomic_store_explicit(&pool->health_check_seq, 0, memory_order_relaxed);
    atomic_store_explicit(&pool->shutdown, 0, memory_order_relaxed);

    if (pthread_mutex_init(&pool->lock, NULL) != 0) {
        err = CORM_ERR_NOMEM;
        goto cleanup;
    }
    lock_init = true;

    err = pool_init_condvars(pool, &cond_init, &health_cond_init);
    if (err != CORM_OK) {
        goto cleanup;
    }

    if (pthread_cond_init(&pool->drain_cond, NULL) != 0) {
        err = CORM_ERR_NOMEM;
        goto cleanup;
    }
    drain_cond_init = true;

    pool->acquiring = 0;

    /* Start background health checker */
    if (pthread_create(&pool->health_tid, NULL, corm__pool_health_check, pool) != 0) {
        err = CORM_ERR_GENERIC;
        goto cleanup;
    }

    *out_pool = pool;
    return CORM_OK;

cleanup:
    if (drain_cond_init) {
        pthread_cond_destroy(&pool->drain_cond);
    }
    if (health_cond_init) {
        pthread_cond_destroy(&pool->health_cond);
    }
    if (cond_init) {
        pthread_cond_destroy(&pool->cond);
    }
    if (lock_init) {
        pthread_mutex_destroy(&pool->lock);
    }
    if (pool->dsn) {
        corm_secure_zero(pool->dsn, strlen(pool->dsn));
        corm_free(pool->dsn);
    }
    free(pool);
    return err;
}

corm_err_t
corm_pool_destroy(corm_pool_t* pool)
{
    if (!pool) {
        return CORM_OK;
    }

    /* Check active and in-flight connections under lock before setting shutdown,
   * so we never toggle shutdown transiently on BUSY. */
    pthread_mutex_lock(&pool->lock);
    if (pool->active_head != NULL || pool->current_open > pool->idle_count) {
        pthread_mutex_unlock(&pool->lock);
        return CORM_ERR_BUSY;
    }
    atomic_store_explicit(&pool->shutdown, 1, memory_order_release);
    corm__pool_wake_all_locked(pool);
    pthread_cond_broadcast(&pool->health_cond);
    while (pool->acquiring > 0) {
        pthread_cond_wait(&pool->drain_cond, &pool->lock);
    }
    pthread_mutex_unlock(&pool->lock);

    /* Signal health checker to exit */
    pthread_join(pool->health_tid, NULL);

    pthread_mutex_lock(&pool->lock);
    corm_pool_node_t* curr = pool->idle_head;
    pool->idle_head = NULL;
    pool->idle_count = 0;
    pthread_mutex_unlock(&pool->lock);

    /* Close outside the pool lock: corm_close takes backend locks and may
   * block on I/O; holding pool->lock across it stalls acquirers. */
    while (curr) {
        corm_pool_node_t* next = curr->next;
        corm_close(curr->db);
        free(curr);
        curr = next;
    }
    pthread_mutex_destroy(&pool->lock);
    pthread_cond_destroy(&pool->cond);
    pthread_cond_destroy(&pool->health_cond);
    pthread_cond_destroy(&pool->drain_cond);
    if (pool->dsn) {
        corm_secure_zero(pool->dsn, strlen(pool->dsn));
        corm_free(pool->dsn);
    }
    free(pool);
    return CORM_OK;
}

/* ── Stats (lock-free read of total/active/waiters, mutex-guarded read of idle)
 * ── */

void
corm_pool_get_stats(const corm_pool_t* pool, corm_pool_stats_t* out_stats)
{
    if (!out_stats) {
        return;
    }
    memset(out_stats, 0, sizeof(*out_stats));
    if (!pool) {
        return;
    }
    out_stats->total = (int)atomic_load_explicit(&pool->total_count, memory_order_relaxed);
    out_stats->active = (int)atomic_load_explicit(&pool->active_count, memory_order_relaxed);
    out_stats->waiters = (int)atomic_load_explicit(&pool->waiter_count, memory_order_relaxed);
    /* Read idle under lock to match current_open snapshot */
    pthread_mutex_lock((pthread_mutex_t*)&pool->lock);
    out_stats->idle = pool->idle_count;
    pthread_mutex_unlock((pthread_mutex_t*)&pool->lock);
}

/* ── Acquire ── */

/* Decrement pool->acquiring under pool->lock and wake corm_pool_destroy if 0.
 */
static inline void
pool_acquiring_dec_locked(corm_pool_t* pool)
{
    pool->acquiring--;
    if (pool->acquiring == 0) {
        pthread_cond_broadcast(&pool->drain_cond);
    }
}

int64_t
corm__pool_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + (int64_t)ts.tv_nsec / 1000000;
}

bool
corm__pool_conn_is_stale(const corm_pool_t* pool,
                         int64_t            created_at,
                         int64_t            last_used_at,
                         int64_t            now_ms)
{
    if (pool->config.conn_max_lifetime_ms > 0 &&
        now_ms - created_at >= pool->config.conn_max_lifetime_ms) {
        return true;
    }
    if (pool->config.idle_timeout_ms > 0 && now_ms - last_used_at >= pool->config.idle_timeout_ms) {
        return true;
    }
    return false;
}

static void
pool_close_node_list(corm_pool_node_t* list)
{
    while (list) {
        corm_pool_node_t* nxt = list->next;
        corm_close(list->db);
        free(list);
        list = nxt;
    }
}

static void
pool_release_slot_locked(corm_pool_t* pool)
{
    pool->current_open--;
    atomic_store_explicit(&pool->total_count, pool->current_open, memory_order_release);
    corm__pool_wake_head_locked(pool);
}

/* Block until this thread is at the head of the FIFO and a slot is free.
 * Fast path only when nobody is queued, so new arrivals never overtake
 * earlier waiters (prevents starvation under max_open_conns pressure). */

static corm_err_t
pool_open_with_retry(corm_pool_t*           pool,
                     clockid_t              wait_clk,
                     bool                   has_deadline,
                     const struct timespec* deadline,
                     corm_t**               out_db)
{
    corm_t*    db = NULL;
    corm_err_t err = CORM_ERR_GENERIC;
    int        retried = 0;

    do {
        err = corm_open_with_config(pool->dsn, &pool->config, &db);
        if (err == CORM_OK) {
            *out_db = db;
            return CORM_OK;
        }
        if (has_deadline && corm__pool_deadline_expired(wait_clk, deadline)) {
            return CORM_ERR_TIMEOUT;
        }
        if (++retried >= 3) {
            break;
        }
        if (!corm__pool_retry_sleep_bounded(50000000, wait_clk, has_deadline, deadline)) {
            return CORM_ERR_TIMEOUT;
        }
    } while (true);

    return err;
}

/* Core acquire loop shared by corm_pool_acquire() and corm_pool_acquire_timeout().
 * @p timeout_ms < 0 selects the pool's configured timeout_ms. */
static corm_err_t
pool_acquire_impl(corm_pool_t* pool, corm_t** out_db, int64_t timeout_ms)
{
    if (!pool || !out_db) {
        return CORM_ERR_NULL;
    }

    pthread_mutex_lock(&pool->lock);
    if (atomic_load_explicit(&pool->shutdown, memory_order_acquire)) {
        pthread_mutex_unlock(&pool->lock);
        return CORM_ERR_GENERIC;
    }
    pool->acquiring++;

    int64_t         effective_ms = timeout_ms < 0 ? pool->config.timeout_ms : timeout_ms;
    clockid_t       wait_clk = pool->cond_monotonic ? CLOCK_MONOTONIC : CLOCK_REALTIME;
    bool            has_deadline = effective_ms > 0;
    struct timespec deadline =
        has_deadline ? corm__pool_deadline_ms(wait_clk, effective_ms) : (struct timespec){0};

retry_acquire_locked:
    if (atomic_load_explicit(&pool->shutdown, memory_order_acquire)) {
        pool_acquiring_dec_locked(pool);
        pthread_mutex_unlock(&pool->lock);
        return CORM_ERR_GENERIC;
    }

    corm_err_t werr = corm__pool_wait_for_slot_locked(pool, wait_clk, has_deadline, &deadline);
    if (werr != CORM_OK) {
        pool_acquiring_dec_locked(pool);
        pthread_mutex_unlock(&pool->lock);
        return werr;
    }

    if (pool->idle_head) {
        corm_pool_node_t* node = pool->idle_head;
        pool->idle_head = node->next;
        pool->idle_count--;
        corm_t* db = node->db;
        int64_t last_used_at = node->last_used_at_ms;
        int64_t created_at = node->created_at_ms;
        free(node);
        corm__pool_pass_baton_locked(pool);
        pthread_mutex_unlock(&pool->lock);

        int64_t now_ms = (pool->config.conn_max_lifetime_ms > 0 || pool->config.idle_timeout_ms > 0)
                             ? corm__pool_now_ms()
                             : 0;
        bool    reusable = !corm__pool_conn_is_stale(pool, created_at, last_used_at, now_ms) &&
                        corm_ping(db) == CORM_OK;
        if (reusable) {
            pthread_mutex_lock(&pool->lock);
            if (pool_track_active(pool, db) == CORM_OK) {
                db->owning_pool = pool;
                atomic_fetch_add_explicit(&pool->active_count, 1, memory_order_relaxed);
                pool_acquiring_dec_locked(pool);
                pthread_mutex_unlock(&pool->lock);
                *out_db = db;
                return CORM_OK;
            }
            pthread_mutex_unlock(&pool->lock);
        }

        corm_close(db);
        pthread_mutex_lock(&pool->lock);
        pool_release_slot_locked(pool);
        goto retry_acquire_locked;
    }

    pool->current_open++;
    atomic_store_explicit(&pool->total_count, pool->current_open, memory_order_release);
    corm__pool_pass_baton_locked(pool);
    pthread_mutex_unlock(&pool->lock);

    corm_t*    db = NULL;
    corm_err_t err = pool_open_with_retry(pool, wait_clk, has_deadline, &deadline, &db);
    if (err == CORM_OK) {
        /* Run the on-open hook OUTSIDE the pool lock: it may do blocking I/O
         * (dialect PRAGMA / SET setup at dial time). The snapshot is safe
         * because corm_pool_destroy() drains in-flight acquires first. */
        corm_pool_on_open_fn hook = NULL;
        void*                hook_ctx = NULL;
        pthread_mutex_lock(&pool->lock);
        hook = pool->on_open_fn;
        hook_ctx = pool->on_open_ctx;
        pthread_mutex_unlock(&pool->lock);
        if (hook != NULL) {
            hook(pool, db, hook_ctx);
        }
        pthread_mutex_lock(&pool->lock);
        corm_err_t terr = pool_track_active(pool, db);
        if (terr == CORM_OK) {
            db->owning_pool = pool;
            atomic_fetch_add_explicit(&pool->active_count, 1, memory_order_relaxed);
            pool_acquiring_dec_locked(pool);
            pthread_mutex_unlock(&pool->lock);
            *out_db = db;
            return CORM_OK;
        }
        corm_set_error(db, terr, "pool_acquire: failed to track active connection");
        pthread_mutex_unlock(&pool->lock);
        corm_close(db);
        err = terr;
    }

    pthread_mutex_lock(&pool->lock);
    pool_release_slot_locked(pool);
    pool_acquiring_dec_locked(pool);
    pthread_mutex_unlock(&pool->lock);
    return err;
}

corm_err_t
corm_pool_acquire(corm_pool_t* pool, corm_t** out_db)
{
    return pool_acquire_impl(pool, out_db, -1);
}

corm_err_t
corm_pool_acquire_timeout(corm_pool_t* pool, corm_t** out_db, int64_t timeout_ms)
{
    return pool_acquire_impl(pool, out_db, timeout_ms);
}

void
corm_pool_set_on_open(corm_pool_t* pool, corm_pool_on_open_fn fn, void* ctx)
{
    if (pool == NULL) {
        return;
    }
    pthread_mutex_lock(&pool->lock);
    pool->on_open_fn = fn;
    pool->on_open_ctx = ctx;
    pthread_mutex_unlock(&pool->lock);
}

corm_err_t
corm_pool_try_acquire(corm_pool_t* pool, corm_t** out_db)
{
    if (!pool || !out_db) {
        return CORM_ERR_NULL;
    }

    pthread_mutex_lock(&pool->lock);
    if (atomic_load_explicit(&pool->shutdown, memory_order_acquire)) {
        pthread_mutex_unlock(&pool->lock);
        return CORM_ERR_GENERIC;
    }
    pool->acquiring++;

    if (!pool->idle_head) {
        pool_acquiring_dec_locked(pool);
        pthread_mutex_unlock(&pool->lock);
        return CORM_ERR_BUSY;
    }

    corm_pool_node_t* node = pool->idle_head;
    pool->idle_head = node->next;
    pool->idle_count--;
    corm_t* db = node->db;
    int64_t last_used_at = node->last_used_at_ms;
    int64_t created_at = node->created_at_ms;
    free(node);
    corm__pool_pass_baton_locked(pool);
    pthread_mutex_unlock(&pool->lock);

    int64_t now_ms = (pool->config.conn_max_lifetime_ms > 0 || pool->config.idle_timeout_ms > 0)
                         ? corm__pool_now_ms()
                         : 0;
    bool    reusable = !corm__pool_conn_is_stale(pool, created_at, last_used_at, now_ms) &&
                    corm_ping(db) == CORM_OK;
    if (reusable) {
        pthread_mutex_lock(&pool->lock);
        if (pool_track_active(pool, db) == CORM_OK) {
            db->owning_pool = pool;
            atomic_fetch_add_explicit(&pool->active_count, 1, memory_order_relaxed);
            pool_acquiring_dec_locked(pool);
            pthread_mutex_unlock(&pool->lock);
            *out_db = db;
            return CORM_OK;
        }
        corm_set_error(db, CORM_ERR_GENERIC, "pool_try_acquire: failed to track active connection");
        pthread_mutex_unlock(&pool->lock);
    }

    /* Stale / dead / untracked: close it and give up the slot — this
     * variant never opens a replacement connection. */
    corm_close(db);
    pthread_mutex_lock(&pool->lock);
    pool_release_slot_locked(pool);
    pool_acquiring_dec_locked(pool);
    pthread_mutex_unlock(&pool->lock);
    return CORM_ERR_BUSY;
}

/* ── Release ── */

corm_err_t
corm_pool_release(corm_pool_t* pool, corm_t* db)
{
    if (!pool || !db) {
        return CORM_ERR_NULL;
    }

    pthread_mutex_lock(&db->backend_lock);
    int inflight = corm_async_inflight_count(db);
    if (inflight > 0) {
        corm_set_error(
            db, CORM_ERR_BUSY, "pool_release: %d async operation(s) in flight", inflight);
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_ERR_BUSY;
    }
    if (db->owning_pool != pool) {
        corm_set_error(db, CORM_ERR_POOL, "pool_release: db not owned by this pool");
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_ERR_POOL;
    }

    pthread_mutex_lock(&pool->lock);
    if (!pool_untrack_active(pool, db)) {
        corm_set_error(db, CORM_ERR_NOTFOUND, "pool_release: db not found in active list");
        pthread_mutex_unlock(&pool->lock);
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_ERR_NOTFOUND;
    }
    db->owning_pool = NULL;
    atomic_fetch_sub_explicit(&pool->active_count, 1, memory_order_relaxed);

    if (atomic_load_explicit(&pool->shutdown, memory_order_acquire)) {
        pool_release_slot_locked(pool);
        pthread_mutex_unlock(&pool->lock);
        pthread_mutex_unlock(&db->backend_lock);
        corm_close(db);
        return CORM_OK;
    }
    pthread_mutex_unlock(&pool->lock);

    bool discard_conn = corm__pool_sanitize_released_conn_locked(db);
    pthread_mutex_unlock(&db->backend_lock);

    pthread_mutex_lock(&pool->lock);
    if (discard_conn || atomic_load_explicit(&pool->shutdown, memory_order_acquire)) {
        pool_release_slot_locked(pool);
        pthread_mutex_unlock(&pool->lock);
        corm_close(db);
        return CORM_OK;
    }

    int64_t           now_ms = 0;
    corm_pool_node_t* stale_list = corm__pool_evict_stale_idle_locked(pool, &now_ms);
    corm_pool_node_t* node = NULL;
    corm_err_t        ret = CORM_OK;

    if (pool->config.max_idle_conns > 0 && pool->idle_count >= pool->config.max_idle_conns) {
        goto close_and_unlock;
    }
    node = malloc(sizeof(corm_pool_node_t));
    if (!node) {
        corm_set_error(db, CORM_ERR_NOMEM, "pool_release: failed to allocate idle node");
        ret = CORM_ERR_NOMEM;
        goto close_and_unlock;
    }
    if (now_ms == 0) {
        now_ms = corm__pool_now_ms();
    }
    node->db = db;
    node->created_at_ms = db->created_at_ms;
    node->last_used_at_ms = now_ms;
    node->next = pool->idle_head;
    pool->idle_head = node;
    pool->idle_count++;
    if (stale_list) {
        atomic_store_explicit(&pool->total_count, pool->current_open, memory_order_release);
    }
    corm__pool_wake_head_locked(pool);
    pthread_mutex_unlock(&pool->lock);
    pool_close_node_list(stale_list);
    return CORM_OK;

close_and_unlock:
    pool_release_slot_locked(pool);
    pthread_mutex_unlock(&pool->lock);
    corm_close(db);
    pool_close_node_list(stale_list);
    return ret;
}

corm_err_t
corm_pool_with_conn(corm_pool_t* pool, corm_pool_conn_fn fn, void* ctx)
{
    if (!pool || !fn) {
        return CORM_ERR_NULL;
    }
    corm_t*    db = NULL;
    corm_err_t err = corm_pool_acquire(pool, &db);
    if (err != CORM_OK) {
        return err;
    }
    corm_err_t fn_err = fn(db, ctx);
    corm_err_t rel_err = corm_pool_release(pool, db);
    return fn_err != CORM_OK ? fn_err : rel_err;
}
