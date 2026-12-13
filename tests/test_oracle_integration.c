/* test_oracle_integration.c — End-to-end Oracle Database integration test (ODPI-C).
 *
 * Requires CORM_ORACLE_DSN (e.g. oracle://system:oracle@127.0.0.1:1521/FREEPDB1).
 * Skips cleanly with exit code 0 when CORM_ORACLE_DSN is unset.
 */
#include "corm/corm.h"
#include "corm/expr.h"

#include <assert.h>
#include <pthread.h>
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

typedef struct {
    int64_t id;
    char    name[128];
    int     age;
    double  score;
    char    note[128];
} ora_user_v2_t;

static corm_field_t ora_user_v2_fields[] = {
    CORM_FIELD(ora_user_v2_t, id, CORM_INT64, CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC, NULL),
    CORM_FIELD(ora_user_v2_t, name, CORM_STRING, CORM_FLAG_NOT_NULL | CORM_FLAG_UNIQUE, NULL),
    CORM_FIELD(ora_user_v2_t, age, CORM_INT, 0, "0"),
    CORM_FIELD(ora_user_v2_t, score, CORM_DOUBLE, 0, "0"),
    CORM_FIELD(ora_user_v2_t, note, CORM_STRING, CORM_FLAG_NOT_NULL, "'n/a'"),
};

static corm_model_t ora_user_v2_model = {
    .table_name = "corm_ora_it_users",
    .struct_size = sizeof(ora_user_v2_t),
    .fields = ora_user_v2_fields,
    .field_count = 5,
    .primary_key = &ora_user_v2_fields[0],
};

static void
test_crud_pagination_and_upsert(corm_t* db)
{
    printf("  test_crud_pagination_and_upsert...\n");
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

    /* Pagination: OFFSET + FETCH NEXT */
    corm_query_t* q = corm_query_new(db, &ora_user_model);
    assert(q != NULL);
    corm_query_order(q, "\"age\" ASC");
    corm_query_offset(q, 1);
    corm_query_limit(q, 2);
    corm_result_t* res = NULL;
    assert(corm_find(q, &res) == CORM_OK);
    assert(res != NULL && corm_result_row_count(res) == 2);
    corm_result_release(res);
    corm_query_free(q);

    /* MERGE INTO upsert: DO NOTHING + DO UPDATE SET */
    corm_query_t* uq = corm_query_new(db, &ora_user_model);
    assert(uq != NULL);
    corm_query_on_conflict(uq, "name", "DO NOTHING");
    ora_user_t u_dup = {.name = "alice", .age = 99, .score = 1.0};
    assert(corm_create(uq, &u_dup, NULL) == CORM_OK);
    corm_query_free(uq);

    uq = corm_query_new(db, &ora_user_model);
    assert(uq != NULL);
    corm_query_on_conflict(uq, "name", "DO UPDATE SET \"age\"=excluded.age");
    ora_user_t u_upd = {.name = "alice", .age = 31, .score = 1.0};
    assert(corm_create(uq, &u_upd, NULL) == CORM_OK);
    corm_query_free(uq);

    /* Schema evolution: ALTER TABLE ADD (...) + idempotent index create/drop */
    corm_model_t* m2[1] = {&ora_user_v2_model};
    assert(corm_auto_migrate(db, m2, 1) == CORM_OK);
    assert(corm_create_index(db, "corm_ora_it_users", "age", "idx_ora_it_age", 0) == CORM_OK);
    assert(corm_create_index(db, "corm_ora_it_users", "age", "idx_ora_it_age", 0) == CORM_OK);
    assert(corm_drop_index(db, "idx_ora_it_age") == CORM_OK);
}

static void
test_types_and_error_mapping(corm_t* db)
{
    printf("  test_types_and_error_mapping...\n");

    /* Duplicate unique key maps ORA-00001 to CORM_ERR_DUP */
    ora_user_t u_dup = {.name = "alice", .age = 40, .score = 10.0};
    assert(corm_create_one(db, &ora_user_model, &u_dup, NULL) == CORM_ERR_DUP);
    const corm_error_t* dup_err = corm_get_error(db);
    assert(dup_err != NULL && dup_err->os_errno == 1);

    /* CORM_BLOB (with embedded NULs), CORM_DATETIME, and CORM_JSON round-trip */
    (void)corm_exec(db, "DROP TABLE \"corm_ora_it_types\"");
    assert(corm_exec(db,
                     "CREATE TABLE \"corm_ora_it_types\" "
                     "(\"id\" NUMBER(19) PRIMARY KEY, "
                     "\"payload\" BLOB, "
                     "\"ts\" TIMESTAMP, "
                     "\"meta\" CLOB)") == CORM_OK);

    const unsigned char raw_bytes[6] = {0x00, 0x01, 0xDE, 0xAD, 0xBE, 0xEF};
    const int64_t       epoch_ts = 1709296496LL;
    const char*         json_doc = "{\"k\":1}";
    corm_value_t        ins_params[4] = {
        {.type = CORM_INT64,    .is_null = false, .v.i = 1              },
        {.type = CORM_BLOB,
         .is_null = false,
         .v.blob = {.data = (void*)raw_bytes, .len = sizeof(raw_bytes)} },
        {.type = CORM_DATETIME, .is_null = false, .v.i = epoch_ts       },
        {.type = CORM_JSON,     .is_null = false, .v.s = (char*)json_doc},
    };
    assert(corm_exec_params(db,
                            "INSERT INTO \"corm_ora_it_types\" (\"id\", \"payload\", \"ts\", "
                            "\"meta\") VALUES (:1, :2, :3, :4)",
                            ins_params,
                            4) == CORM_OK);

    corm_value_t sel_params[1] = {
        {.type = CORM_INT64, .is_null = false, .v.i = 1}
    };
    corm_result_t* res = NULL;
    assert(corm_raw_params(db,
                           "SELECT \"payload\", \"ts\", \"meta\" FROM \"corm_ora_it_types\" "
                           "WHERE \"id\" = :1",
                           sel_params,
                           1,
                           &res) == CORM_OK);
    assert(res != NULL && corm_result_row_count(res) == 1);
    corm_value_t* bval = corm_result_value(res, 0, 0);
    assert(bval != NULL && !bval->is_null && bval->type == CORM_BLOB && bval->v.blob.data != NULL &&
           bval->v.blob.len == sizeof(raw_bytes) &&
           memcmp(bval->v.blob.data, raw_bytes, sizeof(raw_bytes)) == 0);
    corm_value_t* tsval = corm_result_value(res, 0, 1);
    assert(tsval != NULL && !tsval->is_null && tsval->type == CORM_DATETIME &&
           tsval->v.i == epoch_ts);
    const char* got_json = corm_result_string(res, 0, 2);
    assert(got_json != NULL && strcmp(got_json, json_doc) == 0);
    corm_result_release(res);

    assert(corm_exec(db, "DROP TABLE \"corm_ora_it_types\"") == CORM_OK);
}

static void
test_tx_isolation_and_migrator(corm_t* db)
{
    printf("  test_tx_isolation_and_migrator...\n");

    assert(corm_set_isolation(db, CORM_ISOLATION_READ_UNCOMMITTED) == CORM_ERR_UNSUPPORTED);
    assert(corm_set_isolation(db, CORM_ISOLATION_REPEATABLE_READ) == CORM_ERR_UNSUPPORTED);
    assert(corm_set_isolation(db, CORM_ISOLATION_SERIALIZABLE) == CORM_OK);

    corm_tx_t* outer = NULL;
    corm_tx_t* inner = NULL;
    assert(corm_tx_begin(db, &outer) == CORM_OK);
    assert(corm_tx_begin(db, &inner) == CORM_OK);
    ora_user_t u_tmp = {.name = "rollback_me", .age = 99, .score = 1.0};
    assert(corm_create_one(db, &ora_user_model, &u_tmp, NULL) == CORM_OK);
    assert(corm_tx_rollback(inner) == CORM_OK);
    assert(corm_tx_commit(outer) == CORM_OK);
    corm_tx_free(inner);
    corm_tx_free(outer);

    /* Verify inner savepoint rollback actually undid the row */
    corm_query_t* q = corm_query_new(db, &ora_user_model);
    assert(q != NULL);
    corm_query_where_expr(q, corm_expr_eq(corm_expr_column("name"), corm_expr_text("rollback_me")));
    corm_result_t* res = NULL;
    assert(corm_find(q, &res) == CORM_OK);
    assert(res != NULL && corm_result_row_count(res) == 0);
    corm_result_release(res);
    corm_query_free(q);

    /* Versioned migrator up -> status -> down */
    (void)corm_exec(db, "DROP TABLE \"corm_ora_it_mig\"");
    (void)corm_exec(db, "DROP TABLE \"_corm_migrations\"");
    corm_migrator_t* migr = NULL;
    assert(corm_migrator_create(db, &migr) == CORM_OK);
    corm_migration_t m_v1 = {
        .name = "001_ora_init",
        .up_sql = "CREATE TABLE \"corm_ora_it_mig\" "
                  "(\"id\" NUMBER(19) PRIMARY KEY, \"tag\" VARCHAR2(64))",
        .down_sql = "DROP TABLE \"corm_ora_it_mig\"",
    };
    assert(corm_migrator_add(migr, &m_v1) == CORM_OK);
    assert(corm_migrator_up(migr, 0) == CORM_OK);

    corm_migration_info_t* infos = NULL;
    int                    icnt = 0;
    assert(corm_migrator_status(migr, &infos, &icnt) == CORM_OK);
    assert(icnt == 1 && infos[0].applied == 1);
    corm_migrator_info_free(infos, icnt);

    assert(corm_migrator_down(migr, 1) == CORM_OK);
    corm_migrator_free(migr);
    (void)corm_exec(db, "DROP TABLE \"_corm_migrations\"");
}

typedef struct {
    corm_pool_t* pool;
    int          id;
    int          ok;
} ora_pool_worker_t;

static void*
ora_pool_worker_fn(void* arg)
{
    ora_pool_worker_t* w = (ora_pool_worker_t*)arg;
    w->ok = 1;
    for (int i = 0; i < 10; i++) {
        corm_t* conn = NULL;
        if (corm_pool_acquire(w->pool, &conn) != CORM_OK || !conn) {
            w->ok = 0;
            break;
        }
        corm_result_t* res = NULL;
        if (corm_raw(conn, "SELECT 1 FROM DUAL", &res) != CORM_OK || !res ||
            corm_result_row_count(res) != 1) {
            w->ok = 0;
        }
        corm_result_release(res);
        (void)corm_pool_release(w->pool, conn);
    }
    return NULL;
}

static void
test_pool_concurrency(const char* dsn)
{
    printf("  test_pool_concurrency...\n");
    corm_config_t cfg = CORM_DEFAULT_CONFIG;
    cfg.max_open_conns = 4;
    cfg.max_idle_conns = 2;
    cfg.timeout_ms = 10000;

    corm_pool_t* pool = NULL;
    assert(corm_pool_create(dsn, &cfg, &pool) == CORM_OK && pool != NULL);

    pthread_t         th[4];
    ora_pool_worker_t args[4];
    for (int i = 0; i < 4; i++) {
        args[i] = (ora_pool_worker_t){.pool = pool, .id = i, .ok = 0};
        assert(pthread_create(&th[i], NULL, ora_pool_worker_fn, &args[i]) == 0);
    }
    for (int i = 0; i < 4; i++) {
        pthread_join(th[i], NULL);
        assert(args[i].ok == 1);
    }
    corm_pool_destroy(pool);
}

static void
test_pool_disconnect_recovery(const char* dsn)
{
    printf("  test_pool_disconnect_recovery...\n");
    corm_config_t cfg = CORM_DEFAULT_CONFIG;
    cfg.max_open_conns = 2;
    cfg.max_idle_conns = 2;
    cfg.timeout_ms = 10000;

    corm_pool_t* pool = NULL;
    assert(corm_pool_create(dsn, &cfg, &pool) == CORM_OK && pool != NULL);

    corm_t*        c1 = NULL;
    corm_result_t* r1 = NULL;
    assert(corm_pool_acquire(pool, &c1) == CORM_OK && c1 != NULL);
    assert(corm_raw(c1,
                    "SELECT sid, serial# FROM v$session WHERE sid = SYS_CONTEXT('USERENV', 'SID')",
                    &r1) == CORM_OK &&
           r1 && corm_result_row_count(r1) == 1);
    int64_t sid1 = corm_result_int(r1, 0, 0);
    int64_t ser1 = corm_result_int(r1, 0, 1);
    corm_result_release(r1);
    assert(corm_pool_release(pool, c1) == CORM_OK);

    /* Terminate the idle pooled session from a separate admin connection */
    corm_t* admin = NULL;
    assert(corm_open(dsn, &admin) == CORM_OK && admin != NULL);
    char kill_sql[128];
    snprintf(kill_sql,
             sizeof(kill_sql),
             "ALTER SYSTEM KILL SESSION '%lld,%lld' IMMEDIATE",
             (long long)sid1,
             (long long)ser1);
    assert(corm_exec(admin, kill_sql) == CORM_OK);
    assert(corm_close(admin) == CORM_OK);

    /* Next acquire must detect the killed session, evict it, and reconnect cleanly */
    corm_t*        c2 = NULL;
    corm_result_t* r2 = NULL;
    assert(corm_pool_acquire(pool, &c2) == CORM_OK && c2 != NULL);
    assert(corm_raw(c2,
                    "SELECT sid, serial# FROM v$session WHERE sid = SYS_CONTEXT('USERENV', 'SID')",
                    &r2) == CORM_OK &&
           r2 && corm_result_row_count(r2) == 1);
    int64_t sid2 = corm_result_int(r2, 0, 0);
    int64_t ser2 = corm_result_int(r2, 0, 1);
    corm_result_release(r2);
    assert(sid2 != sid1 || ser2 != ser1);

    assert(corm_pool_release(pool, c2) == CORM_OK);
    assert(corm_pool_destroy(pool) == CORM_OK);
}

int
main(void)
{
    const char* dsn = getenv("CORM_ORACLE_DSN");
    if (!dsn || !dsn[0]) {
        printf("SKIP: CORM_ORACLE_DSN not set\n");
        return 0;
    }

    printf("=== Oracle Integration Tests ===\n");
    corm_init();
    corm_t* db = NULL;
    assert(corm_open(dsn, &db) == CORM_OK);
    assert(db != NULL);
    assert(corm_ping(db) == CORM_OK);

    (void)corm_exec(db, "DROP TABLE \"corm_ora_it_users\"");
    test_crud_pagination_and_upsert(db);
    test_types_and_error_mapping(db);
    test_tx_isolation_and_migrator(db);
    (void)corm_exec(db, "DROP TABLE \"corm_ora_it_users\"");
    assert(corm_close(db) == CORM_OK);

    test_pool_concurrency(dsn);
    test_pool_disconnect_recovery(dsn);

    printf("Oracle integration tests PASSED\n");
    return 0;
}
