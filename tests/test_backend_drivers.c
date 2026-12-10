#include "corm_pub.h"
#include "internal/corm_internal.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static int g_custom_open_calls = 0;
static int g_custom_close_calls = 0;
static int g_custom_ping_calls = 0;

static corm_err_t
custom_open(corm_t* db, const char* dsn)
{
    (void)dsn;
    if (db) {
        db->conn = &g_custom_open_calls;
    }
    g_custom_open_calls++;
    return CORM_OK;
}

static corm_err_t
custom_close(corm_t* db)
{
    if (db) {
        db->conn = NULL;
    }
    g_custom_close_calls++;
    return CORM_OK;
}

static corm_err_t
custom_ping(corm_t* db)
{
    (void)db;
    g_custom_ping_calls++;
    return CORM_OK;
}

static void
test_builtin_and_validation(void)
{
    assert(corm_register_backend(CORM_BACKEND_SQLITE, NULL) == CORM_ERR_NULL);

    corm_backend_t wrong_type = {
        .name = "mismatch",
        .type = CORM_BACKEND_MYSQL,
    };
    assert(corm_register_backend(CORM_BACKEND_SQLITE, &wrong_type) == CORM_ERR_TYPE);

    corm_backend_t* sqlite_bt = corm_get_backend(CORM_BACKEND_SQLITE);
    assert(sqlite_bt != NULL);
    assert(sqlite_bt->type == CORM_BACKEND_SQLITE);
    assert(sqlite_bt->open != NULL);
}

static void
test_replace_and_capacity(void)
{
    /* Save original PostgreSQL backend entry (likely stub in local env) to restore later. */
    corm_backend_t* orig_pg = corm_get_backend(CORM_BACKEND_POSTGRES);
    assert(orig_pg != NULL);

    /* Fill remaining slots up to CORM_MAX_BACKENDS (8) using custom enum tags. */
    corm_backend_t extra[8];
    int            added = 0;
    for (int i = 0; i < 8; i++) {
        memset(&extra[i], 0, sizeof(extra[i]));
        extra[i].name = "extra";
        extra[i].type = (corm_backend_type_t)(100 + i);
        corm_err_t rc = corm_register_backend(extra[i].type, &extra[i]);
        if (rc == CORM_OK) {
            added++;
        } else {
            assert(rc == CORM_ERR_GENERIC);
            break;
        }
    }
    assert(added >= 1);

    /* Registry is now full; adding another new type must fail with CORM_ERR_GENERIC. */
    corm_backend_t overflow = {.name = "overflow", .type = (corm_backend_type_t)999};
    assert(corm_register_backend(overflow.type, &overflow) == CORM_ERR_GENERIC);
    assert(corm_get_backend(overflow.type) == NULL);

    /* Replacing an existing backend MUST succeed even when at capacity. */
    corm_backend_t custom_pg = {
        .name = "custom_pg",
        .type = CORM_BACKEND_POSTGRES,
        .open = custom_open,
        .close = custom_close,
        .ping = custom_ping,
    };
    assert(corm_register_backend(CORM_BACKEND_POSTGRES, &custom_pg) == CORM_OK);
    assert(corm_get_backend(CORM_BACKEND_POSTGRES) == &custom_pg);

    g_custom_open_calls = 0;
    g_custom_close_calls = 0;
    g_custom_ping_calls = 0;
    corm_t* db = NULL;
    assert(corm_open("postgres://user@127.0.0.1:5432/app", &db) == CORM_OK);
    assert(db != NULL);
    assert(g_custom_open_calls == 1);
    assert(corm_ping(db) == CORM_OK);
    assert(g_custom_ping_calls == 1);
    assert(corm_close(db) == CORM_OK);
    assert(g_custom_close_calls == 1);

    /* Restore original backend handler. */
    assert(corm_register_backend(CORM_BACKEND_POSTGRES, orig_pg) == CORM_OK);
}

int
main(void)
{
    printf("=== Backend Drivers Unit Tests ===\n");
    test_builtin_and_validation();
    test_replace_and_capacity();
    printf("All backend driver tests PASSED\n");
    return 0;
}