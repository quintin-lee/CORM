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

/* ── Helpers ── */

static int
table_exists(corm_t* db, const char* name)
{
    corm_result_t* res = NULL;
    corm_strbuf_t  sql;
    corm_strbuf_init(&sql);
    corm_strbuf_appendf(&sql,
                        "SELECT name FROM sqlite_master WHERE type='table' AND "
                        "name='%s'",
                        name);
    corm_err_t err = corm_raw(db, corm_strbuf_cstr(&sql), &res);
    corm_strbuf_free(&sql);
    if (err != CORM_OK) {
        corm_result_release(res);
        return -1;
    }
    int found = (res && corm_result_row_count(res) > 0) ? 1 : 0;
    corm_result_release(res);
    return found;
}

/* ── Tests ── */

static void
test_migrator_create(void)
{
    TEST("corm_migrator_create creates tracking table");
    corm_t*    db;
    corm_err_t err = corm_open("sqlite3://:memory:", &db);
    assert(err == CORM_OK);

    /* Tracking table should not exist yet */
    assert(table_exists(db, "_corm_migrations") == 0);

    corm_migrator_t* m = NULL;
    err = corm_migrator_create(db, &m);
    assert(err == CORM_OK);
    assert(m != NULL);

    /* Table should now exist */
    assert(table_exists(db, "_corm_migrations") == 1);

    corm_migrator_free(m);
    corm_close(db);
    PASS();
}

static void
test_migrator_up_single(void)
{
    TEST("corm_migrator_up applies a single migration");
    corm_t* db;
    corm_open("sqlite3://:memory:", &db);

    corm_migrator_t* m = NULL;
    corm_migrator_create(db, &m);

    corm_migration_t mig = {
        .name = "001_create_items",
        .up_sql = "CREATE TABLE items (id INTEGER PRIMARY KEY, name TEXT)",
        .down_sql = "DROP TABLE IF EXISTS items",
    };
    corm_migrator_add(m, &mig);

    assert(table_exists(db, "items") == 0);

    corm_err_t err = corm_migrator_up(m, 0);
    assert(err == CORM_OK);

    /* Table should now exist */
    assert(table_exists(db, "items") == 1);

    /* Check status shows applied */
    corm_migration_info_t* info = NULL;
    int                    count = 0;
    err = corm_migrator_status(m, &info, &count);
    assert(err == CORM_OK);
    assert(count == 1);
    assert(strcmp(info[0].name, "001_create_items") == 0);
    assert(info[0].applied == 1);
    assert(info[0].applied_at > 0);
    corm_migrator_info_free(info, count);

    corm_migrator_free(m);
    corm_close(db);
    PASS();
}

static void
test_migrator_up_multiple(void)
{
    TEST("corm_migrator_up applies multiple migrations in order");
    corm_t* db;
    corm_open("sqlite3://:memory:", &db);

    corm_migrator_t* m = NULL;
    corm_migrator_create(db, &m);

    corm_migration_t m1 = {
        .name = "001_base",
        .up_sql = "CREATE TABLE t1 (id INTEGER PRIMARY KEY, val TEXT)",
        .down_sql = "DROP TABLE IF EXISTS t1",
    };
    corm_migration_t m2 = {
        .name = "002_extend",
        .up_sql = "CREATE TABLE t2 (id INTEGER PRIMARY KEY, ref INTEGER)",
        .down_sql = "DROP TABLE IF EXISTS t2",
    };
    corm_migrator_add(m, &m1);
    corm_migrator_add(m, &m2);

    corm_err_t err = corm_migrator_up(m, 0);
    assert(err == CORM_OK);
    assert(table_exists(db, "t1") == 1);
    assert(table_exists(db, "t2") == 1);

    corm_migrator_free(m);
    corm_close(db);
    PASS();
}

static void
test_migrator_idempotent(void)
{
    TEST("corm_migrator_up is idempotent (skips already-applied)");
    corm_t* db;
    corm_open("sqlite3://:memory:", &db);

    corm_migrator_t* m = NULL;
    corm_migrator_create(db, &m);

    corm_migration_t mig = {
        .name = "001_create_users",
        .up_sql = "CREATE TABLE users (id INTEGER PRIMARY KEY, name TEXT)",
        .down_sql = "DROP TABLE IF EXISTS users",
    };
    corm_migrator_add(m, &mig);

    /* First run */
    corm_migrator_up(m, 0);

    /* Check it was applied */
    corm_migration_info_t* info = NULL;
    int                    count = 0;
    corm_migrator_status(m, &info, &count);
    assert(count == 1);
    assert(info[0].applied == 1);
    corm_migrator_info_free(info, count);

    /* Second run should be idempotent — no error, still 1 applied */
    corm_err_t err = corm_migrator_up(m, 0);
    assert(err == CORM_OK);

    corm_migrator_status(m, &info, &count);
    assert(count == 1);
    assert(info[0].applied == 1);
    corm_migrator_info_free(info, count);

    corm_migrator_free(m);
    corm_close(db);
    PASS();
}

static void
test_migrator_down(void)
{
    TEST("corm_migrator_down rolls back migrations");
    corm_t* db;
    corm_open("sqlite3://:memory:", &db);

    corm_migrator_t* m = NULL;
    corm_migrator_create(db, &m);

    corm_migration_t mig = {
        .name = "001_create_tmp",
        .up_sql = "CREATE TABLE tmp (id INTEGER PRIMARY KEY)",
        .down_sql = "DROP TABLE IF EXISTS tmp",
    };
    corm_migrator_add(m, &mig);

    corm_migrator_up(m, 0);
    assert(table_exists(db, "tmp") == 1);

    /* Rollback */
    corm_err_t err = corm_migrator_down(m, 1);
    assert(err == CORM_OK);
    assert(table_exists(db, "tmp") == 0);

    /* Check status shows pending */
    corm_migration_info_t* info = NULL;
    int                    count = 0;
    corm_migrator_status(m, &info, &count);
    assert(count == 1);
    assert(info[0].applied == 0);
    assert(info[0].applied_at == 0);
    corm_migrator_info_free(info, count);

    corm_migrator_free(m);
    corm_close(db);
    PASS();
}

static void
test_migrator_down_none(void)
{
    TEST("corm_migrator_down with no applied migrations returns OK");
    corm_t* db;
    corm_open("sqlite3://:memory:", &db);

    corm_migrator_t* m = NULL;
    corm_migrator_create(db, &m);

    corm_migration_t mig = {
        .name = "001_dummy",
        .up_sql = "CREATE TABLE dummy (id INTEGER PRIMARY KEY)",
        .down_sql = "DROP TABLE IF EXISTS dummy",
    };
    corm_migrator_add(m, &mig);

    /* Down with nothing applied — should succeed */
    corm_err_t err = corm_migrator_down(m, 1);
    assert(err == CORM_OK);

    corm_migrator_free(m);
    corm_close(db);
    PASS();
}

static void
test_migrator_down_irreversible(void)
{
    TEST("corm_migrator_down returns CORM_ERR_TYPE for irreversible migration");
    corm_t* db;
    corm_open("sqlite3://:memory:", &db);

    corm_migrator_t* m = NULL;
    corm_migrator_create(db, &m);

    corm_migration_t mig = {
        .name = "001_irreversible",
        .up_sql = "CREATE TABLE irr (id INTEGER PRIMARY KEY)",
        .down_sql = NULL, /* irreversible */
    };
    corm_migrator_add(m, &mig);
    corm_migrator_up(m, 0);

    /* Attempting to roll back should fail */
    corm_err_t err = corm_migrator_down(m, 1);
    assert(err == CORM_ERR_TYPE);

    corm_migrator_free(m);
    corm_close(db);
    PASS();
}

static void
test_migrator_steps(void)
{
    TEST("corm_migrator_up respects steps parameter");
    corm_t* db;
    corm_open("sqlite3://:memory:", &db);

    corm_migrator_t* m = NULL;
    corm_migrator_create(db, &m);

    corm_migration_t m1 = {.name = "001_a",
                           .up_sql = "CREATE TABLE a (id INTEGER PRIMARY KEY)",
                           .down_sql = "DROP TABLE IF EXISTS a"};
    corm_migration_t m2 = {.name = "002_b",
                           .up_sql = "CREATE TABLE b (id INTEGER PRIMARY KEY)",
                           .down_sql = "DROP TABLE IF EXISTS b"};
    corm_migration_t m3 = {.name = "003_c",
                           .up_sql = "CREATE TABLE c (id INTEGER PRIMARY KEY)",
                           .down_sql = "DROP TABLE IF EXISTS c"};
    corm_migrator_add(m, &m1);
    corm_migrator_add(m, &m2);
    corm_migrator_add(m, &m3);

    /* Only apply 2 out of 3 */
    corm_err_t err = corm_migrator_up(m, 2);
    assert(err == CORM_OK);

    assert(table_exists(db, "a") == 1);
    assert(table_exists(db, "b") == 1);
    assert(table_exists(db, "c") == 0);

    /* Apply the remaining one */
    err = corm_migrator_up(m, 1);
    assert(err == CORM_OK);
    assert(table_exists(db, "c") == 1);

    /* Apply remaining 0 — no-op */
    err = corm_migrator_up(m, 0);
    assert(err == CORM_OK);

    corm_migrator_free(m);
    corm_close(db);
    PASS();
}

static void
test_migrator_down_steps(void)
{
    TEST("corm_migrator_down respects steps parameter");
    corm_t* db;
    corm_open("sqlite3://:memory:", &db);

    corm_migrator_t* m = NULL;
    corm_migrator_create(db, &m);

    corm_migration_t m1 = {.name = "001_x",
                           .up_sql = "CREATE TABLE x (id INTEGER PRIMARY KEY)",
                           .down_sql = "DROP TABLE IF EXISTS x"};
    corm_migration_t m2 = {.name = "002_y",
                           .up_sql = "CREATE TABLE y (id INTEGER PRIMARY KEY)",
                           .down_sql = "DROP TABLE IF EXISTS y"};
    corm_migrator_add(m, &m1);
    corm_migrator_add(m, &m2);
    corm_migrator_up(m, 0);

    assert(table_exists(db, "x") == 1);
    assert(table_exists(db, "y") == 1);

    /* Roll back only 1 step */
    corm_err_t err = corm_migrator_down(m, 1);
    assert(err == CORM_OK);

    /* y should be gone (last applied), x should remain */
    assert(table_exists(db, "x") == 1);
    assert(table_exists(db, "y") == 0);

    corm_migrator_free(m);
    corm_close(db);
    PASS();
}

static void
test_migrator_reset(void)
{
    TEST("corm_migrator_reset rolls back all and re-applies");
    corm_t* db;
    corm_open("sqlite3://:memory:", &db);

    corm_migrator_t* m = NULL;
    corm_migrator_create(db, &m);

    corm_migration_t m1 = {.name = "001_reset_a",
                           .up_sql = "CREATE TABLE reset_a (id INTEGER PRIMARY KEY)",
                           .down_sql = "DROP TABLE IF EXISTS reset_a"};
    corm_migrator_add(m, &m1);
    corm_migrator_up(m, 0);
    assert(table_exists(db, "reset_a") == 1);

    /* Reset should drop and recreate */
    corm_err_t err = corm_migrator_reset(m);
    assert(err == CORM_OK);

    /* Table should still exist after re-apply */
    assert(table_exists(db, "reset_a") == 1);

    corm_migrator_free(m);
    corm_close(db);
    PASS();
}

static void
test_migrator_down_lifo_order(void)
{
    TEST("corm_migrator_down rolls back newest-first (LIFO)");
    corm_t* db;
    corm_open("sqlite3://:memory:", &db);

    corm_migrator_t* m = NULL;
    corm_migrator_create(db, &m);

    corm_migration_t m1 = {
        .name = "001_parent",
        .up_sql = "CREATE TABLE parent (id INTEGER PRIMARY KEY);"
                  "INSERT INTO parent VALUES (1);",
        .down_sql = "DROP TABLE parent",
    };
    corm_migration_t m2 = {
        .name = "002_child",
        .up_sql = "CREATE TABLE child (id INTEGER PRIMARY KEY, "
                  "pid INTEGER REFERENCES parent(id));"
                  "INSERT INTO child VALUES (10, 1);",
        .down_sql = "DROP TABLE child",
    };
    corm_migrator_add(m, &m1);
    corm_migrator_add(m, &m2);
    assert(corm_migrator_up(m, 0) == CORM_OK);
    assert(table_exists(db, "parent") == 1);
    assert(table_exists(db, "child") == 1);

    /* With PRAGMA foreign_keys=ON, dropping parent before child fails.
     * LIFO down must drop child (002) before parent (001). */
    assert(corm_migrator_down(m, 2) == CORM_OK);
    assert(table_exists(db, "child") == 0);
    assert(table_exists(db, "parent") == 0);

    corm_migrator_free(m);
    corm_close(db);
    PASS();
}

static void
test_prod24_migrator_empty_status_and_bigint(void)
{
    TEST("PROD-24 empty migrator status avoids calloc(0) & uses BIGINT");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);

    corm_migrator_t* m = NULL;
    assert(corm_migrator_create(db, &m) == CORM_OK);

    corm_migration_info_t* info = (corm_migration_info_t*)(uintptr_t)0x1;
    int                    count = -1;
    assert(corm_migrator_status(m, &info, &count) == CORM_OK);
    assert(info == NULL && count == 0);

    corm_result_t* res = NULL;
    assert(corm_raw(db, "SELECT sql FROM sqlite_master WHERE name='_corm_migrations'", &res) ==
           CORM_OK);
    assert(res && corm_result_row_count(res) == 1 &&
           strstr(corm_result_string(res, 0, 0), "applied_at BIGINT NOT NULL") != NULL);
    corm_result_release(res);

    corm_migrator_free(m);
    corm_close(db);
    PASS();
}

int
main(void)
{
    printf("CORM Migration Versioning Tests\n");
    printf("════════════════════════════════\n\n");

    test_migrator_create();
    test_migrator_up_single();
    test_migrator_up_multiple();
    test_migrator_idempotent();
    test_migrator_down();
    test_migrator_down_none();
    test_migrator_down_irreversible();
    test_migrator_steps();
    test_migrator_down_steps();
    test_migrator_reset();
    test_migrator_down_lifo_order();
    test_prod24_migrator_empty_status_and_bigint();

    printf("\nResults: %d passed, %d failed\n", tests_passed, tests_failed);
    return tests_failed > 0 ? 1 : 0;
}
