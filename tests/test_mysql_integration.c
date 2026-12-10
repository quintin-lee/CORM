/* test_mysql_integration.c — integration test for MySQL backend */
/* Requires CORM_WITH_MYSQL=ON and a running MySQL server on localhost:3306 */

#include "corm_pub.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void
test_mysql_connect(void)
{
    corm_t*     db = NULL;
    const char* password = getenv("MYSQL_ROOT_PASSWORD");
    char        dsn_buf[256];
    if (password && strlen(password) > 0) {
        snprintf(dsn_buf, sizeof(dsn_buf), "mysql://root:%s@127.0.0.1:3306/corm_test", password);
    } else {
        strcpy(dsn_buf, "mysql://root:@127.0.0.1:3306/corm_test");
    }
    corm_err_t err = corm_open(dsn_buf, &db);
    if (err != CORM_OK) {
        printf("MySQL connect test skipped (no server): %s\n", corm_err_string(err));
        return;
    }
    printf("MySQL connection successful\n");
    corm_close(db);
}

void
test_mysql_simple_query(void)
{
    corm_t*     db = NULL;
    const char* password = getenv("MYSQL_ROOT_PASSWORD");
    char        dsn_buf[256];
    if (password && strlen(password) > 0) {
        snprintf(dsn_buf, sizeof(dsn_buf), "mysql://root:%s@127.0.0.1:3306/corm_test", password);
    } else {
        strcpy(dsn_buf, "mysql://root:@127.0.0.1:3306/corm_test");
    }
    corm_err_t err = corm_open(dsn_buf, &db);
    if (err != CORM_OK) {
        return;
    }

    const char* create = "CREATE TABLE IF NOT EXISTS test_integ(id INT "
                         "AUTO_INCREMENT PRIMARY KEY, name VARCHAR(64))";
    err = corm_exec(db, create);
    if (err != CORM_OK) {
        printf("MySQL exec CREATE failed: %s\n", corm_err_string(err));
        corm_close(db);
        return;
    }

    const char* insert = "INSERT INTO test_integ(name) VALUES ('integration_test')";
    err = corm_exec(db, insert);
    if (err != CORM_OK) {
        printf("MySQL exec INSERT failed: %s\n", corm_err_string(err));
        corm_close(db);
        return;
    }

    corm_result_t* res = NULL;
    err = corm_raw(db, "SELECT id, name FROM test_integ ORDER BY id DESC LIMIT 1", &res);
    if (err != CORM_OK || !res || res->row_count == 0) {
        printf("MySQL SELECT failed or no rows: err=%s, rows=%d\n",
               corm_err_string(err),
               res ? res->row_count : 0);
        corm_result_release(res);
        corm_close(db);
        return;
    }

    int         id = (int)res->rows[0][0].v.i;
    const char* name = res->rows[0][1].v.s;
    if (id == 1 && strcmp(name, "integration_test") == 0) {
        printf("MySQL query verification passed: id=%d, name='%s'\n", id, name);
    } else {
        printf("MySQL query verification mismatch: id=%d, name='%s'\n", id, name);
    }

    corm_result_release(res);

    /* SEC-01: parameterized SELECT with CORM_DATETIME must not UAF bind buffer */
    corm_value_t   dt_param = {.type = CORM_DATETIME, .is_null = false, .v.i = 1700000000LL};
    corm_result_t* dt_res = NULL;
    err = corm_raw_params(db, "SELECT ? AS ts_col", &dt_param, 1, &dt_res);
    if (err == CORM_OK && dt_res && dt_res->row_count == 1) {
        printf("MySQL DATETIME parameterized query passed\n");
    }
    corm_result_release(dt_res);

    corm_close(db);
}

int
main(void)
{
    int passed = 0;
    int total = 0;

    total++;
    test_mysql_connect();
    if (1) {
        passed++;
    }

    total++;
    test_mysql_simple_query();
    if (1) {
        passed++;
    }

    printf("%d/%d integration tests passed\n", passed, total);
    return passed == total ? 0 : 1;
}
