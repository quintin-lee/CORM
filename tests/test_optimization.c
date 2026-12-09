#include "internal/corm_internal.h"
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

typedef struct {
    int  id;
    char name[64];
} ItemRec;

static corm_field_t item_fields[] = {
    CORM_FIELD(ItemRec, id, CORM_INT, CORM_FLAG_PRIMARY, NULL),
    CORM_FIELD(ItemRec, name, CORM_STRING, 0, NULL),
};

static corm_model_t item_model = {
    .table_name = "opt_items",
    .struct_size = sizeof(ItemRec),
    .fields = item_fields,
    .field_count = 2,
    .primary_key = &item_fields[0],
};

static void
test_raw_params(void)
{
    TEST("corm_raw_params parameterized SELECT");
    corm_t* db = NULL;
    corm_open("sqlite3://:memory:", &db);
    corm_auto_migrate(db, (corm_model_t*[]){&item_model}, 1);

    corm_exec(db, "INSERT INTO opt_items (id, name) VALUES (1, 'Alice')");
    corm_exec(db, "INSERT INTO opt_items (id, name) VALUES (2, 'Bob')");

    corm_value_t   p = {.type = CORM_INT, .is_null = false, .v.i = 1};
    corm_result_t* res = NULL;
    corm_err_t err = corm_raw_params(db, "SELECT name FROM opt_items WHERE id = ?", &p, 1, &res);
    assert(err == CORM_OK);
    assert(res != NULL);
    assert(corm_result_row_count(res) == 1);
    assert(strcmp(corm_result_string(res, 0, 0), "Alice") == 0);
    corm_result_release(res);

    corm_close(db);
    PASS();
}

static void
test_hash_rehash(void)
{
    TEST("corm_hash_t dynamic rehash on load factor > 0.75");
    corm_hash_t ht = CORM_HASH_INIT;
    corm_hash_init(&ht, 4);

    char keys[20][16];
    for (int i = 0; i < 20; i++) {
        snprintf(keys[i], sizeof(keys[i]), "key_%d", i);
        corm_hash_insert(&ht, keys[i], (void*)(uintptr_t)(i + 1));
    }

    assert(ht.size >= 32); /* Size should have doubled multiple times */
    for (int i = 0; i < 20; i++) {
        void* val = corm_hash_find(&ht, keys[i]);
        assert((uintptr_t)val == (uintptr_t)(i + 1));
    }

    corm_hash_free(&ht);
    PASS();
}

static void
test_batch_fast_delete(void)
{
    TEST("corm_delete_batch fast path with IN clause");
    corm_t* db = NULL;
    corm_open("sqlite3://:memory:", &db);
    corm_auto_migrate(db, (corm_model_t*[]){&item_model}, 1);

    ItemRec items[5] = {
        {1, "Item 1"},
        {2, "Item 2"},
        {3, "Item 3"},
        {4, "Item 4"},
        {5, "Item 5"}
    };
    for (int i = 0; i < 5; i++) {
        corm_create_one(db, &item_model, &items[i], NULL);
    }

    int count = 0;
    corm_count(db, &item_model, NULL, &count);
    assert(count == 5);

    int        affected = 0;
    corm_err_t err = corm_delete_batch(db, &item_model, items, 3, &affected);
    assert(err == CORM_OK);
    assert(affected == 3);

    corm_count(db, &item_model, NULL, &count);
    assert(count == 2);

    corm_close(db);
    PASS();
}

static void
test_timegm_validation(void)
{
    TEST("corm_datetime_from_iso validation");
    corm_err_t err = CORM_OK;
    int64_t    ts = corm_datetime_from_iso("2026-01-15T12:00:00Z", &err);
    assert(err == CORM_OK);
    assert(ts > 0);

    corm_err_t err_bad = CORM_OK;
    int64_t    ts_bad = corm_datetime_from_iso("invalid date string", &err_bad);
    assert(err_bad == CORM_ERR_TYPE);
    assert(ts_bad == 0);

    corm_err_t err_null = CORM_OK;
    assert(corm_datetime_from_iso(NULL, &err_null) == 0);
    assert(err_null == CORM_ERR_NULL);

    corm_err_t err_oob = CORM_OK;
    assert(corm_datetime_from_iso("2025-13-45T00:00:00Z", &err_oob) == 0);
    assert(err_oob == CORM_ERR_TYPE);
    assert(corm_datetime_to_iso(0, NULL, 32) == NULL);

    /* Dialect buffer guards & hash/model edge cases */
    corm_dialect_placeholder_str(CORM_BACKEND_SQLITE, 0, NULL, 0);
    corm_dialect_type_name_str(CORM_BACKEND_SQLITE, CORM_INT, 0, NULL, 0);

    corm_hash_t empty_ht = CORM_HASH_INIT;
    assert(corm_hash_find(&empty_ht, "k") == NULL);
    corm_hash_remove(&empty_ht, "k");
    assert(corm_hash_insert(&empty_ht, "k", (void*)(uintptr_t)1) == CORM_OK);
    assert(corm_hash_insert(&empty_ht, "k", (void*)(uintptr_t)2) == CORM_OK);
    assert(empty_ht.count == 1);
    assert((uintptr_t)corm_hash_find(&empty_ht, "k") == 2);
    corm_hash_free(&empty_ht);

    assert(corm_find_model(NULL, "x") == NULL);
    PASS();
}

static void
test_batch_inside_outer_tx(void)
{
    TEST("batch ops do not prematurely commit outer transaction");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    assert(corm_auto_migrate(db, (corm_model_t*[]){&item_model}, 1) == CORM_OK);

    ItemRec seed = {1, "Seed"};
    assert(corm_create_one(db, &item_model, &seed, NULL) == CORM_OK);

    assert(corm_begin(db) == CORM_OK);
    ItemRec batch[2] = {
        {2, "B2"},
        {3, "B3"}
    };
    int inserted = 0;
    assert(corm_create_batch(db, &item_model, batch, 2, 10, &inserted) == CORM_OK);
    assert(inserted == 2);

    ItemRec upd[1] = {
        {1, "SeedUpdated"}
    };
    int affected = 0;
    assert(corm_update_batch(db, &item_model, upd, 1, &affected) == CORM_OK);

    ItemRec del[1] = {
        {2, "B2"}
    };
    assert(corm_delete_batch(db, &item_model, del, 1, &affected) == CORM_OK);

    /* Rollback outer tx — must roll back all batch work inside it */
    assert(corm_rollback(db) == CORM_OK);

    int count = 0;
    assert(corm_count(db, &item_model, NULL, &count) == CORM_OK);
    assert(count == 1);

    ItemRec check = {0};
    assert(corm_find_one(db, &item_model, "id = 1", &check) == CORM_OK);
    assert(strcmp(check.name, "Seed") == 0);

    corm_close(db);
    PASS();
}

int
main(void)
{
    printf("Running CORM Optimization Suite Tests...\n");
    test_raw_params();
    test_hash_rehash();
    test_batch_fast_delete();
    test_timegm_validation();
    test_batch_inside_outer_tx();
    printf("Optimization Suite Results: %d passed, %d failed\n", tests_passed, tests_failed);
    return tests_failed == 0 ? 0 : 1;
}
