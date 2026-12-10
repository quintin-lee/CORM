#include "../src/internal/corm_internal.h"
#include "corm_pub.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
test_sec03_mysql_escape_ident(void)
{
    printf("  TEST: [SEC-03] MySQL backtick identifier escape ... ");
    char out[32];
    assert(corm_mysql_escape_ident("users", out, sizeof(out)) == CORM_OK);
    assert(strcmp(out, "users") == 0);

    assert(corm_mysql_escape_ident("a`b``c", out, sizeof(out)) == CORM_OK);
    assert(strcmp(out, "a``b````c") == 0);

    char small[4];
    assert(corm_mysql_escape_ident("a`b", small, sizeof(small)) == CORM_ERR_BOUNDS);
    assert(corm_mysql_escape_ident("", out, sizeof(out)) == CORM_ERR_BOUNDS);
    assert(corm_mysql_escape_ident(NULL, out, sizeof(out)) == CORM_ERR_NULL);
    printf("PASS\n");
}

static void
test_sec04_redis_tls_flag(void)
{
    printf("  TEST: [SEC-04] Redis rediss:// TLS scheme detection ... ");
    corm_redis_dsn_t d = {0};
    assert(corm_redis_parse_dsn("redis://127.0.0.1:6379/1", &d) == CORM_OK);
    assert(!d.use_tls);
    assert(strcmp(d.host, "127.0.0.1") == 0);
    assert(d.port == 6379);
    assert(d.db_index == 1);

    memset(&d, 0, sizeof(d));
    assert(corm_redis_parse_dsn("rediss://user:secret@cache.internal:6380/2", &d) == CORM_OK);
    assert(d.use_tls);
    assert(strcmp(d.user, "user") == 0);
    assert(strcmp(d.pass, "secret") == 0);
    assert(strcmp(d.host, "cache.internal") == 0);
    assert(d.port == 6380);
    assert(d.db_index == 2);

    /* Without hiredis or without TLS support, rediss:// must never downgrade silently */
    corm_cache_t* c = NULL;
    corm_err_t    rerr = corm_cache_redis_open("rediss://127.0.0.1:6379", &c);
    assert(rerr == CORM_ERR_UNSUPPORTED || rerr == CORM_ERR_NOBACKEND);
    assert(c == NULL);
    printf("PASS\n");
}

static void
test_sec05_pg_dsn_sslmode(void)
{
    printf("  TEST: [SEC-05] PostgreSQL DSN query params & sslmode parsing ... ");
    char conninfo[1024];
    char err_buf[256];
    assert(corm_pg_build_conninfo("u:p'\\1@pg.local:5433/mydb?sslmode=require&connect_timeout=5",
                                  conninfo,
                                  sizeof(conninfo),
                                  err_buf,
                                  sizeof(err_buf)) == CORM_OK);
    assert(strstr(conninfo, "dbname='mydb'") != NULL);
    assert(strstr(conninfo, "sslmode='require'") != NULL);
    assert(strstr(conninfo, "connect_timeout='5'") != NULL);
    assert(strstr(conninfo, "password='p\\'\\\\1'") != NULL);
    assert(strstr(conninfo, "dbname='mydb?") == NULL);

    /* Unallowlisted or malformed query params must fail closed */
    assert(
        corm_pg_build_conninfo(
            "u:p@pg.local/db?evil_opt=1", conninfo, sizeof(conninfo), err_buf, sizeof(err_buf)) ==
        CORM_ERR_TYPE);
    assert(corm_pg_build_conninfo(
               "u:p@pg.local/db?sslmode=", conninfo, sizeof(conninfo), err_buf, sizeof(err_buf)) ==
           CORM_ERR_TYPE);
    printf("PASS\n");
}

int
main(void)
{
    printf("Running CORM Security Regression Tests:\n");
    corm_init();

    test_sec03_mysql_escape_ident();
    test_sec04_redis_tls_flag();
    test_sec05_pg_dsn_sslmode();

    printf("All security tests passed!\n");
    return 0;
}
