#include "corm/corm_pub.h"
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

static void
test_dsn_percent_decoding(void)
{
    char             err[256];
    corm_mysql_dsn_t md;
    assert(corm_mysql_parse_dsn("u%401:p%3As%2Fw%25d@127.0.0.1:3307/my%20db?"
                                "ssl-ca=%2Ftmp%2Fca%201.pem&ssl-mode=required",
                                &md,
                                err,
                                sizeof(err)) == CORM_OK);
    assert(strcmp(md.user, "u@1") == 0);
    assert(strcmp(md.pass, "p:s/w%d") == 0);
    assert(strcmp(md.host, "127.0.0.1") == 0);
    assert(md.port == 3307);
    assert(strcmp(md.dbname, "my db") == 0);
    assert(strcmp(md.ssl_ca, "/tmp/ca 1.pem") == 0);
    assert(md.ssl_mode == CORM_MYSQL_SSL_REQUIRED);

    /* Embedded NUL or malformed percent encoding must fail closed */
    assert(corm_mysql_parse_dsn("u:p%00x@127.0.0.1/db", &md, err, sizeof(err)) == CORM_ERR_TYPE);
    assert(md.pass[0] == '\0');
    assert(corm_mysql_parse_dsn("u:p%2@127.0.0.1/db", &md, err, sizeof(err)) == CORM_ERR_TYPE);
    assert(corm_mysql_parse_dsn("u:p%ZZ@127.0.0.1/db", &md, err, sizeof(err)) == CORM_ERR_TYPE);

    char conninfo[1024];
    assert(corm_pg_build_conninfo("u%40pg:p%3As%2Fw@127.0.0.1:5433/db%20one?"
                                  "application_name=my%20app%2Fv1",
                                  conninfo,
                                  sizeof(conninfo),
                                  err,
                                  sizeof(err)) == CORM_OK);
    assert(strstr(conninfo, "user='u@pg'") != NULL);
    assert(strstr(conninfo, "password='p:s/w'") != NULL);
    assert(strstr(conninfo, "dbname='db one'") != NULL);
    assert(strstr(conninfo, "application_name='my app/v1'") != NULL);

    assert(corm_pg_build_conninfo(
               "u:p%00@127.0.0.1/db", conninfo, sizeof(conninfo), err, sizeof(err)) ==
           CORM_ERR_TYPE);
    assert(corm_pg_build_conninfo(
               "u:p%GG@127.0.0.1/db", conninfo, sizeof(conninfo), err, sizeof(err)) ==
           CORM_ERR_TYPE);
}

static void
test_placeholder_detection(void)
{
    printf("  test_placeholder_detection...\n");
    assert(corm_find_next_placeholder(NULL, CORM_BACKEND_MYSQL) == NULL);
    assert(corm_find_next_placeholder("SELECT 'what?' FROM `t?` -- ?\n/* ? */",
                                      CORM_BACKEND_MYSQL) == NULL);
    assert(corm_find_next_placeholder("SELECT '\\'?' FROM t", CORM_BACKEND_MYSQL) == NULL);
    const char* q =
        corm_find_next_placeholder("INSERT INTO test_integ(name) VALUES (?)", CORM_BACKEND_MYSQL);
    assert(q != NULL && *q == '?');
}

int
main(void)
{
    printf("=== Backend Drivers Unit Tests ===\n");
    test_builtin_and_validation();
    test_replace_and_capacity();
    test_dsn_percent_decoding();
    test_placeholder_detection();
    printf("All backend driver tests PASSED\n");
    return 0;
}