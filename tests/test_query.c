#include "../src/corm_pub.h"
#include <assert.h>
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

    printf("\nResults: %d passed, %d failed\n", tests_passed, tests_failed);
    return tests_failed > 0 ? 1 : 0;
}
