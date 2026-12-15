#include "corm/corm.h"
#include "corm/cache.h"
#include "corm/future.h"
#include "corm/query.h"
#include "../src/internal/corm_internal.h"
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <stddef.h>

typedef struct {
    int  id;
    char name[256];
    int  age;
    char email[256];
} test_user_t;

static corm_field_t test_user_fields[] = {
    {.name = "id",
     .type = CORM_INT,
     .offset = offsetof(test_user_t, id),
     .size = sizeof(int),
     .flags = CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC},
    {.name = "name",
     .type = CORM_STRING,
     .offset = offsetof(test_user_t, name),
     .size = 256,
     .flags = CORM_FLAG_NOT_NULL},
    {.name = "age", .type = CORM_INT, .offset = offsetof(test_user_t, age), .size = sizeof(int)},
    {.name = "email",
     .type = CORM_TEXT,
     .offset = offsetof(test_user_t, email),
     .size = 256,
     .flags = CORM_FLAG_UNIQUE},
};

static corm_model_t test_user_model = {
    .table_name = "users",
    .struct_size = sizeof(test_user_t),
    .fields = test_user_fields,
    .field_count = 4,
    .primary_key = &test_user_fields[0],
};

static void
setup_test_db(corm_t** out_db)
{
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    corm_exec(db,
              "CREATE TABLE users (id INTEGER PRIMARY KEY AUTOINCREMENT, name TEXT NOT NULL, age "
              "INTEGER, email TEXT UNIQUE)");
    corm_exec(db, "INSERT INTO users (name, age, email) VALUES ('Alice', 30, 'alice@test.com')");
    corm_exec(db, "INSERT INTO users (name, age, email) VALUES ('Bob', 25, 'bob@test.com')");
    corm_exec(db, "INSERT INTO users (name, age, email) VALUES ('Carol', 35, 'carol@test.com')");
    *out_db = db;
}

static void
test_async_select(void)
{
    printf("test_async_select\n");
    corm_t* db = NULL;
    setup_test_db(&db);

    corm_query_t* q = corm_query_new(db, &test_user_model);
    corm_query_op(q, CORM_OP_SELECT);

    corm_future_t* f = NULL;
    assert(corm_query_async(q, &f) == CORM_OK);
    corm_future_wait(f);
    assert(corm_future_get_error(f) == CORM_OK);

    const corm_result_t* r = corm_future_get_result(f);
    assert(r != NULL);
    assert(r->row_count == 3);

    corm_result_release((corm_result_t*)r);
    corm_future_free(f);
    corm_query_free(q);
    corm_close(db);
    printf("  PASS\n");
}

static void
test_async_select_with_where(void)
{
    printf("test_async_select_with_where\n");
    corm_t* db = NULL;
    setup_test_db(&db);

    corm_expr_t*  expr = corm_expr_gt(corm_expr_column("age"), corm_expr_int(28));
    corm_query_t* q = corm_query_new(db, &test_user_model);
    corm_query_op(q, CORM_OP_SELECT);
    corm_query_where_expr(q, expr);

    corm_future_t* f = NULL;
    assert(corm_query_async(q, &f) == CORM_OK);
    corm_future_wait(f);
    assert(corm_future_get_error(f) == CORM_OK);

    const corm_result_t* r = corm_future_get_result(f);
    assert(r != NULL);
    assert(r->row_count == 2);

    corm_result_release((corm_result_t*)r);
    corm_future_free(f);
    corm_query_free(q);
    corm_close(db);
    printf("  PASS\n");
}

static void
test_async_concurrent(void)
{
    printf("test_async_concurrent\n");
    corm_t* db = NULL;
    setup_test_db(&db);

    corm_future_t* futures[5];
    corm_query_t*  queries[5];
    for (int i = 0; i < 5; i++) {
        queries[i] = corm_query_new(db, &test_user_model);
        corm_query_op(queries[i], CORM_OP_SELECT);
        assert(corm_query_async(queries[i], &futures[i]) == CORM_OK);
    }

    for (int i = 0; i < 5; i++) {
        corm_future_wait(futures[i]);
        assert(corm_future_get_error(futures[i]) == CORM_OK);
        const corm_result_t* r = corm_future_get_result(futures[i]);
        assert(r && r->row_count == 3);
        corm_result_release((corm_result_t*)r);
        corm_future_free(futures[i]);
        corm_query_free(queries[i]);
    }

    corm_close(db);
    printf("  PASS\n");
}

static void
test_async_poll(void)
{
    printf("test_async_poll\n");
    corm_t* db = NULL;
    setup_test_db(&db);

    corm_query_t* q = corm_query_new(db, &test_user_model);
    corm_query_op(q, CORM_OP_SELECT);
    corm_future_t* f = NULL;
    assert(corm_query_async(q, &f) == CORM_OK);

    int spins = 0;
    while (!corm_future_ready(f)) {
        usleep(100);
        spins++;
        assert(spins < 10000);
    }
    assert(corm_future_status(f) == CORM_FUTURE_DONE);

    const corm_result_t* r = corm_future_get_result(f);
    assert(r && r->row_count == 3);
    corm_result_release((corm_result_t*)r);
    corm_future_free(f);
    corm_query_free(q);
    corm_close(db);
    printf("  PASS\n");
}

static void
test_async_bound_params(void)
{
    printf("test_async_bound_params\n");
    corm_t* db = NULL;
    setup_test_db(&db);

    corm_query_t* q = corm_query_new(db, &test_user_model);
    corm_query_op(q, CORM_OP_SELECT);
    corm_query_where(q, "name = ?");
    corm_query_bind(q, (corm_value_t){.type = CORM_STRING, .v.s = "Bob"});

    corm_future_t* f = NULL;
    assert(corm_query_async(q, &f) == CORM_OK);
    /* Caller owns original query and can free it immediately after submit */
    corm_query_free(q);

    corm_future_wait(f);
    assert(corm_future_get_error(f) == CORM_OK);

    const corm_result_t* r = corm_future_get_result(f);
    assert(r != NULL);
    assert(r->row_count == 1);
    assert(strcmp(corm_result_string((corm_result_t*)r, 0, 1), "Bob") == 0);

    corm_result_release((corm_result_t*)r);
    corm_future_free(f);
    corm_close(db);
    printf("  PASS\n");
}

static void
test_async_expr_text_param(void)
{
    printf("test_async_expr_text_param\n");
    corm_t* db = NULL;
    setup_test_db(&db);

    corm_expr_t*  expr = corm_expr_eq(corm_expr_column("name"), corm_expr_text("Alice"));
    corm_query_t* q = corm_query_new(db, &test_user_model);
    corm_query_op(q, CORM_OP_SELECT);
    corm_query_where_expr(q, expr);

    corm_future_t* f = NULL;
    assert(corm_query_async(q, &f) == CORM_OK);
    corm_query_free(q);

    corm_future_wait(f);
    assert(corm_future_get_error(f) == CORM_OK);

    const corm_result_t* r = corm_future_get_result(f);
    assert(r != NULL);
    assert(r->row_count == 1);
    assert(strcmp(corm_result_string((corm_result_t*)r, 0, 1), "Alice") == 0);

    corm_result_release((corm_result_t*)r);
    corm_future_free(f);
    corm_close(db);
    printf("  PASS\n");
}

static void
test_async_null_safety(void)
{
    printf("test_async_null_safety\n");
    assert(corm_query_async(NULL, NULL) == CORM_ERR_NULL);
    corm_future_wait(NULL);
    assert(corm_future_ready(NULL) == 0);
    assert(corm_future_status(NULL) == CORM_FUTURE_PENDING);
    assert(corm_future_get_error(NULL) == CORM_ERR_NULL);
    assert(corm_future_get_result(NULL) == NULL);
    assert(corm_future_get_affected_rows(NULL) == 0);
    corm_future_free(NULL);
    printf("  PASS\n");
}

static void
test_async_sec23_hardening(void)
{
    printf("test_async_sec23_hardening\n");
    corm_t* db = NULL;
    setup_test_db(&db);

    /* 1. Inflight async cap returns CORM_ERR_BUSY */
    corm_query_t* q = corm_query_new(db, &test_user_model);
    corm_query_op(q, CORM_OP_SELECT);
    pthread_mutex_lock(&db->backend_lock);
    db->async_inflight = 64;
    pthread_mutex_unlock(&db->backend_lock);

    corm_future_t* f = NULL;
    assert(corm_query_async(q, &f) == CORM_ERR_BUSY);

    pthread_mutex_lock(&db->backend_lock);
    db->async_inflight = 0;
    pthread_mutex_unlock(&db->backend_lock);
    corm_query_free(q);

    /* 2. NULL backend query/exec pointers fail closed with CORM_ERR_UNSUPPORTED */
    corm_backend_t* orig_bt = db->backend;
    corm_backend_t  null_ops = *orig_bt;
    null_ops.query = NULL;
    null_ops.exec = NULL;
    null_ops.exec2 = NULL;
    db->backend = &null_ops;

    q = corm_query_new(db, &test_user_model);
    corm_query_op(q, CORM_OP_SELECT);
    assert(corm_query_async(q, &f) == CORM_OK);
    corm_future_wait(f);
    assert(corm_future_get_error(f) == CORM_ERR_UNSUPPORTED);
    corm_future_free(f);
    corm_query_free(q);

    q = corm_query_new(db, &test_user_model);
    corm_query_op(q, CORM_OP_UPDATE);
    corm_query_set(q, "age", (corm_value_t){.type = CORM_INT, .v.i = 99});
    corm_query_where(q, "name = ?");
    corm_query_bind(q, (corm_value_t){.type = CORM_STRING, .v.s = "Alice"});
    assert(corm_query_async(q, &f) == CORM_OK);
    corm_future_wait(f);
    assert(corm_future_get_error(f) == CORM_ERR_UNSUPPORTED);
    corm_future_free(f);
    corm_query_free(q);

    db->backend = orig_bt;

    /* 3. Async write invalidates cached SELECT queries for the table */
    corm_cache_t* cache = NULL;
    assert(corm_cache_memory_open(&cache) == CORM_OK);
    corm_cache_config_t ccfg = CORM_CACHE_DEFAULT_CONFIG;
    ccfg.key_prefix = "sec23";
    assert(corm_attach_cache(db, cache, &ccfg) == CORM_OK);

    q = corm_query_new(db, &test_user_model);
    corm_query_op(q, CORM_OP_SELECT);
    corm_query_where(q, "name = ?");
    corm_query_bind(q, (corm_value_t){.type = CORM_STRING, .v.s = "Alice"});
    corm_result_t* r1 = NULL;
    assert(corm_find(q, &r1) == CORM_OK);
    assert(r1->row_count == 1 && corm_result_int(r1, 0, 2) == 30);
    corm_result_release(r1);
    corm_query_free(q);

    q = corm_query_new(db, &test_user_model);
    corm_query_op(q, CORM_OP_UPDATE);
    corm_query_set(q, "age", (corm_value_t){.type = CORM_INT, .v.i = 31});
    corm_query_where(q, "name = ?");
    corm_query_bind(q, (corm_value_t){.type = CORM_STRING, .v.s = "Alice"});
    assert(corm_query_async(q, &f) == CORM_OK);
    corm_future_wait(f);
    assert(corm_future_get_error(f) == CORM_OK);
    corm_future_free(f);
    corm_query_free(q);

    q = corm_query_new(db, &test_user_model);
    corm_query_op(q, CORM_OP_SELECT);
    corm_query_where(q, "name = ?");
    corm_query_bind(q, (corm_value_t){.type = CORM_STRING, .v.s = "Alice"});
    corm_result_t* r2 = NULL;
    assert(corm_find(q, &r2) == CORM_OK);
    assert(r2->row_count == 1 && corm_result_int(r2, 0, 2) == 31);
    corm_result_release(r2);
    corm_query_free(q);

    corm_detach_cache(db);
    corm_cache_close(cache);
    corm_close(db);
    printf("  PASS\n");
}

static void
test_async_sec38_build_fail_params_sync(void)
{
    printf("test_async_sec38_build_fail_params_sync\n");
    corm_t* db = NULL;
    setup_test_db(&db);

    /* Build an expression with >8 string bindings (forcing q->params realloc
     * in corm_build_sql -> corm_expr_bind_params) followed by a NAN double
     * (forcing corm_expr_render to fail after q->params has been reallocated). */
    corm_expr_t* expr = corm_expr_eq(corm_expr_column("name"), corm_expr_text("v0"));
    for (int i = 1; i < 12; i++) {
        expr = corm_expr_or(expr, corm_expr_eq(corm_expr_column("name"), corm_expr_text("v_item")));
    }
    expr = corm_expr_and(expr, corm_expr_gt(corm_expr_column("age"), corm_expr_double(0.0 / 0.0)));

    corm_query_t* q = corm_query_new(db, &test_user_model);
    corm_query_op(q, CORM_OP_SELECT);
    /* Pre-bind a string so q->params != NULL with small cap before async clone */
    corm_query_bind(q, (corm_value_t){.type = CORM_STRING, .v.s = "seed"});
    corm_query_where_expr(q, expr);

    corm_future_t* f = NULL;
    assert(corm_query_async(q, &f) == CORM_OK);
    corm_query_free(q);

    corm_future_wait(f);
    assert(corm_future_get_error(f) == CORM_ERR_TYPE);
    corm_future_free(f);

    corm_close(db);
    printf("  PASS\n");
}

static corm_err_t
p25_async_mock_find(corm_t* db, const struct corm_query* q, struct corm_result** out)
{
    (void)db;
    assert(q->select_field_count == 1 && strcmp(q->select_fields[0], "name") == 0);
    assert(q->order_count == 1 && q->order_items[0].desc);
    assert(q->set_count == 1);
    corm_result_t* r = corm_result_new(1, 1);
    assert(r != NULL);
    r->column_names[0] = corm_strdup("name");
    r->column_types[0] = CORM_TEXT;
    r->rows[0][0] = (corm_value_t){.type = CORM_TEXT, .v.s = corm_strdup("structured_ok")};
    *out = r;
    return CORM_OK;
}

static void
test_async_prod25_clone_fields_and_structured(void)
{
    printf("test_async_prod25_clone_fields_and_structured\n");

    corm_backend_t mock_be = {
        CORM_BACKEND_HEADER,
        .name = "p25_async_doc",
        .type = CORM_BACKEND_MONGODB,
        .find_query = p25_async_mock_find,
    };
    corm_t db = {.backend = &mock_be};
    pthread_mutex_init(&db.backend_lock, NULL);

    corm_query_t* q = corm_query_new(&db, &test_user_model);
    corm_query_op(q, CORM_OP_SELECT);
    corm_query_select(q, "name");
    corm_query_order(q, "age DESC");
    corm_query_set(q, "age", (corm_value_t){.type = CORM_INT, .v.i = 99});

    corm_future_t* f = NULL;
    assert(corm_query_async(q, &f) == CORM_OK);
    corm_query_free(q);

    corm_future_wait(f);
    assert(corm_future_get_error(f) == CORM_OK);
    corm_result_t* res = corm_future_get_result(f);
    assert(res && corm_result_row_count(res) == 1 &&
           strcmp(corm_result_string(res, 0, 0), "structured_ok") == 0);
    corm_result_release(res);
    corm_future_free(f);

    /* Query with build_err propagates cleanly */
    q = corm_query_new(&db, &test_user_model);
    corm_query_where_null(q, "bad col");
    assert(q->build_err == CORM_ERR_TYPE);
    assert(corm_query_async(q, &f) == CORM_OK);
    corm_query_free(q);
    corm_future_wait(f);
    assert(corm_future_get_error(f) == CORM_ERR_TYPE);
    corm_future_free(f);

    pthread_mutex_destroy(&db.backend_lock);
    printf("  PASS\n");
}

static void
test_async_cte_with_params(void)
{
    printf("test_async_cte_with_params\n");
    corm_t* db = NULL;
    setup_test_db(&db);

    corm_query_t* sub1 = corm_query_new(db, &test_user_model);
    corm_query_where(sub1, "age >= ? AND name != ?");
    corm_query_bind(sub1, (corm_value_t){.type = CORM_INT, .v.i = 25});
    corm_query_bind(sub1, (corm_value_t){.type = CORM_STRING, .v.s = "Nobody"});

    corm_query_t* sub2 = corm_query_new(db, &test_user_model);
    corm_query_table(sub2, "cte1");
    corm_query_where(sub2, "age <= ?");
    corm_query_bind(sub2, (corm_value_t){.type = CORM_INT, .v.i = 30});

    corm_query_t* q = corm_query_new(db, &test_user_model);
    corm_query_op(q, CORM_OP_SELECT);
    corm_query_with(q, "cte1", sub1);
    corm_query_with(q, "cte2", sub2);
    corm_query_free(sub1);
    corm_query_free(sub2);
    corm_query_table(q, "cte2");
    corm_query_where_expr(q, corm_expr_eq(corm_expr_column("name"), corm_expr_text("Alice")));

    corm_future_t* f = NULL;
    assert(corm_query_async(q, &f) == CORM_OK);
    corm_query_free(q);

    corm_future_wait(f);
    assert(corm_future_get_error(f) == CORM_OK);

    const corm_result_t* r = corm_future_get_result(f);
    assert(r != NULL);
    assert(r->row_count == 1);
    assert(strcmp(corm_result_string((corm_result_t*)r, 0, 1), "Alice") == 0);

    corm_result_release((corm_result_t*)r);
    corm_future_free(f);
    corm_close(db);
    printf("  PASS\n");
}

static void
test_async_preload_unsupported(void)
{
    printf("test_async_preload_unsupported\n");
    corm_t* db = NULL;
    setup_test_db(&db);

    corm_query_t* q = corm_query_new(db, &test_user_model);
    corm_query_op(q, CORM_OP_SELECT);
    corm_query_preload(q, "orders");

    corm_future_t* f = NULL;
    assert(corm_query_async(q, &f) == CORM_ERR_UNSUPPORTED);
    assert(f == NULL);
    pthread_mutex_lock(&db->backend_lock);
    assert(db->async_inflight == 0);
    pthread_mutex_unlock(&db->backend_lock);
    corm_query_free(q);

    q = corm_query_new(db, &test_user_model);
    corm_query_op(q, CORM_OP_SELECT);
    corm_query_preload_scoped(q, "orders.items", NULL, NULL);
    assert(corm_query_async(q, &f) == CORM_ERR_UNSUPPORTED);
    assert(f == NULL);
    corm_query_free(q);

    corm_close(db);
    printf("  PASS\n");
}

static pthread_mutex_t g_slow_gate_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_slow_gate_cond = PTHREAD_COND_INITIALIZER;
static bool            g_slow_gate_release = false;

static corm_err_t
slow_delay_query_cb(corm_t* db, const char* sql, corm_value_t* params, int n, corm_result_t** out)
{
    (void)db;
    (void)sql;
    (void)params;
    (void)n;
    pthread_mutex_lock(&g_slow_gate_mu);
    while (!g_slow_gate_release) {
        pthread_cond_wait(&g_slow_gate_cond, &g_slow_gate_mu);
    }
    pthread_mutex_unlock(&g_slow_gate_mu);
    *out = corm_result_new(0, 0);
    return *out ? CORM_OK : CORM_ERR_NOMEM;
}

static void
test_async_wait_timeout_and_cancel_race(void)
{
    printf("[13] test_async_wait_timeout_and_cancel_race...\n");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    assert(corm_exec(db, "CREATE TABLE wt (id INTEGER PRIMARY KEY, v TEXT)") == CORM_OK);
    assert(corm_exec(db, "INSERT INTO wt VALUES (1, 'a')") == CORM_OK);

    /* Fast query must complete within 2000ms (verifies CLOCK_MONOTONIC condattr fix) */
    corm_query_t* q = corm_query_new(db, &test_user_model);
    corm_query_table(q, "wt");
    corm_future_t* f = NULL;
    assert(corm_query_async(q, &f) == CORM_OK);
    assert(corm_future_wait_timeout(f, 2000) == 1);
    assert(corm_future_get_error(f) == CORM_OK);
    const corm_result_t* r = corm_future_get_result(f);
    assert(r != NULL && r->row_count == 1);
    corm_result_release((corm_result_t*)r);
    corm_future_free(f);
    corm_query_free(q);

    /* Non-SELECT CTE fails closed with CORM_ERR_UNSUPPORTED */
    corm_query_t* cte = corm_query_new(db, &test_user_model);
    corm_query_table(cte, "wt");
    corm_query_select(cte, "id");
    corm_query_where(cte, "v = ?");
    corm_query_bind(cte, (corm_value_t){.type = CORM_STRING, .v.s = "a"});

    corm_query_t* dq = corm_query_new(db, &test_user_model);
    corm_query_table(dq, "wt");
    corm_query_op(dq, CORM_OP_DELETE);
    corm_query_with(dq, "target_ids", cte);
    corm_query_where(dq, "id IN (SELECT id FROM target_ids)");
    corm_query_free(cte);

    corm_future_t* df = NULL;
    assert(corm_query_async(dq, &df) == CORM_OK);
    corm_future_wait(df);
    assert(corm_future_get_error(df) == CORM_ERR_UNSUPPORTED);
    assert(corm_future_get_affected_rows(df) == 0);
    corm_future_free(df);
    corm_query_free(dq);

    /* Normal async DELETE with bound parameter succeeds */
    corm_query_t* dq2 = corm_query_new(db, &test_user_model);
    corm_query_table(dq2, "wt");
    corm_query_op(dq2, CORM_OP_DELETE);
    corm_query_where(dq2, "v = ?");
    corm_query_bind(dq2, (corm_value_t){.type = CORM_STRING, .v.s = "a"});
    corm_future_t* df2 = NULL;
    assert(corm_query_async(dq2, &df2) == CORM_OK);
    corm_future_wait(df2);
    assert(corm_future_get_error(df2) == CORM_OK);
    assert(corm_future_get_affected_rows(df2) == 1);
    corm_future_free(df2);
    corm_query_free(dq2);

    /* Short wait_timeout (15ms) on gated slow query must time out (return 0), then release & wait() */
    corm_backend_t saved = *db->backend;
    corm_backend_t custom = saved;
    custom.query = slow_delay_query_cb;
    db->backend = &custom;
    db->backend_ops = custom;

    pthread_mutex_lock(&g_slow_gate_mu);
    g_slow_gate_release = false;
    pthread_mutex_unlock(&g_slow_gate_mu);

    corm_query_t* sq = corm_query_new(db, &test_user_model);
    corm_query_table(sq, "wt");
    corm_future_t* sf = NULL;
    assert(corm_query_async(sq, &sf) == CORM_OK);
    assert(corm_future_wait_timeout(sf, 15) == 0);
    assert(corm_future_cancel(sf) == CORM_OK);

    pthread_mutex_lock(&g_slow_gate_mu);
    g_slow_gate_release = true;
    pthread_cond_broadcast(&g_slow_gate_cond);
    pthread_mutex_unlock(&g_slow_gate_mu);

    corm_future_wait(sf);
    assert(corm_future_ready(sf) == 1);
    corm_future_free(sf);
    corm_query_free(sq);

    db->backend = corm_get_backend(CORM_BACKEND_SQLITE);
    db->backend_ops = *db->backend;
    corm_close(db);
    printf("     PASS\n");
}

static void
slow_gate_interrupt_cb(corm_t* db)
{
    (void)db;
    pthread_mutex_lock(&g_slow_gate_mu);
    g_slow_gate_release = true;
    pthread_cond_broadcast(&g_slow_gate_cond);
    pthread_mutex_unlock(&g_slow_gate_mu);
}

static void*
race_free_future_thread(void* arg)
{
    corm_future_t* f = (corm_future_t*)arg;
    corm_future_free(f);
    return NULL;
}

static void
test_async_close_drains_and_cancels_inflight(void)
{
    printf("[14] test_async_close_drains_and_cancels_inflight...\n");

    /* Case 1: Slow gated in-flight query + queued second query: corm_close()
     * must cancel both, invoke interrupt(), join both worker pthreads, and
     * return CORM_OK; callers then observe CORM_ERR_ABORTED and free cleanly. */
    {
        corm_t* db = NULL;
        assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
        assert(corm_exec(db, "CREATE TABLE t (id INTEGER PRIMARY KEY)") == CORM_OK);

        corm_backend_t saved = *db->backend;
        corm_backend_t custom = saved;
        custom.query = slow_delay_query_cb;
        custom.interrupt = slow_gate_interrupt_cb;
        db->backend = &custom;
        db->backend_ops = custom;

        pthread_mutex_lock(&g_slow_gate_mu);
        g_slow_gate_release = false;
        pthread_mutex_unlock(&g_slow_gate_mu);

        corm_query_t* q1 = corm_query_new(db, &test_user_model);
        corm_query_table(q1, "t");
        corm_query_t* q2 = corm_query_new(db, &test_user_model);
        corm_query_table(q2, "t");

        corm_future_t *f1 = NULL, *f2 = NULL;
        assert(corm_query_async(q1, &f1) == CORM_OK);
        assert(corm_query_async(q2, &f2) == CORM_OK);
        corm_query_free(q1);
        corm_query_free(q2);

        /* Ensure f1 is actually in flight before calling corm_close(). */
        assert(corm_future_wait_timeout(f1, 15) == 0);

        /* Restore backend->close via saved; custom already copied saved.close. */
        assert(corm_close(db) == CORM_OK);

        /* Both workers have been joined; incomplete futures are marked canceled. */
        assert(corm_future_status(f1) == CORM_FUTURE_DONE);
        assert(corm_future_status(f2) == CORM_FUTURE_DONE);
        assert(corm_future_get_error(f1) == CORM_ERR_ABORTED);
        assert(corm_future_get_error(f2) == CORM_ERR_ABORTED);
        assert(corm_future_get_result(f1) == NULL);
        assert(corm_future_get_result(f2) == NULL);

        corm_future_free(f1);
        corm_future_free(f2);
    }

    /* Case 2: Already-completed future whose result was NOT yet retrieved when
     * corm_close() runs keeps its CORM_OK status and decoupled corm_result_t. */
    {
        corm_t* db = NULL;
        setup_test_db(&db);
        corm_query_t*  q = corm_query_new(db, &test_user_model);
        corm_future_t* f = NULL;
        assert(corm_query_async(q, &f) == CORM_OK);
        corm_query_free(q);
        corm_future_wait(f);
        assert(corm_future_ready(f) == 1);

        assert(corm_close(db) == CORM_OK);

        assert(corm_future_status(f) == CORM_FUTURE_DONE);
        assert(corm_future_get_error(f) == CORM_OK);
        corm_result_t* r = corm_future_get_result(f);
        assert(r != NULL && r->row_count == 3);
        corm_result_release(r);
        corm_future_free(f);
    }

    /* Case 3: Concurrent corm_close(db) racing with corm_future_free(f). */
    for (int iter = 0; iter < 16; iter++) {
        corm_t* db = NULL;
        setup_test_db(&db);
        corm_query_t*  q = corm_query_new(db, &test_user_model);
        corm_future_t* f = NULL;
        assert(corm_query_async(q, &f) == CORM_OK);
        corm_query_free(q);

        pthread_t tid;
        assert(pthread_create(&tid, NULL, race_free_future_thread, f) == 0);
        assert(corm_close(db) == CORM_OK);
        pthread_join(tid, NULL);
    }

    /* Case 4: Real SQLite long-running query interrupted & joined by corm_close(). */
    {
        corm_t* db = NULL;
        assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
        assert(corm_exec(db, "CREATE TABLE nums (n INTEGER)") == CORM_OK);
        assert(corm_exec(db,
                         "WITH RECURSIVE cnt(x) AS (SELECT 1 UNION ALL SELECT x+1 FROM cnt "
                         "WHERE x < 5000) INSERT INTO nums SELECT x FROM cnt") == CORM_OK);

        corm_query_t* q = corm_query_new(db, &test_user_model);
        corm_query_table(q, "nums");
        corm_query_join(q, "CROSS JOIN nums AS b");
        corm_query_select(q, "COUNT(*)");
        corm_future_t* f = NULL;
        assert(corm_query_async(q, &f) == CORM_OK);
        corm_query_free(q);

        assert(corm_close(db) == CORM_OK);
        assert(corm_future_status(f) == CORM_FUTURE_DONE);
        corm_err_t ferr = corm_future_get_error(f);
        assert(ferr == CORM_ERR_ABORTED || ferr == CORM_OK);
        corm_future_free(f);
    }

    printf("     PASS\n");
}

static atomic_int g_noop_interrupt_calls = 0;

static void
noop_interrupt_count_cb(corm_t* db)
{
    (void)db;
    atomic_fetch_add_explicit(&g_noop_interrupt_calls, 1, memory_order_relaxed);
}

static corm_err_t
uninterruptible_slow_query_cb(
    corm_t* db, const char* sql, corm_value_t* params, int n, corm_result_t** out)
{
    (void)db;
    (void)sql;
    (void)params;
    (void)n;
    struct timespec ts = {.tv_sec = 0, .tv_nsec = 350000000L}; /* 350ms */
    nanosleep(&ts, NULL);
    *out = corm_result_new(0, 0);
    return *out ? CORM_OK : CORM_ERR_NOMEM;
}

static void
test_async_close_tx_guard_and_interrupt_cap(void)
{
    printf("[15] test_async_close_tx_guard_and_interrupt_cap...\n");

    /* 1. Once db->closing is set (even with async_inflight == 0), both
     *    corm_begin() and corm_tx_begin() must refuse with CORM_ERR_CLOSED. */
    {
        corm_t* db = NULL;
        assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
        pthread_mutex_lock(&db->async_lock);
        db->closing = 1;
        pthread_mutex_unlock(&db->async_lock);

        assert(corm_begin(db) == CORM_ERR_CLOSED);
        corm_tx_t* tx = NULL;
        assert(corm_tx_begin(db, &tx) == CORM_ERR_CLOSED);
        assert(tx == NULL);

        pthread_mutex_lock(&db->async_lock);
        db->closing = 0;
        pthread_mutex_unlock(&db->async_lock);
        assert(corm_close(db) == CORM_OK);
    }

    /* 2. On a backend whose interrupt() degrades to mark-only / no-op (e.g.
     *    standalone MySQL), corm_close() must cap re-interrupt retries with
     *    backoff rather than spamming interrupt() every 10ms. */
    {
        corm_t* db = NULL;
        assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
        assert(corm_exec(db, "CREATE TABLE t (id INTEGER PRIMARY KEY)") == CORM_OK);

        corm_backend_t custom = *db->backend;
        custom.query = uninterruptible_slow_query_cb;
        custom.interrupt = noop_interrupt_count_cb;
        db->backend = &custom;
        db->backend_ops = custom;
        atomic_store_explicit(&g_noop_interrupt_calls, 0, memory_order_relaxed);

        corm_query_t* q = corm_query_new(db, &test_user_model);
        corm_query_table(q, "t");
        corm_future_t* f = NULL;
        assert(corm_query_async(q, &f) == CORM_OK);
        corm_query_free(q);

        assert(corm_future_wait_timeout(f, 15) == 0);
        assert(corm_close(db) == CORM_OK);

        int calls = atomic_load_explicit(&g_noop_interrupt_calls, memory_order_relaxed);
        assert(calls >= 1 && calls <= 6);
        assert(corm_future_get_error(f) == CORM_ERR_ABORTED);
        corm_future_free(f);
    }

    printf("     PASS\n");
}

/* ── Error-context strbufs must survive the async clone ───────────────────
 * async_free_query_copy() frees 12 strbufs; corm__async_clone_query() used to
 * deep-copy only 10, dropping last_build_sql / last_exec_sql so the async
 * worker inherited empty error context. Verified white-box: a mock backend
 * whose find_query() receives the CLONE snapshots the context strings it
 * carries before stamping them, exactly like the generic sqlite build path. */

static char g_clone_build_buf[512];
static char g_clone_exec_buf[512];

static corm_err_t
ctx_mock_open(corm_t* db, const char* dsn)
{
    (void)dsn;
    static char ctx_dummy_conn;
    db->conn = &ctx_dummy_conn;
    return CORM_OK;
}

static corm_err_t
ctx_mock_close(corm_t* db)
{
    db->conn = NULL;
    return CORM_OK;
}

static corm_err_t
ctx_mock_find_query(corm_t* db, const corm_query_t* q, corm_result_t** out)
{
    (void)db;
    corm_query_t* mq = (corm_query_t*)q;
    /* Snapshot the error context this query object carries. On the sync path
     * this is the caller's query; on the async worker path it is the clone. */
    snprintf(
        g_clone_build_buf, sizeof(g_clone_build_buf), "%s", corm_strbuf_cstr(&q->last_build_sql));
    snprintf(g_clone_exec_buf, sizeof(g_clone_exec_buf), "%s", corm_strbuf_cstr(&q->last_exec_sql));
    /* Stamp context the way the real generic build path does. */
    corm_strbuf_clear(&mq->last_build_sql);
    corm_strbuf_append(&mq->last_build_sql, "CTX-BUILD-SQL");
    corm_strbuf_clear(&mq->last_exec_sql);
    corm_strbuf_append(&mq->last_exec_sql, "CTX-EXEC-SQL");
    *out = NULL;
    return CORM_OK;
}

static void
test_async_sec82_clone_error_context(void)
{
    printf("test_async_sec82_clone_error_context\n");
    corm_backend_t* orig_mongo = corm_get_backend(CORM_BACKEND_MONGODB);
    assert(orig_mongo != NULL);

    corm_backend_t ctx_mock = {
        CORM_BACKEND_HEADER,
        .name = "ctx_mock",
        .type = CORM_BACKEND_MONGODB,
        .open = ctx_mock_open,
        .close = ctx_mock_close,
        .find_query = ctx_mock_find_query,
    };
    assert(corm_register_backend(CORM_BACKEND_MONGODB, &ctx_mock) == CORM_OK);

    corm_t* db = NULL;
    assert(corm_open("mongodb://127.0.0.1:27017/ctxdb", &db) == CORM_OK);

    /* Sync run stamps the original query's context strings. */
    corm_query_t* q = corm_query_new(db, &test_user_model);
    corm_query_op(q, CORM_OP_SELECT);
    corm_result_t* res = NULL;
    assert(corm_find(q, &res) == CORM_OK);
    assert(strcmp(corm_strbuf_cstr(&q->last_build_sql), "CTX-BUILD-SQL") == 0);

    /* Async run: the worker's clone must carry the same context. */
    corm_future_t* f = NULL;
    assert(corm_query_async(q, &f) == CORM_OK);
    corm_future_wait(f);
    assert(corm_future_get_error(f) == CORM_OK);

    assert(strcmp(g_clone_build_buf, "CTX-BUILD-SQL") == 0);
    assert(strcmp(g_clone_exec_buf, "CTX-EXEC-SQL") == 0);

    corm_future_free(f);
    corm_query_free(q);
    assert(corm_close(db) == CORM_OK);
    assert(corm_register_backend(CORM_BACKEND_MONGODB, orig_mongo) == CORM_OK);
    printf("  PASS\n");
}

int
main(void)
{
    printf("=== CORM Async Future Tests ===\n\n");
    corm_init();

    test_async_select();
    test_async_select_with_where();
    test_async_concurrent();
    test_async_poll();
    test_async_bound_params();
    test_async_expr_text_param();
    test_async_null_safety();
    test_async_sec23_hardening();
    test_async_sec38_build_fail_params_sync();
    test_async_prod25_clone_fields_and_structured();
    test_async_cte_with_params();
    test_async_preload_unsupported();
    test_async_wait_timeout_and_cancel_race();
    test_async_close_drains_and_cancels_inflight();
    test_async_close_tx_guard_and_interrupt_cap();
    test_async_sec82_clone_error_context();

    printf("\n=== Results: 15 passed, 0 failed ===\n");
    return 0;
}
