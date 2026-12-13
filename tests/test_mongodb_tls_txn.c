/* test_mongodb_tls_txn.c — MongoDB TLS/SCRAM + replica set multi-document
 * transaction verification
 *
 * Purpose: Verify MongoDB TLS + SCRAM authentication (positive & bad-CA
 * rejection) and replica set multi-document transactions (rollback atomicity
 * and concurrent pooled transactions).
 *
 * Environment variables:
 *   MONGODB_TLS_URI            — full TLS+SCRAM DSN
 *   MONGODB_TLS_BAD_CA_URI     — TLS DSN pointing to a wrong CA (must fail)
 *   MONGODB_REPLICA_SET        — replica set name (e.g. rs0)
 *   MONGODB_URI                — plaintext fallback when TLS URI is unset
 *   CORM_REQUIRE_MONGO_TLS_TXN — set to "1" to fail instead of skipping
 *
 * Backend: MongoDB (libmongoc). Requires CORM_WITH_MONGODB=ON.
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
#include <time.h>

typedef struct {
    int64_t id;
    char    code[32];
    char    name[64];
    char    category[32];
    double  score;
    bool    active;
} mt_item_t;

static corm_field_t mt_item_fields[] = {
    CORM_FIELD(mt_item_t, id, CORM_INT64, CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC, NULL),
    CORM_FIELD(mt_item_t, code, CORM_STRING, CORM_FLAG_NOT_NULL | CORM_FLAG_UNIQUE, NULL),
    CORM_FIELD(mt_item_t, name, CORM_STRING, CORM_FLAG_NOT_NULL, NULL),
    CORM_FIELD(mt_item_t, category, CORM_STRING, CORM_FLAG_INDEX, NULL),
    CORM_FIELD(mt_item_t, score, CORM_DOUBLE, 0, NULL),
    CORM_FIELD(mt_item_t, active, CORM_BOOL, 0, NULL),
};

static corm_model_t mt_item_model = {
    .table_name = "corm_mtls_items",
    .struct_size = sizeof(mt_item_t),
    .fields = mt_item_fields,
    .field_count = 6,
    .primary_key = &mt_item_fields[0],
};

/* ── Helpers ──────────────────────────────────────────────────────────── */

static const char*
mt_env(const char* name, const char* def)
{
    const char* v = getenv(name);
    return (v && v[0]) ? v : def;
}

static bool
mt_required(void)
{
    const char* req = mt_env("CORM_REQUIRE_MONGO_TLS_TXN", NULL);
    return req && strcmp(req, "1") == 0;
}

static void
mt_build_dsn(char* buf, size_t buf_sz)
{
    const char* tls_uri = mt_env("MONGODB_TLS_URI", NULL);
    if (tls_uri && tls_uri[0]) {
        snprintf(buf, buf_sz, "%s", tls_uri);
        return;
    }
    const char* plain = mt_env("MONGODB_URI", "mongodb://127.0.0.1:27017/corm_test");
    snprintf(buf, buf_sz, "%s", plain);
}

static void
mt_cleanup_all(corm_t* db)
{
    corm_query_t* q = corm_query_new(db, &mt_item_model);
    if (q) {
        corm_query_unscoped(q);
        int deleted = 0;
        corm_delete(q, &deleted);
        corm_query_free(q);
    }
}

/* ── Test: TLS + SCRAM authenticated connection ───────────────────────── */

static int
test_mongodb_tls_scram_connect(void)
{
    const char* tls_uri = mt_env("MONGODB_TLS_URI", NULL);
    if (!tls_uri) {
        if (mt_required()) {
            fprintf(stderr, "mongodb tls/scram: FAIL (MONGODB_TLS_URI not set)\n");
            return 0;
        }
        printf("mongodb tls/scram: SKIP (MONGODB_TLS_URI not set)\n");
        return 1;
    }

    corm_config_t cfg = CORM_DEFAULT_CONFIG;
    cfg.timeout_ms = 10000;
    corm_t*    db = NULL;
    corm_err_t err = corm_open_with_config(tls_uri, &cfg, &db);
    if (err != CORM_OK || !db) {
        fprintf(stderr, "mongodb tls/scram: open failed: %s\n", corm_err_string(err));
        return 0;
    }

    if (corm_ping(db) != CORM_OK) {
        fprintf(stderr, "mongodb tls/scram: ping failed: %s\n", corm_get_error(db)->message);
        corm_close(db);
        return 0;
    }

    corm_model_t* models[1] = {&mt_item_model};
    if (corm_auto_migrate(db, models, 1) != CORM_OK) {
        fprintf(stderr, "mongodb tls/scram: automigrate failed: %s\n", corm_get_error(db)->message);
        corm_close(db);
        return 0;
    }
    mt_cleanup_all(db);

    mt_item_t one = {
        .code = "TLS-001", .name = "TLS Item", .category = "auth", .score = 1.5, .active = true};
    int64_t id = 0;
    if (corm_create_one(db, &mt_item_model, &one, &id) != CORM_OK || id <= 0) {
        fprintf(stderr, "mongodb tls/scram: create failed: %s\n", corm_get_error(db)->message);
        corm_close(db);
        return 0;
    }

    corm_query_t* q = corm_query_new(db, &mt_item_model);
    corm_query_where_expr(q, corm_expr_eq(corm_expr_column("code"), corm_expr_text("TLS-001")));
    corm_result_t* res = NULL;
    if (corm_find(q, &res) != CORM_OK || !res || corm_result_row_count(res) != 1 ||
        strcmp(corm_result_string(res, 0, 1), "TLS-001") != 0 ||
        strcmp(corm_result_string(res, 0, 2), "TLS Item") != 0) {
        fprintf(stderr, "mongodb tls/scram: read-back failed\n");
        corm_result_release(res);
        corm_query_free(q);
        mt_cleanup_all(db);
        corm_close(db);
        return 0;
    }
    corm_result_release(res);
    corm_query_free(q);

    mt_cleanup_all(db);
    corm_close(db);
    printf("mongodb tls/scram: PASS\n");
    return 1;
}

/* ── Test: TLS bad CA must be rejected ────────────────────────────────── */

static int
test_mongodb_tls_bad_ca_reject(void)
{
    const char* bad_ca_uri = mt_env("MONGODB_TLS_BAD_CA_URI", NULL);
    if (!bad_ca_uri) {
        if (mt_required()) {
            fprintf(stderr, "mongodb tls bad-ca: FAIL (MONGODB_TLS_BAD_CA_URI not set)\n");
            return 0;
        }
        printf("mongodb tls bad-ca: SKIP (MONGODB_TLS_BAD_CA_URI not set)\n");
        return 1;
    }

    corm_config_t cfg = CORM_DEFAULT_CONFIG;
    cfg.timeout_ms = 3000;
    corm_t*    db = NULL;
    corm_err_t err = corm_open_with_config(bad_ca_uri, &cfg, &db);
    if (err == CORM_OK && db) {
        err = corm_ping(db);
        corm_close(db);
    }
    if (err == CORM_OK) {
        fprintf(stderr, "mongodb tls bad-ca: FAIL (unexpectedly succeeded with wrong CA)\n");
        return 0;
    }
    printf("mongodb tls bad-ca: PASS (rejected with %s)\n", corm_err_string(err));
    return 1;
}

/* ── Test: Replica set multi-document transaction ─────────────────────── */

typedef struct {
    corm_pool_t*          pool;
    int                   worker_id;
    int                   iters;
    atomic_int*           failures;
    atomic_uint_fast64_t* committed;
} mt_txn_worker_arg_t;

static bool
mt_exec_pair_txn(corm_t* db, int worker_id, int iter)
{
    corm_tx_t* tx = NULL;
    if (corm_tx_begin(db, &tx) != CORM_OK) {
        return false;
    }

    mt_item_t rec1 = {.category = "txn", .score = (double)iter, .active = true};
    snprintf(rec1.code, sizeof(rec1.code), "TXN-W%d-%d", worker_id, iter);
    snprintf(rec1.name, sizeof(rec1.name), "TxnItem W%d %d", worker_id, iter);

    mt_item_t rec2 = {.category = "txn", .score = (double)(iter + 100), .active = true};
    snprintf(rec2.code, sizeof(rec2.code), "TXN2-W%d-%d", worker_id, iter);
    snprintf(rec2.name, sizeof(rec2.name), "TxnItem2 W%d %d", worker_id, iter);

    int64_t id = 0;
    if (corm_create_one(db, &mt_item_model, &rec1, &id) != CORM_OK || id <= 0 ||
        corm_create_one(db, &mt_item_model, &rec2, &id) != CORM_OK || id <= 0) {
        corm_tx_rollback(tx);
        corm_tx_free(tx);
        return false;
    }

    if (corm_tx_commit(tx) != CORM_OK) {
        corm_tx_rollback(tx);
        corm_tx_free(tx);
        return false;
    }
    corm_tx_free(tx);
    return true;
}

static void*
mt_txn_worker(void* arg)
{
    mt_txn_worker_arg_t* w = (mt_txn_worker_arg_t*)arg;
    for (int i = 0; i < w->iters; i++) {
        corm_t* db = NULL;
        if (corm_pool_acquire(w->pool, &db) != CORM_OK || !db) {
            atomic_fetch_add(w->failures, 1);
            continue;
        }

        bool ok = false;
        for (int attempt = 0; attempt < 3 && !ok; attempt++) {
            ok = mt_exec_pair_txn(db, w->worker_id, i);
            if (!ok) {
                struct timespec ts = {.tv_sec = 0, .tv_nsec = 10000000L * (attempt + 1)};
                nanosleep(&ts, NULL);
            }
        }
        if (ok) {
            atomic_fetch_add(w->committed, 1);
        } else {
            fprintf(stderr,
                    "mongodb replica-set txn: worker %d iter %d failed: %s\n",
                    w->worker_id,
                    i,
                    corm_get_error(db)->message);
            atomic_fetch_add(w->failures, 1);
        }

        if (corm_pool_release(w->pool, db) != CORM_OK) {
            atomic_fetch_add(w->failures, 1);
        }
    }
    return NULL;
}

static int
mt_count_category(corm_t* db, const char* category, int* out_count)
{
    corm_query_t* q = corm_query_new(db, &mt_item_model);
    corm_query_where_expr(q, corm_expr_eq(corm_expr_column("category"), corm_expr_text(category)));
    corm_result_t* res = NULL;
    corm_err_t     err = corm_find(q, &res);
    corm_query_free(q);
    if (err != CORM_OK || !res) {
        corm_result_release(res);
        return 0;
    }
    *out_count = corm_result_row_count(res);
    corm_result_release(res);
    return 1;
}

static int
test_mongodb_replica_set_txn(void)
{
    const char* replica_set = mt_env("MONGODB_REPLICA_SET", NULL);
    if (!replica_set) {
        if (mt_required()) {
            fprintf(stderr, "mongodb replica-set txn: FAIL (MONGODB_REPLICA_SET not set)\n");
            return 0;
        }
        printf("mongodb replica-set txn: SKIP (MONGODB_REPLICA_SET not set)\n");
        return 1;
    }

    char dsn[512];
    mt_build_dsn(dsn, sizeof(dsn));

    corm_config_t cfg = CORM_DEFAULT_CONFIG;
    cfg.max_open_conns = 8;
    cfg.max_idle_conns = 4;
    cfg.timeout_ms = 10000;

    corm_pool_t* pool = NULL;
    corm_err_t   oerr = corm_pool_create(dsn, &cfg, &pool);
    if (oerr != CORM_OK || !pool) {
        fprintf(stderr, "mongodb replica-set txn: pool create failed: %s\n", corm_err_string(oerr));
        return 0;
    }

    corm_t* db = NULL;
    assert(corm_pool_acquire(pool, &db) == CORM_OK && db != NULL);
    if (corm_ping(db) != CORM_OK) {
        fprintf(stderr, "mongodb replica-set txn: ping failed: %s\n", corm_get_error(db)->message);
        corm_pool_release(pool, db);
        corm_pool_destroy(pool);
        return 0;
    }

    corm_model_t* models[1] = {&mt_item_model};
    if (corm_auto_migrate(db, models, 1) != CORM_OK) {
        fprintf(stderr,
                "mongodb replica-set txn: automigrate failed: %s\n",
                corm_get_error(db)->message);
        corm_pool_release(pool, db);
        corm_pool_destroy(pool);
        return 0;
    }
    mt_cleanup_all(db);

    /* 1. Multi-document commit baseline. */
    corm_tx_t* tx = NULL;
    assert(corm_tx_begin(db, &tx) == CORM_OK);
    mt_item_t a = {
        .code = "BASE-A", .name = "Base A", .category = "base", .score = 10.0, .active = true};
    mt_item_t b = {
        .code = "BASE-B", .name = "Base B", .category = "base", .score = 20.0, .active = true};
    int64_t id = 0;
    assert(corm_create_one(db, &mt_item_model, &a, &id) == CORM_OK && id > 0);
    assert(corm_create_one(db, &mt_item_model, &b, &id) == CORM_OK && id > 0);
    assert(corm_tx_commit(tx) == CORM_OK);
    corm_tx_free(tx);

    /* 2. Multi-document rollback atomicity check. */
    assert(corm_tx_begin(db, &tx) == CORM_OK);
    mt_item_t ra = {
        .code = "RB-A", .name = "RB A", .category = "rollback", .score = 1.0, .active = true};
    mt_item_t rb = {
        .code = "RB-B", .name = "RB B", .category = "rollback", .score = 2.0, .active = true};
    assert(corm_create_one(db, &mt_item_model, &ra, &id) == CORM_OK && id > 0);
    assert(corm_create_one(db, &mt_item_model, &rb, &id) == CORM_OK && id > 0);
    assert(corm_tx_rollback(tx) == CORM_OK);
    corm_tx_free(tx);

    int rb_count = -1;
    assert(mt_count_category(db, "rollback", &rb_count) && rb_count == 0);
    corm_pool_release(pool, db);

    /* 3. Concurrent pooled multi-document transactions. */
    enum { N_THREADS = 4, N_ITERS = 5 };
    atomic_int           failures = 0;
    atomic_uint_fast64_t committed = 0;
    pthread_t            threads[N_THREADS];
    mt_txn_worker_arg_t  args[N_THREADS];
    for (int t = 0; t < N_THREADS; t++) {
        args[t] = (mt_txn_worker_arg_t){
            .pool = pool,
            .worker_id = t,
            .iters = N_ITERS,
            .failures = &failures,
            .committed = &committed,
        };
        assert(pthread_create(&threads[t], NULL, mt_txn_worker, &args[t]) == 0);
    }
    for (int t = 0; t < N_THREADS; t++) {
        pthread_join(threads[t], NULL);
    }

    assert(corm_pool_acquire(pool, &db) == CORM_OK && db != NULL);
    int base_count = -1;
    int txn_count = -1;
    int ok = mt_count_category(db, "base", &base_count) &&
             mt_count_category(db, "txn", &txn_count) && base_count == 2 &&
             atomic_load(&committed) == N_THREADS * N_ITERS &&
             txn_count == (int)atomic_load(&committed) * 2 && atomic_load(&failures) == 0;
    if (!ok) {
        fprintf(stderr,
                "mongodb replica-set txn: FAIL (failures=%d committed=%" PRIuFAST64
                " base=%d txn=%d)\n",
                atomic_load(&failures),
                atomic_load(&committed),
                base_count,
                txn_count);
    }

    mt_cleanup_all(db);
    corm_pool_release(pool, db);

    corm_pool_stats_t st = {0};
    corm_pool_get_stats(pool, &st);
    assert(st.active == 0 && st.waiters == 0);
    corm_pool_destroy(pool);

    if (!ok) {
        return 0;
    }
    printf("mongodb replica-set txn: PASS (committed=%" PRIuFAST64 ")\n", atomic_load(&committed));
    return 1;
}

int
main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    corm_init();

    int passed = 0;
    int total = 0;

    total++;
    passed += test_mongodb_tls_scram_connect();

    total++;
    passed += test_mongodb_tls_bad_ca_reject();

    total++;
    passed += test_mongodb_replica_set_txn();

    printf("mongodb tls/txn: %d/%d passed\n", passed, total);
    return (passed == total) ? 0 : 1;
}
