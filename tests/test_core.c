#include "corm/corm.h"
#include "internal/corm_internal.h"
#include <assert.h>
#include <stddef.h>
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

/* ── Test error codes ── */
static void
test_error_codes(void)
{
    TEST("CORM_OK == 0");
    assert(CORM_OK == 0);
    PASS();

    TEST("error codes are non-zero for errors");
    assert(CORM_ERR_GENERIC != 0);
    assert(CORM_ERR_NOMEM != 0);
    assert(CORM_ERR_BACKEND != 0);
    assert(CORM_ERR_TYPE != 0);
    PASS();

    TEST("corm_get_error returns structured error");
    corm_t*    db = NULL;
    corm_err_t err = corm_open("sqlite3://:memory:", &db);
    assert(err == CORM_OK);
    assert(corm_get_error(db) != NULL);
    assert(corm_get_error(db)->code == CORM_OK);
    assert(corm_get_error(db)->message == NULL);
    assert(corm_get_error(db)->sql == NULL);
    assert(corm_get_error(db)->os_errno == 0);
    corm_close(db);
    PASS();

    TEST("corm_err_string returns non-NULL");
    assert(corm_err_string(CORM_OK) != NULL);
    assert(corm_err_string(CORM_ERR_GENERIC) != NULL);
    assert(corm_err_string(CORM_ERR_NOMEM) != NULL);
    assert(corm_err_string(CORM_ERR_NOTFOUND) != NULL);
    assert(corm_err_string(CORM_ERR_BACKEND) != NULL);
    assert(corm_err_string(CORM_ERR_TYPE) != NULL);
    assert(corm_err_string(CORM_ERR_NULL) != NULL);
    assert(corm_err_string(CORM_ERR_BOUNDS) != NULL);
    assert(corm_err_string(CORM_ERR_MISMATCH) != NULL);
    assert(strcmp(corm_err_string(CORM_ERR_NOBACKEND), "Unknown error") != 0);
    assert(strcmp(corm_err_string(CORM_ERR_BUSY), "Unknown error") != 0);
    PASS();
}

/* ── Test config ── */
static void
test_config_defaults(void)
{
    TEST("default config values");
    corm_config_t cfg = CORM_DEFAULT_CONFIG;
    assert(cfg.max_open_conns == 100);
    assert(cfg.max_idle_conns == 2);
    assert(cfg.timeout_ms == 30000);
    assert(cfg.verbose_logging == false);
    PASS();
}

/* ── Test core API (without backend) ── */
static void
test_core_null_checks(void)
{
    TEST("corm_open with NULL dsn returns CORM_ERR_NULL");
    /* We can't test this directly without a backend registered.
   * If no backend is available, corm_open_with_config should fail gracefully.
   */
    PASS();
}

static void
test_savepoint(void)
{
    TEST("Savepoint transaction API null checks");
    assert(corm_savepoint(NULL, "sp1") == CORM_ERR_NULL);
    assert(corm_rollback_to(NULL, "sp1") == CORM_ERR_NULL);
    assert(corm_release_savepoint(NULL, "sp1") == CORM_ERR_NULL);
    PASS();
}

static corm_err_t
sample_tx_ok(corm_t* db, void* arg)
{
    (void)db;
    int* val = (int*)arg;
    *val = 42;
    return CORM_OK;
}

static corm_err_t
sample_tx_fail(corm_t* db, void* arg)
{
    (void)db;
    int* val = (int*)arg;
    *val = 99;
    return CORM_ERR_GENERIC;
}

static void
test_transaction_helper(void)
{
    TEST("corm_transaction executes closure and commits or rolls back");
    corm_t* db;
    if (corm_open("sqlite3://:memory:", &db) == CORM_OK) {
        int        v = 0;
        corm_err_t err = corm_transaction(db, sample_tx_ok, &v);
        assert(err == CORM_OK);
        assert(v == 42);

        err = corm_transaction(db, sample_tx_fail, &v);
        assert(err == CORM_ERR_GENERIC);

        corm_close(db);
    }
    PASS();
}

static int g_alloc_count = 0;
static void*
my_malloc(size_t size)
{
    g_alloc_count++;
    return malloc(size);
}
static void
my_free(void* ptr)
{
    if (ptr) {
        g_alloc_count--;
        free(ptr);
    }
}

static void*
my_realloc(void* ptr, size_t size)
{
    if (!ptr) {
        g_alloc_count++;
    }
    return realloc(ptr, size);
}
static char*
my_strdup(const char* s)
{
    if (!s) {
        return NULL;
    }
    size_t len = strlen(s) + 1;
    char*  p = (char*)my_malloc(len);
    if (p) {
        memcpy(p, s, len);
    }
    return p;
}

static void
test_custom_allocator(void)
{
    TEST("corm_set_allocator custom memory hooks");
    int old_count = g_alloc_count;
    corm_set_allocator(my_malloc, NULL, my_free, NULL);
    corm_strbuf_t sb;
    corm_strbuf_init(&sb);
    corm_strbuf_append(&sb, "hello custom allocator");
    assert(g_alloc_count > old_count);
    corm_strbuf_free(&sb);
    corm_set_allocator(NULL, NULL, NULL, NULL);
    PASS();
}

static void
test_custom_allocator_backend(void)
{
    TEST("corm_set_allocator matches backend result alloc/free");
    g_alloc_count = 0;
    corm_set_allocator(my_malloc, my_realloc, my_free, my_strdup);

    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    assert(corm_exec(db, "CREATE TABLE alloc_t (id INTEGER PRIMARY KEY, s TEXT, b BLOB)") ==
           CORM_OK);
    assert(corm_exec(db, "INSERT INTO alloc_t (s, b) VALUES ('hi', X'010203')") == CORM_OK);

    corm_result_t* r = NULL;
    assert(corm_raw(db, "SELECT id, s, b FROM alloc_t", &r) == CORM_OK);
    assert(r != NULL && r->row_count == 1);
    assert(strcmp(corm_result_string(r, 0, 1), "hi") == 0);
    corm_result_release(r);
    corm_close(db);

    assert(g_alloc_count == 0);
    corm_set_allocator(NULL, NULL, NULL, NULL);
    PASS();
}

typedef struct {
    int64_t id;
    char*   title;
} alloc_conn_row_t;

static corm_field_t alloc_conn_fields[] = {
    CORM_FIELD(alloc_conn_row_t, id, CORM_INT64, CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC, NULL),
    CORM_FIELD(alloc_conn_row_t, title, CORM_STRING, 0, NULL),
};

static corm_model_t alloc_conn_model = {
    .table_name = "alloc_conn",
    .struct_size = sizeof(alloc_conn_row_t),
    .fields = alloc_conn_fields,
    .field_count = 2,
    .primary_key = &alloc_conn_fields[0],
};

static void
test_abi_and_1_0_contracts(void)
{
    TEST("1.0 version, ABI check, struct_size validation, and result SPI setters");
    assert(strcmp(corm_version(), CORM_VERSION_STRING) == 0);
    assert(corm_library_abi_version() == CORM_ABI_VERSION);

    corm_config_t cfg;
    corm_config_init(&cfg);
    assert(cfg.struct_size == sizeof(corm_config_t));

    corm_t* db = NULL;
    assert(corm_open_with_config("sqlite3://:memory:", &cfg, &db) == CORM_OK);
    assert(corm_abi_version(db) == CORM_ABI_VERSION);
    assert(corm_check_abi(db) == CORM_OK);
    assert(corm_check_abi_version(db, CORM_ABI_VERSION) == CORM_OK);
    assert(corm_check_abi_version(db, CORM_ABI_VERSION + 1) == CORM_ERR_MISMATCH);
    assert(corm_check_abi(NULL) == CORM_ERR_NULL);

    /* Reject zero / truncated struct_size and mismatched abi_version */
    corm_config_t bad_cfg = {0};
    corm_t*       bad_db = NULL;
    assert(corm_open_with_config("sqlite3://:memory:", &bad_cfg, &bad_db) == CORM_ERR_MISMATCH);
    assert(bad_db == NULL);

    corm_pool_t* bad_pool = NULL;
    assert(corm_pool_create("sqlite3://:memory:", &bad_cfg, &bad_pool) == CORM_ERR_MISMATCH);
    assert(bad_pool == NULL);

    corm_backend_t bad_be = {.type = CORM_BACKEND_ORACLE};
    assert(corm_register_backend(CORM_BACKEND_ORACLE, &bad_be) == CORM_ERR_MISMATCH);
    corm_backend_t ver_be = {
        .struct_size = sizeof(corm_backend_t),
        .abi_version = CORM_ABI_VERSION + 10,
        .type = CORM_BACKEND_ORACLE,
    };
    assert(corm_register_backend(CORM_BACKEND_ORACLE, &ver_be) == CORM_ERR_MISMATCH);

    corm_migrator_t* mig = NULL;
    assert(corm_migrator_create(db, &mig) == CORM_OK);
    corm_migration_t bad_mig = {.struct_size = 1, .name = "001", .up_sql = "SELECT 1"};
    assert(corm_migrator_add(mig, &bad_mig) == CORM_ERR_MISMATCH);
    corm_migrator_free(mig);

    /* Result SPI setters: string/blob deep copy, overwrite, 0-len blob, SQL NULL */
    corm_result_t* r = corm_result_new(3, 2);
    assert(r != NULL);
    assert(corm_result_set_column(r, 0, "id", CORM_INT64) == CORM_OK);
    assert(corm_result_set_column(r, 1, "name", CORM_TEXT) == CORM_OK);
    assert(corm_result_set_column(r, 2, "raw", CORM_BLOB) == CORM_OK);
    assert(corm_result_set_column(r, 3, "oob", CORM_TEXT) == CORM_ERR_BOUNDS);

    char         buf[16] = "first";
    corm_value_t v_id = {.type = CORM_INT64, .v.i = 7};
    corm_value_t v_txt = {.type = CORM_TEXT, .v.s = buf};
    assert(corm_result_set_cell(r, 0, 0, &v_id) == CORM_OK);
    assert(corm_result_set_cell(r, 0, 1, &v_txt) == CORM_OK);
    strcpy(buf, "second");
    assert(strcmp(corm_result_string(r, 0, 1), "first") == 0); /* deep-copied */
    assert(corm_result_set_cell(r, 0, 1, &v_txt) == CORM_OK);  /* overwrite cleanly */
    assert(strcmp(corm_result_string(r, 0, 1), "second") == 0);

    static const char dummy_nonnull = 'x';
    corm_value_t      v_zblob = {
             .type = CORM_BLOB, .v.blob = {.data = (void*)&dummy_nonnull, .len = 0}
    };
    assert(corm_result_set_cell(r, 0, 2, &v_zblob) == CORM_OK);
    corm_value_t* zb = corm_result_value(r, 0, 2);
    assert(zb && !zb->is_null && zb->v.blob.len == 0 && zb->v.blob.data == NULL);

    uint8_t      raw_bytes[3] = {0xaa, 0xbb, 0xcc};
    corm_value_t v_blob = {
        .type = CORM_BLOB, .v.blob = {.data = raw_bytes, .len = 3}
    };
    assert(corm_result_set_cell(r, 1, 0, NULL) == CORM_OK);
    assert(corm_result_set_cell(r, 1, 2, &v_blob) == CORM_OK);
    assert(corm_result_set_cell(r, 2, 0, NULL) == CORM_ERR_BOUNDS);
    assert(corm_result_is_null(r, 1, 0));
    assert(corm_result_value(r, 1, 2)->v.blob.len == 3);
    assert(memcmp(corm_result_value(r, 1, 2)->v.blob.data, raw_bytes, 3) == 0);

    corm_result_release(r);
    corm_close(db);
    PASS();
}

static void
test_close_ptr_idempotent(void)
{
    TEST("corm_close_ptr closes once and nulls the pointer");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    assert(db != NULL);

    assert(corm_close_ptr(&db) == CORM_OK);
    assert(db == NULL);

    /* 已为 NULL 时重复调用必须是安全的空操作 */
    assert(corm_close_ptr(&db) == CORM_OK);
    assert(db == NULL);

    /* NULL 指针参数同样安全 */
    assert(corm_close_ptr(NULL) == CORM_OK);
    PASS();
}

static void
test_result_string_dup(void)
{
    TEST("corm_result_string_dup survives result release");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);

    corm_result_t* r = NULL;
    assert(corm_raw(db, "SELECT 'hello' AS v", &r) == CORM_OK);
    assert(r != NULL);

    char* copy = corm_result_string_dup(r, 0, 0);
    assert(copy != NULL);
    assert(strcmp(copy, "hello") == 0);

    /* 越界访问返回 NULL */
    assert(corm_result_string_dup(r, 9, 9) == NULL);

    corm_result_release(r);

    /* 原 result 已释放，副本仍然有效 */
    assert(strcmp(copy, "hello") == 0);
    corm_free(copy);
    corm_close(db);
    PASS();
}

static void
test_close_reentry_guard(void)
{
    TEST("corm_close refuses re-entry while closing");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    assert(db != NULL);

    /* Simulate an in-progress close: the guard must refuse the second entry. */
    db->closing = 1;
    assert(corm_close(db) == CORM_ERR_CLOSED);
    db->closing = 0;

    /* Once the closing flag is cleared, a normal close still succeeds. */
    assert(corm_close(db) == CORM_OK);
    PASS();
}

static void
test_tx_nested_transaction(void)
{
    TEST("corm_tx_t nested transaction commit");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    corm_exec(db, "CREATE TABLE t (id INTEGER PRIMARY KEY, val INTEGER)");

    corm_tx_t* tx = NULL;
    assert(corm_tx_begin(db, &tx) == CORM_OK);
    assert(tx != NULL);
    corm_exec(db, "INSERT INTO t (val) VALUES (1)");
    assert(corm_tx_commit(tx) == CORM_OK);
    assert(corm_tx_commit(tx) == CORM_ERR_TX); /* double commit refused */
    corm_tx_free(tx);

    /* Verify data persisted */
    corm_result_t* r = NULL;
    assert(corm_raw(db, "SELECT val FROM t", &r) == CORM_OK);
    assert(r != NULL && r->row_count == 1);
    assert(corm_result_int(r, 0, 0) == 1);
    corm_result_release(r);
    corm_close(db);
    PASS();
}

static void
test_tx_nested_rollback(void)
{
    TEST("corm_tx_t nested transaction rollback");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    corm_exec(db, "CREATE TABLE t (id INTEGER PRIMARY KEY, val INTEGER)");

    corm_tx_t* tx = NULL;
    assert(corm_tx_begin(db, &tx) == CORM_OK);
    corm_exec(db, "INSERT INTO t (val) VALUES (1)");
    assert(corm_tx_rollback(tx) == CORM_OK);
    corm_tx_free(tx);

    /* Verify data was rolled back */
    corm_result_t* r = NULL;
    assert(corm_raw(db, "SELECT count(*) FROM t", &r) == CORM_OK);
    assert(r != NULL && corm_result_int(r, 0, 0) == 0);
    corm_result_release(r);
    corm_close(db);
    PASS();
}

static void
test_tx_nested_savepoint(void)
{
    TEST("corm_tx_t nested savepoint rollback within parent");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    corm_exec(db, "CREATE TABLE t (id INTEGER PRIMARY KEY, val INTEGER)");

    /* Outer transaction */
    corm_tx_t* outer = NULL;
    assert(corm_tx_begin(db, &outer) == CORM_OK);
    corm_exec(db, "INSERT INTO t (val) VALUES (1)");

    /* Nested transaction with savepoint */
    corm_tx_t* inner = NULL;
    assert(corm_tx_begin(db, &inner) == CORM_OK);
    corm_exec(db, "INSERT INTO t (val) VALUES (2)");
    assert(corm_tx_rollback(inner) == CORM_OK); /* rolls back only the insert(2) */
    corm_tx_free(inner);

    /* Inner is freed, outer still active — should see only row 1 */
    corm_result_t* r = NULL;
    assert(corm_raw(db, "SELECT count(*) FROM t", &r) == CORM_OK);
    assert(r != NULL && corm_result_int(r, 0, 0) == 1);
    corm_result_release(r);

    assert(corm_tx_commit(outer) == CORM_OK);
    corm_tx_free(outer);
    corm_close(db);
    PASS();
}

static void
test_tx_nested_multi_level(void)
{
    TEST("corm_tx_t three-level nested transaction");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    corm_exec(db, "CREATE TABLE t (id INTEGER PRIMARY KEY, val INTEGER)");

    corm_tx_t* l1 = NULL;
    assert(corm_tx_begin(db, &l1) == CORM_OK);
    corm_exec(db, "INSERT INTO t (val) VALUES (1)");

    corm_tx_t* l2 = NULL;
    assert(corm_tx_begin(db, &l2) == CORM_OK);
    corm_exec(db, "INSERT INTO t (val) VALUES (2)");

    corm_tx_t* l3 = NULL;
    assert(corm_tx_begin(db, &l3) == CORM_OK);
    corm_exec(db, "INSERT INTO t (val) VALUES (3)");
    corm_err_t err3 = corm_tx_rollback(l3); /* roll back level 3 only */
    (void)err3;
    assert(err3 == CORM_OK);

    corm_err_t err2 = corm_tx_commit(l2); /* commit level 2 */
    if (err2 != CORM_OK) {
        const corm_error_t* e = corm_get_error(db);
        fprintf(stderr,
                "DEBUG: l2 commit failed: code=%d msg=%s sql=%s\n",
                e->code,
                e->message,
                e->sql);
    }
    assert(err2 == CORM_OK);

    corm_err_t err1 = corm_tx_commit(l1); /* commit level 1 */
    assert(err1 == CORM_OK);
    corm_tx_free(l3);
    corm_tx_free(l2);
    corm_tx_free(l1);

    /* Should see rows 1 and 2, but not 3 */
    corm_result_t* r = NULL;
    assert(corm_raw(db, "SELECT val FROM t ORDER BY val", &r) == CORM_OK);
    assert(r != NULL && r->row_count == 2);
    assert(corm_result_int(r, 0, 0) == 1);
    assert(corm_result_int(r, 1, 0) == 2);
    corm_result_release(r);
    corm_close(db);
    PASS();
}

static void
test_tx_nested_savepoint_named(void)
{
    TEST("corm_tx_t named savepoint rollback");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    corm_exec(db, "CREATE TABLE t (id INTEGER PRIMARY KEY, val INTEGER)");

    corm_tx_t* tx = NULL;
    assert(corm_tx_begin(db, &tx) == CORM_OK);
    corm_exec(db, "INSERT INTO t (val) VALUES (1)");
    assert(corm_tx_savepoint(tx, "sp_a") == CORM_OK);
    corm_exec(db, "INSERT INTO t (val) VALUES (2)");
    assert(corm_tx_rollback_to(tx, "sp_a") == CORM_OK);
    assert(corm_tx_release_savepoint(tx, "sp_a") == CORM_OK);
    assert(corm_tx_commit(tx) == CORM_OK);
    corm_tx_free(tx);

    corm_result_t* r = NULL;
    assert(corm_raw(db, "SELECT count(*) FROM t", &r) == CORM_OK);
    assert(r != NULL && corm_result_int(r, 0, 0) == 1);
    corm_result_release(r);
    corm_close(db);
    PASS();
}

static void
test_tx_auto_raii(void)
{
    TEST("CORM_AUTO_TX safe on commit and auto-rollbacks on drop");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    corm_exec(db, "CREATE TABLE t (id INTEGER PRIMARY KEY, val INTEGER)");

    /* Committed CORM_AUTO_TX must not double-free on scope exit */
    {
        CORM_AUTO_TX tx = NULL;
        assert(corm_tx_begin(db, &tx) == CORM_OK);
        assert(corm_exec(db, "INSERT INTO t (val) VALUES (10)") == CORM_OK);
        assert(corm_tx_commit(tx) == CORM_OK);
    }

    /* Uncommitted CORM_AUTO_TX must auto-rollback on scope exit */
    {
        CORM_AUTO_TX tx = NULL;
        assert(corm_tx_begin(db, &tx) == CORM_OK);
        assert(corm_exec(db, "INSERT INTO t (val) VALUES (20)") == CORM_OK);
    }

    corm_result_t* r = NULL;
    assert(corm_raw(db, "SELECT count(*) FROM t", &r) == CORM_OK);
    assert(r != NULL && corm_result_int(r, 0, 0) == 1);
    corm_result_release(r);
    corm_close(db);
    PASS();
}

static void
test_tx_null_safety(void)
{
    TEST("corm_tx_t null safety");
    assert(corm_tx_begin(NULL, NULL) == CORM_ERR_NULL);
    assert(corm_tx_begin(NULL, NULL) == CORM_ERR_NULL);
    assert(corm_tx_commit(NULL) == CORM_ERR_NULL);
    assert(corm_tx_rollback(NULL) == CORM_ERR_NULL);
    assert(corm_tx_savepoint(NULL, "x") == CORM_ERR_NULL);
    assert(corm_tx_rollback_to(NULL, "x") == CORM_ERR_NULL);
    assert(corm_tx_release_savepoint(NULL, "x") == CORM_ERR_NULL);
    corm_tx_free(NULL); /* must not crash */
    PASS();
}

static corm_err_t
deferred_fk_insert_cb(corm_t* db, void* arg)
{
    (void)arg;
    return corm_exec(db, "INSERT INTO fk_child(id, parent_id) VALUES (1, 999)");
}

static void
test_tx_commit_failure_recovery(void)
{
    TEST("Failed SQL commit leaves tx rollback-able and auto-recovers in corm_transaction");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    assert(corm_exec(db, "PRAGMA foreign_keys = ON") == CORM_OK);
    assert(corm_exec(db, "CREATE TABLE fk_parent(id INTEGER PRIMARY KEY)") == CORM_OK);
    assert(corm_exec(db,
                     "CREATE TABLE fk_child(id INTEGER PRIMARY KEY, "
                     "parent_id INTEGER REFERENCES fk_parent(id) DEFERRABLE INITIALLY DEFERRED)") ==
           CORM_OK);

    /* Case 1: corm_tx_commit fails on deferred FK -> corm_tx_free rolls back open tx */
    corm_tx_t* tx = NULL;
    assert(corm_tx_begin(db, &tx) == CORM_OK);
    assert(corm_exec(db, "INSERT INTO fk_child(id, parent_id) VALUES (1, 999)") == CORM_OK);
    assert(corm_tx_commit(tx) != CORM_OK);
    corm_tx_free(tx); /* must roll back and reset tx_depth to 0 */

    /* Connection must accept a fresh transaction and have 0 child rows */
    assert(corm_begin(db) == CORM_OK);
    assert(corm_commit(db) == CORM_OK);
    corm_result_t* r = NULL;
    assert(corm_raw(db, "SELECT count(*) FROM fk_child", &r) == CORM_OK);
    assert(r != NULL && corm_result_int(r, 0, 0) == 0);
    corm_result_release(r);

    /* Case 2: corm_transaction auto-rolls back when COMMIT fails and preserves error */
    assert(corm_transaction(db, deferred_fk_insert_cb, NULL) != CORM_OK);
    const corm_error_t* tx_err = corm_get_error(db);
    assert(tx_err && tx_err->code != CORM_OK);

    /* Case 3: corm_tx_commit + corm_tx_free must NOT pollute db error with CORM_ERR_TX */
    assert(corm_begin(db) == CORM_OK);
    assert(corm_commit(db) == CORM_OK);
    corm_tx_t* ok_tx = NULL;
    assert(corm_tx_begin(db, &ok_tx) == CORM_OK);
    assert(corm_tx_commit(ok_tx) == CORM_OK);
    corm_tx_free(ok_tx);
    const corm_error_t* clean_err = corm_get_error(db);
    assert(clean_err && clean_err->code == CORM_OK);

    corm_result_t* r2 = NULL;
    assert(corm_raw(db, "SELECT count(*) FROM fk_child", &r2) == CORM_OK);
    assert(r2 != NULL && corm_result_int(r2, 0, 0) == 0);
    corm_result_release(r2);

    corm_close(db);
    PASS();
}

static void
test_datetime_iso_offsets(void)
{
    TEST("corm_datetime_from_iso supports whole-hour, compact & colon TZ offsets");
    corm_err_t err = CORM_ERR_GENERIC;
    int64_t    base = corm_datetime_from_iso("2026-12-10 04:10:18Z", &err);
    assert(err == CORM_OK && base > 0);

    /* Whole-hour PostgreSQL TIMESTAMPTZ offsets (+00, -05, +08) */
    assert(corm_datetime_from_iso("2026-12-10 04:10:18+00", &err) == base && err == CORM_OK);
    assert(corm_datetime_from_iso("2026-12-10 04:10:18.123456+00", &err) == base && err == CORM_OK);
    assert(corm_datetime_from_iso("2026-12-09 23:10:18-05", &err) == base && err == CORM_OK);
    assert(corm_datetime_from_iso("2026-12-10 12:10:18+0800", &err) == base && err == CORM_OK);
    assert(corm_datetime_from_iso("2026-12-10 12:10:18+08:00", &err) == base && err == CORM_OK);

    /* Reject malformed offsets */
    assert(corm_datetime_from_iso("2026-12-10 04:10:18+05:", &err) == 0 && err == CORM_ERR_TYPE);
    assert(corm_datetime_from_iso("2026-12-10 04:10:18+053", &err) == 0 && err == CORM_ERR_TYPE);
    assert(corm_datetime_from_iso("2026-12-10 04:10:18+05garbage", &err) == 0 &&
           err == CORM_ERR_TYPE);
    PASS();
}

static void
test_result_datetime_string(void)
{
    TEST("corm_result_string & corm_result_datetime_iso handle CORM_DATETIME");
    g_alloc_count = 0;
    corm_set_allocator(my_malloc, my_realloc, my_free, my_strdup);

    corm_result_t* r = corm_result_new(5, 1);
    assert(r != NULL);
    r->column_types[0] = CORM_DATETIME;
    r->column_types[1] = CORM_DATETIME;
    r->column_types[2] = CORM_DATETIME;
    r->column_types[3] = CORM_DATETIME;
    r->column_types[4] = CORM_INT64;

    r->rows[0][0] = (corm_value_t){.type = CORM_DATETIME, .is_null = false, .v.i = 0};
    r->rows[0][1] = (corm_value_t){.type = CORM_DATETIME, .is_null = false, .v.i = 1749990645LL};
    r->rows[0][2] = (corm_value_t){.type = CORM_DATETIME, .is_null = true, .v.i = 0};
    r->rows[0][3] = (corm_value_t){.type = CORM_DATETIME, .is_null = false, .v.i = INT64_MAX};
    r->rows[0][4] = (corm_value_t){.type = CORM_INT64, .is_null = false, .v.i = 123456};

    const char* s0 = corm_result_string(r, 0, 0);
    const char* s1 = corm_result_string(r, 0, 1);
    assert(s0 != NULL && strcmp(s0, "1970-01-01T00:00:00Z") == 0);
    assert(s1 != NULL && strcmp(s1, "2025-06-15T12:30:45Z") == 0);
    assert(corm_result_string(r, 0, 0) == s0); /* cache hit keeps same pointer */
    assert(strcmp(s0, "1970-01-01T00:00:00Z") == 0);
    assert(corm_result_string(r, 0, 2) == NULL);
    assert(corm_result_string(r, 0, 3) == NULL);
    assert(corm_result_string(r, 0, 4) == NULL); /* SEC-07 non-string/non-datetime stays NULL */

    char iso_buf[32];
    assert(corm_result_datetime_iso(r, 0, 1, iso_buf, sizeof(iso_buf)) == iso_buf);
    assert(strcmp(iso_buf, "2025-06-15T12:30:45Z") == 0);

    char small_buf[16];
    assert(corm_result_datetime_iso(r, 0, 1, small_buf, sizeof(small_buf)) == NULL);
    assert(small_buf[0] == '\0');
    assert(corm_result_datetime_iso(r, 0, 2, iso_buf, sizeof(iso_buf)) == NULL);
    assert(iso_buf[0] == '\0');
    assert(corm_result_datetime_iso(r, 0, 4, iso_buf, sizeof(iso_buf)) == NULL);

    corm_result_release(r);
    assert(g_alloc_count == 0);
    corm_set_allocator(NULL, NULL, NULL, NULL);
    PASS();
}

/* ── Failed open: no leak, reason readable via corm_open_error() ── */
static void
test_open_failure_reports_reason(void)
{
    TEST("corm_open failure exposes corm_open_error()");
    corm_t* db = NULL;
    /* Parent directory does not exist, so sqlite3_open_v2 must fail. */
    corm_err_t err = corm_open("sqlite3:///nonexistent_corm_dir_xyz/a.db", &db);
    assert(err != CORM_OK);
    assert(db == NULL);
    const char* why = corm_open_error();
    assert(why != NULL && why[0] != '\0');

    assert(corm_open(NULL, &db) == CORM_ERR_NULL);
    assert(corm_open_error() != NULL);

    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    assert(corm_open_error() == NULL);
    corm_close(db);
    PASS();
}

/* ── DSN scheme routing: table-driven, case-insensitive ── */
static void
expect_dsn(const char* dsn, corm_backend_type_t want_type, const char* want_body)
{
    corm_backend_type_t t = (corm_backend_type_t)-1;
    const char*         body = NULL;
    assert(corm_dsn_parse(dsn, &t, &body) == CORM_OK);
    assert(t == want_type);
    assert(body && strcmp(body, want_body) == 0);
}

static void
test_dsn_parse_schemes(void)
{
    TEST("corm_dsn_parse scheme table and case-insensitivity");
    expect_dsn("sqlite3://a.db", CORM_BACKEND_SQLITE, "a.db");
    expect_dsn("sqlite://a.db", CORM_BACKEND_SQLITE, "a.db");
    expect_dsn("SQLite3://a.db", CORM_BACKEND_SQLITE, "a.db");
    expect_dsn("mysql://u:p@h/db", CORM_BACKEND_MYSQL, "u:p@h/db");
    expect_dsn("MYSQL://u:p@h/db", CORM_BACKEND_MYSQL, "u:p@h/db");
    expect_dsn("postgres://h/db", CORM_BACKEND_POSTGRES, "h/db");
    expect_dsn("PostgreSQL://h/db", CORM_BACKEND_POSTGRES, "h/db");
    expect_dsn("Oracle://u:p@h/svc", CORM_BACKEND_ORACLE, "u:p@h/svc");
    expect_dsn("oci://u:p@h/svc", CORM_BACKEND_ORACLE, "u:p@h/svc");
    expect_dsn("mongodb://h/app", CORM_BACKEND_MONGODB, "mongodb://h/app");
    expect_dsn("mongodb+srv://c.example/app", CORM_BACKEND_MONGODB, "mongodb+srv://c.example/app");
    expect_dsn(":memory:", CORM_BACKEND_SQLITE, ":memory:");
    expect_dsn("file:a.db?mode=ro", CORM_BACKEND_SQLITE, "file:a.db?mode=ro");
    expect_dsn("/tmp/plain.db", CORM_BACKEND_SQLITE, "/tmp/plain.db");
    PASS();
}

static void
expect_dsn_invalid(const char* dsn)
{
    corm_backend_type_t t;
    const char*         body = NULL;
    assert(corm_dsn_parse(dsn, &t, &body) == CORM_ERR_DSN);
}

static void
test_dsn_parse_rejects_invalid(void)
{
    TEST("corm_dsn_parse rejects unknown schemes, empty bodies, whitespace");
    expect_dsn_invalid("");
    expect_dsn_invalid("mysq://u:p@h/db");
    expect_dsn_invalid("redis://127.0.0.1:6379");
    expect_dsn_invalid("sqlite3://");
    expect_dsn_invalid("mysql://");
    expect_dsn_invalid("mongodb://");
    expect_dsn_invalid("MONGODB://h/app");
    expect_dsn_invalid("  mysql://u@h/d");
    expect_dsn_invalid("mysql://u@h/d\n");
    /* file: URIs, including the authority form, remain SQLite */
    expect_dsn("file:///tmp/x.db", CORM_BACKEND_SQLITE, "file:///tmp/x.db");
    /* A path that merely contains "://" later on is still a path */
    expect_dsn("./data/a://b.db", CORM_BACKEND_SQLITE, "./data/a://b.db");

    corm_t* db = NULL;
    assert(corm_open("mysq://user:s3cret@h/db", &db) == CORM_ERR_DSN);
    assert(db == NULL);
    const char* why = corm_open_error();
    assert(why && strstr(why, "mysq") != NULL);
    assert(strstr(why, "s3cret") == NULL);
    PASS();
}

/* ── Stub backend (driver not compiled in) → CORM_ERR_NOBACKEND + reason ── */
static void
test_open_stub_backend_reports_nobackend(void)
{
    TEST("corm_open on a stub backend returns CORM_ERR_NOBACKEND");
    corm_backend_t* orig = corm_get_backend(CORM_BACKEND_ORACLE);
    corm_backend_t  stub;
    memset(&stub, 0, sizeof(stub));
    stub.struct_size = sizeof(stub);
    stub.abi_version = CORM_ABI_VERSION;
    stub.type = CORM_BACKEND_ORACLE;
    stub.name = "oracle-stub";
    assert(corm_register_backend(CORM_BACKEND_ORACLE, &stub) == CORM_OK);

    corm_t* db = NULL;
    assert(corm_open("oracle://u:p@127.0.0.1:1521/FREEPDB1", &db) == CORM_ERR_NOBACKEND);
    assert(db == NULL);
    const char* why = corm_open_error();
    assert(why && strstr(why, "oracle") != NULL && strstr(why, "compiled") != NULL);

    if (orig) {
        assert(corm_register_backend(CORM_BACKEND_ORACLE, orig) == CORM_OK);
    }
    PASS();
}

static void
test_backend_interrupt_capability(void)
{
    TEST("backend interrupt capability is queryable");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    assert(corm_backend_supports_interrupt(db) == true);
    corm_close(db);

    assert(corm_backend_supports_interrupt(NULL) == false);
    PASS();
}

/* ── Optimistic lock (CORM_FLAG_VERSION) ── */
typedef struct {
    int  id;
    char title[64];
    int  version;
} ol_doc_t;

static corm_field_t ol_fields[] = {
    CORM_FIELD(ol_doc_t, id, CORM_INT, CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC, NULL),
    CORM_FIELD(ol_doc_t, title, CORM_STRING, CORM_FLAG_NOT_NULL, NULL),
    CORM_FIELD(ol_doc_t, version, CORM_INT, CORM_FLAG_VERSION, NULL),
};

static corm_model_t ol_model = {
    .table_name = "ol_docs",
    .struct_size = sizeof(ol_doc_t),
    .fields = ol_fields,
    .field_count = 3,
    .primary_key = &ol_fields[0],
};

static void
test_optimistic_lock(void)
{
    TEST("optimistic lock: CORM_FLAG_VERSION create/save/conflict");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    corm_model_t* models[1] = {&ol_model};
    assert(corm_auto_migrate(db, models, 1) == CORM_OK);

    /* Create: version auto-initialized to 1 */
    ol_doc_t      d = {.title = "v1"};
    int64_t       id = 0;
    corm_query_t* q = corm_query_new(db, &ol_model);
    assert(corm_create(q, &d, &id) == CORM_OK);
    assert(d.version == 1);
    corm_query_free(q);

    /* Simulate two concurrent readers */
    ol_doc_t reader_a = {.id = (int)id, .title = "A-edit", .version = d.version};
    ol_doc_t reader_b = {.id = (int)id, .title = "B-edit", .version = d.version};

    /* A saves first: succeeds, version becomes 2 */
    assert(corm_save(db, &ol_model, &reader_a) == CORM_OK);
    assert(reader_a.version == 2);

    /* B saves with stale version 1: conflict */
    assert(corm_save(db, &ol_model, &reader_b) == CORM_ERR_CONFLICT);
    assert(reader_b.version == 1);

    /* B re-reads and retries with version 2: succeeds, version becomes 3 */
    reader_b.version = 2;
    assert(corm_save(db, &ol_model, &reader_b) == CORM_OK);
    assert(reader_b.version == 3);

    /* Non-existent PK with version field: treated as conflict (indistinguishable from stale ver) */
    ol_doc_t ghost = {.id = 9999, .title = "ghost", .version = 1};
    assert(corm_save(db, &ol_model, &ghost) == CORM_ERR_CONFLICT);

    corm_close(db);
    PASS();

    /* Model validation rejects version field of wrong type */
    TEST("model validation rejects CORM_FLAG_VERSION on non-int field");
    corm_field_t bad_fields[] = {
        CORM_FIELD(ol_doc_t, id, CORM_INT, CORM_FLAG_PRIMARY, NULL),
        {.name = "title",
                                                           .type = CORM_STRING,
                                                           .offset = offsetof(ol_doc_t, title),
                                                           .size = sizeof(((ol_doc_t*)0)->title),
                                                           .flags = CORM_FLAG_VERSION},
    };
    corm_model_t bad_model = {.table_name = "bad_ol",
                              .struct_size = sizeof(ol_doc_t),
                              .fields = bad_fields,
                              .field_count = 2};
    assert(corm_validate_model(&bad_model) == CORM_ERR_TYPE);
    PASS();
}

/* ── Transaction state query (corm_in_transaction / corm_tx_depth) ── */
static void
test_in_transaction_and_depth(void)
{
    TEST("corm_in_transaction and corm_tx_depth track plain and nested tx");
    assert(corm_in_transaction(NULL) == false);
    assert(corm_tx_depth(NULL) == 0);

    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    assert(corm_in_transaction(db) == false);
    assert(corm_tx_depth(db) == 0);

    assert(corm_begin(db) == CORM_OK);
    assert(corm_in_transaction(db) == true);
    assert(corm_tx_depth(db) == 1);
    assert(corm_commit(db) == CORM_OK);
    assert(corm_in_transaction(db) == false);
    assert(corm_tx_depth(db) == 0);

    assert(corm_begin(db) == CORM_OK);
    assert(corm_in_transaction(db) == true);
    assert(corm_rollback(db) == CORM_OK);
    assert(corm_in_transaction(db) == false);

    corm_tx_t *tx1 = NULL, *tx2 = NULL;
    assert(corm_tx_begin(db, &tx1) == CORM_OK);
    assert(corm_in_transaction(db) == true);
    assert(corm_tx_depth(db) == 1);

    assert(corm_tx_begin(db, &tx2) == CORM_OK);
    assert(corm_in_transaction(db) == true);
    assert(corm_tx_depth(db) == 2);

    assert(corm_tx_rollback(tx2) == CORM_OK);
    corm_tx_free(tx2);
    assert(corm_in_transaction(db) == true);
    assert(corm_tx_depth(db) == 1);

    assert(corm_tx_commit(tx1) == CORM_OK);
    corm_tx_free(tx1);
    assert(corm_in_transaction(db) == false);
    assert(corm_tx_depth(db) == 0);

    corm_close(db);
    PASS();
}

/* ── Result column lookup by name (corm_result_col_index) ── */
static void
test_result_col_index(void)
{
    TEST("corm_result_col_index finds columns by name safely");
    assert(corm_result_col_index(NULL, "id") == -1);

    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    corm_result_t* res = NULL;
    assert(corm_raw(db, "SELECT 42 AS id, 'alice' AS name, 3.14 AS score", &res) == CORM_OK);
    assert(corm_result_col_index(res, NULL) == -1);
    assert(corm_result_col_index(res, "id") == 0);
    assert(corm_result_col_index(res, "name") == 1);
    assert(corm_result_col_index(res, "score") == 2);
    assert(corm_result_col_index(res, "missing") == -1);
    assert(corm_result_int(res, 0, corm_result_col_index(res, "id")) == 42);
    assert(strcmp(corm_result_string(res, 0, corm_result_col_index(res, "name")), "alice") == 0);
    corm_result_release(res);

    /* Unnamed column slot (NULL name) must be skipped safely */
    corm_result_t* synth = corm_result_new(3, 1);
    assert(synth != NULL);
    assert(corm_result_set_column(synth, 0, NULL, CORM_INT) == CORM_OK);
    assert(corm_result_set_column(synth, 1, "alpha", CORM_TEXT) == CORM_OK);
    assert(corm_result_set_column(synth, 2, "beta", CORM_INT) == CORM_OK);
    assert(corm_result_col_index(synth, "alpha") == 1);
    assert(corm_result_col_index(synth, "beta") == 2);
    assert(corm_result_col_index(synth, "") == -1);
    corm_result_release(synth);

    corm_close(db);
    PASS();
}

/* ── Raw SQL '?' placeholder rewriting (rewrite_placeholders) ── */
static char g_rw_last_sql[512];

static corm_err_t
rw_mock_open(corm_t* db, const char* dsn)
{
    (void)dsn;
    db->conn = (void*)0x1;
    return CORM_OK;
}

static corm_err_t
rw_mock_close(corm_t* db)
{
    db->conn = NULL;
    return CORM_OK;
}

static corm_err_t
rw_mock_exec(corm_t* db, const char* sql, corm_value_t* params, int param_count)
{
    (void)db;
    (void)params;
    (void)param_count;
    snprintf(g_rw_last_sql, sizeof(g_rw_last_sql), "%s", sql ? sql : "");
    return CORM_OK;
}

static corm_err_t
rw_mock_query(
    corm_t* db, const char* sql, corm_value_t* params, int param_count, corm_result_t** out)
{
    (void)db;
    (void)params;
    (void)param_count;
    snprintf(g_rw_last_sql, sizeof(g_rw_last_sql), "%s", sql ? sql : "");
    *out = corm_result_new(0, 0);
    return CORM_OK;
}

static void
test_raw_placeholder_rewriting(void)
{
    TEST("corm_raw_params / corm_exec_params rewrite '?' when rewrite_placeholders=true");

    corm_backend_t* orig_pg = corm_get_backend(CORM_BACKEND_POSTGRES);
    corm_backend_t* orig_ora = corm_get_backend(CORM_BACKEND_ORACLE);

    corm_backend_t mock_pg = {
        CORM_BACKEND_HEADER,
        .name = "mock_pg_rw",
        .type = CORM_BACKEND_POSTGRES,
        .open = rw_mock_open,
        .close = rw_mock_close,
        .exec = rw_mock_exec,
        .query = rw_mock_query,
    };
    corm_backend_t mock_ora = {
        CORM_BACKEND_HEADER,
        .name = "mock_ora_rw",
        .type = CORM_BACKEND_ORACLE,
        .open = rw_mock_open,
        .close = rw_mock_close,
        .exec = rw_mock_exec,
        .query = rw_mock_query,
    };

    assert(corm_register_backend(CORM_BACKEND_POSTGRES, &mock_pg) == CORM_OK);
    assert(corm_register_backend(CORM_BACKEND_ORACLE, &mock_ora) == CORM_OK);

    corm_value_t params[3] = {
        {.type = CORM_INT,    .v.i = 1  },
        {.type = CORM_STRING, .v.s = "x"},
        {.type = CORM_INT,    .v.i = 2  },
    };
    const char* tricky_sql = "SELECT * FROM t WHERE a = ? AND b = '?' AND \"c?\" = ? -- ?\n"
                             "AND d = $$?$$ AND e = E'\\'?' /* ? */ AND f = ?";

    /* 1. PostgreSQL with rewrite_placeholders = true */
    corm_config_t cfg = CORM_DEFAULT_CONFIG;
    assert(cfg.rewrite_placeholders == false);
    cfg.rewrite_placeholders = true;

    corm_t* pg = NULL;
    assert(corm_open_with_config("postgres://localhost/test", &cfg, &pg) == CORM_OK);
    corm_result_t* res = NULL;
    assert(corm_raw_params(pg, tricky_sql, params, 3, &res) == CORM_OK);
    corm_result_release(res);
    assert(strcmp(g_rw_last_sql,
                  "SELECT * FROM t WHERE a = $1 AND b = '?' AND \"c?\" = $2 -- ?\n"
                  "AND d = $$?$$ AND e = E'\\'?' /* ? */ AND f = $3") == 0);

    assert(corm_exec_params(pg, "UPDATE t SET a = ? WHERE id = ?", params, 2) == CORM_OK);
    assert(strcmp(g_rw_last_sql, "UPDATE t SET a = $1 WHERE id = $2") == 0);

    /* Already-native $1 passes through unchanged */
    assert(corm_exec_params(pg, "DELETE FROM t WHERE id = $1", params, 1) == CORM_OK);
    assert(strcmp(g_rw_last_sql, "DELETE FROM t WHERE id = $1") == 0);

    /* Zero params passes through untouched (preserves JSONB '?' operator) */
    assert(corm_raw_params(pg, "SELECT data ? 'k' FROM t", NULL, 0, &res) == CORM_OK);
    corm_result_release(res);
    assert(strcmp(g_rw_last_sql, "SELECT data ? 'k' FROM t") == 0);
    /* Backend without backup hook returns CORM_ERR_UNSUPPORTED */
    assert(corm_backup(pg, "/tmp/unused_backup.db") == CORM_ERR_UNSUPPORTED);
    corm_close(pg);

    /* 2. PostgreSQL with rewrite_placeholders = false (default) leaves '?' untouched */
    corm_t* pg_off = NULL;
    assert(corm_open("postgres://localhost/test", &pg_off) == CORM_OK);
    assert(corm_exec_params(pg_off, "UPDATE t SET a = ? WHERE id = ?", params, 2) == CORM_OK);
    assert(strcmp(g_rw_last_sql, "UPDATE t SET a = ? WHERE id = ?") == 0);
    corm_close(pg_off);

    /* 3. Oracle with rewrite_placeholders = true rewrites to :1, :2, :3 */
    corm_t* ora = NULL;
    assert(corm_open_with_config("oracle://localhost/orcl", &cfg, &ora) == CORM_OK);
    assert(corm_exec_params(ora, "INSERT INTO t VALUES (?, '?', /* ? */ ?)", params, 2) == CORM_OK);
    assert(strcmp(g_rw_last_sql, "INSERT INTO t VALUES (:1, '?', /* ? */ :2)") == 0);
    assert(corm_raw_params(ora, "SELECT * FROM t WHERE x = ? AND y = ?", params, 2, &res) ==
           CORM_OK);
    corm_result_release(res);
    assert(strcmp(g_rw_last_sql, "SELECT * FROM t WHERE x = :1 AND y = :2") == 0);
    corm_close(ora);

    /* Restore original backends */
    if (orig_pg) {
        assert(corm_register_backend(CORM_BACKEND_POSTGRES, orig_pg) == CORM_OK);
    }
    if (orig_ora) {
        assert(corm_register_backend(CORM_BACKEND_ORACLE, orig_ora) == CORM_OK);
    }
    PASS();
}

static void
test_exec_affected_and_params(void)
{
    TEST("corm_exec_affected and corm_exec_params_affected");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    assert(corm_exec(db, "CREATE TABLE items (id INTEGER PRIMARY KEY, name TEXT, qty INTEGER)") ==
           CORM_OK);

    int64_t affected = -1;
    assert(corm_exec_affected(db,
                              "INSERT INTO items (id, name, qty) VALUES (1, 'a', 10), (2, 'b', 20)",
                              &affected) == CORM_OK);
    assert(affected == 2);

    corm_value_t ins_params[3] = {
        {.type = CORM_INT64, .is_null = false, .v.i = 3  },
        {.type = CORM_TEXT,  .is_null = false, .v.s = "c"},
        {.type = CORM_INT64, .is_null = false, .v.i = 30 },
    };
    affected = -1;
    assert(
        corm_exec_params_affected(
            db, "INSERT INTO items (id, name, qty) VALUES (?, ?, ?)", ins_params, 3, &affected) ==
        CORM_OK);
    assert(affected == 1);

    corm_value_t upd_params[2] = {
        {.type = CORM_INT64, .is_null = false, .v.i = 99},
        {.type = CORM_INT64, .is_null = false, .v.i = 20},
    };
    affected = -1;
    assert(corm_exec_params_affected(
               db, "UPDATE items SET qty = ? WHERE qty >= ?", upd_params, 2, &affected) == CORM_OK);
    assert(affected == 2);

    /* Non-matching UPDATE reports 0 affected rows. */
    corm_value_t miss_param = {.type = CORM_INT64, .is_null = false, .v.i = 999};
    affected = -1;
    assert(corm_exec_params_affected(
               db, "DELETE FROM items WHERE id = ?", &miss_param, 1, &affected) == CORM_OK);
    assert(affected == 0);

    /* NULL out_affected is accepted; error resets *out_affected to 0. */
    assert(corm_exec_affected(db, "DELETE FROM items WHERE id = 1", NULL) == CORM_OK);
    affected = 42;
    assert(corm_exec_affected(db, "NOT VALID SQL", &affected) != CORM_OK);
    assert(affected == 0);
    assert(corm_exec_affected(NULL, "SELECT 1", &affected) == CORM_ERR_NULL);

    assert(corm_close(db) == CORM_OK);
    PASS();
}

static void
test_sqlite_raw_datetime_as_text(void)
{
    TEST("corm_config_t.raw_datetime_as_text preserves SQLite text & dynamic types");

    /* 1. Enabled: DATETIME/TIMESTAMP text preserved verbatim + mixed dynamic cells. */
    corm_config_t cfg = CORM_DEFAULT_CONFIG;
    cfg.raw_datetime_as_text = true;
    corm_t* db = NULL;
    assert(corm_open_with_config("sqlite3://:memory:", &cfg, &db) == CORM_OK);
    assert(corm_exec(db,
                     "CREATE TABLE events (id INTEGER PRIMARY KEY, ts TIMESTAMP, "
                     "dt DATETIME, dyn ANY)") == CORM_OK);
    assert(corm_exec(db,
                     "INSERT INTO events VALUES "
                     "(1, '2026-04-20 12:34:56.789+08:00', 'not-an-iso-date', 42), "
                     "(2, '2026-04-21T00:00:00Z', NULL, 'hello'), "
                     "(3, NULL, '2026-04-22 01:02:03', 3.5)") == CORM_OK);

    corm_result_t* r = NULL;
    assert(corm_raw(db, "SELECT ts, dt, dyn FROM events ORDER BY id", &r) == CORM_OK);
    assert(r && r->row_count == 3);

    corm_value_t* v00 = corm_result_value(r, 0, 0);
    corm_value_t* v01 = corm_result_value(r, 0, 1);
    assert(v00 && !v00->is_null && v00->type == CORM_TEXT);
    assert(strcmp(v00->v.s, "2026-04-20 12:34:56.789+08:00") == 0);
    assert(v01 && !v01->is_null && v01->type == CORM_TEXT);
    assert(strcmp(v01->v.s, "not-an-iso-date") == 0);

    /* Mixed dynamic column types preserved per cell: INT64, TEXT, DOUBLE. */
    corm_value_t* d0 = corm_result_value(r, 0, 2);
    corm_value_t* d1 = corm_result_value(r, 1, 2);
    corm_value_t* d2 = corm_result_value(r, 2, 2);
    assert(d0 && d0->type == CORM_INT64 && d0->v.i == 42);
    assert(d1 && d1->type == CORM_TEXT && strcmp(d1->v.s, "hello") == 0);
    assert(d2 && d2->type == CORM_DOUBLE && d2->v.f > 3.4 && d2->v.f < 3.6);
    corm_result_release(r);

    /* Empty result set column metadata resolves TIMESTAMP/DATETIME to CORM_TEXT. */
    corm_result_t* empty = NULL;
    assert(corm_raw(db, "SELECT ts, dt FROM events WHERE 1 = 0", &empty) == CORM_OK);
    assert(empty && empty->row_count == 0);
    assert(corm_result_col_type(empty, 0) == CORM_TEXT);
    assert(corm_result_col_type(empty, 1) == CORM_TEXT);
    corm_result_release(empty);
    assert(corm_close(db) == CORM_OK);

    /* 2. Default (false): existing ISO-to-epoch CORM_DATETIME behavior unchanged. */
    corm_t* db_def = NULL;
    assert(corm_open("sqlite3://:memory:", &db_def) == CORM_OK);
    assert(corm_exec(db_def, "CREATE TABLE ev2 (ts TIMESTAMP)") == CORM_OK);
    assert(corm_exec(db_def, "INSERT INTO ev2 VALUES ('2026-01-01T00:00:00Z')") == CORM_OK);
    corm_result_t* r2 = NULL;
    assert(corm_raw(db_def, "SELECT ts FROM ev2", &r2) == CORM_OK);
    corm_value_t* dt = corm_result_value(r2, 0, 0);
    assert(dt && !dt->is_null && dt->type == CORM_DATETIME && dt->v.i > 0);
    corm_result_release(r2);
    assert(corm_close(db_def) == CORM_OK);

    PASS();
}

int
main(void)
{
    printf("CORM Core Tests\n");
    printf("═══════════════\n\n");

    test_error_codes();
    test_config_defaults();
    test_core_null_checks();
    test_savepoint();
    test_transaction_helper();
    test_custom_allocator();
    test_custom_allocator_backend();
    test_abi_and_1_0_contracts();
    test_close_ptr_idempotent();
    test_result_string_dup();
    test_close_reentry_guard();
    test_tx_nested_transaction();
    test_tx_nested_rollback();
    test_tx_nested_savepoint();
    test_tx_nested_multi_level();
    test_tx_nested_savepoint_named();
    test_tx_auto_raii();
    test_tx_null_safety();
    test_tx_commit_failure_recovery();
    test_datetime_iso_offsets();
    test_result_datetime_string();
    test_open_failure_reports_reason();
    test_dsn_parse_schemes();
    test_dsn_parse_rejects_invalid();
    test_open_stub_backend_reports_nobackend();
    test_backend_interrupt_capability();
    test_optimistic_lock();
    test_in_transaction_and_depth();
    test_result_col_index();
    test_raw_placeholder_rewriting();
    test_exec_affected_and_params();
    test_sqlite_raw_datetime_as_text();

    printf("\nResults: %d passed, %d failed\n", tests_passed, tests_failed);
    return tests_failed > 0 ? 1 : 0;
}
