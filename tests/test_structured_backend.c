#include "corm/corm_pub.h"
#include "internal/corm_internal.h"
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    int64_t id;
    char    name[64];
    double  score;
    char    deleted_at[32];
} item_rec_t;

static corm_field_t item_fields[] = {
    CORM_FIELD(item_rec_t, id, CORM_INT64, CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC, NULL),
    CORM_FIELD(item_rec_t, name, CORM_STRING, CORM_FLAG_NOT_NULL, NULL),
    CORM_FIELD(item_rec_t, score, CORM_DOUBLE, 0, NULL),
    CORM_FIELD(item_rec_t, deleted_at, CORM_STRING, CORM_FLAG_SOFT_DELETE, NULL),
};

static corm_model_t item_model = {
    .table_name = "items",
    .struct_size = sizeof(item_rec_t),
    .fields = item_fields,
    .field_count = 4,
    .primary_key = &item_fields[0],
};

typedef struct {
    int  opened;
    int  closed;
    int  ensure_calls;
    int  insert_calls;
    int  batch_calls;
    int  find_calls;
    int  update_calls;
    int  delete_calls;
    int  agg_calls;
    int  active_inside_hook;
    int  race_detected;
    int  last_order_count;
    bool last_order_desc[4];
    int  last_select_count;
    int  last_set_count;
    int  last_agg_op;
    char last_agg_field[32];
    int  create_index_calls;
    int  drop_index_calls;
    int  lock_calls;
    int  unlock_calls;
    char last_index_name[64];
} mock_state_t;

static mock_state_t g_mock;

static corm_err_t
mock_open(corm_t* db, const char* dsn)
{
    (void)dsn;
    g_mock.opened++;
    db->conn = &g_mock;
    return CORM_OK;
}

static corm_err_t
mock_close(corm_t* db)
{
    g_mock.closed++;
    db->conn = NULL;
    return CORM_OK;
}

static corm_err_t
mock_ping(corm_t* db)
{
    return db->conn ? CORM_OK : CORM_ERR_CLOSED;
}

static corm_err_t
mock_ensure_model(corm_t* db, const struct corm_model* model)
{
    (void)db;
    (void)model;
    g_mock.ensure_calls++;
    return CORM_OK;
}

static corm_err_t
mock_insert_record(corm_t*                  db,
                   const struct corm_model* model,
                   const void*              record,
                   int64_t*                 out_insert_id)
{
    (void)db;
    (void)model;
    (void)record;
    if (g_mock.active_inside_hook != 0) {
        g_mock.race_detected = 1;
    }
    g_mock.active_inside_hook++;
    g_mock.insert_calls++;
    if (out_insert_id) {
        *out_insert_id = 40 + g_mock.insert_calls;
    }
    g_mock.active_inside_hook--;
    return CORM_OK;
}

static corm_err_t
mock_insert_batch(
    corm_t* db, const struct corm_model* model, const void* records, int count, int* out_inserted)
{
    (void)db;
    (void)model;
    (void)records;
    g_mock.batch_calls++;
    if (out_inserted) {
        *out_inserted = count;
    }
    return CORM_OK;
}

static corm_err_t
mock_find_query(corm_t* db, const struct corm_query* q, struct corm_result** out)
{
    (void)db;
    if (g_mock.active_inside_hook != 0) {
        g_mock.race_detected = 1;
    }
    g_mock.active_inside_hook++;
    g_mock.find_calls++;
    g_mock.last_order_count = q->order_count;
    for (int i = 0; i < q->order_count && i < 4; i++) {
        g_mock.last_order_desc[i] = q->order_items[i].desc;
    }
    g_mock.last_select_count = q->select_field_count;

    corm_result_t* res = corm_result_new(3, 1);
    assert(res != NULL);
    res->column_names[0] = corm_strdup("id");
    res->column_names[1] = corm_strdup("name");
    res->column_names[2] = corm_strdup("score");
    res->column_types[0] = CORM_INT64;
    res->column_types[1] = CORM_TEXT;
    res->column_types[2] = CORM_DOUBLE;
    res->rows[0][0] = (corm_value_t){.type = CORM_INT64, .v.i = 41};
    res->rows[0][1] = (corm_value_t){.type = CORM_TEXT, .v.s = corm_strdup("alpha")};
    res->rows[0][2] = (corm_value_t){.type = CORM_DOUBLE, .v.f = 9.5};
    *out = res;
    g_mock.active_inside_hook--;
    return CORM_OK;
}

static corm_err_t
mock_update_query(corm_t* db, const struct corm_query* q, int* out_affected)
{
    (void)db;
    g_mock.update_calls++;
    g_mock.last_set_count = q->set_count;
    if (out_affected) {
        *out_affected = 2;
    }
    return CORM_OK;
}

static corm_err_t
mock_delete_query(corm_t* db, const struct corm_query* q, int* out_affected)
{
    (void)db;
    (void)q;
    g_mock.delete_calls++;
    if (out_affected) {
        *out_affected = 1;
    }
    return CORM_OK;
}

static corm_err_t
mock_aggregate_query(corm_t*                  db,
                     const struct corm_query* q,
                     corm_agg_op_t            op,
                     const char*              field,
                     corm_value_t*            out_val)
{
    (void)db;
    (void)q;
    g_mock.agg_calls++;
    g_mock.last_agg_op = (int)op;
    snprintf(g_mock.last_agg_field, sizeof(g_mock.last_agg_field), "%s", field ? field : "");
    if (op == CORM_AGG_SUM || op == CORM_AGG_AVG) {
        *out_val = (corm_value_t){.type = CORM_DOUBLE, .v.f = 12.5};
    } else {
        *out_val = (corm_value_t){.type = CORM_INT64, .v.i = 7};
    }
    return CORM_OK;
}

static corm_err_t
mock_exec2(corm_t*       db,
           const char*   sql,
           corm_value_t* params,
           int           param_count,
           int64_t*      out_last_id,
           int*          out_affected)
{
    (void)db;
    (void)sql;
    (void)params;
    (void)param_count;
    (void)out_last_id;
    (void)out_affected;
    return CORM_ERR_UNSUPPORTED;
}

static corm_err_t
mock_advisory_lock(corm_t* db, int64_t lock_id)
{
    (void)db;
    (void)lock_id;
    g_mock.lock_calls++;
    return CORM_OK;
}

static corm_err_t
mock_advisory_unlock(corm_t* db, int64_t lock_id)
{
    (void)db;
    (void)lock_id;
    g_mock.unlock_calls++;
    return CORM_OK;
}

static corm_err_t
mock_create_index(
    corm_t* db, const char* table, const char* column, const char* name, unsigned int flags)
{
    (void)db;
    (void)table;
    (void)column;
    (void)flags;
    g_mock.create_index_calls++;
    snprintf(g_mock.last_index_name, sizeof(g_mock.last_index_name), "%s", name ? name : "");
    return CORM_OK;
}

static corm_err_t
mock_drop_index(corm_t* db, const char* table, const char* name)
{
    (void)db;
    (void)table;
    g_mock.drop_index_calls++;
    snprintf(g_mock.last_index_name, sizeof(g_mock.last_index_name), "%s", name ? name : "");
    return CORM_OK;
}

static corm_backend_t mock_structured_backend = {
    .name = "mock_doc",
    .type = CORM_BACKEND_MONGODB,
    .open = mock_open,
    .close = mock_close,
    .ping = mock_ping,
    .exec = NULL,
    .query = NULL,
    .begin = NULL,
    .commit = NULL,
    .rollback = NULL,
    .advisory_lock = mock_advisory_lock,
    .advisory_unlock = mock_advisory_unlock,
    .exec2 = mock_exec2,
    .find_query = mock_find_query,
    .insert_record = mock_insert_record,
    .insert_batch = mock_insert_batch,
    .update_query = mock_update_query,
    .delete_query = mock_delete_query,
    .aggregate_query = mock_aggregate_query,
    .ensure_model = mock_ensure_model,
    .create_index = mock_create_index,
    .drop_index = mock_drop_index,
};

static void
test_dsn_and_abi(void)
{
    /* ABI 3: struct corm_result gained the internal _alloc_ctx owner field
     * (per-connection allocator routing) — see CHANGELOG.md [Unreleased]. */
    assert(CORM_ABI_VERSION == 3);

    corm_backend_type_t bt;
    const char*         body = NULL;

    assert(corm_dsn_parse("mongodb://localhost:27017/app", &bt, &body) == CORM_OK);
    assert(bt == CORM_BACKEND_MONGODB);
    assert(strcmp(body, "mongodb://localhost:27017/app") == 0);

    assert(corm_dsn_parse("mongodb+srv://cluster.example.net/app", &bt, &body) == CORM_OK);
    assert(bt == CORM_BACKEND_MONGODB);
    assert(strcmp(body, "mongodb+srv://cluster.example.net/app") == 0);

    printf("  TEST: DSN parsing and ABI v2 ... PASS\n");
}

static void
test_expr_in_and_double(void)
{
    corm_value_t vals[3] = {
        {.type = CORM_INT64,  .v.i = 1    },
        {.type = CORM_TEXT,   .v.s = "bob"},
        {.type = CORM_DOUBLE, .v.f = 3.5  },
    };
    corm_expr_t* in_e = corm_expr_in(corm_expr_column("tag"), vals, 3);
    assert(in_e != NULL);
    corm_expr_t* dbl_e = corm_expr_gt(corm_expr_column("score"), corm_expr_double(2.25));
    corm_expr_t* root = corm_expr_and(in_e, dbl_e);
    assert(root != NULL);

    corm_expr_t* cloned = corm_expr_clone(root);
    assert(cloned != NULL);

    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    int p = 0;
    assert(corm_expr_render(cloned, &sql, CORM_BACKEND_POSTGRES, &p) == CORM_OK);
    assert(p == 1); /* only "bob" needs placeholder */
    assert(strstr(corm_strbuf_cstr(&sql), "IN (1, $1, 3.5)") != NULL);
    assert(strstr(corm_strbuf_cstr(&sql), "> 2.25") != NULL);
    corm_strbuf_free(&sql);

    /* Empty IN renders safe false predicate */
    corm_expr_t* empty_in = corm_expr_in(corm_expr_column("id"), vals, 0);
    assert(empty_in != NULL);
    corm_strbuf_init(&sql);
    p = 0;
    assert(corm_expr_render(empty_in, &sql, CORM_BACKEND_SQLITE, &p) == CORM_OK);
    assert(strcmp(corm_strbuf_cstr(&sql), "(1 = 0)") == 0);
    corm_strbuf_free(&sql);
    corm_expr_free(empty_in);

    corm_t* db = NULL;
    assert(corm_open(":memory:", &db) == CORM_OK);
    corm_query_t* q = corm_query_new(db, &item_model);
    assert(corm_expr_bind_params(cloned, q) == 1);
    assert(q->param_count == 1);
    assert(strcmp(q->params[0].v.s, "bob") == 0);
    corm_query_free(q);
    corm_close(db);

    corm_expr_free(root);
    corm_expr_free(cloned);
    printf("  TEST: corm_expr_in / corm_expr_double ... PASS\n");
}

static void
test_query_structured_metadata(void)
{
    corm_t* db = NULL;
    assert(corm_open(":memory:", &db) == CORM_OK);
    corm_query_t* q = corm_query_new(db, &item_model);

    corm_query_select(q, "id, name, score");
    assert(q->select_field_count == 3);
    assert(strcmp(q->select_fields[0], "id") == 0);
    assert(strcmp(q->select_fields[2], "score") == 0);

    corm_query_order(q, "score DESC, name ASC");
    assert(q->order_count == 2);
    assert(strcmp(q->order_items[0].field, "score") == 0 && q->order_items[0].desc == true);
    assert(strcmp(q->order_items[1].field, "name") == 0 && q->order_items[1].desc == false);

    corm_query_set(q, "name", (corm_value_t){.type = CORM_TEXT, .v.s = "updated"});
    corm_query_set(q, "score", (corm_value_t){.type = CORM_DOUBLE, .v.f = 8.25});
    assert(q->set_count == 2);
    assert(strcmp(q->set_items[0].field, "name") == 0);
    assert(strcmp(q->set_items[0].value.v.s, "updated") == 0);

    corm_query_no_cache(q);
    assert(q->no_cache == true);

    corm_query_set_raw(q, "score = score + 1");
    assert(q->set_count == 0);

    corm_query_reset(q);
    assert(q->select_field_count == 0);
    assert(q->order_count == 0);
    assert(q->set_count == 0);
    assert(q->no_cache == false);

    corm_query_free(q);
    corm_close(db);
    printf("  TEST: structured query metadata lifecycle ... PASS\n");
}

typedef struct {
    corm_t* db;
} worker_arg_t;

static void*
mock_worker(void* arg)
{
    worker_arg_t* w = (worker_arg_t*)arg;
    for (int i = 0; i < 20; i++) {
        item_rec_t rec = {.name = "worker", .score = 1.0};
        assert(corm_create_one(w->db, &item_model, &rec, NULL) == CORM_OK);
        corm_query_t*  q = corm_query_new(w->db, &item_model);
        corm_result_t* res = NULL;
        assert(corm_find(q, &res) == CORM_OK);
        corm_result_release(res);
        corm_query_free(q);
    }
    return NULL;
}

static void
test_mock_structured_backend_dispatch(void)
{
    /* Verify stub backend returns CORM_ERR_NOBACKEND when libmongoc is absent */
    corm_backend_t* orig_mongo = corm_get_backend(CORM_BACKEND_MONGODB);
    assert(orig_mongo != NULL);
    if (!orig_mongo->open) {
        corm_t* stub_db = NULL;
        assert(corm_open("mongodb://127.0.0.1:27017/testdb", &stub_db) == CORM_ERR_NOBACKEND);
        assert(stub_db == NULL);
    }

    memset(&g_mock, 0, sizeof(g_mock));
    assert(corm_register_backend(CORM_BACKEND_MONGODB, &mock_structured_backend) == CORM_OK);

    corm_t* db = NULL;
    assert(corm_open("mongodb://127.0.0.1:27017/testdb", &db) == CORM_OK);
    assert(corm_check_abi(db) == CORM_OK);
    assert(g_mock.opened == 1);
    assert(corm_ping(db) == CORM_OK);

    /* Raw SQL / unsupported tx cleanly fail */
    assert(corm_exec(db, "SELECT 1") == CORM_ERR_UNSUPPORTED);
    assert(corm_raw(db, "SELECT 1", NULL) == CORM_ERR_UNSUPPORTED);
    assert(corm_begin(db) == CORM_ERR_UNSUPPORTED);

    corm_model_t* models[1] = {&item_model};
    assert(corm_auto_migrate(db, models, 1) == CORM_OK);
    assert(g_mock.ensure_calls == 1);

    item_rec_t rec = {.name = "one", .score = 4.5};
    int64_t    id = 0;
    assert(corm_create_one(db, &item_model, &rec, &id) == CORM_OK);
    assert(id == 41 && rec.id == 41);
    assert(g_mock.insert_calls == 1);

    item_rec_t batch[2] = {
        {.name = "b1", .score = 1.0},
        {.name = "b2", .score = 2.0}
    };
    int inserted = 0;
    assert(corm_create_batch(db, &item_model, batch, 2, 10, &inserted) == CORM_OK);
    assert(inserted == 2 && g_mock.batch_calls == 1);

    corm_query_t* q = corm_query_new(db, &item_model);
    corm_query_select(q, "id, name, score");
    corm_query_order(q, "score DESC, id ASC");
    item_rec_t found = {0};
    assert(corm_first(q, &found) == CORM_OK);
    assert(found.id == 41 && strcmp(found.name, "alpha") == 0);
    assert(g_mock.last_select_count == 3);
    assert(g_mock.last_order_count == 2);
    assert(g_mock.last_order_desc[0] == true && g_mock.last_order_desc[1] == false);
    corm_query_free(q);

    q = corm_query_new(db, &item_model);
    corm_query_set(q, "name", (corm_value_t){.type = CORM_TEXT, .v.s = "beta"});
    int affected = 0;
    assert(corm_update(q, &affected) == CORM_OK);
    assert(affected == 2 && g_mock.update_calls == 1 && g_mock.last_set_count == 1);
    corm_query_free(q);

    /* Soft delete routes through update_query */
    q = corm_query_new(db, &item_model);
    assert(corm_delete(q, &affected) == CORM_OK);
    assert(g_mock.update_calls == 2 && g_mock.delete_calls == 0);
    corm_query_free(q);

    /* Unscoped delete routes through delete_query */
    q = corm_query_new(db, &item_model);
    corm_query_unscoped(q);
    assert(corm_delete(q, &affected) == CORM_OK);
    assert(affected == 1 && g_mock.delete_calls == 1);
    corm_query_free(q);

    /* Batch update & delete route cleanly without SQL builder */
    assert(corm_update_batch(db, &item_model, batch, 2, &affected) == CORM_OK);
    assert(corm_delete_batch(db, &item_model, batch, 2, &affected) == CORM_OK);

    /* Aggregates */
    q = corm_query_new(db, &item_model);
    int64_t cnt = 0, minv = 0, maxv = 0;
    double  sumv = 0.0, avgv = 0.0;
    assert(corm_query_count(q, &cnt) == CORM_OK && cnt == 7);
    assert(corm_query_sum(q, "score", &sumv) == CORM_OK && sumv == 12.5);
    assert(corm_query_avg(q, "score", &avgv) == CORM_OK && avgv == 12.5);
    assert(corm_query_min(q, "id", &minv) == CORM_OK && minv == 7);
    assert(corm_query_max(q, "id", &maxv) == CORM_OK && maxv == 7);
    assert(g_mock.agg_calls == 5);
    corm_query_free(q);

    /* Concurrent lock serialization verification */
    pthread_t    th[4];
    worker_arg_t warg = {.db = db};
    for (int i = 0; i < 4; i++) {
        assert(pthread_create(&th[i], NULL, mock_worker, &warg) == 0);
    }
    for (int i = 0; i < 4; i++) {
        pthread_join(th[i], NULL);
    }
    assert(g_mock.race_detected == 0);

    /* Structured index & advisory lock dispatch without SQL builder */
    assert(db->backend->exec2 != NULL);
    assert(corm_create_index(db, "items", "name", NULL, CORM_FLAG_UNIQUE) == CORM_OK);
    assert(g_mock.create_index_calls == 1 &&
           strcmp(g_mock.last_index_name, "uidx_items_name") == 0);
    assert(corm_drop_index(db, "uidx_items_name") == CORM_OK);
    assert(g_mock.drop_index_calls == 1 && strcmp(g_mock.last_index_name, "uidx_items_name") == 0);
    assert(db->backend->advisory_lock(db, 123) == CORM_OK && g_mock.lock_calls == 1);
    assert(db->backend->advisory_unlock(db, 123) == CORM_OK && g_mock.unlock_calls == 1);

    assert(corm_close(db) == CORM_OK);
    assert(g_mock.closed == 1);
    printf("  TEST: mock structured backend dispatch & locking ... PASS\n");
}

static void
test_prod22_mongo_model_and_update_validation(void)
{
    /* Empty model / NULL fields rejected */
    corm_model_t empty_m = {.table_name = "empty_tbl", .field_count = 0, .fields = NULL};
    assert(corm_mongo_validate_model(&empty_m) == CORM_ERR_TYPE);

    /* Duplicate field names rejected */
    corm_field_t dup_fields[] = {
        {.name = "id", .type = CORM_INT64, .flags = CORM_FLAG_PRIMARY},
        {.name = "id", .type = CORM_TEXT},
    };
    corm_model_t dup_m = {.table_name = "dup_tbl", .field_count = 2, .fields = dup_fields};
    assert(corm_mongo_validate_model(&dup_m) == CORM_ERR_DUP);

    /* Explicit _id + separate CORM_FLAG_PRIMARY field rejected to prevent duplicate _id BSON */
    corm_field_t oid_conflict[] = {
        {.name = "_id", .type = CORM_INT64},
        {.name = "pk", .type = CORM_INT64, .flags = CORM_FLAG_PRIMARY},
    };
    corm_model_t conflict_m = {.table_name = "oid_tbl", .field_count = 2, .fields = oid_conflict};
    assert(corm_mongo_validate_model(&conflict_m) == CORM_ERR_DUP);

    /* Explicit _id as primary key is valid */
    corm_field_t oid_pk[] = {
        {.name = "_id", .type = CORM_INT64, .flags = CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC},
        {.name = "name", .type = CORM_TEXT},
    };
    corm_model_t valid_oid_m = {.table_name = "oid_ok", .field_count = 2, .fields = oid_pk};
    assert(corm_mongo_validate_model(&valid_oid_m) == CORM_OK);

    /* Update validation: rejects updating _id and rejects duplicate SET fields */
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);

    corm_query_t* q = corm_query_new(db, &item_model);
    corm_query_set(q, "_id", (corm_value_t){.type = CORM_INT64, .v.i = 1});
    assert(corm_mongo_validate_update_query(db, q) == CORM_ERR_TYPE);
    corm_query_free(q);

    q = corm_query_new(db, &item_model);
    corm_query_set(q, "name", (corm_value_t){.type = CORM_TEXT, .v.s = "a"});
    corm_query_set(q, "name", (corm_value_t){.type = CORM_TEXT, .v.s = "b"});
    assert(corm_mongo_validate_update_query(db, q) == CORM_ERR_DUP);
    corm_query_free(q);

    q = corm_query_new(db, &item_model);
    corm_query_set(q, "name", (corm_value_t){.type = CORM_TEXT, .v.s = "ok"});
    assert(corm_mongo_validate_update_query(db, q) == CORM_OK);
    corm_query_free(q);

    corm_close(db);
    printf("  TEST: [PROD-22] mongo model/update duplicate-_id guards ... PASS\n");
}

static void
test_prod23_mongo_unsupported_clause_guards(void)
{
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);

    /* DISTINCT unsupported */
    corm_query_t* q = corm_query_new(db, &item_model);
    corm_query_distinct(q);
    assert(corm_mongo_validate_filter_query(db, q) == CORM_ERR_UNSUPPORTED);
    corm_query_free(q);

    /* RETURNING unsupported */
    q = corm_query_new(db, &item_model);
    corm_query_returning(q, "id");
    assert(corm_mongo_validate_filter_query(db, q) == CORM_ERR_UNSUPPORTED);
    corm_query_free(q);

    /* ON CONFLICT unsupported */
    q = corm_query_new(db, &item_model);
    corm_query_on_conflict(q, "id", "DO NOTHING");
    assert(corm_mongo_validate_filter_query(db, q) == CORM_ERR_UNSUPPORTED);
    corm_query_free(q);

    /* Raw SQL ORDER BY expression rejected when simple order_items weren't parsed */
    q = corm_query_new(db, &item_model);
    corm_strbuf_append(&q->order, "score DESC");
    assert(corm_mongo_validate_filter_query(db, q) == CORM_ERR_UNSUPPORTED);
    corm_query_free(q);

    /* Non-simple SELECT rejected when select_fields weren't parsed */
    q = corm_query_new(db, &item_model);
    corm_query_select(q, "COUNT(*)");
    assert(corm_mongo_validate_filter_query(db, q) == CORM_ERR_UNSUPPORTED);
    corm_query_free(q);

    /* Simple column ORDER BY and SELECT accepted */
    q = corm_query_new(db, &item_model);
    corm_query_order(q, "score DESC");
    corm_query_select(q, "id, name, score");
    assert(corm_mongo_validate_filter_query(db, q) == CORM_OK);
    corm_query_free(q);

    /* Preload unsupported */
    q = corm_query_new(db, &item_model);
    corm_query_preload(q, "children");
    assert(corm_mongo_validate_filter_query(db, q) == CORM_ERR_UNSUPPORTED);
    corm_query_free(q);

    /* Raw SQL SET unsupported */
    q = corm_query_new(db, &item_model);
    corm_query_set_raw(q, "score = score + 1");
    assert(corm_mongo_validate_update_query(db, q) == CORM_ERR_UNSUPPORTED);
    corm_query_free(q);

    corm_close(db);
    printf("  TEST: [PROD-23] mongo unsupported clause fail-closed guards ... PASS\n");
}

int
main(void)
{
    printf("=== CORM Structured Backend Tests ===\n\n");
    test_dsn_and_abi();
    test_expr_in_and_double();
    test_query_structured_metadata();
    test_mock_structured_backend_dispatch();
    test_prod22_mongo_model_and_update_validation();
    test_prod23_mongo_unsupported_clause_guards();
    printf("\nAll structured backend tests passed!\n");
    return 0;
}
