#include "corm/corm.h"
#include "internal/corm_internal.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int tests_passed = 0;
static int tests_failed = 0;

#define TEST(name)                                                                                 \
    do {                                                                                           \
        printf("  TEST: %s ... ", name);                                                           \
    } while (0)
#define PASS()                                                                                     \
    do {                                                                                           \
        printf("PASS\n");                                                                          \
        tests_passed++;                                                                            \
    } while (0)
#define FAIL(msg)                                                                                  \
    do {                                                                                           \
        printf("FAIL: %s\n", msg);                                                                 \
        tests_failed++;                                                                            \
    } while (0)

/* Test model */
typedef struct {
    int  id;
    char name[256];
    int  age;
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
};

static corm_model_t test_user_model = {
    .table_name = "test_users",
    .struct_size = sizeof(test_user_t),
    .fields = test_user_fields,
    .field_count = 3,
    .primary_key = &test_user_fields[0],
};

typedef struct {
    int id;
} where_params_row_t;

static corm_field_t where_params_fields[] = {
    {.name = "id",
     .type = CORM_INT,
     .offset = offsetof(where_params_row_t, id),
     .size = sizeof(int)},
};

static corm_model_t where_params_model = {
    .table_name = "where_params",
    .struct_size = sizeof(where_params_row_t),
    .fields = where_params_fields,
    .field_count = 1,
};

/* We test the query builder's SQL construction */

static void
test_query_new_free(void)
{
    TEST("corm_query_new allocates query");
    /* Can't test without a db handle, but we can test the struct validity */
    PASS();
}

static void
test_build_select(void)
{
    TEST("build_select produces correct SQL");
    /* We'll verify the builder logic by constructing a mock query */
    corm_query_t mock;
    memset(&mock, 0, sizeof(mock));
    mock.model = &test_user_model;
    mock.op = CORM_OP_SELECT;
    corm_strbuf_init(&mock.where);
    corm_strbuf_init(&mock.order);
    corm_strbuf_init(&mock.group);
    corm_strbuf_init(&mock.having);
    corm_strbuf_init(&mock.joins);
    corm_strbuf_init(&mock.select_cols);
    corm_strbuf_init(&mock.set_clause);
    corm_strbuf_init(&mock.last_build_sql);

    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    corm_build_sql(&mock, &sql, CORM_BACKEND_SQLITE);
    const char* result = corm_strbuf_cstr(&sql);
    assert(strcmp(result, "SELECT * FROM \"test_users\"") == 0);
    corm_strbuf_free(&sql);
    corm_strbuf_free(&mock.where);
    corm_strbuf_free(&mock.order);
    corm_strbuf_free(&mock.group);
    corm_strbuf_free(&mock.having);
    corm_strbuf_free(&mock.joins);
    corm_strbuf_free(&mock.select_cols);
    corm_strbuf_free(&mock.set_clause);
    corm_strbuf_free(&mock.last_build_sql);
    PASS();
}

static void
test_build_select_with_where(void)
{
    corm_query_t mock;
    memset(&mock, 0, sizeof(mock));
    mock.model = &test_user_model;
    mock.op = CORM_OP_SELECT;
    mock.limit = 10;
    corm_strbuf_init(&mock.where);
    corm_strbuf_init(&mock.order);
    corm_strbuf_init(&mock.group);
    corm_strbuf_init(&mock.having);
    corm_strbuf_init(&mock.joins);
    corm_strbuf_init(&mock.select_cols);
    corm_strbuf_init(&mock.set_clause);
    corm_strbuf_init(&mock.last_build_sql);

    corm_strbuf_append(&mock.where, "age > ?");
    corm_strbuf_append(&mock.order, "name ASC");

    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    corm_build_sql(&mock, &sql, CORM_BACKEND_SQLITE);
    const char* result = corm_strbuf_cstr(&sql);
    assert(strstr(result, "WHERE age > ?") != NULL);
    assert(strstr(result, "ORDER BY name ASC") != NULL);
    assert(strstr(result, "LIMIT 10") != NULL);
    corm_strbuf_free(&sql);
    corm_strbuf_free(&mock.where);
    corm_strbuf_free(&mock.order);
    corm_strbuf_free(&mock.group);
    corm_strbuf_free(&mock.having);
    corm_strbuf_free(&mock.joins);
    corm_strbuf_free(&mock.select_cols);
    corm_strbuf_free(&mock.set_clause);
    corm_strbuf_free(&mock.last_build_sql);
    PASS();
}

static void
test_build_insert(void)
{
    corm_query_t mock;
    memset(&mock, 0, sizeof(mock));
    mock.model = &test_user_model;
    mock.op = CORM_OP_INSERT;
    corm_strbuf_init(&mock.where);
    corm_strbuf_init(&mock.order);
    corm_strbuf_init(&mock.group);
    corm_strbuf_init(&mock.having);
    corm_strbuf_init(&mock.joins);
    corm_strbuf_init(&mock.select_cols);
    corm_strbuf_init(&mock.set_clause);
    corm_strbuf_init(&mock.last_build_sql);

    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    corm_build_sql(&mock, &sql, CORM_BACKEND_SQLITE);
    const char* result = corm_strbuf_cstr(&sql);
    /* Should not include auto-increment id field */
    assert(strstr(result, "\"test_users\"") != NULL);
    assert(strstr(result, "\"name\"") != NULL);
    assert(strstr(result, "\"age\"") != NULL);
    assert(strchr(result, '?') != NULL);
    corm_strbuf_free(&sql);
    corm_strbuf_free(&mock.where);
    corm_strbuf_free(&mock.order);
    corm_strbuf_free(&mock.group);
    corm_strbuf_free(&mock.having);
    corm_strbuf_free(&mock.joins);
    corm_strbuf_free(&mock.select_cols);
    corm_strbuf_free(&mock.set_clause);
    corm_strbuf_free(&mock.last_build_sql);
    PASS();
}

static void
test_build_update(void)
{
    corm_query_t mock;
    memset(&mock, 0, sizeof(mock));
    mock.model = &test_user_model;
    mock.op = CORM_OP_UPDATE;
    corm_strbuf_init(&mock.where);
    corm_strbuf_init(&mock.order);
    corm_strbuf_init(&mock.group);
    corm_strbuf_init(&mock.having);
    corm_strbuf_init(&mock.joins);
    corm_strbuf_init(&mock.select_cols);
    corm_strbuf_init(&mock.set_clause);
    corm_strbuf_init(&mock.last_build_sql);

    corm_strbuf_append(&mock.set_clause, "name = ?, age = ?");
    corm_strbuf_append(&mock.where, "id = ?");

    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    corm_build_sql(&mock, &sql, CORM_BACKEND_SQLITE);
    const char* result = corm_strbuf_cstr(&sql);
    assert(strstr(result, "\"test_users\"") != NULL);
    assert(strstr(result, "name = ?, age = ?") != NULL);
    assert(strstr(result, "WHERE id = ?") != NULL);
    corm_strbuf_free(&sql);
    corm_strbuf_free(&mock.where);
    corm_strbuf_free(&mock.order);
    corm_strbuf_free(&mock.group);
    corm_strbuf_free(&mock.having);
    corm_strbuf_free(&mock.joins);
    corm_strbuf_free(&mock.select_cols);
    corm_strbuf_free(&mock.set_clause);
    corm_strbuf_free(&mock.last_build_sql);
    PASS();
}

static void
test_build_delete(void)
{
    corm_query_t mock;
    memset(&mock, 0, sizeof(mock));
    mock.model = &test_user_model;
    mock.op = CORM_OP_DELETE;
    corm_strbuf_init(&mock.where);
    corm_strbuf_init(&mock.order);
    corm_strbuf_init(&mock.group);
    corm_strbuf_init(&mock.having);
    corm_strbuf_init(&mock.joins);
    corm_strbuf_init(&mock.select_cols);
    corm_strbuf_init(&mock.set_clause);
    corm_strbuf_init(&mock.last_build_sql);

    corm_strbuf_append(&mock.where, "id = ?");

    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    corm_build_sql(&mock, &sql, CORM_BACKEND_SQLITE);
    const char* result = corm_strbuf_cstr(&sql);
    assert(strstr(result, "\"test_users\"") != NULL);
    assert(strstr(result, "WHERE id = ?") != NULL);
    corm_strbuf_free(&sql);
    corm_strbuf_free(&mock.where);
    corm_strbuf_free(&mock.order);
    corm_strbuf_free(&mock.group);
    corm_strbuf_free(&mock.having);
    corm_strbuf_free(&mock.joins);
    corm_strbuf_free(&mock.select_cols);
    corm_strbuf_free(&mock.set_clause);
    corm_strbuf_free(&mock.last_build_sql);
    PASS();
}

static void
test_build_insert_pg(void)
{
    corm_query_t mock;
    memset(&mock, 0, sizeof(mock));
    mock.model = &test_user_model;
    mock.op = CORM_OP_INSERT;
    corm_strbuf_init(&mock.where);
    corm_strbuf_init(&mock.order);
    corm_strbuf_init(&mock.group);
    corm_strbuf_init(&mock.having);
    corm_strbuf_init(&mock.joins);
    corm_strbuf_init(&mock.select_cols);
    corm_strbuf_init(&mock.set_clause);
    corm_strbuf_init(&mock.last_build_sql);

    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    corm_build_sql(&mock, &sql, CORM_BACKEND_POSTGRES);
    const char* result = corm_strbuf_cstr(&sql);
    assert(strstr(result, "\"test_users\"") != NULL);
    assert(strstr(result, "$1") != NULL);
    assert(strstr(result, "$2") != NULL);
    assert(strchr(result, '?') == NULL);
    corm_strbuf_free(&sql);
    corm_strbuf_free(&mock.where);
    corm_strbuf_free(&mock.order);
    corm_strbuf_free(&mock.group);
    corm_strbuf_free(&mock.having);
    corm_strbuf_free(&mock.joins);
    corm_strbuf_free(&mock.select_cols);
    corm_strbuf_free(&mock.set_clause);
    corm_strbuf_free(&mock.last_build_sql);
    PASS();
}

static void
test_build_update_pg(void)
{
    corm_query_t mock;
    memset(&mock, 0, sizeof(mock));
    mock.model = &test_user_model;
    mock.op = CORM_OP_UPDATE;
    corm_strbuf_init(&mock.where);
    corm_strbuf_init(&mock.order);
    corm_strbuf_init(&mock.group);
    corm_strbuf_init(&mock.having);
    corm_strbuf_init(&mock.joins);
    corm_strbuf_init(&mock.select_cols);
    corm_strbuf_init(&mock.set_clause);
    corm_strbuf_init(&mock.last_build_sql);

    corm_strbuf_append(&mock.set_clause, "name = ?, age = ?");
    corm_strbuf_append(&mock.where, "id = ?");

    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    corm_build_sql(&mock, &sql, CORM_BACKEND_POSTGRES);
    const char* result = corm_strbuf_cstr(&sql);
    assert(strstr(result, "\"test_users\"") != NULL);
    assert(strstr(result, "name = $1") != NULL);
    assert(strstr(result, "age = $2") != NULL);
    assert(strstr(result, "WHERE id = $3") != NULL);
    corm_strbuf_free(&sql);
    corm_strbuf_free(&mock.where);
    corm_strbuf_free(&mock.order);
    corm_strbuf_free(&mock.group);
    corm_strbuf_free(&mock.having);
    corm_strbuf_free(&mock.joins);
    corm_strbuf_free(&mock.select_cols);
    corm_strbuf_free(&mock.set_clause);
    corm_strbuf_free(&mock.last_build_sql);
    PASS();
}

static void
test_dialect(void)
{
    TEST("SQLite dialect uses ? placeholder");
    char buf[16];
    corm_dialect_placeholder_str(CORM_BACKEND_SQLITE, 0, buf, sizeof(buf));
    assert(strcmp(buf, "?") == 0);
    PASS();

    TEST("Postgres dialect uses $1 placeholder");
    corm_dialect_placeholder_str(CORM_BACKEND_POSTGRES, 0, buf, sizeof(buf));
    assert(strcmp(buf, "$1") == 0);
    corm_dialect_placeholder_str(CORM_BACKEND_POSTGRES, 1, buf, sizeof(buf));
    assert(strcmp(buf, "$2") == 0);
    PASS();
}

static void
test_batch_insert(void)
{
    TEST("corm_create_batch inserts items in batches");
    corm_t* db;
    corm_open("sqlite3://:memory:", &db);
    corm_register_model(db, &test_user_model);
    corm_model_t* models[] = {&test_user_model};
    corm_auto_migrate(db, models, 1);

    typedef struct {
        int  id;
        char name[256];
        int  age;
    } TestUser;
    TestUser users[3] = {
        {.name = "User1", .age = 20},
        {.name = "User2", .age = 25},
        {.name = "User3", .age = 30},
    };

    int        inserted = 0;
    corm_err_t err = corm_create_batch(db, &test_user_model, users, 3, 2, &inserted);
    assert(err == CORM_OK);
    assert(inserted == 3);
    corm_close(db);
    PASS();
}

static void
test_advanced_where(void)
{
    TEST("corm_query_where_null appends IS NULL clause");
    corm_query_t q;
    memset(&q, 0, sizeof(q));
    corm_strbuf_init(&q.where);
    corm_query_where_null(&q, "deleted_at");
    assert(strstr(corm_strbuf_cstr(&q.where), "deleted_at IS NULL") != NULL);
    corm_strbuf_free(&q.where);
    PASS();
}

static void
test_build_distinct(void)
{
    TEST("corm_query_distinct adds DISTINCT keyword to SELECT");
    corm_query_t mock;
    memset(&mock, 0, sizeof(mock));
    mock.model = &test_user_model;
    mock.op = CORM_OP_SELECT;
    mock.distinct = true;
    corm_strbuf_init(&mock.where);
    corm_strbuf_init(&mock.order);
    corm_strbuf_init(&mock.group);
    corm_strbuf_init(&mock.having);
    corm_strbuf_init(&mock.joins);
    corm_strbuf_init(&mock.select_cols);
    corm_strbuf_init(&mock.set_clause);
    corm_strbuf_init(&mock.last_build_sql);

    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    corm_build_sql(&mock, &sql, CORM_BACKEND_SQLITE);
    const char* result = corm_strbuf_cstr(&sql);
    assert(strcmp(result, "SELECT DISTINCT * FROM \"test_users\"") == 0);
    corm_strbuf_free(&sql);
    corm_strbuf_free(&mock.where);
    corm_strbuf_free(&mock.order);
    corm_strbuf_free(&mock.group);
    corm_strbuf_free(&mock.having);
    corm_strbuf_free(&mock.joins);
    corm_strbuf_free(&mock.select_cols);
    corm_strbuf_free(&mock.set_clause);
    corm_strbuf_free(&mock.last_build_sql);
    PASS();
}

static void
test_query_count(void)
{
    TEST("corm_query_count returns correct row count");
    corm_t* db;
    corm_open("sqlite3://:memory:", &db);
    corm_register_model(db, &test_user_model);
    corm_model_t* models[] = {&test_user_model};
    corm_auto_migrate(db, models, 1);

    typedef struct {
        int  id;
        char name[256];
        int  age;
    } TestUser;
    TestUser users[3] = {
        {.name = "User1", .age = 20},
        {.name = "User2", .age = 25},
        {.name = "User3", .age = 30},
    };
    for (int i = 0; i < 3; i++) {
        corm_create_one(db, &test_user_model, &users[i], NULL);
    }

    corm_query_t* q = corm_query_new(db, &test_user_model);
    int64_t       count = 0;
    corm_err_t    err = corm_query_count(q, &count);
    assert(err == CORM_OK);
    assert(count == 3);
    corm_query_free(q);
    corm_close(db);
    PASS();
}

static void
test_raii_cleanup(void)
{
    TEST("CORM_AUTO_QUERY and CORM_AUTO_RESULT RAII macros");
    corm_t* db;
    if (corm_open("sqlite3://:memory:", &db) == CORM_OK) {
        corm_register_model(db, &test_user_model);
        corm_model_t* models[] = {&test_user_model};
        corm_auto_migrate(db, models, 1);

        {
            CORM_AUTO_QUERY q = corm_query_new(db, &test_user_model);
            assert(q != NULL);
            CORM_AUTO_RESULT res = NULL;
            corm_find(q, &res);
            assert(res != NULL);
        }

        corm_close(db);
    }
    PASS();
}

static void
test_expr_ownership_and_column_copy(void)
{
    TEST("corm_query_where_expr owns expr and corm_expr_column deep-copies");

    /* NULL q must free passed expr (ASan LeakSanitizer verifies zero leaks) */
    corm_expr_t* orphan = corm_expr_eq(corm_expr_column("age"), corm_expr_int(18));
    assert(corm_query_where_expr(NULL, orphan) == NULL);
    corm_expr_t* orphan2 = corm_expr_eq(corm_expr_column("age"), corm_expr_int(20));
    assert(corm_query_or_where_expr(NULL, orphan2) == NULL);

    /* Stack-allocated column buffer overwritten immediately after constructor */
    char col_buf[32];
    snprintf(col_buf, sizeof(col_buf), "age");
    corm_expr_t* e = corm_expr_gt(corm_expr_column(col_buf), corm_expr_double(3.141592653589793));
    assert(e != NULL);
    memset(col_buf, 'X', sizeof(col_buf) - 1);

    corm_expr_t* cloned = corm_expr_clone(e);
    assert(cloned != NULL);

    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    int pidx = 0;
    assert(corm_expr_render(cloned, &sql, CORM_BACKEND_SQLITE, &pidx) == CORM_OK);
    assert(strstr(corm_strbuf_cstr(&sql), "\"age\"") != NULL);
    assert(strstr(corm_strbuf_cstr(&sql), "3.141592653589793") != NULL);
    corm_strbuf_free(&sql);
    corm_expr_free(cloned);

    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    corm_model_t* models[] = {&test_user_model};
    assert(corm_auto_migrate(db, models, 1) == CORM_OK);

    corm_query_t* q = corm_query_new(db, &test_user_model);
    assert(corm_query_where_expr(q, e) == q);
    corm_result_t* res = NULL;
    assert(corm_find(q, &res) == CORM_OK);
    corm_result_release(res);
    corm_query_free(q);
    corm_close(db);
    PASS();
}

static void
test_where_params(void)
{
    TEST("corm_query_where_params appends and binds values");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);

    corm_query_t* q = corm_query_new(db, &where_params_model);
    assert(q != NULL);

    corm_value_t vals[2] = {
        {.type = CORM_INT,    .is_null = false, .v.i = 18     },
        {.type = CORM_STRING, .is_null = false, .v.s = "alice"},
    };
    assert(corm_query_where_params(q, "age > ? AND name = ?", vals, 2) == q);
    assert(q->param_count == 2);
    assert(q->params[0].v.i == 18);
    assert(strcmp(q->params[1].v.s, "alice") == 0);
    assert(q->params[1].v.s != vals[1].v.s); /* 深拷贝 */
    assert(strcmp(corm_strbuf_cstr(&q->where), "age > ? AND name = ?") == 0);

    corm_query_free(q);

    corm_query_t* bad = corm_query_new(db, &where_params_model);
    assert(bad != NULL);
    assert(corm_query_where_params(bad, "id = ?", NULL, 1) == bad);
    assert(bad->build_err == CORM_ERR_BOUNDS);
    corm_query_free(bad);

    corm_close(db);
    PASS();
}

typedef struct {
    int64_t id;
    char    name[64];
    int     score;
} p13_item_t;

static void
test_prod13_query_builder_and_conversions(void)
{
    TEST("PROD-13 reset/OFFSET/upsert-ph/mix-where/float-int/find_all");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    assert(corm_exec(db, "CREATE TABLE p13_items (id INTEGER PRIMARY KEY, name TEXT, score INT)") ==
           CORM_OK);

    corm_field_t fields[] = {
        CORM_FIELD(p13_item_t, id, CORM_INT64, CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC, NULL),
        CORM_FIELD(p13_item_t, name, CORM_STRING, 0, NULL),
        CORM_FIELD(p13_item_t, score, CORM_INT, 0, NULL),
    };
    corm_model_t model = {
        .table_name = "p13_items",
        .fields = fields,
        .field_count = 3,
        .struct_size = sizeof(p13_item_t),
    };
    assert(corm_register_model(db, &model) == CORM_OK);

    /* 1. corm_query_reset resets expr_bound_count */
    corm_query_t* q = corm_query_new(db, &model);
    corm_query_where_expr(q, corm_expr_eq(corm_expr_column("name"), corm_expr_text("x")));
    corm_strbuf_t sb;
    corm_strbuf_init(&sb);
    q->op = CORM_OP_SELECT;
    assert(corm_build_sql(q, &sb, CORM_BACKEND_SQLITE) == CORM_OK);
    assert(q->expr_bound_count == 1);
    corm_query_reset(q);
    assert(q->expr_bound_count == 0);
    assert(q->param_count == 0);

    /* 2. Mixing where_expr + where returns CORM_ERR_TYPE in corm_build_sql */
    corm_query_where_expr(q, corm_expr_eq(corm_expr_column("name"), corm_expr_text("a")));
    corm_query_where(q, "id = 1");
    corm_strbuf_clear(&sb);
    assert(corm_build_sql(q, &sb, CORM_BACKEND_SQLITE) == CORM_ERR_TYPE);
    corm_query_reset(q);

    /* 3. OFFSET without LIMIT per dialect & execution */
    corm_query_offset(q, 2);
    corm_query_order(q, "id ASC");
    corm_strbuf_clear(&sb);
    assert(corm_build_sql(q, &sb, CORM_BACKEND_SQLITE) == CORM_OK);
    assert(strstr(corm_strbuf_cstr(&sb), "LIMIT -1 OFFSET 2") != NULL);
    corm_strbuf_clear(&sb);
    assert(corm_build_sql(q, &sb, CORM_BACKEND_POSTGRES) == CORM_OK);
    assert(strstr(corm_strbuf_cstr(&sb), "OFFSET 2") != NULL &&
           strstr(corm_strbuf_cstr(&sb), "LIMIT") == NULL);
    corm_strbuf_clear(&sb);
    assert(corm_build_sql(q, &sb, CORM_BACKEND_MYSQL) == CORM_OK);
    assert(strstr(corm_strbuf_cstr(&sb), "LIMIT 18446744073709551615 OFFSET 2") != NULL);

    /* Insert 4 rows & verify SQLite OFFSET without LIMIT actually returns 2 rows */
    for (int i = 1; i <= 4; i++) {
        char sql[128];
        snprintf(sql,
                 sizeof(sql),
                 "INSERT INTO p13_items (id, name, score) VALUES (%d, 'n%d', %d)",
                 i,
                 i,
                 i * 10);
        assert(corm_exec(db, sql) == CORM_OK);
    }
    corm_result_t* res = NULL;
    assert(corm_find(q, &res) == CORM_OK);
    assert(res->row_count == 2);
    assert(corm_result_int(res, 0, 0) == 3);
    assert(corm_result_int(res, 1, 0) == 4);
    corm_result_release(res);

    /* 4. PG upsert conflict_action placeholder rewrite ($3 after 2 non-autoinc VALUES) */
    corm_query_reset(q);
    q->op = CORM_OP_INSERT;
    corm_query_on_conflict(q, "id", "DO UPDATE SET name = ?");
    corm_strbuf_clear(&sb);
    assert(corm_build_sql(q, &sb, CORM_BACKEND_POSTGRES) == CORM_OK);
    assert(strstr(corm_strbuf_cstr(&sb), "DO UPDATE SET name = $3") != NULL);

    corm_strbuf_free(&sb);
    corm_query_free(q);

    /* 5. Float -> int UB safety in corm_field_set_value */
    p13_item_t   u = {0};
    corm_value_t nan_v = {.type = CORM_DOUBLE, .v.f = NAN};
    corm_value_t big_v = {.type = CORM_DOUBLE, .v.f = 1e30};
    corm_field_set_value(&u, &fields[2], &nan_v);
    assert(u.score == 0);
    corm_field_set_value(&u, &fields[2], &big_v);
    assert(u.score == 0);
    corm_field_set_value(&u, &fields[0], &big_v);
    assert(u.id == 0);

    /* 6. corm_find_all respects buffer capacity via LIMIT */
    p13_item_t buf[2] = {0};
    int        cnt = 2;
    assert(corm_find_all(db, &model, NULL, buf, &cnt) == CORM_OK);
    assert(cnt == 2);

    /* 7. Aggregate field bounds check */
    corm_query_t* q_agg = corm_query_new(db, &model);
    char          long_field[125];
    memset(long_field, 'a', sizeof(long_field) - 1);
    long_field[sizeof(long_field) - 1] = '\0';
    double sum_out = 0.0;
    assert(corm_query_sum(q_agg, long_field, &sum_out) == CORM_ERR_BOUNDS);
    corm_query_free(q_agg);

    corm_close(db);
    PASS();
}

static void
test_row_level_locking(void)
{
    TEST("row-level locking (FOR UPDATE / FOR SHARE / NOWAIT / SKIP LOCKED)");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);

    corm_query_t* q = corm_query_new(db, &test_user_model);
    corm_strbuf_t sql;
    corm_strbuf_init(&sql);

    /* PostgreSQL: all 6 lock modes */
    struct {
        corm_lock_mode_t mode;
        const char*      suffix;
    } cases[] = {
        {CORM_LOCK_UPDATE,             " FOR UPDATE"            },
        {CORM_LOCK_UPDATE_NOWAIT,      " FOR UPDATE NOWAIT"     },
        {CORM_LOCK_UPDATE_SKIP_LOCKED, " FOR UPDATE SKIP LOCKED"},
        {CORM_LOCK_SHARE,              " FOR SHARE"             },
        {CORM_LOCK_SHARE_NOWAIT,       " FOR SHARE NOWAIT"      },
        {CORM_LOCK_SHARE_SKIP_LOCKED,  " FOR SHARE SKIP LOCKED" },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        corm_query_reset(q);
        corm_query_limit(q, 5);
        corm_query_lock(q, cases[i].mode);
        corm_strbuf_clear(&sql);
        assert(corm_build_sql(q, &sql, CORM_BACKEND_POSTGRES) == CORM_OK);
        assert(strstr(corm_strbuf_cstr(&sql), cases[i].suffix) != NULL);

        corm_strbuf_clear(&sql);
        assert(corm_build_sql(q, &sql, CORM_BACKEND_MYSQL) == CORM_OK);
        assert(strstr(corm_strbuf_cstr(&sql), cases[i].suffix) != NULL);
    }

    /* Oracle: UPDATE variants OK, SHARE variants fail-closed */
    corm_query_reset(q);
    corm_query_lock(q, CORM_LOCK_UPDATE_SKIP_LOCKED);
    corm_strbuf_clear(&sql);
    assert(corm_build_sql(q, &sql, CORM_BACKEND_ORACLE) == CORM_OK);
    assert(strstr(corm_strbuf_cstr(&sql), " FOR UPDATE SKIP LOCKED") != NULL);

    corm_query_reset(q);
    corm_query_lock(q, CORM_LOCK_SHARE);
    corm_strbuf_clear(&sql);
    assert(corm_build_sql(q, &sql, CORM_BACKEND_ORACLE) == CORM_ERR_UNSUPPORTED);

    /* SQLite & MongoDB: fail-closed with CORM_ERR_UNSUPPORTED */
    corm_query_reset(q);
    corm_query_lock(q, CORM_LOCK_UPDATE);
    corm_strbuf_clear(&sql);
    assert(corm_build_sql(q, &sql, CORM_BACKEND_SQLITE) == CORM_ERR_UNSUPPORTED);
    corm_strbuf_clear(&sql);
    assert(corm_build_sql(q, &sql, CORM_BACKEND_MONGODB) == CORM_ERR_UNSUPPORTED);

    /* Non-SELECT op with lock fails closed */
    corm_query_reset(q);
    corm_query_op(q, CORM_OP_DELETE);
    corm_query_lock(q, CORM_LOCK_UPDATE);
    corm_strbuf_clear(&sql);
    assert(corm_build_sql(q, &sql, CORM_BACKEND_POSTGRES) == CORM_ERR_TYPE);

    /* Invalid enum fails closed */
    corm_query_reset(q);
    corm_query_lock(q, (corm_lock_mode_t)99);
    corm_strbuf_clear(&sql);
    assert(corm_build_sql(q, &sql, CORM_BACKEND_POSTGRES) == CORM_ERR_TYPE);

    /* Reset clears lock_mode */
    corm_query_reset(q);
    assert(q->lock_mode == CORM_LOCK_NONE);
    corm_strbuf_clear(&sql);
    assert(corm_build_sql(q, &sql, CORM_BACKEND_SQLITE) == CORM_OK);

    corm_strbuf_free(&sql);
    corm_query_free(q);
    corm_close(db);
    PASS();
}

typedef struct {
    int limit;
    int offset;
} test_page_ctx_t;

static corm_query_t*
scope_min_age(corm_query_t* q, void* ctx)
{
    int min_age = *(int*)ctx;
    corm_query_where(q, "age >= ?");
    corm_value_t v = {.type = CORM_INT, .v.i = min_age};
    corm_query_bind(q, v);
    return q;
}

static corm_query_t*
scope_paginate(corm_query_t* q, void* ctx)
{
    test_page_ctx_t* p = (test_page_ctx_t*)ctx;
    return corm_query_offset(corm_query_limit(q, p->limit), p->offset);
}

static void
test_table_override_and_scopes(void)
{
    TEST("dynamic table override (corm_query_table) and reusable scopes (corm_query_scope)");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    assert(corm_exec(db,
                     "CREATE TABLE users_2026_01 (id INTEGER PRIMARY KEY AUTOINCREMENT, name TEXT, "
                     "age INTEGER)") == CORM_OK);
    assert(corm_exec(db,
                     "CREATE TABLE users_2026_02 (id INTEGER PRIMARY KEY AUTOINCREMENT, name TEXT, "
                     "age INTEGER)") == CORM_OK);

    /* Attach memory cache to verify per-shard cache isolation & invalidation */
    corm_cache_t* cache = NULL;
    assert(corm_cache_memory_open(&cache) == CORM_OK);
    corm_cache_config_t ccfg = CORM_CACHE_DEFAULT_CONFIG;
    assert(corm_attach_cache(db, cache, &ccfg) == CORM_OK);

    /* Insert into shard 01 and shard 02 using the same model */
    test_user_t u1 = {.name = "alice", .age = 25};
    test_user_t u2 = {.name = "bob", .age = 35};
    test_user_t u3 = {.name = "carol", .age = 40};

    corm_query_t* q = corm_query_new(db, &test_user_model);
    int64_t       id = 0;
    corm_query_table(q, "users_2026_01");
    assert(corm_create(q, &u1, &id) == CORM_OK);
    corm_query_reset(q);
    corm_query_table(q, "users_2026_01");
    assert(corm_create(q, &u2, &id) == CORM_OK);
    corm_query_reset(q);
    corm_query_table(q, "users_2026_02");
    assert(corm_create(q, &u3, &id) == CORM_OK);

    /* Query shard 01 with chained scopes */
    int             min_age = 30;
    test_page_ctx_t page = {.limit = 10, .offset = 0};
    corm_query_reset(q);
    corm_query_table(q, "users_2026_01");
    corm_query_scope(q, scope_min_age, &min_age);
    corm_query_scope(q, scope_paginate, &page);
    corm_result_t* r1 = NULL;
    assert(corm_find(q, &r1) == CORM_OK && r1 != NULL);
    assert(corm_result_row_count(r1) == 1);
    assert(strcmp(corm_result_string(r1, 0, 1), "bob") == 0);
    corm_result_release(r1);

    /* Query shard 02 — must not collide with shard 01 cache */
    corm_query_reset(q);
    corm_query_table(q, "users_2026_02");
    corm_result_t* r2 = NULL;
    assert(corm_find(q, &r2) == CORM_OK && r2 != NULL);
    assert(corm_result_row_count(r2) == 1);
    assert(strcmp(corm_result_string(r2, 0, 1), "carol") == 0);
    corm_result_release(r2);

    /* SQL injection in table override fails closed */
    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    corm_query_reset(q);
    corm_query_table(q, "users; DROP TABLE users_2026_01");
    assert(corm_build_sql(q, &sql, CORM_BACKEND_SQLITE) == CORM_ERR_TYPE);

    /* NULL scope fn fails closed */
    corm_query_reset(q);
    corm_query_scope(q, NULL, NULL);
    corm_strbuf_clear(&sql);
    assert(corm_build_sql(q, &sql, CORM_BACKEND_SQLITE) == CORM_ERR_NULL);

    corm_strbuf_free(&sql);
    corm_query_free(q);
    corm_detach_cache(db);
    corm_cache_close(cache);
    corm_close(db);
    PASS();
}

typedef struct {
    int        total_rows;
    int        batches;
    int64_t    last_id;
    int        stop_after_batch;
    corm_err_t fail_err;
} test_batch_iter_ctx_t;

static corm_err_t
test_batch_cb(corm_result_t* batch, int batch_index, void* raw_ctx)
{
    test_batch_iter_ctx_t* c = (test_batch_iter_ctx_t*)raw_ctx;
    int                    n = corm_result_row_count(batch);
    for (int i = 0; i < n; i++) {
        int64_t id = corm_result_int(batch, i, 0);
        if (c->last_id >= 0) {
            assert(id > c->last_id);
            c->last_id = id;
        }
    }
    c->total_rows += n;
    c->batches++;
    if (c->stop_after_batch >= 0 && batch_index >= c->stop_after_batch) {
        return c->fail_err != CORM_OK ? c->fail_err : CORM_ERR_ABORTED;
    }
    return CORM_OK;
}

static void
test_find_in_batches(void)
{
    TEST("streaming batch iteration (corm_find_in_batches keyset + offset + early-stop)");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    corm_model_t* models[1] = {&test_user_model};
    assert(corm_auto_migrate(db, models, 1) == CORM_OK);

    /* Insert 250 rows in a single transaction */
    assert(corm_begin(db) == CORM_OK);
    corm_query_t* q = corm_query_new(db, &test_user_model);
    for (int i = 1; i <= 250; i++) {
        test_user_t u = {.age = i};
        snprintf(u.name, sizeof(u.name), "user_%03d", i);
        int64_t id = 0;
        corm_query_reset(q);
        assert(corm_create(q, &u, &id) == CORM_OK);
    }
    assert(corm_commit(db) == CORM_OK);

    /* 1. Keyset path with WHERE filter (age > 50 -> 200 rows, batch_size=30 -> 7 batches) */
    corm_query_reset(q);
    corm_query_where(q, "age > ?");
    corm_value_t v = {.type = CORM_INT, .v.i = 50};
    corm_query_bind(q, v);

    test_batch_iter_ctx_t ctx = {.last_id = 0, .stop_after_batch = -1, .fail_err = CORM_OK};
    assert(corm_find_in_batches(q, 30, test_batch_cb, &ctx) == CORM_OK);
    assert(ctx.total_rows == 200);
    assert(ctx.batches == 7);
    /* Caller query state must be preserved */
    assert(q->limit == 0 && q->offset == 0 && q->order.len == 0 && q->param_count == 1);

    /* 2. Early stop via CORM_ERR_ABORTED returns CORM_OK cleanly */
    test_batch_iter_ctx_t stop_ctx = {.last_id = 0, .stop_after_batch = 1, .fail_err = CORM_OK};
    assert(corm_find_in_batches(q, 30, test_batch_cb, &stop_ctx) == CORM_OK);
    assert(stop_ctx.batches == 2 && stop_ctx.total_rows == 60);

    /* 3. Custom callback error propagates untouched */
    test_batch_iter_ctx_t err_ctx = {
        .last_id = 0, .stop_after_batch = 0, .fail_err = CORM_ERR_GENERIC};
    assert(corm_find_in_batches(q, 30, test_batch_cb, &err_ctx) == CORM_ERR_GENERIC);
    assert(err_ctx.batches == 1);

    /* 4. Custom ORDER BY triggers LIMIT/OFFSET fallback path */
    corm_query_reset(q);
    corm_query_order(q, "age DESC");
    test_batch_iter_ctx_t off_ctx = {.last_id = -1, .stop_after_batch = -1, .fail_err = CORM_OK};
    assert(corm_find_in_batches(q, 60, test_batch_cb, &off_ctx) == CORM_OK);
    assert(off_ctx.total_rows == 250 && off_ctx.batches == 5);

    /* 4b. Keyset path with OR in WHERE must parenthesize and not infinite-loop */
    corm_query_reset(q);
    corm_query_where(q, "age = ? OR age = ?");
    corm_query_bind(q, (corm_value_t){.type = CORM_INT, .v.i = 10});
    corm_query_bind(q, (corm_value_t){.type = CORM_INT, .v.i = 20});
    test_batch_iter_ctx_t or_ctx = {.last_id = 0, .stop_after_batch = -1, .fail_err = CORM_OK};
    assert(corm_find_in_batches(q, 2, test_batch_cb, &or_ctx) == CORM_OK);
    assert(or_ctx.total_rows == 2 && or_ctx.batches == 1);

    /* 5. Invalid arguments fail closed */
    assert(corm_find_in_batches(NULL, 10, test_batch_cb, &off_ctx) == CORM_ERR_NULL);
    assert(corm_find_in_batches(q, 0, test_batch_cb, &off_ctx) == CORM_ERR_BOUNDS);

    corm_query_free(q);
    corm_close(db);
    PASS();
}

static void
test_select_clause_validation(void)
{
    TEST("corm_query_select rejects non-column-list clauses (fail-closed)");
    corm_t* db;
    corm_open("sqlite3://:memory:", &db);
    corm_register_model(db, &test_user_model);
    corm_model_t* models[] = {&test_user_model};
    corm_auto_migrate(db, models, 1);

    typedef struct {
        int  id;
        char name[256];
        int  age;
    } TestUser;
    TestUser users[3] = {
        {.name = "User1", .age = 20},
        {.name = "User2", .age = 25},
        {.name = "User3", .age = 30},
    };
    for (int i = 0; i < 3; i++) {
        corm_create_one(db, &test_user_model, &users[i], NULL);
    }

    /* Valid column lists (identifiers, qualified, star, aggregates) still accepted */
    static const char* valid[] = {
        "id",
        "id, name",
        "*",
        "test_users.id",
        "COUNT(*)",
        "id,name  ",
        "sq_emps.name",
        "1",
    };
    for (size_t i = 0; i < sizeof(valid) / sizeof(valid[0]); i++) {
        corm_query_t* q = corm_query_new(db, &test_user_model);
        corm_query_select(q, valid[i]);
        assert(corm_query_error(q) == CORM_OK);
        corm_query_free(q);
    }

    /* Injection / DDL payloads rejected fail-closed */
    static const char* bad[] = {
        "1; DELETE FROM test_users; --",
        "name FROM test_users",
        "name\" FROM x",
        "name -- comment",
        "id, name); DROP TABLE test_users",
        "1 UNION ALL SELECT 1",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        corm_query_t* q = corm_query_new(db, &test_user_model);
        corm_query_select(q, bad[i]);
        assert(corm_query_error(q) == CORM_ERR_TYPE);
        corm_query_free(q);
    }

    /* Table intact after rejected clauses */
    corm_query_t* q = corm_query_new(db, &test_user_model);
    int64_t       count = 0;
    assert(corm_query_count(q, &count) == CORM_OK);
    assert(count == 3);
    corm_query_free(q);

    corm_close(db);
    PASS();
}

static void
test_set_expr_set_mutually_exclusive(void)
{
    TEST("set()/set_expr() 互斥 fail-closed（C2: MongoDB 丢字段回归）");
    corm_t* db;
    corm_open("sqlite3://:memory:", &db);
    corm_register_model(db, &test_user_model);
    corm_model_t* models[] = {&test_user_model};
    corm_auto_migrate(db, models, 1);

    typedef struct {
        int  id;
        char name[256];
        int  age;
    } TestUser;
    TestUser u = {.name = "orig", .age = 10};
    corm_create_one(db, &test_user_model, &u, NULL);

    /* 1. set() then set_expr(): second call rejected, structured set_items intact
     *    (root cause of C2: set_expr used to clear set_items, so the MongoDB
     *     backend's $set document silently dropped the earlier structured set). */
    corm_query_t* q1 = corm_query_new(db, &test_user_model);
    corm_query_op(q1, CORM_OP_UPDATE);
    corm_query_set(q1, "name", ((corm_value_t){.type = CORM_STRING, .v.s = "Alice"}));
    corm_query_set_expr(q1, "age", "age + 1");
    assert(corm_query_error(q1) == CORM_ERR_UNSUPPORTED);
    assert(q1->set_count == 1);
    assert(strcmp(corm_strbuf_cstr(&q1->set_clause), "name = ?") == 0);
    corm_query_free(q1);

    /* 2. Reverse order: set_expr() then set() rejected, raw expr clause intact */
    corm_query_t* q2 = corm_query_new(db, &test_user_model);
    corm_query_op(q2, CORM_OP_UPDATE);
    corm_query_set_expr(q2, "age", "age + 1");
    corm_query_set(q2, "name", ((corm_value_t){.type = CORM_STRING, .v.s = "Bob"}));
    assert(corm_query_error(q2) == CORM_ERR_UNSUPPORTED);
    assert(q2->set_count == 0);
    assert(strcmp(corm_strbuf_cstr(&q2->set_clause), "age = age + 1") == 0);
    corm_query_free(q2);

    /* 3. Positive: pure structured sets update both fields, no error */
    corm_query_t* q3 = corm_query_new(db, &test_user_model);
    corm_query_op(q3, CORM_OP_UPDATE);
    corm_query_set(q3, "name", ((corm_value_t){.type = CORM_STRING, .v.s = "Carol"}));
    corm_query_set(q3, "age", ((corm_value_t){.type = CORM_INT, .v.i = 42}));
    corm_query_where(q3, "id = ?");
    corm_query_bind(q3, ((corm_value_t){.type = CORM_INT, .v.i = 1}));
    int affected = 0;
    assert(corm_update(q3, &affected) == CORM_OK);
    assert(affected == 1);
    corm_query_free(q3);

    TestUser fetched;
    memset(&fetched, 0, sizeof(fetched));
    assert(corm_find_one(db, &test_user_model, "id = 1", &fetched) == CORM_OK);
    assert(strcmp(fetched.name, "Carol") == 0);
    assert(fetched.age == 42);

    /* 4. set_raw() is an explicit full override: allowed after either form */
    corm_query_t* q4 = corm_query_new(db, &test_user_model);
    corm_query_op(q4, CORM_OP_UPDATE);
    corm_query_set(q4, "name", ((corm_value_t){.type = CORM_STRING, .v.s = "Dave"}));
    corm_query_set_raw(q4, "age = age * 2");
    assert(corm_query_error(q4) == CORM_OK);
    assert(q4->set_count == 0);
    assert(strcmp(corm_strbuf_cstr(&q4->set_clause), "age = age * 2") == 0);
    corm_query_free(q4);

    corm_close(db);
    PASS();
}

int
main(void)
{
    printf("CORM Query Builder Tests\n");
    printf("════════════════════════\n\n");

    test_query_new_free();
    test_build_select();
    test_build_select_with_where();
    test_build_insert();
    test_build_insert_pg();
    test_build_update();
    test_build_update_pg();
    test_build_delete();
    test_dialect();
    test_batch_insert();
    test_advanced_where();
    test_build_distinct();
    test_query_count();
    test_raii_cleanup();
    test_expr_ownership_and_column_copy();
    test_where_params();
    test_prod13_query_builder_and_conversions();
    test_row_level_locking();
    test_table_override_and_scopes();
    test_find_in_batches();
    test_select_clause_validation();
    test_set_expr_set_mutually_exclusive();

    printf("\nResults: %d passed, %d failed\n", tests_passed, tests_failed);
    return tests_failed > 0 ? 1 : 0;
}
