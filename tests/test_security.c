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

int
main(void)
{
    printf("Running CORM Security Regression Tests:\n");
    corm_init();

    test_sec03_mysql_escape_ident();

    printf("All security tests passed!\n");
    return 0;
}
