#include "corm/corm.h"
#include <assert.h>
#include <stdio.h>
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

/* Test model for upsert */
typedef struct {
    int   id;
    char  name[256];
    int   age;
    float score;
} upsert_user_t;

static corm_field_t upsert_user_fields[] = {
    {.name = "id",
     .type = CORM_INT,
     .offset = offsetof(upsert_user_t, id),
     .size = sizeof(int),
     .flags = CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC},
    {.name = "name",
     .type = CORM_STRING,
     .offset = offsetof(upsert_user_t, name),
     .size = 256,
     .flags = CORM_FLAG_NOT_NULL | CORM_FLAG_UNIQUE},
    {.name = "age", .type = CORM_INT, .offset = offsetof(upsert_user_t, age), .size = sizeof(int)},
    {.name = "score",
     .type = CORM_FLOAT,
     .offset = offsetof(upsert_user_t, score),
     .size = sizeof(float)},
};

static corm_model_t upsert_user_model = {
    .table_name = "upsert_users",
    .struct_size = sizeof(upsert_user_t),
    .fields = upsert_user_fields,
    .field_count = 4,
    .primary_key = &upsert_user_fields[0],
};

/* ── Unit: SQL Generation Tests ── */

static void
test_build_sqlite_upsert(void)
{
    TEST("SQLite: ON CONFLICT DO NOTHING");
    corm_query_t* q = corm_query_new(NULL, &upsert_user_model);
    assert(q != NULL);
    corm_query_op(q, CORM_OP_INSERT);
    corm_query_on_conflict(q, "name", "DO NOTHING");

    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    assert(corm_build_sql(q, &sql, CORM_BACKEND_SQLITE) == CORM_OK);
    const char* result = corm_strbuf_cstr(&sql);
    assert(strstr(result, "ON CONFLICT(name) DO NOTHING") != NULL);
    corm_strbuf_free(&sql);
    corm_query_free(q);
    PASS();
}

static void
test_build_sqlite_upsert_update(void)
{
    TEST("SQLite: ON CONFLICT DO UPDATE SET");
    corm_query_t* q = corm_query_new(NULL, &upsert_user_model);
    assert(q != NULL);
    corm_query_op(q, CORM_OP_INSERT);
    corm_query_on_conflict(q, "name", "DO UPDATE SET age=excluded.age, score=excluded.score");

    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    assert(corm_build_sql(q, &sql, CORM_BACKEND_SQLITE) == CORM_OK);
    const char* result = corm_strbuf_cstr(&sql);
    assert(strstr(result, "ON CONFLICT(name)") != NULL);
    assert(strstr(result, "DO UPDATE SET age=excluded.age") != NULL);
    corm_strbuf_free(&sql);
    corm_query_free(q);
    PASS();
}

static void
test_build_pg_upsert(void)
{
    TEST("PostgreSQL: ON CONFLICT DO UPDATE SET (with $N placeholders)");
    corm_query_t* q = corm_query_new(NULL, &upsert_user_model);
    assert(q != NULL);
    corm_query_op(q, CORM_OP_INSERT);
    corm_query_on_conflict(q, "name", "DO UPDATE SET age=excluded.age, score=excluded.score");

    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    assert(corm_build_sql(q, &sql, CORM_BACKEND_POSTGRES) == CORM_OK);
    const char* result = corm_strbuf_cstr(&sql);
    assert(strstr(result, "ON CONFLICT(name)") != NULL);
    assert(strstr(result, "DO UPDATE SET age=excluded.age") != NULL);
    /* PG uses $N placeholders in the VALUES clause */
    assert(strchr(result, '$') != NULL);
    assert(strchr(result, '?') == NULL);
    corm_strbuf_free(&sql);
    corm_query_free(q);
    PASS();
}

static void
test_build_mysql_upsert(void)
{
    TEST("MySQL: ON DUPLICATE KEY UPDATE");
    corm_query_t* q = corm_query_new(NULL, &upsert_user_model);
    assert(q != NULL);
    corm_query_op(q, CORM_OP_INSERT);
    corm_query_on_conflict(q, "name", "age=VALUES(age), score=VALUES(score)");

    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    assert(corm_build_sql(q, &sql, CORM_BACKEND_MYSQL) == CORM_OK);
    const char* result = corm_strbuf_cstr(&sql);
    assert(strstr(result, "ON DUPLICATE KEY UPDATE") != NULL);
    assert(strstr(result, "age=VALUES(age)") != NULL);
    /* MySQL should NOT have ON CONFLICT syntax */
    assert(strstr(result, "ON CONFLICT") == NULL);
    corm_strbuf_free(&sql);
    corm_query_free(q);
    PASS();
}

static void
test_build_oracle_upsert(void)
{
    TEST("Oracle: MERGE INTO (DO NOTHING & DO UPDATE SET)");
    corm_query_t* q = corm_query_new(NULL, &upsert_user_model);
    assert(q != NULL);
    corm_query_op(q, CORM_OP_INSERT);
    corm_query_on_conflict(q, "name", "DO NOTHING");

    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    assert(corm_build_sql(q, &sql, CORM_BACKEND_ORACLE) == CORM_OK);
    const char* res_nothing = corm_strbuf_cstr(&sql);
    assert(strstr(res_nothing, "MERGE INTO \"upsert_users\" tgt") != NULL);
    assert(strstr(res_nothing, "FROM DUAL) src ON (tgt.\"name\" = src.\"name\")") != NULL);
    assert(strstr(res_nothing, "WHEN MATCHED") == NULL);
    assert(strstr(res_nothing, "WHEN NOT MATCHED THEN INSERT") != NULL);
    assert(strstr(res_nothing, ":1 AS \"name\"") != NULL);
    corm_strbuf_free(&sql);

    corm_query_on_conflict(q, "name", "DO UPDATE SET age=excluded.age, score=excluded.score");
    corm_strbuf_init(&sql);
    assert(corm_build_sql(q, &sql, CORM_BACKEND_ORACLE) == CORM_OK);
    const char* res_upd = corm_strbuf_cstr(&sql);
    assert(strstr(res_upd,
                  "WHEN MATCHED THEN UPDATE SET \"age\"=src.\"age\", \"score\"=src.\"score\"") !=
           NULL);
    assert(strstr(res_upd, "WHEN NOT MATCHED THEN INSERT") != NULL);
    corm_strbuf_free(&sql);
    corm_query_free(q);
    PASS();
}

static void
test_build_no_upsert(void)
{
    TEST("No ON CONFLICT clause when not configured");
    corm_query_t* q = corm_query_new(NULL, &upsert_user_model);
    assert(q != NULL);
    corm_query_op(q, CORM_OP_INSERT);

    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    assert(corm_build_sql(q, &sql, CORM_BACKEND_SQLITE) == CORM_OK);
    const char* result = corm_strbuf_cstr(&sql);
    assert(strstr(result, "ON CONFLICT") == NULL);
    assert(strstr(result, "ON DUPLICATE KEY") == NULL);
    corm_strbuf_free(&sql);
    corm_query_free(q);
    PASS();
}

/* ── Integration: Live SQLite Upsert Tests ── */

static void
test_upsert_do_nothing(void)
{
    TEST("INSERT with ON CONFLICT DO NOTHING (no error on duplicate)");
    corm_t*    db;
    corm_err_t err = corm_open("sqlite3://:memory:", &db);
    assert(err == CORM_OK);

    corm_register_model(db, &upsert_user_model);
    corm_model_t* models[] = {&upsert_user_model};
    corm_auto_migrate(db, models, 1);

    /* First insert */
    upsert_user_t u = {.name = "Alice", .age = 30, .score = 95.5f};
    corm_create_one(db, &upsert_user_model, &u, NULL);

    /* Now try upsert with DO NOTHING */
    corm_query_t* q = corm_query_new(db, &upsert_user_model);
    corm_query_on_conflict(q, "name", "DO NOTHING");
    upsert_user_t u2 = {.name = "Alice", .age = 35, .score = 99.0f};
    int64_t       inserted = 0;
    err = corm_create(q, &u2, &inserted);
    assert(err == CORM_OK);
    corm_query_free(q);

    /* Verify only one row exists (the original) */
    int count = 0;
    corm_count(db, &upsert_user_model, NULL, &count);
    assert(count == 1);

    corm_close(db);
    PASS();
}

static void
test_upsert_do_update(void)
{
    TEST("INSERT with ON CONFLICT DO UPDATE SET (updates existing row)");
    corm_t*    db;
    corm_err_t err = corm_open("sqlite3://:memory:", &db);
    assert(err == CORM_OK);

    corm_register_model(db, &upsert_user_model);
    corm_model_t* models[] = {&upsert_user_model};
    corm_auto_migrate(db, models, 1);

    /* First insert */
    upsert_user_t u = {.name = "Bob", .age = 25, .score = 88.0f};
    corm_create_one(db, &upsert_user_model, &u, NULL);

    /* Upsert: update age and score on conflict */
    corm_query_t* q = corm_query_new(db, &upsert_user_model);
    corm_query_on_conflict(q, "name", "DO UPDATE SET age=excluded.age, score=excluded.score");
    upsert_user_t u2 = {.name = "Bob", .age = 26, .score = 92.5f};
    int64_t       inserted = 0;
    err = corm_create(q, &u2, &inserted);
    assert(err == CORM_OK);
    corm_query_free(q);

    /* Verify only one row exists with updated values */
    int count = 0;
    corm_count(db, &upsert_user_model, NULL, &count);
    assert(count == 1);

    /* Fetch and verify the row was updated */
    upsert_user_t fetched;
    memset(&fetched, 0, sizeof(fetched));
    err = corm_find_one(db, &upsert_user_model, "name = 'Bob'", &fetched);
    assert(err == CORM_OK);
    assert(fetched.age == 26);
    /* score is float, allow small epsilon */
    assert(fetched.score > 92.0f && fetched.score < 93.0f);

    corm_close(db);
    PASS();
}

static void
test_upsert_new_row(void)
{
    TEST("INSERT with ON CONFLICT (inserts new row when no conflict)");
    corm_t*    db;
    corm_err_t err = corm_open("sqlite3://:memory:", &db);
    assert(err == CORM_OK);

    corm_register_model(db, &upsert_user_model);
    corm_model_t* models[] = {&upsert_user_model};
    corm_auto_migrate(db, models, 1);

    /* Insert first */
    upsert_user_t u = {.name = "Charlie", .age = 40, .score = 85.0f};
    corm_create_one(db, &upsert_user_model, &u, NULL);

    /* Upsert with different name — should insert new row */
    corm_query_t* q = corm_query_new(db, &upsert_user_model);
    corm_query_on_conflict(q, "name", "DO UPDATE SET age=excluded.age, score=excluded.score");
    upsert_user_t u2 = {.name = "Diana", .age = 28, .score = 91.0f};
    int64_t       inserted = 0;
    err = corm_create(q, &u2, &inserted);
    assert(err == CORM_OK);
    corm_query_free(q);

    /* Both rows should exist */
    int count = 0;
    corm_count(db, &upsert_user_model, NULL, &count);
    assert(count == 2);

    corm_close(db);
    PASS();
}

static void
test_upsert_clear(void)
{
    TEST("ON CONFLICT cleared when constraint_cols is NULL");
    corm_query_t* q = corm_query_new(NULL, &upsert_user_model);
    assert(q != NULL);
    corm_query_op(q, CORM_OP_INSERT);
    corm_query_on_conflict(q, "name", "DO NOTHING");
    corm_query_on_conflict(q, NULL, NULL);

    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    assert(corm_build_sql(q, &sql, CORM_BACKEND_SQLITE) == CORM_OK);
    assert(strstr(corm_strbuf_cstr(&sql), "ON CONFLICT") == NULL);
    corm_strbuf_free(&sql);
    corm_query_free(q);
    PASS();
}

int
main(void)
{
    printf("CORM Upsert Tests\n");
    printf("═════════════════\n\n");

    /* SQL generation unit tests */
    test_build_sqlite_upsert();
    test_build_sqlite_upsert_update();
    test_build_pg_upsert();
    test_build_mysql_upsert();
    test_build_oracle_upsert();
    test_build_no_upsert();

    /* API unit tests */
    test_upsert_clear();

    /* Live integration tests (SQLite) */
    test_upsert_do_nothing();
    test_upsert_do_update();
    test_upsert_new_row();

    printf("\nResults: %d passed, %d failed\n", tests_passed, tests_failed);
    return tests_failed > 0 ? 1 : 0;
}
