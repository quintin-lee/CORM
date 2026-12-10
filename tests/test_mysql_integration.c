/* test_mysql_integration.c — integration test for MySQL backend */
/* Requires CORM_WITH_MYSQL=ON and a running MySQL server on localhost:3306 */

#include "corm_pub.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
build_mysql_dsn(char* buf, size_t buf_sz)
{
    const char* password = getenv("MYSQL_ROOT_PASSWORD");
    if (password && password[0] != '\0') {
        snprintf(buf, buf_sz, "mysql://root:%s@127.0.0.1:3306/corm_test", password);
    } else {
        snprintf(buf, buf_sz, "mysql://root:@127.0.0.1:3306/corm_test");
    }
}

static int
test_mysql_connect(void)
{
    corm_t* db = NULL;
    char    dsn_buf[256];
    build_mysql_dsn(dsn_buf, sizeof(dsn_buf));

    corm_err_t err = corm_open(dsn_buf, &db);
    if (err != CORM_OK || !db) {
        fprintf(stderr, "MySQL connect test failed: %s\n", corm_err_string(err));
        return 0;
    }
    if (corm_ping(db) != CORM_OK) {
        fprintf(stderr, "MySQL ping test failed\n");
        corm_close(db);
        return 0;
    }
    printf("MySQL connection successful\n");
    corm_close(db);
    return 1;
}

static int
test_mysql_simple_query(void)
{
    corm_t* db = NULL;
    char    dsn_buf[256];
    build_mysql_dsn(dsn_buf, sizeof(dsn_buf));

    corm_err_t err = corm_open(dsn_buf, &db);
    if (err != CORM_OK || !db) {
        fprintf(stderr, "MySQL open failed: %s\n", corm_err_string(err));
        return 0;
    }

    int         ok = 0;
    const char* create = "CREATE TABLE IF NOT EXISTS test_integ(id INT "
                         "AUTO_INCREMENT PRIMARY KEY, name VARCHAR(64))";
    err = corm_exec(db, create);
    if (err != CORM_OK) {
        fprintf(stderr, "MySQL exec CREATE failed: %s\n", corm_err_string(err));
        corm_close(db);
        return 0;
    }

    const char* insert = "INSERT INTO test_integ(name) VALUES ('integration_test')";
    err = corm_exec(db, insert);
    if (err != CORM_OK) {
        fprintf(stderr, "MySQL exec INSERT failed: %s\n", corm_err_string(err));
        corm_close(db);
        return 0;
    }

    corm_result_t* res = NULL;
    err = corm_raw(db, "SELECT id, name FROM test_integ ORDER BY id DESC LIMIT 1", &res);
    if (err != CORM_OK || !res || res->row_count == 0) {
        fprintf(stderr,
                "MySQL SELECT failed or no rows: err=%s, rows=%d\n",
                corm_err_string(err),
                res ? res->row_count : 0);
        corm_result_release(res);
        corm_close(db);
        return 0;
    }

    int64_t     id = corm_result_int(res, 0, 0);
    const char* name = corm_result_string(res, 0, 1);
    if (id <= 0 || !name || strcmp(name, "integration_test") != 0) {
        fprintf(stderr,
                "MySQL query verification mismatch: id=%lld, name='%s'\n",
                (long long)id,
                name ? name : "(null)");
        corm_result_release(res);
        corm_close(db);
        return 0;
    }
    printf("MySQL query verification passed: id=%lld, name='%s'\n", (long long)id, name);
    corm_result_release(res);

    /* SEC-01: parameterized SELECT with CORM_DATETIME must not UAF bind buffer */
    corm_value_t   dt_param = {.type = CORM_DATETIME, .is_null = false, .v.i = 1700000000LL};
    corm_result_t* dt_res = NULL;
    err = corm_raw_params(db, "SELECT ? AS ts_col", &dt_param, 1, &dt_res);
    if (err != CORM_OK || !dt_res || dt_res->row_count != 1) {
        fprintf(stderr, "MySQL DATETIME parameterized query failed: %s\n", corm_err_string(err));
        corm_result_release(dt_res);
        corm_close(db);
        return 0;
    }
    printf("MySQL DATETIME parameterized query passed\n");
    corm_result_release(dt_res);

    /* SEC-02: large (>4KB) TEXT and (>64KB) BLOB via prepared statement */
    if (corm_exec(db,
                  "CREATE TABLE IF NOT EXISTS test_large(id INT AUTO_INCREMENT PRIMARY KEY, "
                  "big_txt LONGTEXT, big_bin LONGBLOB)") != CORM_OK) {
        fprintf(stderr, "MySQL CREATE test_large failed\n");
        corm_close(db);
        return 0;
    }
    size_t         txt_sz = 8192;
    size_t         bin_sz = 80000;
    char*          big_txt = (char*)malloc(txt_sz + 1);
    unsigned char* big_bin = (unsigned char*)malloc(bin_sz);
    if (!big_txt || !big_bin) {
        free(big_txt);
        free(big_bin);
        corm_close(db);
        return 0;
    }
    memset(big_txt, 'A', txt_sz);
    big_txt[txt_sz] = '\0';
    memset(big_bin, 0x5A, bin_sz);
    corm_value_t ins_p[2] = {
        {.type = CORM_TEXT, .is_null = false, .v.s = big_txt             },
        {.type = CORM_BLOB, .is_null = false, .v.blob = {big_bin, bin_sz}},
    };
    err = corm_exec_params(db, "INSERT INTO test_large(big_txt, big_bin) VALUES (?, ?)", ins_p, 2);
    free(big_txt);
    free(big_bin);
    if (err != CORM_OK) {
        fprintf(stderr, "MySQL INSERT test_large failed: %s\n", corm_err_string(err));
        corm_close(db);
        return 0;
    }

    corm_value_t   id_p = {.type = CORM_INT64, .is_null = false, .v.i = 0};
    corm_result_t* lres = NULL;
    err = corm_raw_params(db,
                          "SELECT big_txt, big_bin FROM test_large WHERE id > ? "
                          "ORDER BY id DESC LIMIT 1",
                          &id_p,
                          1,
                          &lres);
    if (err != CORM_OK || !lres || lres->row_count != 1) {
        fprintf(stderr, "MySQL SELECT test_large failed: %s\n", corm_err_string(err));
        corm_result_release(lres);
        corm_close(db);
        return 0;
    }
    const char*   got_txt = corm_result_string(lres, 0, 0);
    corm_value_t* got_bin = corm_result_value(lres, 0, 1);
    if (!got_txt || strlen(got_txt) != txt_sz || !got_bin || got_bin->v.blob.len != bin_sz) {
        fprintf(stderr, "MySQL large TEXT/BLOB verification mismatch\n");
        corm_result_release(lres);
        corm_close(db);
        return 0;
    }
    printf("MySQL large TEXT/BLOB prepared query passed\n");
    corm_result_release(lres);

    /* SEC-34: mismatched prepared parameter counts must return CORM_ERR_BOUNDS */
    corm_value_t   one_p = {.type = CORM_INT, .is_null = false, .v.i = 1};
    corm_result_t* bad_res = NULL;
    if (corm_raw_params(db, "SELECT ? + ? AS s", &one_p, 1, &bad_res) != CORM_ERR_BOUNDS) {
        fprintf(stderr, "Expected CORM_ERR_BOUNDS on param count mismatch\n");
        corm_result_release(bad_res);
        corm_close(db);
        return 0;
    }
    corm_result_release(bad_res);
    if (corm_exec_params(db, "INSERT INTO test_integ(name) VALUES (?)", NULL, 0) !=
        CORM_ERR_BOUNDS) {
        fprintf(stderr, "Expected CORM_ERR_BOUNDS on missing exec param\n");
        corm_close(db);
        return 0;
    }

    ok = 1;
    corm_close(db);
    return ok;
}

int
main(void)
{
    int passed = 0;
    int total = 0;

    total++;
    passed += test_mysql_connect();

    total++;
    passed += test_mysql_simple_query();

    printf("%d/%d integration tests passed\n", passed, total);
    return passed == total ? 0 : 1;
}