#include "corm/corm.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

#ifdef __GNUC__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif

typedef struct {
    int  id;
    char title[64];
    int  user_id;
} Order;

static corm_field_t order_fields[] = {
    CORM_FIELD(Order, id, CORM_INT, CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC, NULL),
    CORM_FIELD(Order, title, CORM_STRING, 0, NULL),
    CORM_FIELD(Order, user_id, CORM_INT, 0, NULL),
};

static corm_relation_t order_relations[] = {
    {.name = "preload_user",
     .type = CORM_REL_BELONGS_TO,
     .target_table = "preload_users",
     .foreign_key = "user_id"},
};

static corm_model_t order_model = {
    .table_name = "preload_orders",
    .struct_size = sizeof(Order),
    .fields = order_fields,
    .field_count = 3,
    .primary_key = &order_fields[0],
    .relations = order_relations,
    .relation_count = 1,
};

typedef struct {
    int  id;
    char name[64];
} PreloadUser;

static corm_field_t user_fields[] = {
    CORM_FIELD(PreloadUser, id, CORM_INT, CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC, NULL),
    CORM_FIELD(PreloadUser, name, CORM_STRING, 0, NULL),
};

static corm_relation_t user_relations[] = {
    {.name = "preload_orders",
     .type = CORM_REL_HAS_MANY,
     .target_table = "preload_orders",
     .foreign_key = "user_id"},
};

static corm_model_t user_model = {
    .table_name = "preload_users",
    .struct_size = sizeof(PreloadUser),
    .fields = user_fields,
    .field_count = 2,
    .primary_key = &user_fields[0],
    .relations = user_relations,
    .relation_count = 1,
};

void
test_relation_preload(void)
{
    corm_t* db;
    corm_open("sqlite3://:memory:", &db);
    corm_register_model(db, &user_model);
    corm_register_model(db, &order_model);

    corm_model_t* models[] = {&user_model, &order_model};
    corm_auto_migrate(db, models, 2);

    PreloadUser u = {.name = "Alice"};
    int64_t     uid = 0;
    corm_create_one(db, &user_model, &u, &uid);

    Order o1 = {.title = "Book", .user_id = (int)uid};
    Order o2 = {.title = "Pen", .user_id = (int)uid};
    corm_create_one(db, &order_model, &o1, NULL);
    corm_create_one(db, &order_model, &o2, NULL);

    corm_query_t* q = corm_query_new(db, &user_model);
    corm_query_preload(q, "preload_orders");
    corm_result_t* res = NULL;
    corm_err_t     err = corm_find(q, &res);
    assert(err == CORM_OK);
    assert(res->row_count == 1);

    /* Verify preloaded orders for the first user */
    corm_result_t* orders = corm_result_preloaded(res, 0);
    assert(orders != NULL);
    assert(orders->row_count == 2);
    assert(strcmp(corm_result_string(orders, 0, 1), "Book") == 0);
    assert(strcmp(corm_result_string(orders, 1, 1), "Pen") == 0);

    corm_result_release(res);
    corm_query_free(q);

    /* Verify BELONGS_TO preloading on orders -> owning user */
    corm_query_t* q2 = corm_query_new(db, &order_model);
    corm_query_preload(q2, "preload_user");
    corm_result_t* res2 = NULL;
    assert(corm_find(q2, &res2) == CORM_OK);
    assert(res2->row_count == 2);
    corm_result_t* u0 = corm_result_preloaded(res2, 0);
    corm_result_t* u1 = corm_result_preloaded(res2, 1);
    assert(u0 != NULL && u0->row_count == 1);
    assert(u1 != NULL && u1->row_count == 1);
    assert(strcmp(corm_result_string(u0, 0, 1), "Alice") == 0);
    assert(strcmp(corm_result_string(u1, 0, 1), "Alice") == 0);
    corm_result_release(res2);
    corm_query_free(q2);

    corm_close(db);
    printf("test_relation_preload PASSED\n");
}

#ifdef __GNUC__
#pragma GCC diagnostic pop
#endif

static void
test_prod21_preload_coercion_chunking_and_soft_delete(void)
{
    /* Test INT vs INT64 key coercion across Phase 3, chunking >500 keys, and soft-delete filter */
    typedef struct {
        int  id;
        char name[32];
    } P21Parent;
    typedef struct {
        int64_t id;
        int64_t parent_id;
        char    tag[32];
        int64_t deleted_at;
    } P21Child;

    corm_field_t pf[] = {
        CORM_FIELD(P21Parent, id, CORM_INT, CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC, NULL),
        CORM_FIELD(P21Parent, name, CORM_STRING, 0, NULL),
    };
    corm_relation_t pr[] = {
        {.name = "children",
         .type = CORM_REL_HAS_MANY,
         .target_table = "p21_children",
         .foreign_key = "parent_id"},
    };
    corm_model_t pm = {
        .table_name = "p21_parents",
        .struct_size = sizeof(P21Parent),
        .fields = pf,
        .field_count = 2,
        .primary_key = &pf[0],
        .relations = pr,
        .relation_count = 1,
    };
    corm_field_t cf[] = {
        CORM_FIELD(P21Child, id, CORM_INT64, CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC, NULL),
        CORM_FIELD(P21Child, parent_id, CORM_INT64, 0, NULL),
        CORM_FIELD(P21Child, tag, CORM_STRING, 0, NULL),
        CORM_FIELD(P21Child, deleted_at, CORM_DATETIME, CORM_FLAG_SOFT_DELETE, NULL),
    };
    corm_model_t cm = {
        .table_name = "p21_children",
        .struct_size = sizeof(P21Child),
        .fields = cf,
        .field_count = 4,
        .primary_key = &cf[0],
    };

    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    assert(corm_register_model(db, &pm) == CORM_OK);
    assert(corm_register_model(db, &cm) == CORM_OK);
    corm_model_t* ms[] = {&pm, &cm};
    assert(corm_auto_migrate(db, ms, 2) == CORM_OK);

    /* Insert 520 parents (> PRELOAD_IN_CHUNK=500) */
    assert(corm_begin(db) == CORM_OK);
    for (int i = 1; i <= 520; i++) {
        P21Parent p = {.id = 0};
        snprintf(p.name, sizeof(p.name), "p%d", i);
        assert(corm_create_one(db, &pm, &p, NULL) == CORM_OK);
    }
    /* Child for parent 1 (active), child for parent 520 (active + soft-deleted) */
    P21Child c1 = {.parent_id = 1, .tag = "c_first"};
    P21Child c2 = {.parent_id = 520, .tag = "c_last_live"};
    P21Child c3 = {.parent_id = 520, .tag = "c_last_del"};
    assert(corm_create_one(db, &cm, &c1, NULL) == CORM_OK);
    int64_t del_id = 0;
    assert(corm_create_one(db, &cm, &c2, NULL) == CORM_OK);
    assert(corm_create_one(db, &cm, &c3, &del_id) == CORM_OK);
    assert(corm_commit(db) == CORM_OK);

    corm_query_t* dq = corm_query_new(db, &cm);
    corm_query_where(dq, "id = ?");
    corm_query_bind(dq, (corm_value_t){.type = CORM_INT64, .v.i = del_id});
    assert(corm_delete(dq, NULL) == CORM_OK);
    corm_query_free(dq);

    /* Normal scoped preload excludes soft-deleted child and handles chunk 2 (parent 520) */
    corm_query_t* q = corm_query_new(db, &pm);
    corm_query_order(q, "id ASC");
    corm_query_preload(q, "children");
    corm_result_t* res = NULL;
    assert(corm_find(q, &res) == CORM_OK);
    assert(res && res->row_count == 520);
    corm_result_t* r0 = corm_result_preloaded(res, 0);
    corm_result_t* r519 = corm_result_preloaded(res, 519);
    assert(r0 && r0->row_count == 1 && strcmp(corm_result_string(r0, 0, 2), "c_first") == 0);
    assert(r519 && r519->row_count == 1 &&
           strcmp(corm_result_string(r519, 0, 2), "c_last_live") == 0);
    corm_result_release(res);
    corm_query_free(q);

    /* Unscoped preload includes soft-deleted child */
    q = corm_query_new(db, &pm);
    corm_query_unscoped(q);
    corm_query_where(q, "id = ?");
    corm_query_bind(q, (corm_value_t){.type = CORM_INT, .v.i = 520});
    corm_query_preload(q, "children");
    res = NULL;
    assert(corm_find(q, &res) == CORM_OK);
    assert(res && res->row_count == 1);
    corm_result_t* ru = corm_result_preloaded(res, 0);
    assert(ru && ru->row_count == 2);
    corm_result_release(res);
    corm_query_free(q);

    corm_close(db);
    printf("test_prod21_preload_coercion_chunking_and_soft_delete PASSED\n");
}

int
main(void)
{
    test_relation_preload();
    test_prod21_preload_coercion_chunking_and_soft_delete();
    return 0;
}
