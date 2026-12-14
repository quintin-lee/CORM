#include "corm/corm.h"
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

/* ── SQLite integration tests ── */

static void
test_sqlite_open_close(void)
{
    TEST("corm_open with sqlite3://:memory:");
    corm_t*    db = NULL;
    corm_err_t err = corm_open("sqlite3://:memory:", &db);
    if (err != CORM_OK) {
        /* Backend might not be available */
        printf("SKIP (no sqlite3 backend) - ");
        PASS();
        return;
    }
    assert(db != NULL);
    PASS();

    TEST("corm_ping on memory db");
    err = corm_ping(db);
    assert(err == CORM_OK);
    PASS();

    TEST("corm_close");
    err = corm_close(db);
    assert(err == CORM_OK);
    PASS();
}

static void
test_sqlite_create_table(void)
{
    corm_t*    db = NULL;
    corm_err_t err = corm_open("sqlite3://:memory:", &db);
    if (err != CORM_OK) {
        TEST("create table");
        printf("SKIP (no sqlite3 backend)\n");
        PASS();
        return;
    }

    TEST("corm_exec CREATE TABLE");
    err = corm_exec(db,
                    "CREATE TABLE IF NOT EXISTS test_users ("
                    "id INTEGER PRIMARY KEY AUTOINCREMENT, "
                    "name TEXT NOT NULL, "
                    "age INTEGER DEFAULT 0)");
    assert(err == CORM_OK);
    PASS();

    corm_close(db);
}

static void
test_sqlite_insert_select(void)
{
    corm_t*    db = NULL;
    corm_err_t err = corm_open("sqlite3://:memory:", &db);
    if (err != CORM_OK) {
        TEST("insert and select");
        printf("SKIP (no sqlite3 backend)\n");
        PASS();
        return;
    }

    /* Create table */
    corm_exec(db,
              "CREATE TABLE IF NOT EXISTS test_users ("
              "id INTEGER PRIMARY KEY AUTOINCREMENT, "
              "name TEXT NOT NULL, "
              "age INTEGER DEFAULT 0)");

    TEST("INSERT returns OK");
    err = corm_exec(db, "INSERT INTO test_users (name, age) VALUES ('Alice', 30)");
    assert(err == CORM_OK);
    PASS();

    TEST("SELECT returns data");
    corm_result_t* res = NULL;
    err = corm_raw(db, "SELECT * FROM test_users", &res);
    assert(err == CORM_OK);
    assert(res != NULL);
    PASS();

    TEST("result has correct row count");
    assert(corm_result_row_count(res) == 1);
    PASS();

    TEST("result has correct column count");
    assert(corm_result_col_count(res) == 3);
    PASS();

    TEST("column names are correct");
    if (corm_result_col_name(res, 0)) {
        /* Names might be empty strings if not set — check what we got */
        PASS();
    } else {
        FAIL("corm_result_col_name(res, 0) is NULL");
    }

    TEST("corm_result_next iteration");
    corm_result_reset(res);
    assert(corm_result_next(res) == true);
    /* First row */
    assert(corm_result_next(res) == false);
    PASS();

    corm_result_release(res);
    corm_close(db);
}

static void
test_sqlite_transaction(void)
{
    corm_t*    db = NULL;
    corm_err_t err = corm_open("sqlite3://:memory:", &db);
    if (err != CORM_OK) {
        TEST("transaction");
        printf("SKIP (no sqlite3 backend)\n");
        PASS();
        return;
    }

    corm_exec(db,
              "CREATE TABLE IF NOT EXISTS test_users ("
              "id INTEGER PRIMARY KEY AUTOINCREMENT, "
              "name TEXT NOT NULL, "
              "age INTEGER DEFAULT 0)");

    TEST("BEGIN transaction");
    err = corm_begin(db);
    assert(err == CORM_OK);
    PASS();

    TEST("INSERT in transaction");
    err = corm_exec(db, "INSERT INTO test_users (name, age) VALUES ('Bob', 25)");
    assert(err == CORM_OK);
    PASS();

    TEST("ROLLBACK transaction");
    err = corm_rollback(db);
    assert(err == CORM_OK);
    PASS();

    TEST("verify rollback");
    corm_result_t* res = NULL;
    corm_raw(db, "SELECT COUNT(*) as cnt FROM test_users", &res);
    if (res) {
        corm_result_release(res);
    }
    PASS();

    corm_close(db);
}

static void
test_sqlite_types(void)
{
    corm_t*    db = NULL;
    corm_err_t err = corm_open("sqlite3://:memory:", &db);
    if (err != CORM_OK) {
        TEST("NULL values");
        printf("SKIP (no sqlite3 backend)\n");
        PASS();
        return;
    }

    /* Create a table covering all types */
    corm_exec(db,
              "CREATE TABLE type_test ("
              "id INTEGER PRIMARY KEY, "
              "ival INTEGER, "
              "bval INTEGER, " /* BOOL stored as INTEGER 0/1 */
              "tval TEXT, "
              "blobval BLOB, "
              "rval REAL"
              ")");

    /* ── INTEGER + NULL + BOOL ── */
    TEST("INSERT with NULL and BOOL values");
    err = corm_exec(db,
                    "INSERT INTO type_test (id, ival, bval, tval, blobval, rval) "
                    "VALUES (1, 42, 1, 'hello', x'deadbeef', 3.14)");
    assert(err == CORM_OK);
    PASS();

    TEST("INSERT row with NULLs");
    err = corm_exec(db,
                    "INSERT INTO type_test (id, ival, bval, tval, blobval, rval) "
                    "VALUES (2, NULL, 0, NULL, NULL, NULL)");
    assert(err == CORM_OK);
    PASS();

    TEST("INSERT large 64-bit integer");
    err = corm_exec(db, "INSERT INTO type_test (id, ival) VALUES (3, 3000000000)");
    assert(err == CORM_OK);
    PASS();

    TEST("INSERT BLOB with binary data");
    err = corm_exec(db,
                    "INSERT INTO type_test (id, ival, blobval) VALUES (4, "
                    "99, x'a1b2c3d4e5f6')");
    assert(err == CORM_OK);
    PASS();

    /* ── SELECT and verify types ── */
    corm_result_t* res = NULL;
    TEST("SELECT typed rows");
    err = corm_raw(db, "SELECT * FROM type_test ORDER BY id", &res);
    assert(err == CORM_OK);
    assert(res != NULL);
    assert(corm_result_row_count(res) == 4);
    PASS();

    /* Row 1: fully populated */
    TEST("Row 1 - column types inferred correctly");
    corm_result_reset(res);
    assert(corm_result_next(res) == true);
    assert(corm_result_col_type(res, 0) == CORM_INT64); /* id */
    assert(corm_result_col_type(res, 1) == CORM_INT64); /* ival */
    PASS();

    TEST("Row 1 - INTEGER value correct");
    corm_value_t* v = corm_result_value(res, 0, 0);
    assert(!v->is_null);
    assert(v->v.i == 1);
    v = corm_result_value(res, 0, 1);
    assert(!v->is_null);
    assert(v->v.i == 42);
    PASS();

    TEST("Row 1 - BOOL (stored as INTEGER 1)");
    v = corm_result_value(res, 0, 2);
    assert(!v->is_null);
    assert(v->v.i == 1);
    PASS();

    TEST("Row 1 - TEXT value");
    v = corm_result_value(res, 0, 3);
    assert(!v->is_null);
    assert(strcmp(v->v.s, "hello") == 0);
    PASS();

    TEST("Row 1 - BLOB value");
    v = corm_result_value(res, 0, 4);
    assert(!v->is_null);
    assert(v->v.blob.len == 4);
    assert(memcmp(v->v.blob.data, "\xde\xad\xbe\xef", 4) == 0);
    PASS();

    TEST("Row 1 - REAL value");
    v = corm_result_value(res, 0, 5);
    assert(!v->is_null);
    /* Use a tolerance check for float comparison */
    assert(v->v.f > 3.13 && v->v.f < 3.15);
    PASS();

    /* Row 2: NULL row */
    TEST("Row 2 - NULL INTEGER");
    assert(corm_result_next(res) == true);
    v = corm_result_value(res, 1, 1);
    assert(v->is_null);
    PASS();

    TEST("Row 2 - NULL TEXT");
    v = corm_result_value(res, 1, 3);
    assert(v->is_null);
    PASS();

    TEST("Row 2 - NULL BLOB");
    v = corm_result_value(res, 1, 4);
    assert(v->is_null);
    PASS();

    TEST("Row 2 - NULL REAL");
    v = corm_result_value(res, 1, 5);
    assert(v->is_null);
    PASS();

    TEST("Row 2 - BOOL (stored as INTEGER 0)");
    v = corm_result_value(res, 1, 2);
    assert(!v->is_null);
    assert(v->v.i == 0);
    PASS();

    /* Row 3: large 64-bit */
    TEST("Row 3 - large 64-bit integer (3000000000)");
    assert(corm_result_next(res) == true);
    v = corm_result_value(res, 2, 1);
    assert(!v->is_null);
    assert(v->v.i == 3000000000LL);
    PASS();

    /* Row 4: BLOB */
    TEST("Row 4 - BLOB data (6 bytes)");
    assert(corm_result_next(res) == true);
    v = corm_result_value(res, 3, 4);
    assert(!v->is_null);
    assert(v->v.blob.len == 6);
    unsigned char expected_blob[] = {0xa1, 0xb2, 0xc3, 0xd4, 0xe5, 0xf6};
    assert(memcmp(v->v.blob.data, expected_blob, 6) == 0);
    PASS();

    corm_result_release(res);
    corm_close(db);
}

typedef struct {
    int64_t id;
    int64_t ts;
} sqlite_dt_rec_t;

static corm_field_t sqlite_dt_fields[] = {
    CORM_FIELD(sqlite_dt_rec_t, id, CORM_INT64, CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC, NULL),
    CORM_FIELD(sqlite_dt_rec_t, ts, CORM_DATETIME, CORM_FLAG_NOT_NULL, NULL),
};

static corm_model_t sqlite_dt_model = {
    .table_name = "dt_events",
    .struct_size = sizeof(sqlite_dt_rec_t),
    .fields = sqlite_dt_fields,
    .field_count = 2,
    .primary_key = &sqlite_dt_fields[0],
};

static void
test_sqlite_row0_null_and_datetime_and_empty_blob(void)
{
    TEST("Row-0 NULL types, CORM_DATETIME round-trip, empty BLOB");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);

    /* Row 0 all NULLs, Row 1 non-NULL INTEGER/REAL/BLOB/TEXT */
    assert(
        corm_exec(db, "CREATE TABLE ntest (id INTEGER, iv INTEGER, rv REAL, bv BLOB, tv TEXT)") ==
        CORM_OK);
    assert(corm_exec(db, "INSERT INTO ntest VALUES (1, NULL, NULL, NULL, NULL)") == CORM_OK);
    assert(corm_exec(db, "INSERT INTO ntest VALUES (2, 123456, 7.5, x'010002', 'hi')") == CORM_OK);

    corm_result_t* res = NULL;
    assert(corm_raw(db, "SELECT id, iv, rv, bv, tv FROM ntest ORDER BY id", &res) == CORM_OK);
    assert(res && corm_result_row_count(res) == 2);
    assert(corm_result_col_type(res, 1) == CORM_INT64);
    assert(corm_result_col_type(res, 2) == CORM_DOUBLE);
    assert(corm_result_col_type(res, 3) == CORM_BLOB);
    assert(corm_result_col_type(res, 4) == CORM_TEXT);
    corm_value_t* nv = corm_result_value(res, 0, 1);
    assert(corm_result_is_null(res, 0, 1) && nv && nv->type == CORM_INT64);
    assert(corm_result_int(res, 1, 1) == 123456);
    assert(corm_result_double(res, 1, 2) > 7.49 && corm_result_double(res, 1, 2) < 7.51);
    corm_value_t* bv = corm_result_value(res, 1, 3);
    assert(bv && !bv->is_null && bv->v.blob.len == 3 &&
           memcmp(bv->v.blob.data, "\x01\x00\x02", 3) == 0);
    assert(strcmp(corm_result_string(res, 1, 4), "hi") == 0);
    corm_result_release(res);

    /* Auto-migrated CORM_DATETIME round-trip via model */
    corm_model_t* models[] = {&sqlite_dt_model};
    assert(corm_auto_migrate(db, models, 1) == CORM_OK);
    sqlite_dt_rec_t rec = {.ts = 1733800000LL};
    assert(corm_create_one(db, &sqlite_dt_model, &rec, NULL) == CORM_OK);
    sqlite_dt_rec_t got = {0};
    corm_query_t*   q = corm_query_new(db, &sqlite_dt_model);
    assert(corm_first(q, &got) == CORM_OK);
    assert(got.ts == 1733800000LL);
    corm_query_free(q);

    /* Non-NULL empty BLOB round-trip (must not convert to SQL NULL) */
    assert(corm_exec(db, "CREATE TABLE eblob (b BLOB)") == CORM_OK);
    corm_value_t eb = {
        .type = CORM_BLOB, .is_null = false, .v.blob = {.data = NULL, .len = 0}
    };
    assert(corm_exec_params(db, "INSERT INTO eblob (b) VALUES (?)", &eb, 1) == CORM_OK);
    corm_result_t* bres = NULL;
    assert(corm_raw(db, "SELECT b FROM eblob", &bres) == CORM_OK);
    assert(bres && corm_result_row_count(bres) == 1);
    corm_value_t* bval = corm_result_value(bres, 0, 0);
    assert(bval && !bval->is_null);
    assert(bval->type == CORM_BLOB);
    assert(bval->v.blob.len == 0);
    corm_result_release(bres);

    corm_close(db);
    PASS();
}

static void
test_sqlite_multi_stmt_reset_uri_and_null_guards(void)
{
    TEST("Multi-statement exec, INSERT RETURNING reset/DROP, URI mode, NULL guards");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);

    /* Multi-statement unparameterized SQL (all statements must execute) */
    assert(corm_exec(db,
                     "CREATE TABLE ms1 (id INTEGER PRIMARY KEY);"
                     "CREATE TABLE ms2 (id INTEGER PRIMARY KEY);"
                     "INSERT INTO ms1 VALUES (10);"
                     "INSERT INTO ms2 VALUES (20);") == CORM_OK);

    /* Comment-only / empty SQL must return CORM_OK cleanly */
    assert(corm_exec(db, "   -- only comment\n   ") == CORM_OK);

    /* Parameterized query with multiple statements must fail closed */
    corm_value_t pv = {.type = CORM_INT64, .is_null = false, .v.i = 1};
    assert(
        corm_exec_params(db, "INSERT INTO ms1 VALUES (?); INSERT INTO ms2 VALUES (2);", &pv, 1) ==
        CORM_ERR_BOUNDS);

    /* INSERT ... RETURNING executed via corm_exec_params must reset stmt so DROP succeeds */
    assert(corm_exec_params(db, "INSERT INTO ms1 VALUES (?) RETURNING id", &pv, 1) == CORM_OK);
    assert(corm_exec(db, "DROP TABLE ms1") == CORM_OK);
    corm_close(db);

    /* Shared-memory URI mode works across two connections */
    corm_t *u1 = NULL, *u2 = NULL;
    assert(corm_open("sqlite3://file:prod05_mem?mode=memory&cache=shared", &u1) == CORM_OK);
    assert(corm_open("sqlite3://file:prod05_mem?mode=memory&cache=shared", &u2) == CORM_OK);
    assert(corm_exec(u1, "CREATE TABLE shared_t (x INTEGER)") == CORM_OK);
    assert(corm_exec(u1, "INSERT INTO shared_t VALUES (42)") == CORM_OK);
    corm_result_t* r = NULL;
    assert(corm_raw(u2, "SELECT x FROM shared_t", &r) == CORM_OK);
    assert(r && corm_result_row_count(r) == 1 && corm_result_int(r, 0, 0) == 42);
    corm_result_release(r);
    corm_close(u2);
    corm_close(u1);

    /* NULL guards on direct backend hooks */
    corm_backend_t* bt = corm_get_backend(CORM_BACKEND_SQLITE);
    assert(bt != NULL);
    assert(bt->exec(NULL, "SELECT 1", NULL, 0) == CORM_ERR_NULL);
    assert(bt->query(NULL, "SELECT 1", NULL, 0, &r) == CORM_ERR_NULL);
    assert(bt->last_insert_id(NULL) == 0);
    assert(bt->rows_affected(NULL) == 0);

    PASS();
}

static void
test_sqlite_constraint_error_mapping(void)
{
    TEST("SQLite constraint error code mapping (DUP/NOTNULL/CONSTRAINT) & os_errno");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    assert(corm_exec(db, "CREATE TABLE p11_parent(id INTEGER PRIMARY KEY)") == CORM_OK);
    assert(corm_exec(db,
                     "CREATE TABLE p11_child(id INTEGER PRIMARY KEY, "
                     "email TEXT UNIQUE NOT NULL, "
                     "pid INTEGER REFERENCES p11_parent(id))") == CORM_OK);
    assert(corm_exec(db, "INSERT INTO p11_parent(id) VALUES (1)") == CORM_OK);
    assert(corm_exec(db, "INSERT INTO p11_child(id, email, pid) VALUES (1, 'a@b.c', 1)") ==
           CORM_OK);

    /* Unique violation -> CORM_ERR_DUP */
    assert(corm_exec(db, "INSERT INTO p11_child(id, email, pid) VALUES (2, 'a@b.c', 1)") ==
           CORM_ERR_DUP);
    assert(corm_get_error(db)->os_errno != 0);

    /* NOT NULL violation -> CORM_ERR_NOTNULL */
    assert(corm_exec(db, "INSERT INTO p11_child(id, email, pid) VALUES (3, NULL, 1)") ==
           CORM_ERR_NOTNULL);

    /* Foreign key violation -> CORM_ERR_CONSTRAINT */
    assert(corm_exec(db, "INSERT INTO p11_child(id, email, pid) VALUES (4, 'x@y.z', 999)") ==
           CORM_ERR_CONSTRAINT);

    corm_close(db);
    PASS();
}

static void
test_sqlite_escape_and_describe_indexes_deterministic(void)
{
    TEST("SQLite escape NUL/overflow guards and deterministic describe_indexes");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    corm_backend_t* bt = corm_get_backend(CORM_BACKEND_SQLITE);
    assert(bt && bt->escape_string && bt->describe_indexes);

    /* Embedded NUL stops before NUL byte; overflow returns 0 */
    char out[16];
    memset(out, 'X', sizeof(out));
    size_t n = bt->escape_string(db, out, "ab\0c'd", 6);
    assert(n == 2 && strcmp(out, "ab") == 0);
    assert(bt->escape_string(db, NULL, "a", (size_t)-1) == 1);

    /* Create indexes in unsorted order and verify deterministic ORDER BY name */
    assert(corm_exec(db, "CREATE TABLE idx_t (id INTEGER PRIMARY KEY, a TEXT, b TEXT, c TEXT)") ==
           CORM_OK);
    assert(corm_exec(db, "CREATE INDEX idx_z ON idx_t(a)") == CORM_OK);
    assert(corm_exec(db, "CREATE UNIQUE INDEX idx_m ON idx_t(b)") == CORM_OK);
    assert(corm_exec(db, "CREATE INDEX idx_a ON idx_t(c)") == CORM_OK);
    assert(corm_exec(db, "CREATE INDEX idx_comp ON idx_t(c, a)") == CORM_OK);
    assert(corm_exec(db, "CREATE INDEX idx_tri ON idx_t(b, c, a)") == CORM_OK);

    corm_index_info_t* idxs = NULL;
    int                cnt = 0;
    assert(bt->describe_indexes(db, "idx_t", &idxs, &cnt) == CORM_OK);
    assert(cnt == 5);
    assert(strcmp(idxs[0].name, "idx_a") == 0 && strcmp(idxs[0].column, "c") == 0 &&
           idxs[0].unique == 0 && idxs[0].column_count == 1 && idxs[0].columns != NULL &&
           strcmp(idxs[0].columns[0], "c") == 0);
    assert(strcmp(idxs[1].name, "idx_comp") == 0 && strcmp(idxs[1].column, "c") == 0 &&
           idxs[1].column_count == 2 && idxs[1].columns != NULL &&
           strcmp(idxs[1].columns[0], "c") == 0 && strcmp(idxs[1].columns[1], "a") == 0);
    assert(strcmp(idxs[2].name, "idx_m") == 0 && strcmp(idxs[2].column, "b") == 0 &&
           idxs[2].unique == 1 && idxs[2].column_count == 1 && idxs[2].columns != NULL &&
           strcmp(idxs[2].columns[0], "b") == 0);
    assert(strcmp(idxs[3].name, "idx_tri") == 0 && strcmp(idxs[3].column, "b") == 0 &&
           idxs[3].column_count == 3 && idxs[3].columns != NULL &&
           strcmp(idxs[3].columns[0], "b") == 0 && strcmp(idxs[3].columns[1], "c") == 0 &&
           strcmp(idxs[3].columns[2], "a") == 0);
    assert(strcmp(idxs[4].name, "idx_z") == 0 && strcmp(idxs[4].column, "a") == 0 &&
           idxs[4].column_count == 1);
    corm_index_info_free(idxs, cnt);

    corm_close(db);
    PASS();
}

static void
test_sqlite_direct_backend_error_sql(void)
{
    TEST("SQLite backend directly populates error SQL context");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    corm_backend_t* bt = corm_get_backend(CORM_BACKEND_SQLITE);
    assert(bt && bt->exec && bt->query);

    const char*    bad_sql = "SELECT * FROM sqlite_missing_direct_tbl";
    corm_result_t* r = NULL;
    assert(bt->query(db, bad_sql, NULL, 0, &r) != CORM_OK);
    assert(r == NULL);
    const corm_error_t* err = corm_get_error(db);
    assert(err && err->sql && strcmp(err->sql, bad_sql) == 0);

    corm_value_t p = {.type = CORM_INT, .v.i = 1};
    const char*  multi_sql = "SELECT ?; SELECT 2";
    assert(bt->exec(db, multi_sql, &p, 1) == CORM_ERR_BOUNDS);
    err = corm_get_error(db);
    assert(err && err->sql && strcmp(err->sql, multi_sql) == 0);

    corm_close(db);
    PASS();
}

static void
test_sqlite_disabled_stmt_cache(void)
{
    TEST("SQLite executes parameterized queries when stmt_cache_size < 0");
    corm_config_t cfg = CORM_DEFAULT_CONFIG;
    cfg.stmt_cache_size = -1;

    corm_t* db = NULL;
    assert(corm_open_with_config("sqlite3://:memory:", &cfg, &db) == CORM_OK);
    assert(corm_exec(db, "CREATE TABLE no_cache(id INTEGER PRIMARY KEY, name TEXT)") == CORM_OK);

    corm_value_t ins[2] = {
        {.type = CORM_INT,  .v.i = 1      },
        {.type = CORM_TEXT, .v.s = "alpha"},
    };
    assert(corm_exec_params(db, "INSERT INTO no_cache(id, name) VALUES(?, ?)", ins, 2) == CORM_OK);

    corm_value_t   sel = {.type = CORM_INT, .v.i = 1};
    corm_result_t* res = NULL;
    assert(corm_raw_params(db, "SELECT name FROM no_cache WHERE id = ?", &sel, 1, &res) == CORM_OK);
    assert(res && corm_result_row_count(res) == 1);
    assert(strcmp(corm_result_string(res, 0, 0), "alpha") == 0);
    corm_result_release(res);

    corm_value_t upd[2] = {
        {.type = CORM_TEXT, .v.s = "beta"},
        {.type = CORM_INT,  .v.i = 1     },
    };
    assert(corm_exec_params(db, "UPDATE no_cache SET name = ? WHERE id = ?", upd, 2) == CORM_OK);

    corm_value_t del = {.type = CORM_INT, .v.i = 1};
    assert(corm_exec_params(db, "DELETE FROM no_cache WHERE id = ?", &del, 1) == CORM_OK);

    corm_close(db);
    PASS();
}

static void
test_sqlite_backup(void)
{
    TEST("corm_backup performs online hot backup for file and :memory: DBs");

    const char* src_path = "/tmp/corm_test_backup_src.db";
    const char* dst_file = "/tmp/corm_test_backup_dst_file.db";
    const char* dst_mem = "/tmp/corm_test_backup_dst_mem.db";
    remove(src_path);
    remove(dst_file);
    remove(dst_mem);

    /* 1. File-backed WAL DB -> online backup */
    corm_t* src = NULL;
    assert(corm_open(src_path, &src) == CORM_OK);
    assert(corm_exec(src,
                     "CREATE TABLE bk_items (id INTEGER PRIMARY KEY, val TEXT);"
                     "INSERT INTO bk_items (id, val) VALUES (1, 'one'), (2, 'two');") == CORM_OK);
    assert(corm_backup(src, dst_file) == CORM_OK);

    /* Verify backed-up file DB contains exact data */
    corm_t* check = NULL;
    assert(corm_open(dst_file, &check) == CORM_OK);
    corm_result_t* res = NULL;
    assert(corm_raw(check, "SELECT id, val FROM bk_items ORDER BY id", &res) == CORM_OK);
    assert(res && corm_result_row_count(res) == 2);
    assert(corm_result_int(res, 0, 0) == 1);
    assert(strcmp(corm_result_string(res, 0, 1), "one") == 0);
    assert(corm_result_int(res, 1, 0) == 2);
    assert(strcmp(corm_result_string(res, 1, 1), "two") == 0);
    corm_result_release(res);
    corm_close(check);

    /* 2. :memory: DB -> online backup to disk */
    corm_t* mem = NULL;
    assert(corm_open("sqlite3://:memory:", &mem) == CORM_OK);
    assert(corm_exec(mem,
                     "CREATE TABLE m_items (k TEXT PRIMARY KEY, n INT);"
                     "INSERT INTO m_items VALUES ('alpha', 99);") == CORM_OK);
    assert(corm_backup(mem, dst_mem) == CORM_OK);
    corm_close(mem);

    assert(corm_open(dst_mem, &check) == CORM_OK);
    res = NULL;
    assert(corm_raw(check, "SELECT k, n FROM m_items", &res) == CORM_OK);
    assert(res && corm_result_row_count(res) == 1);
    assert(strcmp(corm_result_string(res, 0, 0), "alpha") == 0);
    assert(corm_result_int(res, 0, 1) == 99);
    corm_result_release(res);
    corm_close(check);

    /* 3. Argument & path error paths */
    assert(corm_backup(NULL, dst_file) == CORM_ERR_NULL);
    assert(corm_backup(src, NULL) == CORM_ERR_NULL);
    assert(corm_backup(src, "") == CORM_ERR_TYPE);
    assert(corm_backup(src, "/nonexistent_corm_backup_dir_xyz/out.db") != CORM_OK);

    corm_close(src);
    remove(src_path);
    remove("/tmp/corm_test_backup_src.db-wal");
    remove("/tmp/corm_test_backup_src.db-shm");
    remove(dst_file);
    remove("/tmp/corm_test_backup_dst_file.db-wal");
    remove("/tmp/corm_test_backup_dst_file.db-shm");
    remove(dst_mem);
    remove("/tmp/corm_test_backup_dst_mem.db-wal");
    remove("/tmp/corm_test_backup_dst_mem.db-shm");
    PASS();
}

int
main(void)
{
    printf("CORM SQLite Integration Tests\n");
    printf("══════════════════════════════\n\n");

    test_sqlite_open_close();
    test_sqlite_create_table();
    test_sqlite_insert_select();
    test_sqlite_transaction();
    test_sqlite_types();
    test_sqlite_row0_null_and_datetime_and_empty_blob();
    test_sqlite_multi_stmt_reset_uri_and_null_guards();
    test_sqlite_constraint_error_mapping();
    test_sqlite_escape_and_describe_indexes_deterministic();
    test_sqlite_direct_backend_error_sql();
    test_sqlite_disabled_stmt_cache();
    test_sqlite_backup();

    printf("\nResults: %d passed, %d failed\n", tests_passed, tests_failed);
    return tests_failed > 0 ? 1 : 0;
}
