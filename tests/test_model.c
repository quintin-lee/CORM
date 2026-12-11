#include "corm/corm_pub.h"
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

/* ── Test model descriptor ── */
typedef struct {
    int   id;
    char  name[256];
    int   age;
    float score;
    bool  active;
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
    {.name = "age",
     .type = CORM_INT,
     .offset = offsetof(test_user_t, age),
     .size = sizeof(int),
     .flags = 0,
     .default_value = "0"},
    {.name = "score",
     .type = CORM_FLOAT,
     .offset = offsetof(test_user_t, score),
     .size = sizeof(float)},
    {.name = "active",
     .type = CORM_BOOL,
     .offset = offsetof(test_user_t, active),
     .size = sizeof(bool)},
};

static corm_model_t test_user_model = {
    .table_name = "test_users",
    .struct_size = sizeof(test_user_t),
    .fields = test_user_fields,
    .field_count = 5,
    .primary_key = &test_user_fields[0],
};

static void
test_model_descriptor(void)
{
    TEST("model has correct table name");
    assert(strcmp(test_user_model.table_name, "test_users") == 0);
    PASS();

    TEST("model has correct field count");
    assert(test_user_model.field_count == 5);
    PASS();

    TEST("primary key is id field");
    assert(test_user_model.primary_key == &test_user_fields[0]);
    assert(strcmp(test_user_model.primary_key->name, "id") == 0);
    PASS();
}

static void
test_field_find(void)
{
    TEST("corm_find_field finds existing field");
    corm_field_t* f = corm_find_field(&test_user_model, "name");
    assert(f != NULL);
    assert(strcmp(f->name, "name") == 0);
    PASS();

    TEST("corm_find_field returns NULL for missing field");
    assert(corm_find_field(&test_user_model, "nonexistent") == NULL);
    PASS();
}

static void
test_field_flags(void)
{
    TEST("id field has PRIMARY flag");
    assert(test_user_fields[0].flags & CORM_FLAG_PRIMARY);
    PASS();

    TEST("id field has AUTOINC flag");
    assert(test_user_fields[0].flags & CORM_FLAG_AUTOINC);
    PASS();

    TEST("name field has NOT_NULL flag");
    assert(test_user_fields[1].flags & CORM_FLAG_NOT_NULL);
    PASS();

    TEST("age field has default value");
    assert(test_user_fields[2].default_value != NULL);
    assert(strcmp(test_user_fields[2].default_value, "0") == 0);
    PASS();
}

static void
test_field_get_set(void)
{
    TEST("corm_field_get_value reads int field");
    test_user_t  user = {.id = 42, .name = "test", .age = 25, .score = 3.5f, .active = true};
    corm_value_t val = corm_field_get_value(&user, &test_user_fields[0]);
    assert(val.type == CORM_INT);
    assert(val.v.i == 42);
    PASS();

    TEST("corm_field_get_value reads string field");
    val = corm_field_get_value(&user, &test_user_fields[1]);
    assert(val.type == CORM_STRING);
    assert(strcmp(val.v.s, "test") == 0);
    PASS();

    TEST("corm_field_set_value writes int field");
    corm_value_t newval = {.type = CORM_INT, .v.i = 99};
    corm_field_set_value(&user, &test_user_fields[0], &newval);
    assert(user.id == 99);
    PASS();

    TEST("corm_field_set_value writes bool field");
    corm_value_t boolval = {.type = CORM_BOOL, .v.b = false};
    corm_field_set_value(&user, &test_user_fields[4], &boolval);
    assert(user.active == false);
    PASS();
}

static void
test_model_associations(void)
{
    TEST("corm_relation_t descriptor definition");
    corm_relation_t rel = {.name = "orders",
                           .type = CORM_REL_HAS_MANY,
                           .target_table = "orders",
                           .foreign_key = "user_id"};
    assert(strcmp(rel.name, "orders") == 0);
    assert(rel.type == CORM_REL_HAS_MANY);
    PASS();
}

static void
test_validate_model(void)
{
    TEST("corm_validate_model detects invalid schema and duplicates");
    corm_field_t dup_fields[] = {
        CORM_FIELD(test_user_t, id, CORM_INT, CORM_FLAG_PRIMARY, NULL),
        CORM_FIELD(test_user_t, id, CORM_INT, 0, NULL),
    };
    corm_model_t dup_model = {
        .table_name = "dup_table",
        .struct_size = sizeof(test_user_t),
        .fields = dup_fields,
        .field_count = 2,
    };
    assert(corm_validate_model(&dup_model) == CORM_ERR_DUP);

    corm_model_t invalid_name_model = {
        .table_name = "invalid;table--",
        .struct_size = sizeof(test_user_t),
        .fields = dup_fields,
        .field_count = 1,
    };
    assert(corm_validate_model(&invalid_name_model) == CORM_ERR_TYPE);

    assert(corm_validate_model(&test_user_model) == CORM_OK);

    /* [SEC-26] Out-of-bounds offset or size against struct_size */
    corm_field_t oob_offset_fields[] = {
        {.name = "id", .type = CORM_INT, .offset = sizeof(test_user_t), .size = sizeof(int)},
    };
    corm_model_t oob_offset_model = {
        .table_name = "oob_tbl",
        .struct_size = sizeof(test_user_t),
        .fields = oob_offset_fields,
        .field_count = 1,
    };
    assert(corm_validate_model(&oob_offset_model) == CORM_ERR_BOUNDS);

    corm_field_t oob_size_fields[] = {
        {.name = "name", .type = CORM_STRING, .offset = 0, .size = 128},
    };
    corm_model_t oob_size_model = {
        .table_name = "oob_sz",
        .struct_size = 32,
        .fields = oob_size_fields,
        .field_count = 1,
    };
    assert(corm_validate_model(&oob_size_model) == CORM_ERR_BOUNDS);

    corm_field_t tiny_struct_fields[] = {
        {.name = "big", .type = CORM_DOUBLE, .offset = 0, .size = sizeof(double)},
    };
    corm_model_t tiny_struct_model = {
        .table_name = "tiny_tbl",
        .struct_size = 4,
        .fields = tiny_struct_fields,
        .field_count = 1,
    };
    assert(corm_validate_model(&tiny_struct_model) == CORM_ERR_BOUNDS);
    PASS();
}

static void
test_field_null_and_uninit_struct(void)
{
    TEST("corm_field_get/set_value NULL handling & uninitialized corm_first");
    typedef struct {
        int    id;
        char   label[16];
        char*  bio;
        double score;
        bool   flag;
    } null_rec_t;

    corm_field_t nf[5] = {
        CORM_FIELD(null_rec_t, id, CORM_INT, CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC, NULL),
        CORM_FIELD(null_rec_t, label, CORM_STRING, 0, NULL),
        CORM_FIELD(null_rec_t, bio, CORM_TEXT, 0, NULL),
        CORM_FIELD(null_rec_t, score, CORM_DOUBLE, 0, NULL),
        CORM_FIELD(null_rec_t, flag, CORM_BOOL, 0, NULL),
    };
    corm_model_t nm = {.table_name = "null_recs",
                       .struct_size = sizeof(null_rec_t),
                       .fields = nf,
                       .field_count = 5,
                       .primary_key = &nf[0]};

    /* NULL CORM_TEXT get_value marks is_null = true */
    null_rec_t   rec = {.id = 1, .label = "hi", .bio = NULL, .score = 1.5, .flag = true};
    corm_value_t gv = corm_field_get_value(&rec, &nf[2]);
    assert(gv.is_null == true);
    assert(gv.v.s == NULL);

    /* is_null = true clears each type safely */
    corm_value_t nv = {.type = CORM_INT, .is_null = true};
    corm_field_set_value(&rec, &nf[0], &nv);
    assert(rec.id == 0);
    nv.type = CORM_STRING;
    corm_field_set_value(&rec, &nf[1], &nv);
    assert(rec.label[0] == '\0');
    nv.type = CORM_DOUBLE;
    corm_field_set_value(&rec, &nf[3], &nv);
    assert(rec.score == 0.0);
    nv.type = CORM_BOOL;
    corm_field_set_value(&rec, &nf[4], &nv);
    assert(rec.flag == false);

    /* Uninitialized stack struct passed to corm_first must not free garbage pointer */
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    assert(corm_auto_migrate(db, (corm_model_t*[]){&nm}, 1) == CORM_OK);
    assert(corm_exec(db,
                     "INSERT INTO null_recs (label, bio, score, flag) VALUES ('a', 'txt', "
                     "2.5, 1)") == CORM_OK);

    null_rec_t uninit_rec;
    memset(&uninit_rec, 0xAA, sizeof(uninit_rec)); /* poison bytes */
    corm_query_t* q = corm_query_new(db, &nm);
    assert(corm_first(q, &uninit_rec) == CORM_OK);
    assert(strcmp(uninit_rec.bio, "txt") == 0);
    corm_free(uninit_rec.bio);
    corm_query_free(q);
    corm_close(db);
    PASS();
}

static void
test_table_name_length_limit(void)
{
    TEST("model table names are bounded");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);

    typedef struct {
        int id;
    } long_name_row_t;

    corm_field_t field = {
        .name = "id",
        .type = CORM_INT,
        .offset = offsetof(long_name_row_t, id),
        .size = sizeof(int),
    };

    char name[CORM_MAX_TABLE_NAME_LEN + 2];
    memset(name, 'a', sizeof(name) - 1);
    name[sizeof(name) - 1] = '\0';

    corm_model_t model = {
        .table_name = name,
        .struct_size = sizeof(long_name_row_t),
        .fields = &field,
        .field_count = 1,
    };

    assert(corm_register_model(db, &model) == CORM_ERR_BOUNDS);

    corm_close(db);
    PASS();
}

int
main(void)
{
    printf("CORM Model Tests\n");
    printf("════════════════\n\n");

    test_model_descriptor();
    test_field_find();
    test_field_flags();
    test_field_get_set();
    test_model_associations();
    test_validate_model();
    test_field_null_and_uninit_struct();
    test_table_name_length_limit();

    printf("\nResults: %d passed, %d failed\n", tests_passed, tests_failed);
    return tests_failed > 0 ? 1 : 0;
}
