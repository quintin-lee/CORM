/* test_oracle_integration.c — End-to-end Oracle Database integration test (ODPI-C).
 *
 * Requires CORM_ORACLE_DSN (e.g. oracle://system:oracle@127.0.0.1:1521/FREEPDB1).
 * Skips cleanly with exit code 0 when CORM_ORACLE_DSN is unset.
 */
#include "corm/corm_pub.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    int64_t id;
    char    name[128];
    int     age;
    double  score;
} ora_user_t;

static corm_field_t ora_user_fields[] = {
    CORM_FIELD(ora_user_t, id, CORM_INT64, CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC, NULL),
    CORM_FIELD(ora_user_t, name, CORM_STRING, CORM_FLAG_NOT_NULL | CORM_FLAG_UNIQUE, NULL),
    CORM_FIELD(ora_user_t, age, CORM_INT, 0, "0"),
    CORM_FIELD(ora_user_t, score, CORM_DOUBLE, 0, "0"),
};

static corm_model_t ora_user_model = {
    .table_name = "corm_ora_it_users",
    .struct_size = sizeof(ora_user_t),
    .fields = ora_user_fields,
    .field_count = 4,
    .primary_key = &ora_user_fields[0],
};

int
main(void)
{
    const char* dsn = getenv("CORM_ORACLE_DSN");
    if (!dsn || !dsn[0]) {
        printf("SKIP: CORM_ORACLE_DSN not set\n");
        return 0;
    }

    corm_init();
    corm_t* db = NULL;
    assert(corm_open(dsn, &db) == CORM_OK);
    assert(db != NULL);
    assert(corm_ping(db) == CORM_OK);

    (void)corm_exec(db, "DROP TABLE \"corm_ora_it_users\"");

    corm_model_t* models[1] = {&ora_user_model};
    assert(corm_auto_migrate(db, models, 1) == CORM_OK);
    /* Second auto-migrate must be idempotent even without IF NOT EXISTS. */
    assert(corm_auto_migrate(db, models, 1) == CORM_OK);

    ora_user_t u1 = {.id = 0, .name = "alice", .age = 30, .score = 95.5};
    int64_t    id1 = 0;
    assert(corm_create_one(db, &ora_user_model, &u1, &id1) == CORM_OK);
    assert(id1 > 0);

    ora_user_t batch[3] = {
        {.name = "bob",   .age = 25, .score = 80.0},
        {.name = "carol", .age = 28, .score = 88.5},
        {.name = "dave",  .age = 35, .score = 91.0},
    };
    int inserted = 0;
    assert(corm_create_batch(db, &ora_user_model, batch, 3, 2, &inserted) == CORM_OK);
    assert(inserted == 3);

    corm_query_t* q = corm_query_new(db, &ora_user_model);
    assert(q != NULL);
    corm_query_order(q, "\"age\" ASC");
    corm_query_offset(q, 1);
    corm_query_limit(q, 2);
    corm_result_t* res = NULL;
    assert(corm_find(q, &res) == CORM_OK);
    assert(res != NULL && res->row_count == 2);
    corm_result_release(res);
    corm_query_free(q);

    /* Isolation level + transaction + savepoint rollback */
    assert(corm_set_isolation(db, CORM_ISOLATION_READ_UNCOMMITTED) == CORM_ERR_UNSUPPORTED);
    assert(corm_set_isolation(db, CORM_ISOLATION_SERIALIZABLE) == CORM_OK);
    assert(corm_begin(db) == CORM_OK);
    assert(corm_savepoint(db, "sp1") == CORM_OK);
    ora_user_t u_tmp = {.name = "rollback_me", .age = 99, .score = 1.0};
    assert(corm_create_one(db, &ora_user_model, &u_tmp, NULL) == CORM_OK);
    assert(corm_rollback_to(db, "sp1") == CORM_OK);
    assert(corm_release_savepoint(db, "sp1") == CORM_OK);
    assert(corm_commit(db) == CORM_OK);

    (void)corm_exec(db, "DROP TABLE \"corm_ora_it_users\"");
    assert(corm_close(db) == CORM_OK);
    printf("Oracle integration tests PASSED\n");
    return 0;
}
