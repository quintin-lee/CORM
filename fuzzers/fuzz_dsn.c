/* fuzzers/fuzz_dsn.c — fuzz entry point for MySQL, PostgreSQL, Oracle, and Redis DSN parsers */

#include "../src/internal/corm_internal.h"
#include "corm/corm_pub.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

int
LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
    if (size == 0 || size > 4096) {
        return 0;
    }

    char* copy = (char*)malloc(size + 1);
    if (!copy) {
        return 0;
    }
    memcpy(copy, data, size);
    copy[size] = '\0';

    char err_buf[256];

    corm_mysql_dsn_t my = {0};
    (void)corm_mysql_parse_dsn(copy, &my, err_buf, sizeof(err_buf));

    char pg_conninfo[1024];
    (void)corm_pg_build_conninfo_ex(
        copy, 5000, pg_conninfo, sizeof(pg_conninfo), err_buf, sizeof(err_buf));

    corm_oracle_dsn_t ora = {0};
    if (corm_oracle_parse_dsn(copy, &ora, err_buf, sizeof(err_buf)) == CORM_OK) {
        char ora_conn[1024];
        (void)corm_oracle_build_connect_str(&ora, ora_conn, sizeof(ora_conn));
    }

    corm_redis_dsn_t rd = {0};
    (void)corm_redis_parse_dsn(copy, &rd);

    free(copy);
    return 0;
}
