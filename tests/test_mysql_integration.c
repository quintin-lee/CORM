/* test_mysql_integration.c — integration test for MySQL backend */
/* Requires CORM_WITH_MYSQL=ON and a running MySQL server on localhost:3306 */

#define _POSIX_C_SOURCE 200809L
#include "corm/corm.h"
#include "internal/corm_internal.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static void
mysql_sleep_ms(int64_t ms)
{
    struct timespec ts = {.tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
}

static void
build_mysql_dsn(char* buf, size_t buf_sz)
{
    const char* password = getenv("MYSQL_ROOT_PASSWORD");
    if (password && password[0] != '\0') {
        snprintf(buf, buf_sz, "mysql://root:%s@127.0.0.1:3306/corm_test", password);
    } else {
        snprintf(buf, buf_sz, "mysql://root:@127.0.0.1:3306/corm_test");
    }
}

static int
test_mysql_connect(void)
{
    corm_t* db = NULL;
    char    dsn_buf[256];
    build_mysql_dsn(dsn_buf, sizeof(dsn_buf));

    corm_err_t err = corm_open(dsn_buf, &db);
    if (err != CORM_OK || !db) {
        fprintf(stderr, "MySQL connect test failed: %s\n", corm_err_string(err));
        return 0;
    }
    if (corm_ping(db) != CORM_OK) {
        fprintf(stderr, "MySQL ping test failed\n");
        corm_close(db);
        return 0;
    }
    printf("MySQL connection successful\n");
    corm_close(db);
    return 1;
}

static int
test_mysql_simple_query(void)
{
    corm_t* db = NULL;
    char    dsn_buf[256];
    build_mysql_dsn(dsn_buf, sizeof(dsn_buf));

    corm_err_t err = corm_open(dsn_buf, &db);
    if (err != CORM_OK || !db) {
        fprintf(stderr, "MySQL open failed: %s\n", corm_err_string(err));
        return 0;
    }

    int         ok = 0;
    const char* create = "CREATE TABLE IF NOT EXISTS test_integ(id INT "
                         "AUTO_INCREMENT PRIMARY KEY, name VARCHAR(64))";
    err = corm_exec(db, create);
    if (err != CORM_OK) {
        fprintf(stderr, "MySQL exec CREATE failed: %s\n", corm_err_string(err));
        corm_close(db);
        return 0;
    }

    const char* insert = "INSERT INTO test_integ(name) VALUES ('integration_test')";
    err = corm_exec(db, insert);
    if (err != CORM_OK) {
        fprintf(stderr, "MySQL exec INSERT failed: %s\n", corm_err_string(err));
        corm_close(db);
        return 0;
    }

    corm_result_t* res = NULL;
    err = corm_raw(db, "SELECT id, name FROM test_integ ORDER BY id DESC LIMIT 1", &res);
    if (err != CORM_OK || !res || corm_result_row_count(res) == 0) {
        fprintf(stderr,
                "MySQL SELECT failed or no rows: err=%s, rows=%d\n",
                corm_err_string(err),
                res ? corm_result_row_count(res) : 0);
        corm_result_release(res);
        corm_close(db);
        return 0;
    }

    int64_t     id = corm_result_int(res, 0, 0);
    const char* name = corm_result_string(res, 0, 1);
    if (id <= 0 || !name || strcmp(name, "integration_test") != 0) {
        fprintf(stderr,
                "MySQL query verification mismatch: id=%lld, name='%s'\n",
                (long long)id,
                name ? name : "(null)");
        corm_result_release(res);
        corm_close(db);
        return 0;
    }
    printf("MySQL query verification passed: id=%lld, name='%s'\n", (long long)id, name);
    corm_result_release(res);

    /* SEC-01 / PROD-06: parameterized SELECT with CORM_DATETIME must preserve value */
    corm_value_t   dt_param = {.type = CORM_DATETIME, .is_null = false, .v.i = 1700000000LL};
    corm_result_t* dt_res = NULL;
    err = corm_raw_params(db, "SELECT ? AS ts_col", &dt_param, 1, &dt_res);
    if (err != CORM_OK || !dt_res || corm_result_row_count(dt_res) != 1 ||
        corm_result_int(dt_res, 0, 0) != 1700000000LL) {
        fprintf(stderr, "MySQL DATETIME parameterized query failed: %s\n", corm_err_string(err));
        corm_result_release(dt_res);
        corm_close(db);
        return 0;
    }
    printf("MySQL DATETIME parameterized query passed\n");
    corm_result_release(dt_res);

    /* PROD-06: TEXT, DECIMAL/SUM/AVG, DATETIME column & 4-byte UTF-8 */
    if (corm_exec(db,
                  "CREATE TABLE IF NOT EXISTS test_types_prod06("
                  "id INT AUTO_INCREMENT PRIMARY KEY, "
                  "t TEXT, amt DECIMAL(10,2), ts DATETIME, emoji VARCHAR(64)) "
                  "CHARACTER SET utf8mb4") != CORM_OK) {
        fprintf(stderr, "MySQL CREATE test_types_prod06 failed\n");
        corm_close(db);
        return 0;
    }
    corm_value_t tp[4] = {
        {.type = CORM_TEXT,     .is_null = false, .v.s = "hello_text"      },
        {.type = CORM_DOUBLE,   .is_null = false, .v.f = 123.45            },
        {.type = CORM_DATETIME, .is_null = false, .v.i = 1700000000LL      },
        {.type = CORM_STRING,   .is_null = false, .v.s = "\xf0\x9f\x9a\x80"},
    };
    if (corm_exec_params(
            db, "INSERT INTO test_types_prod06(t, amt, ts, emoji) VALUES (?, ?, ?, ?)", tp, 4) !=
        CORM_OK) {
        fprintf(stderr, "MySQL INSERT test_types_prod06 failed\n");
        corm_close(db);
        return 0;
    }
    corm_result_t* tres = NULL;
    if (corm_raw_params(db,
                        "SELECT t, amt, ts, emoji FROM test_types_prod06 WHERE id > ? "
                        "ORDER BY id DESC LIMIT 1",
                        &(corm_value_t){.type = CORM_INT, .v.i = 0},
                        1,
                        &tres) != CORM_OK ||
        !tres || corm_result_row_count(tres) != 1) {
        fprintf(stderr, "MySQL SELECT test_types_prod06 failed\n");
        corm_result_release(tres);
        corm_close(db);
        return 0;
    }
    const char* got_t = corm_result_string(tres, 0, 0);
    double      got_amt = corm_result_double(tres, 0, 1);
    int64_t     got_ts = corm_result_int(tres, 0, 2);
    const char* got_em = corm_result_string(tres, 0, 3);
    if (!got_t || strcmp(got_t, "hello_text") != 0 || got_amt < 123.44 || got_amt > 123.46 ||
        got_ts != 1700000000LL || !got_em || strcmp(got_em, "\xf0\x9f\x9a\x80") != 0) {
        fprintf(stderr, "MySQL TEXT/DECIMAL/DATETIME/utf8mb4 mismatch\n");
        corm_result_release(tres);
        corm_close(db);
        return 0;
    }
    corm_result_release(tres);

    corm_result_t* agg_res = NULL;
    if (corm_raw(db, "SELECT SUM(amt), AVG(amt) FROM test_types_prod06", &agg_res) != CORM_OK ||
        !agg_res || corm_result_row_count(agg_res) != 1 ||
        corm_result_double(agg_res, 0, 0) < 100.0 || corm_result_double(agg_res, 0, 1) < 100.0) {
        fprintf(stderr, "MySQL DECIMAL SUM/AVG failed\n");
        corm_result_release(agg_res);
        corm_close(db);
        return 0;
    }
    corm_result_release(agg_res);

    /* SEC-02: large (>4KB) TEXT and (>64KB) BLOB via prepared statement */
    if (corm_exec(db,
                  "CREATE TABLE IF NOT EXISTS test_large(id INT AUTO_INCREMENT PRIMARY KEY, "
                  "big_txt LONGTEXT, big_bin LONGBLOB)") != CORM_OK) {
        fprintf(stderr, "MySQL CREATE test_large failed\n");
        corm_close(db);
        return 0;
    }
    size_t         txt_sz = 8192;
    size_t         bin_sz = 80000;
    char*          big_txt = (char*)malloc(txt_sz + 1);
    unsigned char* big_bin = (unsigned char*)malloc(bin_sz);
    if (!big_txt || !big_bin) {
        free(big_txt);
        free(big_bin);
        corm_close(db);
        return 0;
    }
    memset(big_txt, 'A', txt_sz);
    big_txt[txt_sz] = '\0';
    memset(big_bin, 0x5A, bin_sz);
    corm_value_t ins_p[2] = {
        {.type = CORM_TEXT, .is_null = false, .v.s = big_txt             },
        {.type = CORM_BLOB, .is_null = false, .v.blob = {big_bin, bin_sz}},
    };
    err = corm_exec_params(db, "INSERT INTO test_large(big_txt, big_bin) VALUES (?, ?)", ins_p, 2);
    free(big_txt);
    free(big_bin);
    if (err != CORM_OK) {
        fprintf(stderr, "MySQL INSERT test_large failed: %s\n", corm_err_string(err));
        corm_close(db);
        return 0;
    }

    corm_value_t   id_p = {.type = CORM_INT64, .is_null = false, .v.i = 0};
    corm_result_t* lres = NULL;
    err = corm_raw_params(db,
                          "SELECT big_txt, big_bin FROM test_large WHERE id > ? "
                          "ORDER BY id DESC LIMIT 1",
                          &id_p,
                          1,
                          &lres);
    if (err != CORM_OK || !lres || corm_result_row_count(lres) != 1) {
        fprintf(stderr, "MySQL SELECT test_large failed: %s\n", corm_err_string(err));
        corm_result_release(lres);
        corm_close(db);
        return 0;
    }
    const char*   got_txt = corm_result_string(lres, 0, 0);
    corm_value_t* got_bin = corm_result_value(lres, 0, 1);
    if (!got_txt || strlen(got_txt) != txt_sz || !got_bin || got_bin->v.blob.len != bin_sz) {
        fprintf(stderr, "MySQL large TEXT/BLOB verification mismatch\n");
        corm_result_release(lres);
        corm_close(db);
        return 0;
    }
    printf("MySQL large TEXT/BLOB prepared query passed\n");
    corm_result_release(lres);

    /* Regression: executing the same cached prepared statement a second time
     * reuses stmt->bind pointers and triggers mysql_stmt_fetch_column > 4096B. */
    corm_result_t* lres2 = NULL;
    err = corm_raw_params(db,
                          "SELECT big_txt, big_bin FROM test_large WHERE id > ? "
                          "ORDER BY id DESC LIMIT 1",
                          &id_p,
                          1,
                          &lres2);
    if (err != CORM_OK || !lres2 || corm_result_row_count(lres2) != 1) {
        fprintf(stderr, "MySQL cached SELECT test_large failed: %s\n", corm_err_string(err));
        corm_result_release(lres2);
        corm_close(db);
        return 0;
    }
    const char*   got_txt2 = corm_result_string(lres2, 0, 0);
    corm_value_t* got_bin2 = corm_result_value(lres2, 0, 1);
    if (!got_txt2 || strlen(got_txt2) != txt_sz || !got_bin2 || got_bin2->v.blob.len != bin_sz) {
        fprintf(stderr, "MySQL cached large TEXT/BLOB verification mismatch\n");
        corm_result_release(lres2);
        corm_close(db);
        return 0;
    }
    corm_result_release(lres2);

    /* SEC-34: mismatched prepared parameter counts must return CORM_ERR_BOUNDS */
    corm_value_t   one_p = {.type = CORM_INT, .is_null = false, .v.i = 1};
    corm_result_t* bad_res = NULL;
    if (corm_raw_params(db, "SELECT ? + ? AS s", &one_p, 1, &bad_res) != CORM_ERR_BOUNDS) {
        fprintf(stderr, "Expected CORM_ERR_BOUNDS on param count mismatch\n");
        corm_result_release(bad_res);
        corm_close(db);
        return 0;
    }
    corm_result_release(bad_res);
    if (corm_exec_params(db, "INSERT INTO test_integ(name) VALUES (?)", NULL, 0) !=
        CORM_ERR_BOUNDS) {
        fprintf(stderr, "Expected CORM_ERR_BOUNDS on missing exec param\n");
        corm_close(db);
        return 0;
    }

    /* PROD-07: result-returning statement via corm_exec must drain and not wedge next query */
    if (corm_exec(db, "SELECT 1") != CORM_OK) {
        fprintf(stderr, "MySQL exec SELECT 1 failed: %s\n", corm_get_error(db)->message);
        corm_close(db);
        return 0;
    }
    corm_result_t* after_res = NULL;
    if (corm_raw(db, "SELECT 2 AS n", &after_res) != CORM_OK || !after_res ||
        corm_result_row_count(after_res) != 1 || corm_result_int(after_res, 0, 0) != 2) {
        fprintf(stderr, "MySQL post-exec query failed (possible Commands out of sync)\n");
        corm_result_release(after_res);
        corm_close(db);
        return 0;
    }
    corm_result_release(after_res);

    /* Verify built-in MySQL vtable create_index / drop_index hooks */
    const corm_backend_t* my_be = corm_get_backend(CORM_BACKEND_MYSQL);
    if (!my_be || !my_be->create_index || !my_be->drop_index || !my_be->describe_indexes) {
        fprintf(stderr, "MySQL backend missing create_index/drop_index vtable hooks\n");
        corm_close(db);
        return 0;
    }
    if (corm_create_index(db, "test_integ", "name", "idx_mysql_integ_name", 0) != CORM_OK ||
        corm_create_index(db, "test_integ", "name", "idx_mysql_integ_name", 0) != CORM_OK) {
        fprintf(stderr, "MySQL create_index failed: %s\n", corm_get_error(db)->message);
        corm_close(db);
        return 0;
    }
    (void)corm_drop_index(db, "idx_mysql_integ_comp");
    if (corm_exec(db, "CREATE INDEX idx_mysql_integ_comp ON test_integ (name, id)") != CORM_OK) {
        fprintf(stderr, "MySQL composite CREATE INDEX failed: %s\n", corm_get_error(db)->message);
        corm_close(db);
        return 0;
    }
    corm_index_info_t* my_idxs = NULL;
    int                my_idx_cnt = 0;
    if (my_be->describe_indexes(db, "test_integ", &my_idxs, &my_idx_cnt) != CORM_OK) {
        corm_close(db);
        return 0;
    }
    int found_my_idx = 0;
    int found_my_comp = 0;
    for (int i = 0; i < my_idx_cnt; i++) {
        if (my_idxs[i].name && strcmp(my_idxs[i].name, "idx_mysql_integ_name") == 0 &&
            my_idxs[i].column && strcmp(my_idxs[i].column, "name") == 0 &&
            my_idxs[i].column_count == 1 && my_idxs[i].columns &&
            strcmp(my_idxs[i].columns[0], "name") == 0 && my_idxs[i].unique == 0) {
            found_my_idx = 1;
        }
        if (my_idxs[i].name && strcmp(my_idxs[i].name, "idx_mysql_integ_comp") == 0 &&
            my_idxs[i].column && strcmp(my_idxs[i].column, "name") == 0 &&
            my_idxs[i].column_count == 2 && my_idxs[i].columns &&
            strcmp(my_idxs[i].columns[0], "name") == 0 &&
            strcmp(my_idxs[i].columns[1], "id") == 0 && my_idxs[i].unique == 0) {
            found_my_comp = 1;
        }
    }
    corm_index_info_free(my_idxs, my_idx_cnt);
    if (!found_my_idx || !found_my_comp) {
        fprintf(stderr,
                "MySQL describe_indexes incomplete: name=%d comp=%d\n",
                found_my_idx,
                found_my_comp);
        (void)corm_drop_index(db, "idx_mysql_integ_comp");
        corm_close(db);
        return 0;
    }
    if (corm_drop_index(db, "idx_mysql_integ_comp") != CORM_OK ||
        corm_drop_index(db, "idx_mysql_integ_name") != CORM_OK ||
        corm_drop_index(db, "idx_mysql_integ_name") != CORM_ERR_NOTFOUND) {
        fprintf(stderr, "MySQL drop_index check failed\n");
        corm_close(db);
        return 0;
    }

    ok = 1;
    corm_close(db);
    return ok;
}

typedef struct {
    atomic_int*           info_logs;
    atomic_int*           err_logs;
    atomic_uint_fast64_t* total_us;
} mysql_obs_ctx_t;

static void
mysql_obs_logger(corm_log_level_t level, const char* sql, uint64_t elapsed_us, void* user_data)
{
    (void)sql;
    mysql_obs_ctx_t* ctx = (mysql_obs_ctx_t*)user_data;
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
    corm_pool_t*     pool;
    int              worker_id;
    int              iters;
    mysql_obs_ctx_t* obs;
    atomic_int*      failures;
} mysql_worker_arg_t;

static void*
mysql_pool_worker(void* arg)
{
    mysql_worker_arg_t* w = (mysql_worker_arg_t*)arg;
    for (int i = 0; i < w->iters; i++) {
        corm_t* db = NULL;
        if (corm_pool_acquire(w->pool, &db) != CORM_OK || !db) {
            atomic_fetch_add(w->failures, 1);
            continue;
        }
        corm_set_logger(db, mysql_obs_logger, w->obs);

        corm_value_t ins[2] = {
            {.type = CORM_INT, .v.i = w->worker_id},
            {.type = CORM_INT, .v.i = i           },
        };
        if (corm_exec_params(
                db, "INSERT INTO test_mysql_stress(worker, seq) VALUES (?, ?)", ins, 2) !=
            CORM_OK) {
            atomic_fetch_add(w->failures, 1);
        }

        corm_result_t* res = NULL;
        if (corm_raw_params(db,
                            "SELECT id FROM test_mysql_stress WHERE worker = ? AND seq = ?",
                            ins,
                            2,
                            &res) != CORM_OK ||
            !res || corm_result_row_count(res) != 1) {
            atomic_fetch_add(w->failures, 1);
        }
        corm_result_release(res);

        if (i == 0) {
            corm_result_t* bad = NULL;
            if (corm_raw(db, "SELECT * FROM nonexistent_mysql_tbl_ci", &bad) == CORM_OK) {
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
test_mysql_query_path_last_insert_id(void)
{
    corm_t* db = NULL;
    char    dsn_buf[256];
    build_mysql_dsn(dsn_buf, sizeof(dsn_buf));

    corm_err_t err = corm_open(dsn_buf, &db);
    if (err != CORM_OK || !db) {
        fprintf(stderr, "MySQL open failed: %s\n", corm_err_string(err));
        return 0;
    }

    if (corm_exec(db,
                  "CREATE TABLE IF NOT EXISTS test_qpath(id INT AUTO_INCREMENT PRIMARY KEY, "
                  "name VARCHAR(64))") != CORM_OK) {
        fprintf(stderr, "MySQL CREATE test_qpath failed\n");
        corm_close(db);
        return 0;
    }
    if (corm_exec(db, "DELETE FROM test_qpath") != CORM_OK) {
        fprintf(stderr, "MySQL DELETE test_qpath failed\n");
        corm_close(db);
        return 0;
    }

    int64_t before_id = 0;
    int     before_affected = -1;
    if (db->backend_real->exec2(db,
                                "INSERT INTO test_qpath(name) VALUES ('pre')",
                                NULL,
                                0,
                                &before_id,
                                &before_affected) != CORM_OK ||
        before_id <= 0 || before_affected != 1) {
        fprintf(stderr, "MySQL exec2 INSERT baseline failed\n");
        corm_close(db);
        return 0;
    }

    /* The defect (review Major M1): the non-parameterized query path
     * (corm_raw of an INSERT) never refreshed last_insert_id/rows_affected,
     * so these accessors keep returning the previous exec's stale values. */
    corm_result_t* res = NULL;
    err = corm_raw(db, "INSERT INTO test_qpath(name) VALUES ('qpath')", &res);
    if (err != CORM_OK) {
        fprintf(stderr, "MySQL corm_raw INSERT failed: %s\n", corm_err_string(err));
        corm_result_release(res);
        corm_close(db);
        return 0;
    }
    corm_result_release(res);

    if (db->backend->last_insert_id(db) <= before_id) {
        fprintf(stderr,
                "MySQL query path last_insert_id stale after corm_raw INSERT: got %lld, want "
                "> %lld\n",
                (long long)db->backend->last_insert_id(db),
                (long long)before_id);
        corm_close(db);
        return 0;
    }
    if (db->backend->rows_affected(db) != 1) {
        fprintf(stderr,
                "MySQL query path rows_affected stale after corm_raw INSERT: got %d, want 1\n",
                db->backend->rows_affected(db));
        corm_close(db);
        return 0;
    }

    /* Parameterized path (corm_raw_params INSERT → mysql_stmt_query): the
     * field_count == 0 early-return branch has the same gap. */
    corm_value_t   pm = {.type = CORM_STRING, .is_null = false, .v.s = "qpath_param"};
    corm_result_t* res2 = NULL;
    err = corm_raw_params(db, "INSERT INTO test_qpath(name) VALUES (?)", &pm, 1, &res2);
    if (err != CORM_OK) {
        fprintf(stderr, "MySQL corm_raw_params INSERT failed: %s\n", corm_err_string(err));
        corm_result_release(res2);
        corm_close(db);
        return 0;
    }
    corm_result_release(res2);

    if (db->backend->last_insert_id(db) <= before_id + 1) {
        fprintf(stderr,
                "MySQL query path last_insert_id stale after corm_raw_params INSERT: got %lld, "
                "want > %lld\n",
                (long long)db->backend->last_insert_id(db),
                (long long)(before_id + 1));
        corm_close(db);
        return 0;
    }
    if (db->backend->rows_affected(db) != 1) {
        fprintf(stderr,
                "MySQL query path rows_affected stale after corm_raw_params INSERT: got %d, "
                "want 1\n",
                db->backend->rows_affected(db));
        corm_close(db);
        return 0;
    }

    printf("MySQL query path last_insert_id/rows_affected refreshed correctly\n");

    if (corm_exec(db, "DROP TABLE test_qpath") != CORM_OK) {
        fprintf(stderr, "MySQL DROP test_qpath failed\n");
        corm_close(db);
        return 0;
    }
    corm_close(db);
    return 1;
}

static int
test_mysql_pool_concurrency_and_observability(void)
{
    char dsn[256];
    build_mysql_dsn(dsn, sizeof(dsn));

    corm_config_t cfg = CORM_DEFAULT_CONFIG;
    cfg.max_open_conns = 4;
    cfg.max_idle_conns = 4;
    cfg.timeout_ms = 5000;

    corm_pool_t* pool = NULL;
    if (corm_pool_create(dsn, &cfg, &pool) != CORM_OK || !pool) {
        fprintf(stderr, "MySQL pool create failed\n");
        return 0;
    }

    corm_t* setup = NULL;
    if (corm_pool_acquire(pool, &setup) != CORM_OK || !setup) {
        corm_pool_destroy(pool);
        return 0;
    }
    if (corm_exec(setup, "DROP TABLE IF EXISTS test_mysql_stress") != CORM_OK ||
        corm_exec(setup,
                  "CREATE TABLE test_mysql_stress("
                  "id INT AUTO_INCREMENT PRIMARY KEY, worker INT NOT NULL, seq INT NOT NULL)") !=
            CORM_OK) {
        fprintf(stderr, "MySQL stress table setup failed: %s\n", corm_get_error(setup)->message);
        corm_pool_release(pool, setup);
        corm_pool_destroy(pool);
        return 0;
    }
    corm_pool_release(pool, setup);

    atomic_int           info_logs = 0;
    atomic_int           err_logs = 0;
    atomic_uint_fast64_t total_us = 0;
    atomic_int           failures = 0;
    mysql_obs_ctx_t obs = {.info_logs = &info_logs, .err_logs = &err_logs, .total_us = &total_us};

    enum { N_THREADS = 8, N_ITERS = 25 };
    pthread_t          threads[N_THREADS];
    mysql_worker_arg_t args[N_THREADS];
    for (int t = 0; t < N_THREADS; t++) {
        args[t] = (mysql_worker_arg_t){
            .pool = pool, .worker_id = t, .iters = N_ITERS, .obs = &obs, .failures = &failures};
        if (pthread_create(&threads[t], NULL, mysql_pool_worker, &args[t]) != 0) {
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
                "MySQL pool stress failed: failures=%d active=%d waiters=%d total=%d idle=%d\n",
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
        fprintf(stderr, "MySQL logger counts too low: info=%d err=%d\n", got_info, got_err);
        corm_pool_destroy(pool);
        return 0;
    }

    corm_t*        chk = NULL;
    corm_result_t* cnt_res = NULL;
    int            ok = 0;
    if (corm_pool_acquire(pool, &chk) == CORM_OK &&
        corm_raw(chk, "SELECT COUNT(*) FROM test_mysql_stress", &cnt_res) == CORM_OK && cnt_res &&
        corm_result_row_count(cnt_res) == 1 &&
        corm_result_int(cnt_res, 0, 0) == N_THREADS * N_ITERS) {
        ok = 1;
        printf("MySQL pool concurrency & observability passed (%d rows, info=%d, err=%d)\n",
               N_THREADS * N_ITERS,
               got_info,
               got_err);
    } else {
        fprintf(stderr, "MySQL stress row count verification failed\n");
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
mysql_kill_conn_id(const char* dsn, int64_t conn_id)
{
    corm_t* admin = NULL;
    if (corm_open(dsn, &admin) != CORM_OK || !admin) {
        return 0;
    }
    char sql[64];
    snprintf(sql, sizeof(sql), "KILL CONNECTION %lld", (long long)conn_id);
    corm_err_t kerr = corm_exec(admin, sql);
    corm_close(admin);
    return kerr == CORM_OK;
}

static int
test_mysql_fault_recovery(void)
{
    char dsn[256];
    build_mysql_dsn(dsn, sizeof(dsn));

    corm_config_t cfg = CORM_DEFAULT_CONFIG;
    cfg.max_open_conns = 2;
    cfg.max_idle_conns = 2;
    cfg.timeout_ms = 5000;

    corm_pool_t* pool = NULL;
    if (corm_pool_create(dsn, &cfg, &pool) != CORM_OK || !pool) {
        return 0;
    }

    /* Phase 1: Kill idle pooled connection; pool ping must evict & reconnect */
    corm_t*        db1 = NULL;
    corm_result_t* r1 = NULL;
    if (corm_pool_acquire(pool, &db1) != CORM_OK ||
        corm_raw(db1, "SELECT CONNECTION_ID()", &r1) != CORM_OK || !r1 ||
        corm_result_row_count(r1) != 1) {
        corm_result_release(r1);
        if (db1) {
            corm_pool_release(pool, db1);
        }
        corm_pool_destroy(pool);
        return 0;
    }
    int64_t id1 = corm_result_int(r1, 0, 0);
    corm_result_release(r1);
    corm_pool_release(pool, db1);

    if (!mysql_kill_conn_id(dsn, id1)) {
        corm_pool_destroy(pool);
        return 0;
    }
    mysql_sleep_ms(50);

    corm_t*        db2 = NULL;
    corm_result_t* r2 = NULL;
    if (corm_pool_acquire(pool, &db2) != CORM_OK ||
        corm_raw(db2, "SELECT CONNECTION_ID()", &r2) != CORM_OK || !r2 ||
        corm_result_row_count(r2) != 1) {
        fprintf(stderr, "MySQL idle recovery acquire/query failed\n");
        corm_result_release(r2);
        if (db2) {
            corm_pool_release(pool, db2);
        }
        corm_pool_destroy(pool);
        return 0;
    }
    int64_t id2 = corm_result_int(r2, 0, 0);
    corm_result_release(r2);
    if (id2 == id1) {
        fprintf(stderr, "MySQL idle kill did not allocate a fresh connection\n");
        corm_pool_release(pool, db2);
        corm_pool_destroy(pool);
        return 0;
    }

    /* Phase 2: Kill active connection mid-lease, release, then acquire healthy replacement */
    if (!mysql_kill_conn_id(dsn, id2)) {
        corm_pool_release(pool, db2);
        corm_pool_destroy(pool);
        return 0;
    }
    mysql_sleep_ms(50);

    corm_result_t* rdead = NULL;
    if (corm_raw(db2, "SELECT 1", &rdead) == CORM_OK) {
        fprintf(stderr, "Expected error on killed active MySQL connection\n");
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
        corm_raw(db3, "SELECT CONNECTION_ID()", &r3) != CORM_OK || !r3 ||
        corm_result_row_count(r3) != 1) {
        fprintf(stderr, "MySQL active recovery acquire/query failed\n");
        corm_result_release(r3);
        if (db3) {
            corm_pool_release(pool, db3);
        }
        corm_pool_destroy(pool);
        return 0;
    }
    int64_t id3 = corm_result_int(r3, 0, 0);
    corm_result_release(r3);
    corm_pool_release(pool, db3);
    corm_pool_destroy(pool);

    if (id3 == id2) {
        fprintf(stderr, "MySQL active kill did not allocate a fresh connection\n");
        return 0;
    }
    printf("MySQL disconnect fault recovery passed (id %lld -> %lld -> %lld)\n",
           (long long)id1,
           (long long)id2,
           (long long)id3);
    return 1;
}

static int
test_mysql_tls(void)
{
    const char* tls_dsn = getenv("MYSQL_TLS_DSN");
    const char* bad_ca_dsn = getenv("MYSQL_TLS_BAD_CA_DSN");
    const char* plain_dsn = getenv("MYSQL_TLS_PLAINTEXT_DSN");
    if (!tls_dsn || !tls_dsn[0]) {
        printf("MySQL TLS test skipped (MYSQL_TLS_DSN not set)\n");
        return 1;
    }

    corm_t* db = NULL;
    if (corm_open(tls_dsn, &db) != CORM_OK || !db) {
        fprintf(stderr, "MySQL TLS connect failed: %s\n", corm_err_string(CORM_ERR_CONN));
        return 0;
    }
    corm_result_t* sres = NULL;
    if (corm_raw(db, "SHOW STATUS LIKE 'Ssl_cipher'", &sres) != CORM_OK || !sres ||
        corm_result_row_count(sres) != 1) {
        fprintf(stderr, "MySQL SHOW STATUS Ssl_cipher failed\n");
        corm_result_release(sres);
        corm_close(db);
        return 0;
    }
    const char* cipher = corm_result_string(sres, 0, 1);
    if (!cipher || cipher[0] == '\0') {
        fprintf(stderr, "MySQL TLS connection reported empty Ssl_cipher\n");
        corm_result_release(sres);
        corm_close(db);
        return 0;
    }
    printf("MySQL TLS connection verified (Ssl_cipher=%s)\n", cipher);
    corm_result_release(sres);

    corm_result_t* qres = NULL;
    if (corm_raw(db, "SELECT 1", &qres) != CORM_OK || !qres || corm_result_row_count(qres) != 1) {
        corm_result_release(qres);
        corm_close(db);
        return 0;
    }
    corm_result_release(qres);
    corm_close(db);

    if (bad_ca_dsn && bad_ca_dsn[0]) {
        corm_t* bad_db = NULL;
        if (corm_open(bad_ca_dsn, &bad_db) == CORM_OK) {
            fprintf(stderr, "Expected MySQL TLS with wrong CA to fail closed\n");
            corm_close(bad_db);
            return 0;
        }
    }
    if (plain_dsn && plain_dsn[0]) {
        corm_t* plain_db = NULL;
        if (corm_open(plain_dsn, &plain_db) == CORM_OK) {
            fprintf(stderr, "Expected MySQL plaintext DSN against TLS-required server to fail\n");
            corm_close(plain_db);
            return 0;
        }
    }
    printf("MySQL TLS negative/fail-closed checks passed\n");
    return 1;
}

/* ── KILL QUERY interrupt via a pool-borrowed control connection ── */

typedef struct {
    corm_t*     db;
    const char* sql;
    corm_err_t  rc;
    int64_t     elapsed_ms;
} kill_query_job_t;

/* Mutex-guarded log capture: the interrupt hook and in-flight query
 * execution can both fire the logger from different threads. */
#define LOGCAP_MAX 64

typedef struct {
    pthread_mutex_t mu;
    int             count;
    int             levels[LOGCAP_MAX];
    char            msgs[LOGCAP_MAX][128];
} log_capture_t;

static log_capture_t
log_capture_init(void)
{
    log_capture_t cap = {0};
    cap.mu = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
    return cap;
}

static void
log_capture(corm_log_level_t level, const char* sql, uint64_t elapsed_us, void* user_data)
{
    (void)elapsed_us;
    log_capture_t* cap = (log_capture_t*)user_data;
    pthread_mutex_lock(&cap->mu);
    if (cap->count < LOGCAP_MAX) {
        cap->levels[cap->count] = (int)level;
        snprintf(cap->msgs[cap->count], sizeof(cap->msgs[0]), "%s", sql);
        cap->count++;
    }
    pthread_mutex_unlock(&cap->mu);
}

static bool
log_cap_contains(const log_capture_t* cap, int level, const char* needle)
{
    for (int i = 0; i < cap->count; i++) {
        if (cap->levels[i] == level && strstr(cap->msgs[i], needle) != NULL) {
            return true;
        }
    }
    return false;
}

static void*
kill_query_worker(void* arg)
{
    kill_query_job_t* job = (kill_query_job_t*)arg;
    struct timespec   t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    corm_result_t* res = NULL;
    job->rc = corm_raw(job->db, job->sql, &res);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    job->elapsed_ms =
        (int64_t)(t1.tv_sec - t0.tv_sec) * 1000 + (int64_t)(t1.tv_nsec - t0.tv_nsec) / 1000000;
    corm_result_release(res);
    return NULL;
}

static int
test_mysql_kill_query(void)
{
    char dsn_buf[256];
    build_mysql_dsn(dsn_buf, sizeof(dsn_buf));

    const corm_backend_t* mysql_be = corm_get_backend(CORM_BACKEND_MYSQL);
    if (!mysql_be || !mysql_be->interrupt) {
        fprintf(stderr, "MySQL backend missing interrupt hook\n");
        return 0;
    }

    /* (a) Pool with a spare idle connection: interrupt borrows it as a
     *     control connection and KILLs the in-flight query. */
    corm_config_t cfg = CORM_DEFAULT_CONFIG;
    cfg.max_open_conns = 2;
    cfg.max_idle_conns = 2;
    /* Keep the I/O timeout far above SLEEP(5): timeout_ms also feeds
     * MYSQL_OPT_READ_TIMEOUT, and a 5 s cap would race the query itself. */
    cfg.timeout_ms = 30000;
    corm_pool_t* pool = NULL;
    if (corm_pool_create(dsn_buf, &cfg, &pool) != CORM_OK || !pool) {
        fprintf(stderr, "MySQL KILL QUERY pool create failed\n");
        return 0;
    }

    corm_t *conn_a = NULL, *conn_b = NULL;
    if (corm_pool_acquire(pool, &conn_a) != CORM_OK ||
        corm_pool_acquire(pool, &conn_b) != CORM_OK) {
        fprintf(stderr, "MySQL KILL QUERY pool acquire failed\n");
        corm_pool_destroy(pool);
        return 0;
    }
    /* conn_b back to idle: the pool now holds the control conn for KILL QUERY */
    if (corm_pool_release(pool, conn_b) != CORM_OK) {
        fprintf(stderr, "MySQL KILL QUERY pool release (warm idle) failed\n");
        corm_pool_destroy(pool);
        return 0;
    }

    if (!corm_backend_supports_interrupt(conn_a)) {
        fprintf(stderr, "MySQL must advertise interrupt capability\n");
        corm_pool_destroy(pool);
        return 0;
    }

    kill_query_job_t job = {.db = conn_a, .sql = "SELECT SLEEP(5)", .rc = CORM_OK, .elapsed_ms = 0};
    log_capture_t    cap_a = log_capture_init();
    corm_set_logger(conn_a, log_capture, &cap_a);
    pthread_t tid;
    if (pthread_create(&tid, NULL, kill_query_worker, &job) != 0) {
        fprintf(stderr, "MySQL KILL QUERY worker spawn failed\n");
        corm_pool_destroy(pool);
        return 0;
    }
    mysql_sleep_ms(300); /* let SLEEP(5) reach the server */
    mysql_be->interrupt(conn_a);
    pthread_join(tid, NULL);

    /* The query must terminate well before its full 5 s runtime. The
     * statement-level KILL surfaces as either an error (ER_QUERY_INTERRUPTED)
     * or a clean empty result depending on server version — both are fine. */
    if (job.elapsed_ms >= 4000) {
        fprintf(stderr,
                "MySQL KILL QUERY did not interrupt: rc=%s elapsed=%lld ms\n",
                corm_err_string(job.rc),
                (long long)job.elapsed_ms);
        corm_pool_destroy(pool);
        return 0;
    }
    /* KILL QUERY must terminate only the statement: the connection itself
     * stays usable for subsequent queries. */
    {
        corm_result_t* alive = NULL;
        if (corm_raw(conn_a, "SELECT 1", &alive) != CORM_OK || !alive ||
            corm_result_row_count(alive) != 1) {
            fprintf(stderr,
                    "MySQL KILL QUERY left conn_a unusable: %s\n",
                    corm_get_error(conn_a)->message);
            corm_result_release(alive);
            corm_pool_destroy(pool);
            return 0;
        }
        corm_result_release(alive);
    }
    /* The audit trail must record the issued KILL on the success path. */
    if (!log_cap_contains(&cap_a, (int)CORM_LOG_INFO, "mysql_interrupt: KILL QUERY")) {
        fprintf(stderr, "MySQL KILL QUERY success log missing (INFO)\n");
        corm_set_logger(conn_a, NULL, NULL);
        corm_pool_destroy(pool);
        return 0;
    }
    corm_set_logger(conn_a, NULL, NULL);
    printf("MySQL KILL QUERY interrupted in %lld ms\n", (long long)job.elapsed_ms);

    if (corm_pool_release(pool, conn_a) != CORM_OK || corm_pool_destroy(pool) != CORM_OK) {
        fprintf(stderr, "MySQL KILL QUERY pool teardown failed\n");
        return 0;
    }

    /* (b) Exhausted single-connection pool: interrupt must degrade to
     *     mark-only — no control conn, no crash, query runs its course. */
    corm_config_t cfg1 = CORM_DEFAULT_CONFIG;
    cfg1.max_open_conns = 1;
    cfg1.max_idle_conns = 1;
    /* Keep the I/O timeout far above SLEEP(5): timeout_ms also feeds
     * MYSQL_OPT_READ_TIMEOUT, and a 5 s cap would race the query itself. */
    cfg1.timeout_ms = 30000;
    corm_pool_t* pool1 = NULL;
    if (corm_pool_create(dsn_buf, &cfg1, &pool1) != CORM_OK || !pool1) {
        fprintf(stderr, "MySQL KILL QUERY single-conn pool create failed\n");
        return 0;
    }
    corm_t* solo = NULL;
    if (corm_pool_acquire(pool1, &solo) != CORM_OK) {
        fprintf(stderr, "MySQL KILL QUERY single-conn acquire failed\n");
        corm_pool_destroy(pool1);
        return 0;
    }
    kill_query_job_t job1 = {.db = solo, .sql = "SELECT SLEEP(5)", .rc = CORM_OK, .elapsed_ms = 0};
    log_capture_t    cap_b = log_capture_init();
    corm_set_logger(solo, log_capture, &cap_b);
    pthread_t tid1;
    if (pthread_create(&tid1, NULL, kill_query_worker, &job1) != 0) {
        fprintf(stderr, "MySQL KILL QUERY mark-only worker spawn failed\n");
        corm_pool_destroy(pool1);
        return 0;
    }
    mysql_sleep_ms(300);
    mysql_be->interrupt(solo); /* pool exhausted -> mark-only, must not crash */
    pthread_join(tid1, NULL);

    /* SLEEP(5) must run to completion (no KILL on the solo connection), but
     * CI hosts can be loaded — allow generous slack around the 5 s floor. */
    if (job1.rc != CORM_OK || job1.elapsed_ms < 4000 || job1.elapsed_ms > 12000) {
        fprintf(stderr,
                "MySQL KILL QUERY mark-only degradation wrong: rc=%s elapsed=%lld ms\n",
                corm_err_string(job1.rc),
                (long long)job1.elapsed_ms);
        corm_pool_destroy(pool1);
        return 0;
    }
    /* The degrade path must be visible to the logger (WARN, no KILL issued). */
    if (!log_cap_contains(&cap_b, (int)CORM_LOG_WARN, "pool exhausted")) {
        fprintf(stderr, "MySQL interrupt degrade log missing (WARN pool exhausted)\n");
        corm_set_logger(solo, NULL, NULL);
        corm_pool_destroy(pool1);
        return 0;
    }
    corm_set_logger(solo, NULL, NULL);
    printf("MySQL interrupt degraded to mark-only (query completed in %lld ms)\n",
           (long long)job1.elapsed_ms);

    if (corm_pool_release(pool1, solo) != CORM_OK || corm_pool_destroy(pool1) != CORM_OK) {
        fprintf(stderr, "MySQL KILL QUERY single-conn teardown failed\n");
        return 0;
    }
    return 1;
}

int
main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    int passed = 0;
    int total = 0;
    total++;
    passed += test_mysql_connect();

    total++;
    passed += test_mysql_simple_query();

    total++;
    passed += test_mysql_query_path_last_insert_id();

    total++;
    passed += test_mysql_pool_concurrency_and_observability();

    total++;
    passed += test_mysql_fault_recovery();

    total++;
    passed += test_mysql_tls();

    total++;
    passed += test_mysql_kill_query();

    printf("%d/%d integration tests passed\n", passed, total);
    return passed == total ? 0 : 1;
}
