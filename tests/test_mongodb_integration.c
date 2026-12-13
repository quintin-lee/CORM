#include "corm/corm.h"
#include "internal/corm_internal.h"
#include <assert.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    int64_t id;
    char    code[32];
    char    name[64];
    char    category[32];
    double  score;
    bool    active;
    char    deleted_at[32];
} mongo_item_t;

static corm_field_t mongo_item_fields[] = {
    CORM_FIELD(mongo_item_t, id, CORM_INT64, CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC, NULL),
    CORM_FIELD(mongo_item_t, code, CORM_STRING, CORM_FLAG_NOT_NULL | CORM_FLAG_UNIQUE, NULL),
    CORM_FIELD(mongo_item_t, name, CORM_STRING, CORM_FLAG_NOT_NULL, NULL),
    CORM_FIELD(mongo_item_t, category, CORM_STRING, CORM_FLAG_INDEX, NULL),
    CORM_FIELD(mongo_item_t, score, CORM_DOUBLE, 0, NULL),
    CORM_FIELD(mongo_item_t, active, CORM_BOOL, 0, NULL),
    CORM_FIELD(mongo_item_t, deleted_at, CORM_STRING, CORM_FLAG_SOFT_DELETE, NULL),
};

static corm_model_t mongo_item_model = {
    .table_name = "corm_integ_items",
    .struct_size = sizeof(mongo_item_t),
    .fields = mongo_item_fields,
    .field_count = 7,
    .primary_key = &mongo_item_fields[0],
};

static void
run_mongo_core_suite(void)
{
    printf("=== CORM MongoDB Integration Tests ===\n");
    const char* uri = getenv("MONGODB_URI");
    if (!uri || !uri[0]) {
        uri = "mongodb://127.0.0.1:27017/corm_test";
    }

    corm_t*    db = NULL;
    corm_err_t err = corm_open(uri, &db);
    if (err != CORM_OK) {
        fprintf(stderr, "MongoDB open failed (%s): %s\n", uri, corm_err_string(err));
        exit(1);
    }
    assert(corm_ping(db) == CORM_OK);

    /* Clean previous runs idempotently */
    corm_query_t* cleanup_q = corm_query_new(db, &mongo_item_model);
    corm_query_unscoped(cleanup_q);
    assert(corm_delete(cleanup_q, NULL) == CORM_OK);
    corm_query_free(cleanup_q);

    corm_model_t* models[1] = {&mongo_item_model};
    assert(corm_auto_migrate(db, models, 1) == CORM_OK);

    /* Raw SQL should cleanly return CORM_ERR_UNSUPPORTED (exec2 must also be present) */
    const corm_backend_t* mbe = corm_get_backend(CORM_BACKEND_MONGODB);
    assert(mbe != NULL && mbe->exec2 != NULL);
    assert(mbe->exec2(db, "SELECT 1", NULL, 0, NULL, NULL) == CORM_ERR_UNSUPPORTED);
    assert(corm_exec(db, "SELECT 1") == CORM_ERR_UNSUPPORTED);
    assert(corm_raw(db, "SELECT 1", NULL) == CORM_ERR_UNSUPPORTED);

    /* Structured index management: create -> describe -> drop */
    assert(corm_create_index(db, "corm_integ_items", "score", "idx_integ_score", 0) == CORM_OK);
    corm_index_info_t* idxs = NULL;
    int                idx_cnt = 0;
    assert(mbe->describe_indexes != NULL);
    assert(mbe->describe_indexes(db, "corm_integ_items", &idxs, &idx_cnt) == CORM_OK);
    int found_custom = 0, found_model_idx = 0;
    for (int i = 0; i < idx_cnt; i++) {
        if (idxs[i].name && strcmp(idxs[i].name, "idx_integ_score") == 0) {
            assert(idxs[i].column && strcmp(idxs[i].column, "score") == 0);
            assert(idxs[i].column_count == 1 && idxs[i].columns != NULL);
            assert(idxs[i].columns[0] && strcmp(idxs[i].columns[0], "score") == 0);
            found_custom = 1;
        }
        if (idxs[i].name && strcmp(idxs[i].name, "uidx_corm_integ_items_code") == 0) {
            assert(idxs[i].column && strcmp(idxs[i].column, "code") == 0);
            assert(idxs[i].column_count == 1 && idxs[i].columns != NULL);
            assert(idxs[i].columns[0] && strcmp(idxs[i].columns[0], "code") == 0);
            found_model_idx = 1;
        }
    }
    assert(found_custom == 1 && found_model_idx == 1);
    corm_index_info_free(idxs, idx_cnt);

    assert(corm_drop_index(db, "idx_integ_score") == CORM_OK);
    assert(corm_drop_index(db, "idx_integ_score") == CORM_ERR_NOTFOUND);

    /* Advisory lock mutual exclusion & unlock */
    assert(mbe->advisory_lock != NULL && mbe->advisory_unlock != NULL);
    assert(mbe->advisory_lock(db, 0x434F524D) == CORM_OK);
    corm_config_t lock_cfg = CORM_DEFAULT_CONFIG;
    lock_cfg.timeout_ms = 200;
    corm_t* db2 = NULL;
    assert(corm_open_with_config(uri, &lock_cfg, &db2) == CORM_OK && db2 != NULL);
    assert(mbe->advisory_lock(db2, 0x434F524D) == CORM_ERR_LOCK);
    assert(mbe->advisory_unlock(db, 0x434F524D) == CORM_OK);
    assert(mbe->advisory_unlock(db, 0x434F524D) == CORM_ERR_LOCK);
    assert(mbe->advisory_lock(db2, 0x434F524D) == CORM_OK);
    assert(mbe->advisory_unlock(db2, 0x434F524D) == CORM_OK);
    assert(corm_close(db2) == CORM_OK);

    /* Create single record with autoinc sequence */
    mongo_item_t one = {
        .code = "C-001",
        .name = "Alpha Widget",
        .category = "tools",
        .score = 10.5,
        .active = true,
    };
    int64_t id1 = 0;
    assert(corm_create_one(db, &mongo_item_model, &one, &id1) == CORM_OK);
    assert(id1 > 0 && one.id == id1);

    /* Batch create */
    mongo_item_t batch[3] = {
        {.code = "C-002", .name = "Beta Sensor", .category = "iot", .score = 20.0, .active = true},
        {.code = "C-003",
         .name = "Gamma Sensor",
         .category = "iot",
         .score = 30.0,
         .active = false                                                                         },
        {.code = "C-004",
         .name = "Delta Wrench",
         .category = "tools",
         .score = 40.0,
         .active = true                                                                          },
    };
    int inserted = 0;
    assert(corm_create_batch(db, &mongo_item_model, batch, 3, 10, &inserted) == CORM_OK);
    assert(inserted == 3);

    /* Expression query: category IN ("iot", "tools") AND score > 15 AND name LIKE "%Sensor" */
    corm_value_t cats[2] = {
        {.type = CORM_TEXT, .v.s = "iot"  },
        {.type = CORM_TEXT, .v.s = "tools"},
    };
    corm_expr_t* expr = corm_expr_and(
        corm_expr_and(corm_expr_in(corm_expr_column("category"), cats, 2),
                      corm_expr_gt(corm_expr_column("score"), corm_expr_double(15.0))),
        corm_expr_like(corm_expr_column("name"), corm_expr_text("%Sensor")));

    corm_query_t* q = corm_query_new(db, &mongo_item_model);
    corm_query_where_expr(q, expr);
    corm_query_order(q, "score DESC");
    corm_query_select(q, "code, name, score");

    corm_result_t* res = NULL;
    assert(corm_find(q, &res) == CORM_OK);
    assert(res != NULL && corm_result_row_count(res) == 2);
    assert(strcmp(corm_result_string(res, 0, 0), "C-003") == 0);
    assert(strcmp(corm_result_string(res, 1, 0), "C-002") == 0);
    corm_result_release(res);
    corm_query_free(q);

    /* Update via expression filter */
    q = corm_query_new(db, &mongo_item_model);
    corm_query_where_expr(q, corm_expr_eq(corm_expr_column("code"), corm_expr_text("C-002")));
    corm_query_set(q, "score", (corm_value_t){.type = CORM_DOUBLE, .v.f = 25.5});
    int affected = 0;
    err = corm_update(q, &affected);
    if (err != CORM_OK) {
        fprintf(stderr,
                "MongoDB update failed (%s): %s\n",
                corm_err_string(err),
                corm_get_error(db)->message);
    }
    assert(err == CORM_OK);
    assert(affected == 1);
    corm_query_free(q);

    /* Aggregates across all 4 rows */
    q = corm_query_new(db, &mongo_item_model);
    int64_t cnt = 0, minv = 0, maxv = 0;
    double  sumv = 0.0, avgv = 0.0;
    assert(corm_query_count(q, &cnt) == CORM_OK && cnt == 4);
    assert(corm_query_sum(q, "score", &sumv) == CORM_OK && fabs(sumv - 106.0) < 0.01);
    assert(corm_query_avg(q, "score", &avgv) == CORM_OK && fabs(avgv - 26.5) < 0.01);
    assert(corm_query_min(q, "score", &minv) == CORM_OK && minv == 10);
    assert(corm_query_max(q, "score", &maxv) == CORM_OK && maxv == 40);
    corm_query_free(q);

    /* Soft delete C-001 */
    q = corm_query_new(db, &mongo_item_model);
    corm_query_where_expr(q, corm_expr_eq(corm_expr_column("code"), corm_expr_text("C-001")));
    err = corm_delete(q, &affected);
    if (err != CORM_OK) {
        fprintf(stderr,
                "MongoDB soft delete failed (%s): %s\n",
                corm_err_string(err),
                corm_get_error(db)->message);
    }
    assert(err == CORM_OK && affected == 1);
    corm_query_free(q);

    q = corm_query_new(db, &mongo_item_model);
    assert(corm_query_count(q, &cnt) == CORM_OK && cnt == 3);
    corm_query_unscoped(q);
    assert(corm_query_count(q, &cnt) == CORM_OK && cnt == 4);
    corm_query_free(q);

    /* Hard delete cleanup */
    q = corm_query_new(db, &mongo_item_model);
    corm_query_unscoped(q);
    err = corm_delete(q, &affected);
    if (err != CORM_OK) {
        fprintf(stderr,
                "MongoDB hard delete failed (%s): %s\n",
                corm_err_string(err),
                corm_get_error(db)->message);
    }
    assert(err == CORM_OK && affected == 4);
    corm_query_free(q);

    assert(corm_close(db) == CORM_OK);
    printf("MongoDB core integration verification passed\n");
}

static void
mongo_obs_logger(corm_log_level_t level, const char* sql, uint64_t elapsed_us, void* user_data)
{
    (void)level;
    (void)sql;
    (void)elapsed_us;
    atomic_int* log_count = (atomic_int*)user_data;
    if (log_count) {
        atomic_fetch_add(log_count, 1);
    }
}

typedef struct {
    corm_pool_t* pool;
    int          worker_id;
    int          iters;
    atomic_int*  log_count;
    atomic_int*  failures;
} mongo_worker_arg_t;

static void*
mongo_pool_worker(void* arg)
{
    mongo_worker_arg_t* w = (mongo_worker_arg_t*)arg;
    for (int i = 0; i < w->iters; i++) {
        corm_t* db = NULL;
        if (corm_pool_acquire(w->pool, &db) != CORM_OK || !db) {
            atomic_fetch_add(w->failures, 1);
            continue;
        }
        corm_set_logger(db, mongo_obs_logger, w->log_count);

        mongo_item_t rec = {
            .category = "stress",
            .score = (double)(w->worker_id * 100 + i),
            .active = true,
        };
        snprintf(rec.code, sizeof(rec.code), "MC-%d-%d", w->worker_id, i);
        snprintf(rec.name, sizeof(rec.name), "Worker %d Seq %d", w->worker_id, i);

        int64_t new_id = 0;
        if (corm_create_one(db, &mongo_item_model, &rec, &new_id) != CORM_OK || new_id <= 0) {
            atomic_fetch_add(w->failures, 1);
        } else {
            corm_query_t* fq = corm_query_new(db, &mongo_item_model);
            corm_query_where_expr(fq,
                                  corm_expr_eq(corm_expr_column("code"), corm_expr_text(rec.code)));
            corm_result_t* fres = NULL;
            if (corm_find(fq, &fres) != CORM_OK || !fres || corm_result_row_count(fres) != 1) {
                atomic_fetch_add(w->failures, 1);
            }
            corm_result_release(fres);
            corm_query_free(fq);
        }

        corm_set_logger(db, NULL, NULL);
        if (corm_pool_release(w->pool, db) != CORM_OK) {
            atomic_fetch_add(w->failures, 1);
        }
    }
    return NULL;
}

static void
test_mongo_pool_concurrency(const char* uri)
{
    corm_config_t cfg = CORM_DEFAULT_CONFIG;
    cfg.max_open_conns = 4;
    cfg.max_idle_conns = 4;
    cfg.timeout_ms = 5000;

    corm_pool_t* pool = NULL;
    assert(corm_pool_create(uri, &cfg, &pool) == CORM_OK && pool != NULL);

    corm_t* setup = NULL;
    assert(corm_pool_acquire(pool, &setup) == CORM_OK);
    corm_query_t* cq = corm_query_new(setup, &mongo_item_model);
    corm_query_unscoped(cq);
    assert(corm_delete(cq, NULL) == CORM_OK);
    corm_query_free(cq);
    assert(corm_pool_release(pool, setup) == CORM_OK);

    atomic_int log_count = 0;
    atomic_int failures = 0;
    enum { N_THREADS = 6, N_ITERS = 20 };
    pthread_t          threads[N_THREADS];
    mongo_worker_arg_t args[N_THREADS];
    for (int t = 0; t < N_THREADS; t++) {
        args[t] = (mongo_worker_arg_t){.pool = pool,
                                       .worker_id = t,
                                       .iters = N_ITERS,
                                       .log_count = &log_count,
                                       .failures = &failures};
        assert(pthread_create(&threads[t], NULL, mongo_pool_worker, &args[t]) == 0);
    }
    for (int t = 0; t < N_THREADS; t++) {
        pthread_join(threads[t], NULL);
    }

    corm_pool_stats_t stats = {0};
    corm_pool_get_stats(pool, &stats);
    assert(atomic_load(&failures) == 0);
    assert(atomic_load(&log_count) >= N_THREADS * N_ITERS * 2);
    assert(stats.active == 0 && stats.waiters == 0 && stats.total <= 4 && stats.idle <= 4);

    corm_t* chk = NULL;
    assert(corm_pool_acquire(pool, &chk) == CORM_OK);
    corm_query_t* cntq = corm_query_new(chk, &mongo_item_model);
    int64_t       total_docs = 0;
    assert(corm_query_count(cntq, &total_docs) == CORM_OK);
    assert(total_docs == N_THREADS * N_ITERS);
    corm_query_free(cntq);

    corm_query_t* delq = corm_query_new(chk, &mongo_item_model);
    corm_query_unscoped(delq);
    int deleted = 0;
    assert(corm_delete(delq, &deleted) == CORM_OK && deleted == N_THREADS * N_ITERS);
    corm_query_free(delq);
    assert(corm_pool_release(pool, chk) == CORM_OK);
    assert(corm_pool_destroy(pool) == CORM_OK);
    printf("MongoDB pool concurrency & observability passed (%lld docs, logs=%d)\n",
           (long long)total_docs,
           atomic_load(&log_count));
}

int
main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    run_mongo_core_suite();
    const char* uri = getenv("MONGODB_URI");
    if (!uri || !uri[0]) {
        uri = "mongodb://127.0.0.1:27017/corm_test";
    }
    test_mongo_pool_concurrency(uri);
    printf("MongoDB integration verification passed (all checks OK)\n");
    return 0;
}
