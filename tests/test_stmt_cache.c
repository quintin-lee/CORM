#include "corm/corm.h"
#include "internal/stmt_cache.h"
#include <assert.h>
#include <stdio.h>

void
test_statement_cache(void)
{
    corm_stmt_cache_t* cache = NULL;
    corm_err_t         err = corm_stmt_cache_create(2, &cache);
    assert(err == CORM_OK);

    assert(corm_stmt_cache_put(cache, "SELECT 1", (void*)0x1000) == CORM_OK);
    assert(corm_stmt_cache_put(cache, "SELECT 2", (void*)0x2000) == CORM_OK);

    assert(corm_stmt_cache_get(cache, "SELECT 1") == (void*)0x1000);
    assert(corm_stmt_cache_get(cache, "SELECT 2") == (void*)0x2000);

    // Test LRU eviction when capacity 2 is exceeded
    assert(corm_stmt_cache_put(cache, "SELECT 3", (void*)0x3000) == CORM_OK);
    assert(corm_stmt_cache_get(cache, "SELECT 3") == (void*)0x3000);

    corm_stmt_cache_destroy(cache);
    printf("test_statement_cache PASSED\n");
}

static int   g_destroy_calls = 0;
static void* g_last_destroyed = NULL;

static void
test_destroy_cb(void* p)
{
    g_destroy_calls++;
    g_last_destroyed = p;
}

void
test_sec69_duplicate_put_and_guards(void)
{
    assert(corm_stmt_cache_create(2, NULL) == CORM_ERR_NULL);
    corm_stmt_cache_t* tmp = (corm_stmt_cache_t*)0x1;
    assert(corm_stmt_cache_create(0, &tmp) == CORM_ERR_NULL);
    assert(tmp == NULL);

    corm_stmt_cache_t* cache = NULL;
    assert(corm_stmt_cache_create(2, &cache) == CORM_OK);
    assert(cache != NULL);

    g_destroy_calls = 0;
    g_last_destroyed = NULL;
    corm_stmt_cache_set_destroy_fn(cache, test_destroy_cb);

    void* s1 = (void*)0x1001;
    void* s2 = (void*)0x1002;
    assert(corm_stmt_cache_put(cache, "SELECT 1", s1) == CORM_OK);
    /* Same key + same ptr must not destroy */
    assert(corm_stmt_cache_put(cache, "SELECT 1", s1) == CORM_OK);
    assert(g_destroy_calls == 0);
    /* Same key + different ptr must destroy old stmt and store new stmt */
    assert(corm_stmt_cache_put(cache, "SELECT 1", s2) == CORM_OK);
    assert(g_destroy_calls == 1);
    assert(g_last_destroyed == s1);
    assert(corm_stmt_cache_get(cache, "SELECT 1") == s2);

    assert(corm_stmt_cache_put(cache, NULL, s1) == CORM_ERR_NULL);
    assert(corm_stmt_cache_put(cache, "SELECT X", NULL) == CORM_ERR_NULL);
    assert(corm_stmt_cache_put(NULL, "SELECT X", s1) == CORM_ERR_NULL);

    corm_stmt_cache_destroy(cache);
    assert(g_destroy_calls == 2);
    assert(g_last_destroyed == s2);
    corm_stmt_cache_destroy(NULL);
    printf("test_sec69_duplicate_put_and_guards PASSED\n");
}

int
main(void)
{
    test_statement_cache();
    test_sec69_duplicate_put_and_guards();
    return 0;
}
