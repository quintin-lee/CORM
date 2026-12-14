#ifndef __APPLE__
#define _POSIX_C_SOURCE 200809L
#endif
#include "corm/cache.h"
#include "corm/corm.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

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

static void
write_text_file(const char* path, const char* content)
{
    FILE* fp = fopen(path, "wb");
    assert(fp != NULL);
    size_t len = strlen(content);
    assert(fwrite(content, 1, len, fp) == len);
    fclose(fp);
}

static void
test_migrator_load_dir_sort_and_undo(void)
{
    TEST("corm_migrator_load_dir loads V<num>__<name>.sql in numeric order with undo");
    char  dir_tpl[] = "/tmp/corm_mig_dir_XXXXXX";
    char* dir = mkdtemp(dir_tpl);
    assert(dir != NULL);

    char p1[512], u1[512], p2[512], d2[512], p10[512], ignored[512];
    snprintf(p1, sizeof(p1), "%s/V1__init.sql", dir);
    snprintf(u1, sizeof(u1), "%s/U1__init.sql", dir);
    snprintf(p2, sizeof(p2), "%s/V2__add_col.sql", dir);
    snprintf(d2, sizeof(d2), "%s/V2__add_col.down.sql", dir);
    snprintf(p10, sizeof(p10), "%s/V10__orders.sql", dir);
    snprintf(ignored, sizeof(ignored), "%s/README.txt", dir);

    write_text_file(p1, "CREATE TABLE md_users (id INTEGER PRIMARY KEY, name TEXT);");
    write_text_file(u1, "DROP TABLE md_users;");
    write_text_file(p2, "ALTER TABLE md_users ADD COLUMN email TEXT;");
    write_text_file(d2, "CREATE TABLE md_v2_rolled_back (id INTEGER);");
    /* V10 depends on V2 having added email — proves numeric sort (2 before 10) */
    write_text_file(p10,
                    "INSERT INTO md_users (id, name, email) VALUES (1, 'a', 'a@b');"
                    "CREATE TABLE md_orders (id INTEGER PRIMARY KEY, uid INT);");
    write_text_file(ignored, "not a migration");

    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    corm_migrator_t* m = NULL;
    assert(corm_migrator_create(db, &m) == CORM_OK);

    assert(corm_migrator_load_dir(NULL, dir) == CORM_ERR_NULL);
    assert(corm_migrator_load_dir(m, NULL) == CORM_ERR_NULL);
    assert(corm_migrator_load_dir(m, "") == CORM_ERR_TYPE);
    assert(corm_migrator_load_dir(m, "/nonexistent_corm_mig_dir_xyz") == CORM_ERR_NOTFOUND);

    assert(corm_migrator_load_dir(m, dir) == CORM_OK);
    assert(corm_migrator_up(m, 0) == CORM_OK);
    assert(table_exists(db, "md_users") == 1);
    assert(table_exists(db, "md_orders") == 1);

    /* Verify status order is V1, V2, V10 */
    corm_migration_info_t* info = NULL;
    int                    cnt = 0;
    assert(corm_migrator_status(m, &info, &cnt) == CORM_OK);
    assert(cnt == 3);
    assert(strcmp(info[0].name, "V1__init") == 0 && info[0].applied == 1);
    assert(strcmp(info[1].name, "V2__add_col") == 0 && info[1].applied == 1);
    assert(strcmp(info[2].name, "V10__orders") == 0 && info[2].applied == 1);
    corm_migrator_info_free(info, cnt);

    /* Verify checksum passes */
    assert(corm_migrator_verify(m) == CORM_OK);

    /* Paired undo/down files: V10 has no down file so rolling back 1 returns CORM_ERR_TYPE,
     * while rolling back after removing V10 exercises paired V2.down.sql & U1__init.sql */
    assert(corm_migrator_down(m, 1) == CORM_ERR_TYPE);
    assert(corm_exec(db, "DELETE FROM _corm_migrations WHERE name = 'V10__orders'") == CORM_OK);
    assert(corm_migrator_down(m, 2) == CORM_OK);
    assert(table_exists(db, "md_v2_rolled_back") == 1);
    assert(table_exists(db, "md_users") == 0);

    corm_migrator_free(m);
    corm_close(db);

    remove(p1);
    remove(u1);
    remove(p2);
    remove(d2);
    remove(p10);
    remove(ignored);
    rmdir(dir);
    PASS();
}

static void
test_migrator_load_dir_dialect_and_dup(void)
{
    TEST("corm_migrator_load_dir resolves dialect subdir and rejects duplicate versions");
    char  dir_tpl[] = "/tmp/corm_mig_dial_XXXXXX";
    char* dir = mkdtemp(dir_tpl);
    assert(dir != NULL);

    char sub[512], root_f[512], sub_f[512], dup_f[512];
    snprintf(sub, sizeof(sub), "%s/sqlite3", dir);
    assert(mkdir(sub, 0700) == 0);
    snprintf(root_f, sizeof(root_f), "%s/V1__root.sql", dir);
    snprintf(sub_f, sizeof(sub_f), "%s/V1__sqlite_only.sql", sub);
    write_text_file(root_f, "CREATE TABLE root_tbl (id INT);");
    write_text_file(sub_f, "CREATE TABLE sub_dialect_tbl (id INT);");

    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    corm_migrator_t* m = NULL;
    assert(corm_migrator_create(db, &m) == CORM_OK);
    assert(corm_migrator_load_dir(m, dir) == CORM_OK);
    assert(corm_migrator_up(m, 0) == CORM_OK);
    assert(table_exists(db, "sub_dialect_tbl") == 1);
    assert(table_exists(db, "root_tbl") == 0);
    corm_migrator_free(m);

    /* Duplicate version (V1 and V001) must be rejected with CORM_ERR_DUP */
    snprintf(dup_f, sizeof(dup_f), "%s/V001__dup.sql", sub);
    write_text_file(dup_f, "CREATE TABLE dup_tbl (id INT);");
    assert(corm_migrator_create(db, &m) == CORM_OK);
    assert(corm_migrator_load_dir(m, dir) == CORM_ERR_DUP);
    corm_migrator_free(m);
    corm_close(db);

    remove(dup_f);
    remove(sub_f);
    remove(root_f);
    rmdir(sub);
    rmdir(dir);
    PASS();
}

static void
test_migrator_checksum_tamper_and_legacy_upgrade(void)
{
    TEST("corm_migrator detects checksum tamper and upgrades legacy tracking table");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);

    /* Simulate legacy _corm_migrations table without checksum column */
    assert(corm_exec(db,
                     "CREATE TABLE _corm_migrations (name TEXT PRIMARY KEY, "
                     "applied_at BIGINT NOT NULL);"
                     "INSERT INTO _corm_migrations (name, applied_at) "
                     "VALUES ('V1__legacy', 1700000000);") == CORM_OK);

    corm_migrator_t* m = NULL;
    assert(corm_migrator_create(db, &m) == CORM_OK);

    corm_migration_t v1 = {.name = "V1__legacy", .up_sql = "CREATE TABLE leg (id INT);"};
    corm_migration_t v2 = {.name = "V2__new", .up_sql = "CREATE TABLE new_t (id INT);"};
    assert(corm_migrator_add(m, &v1) == CORM_OK);
    assert(corm_migrator_add(m, &v2) == CORM_OK);

    /* Legacy empty checksum passes; V2 is applied and gets a SHA-256 checksum */
    assert(corm_migrator_up(m, 0) == CORM_OK);
    assert(table_exists(db, "leg") == 0);
    assert(table_exists(db, "new_t") == 1);
    assert(corm_migrator_verify(m) == CORM_OK);
    corm_migrator_free(m);

    /* Tamper with V2 SQL in a new migrator instance -> verify & up both fail */
    corm_migrator_t* m2 = NULL;
    assert(corm_migrator_create(db, &m2) == CORM_OK);
    corm_migration_t v2_tampered = {.name = "V2__new",
                                    .up_sql = "CREATE TABLE new_t (id INT, extra TEXT);"};
    corm_migration_t v3 = {.name = "V3__after", .up_sql = "CREATE TABLE after_t (id INT);"};
    assert(corm_migrator_add(m2, &v1) == CORM_OK);
    assert(corm_migrator_add(m2, &v2_tampered) == CORM_OK);
    assert(corm_migrator_add(m2, &v3) == CORM_OK);

    assert(corm_migrator_verify(m2) == CORM_ERR_MISMATCH);
    assert(corm_migrator_up(m2, 0) == CORM_ERR_MISMATCH);
    assert(table_exists(db, "after_t") == 0);

    corm_migrator_free(m2);
    corm_close(db);
    PASS();
}

static void
test_migrator_baseline(void)
{
    TEST("corm_migrator_baseline skips early versions without executing their SQL");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);

    corm_migrator_t* m = NULL;
    assert(corm_migrator_create(db, &m) == CORM_OK);

    corm_migration_t v1 = {.name = "V1__old_one", .up_sql = "CREATE TABLE old1 (id INT);"};
    corm_migration_t v2 = {.name = "V2__old_two", .up_sql = "CREATE TABLE old2 (id INT);"};
    corm_migration_t v3 = {.name = "V3__fresh", .up_sql = "CREATE TABLE fresh3 (id INT);"};
    assert(corm_migrator_add(m, &v1) == CORM_OK);
    assert(corm_migrator_add(m, &v2) == CORM_OK);
    assert(corm_migrator_add(m, &v3) == CORM_OK);

    assert(corm_migrator_baseline(NULL, 2) == CORM_ERR_NULL);
    assert(corm_migrator_baseline(m, 0) == CORM_ERR_BOUNDS);
    assert(corm_migrator_baseline(m, -5) == CORM_ERR_BOUNDS);

    /* Baseline at version 2: records V1 & V2 without creating old1/old2 */
    assert(corm_migrator_baseline(m, 2) == CORM_OK);
    assert(table_exists(db, "old1") == 0);
    assert(table_exists(db, "old2") == 0);

    /* Idempotent second baseline call */
    assert(corm_migrator_baseline(m, 2) == CORM_OK);

    /* Up executes ONLY V3 */
    assert(corm_migrator_up(m, 0) == CORM_OK);
    assert(table_exists(db, "old1") == 0);
    assert(table_exists(db, "old2") == 0);
    assert(table_exists(db, "fresh3") == 1);
    assert(corm_migrator_verify(m) == CORM_OK);

    corm_migrator_free(m);
    corm_close(db);
    PASS();
}

static void
test_migrator_custom_table_name(void)
{
    TEST("corm_migrator_create_with_table supports custom tracking tables & validates names");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);

    assert(corm_migrator_table_name(NULL) == NULL);

    /* Invalid table names must be rejected with CORM_ERR_TYPE */
    corm_migrator_t* bad = NULL;
    const char*      bad_names[] = {
        "",
        "123_starts_with_digit",
        "bad name",
        "schema.table",
        "mig; DROP TABLE users",
        "mig--comment",
        "\"quoted\"",
    };
    for (size_t i = 0; i < sizeof(bad_names) / sizeof(bad_names[0]); i++) {
        assert(corm_migrator_create_with_table(db, bad_names[i], &bad) == CORM_ERR_TYPE);
        assert(bad == NULL);
    }
    char too_long[140];
    memset(too_long, 'a', 129);
    too_long[129] = '\0';
    assert(corm_migrator_create_with_table(db, too_long, &bad) == CORM_ERR_TYPE);
    assert(bad == NULL);

    /* NULL arguments */
    assert(corm_migrator_create_with_table(NULL, "schema_migrations", &bad) == CORM_ERR_NULL);
    assert(corm_migrator_create_with_table(db, "schema_migrations", NULL) == CORM_ERR_NULL);

    /* Custom table name: creates schema_migrations, NOT _corm_migrations */
    corm_migrator_t* m1 = NULL;
    assert(corm_migrator_create_with_table(db, "schema_migrations", &m1) == CORM_OK);
    assert(strcmp(corm_migrator_table_name(m1), "schema_migrations") == 0);
    assert(table_exists(db, "schema_migrations") == 1);
    assert(table_exists(db, "_corm_migrations") == 0);

    corm_migration_t v1 = {
        .name = "V1__init",
        .up_sql = "CREATE TABLE custom_t1 (id INT PRIMARY KEY);",
        .down_sql = "DROP TABLE custom_t1;",
    };
    corm_migration_t v2 = {
        .name = "V2__more",
        .up_sql = "CREATE TABLE custom_t2 (id INT PRIMARY KEY);",
        .down_sql = "DROP TABLE custom_t2;",
    };
    assert(corm_migrator_add(m1, &v1) == CORM_OK);
    assert(corm_migrator_add(m1, &v2) == CORM_OK);

    /* Baseline, up, verify, status, down all operate on schema_migrations */
    assert(corm_migrator_baseline(m1, 1) == CORM_OK);
    assert(table_exists(db, "custom_t1") == 0);
    assert(corm_migrator_up(m1, 0) == CORM_OK);
    assert(table_exists(db, "custom_t2") == 1);
    assert(corm_migrator_verify(m1) == CORM_OK);

    corm_migration_info_t* info = NULL;
    int                    cnt = 0;
    assert(corm_migrator_status(m1, &info, &cnt) == CORM_OK);
    assert(cnt == 2 && info[0].applied == 1 && info[1].applied == 1);
    corm_migrator_info_free(info, cnt);

    assert(corm_migrator_down(m1, 1) == CORM_OK);
    assert(table_exists(db, "custom_t2") == 0);

    /* Independent second custom table on same DB does not collide */
    corm_migrator_t* m2 = NULL;
    assert(corm_migrator_create_with_table(db, "module_b_migrations", &m2) == CORM_OK);
    assert(strcmp(corm_migrator_table_name(m2), "module_b_migrations") == 0);
    assert(table_exists(db, "module_b_migrations") == 1);
    assert(corm_migrator_add(m2, &v1) == CORM_OK);
    assert(corm_migrator_up(m2, 0) == CORM_OK);
    assert(table_exists(db, "custom_t1") == 1);

    /* NULL table_name defaults to _corm_migrations */
    corm_migrator_t* mdef = NULL;
    assert(corm_migrator_create_with_table(db, NULL, &mdef) == CORM_OK);
    assert(strcmp(corm_migrator_table_name(mdef), "_corm_migrations") == 0);
    assert(table_exists(db, "_corm_migrations") == 1);

    corm_migrator_free(mdef);
    corm_migrator_free(m2);
    corm_migrator_free(m1);
    corm_close(db);
    PASS();
}

/* Minimal registered model so corm_cache_invalidate_all_registered sees a table. */
typedef struct {
    int64_t id;
    char    name[64];
} migr_cache_item_t;

static corm_field_t migr_cache_fields[] = {
    {.name = "id",
     .type = CORM_INT64,
     .offset = offsetof(migr_cache_item_t, id),
     .size = sizeof(int64_t),
     .flags = CORM_FLAG_PRIMARY },
    {.name = "name",
     .type = CORM_STRING,
     .offset = offsetof(migr_cache_item_t, name),
     .size = sizeof(((migr_cache_item_t*)0)->name),
     .flags = CORM_FLAG_NOT_NULL},
};

static corm_model_t migr_cache_model = {
    .table_name = "migr_cache_items",
    .struct_size = sizeof(migr_cache_item_t),
    .fields = migr_cache_fields,
    .field_count = 2,
    .primary_key = &migr_cache_fields[0],
};

/* Minimal provider whose only working slot is incr (version bump on
 * invalidation), which fails — mimicking a downed Redis. */
static corm_err_t
migr_failing_incr(void* impl, const char* key, int64_t* out_val)
{
    (void)impl;
    (void)key;
    (void)out_val;
    return CORM_ERR_CONN;
}

static const corm_cache_ops_t g_migr_failing_ops = {
    .struct_size = sizeof(corm_cache_ops_t),
    .abi_version = CORM_ABI_VERSION,
    .incr = migr_failing_incr,
};

/* migrator_up applies the migration (DDL + tracking row commit OK), then
 * invalidates registered caches with fail_open=false; the invalidation
 * error must surface instead of being swallowed. */
static void
test_migrator_cache_invalidation_failure_surfaced(void)
{
    corm_t*       db = NULL;
    corm_model_t* up_models[1] = {&migr_cache_model};
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    /* Register a model so the cache registry knows a table. */
    assert(corm_auto_migrate(db, up_models, 1) == CORM_OK);
    assert(corm_register_model(db, &migr_cache_model) == CORM_OK);

    corm_cache_t*       bad = NULL;
    corm_cache_config_t cfg = {.struct_size = sizeof(corm_cache_config_t),
                               .default_ttl_ms = 5000,
                               .lock_ttl_ms = 5000,
                               .fail_open = false};
    assert(corm_cache_custom_open("failing", &g_migr_failing_ops, NULL, &bad) == CORM_OK);
    assert(corm_attach_cache(db, bad, &cfg) == CORM_OK);

    corm_migrator_t* m = NULL;
    assert(corm_migrator_create(db, &m) == CORM_OK);
    corm_migration_t mig = {
        .name = "001_migr_cache",
        .up_sql = "CREATE TABLE migr_cache_extra (id INTEGER PRIMARY KEY)",
        .down_sql = "DROP TABLE migr_cache_extra",
    };
    assert(corm_migrator_add(m, &mig) == CORM_OK);

    /* The migration itself succeeds; the cache invalidation failure must
     * surface to the caller rather than being silently dropped. */
    assert(corm_migrator_up(m, 1) == CORM_ERR_CONN);

    corm_migrator_free(m);
    corm_detach_cache(db);
    corm_cache_close(bad);
    corm_close(db);
    PASS();
}

int
main(void)
{
    printf("CORM Migration Versioning Tests\n");
    printf("════════════════════════════════\n\n");

    test_migrator_create();
    test_migrator_cache_invalidation_failure_surfaced();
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
    test_migrator_load_dir_sort_and_undo();
    test_migrator_load_dir_dialect_and_dup();
    test_migrator_checksum_tamper_and_legacy_upgrade();
    test_migrator_baseline();
    test_migrator_custom_table_name();

    printf("\nResults: %d passed, %d failed\n", tests_passed, tests_failed);
    return tests_failed > 0 ? 1 : 0;
}
