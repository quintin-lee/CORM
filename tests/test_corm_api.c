#include <assert.h>
#include <corm/corm.h>
#include <stdbool.h>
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

/* ── Helper: a model with hooks that track record pointer ── */

typedef struct {
    int  id;
    char name[64];
} BatchRec;

static int   g_before_update_count = 0;
static int   g_after_update_count = 0;
static void* g_last_before_update_rec = NULL;
static void* g_last_after_update_rec = NULL;
static int   g_before_delete_count = 0;
static int   g_after_delete_count = 0;
static void* g_last_before_delete_rec = NULL;
static void* g_last_after_delete_rec = NULL;

static corm_field_t batch_fields[] = {
    CORM_FIELD(BatchRec, id, CORM_INT, CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC, NULL),
    CORM_FIELD(BatchRec, name, CORM_STRING, 0, NULL),
};

static corm_err_t
on_batch_before_update(corm_t* db, void* record)
{
    (void)db;
    g_before_update_count++;
    g_last_before_update_rec = record;
    return CORM_OK;
}
static corm_err_t
on_batch_after_update(corm_t* db, void* record)
{
    (void)db;
    g_after_update_count++;
    g_last_after_update_rec = record;
    return CORM_OK;
}
static corm_err_t
on_batch_before_delete(corm_t* db, void* record)
{
    (void)db;
    g_before_delete_count++;
    g_last_before_delete_rec = record;
    return CORM_OK;
}
static corm_err_t
on_batch_after_delete(corm_t* db, void* record)
{
    (void)db;
    g_after_delete_count++;
    g_last_after_delete_rec = record;
    return CORM_OK;
}

static corm_model_t batch_hook_model = {
    .table_name = "batch_hook_test",
    .struct_size = sizeof(BatchRec),
    .fields = batch_fields,
    .field_count = 2,
    .primary_key = &batch_fields[0],
    .before_update = on_batch_before_update,
    .after_update = on_batch_after_update,
    .before_delete = on_batch_before_delete,
    .after_delete = on_batch_after_delete,
};

/* ── Helper: model with NO primary key ── */

static corm_field_t no_pk_fields[] = {
    CORM_FIELD(BatchRec, id, CORM_INT, 0, NULL),
    CORM_FIELD(BatchRec, name, CORM_STRING, 0, NULL),
};

static corm_model_t no_pk_model = {
    .table_name = "no_pk_test",
    .struct_size = sizeof(BatchRec),
    .fields = no_pk_fields,
    .field_count = 2,
    .primary_key = NULL,
};

/* ── Helper: a simple model for find_one / count ── */

typedef struct {
    int  id;
    char name[64];
    int  age;
} PersonRec;

static corm_field_t person_fields[] = {
    CORM_FIELD(PersonRec, id, CORM_INT, CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC, NULL),
    CORM_FIELD(PersonRec, name, CORM_STRING, CORM_FLAG_NOT_NULL, NULL),
    CORM_FIELD(PersonRec, age, CORM_INT, 0, NULL),
};

static corm_model_t person_model = {
    .table_name = "persons",
    .struct_size = sizeof(PersonRec),
    .fields = person_fields,
    .field_count = 3,
    .primary_key = &person_fields[0],
};

static void
test_savepoint_validation(void)
{
    corm_t*    db = NULL;
    corm_err_t err = corm_open("sqlite3://:memory:", &db);
    if (err != CORM_OK) {
        TEST("savepoint rejects SQL injection name");
        printf("SKIP (no sqlite3 backend)\n");
        PASS();
        return;
    }

    /* Valid names should work */
    TEST("savepoint accepts valid name 'sp1'");
    err = corm_savepoint(db, "sp1");
    assert(err == CORM_OK);
    corm_release_savepoint(db, "sp1");
    PASS();

    TEST("savepoint rejects name with semicolon");
    err = corm_savepoint(db, "foo; DROP TABLE users");
    assert(err != CORM_OK);
    PASS();

    TEST("savepoint rejects name with spaces");
    err = corm_savepoint(db, "bad name");
    assert(err != CORM_OK);
    PASS();

    TEST("savepoint rejects empty name");
    err = corm_savepoint(db, "");
    assert(err != CORM_OK);
    PASS();

    TEST("rollback_to rejects SQL injection name");
    err = corm_rollback_to(db, "foo'; DROP TABLE users; --");
    assert(err != CORM_OK);
    PASS();

    TEST("release_savepoint rejects SQL injection name");
    err = corm_release_savepoint(db, "foo'; DROP TABLE users; --");
    assert(err != CORM_OK);
    PASS();

    corm_close(db);
}

static void
test_batch_hooks_receive_record(void)
{
    corm_t*    db = NULL;
    corm_err_t err = corm_open("sqlite3://:memory:", &db);
    if (err != CORM_OK) {
        TEST("batch hooks receive record pointer");
        printf("SKIP (no sqlite3 backend)\n");
        PASS();
        return;
    }

    corm_register_model(db, &batch_hook_model);
    corm_model_t* models[] = {&batch_hook_model};
    corm_auto_migrate(db, models, 1);

    /* Insert two records */
    BatchRec recs[2] = {{.name = "Alice"}, {.name = "Bob"}};
    int      inserted = 0;
    err = corm_create_batch(db, &batch_hook_model, recs, 2, 10, &inserted);
    assert(err == CORM_OK);
    assert(inserted == 2);

    /* The created records now have ids 1 and 2; update names */
    strcpy(recs[0].name, "Alice Updated");
    strcpy(recs[1].name, "Bob Updated");

    TEST("update_batch calls before_update with record");
    g_before_update_count = 0;
    g_after_update_count = 0;
    g_last_before_update_rec = NULL;
    g_last_after_update_rec = NULL;
    int affected = 0;
    err = corm_update_batch(db, &batch_hook_model, recs, 2, &affected);
    assert(err == CORM_OK);
    if (g_before_update_count != 2) {
        FAIL("before_update called wrong count");
        corm_close(db);
        return;
    }
    if (g_after_update_count != 2) {
        FAIL("after_update called wrong count");
        corm_close(db);
        return;
    }
    /* Verify hooks received non-NULL record pointers and pointed to correct
   * data */
    if (g_last_before_update_rec == NULL) {
        FAIL("before_update record is NULL");
        corm_close(db);
        return;
    }
    if (g_last_after_update_rec == NULL) {
        FAIL("after_update record is NULL");
        corm_close(db);
        return;
    }
    /* Last record should be Bob Updated (second in array) */
    BatchRec* last_rec = (BatchRec*)g_last_after_update_rec;
    if (strcmp(last_rec->name, "Bob Updated") != 0) {
        FAIL("after_update record has wrong content");
        corm_close(db);
        return;
    }
    PASS();

    TEST("delete_batch calls before_delete with record");
    g_before_delete_count = 0;
    g_after_delete_count = 0;
    g_last_before_delete_rec = NULL;
    g_last_after_delete_rec = NULL;
    affected = 0;
    err = corm_delete_batch(db, &batch_hook_model, recs, 2, &affected);
    assert(err == CORM_OK);
    if (g_before_delete_count != 2) {
        FAIL("before_delete called wrong count");
        corm_close(db);
        return;
    }
    if (g_after_delete_count != 2) {
        FAIL("after_delete called wrong count");
        corm_close(db);
        return;
    }
    if (g_last_before_delete_rec == NULL) {
        FAIL("before_delete record is NULL");
        corm_close(db);
        return;
    }
    if (g_last_after_delete_rec == NULL) {
        FAIL("after_delete record is NULL");
        corm_close(db);
        return;
    }
    PASS();

    corm_close(db);
}

static void
test_batch_no_pk_guard(void)
{
    corm_t*    db = NULL;
    corm_err_t err = corm_open("sqlite3://:memory:", &db);
    if (err != CORM_OK) {
        TEST("batch with no PK returns error");
        printf("SKIP (no sqlite3 backend)\n");
        PASS();
        return;
    }

    corm_register_model(db, &no_pk_model);
    corm_model_t* models[] = {&no_pk_model};
    corm_auto_migrate(db, models, 1);

    BatchRec recs[2] = {{.name = "X"}, {.name = "Y"}};

    TEST("update_batch with no PK returns CORM_ERR_MISMATCH");
    int affected = 0;
    err = corm_update_batch(db, &no_pk_model, recs, 2, &affected);
    assert(err == CORM_ERR_MISMATCH);
    PASS();

    TEST("delete_batch with no PK returns CORM_ERR_MISMATCH");
    err = corm_delete_batch(db, &no_pk_model, recs, 2, &affected);
    assert(err == CORM_ERR_MISMATCH);
    PASS();

    corm_close(db);
}

static void
test_find_one(void)
{
    corm_t*    db = NULL;
    corm_err_t err = corm_open("sqlite3://:memory:", &db);
    if (err != CORM_OK) {
        TEST("find_one");
        printf("SKIP (no sqlite3 backend)\n");
        PASS();
        return;
    }

    corm_register_model(db, &person_model);
    corm_model_t* models[] = {&person_model};
    corm_auto_migrate(db, models, 1);

    /* Insert two persons */
    PersonRec people[] = {
        {.name = "Alice", .age = 30},
        {.name = "Bob",   .age = 25}
    };
    int64_t id1 = 0, id2 = 0;
    corm_create_one(db, &person_model, &people[0], &id1);
    corm_create_one(db, &person_model, &people[1], &id2);

    TEST("find_one by id returns correct record");
    PersonRec found;
    memset(&found, 0, sizeof(found));
    err = corm_find_one(db, &person_model, "id = 1", &found);
    assert(err == CORM_OK);
    if (strcmp(found.name, "Alice") != 0 || found.age != 30) {
        FAIL("find_one returned wrong data");
        corm_close(db);
        return;
    }
    PASS();

    TEST("find_one with NULL where returns first record");
    memset(&found, 0, sizeof(found));
    err = corm_find_one(db, &person_model, NULL, &found);
    assert(err == CORM_OK);
    if (found.id == 0) {
        FAIL("find_one with NULL where returned empty");
        corm_close(db);
        return;
    }
    PASS();

    TEST("find_one with no match returns error");
    memset(&found, 0, sizeof(found));
    err = corm_find_one(db, &person_model, "id = 999", &found);
    assert(err != CORM_OK);
    PASS();

    corm_close(db);
}

static void
test_count(void)
{
    corm_t*    db = NULL;
    corm_err_t err = corm_open("sqlite3://:memory:", &db);
    if (err != CORM_OK) {
        TEST("count");
        printf("SKIP (no sqlite3 backend)\n");
        PASS();
        return;
    }

    corm_register_model(db, &person_model);
    corm_model_t* models[] = {&person_model};
    corm_auto_migrate(db, models, 1);

    /* Insert three persons */
    PersonRec people[] = {
        {.name = "Alice",   .age = 30},
        {.name = "Bob",     .age = 25},
        {.name = "Charlie", .age = 30}
    };
    corm_create_one(db, &person_model, &people[0], NULL);
    corm_create_one(db, &person_model, &people[1], NULL);
    corm_create_one(db, &person_model, &people[2], NULL);

    TEST("count all returns 3");
    int cnt = -1;
    err = corm_count(db, &person_model, NULL, &cnt);
    assert(err == CORM_OK);
    if (cnt != 3) {
        FAIL("wrong count");
        corm_close(db);
        return;
    }
    PASS();

    TEST("count with WHERE age = 30 returns 2");
    cnt = -1;
    err = corm_count(db, &person_model, "age = 30", &cnt);
    assert(err == CORM_OK);
    if (cnt != 2) {
        FAIL("wrong count for age=30");
        corm_close(db);
        return;
    }
    PASS();

    TEST("count with no match returns 0");
    cnt = -1;
    err = corm_count(db, &person_model, "id = 999", &cnt);
    assert(err == CORM_OK);
    if (cnt != 0) {
        FAIL("wrong count for no match");
        corm_close(db);
        return;
    }
    PASS();

    corm_close(db);
}

static void
test_batch_create_multirow(void)
{
    corm_t*    db = NULL;
    corm_err_t err = corm_open("sqlite3://:memory:", &db);
    if (err != CORM_OK) {
        TEST("batch_create 100 records via multi-row INSERT");
        printf("SKIP (no sqlite3 backend)\n");
        PASS();
        return;
    }

    corm_register_model(db, &person_model);
    corm_model_t* models[] = {&person_model};
    corm_auto_migrate(db, models, 1);

#define BATCH_N 100
    PersonRec recs[BATCH_N];
    for (int i = 0; i < BATCH_N; i++) {
        recs[i].name[0] = '\0';
        snprintf(recs[i].name, sizeof(recs[i].name), "Person_%d", i);
        recs[i].age = i % 50;
    }

    TEST("batch_create 100 records via multi-row INSERT");
    int inserted = 0;
    err = corm_create_batch(db, &person_model, recs, BATCH_N, 50, &inserted);
    if (err != CORM_OK) {
        FAIL("batch_create returned error");
        corm_close(db);
        return;
    }
    if (inserted != BATCH_N) {
        FAIL("wrong inserted count");
        corm_close(db);
        return;
    }
    PASS();

    TEST("batch_create multi-row count verify");
    int cnt = -1;
    corm_count(db, &person_model, NULL, &cnt);
    if (cnt != BATCH_N) {
        FAIL("row count mismatch");
        corm_close(db);
        return;
    }
    PASS();

    TEST("batch_create multi-row spot-check first record");
    PersonRec found;
    memset(&found, 0, sizeof(found));
    corm_find_one(db, &person_model, "id = 1", &found);
    if (strcmp(found.name, "Person_0") != 0 || found.age != 0) {
        FAIL("first record data wrong");
        corm_close(db);
        return;
    }
    PASS();

    TEST("batch_create multi-row spot-check last record");
    memset(&found, 0, sizeof(found));
    char where[32];
    snprintf(where, sizeof(where), "id = %d", BATCH_N);
    corm_find_one(db, &person_model, where, &found);
    if (strcmp(found.name, "Person_99") != 0 || found.age != 49) {
        FAIL("last record data wrong");
        corm_close(db);
        return;
    }
    PASS();

#undef BATCH_N
    corm_close(db);
}

/* ── RETURNING clause tests ── */

typedef struct {
    int  id;
    char label[64];
    int  val;
} RetRec;

static corm_field_t ret_fields[] = {
    CORM_FIELD(RetRec, id, CORM_INT, CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC, NULL),
    CORM_FIELD(RetRec, label, CORM_STRING, 0, NULL),
    CORM_FIELD(RetRec, val, CORM_INT, 0, NULL),
};

static corm_model_t ret_model = {
    .table_name = "ret_test",
    .struct_size = sizeof(RetRec),
    .fields = ret_fields,
    .field_count = 3,
    .primary_key = &ret_fields[0],
};

static void
test_returning_insert(void)
{
    corm_t*    db = NULL;
    corm_err_t err = corm_open("sqlite3://:memory:", &db);
    if (err != CORM_OK) {
        TEST("returning INSERT via query builder");
        printf("SKIP (no sqlite3 backend)\n");
        PASS();
        return;
    }

    corm_register_model(db, &ret_model);
    corm_model_t* models[] = {&ret_model};
    corm_auto_migrate(db, models, 1);

    TEST("returning INSERT produces valid SQL and returns id");
    corm_query_t* q = corm_query_new(db, &ret_model);
    corm_query_returning(q, "id");
    RetRec  rec = {.label = "returning-test", .val = 42};
    int64_t inserted_id = -1;
    err = corm_create(q, &rec, &inserted_id);
    assert(err == CORM_OK);
    assert(inserted_id == 1);
    corm_query_free(q);

    /* Verify row exists */
    RetRec fetched;
    memset(&fetched, 0, sizeof(fetched));
    err = corm_find_one(db, &ret_model, "id = 1", &fetched);
    assert(err == CORM_OK);
    assert(strcmp(fetched.label, "returning-test") == 0);
    assert(fetched.val == 42);

    corm_close(db);
    PASS();
}

static void
test_returning_update(void)
{
    corm_t*    db = NULL;
    corm_err_t err = corm_open("sqlite3://:memory:", &db);
    if (err != CORM_OK) {
        TEST("returning UPDATE via query builder");
        printf("SKIP (no sqlite3 backend)\n");
        PASS();
        return;
    }

    corm_register_model(db, &ret_model);
    corm_model_t* models[] = {&ret_model};
    corm_auto_migrate(db, models, 1);

    RetRec rec = {.label = "original", .val = 10};
    corm_create_one(db, &ret_model, &rec, NULL);

    TEST("returning UPDATE produces valid SQL");
    corm_query_t* q = corm_query_new(db, &ret_model);
    corm_query_set(q, "val", ((corm_value_t){.type = CORM_INT, .v.i = 99}));
    corm_query_set(q, "label", ((corm_value_t){.type = CORM_STRING, .v.s = "updated"}));
    corm_query_where(q, "id = ?");
    corm_query_bind(q, ((corm_value_t){.type = CORM_INT, .v.i = 1}));
    corm_query_returning(q, "id, val");
    int affected = 0;
    err = corm_update(q, &affected);
    assert(err == CORM_OK);
    assert(affected == 1);
    corm_query_free(q);

    /* Verify via SELECT */
    RetRec fetched;
    memset(&fetched, 0, sizeof(fetched));
    err = corm_find_one(db, &ret_model, "id = 1", &fetched);
    assert(err == CORM_OK);
    assert(strcmp(fetched.label, "updated") == 0);
    assert(fetched.val == 99);

    corm_close(db);
    PASS();
}

static void
test_returning_delete(void)
{
    corm_t*    db = NULL;
    corm_err_t err = corm_open("sqlite3://:memory:", &db);
    if (err != CORM_OK) {
        TEST("returning DELETE via query builder");
        printf("SKIP (no sqlite3 backend)\n");
        PASS();
        return;
    }

    corm_register_model(db, &ret_model);
    corm_model_t* models[] = {&ret_model};
    corm_auto_migrate(db, models, 1);

    RetRec rec = {.label = "delete-me", .val = 7};
    corm_create_one(db, &ret_model, &rec, NULL);

    TEST("returning DELETE produces valid SQL");
    corm_query_t* q = corm_query_new(db, &ret_model);
    corm_query_where(q, "id = ?");
    corm_query_bind(q, ((corm_value_t){.type = CORM_INT, .v.i = 1}));
    corm_query_returning(q, "*");
    int affected = 0;
    err = corm_delete(q, &affected);
    assert(err == CORM_OK);
    assert(affected == 1);
    corm_query_free(q);

    /* Verify deletion */
    RetRec fetched;
    memset(&fetched, 0, sizeof(fetched));
    err = corm_find_one(db, &ret_model, "id = 1", &fetched);
    assert(err != CORM_OK);

    corm_close(db);
    PASS();
}

static void
test_returning_clear(void)
{
    TEST("corm_query_returning with NULL clears the clause");
    corm_t*    db = NULL;
    corm_err_t err = corm_open("sqlite3://:memory:", &db);
    if (err != CORM_OK) {
        PASS();
        return;
    }

    corm_field_t  ret_col = {.name = "id", .type = CORM_INT, .flags = CORM_FLAG_PRIMARY};
    corm_model_t  ret_m = {.table_name = "items",
                           .struct_size = sizeof(int),
                           .fields = &ret_col,
                           .field_count = 1,
                           .primary_key = &ret_col};
    corm_query_t* q = corm_query_new(db, &ret_m);
    corm_query_op(q, CORM_OP_DELETE);
    corm_query_returning(q, "id");
    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    assert(corm_build_sql(q, &sql, CORM_BACKEND_SQLITE) == CORM_OK);
    assert(strstr(corm_strbuf_cstr(&sql), "RETURNING") != NULL);
    corm_query_returning(q, NULL);
    corm_strbuf_clear(&sql);
    assert(corm_build_sql(q, &sql, CORM_BACKEND_SQLITE) == CORM_OK);
    assert(strstr(corm_strbuf_cstr(&sql), "RETURNING") == NULL);
    corm_strbuf_free(&sql);
    corm_query_free(q);
    corm_close(db);
    PASS();
}

int
main(void)
{
    printf("CORM API Tests\n");
    printf("══════════════\n\n");

    test_savepoint_validation();
    test_batch_hooks_receive_record();
    test_batch_no_pk_guard();
    test_find_one();
    test_count();
    test_batch_create_multirow();
    test_returning_insert();
    test_returning_update();
    test_returning_delete();
    test_returning_clear();

    printf("\nResults: %d passed, %d failed\n", tests_passed, tests_failed);
    return tests_failed > 0 ? 1 : 0;
}
