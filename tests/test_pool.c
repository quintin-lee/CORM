#include "corm/corm.h"
#include "corm/pool.h"
#include "internal/corm_internal.h"
#include "internal/pool.h"
#include <assert.h>
#include <stdio.h>
#include <time.h>

void
test_connection_pool(void)
{
    corm_config_t cfg = {.max_open_conns = 2, .max_idle_conns = 2, .timeout_ms = 5000};
    corm_pool_t*  pool = NULL;
    corm_err_t    err = corm_pool_create("sqlite3://:memory:", cfg, &pool);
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
    corm_config_t cfg = {.max_open_conns = 1, .max_idle_conns = 1, .timeout_ms = 100};
    corm_pool_t*  pool = NULL;
    assert(corm_pool_create("sqlite3://:memory:", cfg, &pool) == CORM_OK);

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
    corm_config_t cfg = {
        .max_open_conns = 0, .max_idle_conns = 2, .conn_max_lifetime_ms = 0, .timeout_ms = 5000};
    corm_pool_t* pool = NULL;
    assert(corm_pool_create("sqlite3://:memory:", cfg, &pool) == CORM_OK);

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
    corm_config_t cfg = {
        .max_open_conns = 0, .max_idle_conns = 2, .conn_max_lifetime_ms = 50, .timeout_ms = 5000};
    corm_pool_t* pool = NULL;
    assert(corm_pool_create("sqlite3://:memory:", cfg, &pool) == CORM_OK);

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
    corm_config_t cfg = {.max_open_conns = 2, .max_idle_conns = 2, .timeout_ms = 5000};
    corm_pool_t*  pool = NULL;
    corm_err_t    err = corm_pool_create("sqlite3://:memory:", cfg, &pool);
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
    corm_config_t cfg = {.max_open_conns = 4, .max_idle_conns = 2, .timeout_ms = 5000};
    corm_pool_t*  pool = NULL;
    corm_err_t    err = corm_pool_create("sqlite3://:memory:", cfg, &pool);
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

    corm_config_t cfg = {.max_open_conns = 1, .max_idle_conns = 1, .timeout_ms = 5000};
    corm_pool_t*  pool = NULL;
    assert(corm_pool_create(db_path, cfg, &pool) == CORM_OK);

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
        assert(corm_pool_create("sqlite3://:memory:", cfg, &pool) == CORM_OK);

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
        assert(corm_pool_destroy(pool) == CORM_OK);
        pthread_join(tid, NULL);
    }
    printf("test_pool_destroy_waiter_drain PASSED\n");
}

static void
sec55_dummy_logger(corm_log_level_t lvl, const char* sql, unsigned long us, void* ud)
{
    (void)lvl;
    (void)sql;
    (void)us;
    (void)ud;
}

static void
test_sec55_release_busy_and_scrub(void)
{
    corm_config_t cfg = {.max_open_conns = 1, .max_idle_conns = 1, .timeout_ms = 5000};
    corm_pool_t*  pool = NULL;
    assert(corm_pool_create("sqlite3://:memory:", cfg, &pool) == CORM_OK);

    corm_t* db1 = NULL;
    assert(corm_pool_acquire(pool, &db1) == CORM_OK);

    corm_cache_t* cache = NULL;
    assert(corm_cache_memory_open(&cache) == CORM_OK);
    corm_cache_config_t ccfg = CORM_CACHE_DEFAULT_CONFIG;
    assert(corm_attach_cache(db1, cache, ccfg) == CORM_OK);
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
    corm_config_t cfg = {.max_open_conns = 1, .max_idle_conns = 1, .timeout_ms = 1000};
    corm_pool_t*  pool = NULL;
    assert(corm_pool_create("sqlite3://:memory:", cfg, &pool) == CORM_OK);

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
    return 0;
}
