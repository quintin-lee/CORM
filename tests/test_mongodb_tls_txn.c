/* test_mongodb_tls_txn.c — MongoDB TLS/SCRAM + replica set multi-document
 * transaction verification
 *
 * Purpose: CI currently covers single-node CRUD + multi-threaded connection
 * pool + observation callbacks, but does NOT cover:
 *   * MongoDB TLS + SCRAM authentication
 *   * Replica set multi-document transactions
 *
 * This test is gated behind environment variables and gracefully skips when
 * the target cluster is unavailable, so it can run in CI against a
 * purpose-built MongoDB replica set with TLS/SCRAM before a production
 * cutover.
 *
 * Backend: MongoDB (libmongoc). Requires CORM_WITH_MONGODB=ON.
 */

#define _POSIX_C_SOURCE 200809L
#include "corm_pub.h"
#include <assert.h>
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

static void
mt_sleep_ms(int64_t ms)
{
    struct timespec ts = {.tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
}

/* ── Helpers ──────────────────────────────────────────────────────────── */

static const char*
mt_env(const char* name, const char* def)
{
    const char* v = getenv(name);
    return (v && v[0]) ? v : def;
}

/* Build a MongoDB DSN with TLS + SCRAM credentials when env vars are set.
 * Supported vars:
 *   MONGODB_TLS_URI        — full TLS DSN (e.g. mongodb://user:pass@host:27017/db?tls=true&tlsCAFile=...)
 *   MONGODB_URI            — plaintext fallback
 *   MONGODB_AUTH_SOURCE    — auth database (default: admin)
 */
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

/* ── Test: TLS + SCRAM authenticated connection ───────────────────────── */

static int
test_mongodb_tls_scram_connect(void)
{
    char dsn[512];
    mt_build_dsn(dsn, sizeof(dsn));

    const char* tls_uri = mt_env("MONGODB_TLS_URI", NULL);
    if (!tls_uri || !tls_uri[0]) {
        printf("mongodb tls/scram: SKIP (MONGODB_TLS_URI not set)\n");
        return 1;
    }

    corm_t* db = NULL;
    corm_err_t err = corm_open(dsn, &db);
    if (err != CORM_OK || !db) {
        fprintf(stderr, "mongodb tls/scram: open failed: %s\n", corm_err_string(err));
        return 0;
    }

    if (corm_ping(db) != CORM_OK) {
        fprintf(stderr, "mongodb tls/scram: ping failed: %s\n", corm_get_error(db)->message);
        corm_close(db);
        return 0;
    }

    /* Run a trivial CRUD round-trip to confirm the authenticated session works. */
    corm_model_t* models[1] = {&mt_item_model};
    if (corm_auto_migrate(db, models, 1) != CORM_OK) {
        fprintf(stderr, "mongodb tls/scram: automigrate failed: %s\n",
                corm_get_error(db)->message);
        corm_close(db);
        return 0;
    }

    mt_item_t one = {.code = "TLS-001", .name = "TLS Item", .category = "auth",
                     .score = 1.5, .active = true};
    int64_t id = 0;
    if (corm_create_one(db, &mt_item_model, &one, &id) != CORM_OK || id <= 0) {
        fprintf(stderr, "mongodb tls/scram: create failed: %s\n",
                corm_get_error(db)->message);
        corm_close(db);
        return 0;
    }

    corm_query_t* q = corm_query_new(db, &mt_item_model);
    corm_query_where_expr(q, corm_expr_eq(corm_expr_column("code"),
                                          corm_expr_text("TLS-001")));
    corm_result_t* res = NULL;
    if (corm_find(q, &res) != CORM_OK || !res || res->row_count != 1 ||
        strcmp(corm_result_string(res, 0, 1), "TLS Item") != 0) {
        fprintf(stderr, "mongodb tls/scram: read-back failed\n");
        corm_result_release(res);
        corm_query_free(q);
        corm_close(db);
        return 0;
    }
    corm_result_release(res);
    corm_query_free(q);

    /* Cleanup the test doc. */
    q = corm_query_new(db, &mt_item_model);
    corm_query_unscoped(q);
    int deleted = 0;
    corm_delete(q, &deleted);
    corm_query_free(q);

    corm_close(db);
    printf("mongodb tls/scram: PASS\n");
    return 1;
}

/* ── Test: Replica set multi-document transaction ─────────────────────── */

typedef struct {
    corm_t*       db;
    atomic_int*   failures;
    atomic_uint_fast64_t* committed;
} mt_txn_worker_arg_t;

static void*
mt_txn_worker(void* arg)
{
    mt_txn_worker_arg_t* w = (mt_txn_worker_arg_t*)arg;
    for (int i = 0; i < 5; i++) {
        corm_tx_t* tx = NULL;
        if (corm_tx_begin(w->db, &tx) != CORM_OK) {
            atomic_fetch_add(w->failures, 1);
            continue;
        }

        mt_item_t rec = {.category = "txn", .score = (double)i, .active = true};
        snprintf(rec.code, sizeof(rec.code), "TXN-%ld-%d", (long)i, i);
        snprintf(rec.name, sizeof(rec.name), "TxnItem %d", i);

        int64_t id = 0;
        if (corm_create_one(w->db, &mt_item_model, &rec, &id) != CORM_OK || id <= 0) {
            atomic_fetch_add(w->failures, 1);
            corm_tx_rollback(tx);
            corm_tx_free(tx);
            continue;
        }

        /* Second write in the same transaction — exercises multi-document
         * transaction semantics on the replica set. */
        mt_item_t rec2 = {.category = "txn", .score = (double)(i + 100), .active = true};
        snprintf(rec2.code, sizeof(rec2.code), "TXN2-%ld-%d", (long)i, i);
        snprintf(rec2.name, sizeof(rec2.name), "TxnItem2 %d", i);
        if (corm_create_one(w->db, &mt_item_model, &rec2, &id) != CORM_OK || id <= 0) {
            atomic_fetch_add(w->failures, 1);
            corm_tx_rollback(tx);
            corm_tx_free(tx);
            continue;
        }

        if (corm_tx_commit(tx) != CORM_OK) {
            atomic_fetch_add(w->failures, 1);
        } else {
            atomic_fetch_add(w->committed, 1);
        }
        corm_tx_free(tx);
    }
    return NULL;
}

static int
test_mongodb_replica_set_txn(void)
{
    char dsn[512];
    mt_build_dsn(dsn, sizeof(dsn));

    const char* replica_set = mt_env("MONGODB_REPLICA_SET", NULL);
    if (!replica_set || !replica_set[0]) {
        printf("mongodb replica-set txn: SKIP (MONGODB_REPLICA_SET not set)\n");
        return 1;
    }

    corm_t* db = NULL;
    corm_err_t oerr = corm_open(dsn, &db);
    if (oerr != CORM_OK || !db) {
        fprintf(stderr, "mongodb replica-set txn: open failed: %s\n",
                corm_err_string(oerr));
        return 0;
    }

    if (corm_ping(db) != CORM_OK) {
        fprintf(stderr, "mongodb replica-set txn: ping failed: %s\n",
                corm_get_error(db)->message);
        corm_close(db);
        return 0;
    }

    corm_model_t* models[1] = {&mt_item_model};
    if (corm_auto_migrate(db, models, 1) != CORM_OK) {
        fprintf(stderr, "mongodb replica-set txn: automigrate failed: %s\n",
                corm_get_error(db)->message);
        corm_close(db);
        return 0;
    }

    /* Single-threaded multi-document transaction baseline. */
    corm_tx_t* tx = NULL;
    if (corm_tx_begin(db, &tx) != CORM_OK) {
        fprintf(stderr, "mongodb replica-set txn: tx_begin failed: %s\n",
                corm_get_error(db)->message);
        corm_close(db);
        return 0;
    }

    mt_item_t a = {.code = "BASE-A", .name = "Base A", .category = "base",
                   .score = 10.0, .active = true};
    mt_item_t b = {.code = "BASE-B", .name = "Base B", .category = "base",
                   .score = 20.0, .active = true};
    int64_t id = 0;
    if (corm_create_one(db, &mt_item_model, &a, &id) != CORM_OK || id <= 0 ||
        corm_create_one(db, &mt_item_model, &b, &id) != CORM_OK || id <= 0) {
        fprintf(stderr, "mongodb replica-set txn: baseline create failed: %s\n",
                corm_get_error(db)->message);
        corm_tx_rollback(tx);
        corm_tx_free(tx);
        corm_close(db);
        return 0;
    }
    if (corm_tx_commit(tx) != CORM_OK) {
        fprintf(stderr, "mongodb replica-set txn: baseline commit failed: %s\n",
                corm_get_error(db)->message);
        corm_tx_free(tx);
        corm_close(db);
        return 0;
    }
    corm_tx_free(tx);

    /* Concurrent multi-document transactions from multiple workers. */
    atomic_int failures = 0;
    atomic_uint_fast64_t committed = 0;
    enum { N_THREADS = 4 };
    pthread_t threads[N_THREADS];
    mt_txn_worker_arg_t args[N_THREADS];
    for (int t = 0; t < N_THREADS; t++) {
        args[t] = (mt_txn_worker_arg_t){.db = db, .failures = &failures,
                                        .committed = &committed};
        if (pthread_create(&threads[t], NULL, mt_txn_worker, &args[t]) != 0) {
            perror("pthread_create");
            corm_close(db);
            return 0;
        }
    }
    for (int t = 0; t < N_THREADS; t++) {
        pthread_join(threads[t], NULL);
    }

    /* Verify all committed documents are visible (atomicity). */
    corm_query_t* q = corm_query_new(db, &mt_item_model);
    corm_query_where_expr(q, corm_expr_eq(corm_expr_column("category"),
                                          corm_expr_text("txn")));
    corm_result_t* res = NULL;
    int ok = 0;
    if (corm_find(q, &res) == CORM_OK && res) {
        /* Expected: 2 baseline + 2 * N_THREADS * 5 = 2 + 40 = 42 docs. */
        int expected = 2 + (int)atomic_load(&committed) * 2;
        if (res->row_count == expected) {
            ok = 1;
        } else {
            fprintf(stderr, "mongodb replica-set txn: expected %d txn docs, got %d\n",
                    expected, res->row_count);
        }
        corm_result_release(res);
    }
    corm_query_free(q);

    /* Cleanup. */
    q = corm_query_new(db, &mt_item_model);
    corm_query_unscoped(q);
    int deleted = 0;
    corm_delete(q, &deleted);
    corm_query_free(q);

    corm_close(db);

    if (atomic_load(&failures) != 0 || !ok) {
        fprintf(stderr, "mongodb replica-set txn: FAIL (failures=%d)\n",
                atomic_load(&failures));
        return 0;
    }
    printf("mongodb replica-set txn: PASS (committed=%" PRIuFAST64 ")\n",
           atomic_load(&committed));
    return 1;
}

int
main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);

    int passed = 0;
    int total = 0;

    total++;
    passed += test_mongodb_tls_scram_connect();

    total++;
    passed += test_mongodb_replica_set_txn();

    printf("mongodb tls/txn: %d/%d passed\n", passed, total);
    return (passed == total) ? 0 : 1;
}
