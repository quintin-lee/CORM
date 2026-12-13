/* test_pgbouncer_integration.c — PostgreSQL PgBouncer transaction-pooling tests
 *
 * Purpose: Verify CORM against PgBouncer in `pool_mode = transaction`:
 *   1. Modern PgBouncer (`max_prepared_statements > 0`) with CORM default
 *      prepared statement cache (`stmt_cache_size >= 0`).
 *   2. Stateless / legacy PgBouncer (`max_prepared_statements = 0`) with CORM
 *      prepared statement cache disabled (`stmt_cache_size = -1`, using unnamed
 *      PQexecParams).
 *   3. Session error cleanup (unique constraint violation -> release -> re-acquire).
 *
 * Environment variables:
 *   PGBOUNCER_TXN_DSN     — PgBouncer txn-mode DSN (max_prepared_statements > 0)
 *   PGBOUNCER_NOPREP_DSN  — PgBouncer txn-mode DSN (max_prepared_statements = 0)
 *   CORM_REQUIRE_PGBOUNCER=1 — fail instead of skipping if DSNs are unset
 */

#define _POSIX_C_SOURCE 200809L
#include "corm/corm.h"
#include <assert.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    corm_pool_t* pool;
    const char*  table_name;
    int          worker_id;
    int          iters;
    atomic_int*  failures;
    atomic_int*  committed;
} pgb_worker_arg_t;

static const char*
pgb_env(const char* name)
{
    const char* v = getenv(name);
    return (v && v[0]) ? v : NULL;
}

static bool
pgb_require_enabled(void)
{
    const char* req = pgb_env("CORM_REQUIRE_PGBOUNCER");
    return req && strcmp(req, "1") == 0;
}

static void*
pgb_txn_worker(void* arg)
{
    pgb_worker_arg_t* w = (pgb_worker_arg_t*)arg;
    for (int i = 0; i < w->iters; i++) {
        corm_t* db = NULL;
        if (corm_pool_acquire(w->pool, &db) != CORM_OK || !db) {
            atomic_fetch_add(w->failures, 1);
            continue;
        }
        if (corm_begin(db) != CORM_OK) {
            fprintf(stderr,
                    "pgb worker %d begin failed: %s\n",
                    w->worker_id,
                    corm_get_error(db)->message);
            atomic_fetch_add(w->failures, 1);
            corm_pool_release(w->pool, db);
            continue;
        }

        char code[64];
        snprintf(code, sizeof(code), "W%d-I%d", w->worker_id, i);
        char ins_sql[256];
        snprintf(ins_sql,
                 sizeof(ins_sql),
                 "INSERT INTO %s(code, worker, seq) VALUES($1, $2, $3)",
                 w->table_name);
        corm_value_t ins_params[3] = {
            {.type = CORM_TEXT, .v.s = code        },
            {.type = CORM_INT,  .v.i = w->worker_id},
            {.type = CORM_INT,  .v.i = i           },
        };
        if (corm_exec_params(db, ins_sql, ins_params, 3) != CORM_OK) {
            fprintf(stderr,
                    "pgb worker %d insert failed: %s\n",
                    w->worker_id,
                    corm_get_error(db)->message);
            atomic_fetch_add(w->failures, 1);
            corm_rollback(db);
            corm_pool_release(w->pool, db);
            continue;
        }

        char sel_sql[256];
        snprintf(
            sel_sql, sizeof(sel_sql), "SELECT worker, seq FROM %s WHERE code = $1", w->table_name);
        corm_value_t   sel_param = {.type = CORM_TEXT, .v.s = code};
        corm_result_t* res = NULL;
        if (corm_raw_params(db, sel_sql, &sel_param, 1, &res) != CORM_OK || !res ||
            corm_result_row_count(res) != 1 || corm_result_int(res, 0, 0) != w->worker_id ||
            corm_result_int(res, 0, 1) != i) {
            fprintf(stderr,
                    "pgb worker %d select failed: %s\n",
                    w->worker_id,
                    corm_get_error(db)->message);
            atomic_fetch_add(w->failures, 1);
            corm_result_release(res);
            corm_rollback(db);
            corm_pool_release(w->pool, db);
            continue;
        }
        corm_result_release(res);

        /* Intentionally rollback every 5th transaction to verify rollback isolation. */
        if (i % 5 == 4) {
            if (corm_rollback(db) != CORM_OK) {
                atomic_fetch_add(w->failures, 1);
            }
        } else {
            if (corm_commit(db) != CORM_OK) {
                fprintf(stderr,
                        "pgb worker %d commit failed: %s\n",
                        w->worker_id,
                        corm_get_error(db)->message);
                atomic_fetch_add(w->failures, 1);
                corm_rollback(db);
            } else {
                atomic_fetch_add(w->committed, 1);
            }
        }
        if (corm_pool_release(w->pool, db) != CORM_OK) {
            atomic_fetch_add(w->failures, 1);
        }
    }
    return NULL;
}

static int
run_pgb_pool_suite(const char* label, const char* dsn, const char* table_name, int stmt_cache_size)
{
    corm_config_t cfg = CORM_DEFAULT_CONFIG;
    cfg.max_open_conns = 8;
    cfg.max_idle_conns = 4;
    cfg.timeout_ms = 10000;
    cfg.stmt_cache_size = stmt_cache_size;

    corm_pool_t* pool = NULL;
    corm_err_t   err = corm_pool_create(dsn, &cfg, &pool);
    if (err != CORM_OK || !pool) {
        fprintf(stderr, "%s: pool create failed (%s)\n", label, corm_err_string(err));
        return 0;
    }

    /* Setup fresh table. */
    corm_t* setup = NULL;
    assert(corm_pool_acquire(pool, &setup) == CORM_OK && setup != NULL);
    char ddl[512];
    snprintf(ddl,
             sizeof(ddl),
             "DROP TABLE IF EXISTS %s; "
             "CREATE TABLE %s("
             "id BIGSERIAL PRIMARY KEY, "
             "code TEXT NOT NULL UNIQUE, "
             "worker INT NOT NULL, "
             "seq INT NOT NULL)",
             table_name,
             table_name);
    if (corm_exec(setup, ddl) != CORM_OK) {
        fprintf(stderr, "%s: setup DDL failed: %s\n", label, corm_get_error(setup)->message);
        corm_pool_release(pool, setup);
        corm_pool_destroy(pool);
        return 0;
    }
    corm_pool_release(pool, setup);

    /* Concurrent workers exercising prepared/unnamed statements across pooled backend swaps. */
    enum { N_THREADS = 4, N_ITERS = 20 };
    atomic_int       failures = 0;
    atomic_int       committed = 0;
    pthread_t        threads[N_THREADS];
    pgb_worker_arg_t args[N_THREADS];

    for (int t = 0; t < N_THREADS; t++) {
        args[t] = (pgb_worker_arg_t){
            .pool = pool,
            .table_name = table_name,
            .worker_id = t,
            .iters = N_ITERS,
            .failures = &failures,
            .committed = &committed,
        };
        assert(pthread_create(&threads[t], NULL, pgb_txn_worker, &args[t]) == 0);
    }
    for (int t = 0; t < N_THREADS; t++) {
        pthread_join(threads[t], NULL);
    }

    /* Verify exact committed count and error cleanup across pool release/re-acquire. */
    corm_t* verify = NULL;
    assert(corm_pool_acquire(pool, &verify) == CORM_OK && verify != NULL);

    char cnt_sql[256];
    snprintf(cnt_sql, sizeof(cnt_sql), "SELECT COUNT(*) FROM %s", table_name);
    corm_result_t* res = NULL;
    assert(corm_raw(verify, cnt_sql, &res) == CORM_OK && res && corm_result_row_count(res) == 1);
    int64_t row_cnt = corm_result_int(res, 0, 0);
    corm_result_release(res);

    int expected_committed = N_THREADS * (N_ITERS - N_ITERS / 5);
    if (atomic_load(&failures) != 0 || atomic_load(&committed) != expected_committed ||
        row_cnt != expected_committed) {
        fprintf(stderr,
                "%s: FAIL (failures=%d committed=%d expected=%d db_rows=%" PRId64 ")\n",
                label,
                atomic_load(&failures),
                atomic_load(&committed),
                expected_committed,
                row_cnt);
        corm_pool_release(pool, verify);
        corm_pool_destroy(pool);
        return 0;
    }

    /* Trigger duplicate error -> release -> re-acquire -> must recover cleanly. */
    char dup_sql[256];
    snprintf(dup_sql,
             sizeof(dup_sql),
             "INSERT INTO %s(code, worker, seq) VALUES($1, $2, $3)",
             table_name);
    corm_value_t dup_params[3] = {
        {.type = CORM_TEXT, .v.s = "W0-I0"},
        {.type = CORM_INT,  .v.i = 0      },
        {.type = CORM_INT,  .v.i = 0      },
    };
    assert(corm_exec_params(verify, dup_sql, dup_params, 3) == CORM_ERR_DUP);
    assert(corm_pool_release(pool, verify) == CORM_OK);

    corm_t* after = NULL;
    assert(corm_pool_acquire(pool, &after) == CORM_OK && after != NULL);
    assert(corm_ping(after) == CORM_OK);
    char drop_sql[128];
    snprintf(drop_sql, sizeof(drop_sql), "DROP TABLE IF EXISTS %s", table_name);
    assert(corm_exec(after, drop_sql) == CORM_OK);
    assert(corm_pool_release(pool, after) == CORM_OK);

    corm_pool_stats_t st = {0};
    corm_pool_get_stats(pool, &st);
    assert(st.active == 0 && st.waiters == 0);
    corm_pool_destroy(pool);

    printf("%s: PASS (committed=%d)\n", label, expected_committed);
    return 1;
}

int
main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    corm_init();

    const char* txn_dsn = pgb_env("PGBOUNCER_TXN_DSN");
    const char* noprep_dsn = pgb_env("PGBOUNCER_NOPREP_DSN");
    bool        required = pgb_require_enabled();

    int passed = 0;
    int total = 0;

    total++;
    if (!txn_dsn) {
        if (required) {
            fprintf(stderr, "pgbouncer txn (cached): FAIL (PGBOUNCER_TXN_DSN unset)\n");
        } else {
            printf("pgbouncer txn (cached): SKIP (PGBOUNCER_TXN_DSN unset)\n");
            passed++;
        }
    } else {
        passed += run_pgb_pool_suite("pgbouncer txn (cached)", txn_dsn, "corm_pgb_txn_items", 64);
    }

    total++;
    if (!noprep_dsn) {
        if (required) {
            fprintf(stderr, "pgbouncer noprep (uncached): FAIL (PGBOUNCER_NOPREP_DSN unset)\n");
        } else {
            printf("pgbouncer noprep (uncached): SKIP (PGBOUNCER_NOPREP_DSN unset)\n");
            passed++;
        }
    } else {
        passed += run_pgb_pool_suite(
            "pgbouncer noprep (uncached)", noprep_dsn, "corm_pgb_noprep_items", -1);
    }

    printf("pgbouncer integration: %d/%d passed\n", passed, total);
    return (passed == total) ? 0 : 1;
}
