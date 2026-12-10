#include "corm_pub.h"
#include <assert.h>
#include <math.h>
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

int
main(void)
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
        return 1;
    }
    assert(corm_ping(db) == CORM_OK);

    /* Clean previous runs idempotently */
    corm_query_t* cleanup_q = corm_query_new(db, &mongo_item_model);
    corm_query_unscoped(cleanup_q);
    assert(corm_delete(cleanup_q, NULL) == CORM_OK);
    corm_query_free(cleanup_q);

    corm_model_t* models[1] = {&mongo_item_model};
    assert(corm_auto_migrate(db, models, 1) == CORM_OK);

    /* Raw SQL should cleanly return CORM_ERR_UNSUPPORTED */
    assert(corm_exec(db, "SELECT 1") == CORM_ERR_UNSUPPORTED);
    assert(corm_raw(db, "SELECT 1", NULL) == CORM_ERR_UNSUPPORTED);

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
    assert(res != NULL && res->row_count == 2);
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
    printf("MongoDB integration verification passed (all checks OK)\n");
    return 0;
}
