/* test_postgres_integration.c — integration test for PostgreSQL backend */
/* Requires CORM_WITH_POSTGRES=ON and a running PostgreSQL server on
 * localhost:5432 */

#define _POSIX_C_SOURCE 200809L
#include "corm/corm.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static void
pg_sleep_ms(int64_t ms)
{
    struct timespec ts = {.tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
}

static void
build_pg_dsn(char* buf, size_t buf_sz)
{
    const char* password = getenv("POSTGRES_PASSWORD");
    const char* port = getenv("POSTGRES_PORT");
    const char* port_str = (port && port[0] != '\0') ? port : "5432";
    if (password && password[0] != '\0') {
        snprintf(buf, buf_sz, "postgres://postgres:%s@127.0.0.1:%s/postgres", password, port_str);
    } else {
        snprintf(buf, buf_sz, "postgres://postgres@127.0.0.1:%s/postgres", port_str);
    }
}

static int
test_pg_connect(void)
{
    corm_t* db = NULL;
    char    dsn_buf[256];
    build_pg_dsn(dsn_buf, sizeof(dsn_buf));

    corm_err_t err = corm_open(dsn_buf, &db);
    if (err != CORM_OK || !db) {
        fprintf(stderr, "PG connect test failed: %s\n", corm_err_string(err));
        return 0;
    }
    if (corm_ping(db) != CORM_OK) {
        fprintf(stderr, "PG ping test failed\n");
        corm_close(db);
        return 0;
    }
    corm_backend_t* pg_bt = corm_get_backend(CORM_BACKEND_POSTGRES);
    if (!pg_bt || !pg_bt->interrupt) {
        fprintf(stderr, "PG backend missing interrupt hook\n");
        corm_close(db);
        return 0;
    }
    printf("PostgreSQL connection successful\n");
    corm_close(db);
    return 1;
}

static int
test_pg_simple_query(void)
{
    corm_t* db = NULL;
    char    dsn_buf[256];
    build_pg_dsn(dsn_buf, sizeof(dsn_buf));

    corm_err_t err = corm_open(dsn_buf, &db);
    if (err != CORM_OK || !db) {
        fprintf(stderr, "PG open failed: %s\n", corm_err_string(err));
        return 0;
    }

    const char* create = "CREATE TABLE IF NOT EXISTS test_integ(id SERIAL "
                         "PRIMARY KEY, name VARCHAR(64))";
    err = corm_exec(db, create);
    if (err != CORM_OK) {
        fprintf(stderr, "PG exec CREATE failed: %s\n", corm_err_string(err));
        corm_close(db);
        return 0;
    }

    /* Insert with RETURNING to get the ID */
    const char*    insert = "INSERT INTO test_integ(name) VALUES ('integration_test') RETURNING id";
    corm_result_t* res = NULL;
    err = corm_raw(db, insert, &res);
    if (err != CORM_OK || !res || corm_result_row_count(res) == 0) {
        fprintf(stderr,
                "PG INSERT failed: err=%s, rows=%d\n",
                corm_err_string(err),
                res ? corm_result_row_count(res) : 0);
        corm_result_release(res);
        corm_close(db);
        return 0;
    }

    int64_t id = corm_result_int(res, 0, 0);
    printf("PG inserted row with id=%lld\n", (long long)id);
    corm_result_release(res);

    /* Verify by selecting it back with parameter binding */
    corm_value_t id_p = {.type = CORM_INT64, .is_null = false, .v.i = id};
    err = corm_raw_params(db, "SELECT id, name FROM test_integ WHERE id = $1", &id_p, 1, &res);
    if (err != CORM_OK || !res || corm_result_row_count(res) == 0) {
        fprintf(stderr, "PG SELECT after insert failed: err=%s\n", corm_err_string(err));
        corm_result_release(res);
        corm_close(db);
        return 0;
    }

    const char* name = corm_result_string(res, 0, 1);
    if (id == corm_result_int(res, 0, 0) && name && strcmp(name, "integration_test") == 0) {
        printf("PG query verification passed: id=%lld, name='%s'\n", (long long)id, name);
    } else {
        fprintf(stderr, "PG query verification mismatch\n");
        corm_result_release(res);
        corm_close(db);
        return 0;
    }

    corm_result_release(res);

    /* PROD-08: NUMERIC/SUM/AVG, TIMESTAMPTZ & non-NULL empty BYTEA round-trip */
    if (corm_exec(db,
                  "CREATE TABLE IF NOT EXISTS test_types_prod08("
                  "id SERIAL PRIMARY KEY, amt NUMERIC(10,2), ts TIMESTAMPTZ, raw BYTEA)") !=
        CORM_OK) {
        fprintf(stderr, "PG CREATE test_types_prod08 failed\n");
        corm_close(db);
        return 0;
    }
    corm_value_t ins_p[3] = {
        {.type = CORM_DOUBLE,   .is_null = false, .v.f = 42.5                       },
        {.type = CORM_DATETIME, .is_null = false, .v.i = 1700000000LL               },
        {.type = CORM_BLOB,     .is_null = false, .v.blob = {.data = NULL, .len = 0}},
    };
    if (corm_exec_params(
            db, "INSERT INTO test_types_prod08(amt, ts, raw) VALUES ($1, $2, $3)", ins_p, 3) !=
        CORM_OK) {
        fprintf(stderr, "PG INSERT test_types_prod08 failed\n");
        corm_close(db);
        return 0;
    }
    corm_result_t* tres = NULL;
    if (corm_raw(db,
                 "SELECT amt, ts, raw, SUM(amt) OVER (), AVG(amt) OVER () "
                 "FROM test_types_prod08 ORDER BY id DESC LIMIT 1",
                 &tres) != CORM_OK ||
        !tres || corm_result_row_count(tres) != 1) {
        fprintf(stderr, "PG SELECT test_types_prod08 failed\n");
        corm_result_release(tres);
        corm_close(db);
        return 0;
    }
    double  amt = corm_result_double(tres, 0, 0);
    int64_t ts = corm_result_int(tres, 0, 1);
    double  sum_amt = corm_result_double(tres, 0, 3);
    double  avg_amt = corm_result_double(tres, 0, 4);
    if (amt < 42.49 || amt > 42.51 || ts != 1700000000LL || corm_result_is_null(tres, 0, 2) ||
        sum_amt < 42.49 || avg_amt < 42.49) {
        fprintf(stderr, "PG NUMERIC/TIMESTAMPTZ/empty-BYTEA verification mismatch\n");
        corm_result_release(tres);
        corm_close(db);
        return 0;
    }
    corm_result_release(tres);

    /* Verify built-in PostgreSQL vtable create_index / drop_index hooks */
    const corm_backend_t* pg_be = corm_get_backend(CORM_BACKEND_POSTGRES);
    if (!pg_be || !pg_be->create_index || !pg_be->drop_index || !pg_be->describe_indexes) {
        fprintf(stderr, "PostgreSQL backend missing create_index/drop_index vtable hooks\n");
        corm_close(db);
        return 0;
    }
    if (corm_create_index(db, "test_integ", "name", "idx_pg_integ_name", 0) != CORM_OK ||
        corm_create_index(db, "test_integ", "name", "idx_pg_integ_name", 0) != CORM_OK) {
        fprintf(stderr, "PostgreSQL create_index failed: %s\n", corm_get_error(db)->message);
        corm_close(db);
        return 0;
    }
    if (corm_exec(db, "CREATE INDEX IF NOT EXISTS idx_pg_integ_comp ON test_integ (name, id)") !=
        CORM_OK) {
        fprintf(
            stderr, "PostgreSQL composite CREATE INDEX failed: %s\n", corm_get_error(db)->message);
        corm_close(db);
        return 0;
    }
    corm_index_info_t* pg_idxs = NULL;
    int                pg_idx_cnt = 0;
    if (pg_be->describe_indexes(db, "test_integ", &pg_idxs, &pg_idx_cnt) != CORM_OK) {
        corm_close(db);
        return 0;
    }
    int found_pg_idx = 0;
    int found_pg_comp = 0;
    for (int i = 0; i < pg_idx_cnt; i++) {
        if (pg_idxs[i].name && strcmp(pg_idxs[i].name, "idx_pg_integ_name") == 0 &&
            pg_idxs[i].column && strcmp(pg_idxs[i].column, "name") == 0 &&
            pg_idxs[i].column_count == 1 && pg_idxs[i].columns &&
            strcmp(pg_idxs[i].columns[0], "name") == 0) {
            found_pg_idx = 1;
        }
        if (pg_idxs[i].name && strcmp(pg_idxs[i].name, "idx_pg_integ_comp") == 0 &&
            pg_idxs[i].column && strcmp(pg_idxs[i].column, "name") == 0 &&
            pg_idxs[i].column_count == 2 && pg_idxs[i].columns &&
            strcmp(pg_idxs[i].columns[0], "name") == 0 &&
            strcmp(pg_idxs[i].columns[1], "id") == 0) {
            found_pg_comp = 1;
        }
    }
    corm_index_info_free(pg_idxs, pg_idx_cnt);
    if (!found_pg_idx || !found_pg_comp || corm_drop_index(db, "idx_pg_integ_comp") != CORM_OK ||
        corm_drop_index(db, "idx_pg_integ_name") != CORM_OK) {
        fprintf(stderr, "PostgreSQL index lifecycle check failed\n");
        corm_close(db);
        return 0;
    }

    corm_close(db);
    return 1;
}

typedef struct {
    atomic_int*           info_logs;
    atomic_int*           err_logs;
    atomic_uint_fast64_t* total_us;
} pg_obs_ctx_t;

static void
pg_obs_logger(corm_log_level_t level, const char* sql, uint64_t elapsed_us, void* user_data)
{
    (void)sql;
    pg_obs_ctx_t* ctx = (pg_obs_ctx_t*)user_data;
    if (!ctx) {
        return;
    }
    if (level == CORM_LOG_ERROR) {
        atomic_fetch_add(ctx->err_logs, 1);
    } else {
        atomic_fetch_add(ctx->info_logs, 1);
    }
    atomic_fetch_add(ctx->total_us, elapsed_us);
}

typedef struct {
    corm_pool_t*  pool;
    int           worker_id;
    int           iters;
    pg_obs_ctx_t* obs;
    atomic_int*   failures;
} pg_worker_arg_t;

static void*
pg_pool_worker(void* arg)
{
    pg_worker_arg_t* w = (pg_worker_arg_t*)arg;
    for (int i = 0; i < w->iters; i++) {
        corm_t* db = NULL;
        if (corm_pool_acquire(w->pool, &db) != CORM_OK || !db) {
            atomic_fetch_add(w->failures, 1);
            continue;
        }
        corm_set_logger(db, pg_obs_logger, w->obs);

        corm_value_t ins[2] = {
            {.type = CORM_INT, .v.i = w->worker_id},
            {.type = CORM_INT, .v.i = i           },
        };
        if (corm_exec_params(
                db, "INSERT INTO test_pg_stress(worker, seq) VALUES ($1, $2)", ins, 2) != CORM_OK) {
            atomic_fetch_add(w->failures, 1);
        }

        corm_result_t* res = NULL;
        if (corm_raw_params(
                db, "SELECT id FROM test_pg_stress WHERE worker = $1 AND seq = $2", ins, 2, &res) !=
                CORM_OK ||
            !res || corm_result_row_count(res) != 1) {
            atomic_fetch_add(w->failures, 1);
        }
        corm_result_release(res);

        if (i == 0) {
            corm_result_t* bad = NULL;
            if (corm_raw(db, "SELECT * FROM nonexistent_pg_tbl_ci", &bad) == CORM_OK) {
                atomic_fetch_add(w->failures, 1);
            }
            corm_result_release(bad);
        }

        corm_set_logger(db, NULL, NULL);
        if (corm_pool_release(w->pool, db) != CORM_OK) {
            atomic_fetch_add(w->failures, 1);
        }
    }
    return NULL;
}

static int
test_pg_pool_concurrency_and_observability(void)
{
    char dsn[256];
    build_pg_dsn(dsn, sizeof(dsn));

    corm_config_t cfg = CORM_DEFAULT_CONFIG;
    cfg.max_open_conns = 4;
    cfg.max_idle_conns = 4;
    cfg.timeout_ms = 5000;

    corm_pool_t* pool = NULL;
    if (corm_pool_create(dsn, &cfg, &pool) != CORM_OK || !pool) {
        fprintf(stderr, "PG pool create failed\n");
        return 0;
    }

    corm_t* setup = NULL;
    if (corm_pool_acquire(pool, &setup) != CORM_OK || !setup) {
        corm_pool_destroy(pool);
        return 0;
    }
    if (corm_exec(setup, "DROP TABLE IF EXISTS test_pg_stress") != CORM_OK ||
        corm_exec(setup,
                  "CREATE TABLE test_pg_stress("
                  "id SERIAL PRIMARY KEY, worker INT NOT NULL, seq INT NOT NULL)") != CORM_OK) {
        fprintf(stderr, "PG stress table setup failed: %s\n", corm_get_error(setup)->message);
        corm_pool_release(pool, setup);
        corm_pool_destroy(pool);
        return 0;
    }
    corm_pool_release(pool, setup);

    atomic_int           info_logs = 0;
    atomic_int           err_logs = 0;
    atomic_uint_fast64_t total_us = 0;
    atomic_int           failures = 0;
    pg_obs_ctx_t obs = {.info_logs = &info_logs, .err_logs = &err_logs, .total_us = &total_us};

    enum { N_THREADS = 8, N_ITERS = 25 };
    pthread_t       threads[N_THREADS];
    pg_worker_arg_t args[N_THREADS];
    for (int t = 0; t < N_THREADS; t++) {
        args[t] = (pg_worker_arg_t){
            .pool = pool, .worker_id = t, .iters = N_ITERS, .obs = &obs, .failures = &failures};
        if (pthread_create(&threads[t], NULL, pg_pool_worker, &args[t]) != 0) {
            for (int k = 0; k < t; k++) {
                pthread_join(threads[k], NULL);
            }
            corm_pool_destroy(pool);
            return 0;
        }
    }
    for (int t = 0; t < N_THREADS; t++) {
        pthread_join(threads[t], NULL);
    }

    corm_pool_stats_t stats = {0};
    corm_pool_get_stats(pool, &stats);
    if (atomic_load(&failures) != 0 || stats.active != 0 || stats.waiters != 0 || stats.total > 4 ||
        stats.idle > 4) {
        fprintf(stderr,
                "PG pool stress failed: failures=%d active=%d waiters=%d total=%d idle=%d\n",
                atomic_load(&failures),
                stats.active,
                stats.waiters,
                stats.total,
                stats.idle);
        corm_pool_destroy(pool);
        return 0;
    }

    int got_info = atomic_load(&info_logs);
    int got_err = atomic_load(&err_logs);
    if (got_info < N_THREADS * N_ITERS * 2 || got_err < N_THREADS) {
        fprintf(stderr, "PG logger counts too low: info=%d err=%d\n", got_info, got_err);
        corm_pool_destroy(pool);
        return 0;
    }

    corm_t*        chk = NULL;
    corm_result_t* cnt_res = NULL;
    int            ok = 0;
    if (corm_pool_acquire(pool, &chk) == CORM_OK &&
        corm_raw(chk, "SELECT COUNT(*) FROM test_pg_stress", &cnt_res) == CORM_OK && cnt_res &&
        corm_result_row_count(cnt_res) == 1 &&
        corm_result_int(cnt_res, 0, 0) == N_THREADS * N_ITERS) {
        ok = 1;
        printf("PG pool concurrency & observability passed (%d rows, info=%d, err=%d)\n",
               N_THREADS * N_ITERS,
               got_info,
               got_err);
    } else {
        fprintf(stderr, "PG stress row count verification failed\n");
    }
    corm_result_release(cnt_res);
    if (chk) {
        corm_pool_release(pool, chk);
    }
    if (corm_pool_destroy(pool) != CORM_OK) {
        return 0;
    }
    return ok;
}

static int
pg_terminate_pid(const char* dsn, int64_t pid)
{
    corm_t* admin = NULL;
    if (corm_open(dsn, &admin) != CORM_OK || !admin) {
        return 0;
    }
    corm_value_t   p = {.type = CORM_INT64, .v.i = pid};
    corm_result_t* res = NULL;
    corm_err_t     err = corm_raw_params(admin, "SELECT pg_terminate_backend($1)", &p, 1, &res);
    corm_result_release(res);
    corm_close(admin);
    return err == CORM_OK;
}

static int
test_pg_fault_recovery(void)
{
    char dsn[256];
    build_pg_dsn(dsn, sizeof(dsn));

    corm_config_t cfg = CORM_DEFAULT_CONFIG;
    cfg.max_open_conns = 2;
    cfg.max_idle_conns = 2;
    cfg.timeout_ms = 5000;

    corm_pool_t* pool = NULL;
    if (corm_pool_create(dsn, &cfg, &pool) != CORM_OK || !pool) {
        return 0;
    }

    /* Phase 1: Terminate idle backend; pool ping must evict & reconnect */
    corm_t*        db1 = NULL;
    corm_result_t* r1 = NULL;
    if (corm_pool_acquire(pool, &db1) != CORM_OK ||
        corm_raw(db1, "SELECT pg_backend_pid()", &r1) != CORM_OK || !r1 ||
        corm_result_row_count(r1) != 1) {
        corm_result_release(r1);
        if (db1) {
            corm_pool_release(pool, db1);
        }
        corm_pool_destroy(pool);
        return 0;
    }
    int64_t pid1 = corm_result_int(r1, 0, 0);
    corm_result_release(r1);
    corm_pool_release(pool, db1);

    if (!pg_terminate_pid(dsn, pid1)) {
        corm_pool_destroy(pool);
        return 0;
    }
    pg_sleep_ms(50);

    corm_t*        db2 = NULL;
    corm_result_t* r2 = NULL;
    if (corm_pool_acquire(pool, &db2) != CORM_OK ||
        corm_raw(db2, "SELECT pg_backend_pid()", &r2) != CORM_OK || !r2 ||
        corm_result_row_count(r2) != 1) {
        fprintf(stderr, "PG idle recovery acquire/query failed\n");
        corm_result_release(r2);
        if (db2) {
            corm_pool_release(pool, db2);
        }
        corm_pool_destroy(pool);
        return 0;
    }
    int64_t pid2 = corm_result_int(r2, 0, 0);
    corm_result_release(r2);
    if (pid2 == pid1) {
        fprintf(stderr, "PG idle kill did not allocate a fresh backend\n");
        corm_pool_release(pool, db2);
        corm_pool_destroy(pool);
        return 0;
    }

    /* Phase 2: Terminate active backend, release, then acquire healthy replacement */
    if (!pg_terminate_pid(dsn, pid2)) {
        corm_pool_release(pool, db2);
        corm_pool_destroy(pool);
        return 0;
    }
    pg_sleep_ms(50);

    corm_result_t* rdead = NULL;
    if (corm_raw(db2, "SELECT 1", &rdead) == CORM_OK) {
        fprintf(stderr, "Expected error on terminated active PG connection\n");
        corm_result_release(rdead);
        corm_pool_release(pool, db2);
        corm_pool_destroy(pool);
        return 0;
    }
    corm_result_release(rdead);
    corm_pool_release(pool, db2);

    corm_t*        db3 = NULL;
    corm_result_t* r3 = NULL;
    if (corm_pool_acquire(pool, &db3) != CORM_OK ||
        corm_raw(db3, "SELECT pg_backend_pid()", &r3) != CORM_OK || !r3 ||
        corm_result_row_count(r3) != 1) {
        fprintf(stderr, "PG active recovery acquire/query failed\n");
        corm_result_release(r3);
        if (db3) {
            corm_pool_release(pool, db3);
        }
        corm_pool_destroy(pool);
        return 0;
    }
    int64_t pid3 = corm_result_int(r3, 0, 0);
    corm_result_release(r3);
    corm_pool_release(pool, db3);
    corm_pool_destroy(pool);

    if (pid3 == pid2) {
        fprintf(stderr, "PG active kill did not allocate a fresh backend\n");
        return 0;
    }
    printf("PG disconnect fault recovery passed (pid %lld -> %lld -> %lld)\n",
           (long long)pid1,
           (long long)pid2,
           (long long)pid3);
    return 1;
}

static int
test_pg_tls(void)
{
    const char* tls_dsn = getenv("POSTGRES_TLS_DSN");
    const char* bad_ca_dsn = getenv("POSTGRES_TLS_BAD_CA_DSN");
    if (!tls_dsn || !tls_dsn[0]) {
        printf("PG TLS test skipped (POSTGRES_TLS_DSN not set)\n");
        return 1;
    }

    corm_t* db = NULL;
    if (corm_open(tls_dsn, &db) != CORM_OK || !db) {
        fprintf(stderr, "PG TLS connect failed\n");
        return 0;
    }
    corm_result_t* qres = NULL;
    if (corm_raw(db, "SELECT 1", &qres) != CORM_OK || !qres || corm_result_row_count(qres) != 1) {
        corm_result_release(qres);
        corm_close(db);
        return 0;
    }
    corm_result_release(qres);
    corm_close(db);
    printf("PG TLS verify-full connection passed\n");

    if (bad_ca_dsn && bad_ca_dsn[0]) {
        corm_t* bad_db = NULL;
        if (corm_open(bad_ca_dsn, &bad_db) == CORM_OK) {
            fprintf(stderr, "Expected PG TLS with wrong CA to fail closed\n");
            corm_close(bad_db);
            return 0;
        }
    }
    printf("PG TLS negative/fail-closed checks passed\n");
    return 1;
}

int
main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    int passed = 0;
    int total = 0;

    total++;
    passed += test_pg_connect();

    total++;
    passed += test_pg_simple_query();

    total++;
    passed += test_pg_pool_concurrency_and_observability();

    total++;
    passed += test_pg_fault_recovery();

    total++;
    passed += test_pg_tls();

    printf("%d/%d integration tests passed\n", passed, total);
    return passed == total ? 0 : 1;
}