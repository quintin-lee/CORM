/* test_postgres_integration.c — integration test for PostgreSQL backend */
/* Requires CORM_WITH_POSTGRES=ON and a running PostgreSQL server on
 * localhost:5432 */

#include "corm_pub.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
build_pg_dsn(char* buf, size_t buf_sz)
{
    const char* password = getenv("POSTGRES_PASSWORD");
    if (password && password[0] != '\0') {
        snprintf(buf, buf_sz, "postgres://postgres:%s@127.0.0.1:5432/postgres", password);
    } else {
        snprintf(buf, buf_sz, "postgres://postgres@127.0.0.1:5432/postgres");
    }
}

static int
test_pg_connect(void)
{
    corm_t* db = NULL;
    char    dsn_buf[256];
    build_pg_dsn(dsn_buf, sizeof(dsn_buf));

    corm_err_t err = corm_open(dsn_buf, &db);
    if (err != CORM_OK || !db) {
        fprintf(stderr, "PG connect test failed: %s\n", corm_err_string(err));
        return 0;
    }
    if (corm_ping(db) != CORM_OK) {
        fprintf(stderr, "PG ping test failed\n");
        corm_close(db);
        return 0;
    }
    printf("PostgreSQL connection successful\n");
    corm_close(db);
    return 1;
}

static int
test_pg_simple_query(void)
{
    corm_t* db = NULL;
    char    dsn_buf[256];
    build_pg_dsn(dsn_buf, sizeof(dsn_buf));

    corm_err_t err = corm_open(dsn_buf, &db);
    if (err != CORM_OK || !db) {
        fprintf(stderr, "PG open failed: %s\n", corm_err_string(err));
        return 0;
    }

    const char* create = "CREATE TABLE IF NOT EXISTS test_integ(id SERIAL "
                         "PRIMARY KEY, name VARCHAR(64))";
    err = corm_exec(db, create);
    if (err != CORM_OK) {
        fprintf(stderr, "PG exec CREATE failed: %s\n", corm_err_string(err));
        corm_close(db);
        return 0;
    }

    /* Insert with RETURNING to get the ID */
    const char*    insert = "INSERT INTO test_integ(name) VALUES ('integration_test') RETURNING id";
    corm_result_t* res = NULL;
    err = corm_raw(db, insert, &res);
    if (err != CORM_OK || !res || res->row_count == 0) {
        fprintf(stderr,
                "PG INSERT failed: err=%s, rows=%d\n",
                corm_err_string(err),
                res ? res->row_count : 0);
        corm_result_release(res);
        corm_close(db);
        return 0;
    }

    int64_t id = corm_result_int(res, 0, 0);
    printf("PG inserted row with id=%lld\n", (long long)id);
    corm_result_release(res);

    /* Verify by selecting it back with parameter binding */
    corm_value_t id_p = {.type = CORM_INT64, .is_null = false, .v.i = id};
    err = corm_raw_params(db, "SELECT id, name FROM test_integ WHERE id = $1", &id_p, 1, &res);
    if (err != CORM_OK || !res || res->row_count == 0) {
        fprintf(stderr, "PG SELECT after insert failed: err=%s\n", corm_err_string(err));
        corm_result_release(res);
        corm_close(db);
        return 0;
    }

    const char* name = corm_result_string(res, 0, 1);
    if (id == corm_result_int(res, 0, 0) && name && strcmp(name, "integration_test") == 0) {
        printf("PG query verification passed: id=%lld, name='%s'\n", (long long)id, name);
    } else {
        fprintf(stderr, "PG query verification mismatch\n");
        corm_result_release(res);
        corm_close(db);
        return 0;
    }

    corm_result_release(res);

    /* PROD-08: NUMERIC/SUM/AVG, TIMESTAMPTZ & non-NULL empty BYTEA round-trip */
    if (corm_exec(db,
                  "CREATE TABLE IF NOT EXISTS test_types_prod08("
                  "id SERIAL PRIMARY KEY, amt NUMERIC(10,2), ts TIMESTAMPTZ, raw BYTEA)") !=
        CORM_OK) {
        fprintf(stderr, "PG CREATE test_types_prod08 failed\n");
        corm_close(db);
        return 0;
    }
    corm_value_t ins_p[3] = {
        {.type = CORM_DOUBLE,   .is_null = false, .v.f = 42.5                       },
        {.type = CORM_DATETIME, .is_null = false, .v.i = 1700000000LL               },
        {.type = CORM_BLOB,     .is_null = false, .v.blob = {.data = NULL, .len = 0}},
    };
    if (corm_exec_params(
            db, "INSERT INTO test_types_prod08(amt, ts, raw) VALUES ($1, $2, $3)", ins_p, 3) !=
        CORM_OK) {
        fprintf(stderr, "PG INSERT test_types_prod08 failed\n");
        corm_close(db);
        return 0;
    }
    corm_result_t* tres = NULL;
    if (corm_raw(db,
                 "SELECT amt, ts, raw, SUM(amt) OVER (), AVG(amt) OVER () "
                 "FROM test_types_prod08 ORDER BY id DESC LIMIT 1",
                 &tres) != CORM_OK ||
        !tres || tres->row_count != 1) {
        fprintf(stderr, "PG SELECT test_types_prod08 failed\n");
        corm_result_release(tres);
        corm_close(db);
        return 0;
    }
    double  amt = corm_result_double(tres, 0, 0);
    int64_t ts = corm_result_int(tres, 0, 1);
    double  sum_amt = corm_result_double(tres, 0, 3);
    double  avg_amt = corm_result_double(tres, 0, 4);
    if (amt < 42.49 || amt > 42.51 || ts != 1700000000LL || corm_result_is_null(tres, 0, 2) ||
        sum_amt < 42.49 || avg_amt < 42.49) {
        fprintf(stderr, "PG NUMERIC/TIMESTAMPTZ/empty-BYTEA verification mismatch\n");
        corm_result_release(tres);
        corm_close(db);
        return 0;
    }
    corm_result_release(tres);

    corm_close(db);
    return 1;
}

int
main(void)
{
    int passed = 0;
    int total = 0;

    total++;
    passed += test_pg_connect();

    total++;
    passed += test_pg_simple_query();

    printf("%d/%d integration tests passed\n", passed, total);
    return passed == total ? 0 : 1;
}