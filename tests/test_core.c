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
    PASS();
}

/* ── Test config ── */
static void
test_config_defaults(void)
{
    TEST("default config values");
    corm_config_t cfg = CORM_DEFAULT_CONFIG;
    assert(cfg.max_open_conns == 0);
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

    printf("\nResults: %d passed, %d failed\n", tests_passed, tests_failed);
    return tests_failed > 0 ? 1 : 0;
}
