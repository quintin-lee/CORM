#include "backend/oracle/oracle_internal.h"
#include "corm/corm.h"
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
        CORM_BACKEND_HEADER,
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
        extra[i].struct_size = sizeof(corm_backend_t);
        extra[i].abi_version = CORM_ABI_VERSION;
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
    corm_backend_t overflow = {
        CORM_BACKEND_HEADER, .name = "overflow", .type = (corm_backend_type_t)999};
    assert(corm_register_backend(overflow.type, &overflow) == CORM_ERR_GENERIC);
    assert(corm_get_backend(overflow.type) == NULL);

    /* Replacing an existing backend MUST succeed even when at capacity. */
    corm_backend_t custom_pg = {
        CORM_BACKEND_HEADER,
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

static char g_ora_last_sql[1024];
static int  g_ora_exec_count = 0;
static int  g_ora_table_exists = 0;

static corm_err_t
mock_oracle_open(corm_t* db, const char* dsn)
{
    (void)dsn;
    db->conn = &g_ora_exec_count;
    return CORM_OK;
}

static corm_err_t
mock_oracle_close(corm_t* db)
{
    db->conn = NULL;
    return CORM_OK;
}

static corm_err_t
mock_oracle_begin(corm_t* db)
{
    (void)db;
    return CORM_OK;
}

static corm_err_t
mock_oracle_commit(corm_t* db)
{
    (void)db;
    return CORM_OK;
}

static corm_err_t
mock_oracle_rollback(corm_t* db)
{
    (void)db;
    return CORM_OK;
}

static corm_err_t
mock_oracle_exec(corm_t* db, const char* sql, corm_value_t* params, int param_count)
{
    (void)db;
    (void)params;
    (void)param_count;
    snprintf(g_ora_last_sql, sizeof(g_ora_last_sql), "%s", sql ? sql : "");
    g_ora_exec_count++;
    return CORM_OK;
}

static corm_err_t
mock_oracle_describe_table(corm_t* db, const char* table_name, corm_column_info_t** out, int* count)
{
    (void)db;
    (void)table_name;
    *out = NULL;
    *count = 0;
    if (!g_ora_table_exists) {
        return CORM_OK;
    }
    corm_column_info_t* cols = (corm_column_info_t*)corm_calloc(1, sizeof(*cols));
    assert(cols != NULL);
    cols[0].name = corm_strdup("id");
    cols[0].type_name = corm_strdup("NUMBER");
    cols[0].is_pk = true;
    *out = cols;
    *count = 1;
    return CORM_OK;
}

typedef struct {
    int64_t id;
    char    name[64];
    int     age;
} mock_ora_row_t;

static corm_field_t mock_ora_fields[] = {
    CORM_FIELD(mock_ora_row_t, id, CORM_INT64, CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC, NULL),
    CORM_FIELD(mock_ora_row_t, name, CORM_STRING, CORM_FLAG_NOT_NULL, "'anon'"),
    CORM_FIELD(mock_ora_row_t, age, CORM_INT, 0, "0"),
};

static corm_model_t mock_ora_model = {
    .table_name = "ora_items",
    .struct_size = sizeof(mock_ora_row_t),
    .fields = mock_ora_fields,
    .field_count = 3,
    .primary_key = &mock_ora_fields[0],
};

static void
test_oracle_dsn_and_types(void)
{
    printf("  test_oracle_dsn_and_types...\n");

    /* Built-in oracle backend (stub or real) must be registered. */
    corm_backend_t* ora_bt = corm_get_backend(CORM_BACKEND_ORACLE);
    assert(ora_bt != NULL);
    assert(ora_bt->type == CORM_BACKEND_ORACLE);

    /* DSN scheme detection */
    corm_backend_type_t bt = CORM_BACKEND_SQLITE;
    const char*         body = NULL;
    assert(corm_dsn_parse("oracle://u:p@127.0.0.1:1521/FREEPDB1", &bt, &body) == CORM_OK);
    assert(bt == CORM_BACKEND_ORACLE);
    assert(strcmp(body, "u:p@127.0.0.1:1521/FREEPDB1") == 0);
    assert(corm_dsn_parse("oci://u:p@db.local/ORCL", &bt, &body) == CORM_OK);
    assert(bt == CORM_BACKEND_ORACLE);
    assert(strcmp(body, "u:p@db.local/ORCL") == 0);

    /* Standard Easy Connect + percent-decoding */
    corm_oracle_dsn_t od;
    char              err[256];
    char              conn_str[1024];
    assert(corm_oracle_parse_dsn(
               "oracle://scott:t%40ger%2F1@db.example.com:1522/FREEPDB1", &od, err, sizeof(err)) ==
           CORM_OK);
    assert(strcmp(od.user, "scott") == 0);
    assert(strcmp(od.pass, "t@ger/1") == 0);
    assert(strcmp(od.host, "db.example.com") == 0);
    assert(od.port == 1522);
    assert(strcmp(od.service_name, "FREEPDB1") == 0);
    assert(corm_oracle_build_connect_str(&od, conn_str, sizeof(conn_str)) == CORM_OK);
    assert(strcmp(conn_str, "db.example.com:1522/FREEPDB1") == 0);

    /* IPv6 + default port 1521 */
    assert(corm_oracle_parse_dsn("oracle://u:p@[::1]/ORCLPDB1", &od, err, sizeof(err)) == CORM_OK);
    assert(strcmp(od.host, "::1") == 0);
    assert(od.port == 1521);
    assert(corm_oracle_build_connect_str(&od, conn_str, sizeof(conn_str)) == CORM_OK);
    assert(strcmp(conn_str, "[::1]:1521/ORCLPDB1") == 0);

    /* TNS descriptor with TCPS, SID, wallet_dir, timeout, stmt_cache_size */
    assert(corm_oracle_parse_dsn("oracle://admin:secret@ora.internal:2484/"
                                 "?sid=ORCL&protocol=tcps&wallet_dir=%2Fetc%2Foracle%2Fwallet"
                                 "&ssl_server_dn_match=false&connect_timeout=15&stmt_cache_size=64"
                                 "&edition=ORA$BASE",
                                 &od,
                                 err,
                                 sizeof(err)) == CORM_OK);
    assert(strcmp(od.sid, "ORCL") == 0);
    assert(strcmp(od.protocol, "tcps") == 0);
    assert(strcmp(od.wallet_dir, "/etc/oracle/wallet") == 0);
    assert(od.ssl_server_dn_match == false);
    assert(od.connect_timeout_sec == 15);
    assert(od.stmt_cache_size == 64);
    assert(strcmp(od.edition, "ORA$BASE") == 0);
    assert(corm_oracle_build_connect_str(&od, conn_str, sizeof(conn_str)) == CORM_OK);
    assert(strstr(conn_str, "(CONNECT_TIMEOUT=15)") != NULL);
    assert(strstr(conn_str, "(PROTOCOL=TCPS)") != NULL);
    assert(strstr(conn_str, "(SID=ORCL)") != NULL);
    assert(strstr(conn_str, "(SSL_SERVER_DN_MATCH=FALSE)") != NULL);
    assert(strstr(conn_str, "(MY_WALLET_DIRECTORY=/etc/oracle/wallet)") != NULL);

    /* Fail-closed security & validation checks */
    assert(corm_oracle_parse_dsn("oracle://u:p%00@127.0.0.1/ORCL", &od, err, sizeof(err)) ==
           CORM_ERR_TYPE);
    assert(od.pass[0] == '\0');
    assert(corm_oracle_parse_dsn("oracle://u:p@127.0.0.1:99999/ORCL", &od, err, sizeof(err)) ==
           CORM_ERR_TYPE);
    assert(corm_oracle_parse_dsn("oracle://u:p@127.0.0.1/", &od, err, sizeof(err)) ==
           CORM_ERR_TYPE);
    assert(corm_oracle_parse_dsn("oracle://u:p@127.0.0.1/ORCL)(INJECT=1", &od, err, sizeof(err)) ==
           CORM_ERR_TYPE);
    assert(corm_oracle_parse_dsn("oracle://u:p@127.0.0.1/ORCL?unknown=1", &od, err, sizeof(err)) ==
           CORM_ERR_TYPE);

    /* Type mapping & RETURNING INTO detection */
    assert(corm_oracle_type_to_corm(CORM_ORA_TYPE_NUMBER, 0) == CORM_INT64);
    assert(corm_oracle_type_to_corm(CORM_ORA_TYPE_NUMBER, 2) == CORM_DOUBLE);
    assert(corm_oracle_type_to_corm(CORM_ORA_TYPE_NATIVE_FLOAT, 0) == CORM_FLOAT);
    assert(corm_oracle_type_to_corm(CORM_ORA_TYPE_NATIVE_DOUBLE, 0) == CORM_DOUBLE);
    assert(corm_oracle_type_to_corm(CORM_ORA_TYPE_BOOLEAN, 0) == CORM_BOOL);
    assert(corm_oracle_type_to_corm(CORM_ORA_TYPE_BLOB, 0) == CORM_BLOB);
    assert(corm_oracle_type_to_corm(CORM_ORA_TYPE_CLOB, 0) == CORM_TEXT);
    assert(corm_oracle_type_to_corm(CORM_ORA_TYPE_TIMESTAMP, 0) == CORM_DATETIME);
    assert(corm_oracle_type_to_corm(CORM_ORA_TYPE_JSON, 0) == CORM_JSON);
    assert(corm_oracle_type_to_corm(CORM_ORA_TYPE_VARCHAR, 0) == CORM_STRING);

    assert(corm_oracle_has_returning_into(
               "INSERT INTO \"t\" (\"a\") VALUES (:1) RETURNING \"id\" INTO :2") == true);
    assert(corm_oracle_has_returning_into("INSERT INTO \"t\" (\"a\") VALUES (:1)") == false);
    assert(corm_oracle_has_returning_into("SELECT 1 FROM DUAL") == false);
}

static void
test_oracle_dialect_and_mock_lifecycle(void)
{
    printf("  test_oracle_dialect_and_mock_lifecycle...\n");

    char buf[64];
    corm_dialect_placeholder_str(CORM_BACKEND_ORACLE, 0, buf, sizeof(buf));
    assert(strcmp(buf, ":1") == 0);
    corm_dialect_placeholder_str(CORM_BACKEND_ORACLE, 4, buf, sizeof(buf));
    assert(strcmp(buf, ":5") == 0);
    assert(strcmp(corm_dialect_quote(CORM_BACKEND_ORACLE, "users"), "\"") == 0);
    assert(strcmp(corm_dialect_if_not_exists(CORM_BACKEND_ORACLE), "") == 0);
    assert(strstr(corm_dialect_autoinc(CORM_BACKEND_ORACLE), "IDENTITY") != NULL);

    corm_dialect_type_name_str(CORM_BACKEND_ORACLE, CORM_INT, 0, buf, sizeof(buf));
    assert(strcmp(buf, "NUMBER(10)") == 0);
    corm_dialect_type_name_str(CORM_BACKEND_ORACLE, CORM_INT64, 0, buf, sizeof(buf));
    assert(strcmp(buf, "NUMBER(19)") == 0);
    corm_dialect_type_name_str(CORM_BACKEND_ORACLE, CORM_STRING, 64, buf, sizeof(buf));
    assert(strcmp(buf, "VARCHAR2(64)") == 0);
    corm_dialect_type_name_str(CORM_BACKEND_ORACLE, CORM_STRING, 8192, buf, sizeof(buf));
    assert(strcmp(buf, "CLOB") == 0);
    corm_dialect_type_name_str(CORM_BACKEND_ORACLE, CORM_BOOL, 0, buf, sizeof(buf));
    assert(strcmp(buf, "NUMBER(1)") == 0);

    /* SELECT pagination & INSERT RETURNING INTO SQL building */
    corm_query_t q;
    memset(&q, 0, sizeof(q));
    q.model = &mock_ora_model;
    q.op = CORM_OP_SELECT;
    q.limit = 10;
    q.offset = 20;
    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    assert(corm_build_sql(&q, &sql, CORM_BACKEND_ORACLE) == CORM_OK);
    assert(strstr(corm_strbuf_cstr(&sql), "OFFSET 20 ROWS FETCH NEXT 10 ROWS ONLY") != NULL);
    corm_strbuf_free(&sql);

    q.op = CORM_OP_INSERT;
    corm_strbuf_init(&sql);
    assert(corm_build_sql(&q, &sql, CORM_BACKEND_ORACLE) == CORM_OK);
    assert(strstr(corm_strbuf_cstr(&sql), "VALUES (:1, :2)") != NULL);
    assert(strstr(corm_strbuf_cstr(&sql), "RETURNING \"id\" INTO :3") != NULL);
    corm_strbuf_free(&sql);
    /* Stack query bypasses corm_query_free(): release the build cache. */
    corm_strbuf_free(&q.last_build_sql);

    /* Mock Oracle backend: tx isolation, savepoint no-op, DDL, batch insert */
    corm_backend_t* orig_ora = corm_get_backend(CORM_BACKEND_ORACLE);
    corm_backend_t  mock_ora = {
        CORM_BACKEND_HEADER,
         .name = "mock_oracle",
         .type = CORM_BACKEND_ORACLE,
         .open = mock_oracle_open,
         .close = mock_oracle_close,
         .begin = mock_oracle_begin,
         .commit = mock_oracle_commit,
         .rollback = mock_oracle_rollback,
         .exec = mock_oracle_exec,
         .describe_table = mock_oracle_describe_table,
    };
    assert(corm_register_backend(CORM_BACKEND_ORACLE, &mock_ora) == CORM_OK);

    corm_t* db = NULL;
    assert(corm_open("oracle://u:p@127.0.0.1:1521/FREEPDB1", &db) == CORM_OK);

    /* Isolation: reject unsupported levels; defer SERIALIZABLE until begin */
    assert(corm_set_isolation(db, CORM_ISOLATION_READ_UNCOMMITTED) == CORM_ERR_UNSUPPORTED);
    assert(corm_set_isolation(db, CORM_ISOLATION_REPEATABLE_READ) == CORM_ERR_UNSUPPORTED);
    assert(corm_set_isolation(db, CORM_ISOLATION_SERIALIZABLE) == CORM_OK);
    g_ora_last_sql[0] = '\0';
    assert(corm_begin(db) == CORM_OK);
    assert(strcmp(g_ora_last_sql, "SET TRANSACTION ISOLATION LEVEL SERIALIZABLE") == 0);
    /* RELEASE SAVEPOINT must succeed as no-op on Oracle without issuing SQL. */
    int before_rel = g_ora_exec_count;
    assert(corm_release_savepoint(db, "sp_ora") == CORM_OK);
    assert(g_ora_exec_count == before_rel);
    assert(corm_release_savepoint(db, "bad;sp") == CORM_ERR_TYPE);
    assert(corm_commit(db) == CORM_OK);

    /* Auto-migrate: CREATE TABLE (no IF NOT EXISTS, DEFAULT before NOT NULL, IDENTITY) */
    g_ora_table_exists = 0;
    corm_model_t* models[1] = {&mock_ora_model};
    assert(corm_auto_migrate(db, models, 1) == CORM_OK);
    /* Last DDL executed during migrate_add_missing_columns adds missing columns via ADD (...) */
    assert(strstr(g_ora_last_sql, "ALTER TABLE \"ora_items\" ADD (") != NULL);
    assert(strstr(g_ora_last_sql, "ADD COLUMN") == NULL);
    assert(strchr(g_ora_last_sql, ';') == NULL);

    /* Batch insert executes one parameterized statement per row on Oracle */
    g_ora_exec_count = 0;
    mock_ora_row_t rows[2] = {
        {.name = "a", .age = 1},
        {.name = "b", .age = 2},
    };
    int inserted = 0;
    assert(corm_create_batch(db, &mock_ora_model, rows, 2, 10, &inserted) == CORM_OK);
    assert(inserted == 2);
    assert(g_ora_exec_count == 2);
    assert(strstr(g_ora_last_sql, "VALUES (:1, :2)") != NULL);

    /* Index create/drop without IF [NOT] EXISTS */
    assert(corm_create_index(db, "ora_items", "age", "idx_ora_age", 0) == CORM_OK);
    assert(strstr(g_ora_last_sql, "IF NOT EXISTS") == NULL);
    assert(corm_drop_index(db, "idx_ora_age") == CORM_OK);
    assert(strcmp(g_ora_last_sql, "DROP INDEX \"idx_ora_age\"") == 0);

    assert(corm_close(db) == CORM_OK);
    assert(corm_register_backend(CORM_BACKEND_ORACLE, orig_ora) == CORM_OK);
}

static void
test_mysql_wire_types(void)
{
    printf("  test_mysql_wire_types...\n");
    assert(corm_mysql_wire_type_to_corm(15, 63) == CORM_BLOB);
    assert(corm_mysql_wire_type_to_corm(15, 33) == CORM_TEXT);
    assert(corm_mysql_wire_type_to_corm(253, 63) == CORM_BLOB);
    assert(corm_mysql_wire_type_to_corm(253, 45) == CORM_TEXT);
    assert(corm_mysql_wire_type_to_corm(254, 63) == CORM_BLOB);
    assert(corm_mysql_wire_type_to_corm(254, 45) == CORM_TEXT);
    assert(corm_mysql_wire_type_to_corm(252, 63) == CORM_BLOB);
    assert(corm_mysql_wire_type_to_corm(252, 45) == CORM_TEXT);
}

int
main(void)
{
    printf("=== Backend Drivers Unit Tests ===\n");
    test_builtin_and_validation();
    test_replace_and_capacity();
    test_dsn_percent_decoding();
    test_placeholder_detection();
    test_oracle_dsn_and_types();
    test_oracle_dialect_and_mock_lifecycle();
    test_mysql_wire_types();
    printf("All backend driver tests PASSED\n");
    return 0;
}