#include "corm/corm.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    int  id;
    char name[64];
    char deleted_at[32];
} SoftUser;

static corm_field_t soft_fields[] = {
    CORM_FIELD(SoftUser, id, CORM_INT, CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC, NULL),
    CORM_FIELD(SoftUser, name, CORM_STRING, 0, NULL),
    CORM_FIELD(SoftUser, deleted_at, CORM_STRING, CORM_FLAG_SOFT_DELETE, NULL),
};

static corm_model_t soft_user_model = {
    .table_name = "soft_users",
    .struct_size = sizeof(SoftUser),
    .fields = soft_fields,
    .field_count = 3,
    .primary_key = &soft_fields[0],
};

void
test_soft_delete(void)
{
    corm_t* db;
    corm_open("sqlite3://:memory:", &db);
    corm_register_model(db, &soft_user_model);
    corm_model_t* models[] = {&soft_user_model};
    corm_auto_migrate(db, models, 1);

    SoftUser u = {.name = "SoftAlice"};
    int64_t  id = 0;
    corm_create_one(db, &soft_user_model, &u, &id);

    // Perform delete -> should turn into update deleted_at
    corm_query_t* q1 = corm_query_new(db, &soft_user_model);
    corm_query_where(q1, "id = 1");
    int affected = 0;
    assert(corm_delete(q1, &affected) == CORM_OK);
    corm_query_free(q1);

    // Query normal find -> should filter out soft-deleted row
    corm_query_t*  q2 = corm_query_new(db, &soft_user_model);
    corm_result_t* res = NULL;
    corm_find(q2, &res);
    assert(corm_result_row_count(res) == 0);
    corm_result_release(res);
    corm_query_free(q2);

    // Query unscoped find -> should return row
    corm_query_t* q3 = corm_query_new(db, &soft_user_model);
    corm_query_unscoped(q3);
    corm_find(q3, &res);
    assert(corm_result_row_count(res) == 1);
    corm_result_release(res);
    corm_query_free(q3);

    // Expression-tree query -> must also filter out soft-deleted row
    corm_query_t* q_expr = corm_query_new(db, &soft_user_model);
    corm_query_where_expr(q_expr,
                          corm_expr_eq(corm_expr_column("name"), corm_expr_text("SoftAlice")));
    assert(corm_find(q_expr, &res) == CORM_OK);
    assert(corm_result_row_count(res) == 0);
    corm_result_release(res);
    // Reusing the same query handle must not duplicate IS NULL or fail
    assert(corm_find(q_expr, &res) == CORM_OK);
    assert(corm_result_row_count(res) == 0);
    corm_result_release(res);
    corm_query_unscoped(q_expr);
    assert(corm_find(q_expr, &res) == CORM_OK);
    assert(corm_result_row_count(res) == 1);
    corm_result_release(res);
    corm_query_free(q_expr);

    // Unscoped delete -> must physically remove the row
    corm_query_t* q_del = corm_query_new(db, &soft_user_model);
    corm_query_unscoped(q_del);
    corm_query_where(q_del, "id = 1");
    assert(corm_delete(q_del, &affected) == CORM_OK);
    assert(affected == 1);
    corm_query_free(q_del);

    corm_query_t* q_check = corm_query_new(db, &soft_user_model);
    corm_query_unscoped(q_check);
    assert(corm_find(q_check, &res) == CORM_OK);
    assert(corm_result_row_count(res) == 0);
    corm_result_release(res);
    corm_query_free(q_check);

    corm_close(db);
    printf("test_soft_delete PASSED\n");
}

typedef struct {
    int64_t id;
    char    name[32];
    int64_t deleted_at;
} SoftDtItem;

static void
test_update_soft_delete_filter_and_batch_datetime(void)
{
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    corm_field_t fields[] = {
        CORM_FIELD(SoftDtItem, id, CORM_INT64, CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC, NULL),
        CORM_FIELD(SoftDtItem, name, CORM_STRING, 0, NULL),
        CORM_FIELD(SoftDtItem, deleted_at, CORM_DATETIME, CORM_FLAG_SOFT_DELETE, NULL),
    };
    corm_model_t model = {
        .table_name = "soft_dt_items",
        .struct_size = sizeof(SoftDtItem),
        .fields = fields,
        .field_count = 3,
        .primary_key = &fields[0],
    };
    assert(corm_register_model(db, &model) == CORM_OK);
    corm_model_t* models[] = {&model};
    assert(corm_auto_migrate(db, models, 1) == CORM_OK);

    SoftDtItem items[2] = {
        {.name = "item1"},
        {.name = "item2"},
    };
    int inserted = 0;
    assert(corm_create_batch(db, &model, items, 2, 10, &inserted) == CORM_OK);
    assert(inserted == 2);

    assert(corm_find_one(db, &model, "name = 'item1'", &items[0]) == CORM_OK);
    assert(corm_find_one(db, &model, "name = 'item2'", &items[1]) == CORM_OK);

    /* Batch soft-delete with CORM_DATETIME column */
    int deleted = 0;
    assert(corm_delete_batch(db, &model, items, 2, &deleted) == CORM_OK);
    assert(deleted == 2);

    int active_cnt = -1;
    assert(corm_count(db, &model, NULL, &active_cnt) == CORM_OK);
    assert(active_cnt == 0);

    /* Verify deleted_at holds epoch timestamp > 0 (not string "deleted") */
    corm_result_t* r = NULL;
    assert(corm_raw(db, "SELECT deleted_at FROM soft_dt_items WHERE id = 1", &r) == CORM_OK);
    assert(corm_result_row_count(r) == 1 && !corm_result_is_null(r, 0, 0));
    assert(corm_result_int(r, 0, 0) > 1000000000LL);
    corm_result_release(r);

    /* Scoped UPDATE must skip soft-deleted rows; unscoped UPDATE hits them */
    corm_query_t* qu = corm_query_new(db, &model);
    corm_query_set(qu, "name", (corm_value_t){.type = CORM_STRING, .v.s = "updated"});
    corm_query_where(qu, "id = 1");
    int aff = -1;
    assert(corm_update(qu, &aff) == CORM_OK);
    assert(aff == 0);
    corm_query_unscoped(qu);
    assert(corm_update(qu, &aff) == CORM_OK);
    assert(aff == 1);
    corm_query_free(qu);

    corm_close(db);
    printf("test_update_soft_delete_filter_and_batch_datetime PASSED\n");
}

int
main(void)
{
    test_soft_delete();
    test_update_soft_delete_filter_and_batch_datetime();
    return 0;
}
