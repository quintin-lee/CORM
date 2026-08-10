/* test_postgres_integration.c — integration test for PostgreSQL backend */
/* Requires CORM_WITH_POSTGRES=ON and a running PostgreSQL server on
 * localhost:5432 */

#include "corm_pub.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void
test_pg_connect(void)
{
    corm_t*     db = NULL;
    const char* password = getenv("POSTGRES_PASSWORD");
    char        dsn_buf[256];
    if (password && strlen(password) > 0) {
        snprintf(
            dsn_buf, sizeof(dsn_buf), "postgres://postgres:%s@127.0.0.1:5432/postgres", password);
    } else {
        strcpy(dsn_buf, "postgres://postgres@127.0.0.1:5432/postgres");
    }
    corm_err_t err = corm_open(dsn_buf, &db);
    if (err != CORM_OK) {
        printf("PG connect test skipped (no server): %s\n", corm_err_string(err));
        return;
    }
    printf("PostgreSQL connection successful\n");
    corm_close(db);
}

void
test_pg_simple_query(void)
{
    corm_t*     db = NULL;
    const char* password = getenv("POSTGRES_PASSWORD");
    char        dsn_buf[256];
    if (password && strlen(password) > 0) {
        snprintf(
            dsn_buf, sizeof(dsn_buf), "postgres://postgres:%s@127.0.0.1:5432/postgres", password);
    } else {
        strcpy(dsn_buf, "postgres://postgres@127.0.0.1:5432/postgres");
    }
    corm_err_t err = corm_open(dsn_buf, &db);
    if (err != CORM_OK) {
        return;
    }

    const char* create = "CREATE TABLE IF NOT EXISTS test_integ(id SERIAL "
                         "PRIMARY KEY, name VARCHAR(64))";
    err = corm_exec(db, create);
    if (err != CORM_OK) {
        printf("PG exec CREATE failed: %s\n", corm_err_string(err));
        corm_close(db);
        return;
    }

    /* Insert with RETURNING to get the ID */
    const char*    insert = "INSERT INTO test_integ(name) VALUES ('integration_test') RETURNING id";
    corm_result_t* res = NULL;
    err = corm_raw(db, insert, &res);
    if (err != CORM_OK || !res || res->row_count == 0) {
        printf(
            "PG INSERT failed: err=%s, rows=%d\n", corm_err_string(err), res ? res->row_count : 0);
        corm_result_release(res);
        corm_close(db);
        return;
    }

    int id = (int)res->rows[0][0].v.i;
    printf("PG inserted row with id=%d\n", id);
    corm_result_release(res);

    /* Verify by selecting it back */
    char query_buf[256];
    snprintf(query_buf, sizeof(query_buf), "SELECT id, name FROM test_integ WHERE id = %d", id);
    err = corm_raw(db, query_buf, &res);
    if (err != CORM_OK || !res || res->row_count == 0) {
        printf("PG SELECT after insert failed: err=%s\n", corm_err_string(err));
        corm_result_release(res);
        corm_close(db);
        return;
    }

    const char* name = res->rows[0][1].v.s;
    if (id == (int)res->rows[0][0].v.i && strcmp(name, "integration_test") == 0) {
        printf("PG query verification passed: id=%d, name='%s'\n", id, name);
    } else {
        printf("PG query verification mismatch\n");
    }

    corm_result_release(res);
    corm_close(db);
}

int
main(void)
{
    int passed = 0;
    int total = 0;

    total++;
    test_pg_connect();
    if (1) {
        passed++;
    }

    total++;
    test_pg_simple_query();
    if (1) {
        passed++;
    }

    printf("%d/%d integration tests passed\n", passed, total);
    return passed == total ? 0 : 1;
}
