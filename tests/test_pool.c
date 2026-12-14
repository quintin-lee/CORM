#include "corm/corm.h"
#include "corm/pool.h"
#include "internal/corm_internal.h"
#include "internal/pool.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

void
test_connection_pool(void)
{
    corm_config_t cfg = {.struct_size = sizeof(corm_config_t),
                         .max_open_conns = 2,
                         .max_idle_conns = 2,
                         .timeout_ms = 5000};
    corm_pool_t*  pool = NULL;
    corm_err_t    err = corm_pool_create(
        "sqlite3://file:corm_test_pool_basic?mode=memory&cache=shared", &cfg, &pool);
    assert(err == CORM_OK);

    corm_t *db1 = NULL, *db2 = NULL;
    assert(corm_pool_acquire(pool, &db1) == CORM_OK);
    assert(corm_pool_acquire(pool, &db2) == CORM_OK);

    assert(corm_pool_release(pool, db1) == CORM_OK);
    assert(corm_pool_release(pool, db2) == CORM_OK);

    corm_pool_destroy(pool);
    printf("test_connection_pool PASSED\n");
}

void
test_pool_timeout(void)
{
    corm_config_t cfg = {.struct_size = sizeof(corm_config_t),
                         .max_open_conns = 1,
                         .max_idle_conns = 1,
                         .timeout_ms = 100};
    corm_pool_t*  pool = NULL;
    assert(corm_pool_create("sqlite3://:memory:", &cfg, &pool) == CORM_OK);

    corm_t *db1 = NULL, *db2 = NULL;
    assert(corm_pool_acquire(pool, &db1) == CORM_OK);

    /* Attempt acquire when max_open reached and expect CORM_ERR_TIMEOUT */
    corm_err_t err = corm_pool_acquire(pool, &db2);
    assert(err == CORM_ERR_TIMEOUT);

    assert(corm_pool_release(pool, db1) == CORM_OK);
    corm_pool_destroy(pool);
    printf("test_pool_timeout PASSED\n");
}

void
test_pool_idle_limit(void)
{
    corm_config_t cfg = {.struct_size = sizeof(corm_config_t),
                         .max_open_conns = 0,
                         .max_idle_conns = 2,
                         .conn_max_lifetime_ms = 0,
                         .timeout_ms = 5000};
    corm_pool_t*  pool = NULL;
    assert(corm_pool_create("sqlite3://file:corm_test_pool_idle?mode=memory&cache=shared",
                            &cfg,
                            &pool) == CORM_OK);

    corm_t* dbs[5];
    for (int i = 0; i < 5; i++) {
        assert(corm_pool_acquire(pool, &dbs[i]) == CORM_OK);
    }

    /* Release all 5 — only 2 should remain idle (idle_count == 2) */
    for (int i = 0; i < 5; i++) {
        assert(corm_pool_release(pool, dbs[i]) == CORM_OK);
    }

    assert(pool->idle_count == 2);
    assert(pool->current_open == 2);

    corm_pool_destroy(pool);
    printf("test_pool_idle_limit PASSED\n");
}

void
test_pool_conn_max_lifetime(void)
{
    corm_config_t cfg = {.struct_size = sizeof(corm_config_t),
                         .max_open_conns = 0,
                         .max_idle_conns = 2,
                         .conn_max_lifetime_ms = 50,
                         .timeout_ms = 5000};
    corm_pool_t*  pool = NULL;
    assert(corm_pool_create("sqlite3://:memory:", &cfg, &pool) == CORM_OK);

    corm_t* db = NULL;
    assert(corm_pool_acquire(pool, &db) == CORM_OK);
    int64_t created_before = db->created_at_ms;

    /* Sleep longer than conn_max_lifetime_ms */
    struct timespec ts = {.tv_sec = 0, .tv_nsec = 60000000};
    nanosleep(&ts, NULL);

    assert(corm_pool_release(pool, db) == CORM_OK);

    /* Re-acquire — should get a NEW connection (old one expired) */
    assert(corm_pool_acquire(pool, &db) == CORM_OK);
    assert(db->created_at_ms > created_before);

    assert(corm_pool_release(pool, db) == CORM_OK);
    corm_pool_destroy(pool);
    printf("test_pool_conn_max_lifetime PASSED\n");
}

void
test_raii_db(void)
{
    corm_t*    db = NULL;
    corm_err_t err = corm_open("sqlite3://:memory:", &db);
    assert(err == CORM_OK);
    assert(db != NULL);

    /* Direct test of cleanup function */
    corm_auto_db_cleanup(&db);
    assert(db == NULL);
    printf("test_raii_db PASSED\n");
}

void
test_raii_pool(void)
{
    corm_config_t cfg = {.struct_size = sizeof(corm_config_t),
                         .max_open_conns = 2,
                         .max_idle_conns = 2,
                         .timeout_ms = 5000};
    corm_pool_t*  pool = NULL;
    corm_err_t    err = corm_pool_create("sqlite3://:memory:", &cfg, &pool);
    assert(err == CORM_OK);
    assert(pool != NULL);

    /* Direct test of cleanup function */
    corm_auto_pool_cleanup(&pool);
    assert(pool == NULL);
    printf("test_raii_pool PASSED\n");
}

void
test_pool_stats(void)
{
    corm_config_t cfg = {.struct_size = sizeof(corm_config_t),
                         .max_open_conns = 4,
                         .max_idle_conns = 2,
                         .timeout_ms = 5000};
    corm_pool_t*  pool = NULL;
    corm_err_t    err = corm_pool_create(
        "sqlite3://file:corm_test_pool_stats?mode=memory&cache=shared", &cfg, &pool);
    assert(err == CORM_OK);

    /* Initially all zeros */
    corm_pool_stats_t st = {0};
    corm_pool_get_stats(pool, &st);
    assert(st.total == 0);
    assert(st.idle == 0);
    assert(st.active == 0);

    /* Acquire two connections */
    corm_t *db1 = NULL, *db2 = NULL;
    assert(corm_pool_acquire(pool, &db1) == CORM_OK);
    assert(corm_pool_acquire(pool, &db2) == CORM_OK);

    corm_pool_get_stats(pool, &st);
    assert(st.active == 2);
    assert(st.total == 2);
    assert(st.idle == 0);

    /* Release one */
    assert(corm_pool_release(pool, db1) == CORM_OK);

    corm_pool_get_stats(pool, &st);
    assert(st.active == 1);
    assert(st.idle == 1);
    assert(st.total == 2);

    /* Release both */
    assert(corm_pool_release(pool, db2) == CORM_OK);

    corm_pool_get_stats(pool, &st);
    assert(st.active == 0);
    assert(st.idle == 2);
    assert(st.total == 2);

    corm_pool_destroy(pool);
    printf("test_pool_stats PASSED\n");
}

void
test_pool_dirty_tx_cleanup(void)
{
    const char* db_path = "/tmp/corm_test_pool_sec18.db";
    remove(db_path);

    corm_config_t cfg = {.struct_size = sizeof(corm_config_t),
                         .max_open_conns = 1,
                         .max_idle_conns = 1,
                         .timeout_ms = 5000};
    corm_pool_t*  pool = NULL;
    assert(corm_pool_create(db_path, &cfg, &pool) == CORM_OK);

    corm_t* db1 = NULL;
    assert(corm_pool_acquire(pool, &db1) == CORM_OK);
    assert(corm_exec(db1, "CREATE TABLE sec18_items (id INTEGER PRIMARY KEY, val TEXT)") ==
           CORM_OK);

    /* Begin transaction, write a row, and release WITHOUT commit or rollback */
    assert(corm_begin(db1) == CORM_OK);
    assert(corm_exec(db1, "INSERT INTO sec18_items (val) VALUES ('uncommitted')") == CORM_OK);
    assert(corm_pool_release(pool, db1) == CORM_OK);

    /* Re-acquire: must have tx_depth == 0, uncommitted write rolled back, new tx works */
    corm_t* db2 = NULL;
    assert(corm_pool_acquire(pool, &db2) == CORM_OK);
    assert(db2->tx_depth == 0);
    corm_result_t* res = NULL;
    assert(corm_raw(db2, "SELECT COUNT(*) FROM sec18_items", &res) == CORM_OK);
    assert(res && res->row_count == 1 && corm_result_int(res, 0, 0) == 0);
    corm_result_release(res);
    assert(corm_begin(db2) == CORM_OK);
    assert(corm_rollback(db2) == CORM_OK);
    assert(corm_pool_release(pool, db2) == CORM_OK);

    assert(corm_pool_destroy(pool) == CORM_OK);
    remove(db_path);
    printf("test_pool_dirty_tx_cleanup PASSED\n");
}

typedef struct {
    corm_pool_t* pool;
    atomic_int   started;
} sec41_waiter_ctx_t;

static void*
sec41_waiter_thread(void* arg)
{
    sec41_waiter_ctx_t* ctx = (sec41_waiter_ctx_t*)arg;
    atomic_store(&ctx->started, 1);
    corm_t*    db = NULL;
    corm_err_t err = corm_pool_acquire(ctx->pool, &db);
    if (err == CORM_OK && db) {
        corm_pool_release(ctx->pool, db);
    }
    return NULL;
}

static void
test_pool_destroy_waiter_drain(void)
{
    for (int iter = 0; iter < 10; iter++) {
        corm_config_t cfg = CORM_DEFAULT_CONFIG;
        cfg.max_open_conns = 1;
        cfg.timeout_ms = 0;
        corm_pool_t* pool = NULL;
        assert(corm_pool_create("sqlite3://:memory:", &cfg, &pool) == CORM_OK);

        corm_t* owner_db = NULL;
        assert(corm_pool_acquire(pool, &owner_db) == CORM_OK);

        sec41_waiter_ctx_t ctx = {.pool = pool, .started = 0};
        pthread_t          tid;
        assert(pthread_create(&tid, NULL, sec41_waiter_thread, &ctx) == 0);
        while (!atomic_load(&ctx.started)) {
            struct timespec ts = {0, 100000};
            nanosleep(&ts, NULL);
        }
        /* Give waiter a brief chance to block inside pthread_cond_wait */
        struct timespec ws = {0, 2000000};
        nanosleep(&ws, NULL);

        assert(corm_pool_release(pool, owner_db) == CORM_OK);
        /* The woken waiter may win the race and briefly hold the connection,
         * in which case destroy reports BUSY; it releases right away, so retry. */
        corm_err_t derr;
        int        spins = 0;
        while ((derr = corm_pool_destroy(pool)) == CORM_ERR_BUSY) {
            assert(++spins < 10000);
            struct timespec rs = {0, 100000};
            nanosleep(&rs, NULL);
        }
        assert(derr == CORM_OK);
        pthread_join(tid, NULL);
    }
    printf("test_pool_destroy_waiter_drain PASSED\n");
}

static void
sec55_dummy_logger(corm_log_level_t lvl, const char* sql, uint64_t us, void* ud)
{
    (void)lvl;
    (void)sql;
    (void)us;
    (void)ud;
}

static void
test_sec55_release_busy_and_scrub(void)
{
    corm_config_t cfg = {.struct_size = sizeof(corm_config_t),
                         .max_open_conns = 1,
                         .max_idle_conns = 1,
                         .timeout_ms = 5000};
    corm_pool_t*  pool = NULL;
    assert(corm_pool_create("sqlite3://:memory:", &cfg, &pool) == CORM_OK);

    corm_t* db1 = NULL;
    assert(corm_pool_acquire(pool, &db1) == CORM_OK);

    corm_cache_t* cache = NULL;
    assert(corm_cache_memory_open(&cache) == CORM_OK);
    corm_cache_config_t ccfg = CORM_CACHE_DEFAULT_CONFIG;
    assert(corm_attach_cache(db1, cache, &ccfg) == CORM_OK);
    corm_set_logger(db1, sec55_dummy_logger, (void*)0x1234);
    assert(corm_exec(db1, "INVALID SQL SYNTAX") != CORM_OK);
    assert(corm_get_error(db1)->code != CORM_OK);

    /* Release while async_inflight > 0 must fail with CORM_ERR_BUSY and stay tracked */
    pthread_mutex_lock(&db1->backend_lock);
    db1->async_inflight = 1;
    pthread_mutex_unlock(&db1->backend_lock);

    assert(corm_pool_release(pool, db1) == CORM_ERR_BUSY);
    assert(db1->owning_pool == pool);
    corm_pool_stats_t st;
    corm_pool_get_stats(pool, &st);
    assert(st.active == 1);

    pthread_mutex_lock(&db1->backend_lock);
    db1->async_inflight = 0;
    pthread_mutex_unlock(&db1->backend_lock);

    assert(corm_pool_release(pool, db1) == CORM_OK);

    /* Re-acquire recycled connection and verify per-borrower state was scrubbed */
    corm_t* db2 = NULL;
    assert(corm_pool_acquire(pool, &db2) == CORM_OK);
    assert(db2 == db1);
    assert(corm_get_error(db2)->code == CORM_OK);
    assert(corm_get_error(db2)->message == NULL && corm_get_error(db2)->sql == NULL);
    assert(db2->logger == NULL && db2->logger_user_data == NULL && db2->cache == NULL);

    /* SEC-75: NULL stats & foreign connection release guard */
    corm_pool_stats_t zero_st;
    memset(&zero_st, 0xA5, sizeof(zero_st));
    corm_pool_get_stats(NULL, &zero_st);
    assert(zero_st.total == 0 && zero_st.active == 0 && zero_st.idle == 0);

    corm_t* foreign = NULL;
    assert(corm_open(":memory:", &foreign) == CORM_OK);
    assert(corm_pool_release(pool, foreign) == CORM_ERR_POOL);
    corm_close(foreign);

    assert(corm_pool_release(pool, db2) == CORM_OK);
    assert(corm_pool_destroy(pool) == CORM_OK);
    corm_cache_close(cache);
    printf("test_sec55_release_busy_and_scrub PASSED\n");
}

static corm_err_t
fail_rollback_mock(corm_t* db)
{
    (void)db;
    return CORM_ERR_TX;
}

static void
test_pool_failed_commit_no_poison(void)
{
    corm_config_t cfg = {.struct_size = sizeof(corm_config_t),
                         .max_open_conns = 1,
                         .max_idle_conns = 1,
                         .timeout_ms = 1000};
    corm_pool_t*  pool = NULL;
    assert(corm_pool_create("sqlite3://:memory:", &cfg, &pool) == CORM_OK);

    /* Case 1: SQL commit failure keeps tx_depth > 0 so pool_release rolls back cleanly */
    corm_t* db1 = NULL;
    assert(corm_pool_acquire(pool, &db1) == CORM_OK);
    assert(corm_exec(db1, "PRAGMA foreign_keys = ON") == CORM_OK);
    assert(corm_exec(db1, "CREATE TABLE p(id INTEGER PRIMARY KEY)") == CORM_OK);
    assert(corm_exec(db1,
                     "CREATE TABLE c(id INTEGER PRIMARY KEY, "
                     "pid INTEGER REFERENCES p(id) DEFERRABLE INITIALLY DEFERRED)") == CORM_OK);

    corm_tx_t* tx = NULL;
    assert(corm_tx_begin(db1, &tx) == CORM_OK);
    assert(corm_exec(db1, "INSERT INTO c(id, pid) VALUES (1, 999)") == CORM_OK);
    assert(corm_tx_commit(tx) != CORM_OK);
    assert(db1->tx_depth == 1);
    corm_tx_free(tx);
    assert(db1->tx_depth == 0);

    /* Also test raw corm_commit failure followed immediately by corm_pool_release */
    assert(corm_begin(db1) == CORM_OK);
    assert(corm_exec(db1, "INSERT INTO c(id, pid) VALUES (2, 999)") == CORM_OK);
    assert(corm_commit(db1) != CORM_OK);
    assert(db1->tx_depth == 1);
    assert(corm_pool_release(pool, db1) == CORM_OK);

    corm_t* db2 = NULL;
    assert(corm_pool_acquire(pool, &db2) == CORM_OK);
    assert(db2 == db1);
    assert(db2->tx_depth == 0);
    assert(corm_begin(db2) == CORM_OK);
    assert(corm_commit(db2) == CORM_OK);

    /* Case 2: rollback failure marks tx_poisoned -> pool_release discards connection */
    corm_err_t (*orig_rb)(corm_t*) = db2->backend->rollback;
    db2->backend->rollback = fail_rollback_mock;
    assert(corm_begin(db2) == CORM_OK);
    assert(corm_rollback(db2) == CORM_ERR_TX);
    assert(db2->tx_poisoned == 1);
    db2->backend->rollback = orig_rb;
    assert(corm_pool_release(pool, db2) == CORM_OK);

    corm_pool_stats_t st;
    corm_pool_get_stats(pool, &st);
    assert(st.total == 0 && st.idle == 0);

    corm_t* db3 = NULL;
    assert(corm_pool_acquire(pool, &db3) == CORM_OK);
    assert(db3 != NULL && db3->tx_depth == 0);
    assert(corm_pool_release(pool, db3) == CORM_OK);

    assert(corm_pool_destroy(pool) == CORM_OK);
    printf("test_pool_failed_commit_no_poison PASSED\n");
}

typedef struct {
    corm_pool_t* pool;
    atomic_int   done;
} prod20_waiter_t;

static void*
prod20_waiter_fn(void* arg)
{
    prod20_waiter_t* ctx = (prod20_waiter_t*)arg;
    corm_t*          db = NULL;
    corm_err_t       err = corm_pool_acquire(ctx->pool, &db);
    assert(err == CORM_OK && db != NULL);
    assert(corm_pool_release(ctx->pool, db) == CORM_OK);
    atomic_store(&ctx->done, 1);
    return NULL;
}

static void
test_prod20_pool_monotonic_waiters_tail_evict_and_long_dsn(void)
{
    /* 1. DSN > 512 bytes must be stored dynamically without CORM_ERR_BOUNDS */
    char long_dsn[640];
    int  pos = snprintf(long_dsn,
                       sizeof(long_dsn),
                       "sqlite3://file:/tmp/corm_prod20_long.db?cache=shared&mode=memory");
    assert(pos > 0);
    while ((size_t)pos + 16 < sizeof(long_dsn) && pos < 600) {
        int n = snprintf(long_dsn + pos, sizeof(long_dsn) - (size_t)pos, "&pad=1234567890");
        assert(n > 0);
        pos += n;
    }

    corm_config_t cfg = CORM_DEFAULT_CONFIG;
    cfg.max_open_conns = 1;
    cfg.max_idle_conns = 2;
    cfg.timeout_ms = 5000;
    corm_pool_t* pool = NULL;
    assert(corm_pool_create(long_dsn, &cfg, &pool) == CORM_OK);
#if !defined(__APPLE__) && !defined(_WIN32)
    assert(pool->cond_monotonic);
#else
    assert(!pool->cond_monotonic);
#endif

    /* 2. Waiters stat reflects blocked acquirer */
    corm_t* db1 = NULL;
    assert(corm_pool_acquire(pool, &db1) == CORM_OK);

    prod20_waiter_t wctx = {.pool = pool, .done = 0};
    pthread_t       wtid;
    assert(pthread_create(&wtid, NULL, prod20_waiter_fn, &wctx) == 0);

    int seen_waiter = 0;
    for (int i = 0; i < 100; i++) {
        corm_pool_stats_t st;
        corm_pool_get_stats(pool, &st);
        if (st.waiters >= 1) {
            seen_waiter = 1;
            break;
        }
        struct timespec ws = {0, 1000000};
        nanosleep(&ws, NULL);
    }
    assert(seen_waiter == 1);
    assert(corm_pool_release(pool, db1) == CORM_OK);
    pthread_join(wtid, NULL);
    assert(atomic_load(&wctx.done) == 1);
    assert(corm_pool_destroy(pool) == CORM_OK);

    /* 3. Stale tail node behind a fresh head node is evicted on release */
    corm_config_t cfg2 = CORM_DEFAULT_CONFIG;
    cfg2.max_open_conns = 4;
    cfg2.max_idle_conns = 4;
    cfg2.idle_timeout_ms = 60;
    assert(corm_pool_create("sqlite3://file:corm_test_pool_evict?mode=memory&cache=shared",
                            &cfg2,
                            &pool) == CORM_OK);

    corm_t *a = NULL, *b = NULL;
    assert(corm_pool_acquire(pool, &a) == CORM_OK);
    assert(corm_pool_acquire(pool, &b) == CORM_OK);
    assert(corm_pool_release(pool, a) == CORM_OK);
    struct timespec slp = {0, 80000000}; /* 80ms > idle_timeout_ms(60ms) */
    nanosleep(&slp, NULL);
    /* Push fresh 'b' ahead of stale 'a': 'a' at tail must still be swept and evicted */
    assert(corm_pool_release(pool, b) == CORM_OK);

    corm_pool_stats_t st;
    corm_pool_get_stats(pool, &st);
    assert(st.idle == 1);
    assert(st.total == 1);
    assert(corm_pool_destroy(pool) == CORM_OK);
    remove("/tmp/corm_prod20_long.db");
    printf("test_prod20_pool_monotonic_waiters_tail_evict_and_long_dsn PASSED\n");
}

/* ── FIFO fairness: waiters are served in arrival order, no barging ── */

typedef struct {
    corm_pool_t* pool;
    atomic_int*  next_rank;
    int          rank; /* order in which this thread obtained the connection */
} fifo_ctx_t;

static void*
fifo_waiter_thread(void* arg)
{
    fifo_ctx_t* c = (fifo_ctx_t*)arg;
    corm_t*     db = NULL;
    if (corm_pool_acquire(c->pool, &db) == CORM_OK && db) {
        c->rank = atomic_fetch_add(c->next_rank, 1);
        struct timespec hold = {0, 1000000};
        nanosleep(&hold, NULL);
        corm_pool_release(c->pool, db);
    }
    return NULL;
}

static void
wait_for_waiters(corm_pool_t* pool, int n)
{
    corm_pool_stats_t st;
    for (int spin = 0; spin < 5000; spin++) {
        corm_pool_get_stats(pool, &st);
        if (st.waiters >= n) {
            return;
        }
        struct timespec ts = {0, 200000};
        nanosleep(&ts, NULL);
    }
    assert(!"waiters never queued");
}

static void
test_pool_fifo_order_no_barging(void)
{
    corm_config_t cfg = CORM_DEFAULT_CONFIG;
    cfg.max_open_conns = 1;
    cfg.max_idle_conns = 1;
    cfg.timeout_ms = 5000;
    corm_pool_t* pool = NULL;
    assert(corm_pool_create("sqlite3://:memory:", &cfg, &pool) == CORM_OK);

    corm_t* owner = NULL;
    assert(corm_pool_acquire(pool, &owner) == CORM_OK);

    enum { N = 3 };
    atomic_int next_rank = 0;
    fifo_ctx_t ctx[N];
    pthread_t  tid[N];
    for (int i = 0; i < N; i++) {
        ctx[i] = (fifo_ctx_t){.pool = pool, .next_rank = &next_rank, .rank = -1};
        assert(pthread_create(&tid[i], NULL, fifo_waiter_thread, &ctx[i]) == 0);
        wait_for_waiters(pool, i + 1); /* enqueue strictly in index order */
    }

    /* Release and immediately re-acquire: the owner must queue behind all
     * earlier waiters instead of grabbing the idle connection back. */
    assert(corm_pool_release(pool, owner) == CORM_OK);
    assert(corm_pool_acquire(pool, &owner) == CORM_OK);
    int owner_rank = atomic_fetch_add(&next_rank, 1);
    assert(corm_pool_release(pool, owner) == CORM_OK);

    for (int i = 0; i < N; i++) {
        pthread_join(tid[i], NULL);
        assert(ctx[i].rank == i);
    }
    assert(owner_rank == N);
    assert(corm_pool_destroy(pool) == CORM_OK);
    printf("test_pool_fifo_order_no_barging PASSED\n");
}

typedef struct {
    corm_pool_t* pool;
    int          ops;
    atomic_int*  failures;
} fair_ctx_t;

static void*
fair_worker(void* arg)
{
    fair_ctx_t* c = (fair_ctx_t*)arg;
    for (int i = 0; i < c->ops; i++) {
        corm_t* db = NULL;
        if (corm_pool_acquire(c->pool, &db) != CORM_OK || !db) {
            atomic_fetch_add(c->failures, 1);
            continue;
        }
        corm_pool_release(c->pool, db);
    }
    return NULL;
}

/* 4 threads hammering 1 connection in a tight release->acquire loop: with
 * barging a waiter could starve past timeout_ms; FIFO hand-off must not. */
static void
test_pool_fair_under_contention(void)
{
    corm_config_t cfg = CORM_DEFAULT_CONFIG;
    cfg.max_open_conns = 1;
    cfg.max_idle_conns = 1;
    cfg.timeout_ms = 2000;
    corm_pool_t* pool = NULL;
    assert(corm_pool_create("sqlite3://:memory:", &cfg, &pool) == CORM_OK);

    enum { W = 4 };
    atomic_int failures = 0;
    fair_ctx_t ctx = {.pool = pool, .ops = 5000, .failures = &failures};
    pthread_t  tid[W];
    for (int i = 0; i < W; i++) {
        assert(pthread_create(&tid[i], NULL, fair_worker, &ctx) == 0);
    }
    for (int i = 0; i < W; i++) {
        pthread_join(tid[i], NULL);
    }
    assert(atomic_load(&failures) == 0);

    corm_pool_stats_t st;
    corm_pool_get_stats(pool, &st);
    assert(st.waiters == 0 && st.active == 0 && st.total <= 1);
    assert(corm_pool_destroy(pool) == CORM_OK);
    printf("test_pool_fair_under_contention PASSED\n");
}

static corm_err_t
mock_failing_ping(corm_t* db)
{
    (void)db;
    return CORM_ERR_BACKEND;
}

/* Simulate a server-side disconnect on an idle pooled connection:
 * pool acquire must detect the failed ping, evict & close the dead handle,
 * transparently open a fresh healthy connection, and keep stats accurate. */
static void
test_pool_dead_conn_evict_and_recover(void)
{
    corm_config_t cfg = CORM_DEFAULT_CONFIG;
    cfg.max_open_conns = 2;
    cfg.max_idle_conns = 2;
    cfg.timeout_ms = 2000;

    corm_pool_t* pool = NULL;
    assert(corm_pool_create("sqlite3://:memory:", &cfg, &pool) == CORM_OK);

    corm_t* db1 = NULL;
    assert(corm_pool_acquire(pool, &db1) == CORM_OK && db1 != NULL);
    assert(corm_ping(db1) == CORM_OK);

    /* Release back into idle pool, then poison its ping op to simulate TCP drop */
    assert(corm_pool_release(pool, db1) == CORM_OK);
    db1->backend_ops.ping = mock_failing_ping;

    corm_t* db2 = NULL;
    assert(corm_pool_acquire(pool, &db2) == CORM_OK && db2 != NULL);
    /* Must be a newly opened healthy handle, not the poisoned dead one */
    assert(db2->backend_ops.ping != mock_failing_ping);
    assert(corm_ping(db2) == CORM_OK);

    corm_result_t* res = NULL;
    assert(corm_raw(db2, "SELECT 42", &res) == CORM_OK && res != NULL);
    assert(corm_result_int(res, 0, 0) == 42);
    corm_result_release(res);

    corm_pool_stats_t st;
    corm_pool_get_stats(pool, &st);
    assert(st.active == 1 && st.idle == 0 && st.total == 1);

    assert(corm_pool_release(pool, db2) == CORM_OK);
    assert(corm_pool_destroy(pool) == CORM_OK);
    printf("test_pool_dead_conn_evict_and_recover PASSED\n");
}

/* Non-blocking, idle-only pool acquire: must return CORM_ERR_BUSY instead of
 * opening a new connection or blocking when no idle connection is available. */
static void
test_pool_try_acquire(void)
{
    corm_config_t cfg = CORM_DEFAULT_CONFIG;
    cfg.max_open_conns = 1;
    cfg.max_idle_conns = 1;
    cfg.timeout_ms = 5000;
    corm_pool_t* pool = NULL;
    assert(corm_pool_create("sqlite3://:memory:", &cfg, &pool) == CORM_OK);

    corm_t* owner = NULL;
    assert(corm_pool_acquire(pool, &owner) == CORM_OK && owner != NULL);

    /* All connections in use -> busy, never opens, never blocks */
    corm_t* extra = NULL;
    assert(corm_pool_try_acquire(pool, &extra) == CORM_ERR_BUSY);
    assert(extra == NULL);

    /* NULL argument guards */
    corm_t* probe = NULL;
    assert(corm_pool_try_acquire(NULL, &probe) == CORM_ERR_NULL);
    assert(corm_pool_try_acquire(pool, NULL) == CORM_ERR_NULL);

    /* Stats untouched by the failed try-acquire */
    corm_pool_stats_t st;
    corm_pool_get_stats(pool, &st);
    assert(st.active == 1 && st.idle == 0 && st.total == 1);

    /* Idle connection available -> reuse without blocking */
    assert(corm_pool_release(pool, owner) == CORM_OK);
    corm_t* reused = NULL;
    assert(corm_pool_try_acquire(pool, &reused) == CORM_OK && reused != NULL);
    assert(reused == owner); /* same handle reused from the idle list */

    corm_pool_stats_t st2;
    corm_pool_get_stats(pool, &st2);
    assert(st2.active == 1 && st2.idle == 0);

    assert(corm_pool_release(pool, reused) == CORM_OK);
    assert(corm_pool_destroy(pool) == CORM_OK);
    printf("test_pool_try_acquire PASSED\n");
}

static corm_err_t
with_conn_create_cb(corm_t* db, void* ctx)
{
    const char* table_sql = (const char*)ctx;
    return corm_exec(db, table_sql);
}

static corm_err_t
with_conn_count_cb(corm_t* db, void* ctx)
{
    int64_t*       out = (int64_t*)ctx;
    corm_result_t* res = NULL;
    corm_err_t     err = corm_raw(db, "SELECT COUNT(*) FROM wc_items", &res);
    if (err != CORM_OK) {
        return err;
    }
    *out = corm_result_int(res, 0, 0);
    corm_result_release(res);
    return CORM_OK;
}

static corm_err_t
with_conn_fail_cb(corm_t* db, void* ctx)
{
    (void)db;
    int* called = (int*)ctx;
    *called = 1;
    return CORM_ERR_QUERY;
}

/* Verify that isolated SQLite in-memory DSNs automatically clamp the pool to
 * max_open_conns=1, max_idle_conns=1, while cache=shared URIs remain multi-conn. */
static void
test_pool_sqlite_memory_protection_and_with_conn(void)
{
    const char* isolated_dsns[] = {
        "sqlite3://:memory:",
        ":memory:",
        "sqlite3://file::memory:",
        "sqlite3://file:corm_iso_mem?mode=memory",
        "sqlite3://file:corm_iso_mem2?mode=memory&cache=private",
    };

    for (size_t i = 0; i < sizeof(isolated_dsns) / sizeof(isolated_dsns[0]); i++) {
        corm_config_t cfg = CORM_DEFAULT_CONFIG;
        cfg.max_open_conns = 8;
        cfg.max_idle_conns = 4;
        cfg.timeout_ms = 50;

        corm_pool_t* pool = NULL;
        assert(corm_pool_create(isolated_dsns[i], &cfg, &pool) == CORM_OK);
        assert(pool->config.max_open_conns == 1);
        assert(pool->config.max_idle_conns == 1);

        /* First acquire succeeds; second must time out (single shared memory conn) */
        corm_t *db1 = NULL, *db2 = NULL;
        assert(corm_pool_acquire(pool, &db1) == CORM_OK && db1 != NULL);
        assert(corm_pool_acquire(pool, &db2) == CORM_ERR_TIMEOUT);
        assert(corm_pool_release(pool, db1) == CORM_OK);
        assert(corm_pool_destroy(pool) == CORM_OK);
    }

    /* Default config (NULL) on :memory: is also clamped and shares schema across borrows */
    corm_pool_t* mpool = NULL;
    assert(corm_pool_create("sqlite3://:memory:", NULL, &mpool) == CORM_OK);
    assert(mpool->config.max_open_conns == 1 && mpool->config.max_idle_conns == 1);

    /* corm_pool_with_conn NULL guards */
    assert(corm_pool_with_conn(NULL, with_conn_create_cb, NULL) == CORM_ERR_NULL);
    assert(corm_pool_with_conn(mpool, NULL, NULL) == CORM_ERR_NULL);

    /* Sequential corm_pool_with_conn borrows see the exact same in-memory DB */
    assert(corm_pool_with_conn(mpool,
                               with_conn_create_cb,
                               (void*)"CREATE TABLE wc_items (id INTEGER PRIMARY KEY); "
                                      "INSERT INTO wc_items VALUES (1), (2), (3);") == CORM_OK);
    int64_t cnt = 0;
    assert(corm_pool_with_conn(mpool, with_conn_count_cb, &cnt) == CORM_OK);
    assert(cnt == 3);

    /* Error path in callback must propagate error AND release connection cleanly */
    int called = 0;
    assert(corm_pool_with_conn(mpool, with_conn_fail_cb, &called) == CORM_ERR_QUERY);
    assert(called == 1);

    corm_pool_stats_t st;
    corm_pool_get_stats(mpool, &st);
    assert(st.active == 0 && st.idle == 1 && st.total == 1);
    assert(corm_pool_destroy(mpool) == CORM_OK);

    /* Shared-cache in-memory URI must NOT be clamped */
    corm_config_t scfg = CORM_DEFAULT_CONFIG;
    scfg.max_open_conns = 3;
    scfg.max_idle_conns = 3;
    scfg.timeout_ms = 500;
    corm_pool_t* spool = NULL;
    assert(corm_pool_create("sqlite3://file:corm_shared_mem_ok?mode=memory&cache=shared",
                            &scfg,
                            &spool) == CORM_OK);
    assert(spool->config.max_open_conns == 3);
    corm_t *s1 = NULL, *s2 = NULL;
    assert(corm_pool_acquire(spool, &s1) == CORM_OK);
    assert(corm_pool_acquire(spool, &s2) == CORM_OK);
    assert(corm_pool_release(spool, s1) == CORM_OK);
    assert(corm_pool_release(spool, s2) == CORM_OK);
    assert(corm_pool_destroy(spool) == CORM_OK);

    printf("test_pool_sqlite_memory_protection_and_with_conn PASSED\n");
}

/* ── corm_pool_acquire_timeout / corm_pool_set_on_open ── */

static int g_on_open_calls = 0;
static void
on_open_counter_cb(corm_pool_t* pool, corm_t* db, void* ctx)
{
    (void)pool;
    int* counter = (int*)ctx;
    assert(db != NULL);
    *counter += 1;
}

void
test_pool_acquire_timeout_override(void)
{
    corm_config_t cfg = {.struct_size = sizeof(corm_config_t),
                         .max_open_conns = 1,
                         .max_idle_conns = 1,
                         .timeout_ms = 3000};
    corm_pool_t*  pool = NULL;
    assert(corm_pool_create("sqlite3://:memory:", &cfg, &pool) == CORM_OK);

    corm_t* db1 = NULL;
    assert(corm_pool_acquire(pool, &db1) == CORM_OK);

    /* Per-call timeout must override the pool's 3000ms default: the call
     * must give up fast with CORM_ERR_TIMEOUT. */
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    corm_t*         db2 = NULL;
    corm_err_t      err = corm_pool_acquire_timeout(pool, &db2, 100);
    struct timespec t1;
    clock_gettime(CLOCK_MONOTONIC, &t1);
    assert(err == CORM_ERR_TIMEOUT && db2 == NULL);
    long waited_ms = (t1.tv_sec - t0.tv_sec) * 1000L + (t1.tv_nsec - t0.tv_nsec) / 1000000L;
    assert(waited_ms < 2000);

    /* Once a slot frees up, the same per-call timeout succeeds. */
    assert(corm_pool_release(pool, db1) == CORM_OK);
    assert(corm_pool_acquire_timeout(pool, &db2, 100) == CORM_OK && db2 != NULL);
    assert(corm_pool_release(pool, db2) == CORM_OK);

    assert(corm_pool_acquire_timeout(NULL, &db1, 0) == CORM_ERR_NULL);
    assert(corm_pool_acquire_timeout(pool, NULL, 0) == CORM_ERR_NULL);
    corm_pool_destroy(pool);
    printf("test_pool_acquire_timeout_override PASSED\n");
}

struct inf_block_ctx {
    corm_pool_t* pool;
    corm_t*      holder;
    corm_t*      db;
    corm_err_t   err;
};

static void*
inf_block_fn(void* arg)
{
    struct inf_block_ctx* c = (struct inf_block_ctx*)arg;
    /* timeout_ms == 0: no deadline, must block until the holder releases */
    c->err = corm_pool_acquire_timeout(c->pool, &c->db, 0);
    return NULL;
}

void
test_pool_acquire_timeout_zero_blocks(void)
{
    corm_config_t cfg = {.struct_size = sizeof(corm_config_t),
                         .max_open_conns = 1,
                         .max_idle_conns = 1,
                         .timeout_ms = 5000};
    corm_pool_t*  pool = NULL;
    assert(corm_pool_create("sqlite3://:memory:", &cfg, &pool) == CORM_OK);

    struct inf_block_ctx ctx = {0};
    assert(corm_pool_acquire(pool, &ctx.holder) == CORM_OK);

    pthread_t tid;
    ctx.pool = pool;
    ctx.db = NULL;
    ctx.err = CORM_OK;
    assert(pthread_create(&tid, NULL, inf_block_fn, &ctx) == 0);

    struct timespec sleep_ts = {.tv_sec = 0, .tv_nsec = 300000000L}; /* 300ms */
    nanosleep(&sleep_ts, NULL);
    assert(corm_pool_release(pool, ctx.holder) == CORM_OK);
    pthread_join(tid, NULL);

    assert(ctx.err == CORM_OK && ctx.db != NULL);
    assert(corm_pool_release(pool, ctx.db) == CORM_OK);
    corm_pool_destroy(pool);
    printf("test_pool_acquire_timeout_zero_blocks PASSED\n");
}

void
test_pool_on_open_hook(void)
{
    /* Phase A: hook fires once per NEW connection, never on idle reuse. */
    corm_config_t cfg = {.struct_size = sizeof(corm_config_t),
                         .max_open_conns = 2,
                         .max_idle_conns = 2,
                         .timeout_ms = 3000};
    corm_pool_t*  pool = NULL;
    assert(corm_pool_create("sqlite3://file:corm_test_pool_onopen?mode=memory&cache=shared",
                            &cfg,
                            &pool) == CORM_OK);
    corm_pool_set_on_open(pool, on_open_counter_cb, &g_on_open_calls);

    corm_t *db1 = NULL, *db2 = NULL;
    assert(corm_pool_acquire(pool, &db1) == CORM_OK);
    assert(g_on_open_calls == 1);
    assert(corm_pool_acquire(pool, &db2) == CORM_OK);
    assert(db2 != db1 && g_on_open_calls == 2);
    assert(corm_pool_release(pool, db1) == CORM_OK);
    assert(corm_pool_acquire(pool, &db1) == CORM_OK);
    assert(g_on_open_calls == 2);            /* idle reuse: hook must not fire */
    corm_pool_set_on_open(pool, NULL, NULL); /* clear */
    assert(corm_pool_release(pool, db1) == CORM_OK);
    assert(corm_pool_release(pool, db2) == CORM_OK);
    corm_pool_destroy(pool);

    /* Phase B: after clearing the hook, newly dialed connections do not call it. */
    corm_config_t cfg2 = {.struct_size = sizeof(corm_config_t), .timeout_ms = 3000};
    corm_pool_t*  pool2 = NULL;
    assert(corm_pool_create("sqlite3://:memory:", &cfg2, &pool2) == CORM_OK);
    corm_pool_set_on_open(pool2, on_open_counter_cb, &g_on_open_calls);
    corm_pool_set_on_open(pool2, NULL, NULL);
    corm_t* db3 = NULL;
    assert(corm_pool_acquire(pool2, &db3) == CORM_OK);
    assert(g_on_open_calls == 2); /* hook was cleared before any dial */
    assert(corm_pool_release(pool2, db3) == CORM_OK);
    corm_pool_destroy(pool2);

    /* NULL pool must be a no-op, not a crash. */
    corm_pool_set_on_open(NULL, on_open_counter_cb, &g_on_open_calls);
    printf("test_pool_on_open_hook PASSED\n");
}

struct file_sw_worker_ctx {
    corm_pool_t* pool;
    int          worker_id;
    int          iters;
    atomic_int*  errors;
};

static void*
file_sw_writer_fn(void* arg)
{
    struct file_sw_worker_ctx* c = (struct file_sw_worker_ctx*)arg;
    for (int i = 0; i < c->iters; i++) {
        corm_t* db = NULL;
        if (corm_pool_acquire(c->pool, &db) != CORM_OK || !db) {
            atomic_fetch_add(c->errors, 1);
            continue;
        }
        corm_err_t err = corm_begin(db);
        if (err == CORM_OK) {
            corm_value_t params[2] = {
                {.type = CORM_INT, .v.i = c->worker_id},
                {.type = CORM_INT, .v.i = i           },
            };
            err = corm_exec_params(db, "INSERT INTO sw_log (wid, seq) VALUES (?, ?)", params, 2);
            if (err == CORM_OK) {
                err = corm_commit(db);
            } else {
                corm_rollback(db);
            }
        }
        if (err != CORM_OK) {
            atomic_fetch_add(c->errors, 1);
        }
        assert(corm_pool_release(c->pool, db) == CORM_OK);
    }
    return NULL;
}

void
test_pool_sqlite_file_single_writer_default(void)
{
    char db_file[128], wal_file[140], shm_file[140];
    snprintf(db_file, sizeof(db_file), "/tmp/corm_test_pool_file_sw_%ld.db", (long)getpid());
    snprintf(wal_file, sizeof(wal_file), "%s-wal", db_file);
    snprintf(shm_file, sizeof(shm_file), "%s-shm", db_file);
    remove(db_file);
    remove(wal_file);
    remove(shm_file);

    char dsn_s3[160], dsn_s[160], dsn_uri_rwc[192], dsn_uri_ro[192], dsn_uri_ro_upper[192];
    snprintf(dsn_s3, sizeof(dsn_s3), "sqlite3://%s", db_file);
    snprintf(dsn_s, sizeof(dsn_s), "sqlite://%s", db_file);
    snprintf(dsn_uri_rwc, sizeof(dsn_uri_rwc), "sqlite3://file:%s?mode=rwc", db_file);
    snprintf(dsn_uri_ro, sizeof(dsn_uri_ro), "sqlite3://file:%s?mode=ro", db_file);
    snprintf(dsn_uri_ro_upper, sizeof(dsn_uri_ro_upper), "sqlite3://FILE:%s?mode=ro", db_file);

    /* 1. Writable file SQLite DSNs clamp to max_open=1, max_idle=1 by default
     *    across NULL config, CORM_DEFAULT_CONFIG, and partial designated init. */
    const char* writable_dsns[] = {dsn_s3, dsn_s, db_file, dsn_uri_rwc};
    for (size_t i = 0; i < sizeof(writable_dsns) / sizeof(writable_dsns[0]); i++) {
        corm_pool_t* p_null = NULL;
        assert(corm_pool_create(writable_dsns[i], NULL, &p_null) == CORM_OK);
        assert(p_null->config.max_open_conns == 1 && p_null->config.max_idle_conns == 1);
        assert(corm_pool_destroy(p_null) == CORM_OK);

        corm_config_t cfg_def = CORM_DEFAULT_CONFIG;
        cfg_def.max_open_conns = 8;
        cfg_def.max_idle_conns = 4;
        corm_pool_t* p_def = NULL;
        assert(corm_pool_create(writable_dsns[i], &cfg_def, &p_def) == CORM_OK);
        assert(p_def->config.max_open_conns == 1 && p_def->config.max_idle_conns == 1);
        assert(corm_pool_destroy(p_def) == CORM_OK);

        /* Partial designated init zero-fills sqlite_single_writer (DEFAULT=0 -> ON). */
        corm_config_t cfg_part = {.struct_size = sizeof(corm_config_t),
                                  .max_open_conns = 8,
                                  .max_idle_conns = 4,
                                  .timeout_ms = 5000};
        corm_pool_t*  p_part = NULL;
        assert(corm_pool_create(writable_dsns[i], &cfg_part, &p_part) == CORM_OK);
        assert(p_part->config.max_open_conns == 1 && p_part->config.max_idle_conns == 1);
        assert(corm_pool_destroy(p_part) == CORM_OK);
    }

    /* 2. 4-worker concurrent write burst under default config has 0 locked errors. */
    corm_pool_t* wpool = NULL;
    assert(corm_pool_create(dsn_s3, NULL, &wpool) == CORM_OK);
    corm_t* init_db = NULL;
    assert(corm_pool_acquire(wpool, &init_db) == CORM_OK);
    assert(corm_exec(init_db, "CREATE TABLE sw_log (id INTEGER PRIMARY KEY, wid INT, seq INT)") ==
           CORM_OK);
    assert(corm_pool_release(wpool, init_db) == CORM_OK);

    enum { NWORKERS = 4, NITERS = 25 };
    pthread_t                 tids[NWORKERS];
    struct file_sw_worker_ctx args[NWORKERS];
    atomic_int                errors = 0;
    for (int w = 0; w < NWORKERS; w++) {
        args[w] = (struct file_sw_worker_ctx){
            .pool = wpool, .worker_id = w, .iters = NITERS, .errors = &errors};
        assert(pthread_create(&tids[w], NULL, file_sw_writer_fn, &args[w]) == 0);
    }
    for (int w = 0; w < NWORKERS; w++) {
        pthread_join(tids[w], NULL);
    }
    assert(atomic_load(&errors) == 0);

    /* 3. Separate read-only pools (mode=ro, case-insensitive FILE:) are NOT clamped. */
    corm_config_t rcfg = CORM_DEFAULT_CONFIG;
    rcfg.max_open_conns = 4;
    rcfg.max_idle_conns = 4;
    corm_pool_t* rpool = NULL;
    assert(corm_pool_create(dsn_uri_ro, &rcfg, &rpool) == CORM_OK);
    assert(rpool->config.max_open_conns == 4 && rpool->config.max_idle_conns == 4);
    corm_t *r1 = NULL, *r2 = NULL;
    assert(corm_pool_acquire(rpool, &r1) == CORM_OK);
    assert(corm_pool_acquire(rpool, &r2) == CORM_OK);
    assert(r1 != r2);
    corm_result_t* cnt_res = NULL;
    assert(corm_raw(r1, "SELECT COUNT(*) FROM sw_log", &cnt_res) == CORM_OK);
    assert(cnt_res && cnt_res->row_count == 1 &&
           corm_result_int(cnt_res, 0, 0) == NWORKERS * NITERS);
    corm_result_release(cnt_res);
    assert(corm_pool_release(rpool, r1) == CORM_OK);
    assert(corm_pool_release(rpool, r2) == CORM_OK);
    assert(corm_pool_destroy(rpool) == CORM_OK);

    corm_pool_t* rpool_upper = NULL;
    assert(corm_pool_create(dsn_uri_ro_upper, &rcfg, &rpool_upper) == CORM_OK);
    assert(rpool_upper->config.max_open_conns == 4 && rpool_upper->config.max_idle_conns == 4);
    assert(corm_pool_destroy(rpool_upper) == CORM_OK);
    assert(corm_pool_destroy(wpool) == CORM_OK);

    /* 4. Explicit opt-out honors max_open_conns on file SQLite, while isolated
     *    :memory:, case-insensitive File::memory:, and empty file: temp DB stay clamped. */
    corm_config_t optout = CORM_DEFAULT_CONFIG;
    optout.max_open_conns = 3;
    optout.max_idle_conns = 3;
    optout.sqlite_single_writer = CORM_SQLITE_SINGLE_WRITER_OFF;
    corm_pool_t* mpool = NULL;
    assert(corm_pool_create(dsn_s3, &optout, &mpool) == CORM_OK);
    assert(mpool->config.max_open_conns == 3 && mpool->config.max_idle_conns == 3);
    assert(corm_pool_destroy(mpool) == CORM_OK);

    const char* isolated_dsns[] = {
        "sqlite3://:memory:",
        "sqlite3://File::memory:",
        "sqlite3://file:",
        "sqlite3://file:?cache=private",
    };
    for (size_t i = 0; i < sizeof(isolated_dsns) / sizeof(isolated_dsns[0]); i++) {
        corm_pool_t* iso_pool = NULL;
        assert(corm_pool_create(isolated_dsns[i], &optout, &iso_pool) == CORM_OK);
        assert(iso_pool->config.max_open_conns == 1 && iso_pool->config.max_idle_conns == 1);
        assert(corm_pool_destroy(iso_pool) == CORM_OK);
    }

    remove(db_file);
    remove(wal_file);
    remove(shm_file);
    printf("test_pool_sqlite_file_single_writer_default PASSED\n");
}

void
test_pool_acquire_timeout_caps_dial_retry(void)
{
    corm_config_t cfg = CORM_DEFAULT_CONFIG;
    cfg.max_open_conns = 1;
    cfg.max_idle_conns = 1;
    cfg.timeout_ms = 5000;
    corm_pool_t* pool = NULL;
    assert(corm_pool_create("sqlite3:///nonexistent_corm_dir_9f8e/fail.db", &cfg, &pool) ==
           CORM_OK);

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    corm_t*    db = NULL;
    corm_err_t err = corm_pool_acquire_timeout(pool, &db, 15);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    assert(err == CORM_ERR_TIMEOUT && db == NULL);
    int64_t elapsed_ms =
        (int64_t)(t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
    assert(elapsed_ms < 120);

    assert(corm_pool_destroy(pool) == CORM_OK);
    printf("test_pool_acquire_timeout_caps_dial_retry PASSED\n");
}

int
main(void)
{
    test_connection_pool();
    test_pool_timeout();
    test_pool_idle_limit();
    test_pool_conn_max_lifetime();
    test_raii_db();
    test_raii_pool();
    test_pool_stats();
    test_pool_dirty_tx_cleanup();
    test_pool_destroy_waiter_drain();
    test_sec55_release_busy_and_scrub();
    test_pool_failed_commit_no_poison();
    test_prod20_pool_monotonic_waiters_tail_evict_and_long_dsn();
    test_pool_fifo_order_no_barging();
    test_pool_fair_under_contention();
    test_pool_dead_conn_evict_and_recover();
    test_pool_try_acquire();
    test_pool_sqlite_memory_protection_and_with_conn();
    test_pool_acquire_timeout_override();
    test_pool_acquire_timeout_zero_blocks();
    test_pool_on_open_hook();
    test_pool_sqlite_file_single_writer_default();
    test_pool_acquire_timeout_caps_dial_retry();
    return 0;
}
