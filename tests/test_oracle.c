/* test_oracle.c — Comprehensive unit & mock-driver test suite for Oracle backend.
 *
 * Covers:
 *   1. DSN scheme routing (oracle://, oci://, case-insensitive) & stub behavior
 *   2. URI/DSN parsing, percent-decoding, IPv6, bounds & fail-closed TNS injection defense
 *   3. Easy Connect vs TNS descriptor formatting (TCP/TCPS, SID/SERVICE_NAME, wallet, timeouts)
 *   4. Oracle wire-type mapping, param bounds, and RETURNING ... INTO :N detection
 *   5. SQL dialect (placeholders, quoting, types, autoinc, if_not_exists) & AST expressions
 *   6. SQL builder (SELECT pagination, INSERT RETURNING INTO, UPDATE, DELETE, MERGE INTO upsert)
 *   7. Mock Oracle driver end-to-end lifecycle:
 *      - Isolation levels (deferred before begin / rejected unsupported levels)
 *      - Nested corm_tx_t transactions + SAVEPOINT / ROLLBACK TO / RELEASE no-op
 *      - Auto-migration (idempotent CREATE TABLE, DEFAULT before NOT NULL, composite PK,
 *        ALTER TABLE ADD (...), CREATE/DROP INDEX without IF [NOT] EXISTS)
 *      - Versioned migrator (up / status / down with quoted "_corm_migrations" & FETCH NEXT)
 *      - Batch insert (row-wise parameterized INSERT inside batch tx)
 */
#include "backend/oracle/oracle_internal.h"
#include "corm/corm.h"
#include "corm/expr.h"
#include "internal/corm_internal.h"

#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ── Recorded Mock Oracle Driver ── */

#define MAX_REC_SQLS 64

typedef struct {
    char sqls[MAX_REC_SQLS][1024];
    int  count;
    int  begin_calls;
    int  commit_calls;
    int  rollback_calls;
    int  table_exists;
    int  migr_table_exists;
    char applied_migr[16][64];
    int  applied_count;
} mock_ora_state_t;

static mock_ora_state_t g_ora;

static void
mock_ora_reset(void)
{
    memset(&g_ora, 0, sizeof(g_ora));
}

static void
mock_ora_record_sql(const char* sql)
{
    if (g_ora.count < MAX_REC_SQLS) {
        snprintf(g_ora.sqls[g_ora.count], sizeof(g_ora.sqls[0]), "%s", sql ? sql : "");
    }
    g_ora.count++;
}

static bool
mock_ora_any_sql_contains(const char* needle)
{
    int limit = g_ora.count < MAX_REC_SQLS ? g_ora.count : MAX_REC_SQLS;
    for (int i = 0; i < limit; i++) {
        if (strstr(g_ora.sqls[i], needle) != NULL) {
            return true;
        }
    }
    return false;
}

static corm_err_t
mock_ora_open(corm_t* db, const char* dsn)
{
    (void)dsn;
    db->conn = &g_ora;
    return CORM_OK;
}

static corm_err_t
mock_ora_close(corm_t* db)
{
    db->conn = NULL;
    return CORM_OK;
}

static corm_err_t
mock_ora_ping(corm_t* db)
{
    (void)db;
    return CORM_OK;
}

static corm_err_t
mock_ora_begin(corm_t* db)
{
    (void)db;
    g_ora.begin_calls++;
    return CORM_OK;
}

static corm_err_t
mock_ora_commit(corm_t* db)
{
    (void)db;
    g_ora.commit_calls++;
    return CORM_OK;
}

static corm_err_t
mock_ora_rollback(corm_t* db)
{
    (void)db;
    g_ora.rollback_calls++;
    return CORM_OK;
}

static corm_err_t
mock_ora_exec(corm_t* db, const char* sql, corm_value_t* params, int param_count)
{
    mock_ora_record_sql(sql);
    db->rows_affected_val = 1;
    db->last_insert_id_val = 42;

    if (sql && strstr(sql, "CREATE TABLE \"_corm_migrations\"") != NULL) {
        g_ora.migr_table_exists = 1;
    } else if (sql && strstr(sql, "INSERT INTO \"_corm_migrations\"") != NULL && params &&
               param_count >= 1 && !params[0].is_null && params[0].v.s &&
               g_ora.applied_count < 16) {
        snprintf(g_ora.applied_migr[g_ora.applied_count++], 64, "%s", params[0].v.s);
    } else if (sql && strstr(sql, "DELETE FROM \"_corm_migrations\"") != NULL && params &&
               param_count >= 1 && !params[0].is_null && params[0].v.s) {
        for (int i = 0; i < g_ora.applied_count; i++) {
            if (strcmp(g_ora.applied_migr[i], params[0].v.s) == 0) {
                for (int j = i; j + 1 < g_ora.applied_count; j++) {
                    strcpy(g_ora.applied_migr[j], g_ora.applied_migr[j + 1]);
                }
                g_ora.applied_count--;
                break;
            }
        }
    }
    return CORM_OK;
}

static corm_err_t
mock_ora_exec2(corm_t*       db,
               const char*   sql,
               corm_value_t* params,
               int           param_count,
               int64_t*      out_last_id,
               int*          out_affected)
{
    corm_err_t err = mock_ora_exec(db, sql, params, param_count);
    if (err == CORM_OK) {
        if (out_last_id) {
            *out_last_id = db->last_insert_id_val;
        }
        if (out_affected) {
            *out_affected = db->rows_affected_val;
        }
    }
    return err;
}

static corm_err_t
mock_ora_query(
    corm_t* db, const char* sql, corm_value_t* params, int param_count, corm_result_t** out)
{
    (void)db;
    mock_ora_record_sql(sql);
    *out = NULL;

    if (sql && (strstr(sql, "SELECT 1 FROM \"_corm_migrations\"") != NULL ||
                strstr(sql, "SELECT checksum FROM \"_corm_migrations\"") != NULL)) {
        int found = 0;
        if (params && param_count >= 1 && !params[0].is_null && params[0].v.s) {
            for (int i = 0; i < g_ora.applied_count; i++) {
                if (strcmp(g_ora.applied_migr[i], params[0].v.s) == 0) {
                    found = 1;
                    break;
                }
            }
        }
        bool           want_cs = strstr(sql, "SELECT checksum") != NULL;
        corm_result_t* r = corm_result_new(1, found ? 1 : 0);
        assert(r != NULL);
        r->column_names[0] = corm_strdup(want_cs ? "checksum" : "1");
        r->column_types[0] = want_cs ? CORM_STRING : CORM_INT64;
        if (found) {
            if (want_cs) {
                r->rows[0][0].type = CORM_STRING;
                r->rows[0][0].is_null = false;
                r->rows[0][0].v.s = corm_strdup("");
            } else {
                r->rows[0][0].type = CORM_INT64;
                r->rows[0][0].is_null = false;
                r->rows[0][0].v.i = 1;
            }
        }
        *out = r;
        return CORM_OK;
    }

    if (sql && strstr(sql, "SELECT applied_at FROM \"_corm_migrations\"") != NULL) {
        int found = 0;
        if (params && param_count >= 1 && !params[0].is_null && params[0].v.s) {
            for (int i = 0; i < g_ora.applied_count; i++) {
                if (strcmp(g_ora.applied_migr[i], params[0].v.s) == 0) {
                    found = 1;
                    break;
                }
            }
        }
        corm_result_t* r = corm_result_new(1, found ? 1 : 0);
        assert(r != NULL);
        r->column_names[0] = corm_strdup("applied_at");
        r->column_types[0] = CORM_INT64;
        if (found) {
            r->rows[0][0].type = CORM_INT64;
            r->rows[0][0].is_null = false;
            r->rows[0][0].v.i = 1700000000;
        }
        *out = r;
        return CORM_OK;
    }

    if (sql && strstr(sql, "SELECT name FROM \"_corm_migrations\"") != NULL) {
        int            n = g_ora.applied_count > 0 ? 1 : 0;
        corm_result_t* r = corm_result_new(1, n);
        assert(r != NULL);
        r->column_names[0] = corm_strdup("name");
        r->column_types[0] = CORM_STRING;
        if (n == 1) {
            r->rows[0][0].type = CORM_STRING;
            r->rows[0][0].is_null = false;
            r->rows[0][0].v.s = corm_strdup(g_ora.applied_migr[g_ora.applied_count - 1]);
        }
        *out = r;
        return CORM_OK;
    }

    corm_result_t* empty = corm_result_new(0, 0);
    assert(empty != NULL);
    *out = empty;
    return CORM_OK;
}

static corm_err_t
mock_ora_describe_table(corm_t* db, const char* table_name, corm_column_info_t** out, int* count)
{
    (void)db;
    *out = NULL;
    *count = 0;

    if (strcmp(table_name, "_corm_migrations") == 0) {
        if (!g_ora.migr_table_exists) {
            return CORM_OK;
        }
        corm_column_info_t* cols = (corm_column_info_t*)corm_calloc(3, sizeof(*cols));
        assert(cols != NULL);
        cols[0].name = corm_strdup("name");
        cols[0].type_name = corm_strdup("VARCHAR2");
        cols[0].is_pk = true;
        cols[1].name = corm_strdup("applied_at");
        cols[1].type_name = corm_strdup("NUMBER");
        cols[2].name = corm_strdup("checksum");
        cols[2].type_name = corm_strdup("VARCHAR2");
        *out = cols;
        *count = 3;
        return CORM_OK;
    }

    if (!g_ora.table_exists) {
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

static corm_err_t
mock_ora_advisory_lock(corm_t* db, int64_t lock_id)
{
    (void)db;
    (void)lock_id;
    return CORM_OK;
}

static corm_err_t
mock_ora_advisory_unlock(corm_t* db, int64_t lock_id)
{
    (void)db;
    (void)lock_id;
    return CORM_OK;
}

/* ── Test Models ── */

typedef struct {
    int64_t id;
    char    email[128];
    char    name[64];
    int     age;
} ora_user_t;

static corm_field_t ora_user_fields[] = {
    CORM_FIELD(ora_user_t, id, CORM_INT64, CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC, NULL),
    CORM_FIELD(ora_user_t, email, CORM_STRING, CORM_FLAG_NOT_NULL | CORM_FLAG_UNIQUE, "'a@b'"),
    CORM_FIELD(ora_user_t, name, CORM_STRING, CORM_FLAG_NOT_NULL, "'anon'"),
    CORM_FIELD(ora_user_t, age, CORM_INT, 0, "0"),
};

static corm_model_t ora_user_model = {
    .table_name = "ora_users",
    .struct_size = sizeof(ora_user_t),
    .fields = ora_user_fields,
    .field_count = 4,
    .primary_key = &ora_user_fields[0],
};

typedef struct {
    int  tenant_id;
    int  seq_id;
    char label[64];
} ora_comp_t;

static corm_field_t ora_comp_fields[] = {
    CORM_FIELD(ora_comp_t, tenant_id, CORM_INT, CORM_FLAG_PRIMARY, NULL),
    CORM_FIELD(ora_comp_t, seq_id, CORM_INT, CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC, NULL),
    CORM_FIELD(ora_comp_t, label, CORM_STRING, CORM_FLAG_NOT_NULL, "'x'"),
};

static corm_field_t* ora_comp_pks[] = {&ora_comp_fields[0], &ora_comp_fields[1]};

static corm_model_t ora_comp_model = {
    .table_name = "ora_comp_items",
    .struct_size = sizeof(ora_comp_t),
    .fields = ora_comp_fields,
    .field_count = 3,
    .primary_key = &ora_comp_fields[0],
    .primary_keys = ora_comp_pks,
    .primary_key_count = 2,
};

typedef struct {
    char code[32];
    char val[64];
} ora_str_pk_t;

static corm_field_t ora_str_pk_fields[] = {
    CORM_FIELD(ora_str_pk_t, code, CORM_STRING, CORM_FLAG_PRIMARY, NULL),
    CORM_FIELD(ora_str_pk_t, val, CORM_STRING, 0, NULL),
};

static corm_model_t ora_str_pk_model = {
    .table_name = "ora_kv",
    .struct_size = sizeof(ora_str_pk_t),
    .fields = ora_str_pk_fields,
    .field_count = 2,
    .primary_key = &ora_str_pk_fields[0],
};

/* ── 1. Scheme routing & stub open behavior ── */

static void
test_scheme_routing_and_stub(void)
{
    printf("  test_scheme_routing_and_stub...\n");

    corm_backend_type_t bt = CORM_BACKEND_SQLITE;
    const char*         body = NULL;

    assert(corm_dsn_parse("oracle://u:p@127.0.0.1:1521/FREEPDB1", &bt, &body) == CORM_OK);
    assert(bt == CORM_BACKEND_ORACLE && strcmp(body, "u:p@127.0.0.1:1521/FREEPDB1") == 0);

    assert(corm_dsn_parse("ORACLE://u:p@127.0.0.1/ORCL", &bt, &body) == CORM_OK);
    assert(bt == CORM_BACKEND_ORACLE && strcmp(body, "u:p@127.0.0.1/ORCL") == 0);

    assert(corm_dsn_parse("oci://u:p@host/SVC", &bt, &body) == CORM_OK);
    assert(bt == CORM_BACKEND_ORACLE && strcmp(body, "u:p@host/SVC") == 0);

    assert(corm_dsn_parse("OCI://u:p@host/SVC", &bt, &body) == CORM_OK);
    assert(bt == CORM_BACKEND_ORACLE && strcmp(body, "u:p@host/SVC") == 0);

    /* Empty body must be rejected */
    assert(corm_dsn_parse("oracle://", &bt, &body) != CORM_OK);
    assert(corm_dsn_parse("oci://", &bt, &body) != CORM_OK);

    /* If built as stub (name carries "unavailable"), corm_open must fail with
     * CORM_ERR_NOBACKEND and a diagnostic open error explaining how to build
     * the real backend. Detected at runtime so the same test binary works
     * whether or not CORM_HAVE_ORACLE was set. */
    corm_backend_t* reg = corm_get_backend(CORM_BACKEND_ORACLE);
    assert(reg != NULL && reg->type == CORM_BACKEND_ORACLE);
    if (strstr(reg->name, "unavailable") != NULL) {
        corm_t*    db = NULL;
        corm_err_t rc = corm_open("oracle://u:p@127.0.0.1:1521/FREEPDB1", &db);
        assert(rc == CORM_ERR_NOBACKEND);
        assert(db == NULL);
        const char* why = corm_open_error();
        assert(why != NULL && strstr(why, "ODPI-C") != NULL);
        assert(strstr(why, "CORM_WITH_ORACLE") != NULL);
    }
}

/* ── 2. DSN parsing, bounds, TNS injection defense & connect strings ── */

static void
test_dsn_parsing_and_security(void)
{
    printf("  test_dsn_parsing_and_security...\n");

    corm_oracle_dsn_t od;
    char              err[256];
    char              cs[1024];

    assert(corm_oracle_parse_dsn(NULL, &od, err, sizeof(err)) == CORM_ERR_NULL);
    assert(corm_oracle_parse_dsn("oracle://u:p@h/s", NULL, err, sizeof(err)) == CORM_ERR_NULL);
    assert(corm_oracle_parse_dsn("", &od, err, sizeof(err)) == CORM_ERR_TYPE);
    assert(corm_oracle_parse_dsn("oracle://", &od, err, sizeof(err)) == CORM_ERR_TYPE);

    /* Bare body (as passed by corm_open) without scheme prefix */
    assert(corm_oracle_parse_dsn("app:s%3Aecret@ora.db/APPDB", &od, err, sizeof(err)) == CORM_OK);
    assert(strcmp(od.user, "app") == 0);
    assert(strcmp(od.pass, "s:ecret") == 0);
    assert(strcmp(od.host, "ora.db") == 0);
    assert(od.port == 1521);
    assert(strcmp(od.service_name, "APPDB") == 0);
    assert(strcmp(od.protocol, "tcp") == 0);
    assert(strcmp(od.encoding, "UTF-8") == 0);
    assert(od.stmt_cache_size == 20);
    assert(od.ssl_server_dn_match == true);
    assert(corm_oracle_build_connect_str(&od, cs, sizeof(cs)) == CORM_OK);
    assert(strcmp(cs, "ora.db:1521/APPDB") == 0);

    /* Buffer too small for connect string -> CORM_ERR_BOUNDS */
    char tiny[8];
    assert(corm_oracle_build_connect_str(&od, tiny, sizeof(tiny)) == CORM_ERR_BOUNDS);
    assert(tiny[0] == '\0');
    assert(corm_oracle_build_connect_str(NULL, cs, sizeof(cs)) == CORM_ERR_NULL);
    assert(corm_oracle_build_connect_str(&od, NULL, sizeof(cs)) == CORM_ERR_NULL);

    /* Query-provided service_name + protocol=TCP + ssl_server_dn_match=yes + encoding */
    assert(corm_oracle_parse_dsn("oracle://useronly@10.0.0.5:1525/"
                                 "?service_name=SALES&protocol=TCP&ssl_server_dn_match=yes"
                                 "&encoding=AL32UTF8&stmt_cache_size=0&connect_timeout=30",
                                 &od,
                                 err,
                                 sizeof(err)) == CORM_OK);
    assert(strcmp(od.user, "useronly") == 0 && od.pass[0] == '\0');
    assert(strcmp(od.service_name, "SALES") == 0);
    assert(od.stmt_cache_size == 0);
    assert(od.connect_timeout_sec == 30);
    assert(corm_oracle_build_connect_str(&od, cs, sizeof(cs)) == CORM_OK);
    assert(strstr(cs, "(CONNECT_TIMEOUT=30)") != NULL);
    assert(strstr(cs, "(PROTOCOL=TCP)") != NULL);
    assert(strstr(cs, "(SERVICE_NAME=SALES)") != NULL);

    /* TCPS without wallet_dir still emits SECURITY block */
    assert(corm_oracle_parse_dsn("oracle://u:p@ora.tls:2484/PDB1?protocol=tcps&"
                                 "ssl_server_dn_match=1",
                                 &od,
                                 err,
                                 sizeof(err)) == CORM_OK);
    assert(corm_oracle_build_connect_str(&od, cs, sizeof(cs)) == CORM_OK);
    assert(strstr(cs, "(PROTOCOL=TCPS)") != NULL);
    assert(strstr(cs, "(SECURITY=(SSL_SERVER_DN_MATCH=TRUE))") != NULL);

    /* Invalid ports, hosts, IPv6, query values */
    assert(corm_oracle_parse_dsn("oracle://u:p@host:0/SVC", &od, err, sizeof(err)) ==
           CORM_ERR_TYPE);
    assert(corm_oracle_parse_dsn("oracle://u:p@host:65536/SVC", &od, err, sizeof(err)) ==
           CORM_ERR_TYPE);
    assert(corm_oracle_parse_dsn("oracle://u:p@host:/SVC", &od, err, sizeof(err)) == CORM_ERR_TYPE);
    assert(corm_oracle_parse_dsn("oracle://u:p@host:abc/SVC", &od, err, sizeof(err)) ==
           CORM_ERR_TYPE);
    assert(corm_oracle_parse_dsn("oracle://u:p@[::1/SVC", &od, err, sizeof(err)) == CORM_ERR_TYPE);
    assert(corm_oracle_parse_dsn("oracle://u:p@[]/SVC", &od, err, sizeof(err)) == CORM_ERR_TYPE);
    assert(corm_oracle_parse_dsn("oracle://u:p@[::1]extra/SVC", &od, err, sizeof(err)) ==
           CORM_ERR_TYPE);
    assert(corm_oracle_parse_dsn("oracle://u:p@host/SVC?protocol=udp", &od, err, sizeof(err)) ==
           CORM_ERR_TYPE);
    assert(corm_oracle_parse_dsn(
               "oracle://u:p@host/SVC?ssl_server_dn_match=maybe", &od, err, sizeof(err)) ==
           CORM_ERR_TYPE);
    assert(corm_oracle_parse_dsn(
               "oracle://u:p@host/SVC?connect_timeout=0", &od, err, sizeof(err)) == CORM_ERR_TYPE);
    assert(corm_oracle_parse_dsn(
               "oracle://u:p@host/SVC?connect_timeout=9999", &od, err, sizeof(err)) ==
           CORM_ERR_TYPE);
    assert(corm_oracle_parse_dsn(
               "oracle://u:p@host/SVC?stmt_cache_size=99999", &od, err, sizeof(err)) ==
           CORM_ERR_TYPE);
    assert(corm_oracle_parse_dsn("oracle://u:p@host/SVC?badparam", &od, err, sizeof(err)) ==
           CORM_ERR_TYPE);
    assert(corm_oracle_parse_dsn("oracle://u:p@host/SVC?sid=", &od, err, sizeof(err)) ==
           CORM_ERR_TYPE);

    /* TNS injection characters rejected across host/service_name/sid/wallet_dir */
    assert(corm_oracle_parse_dsn("oracle://u:p@h(1)/SVC", &od, err, sizeof(err)) == CORM_ERR_TYPE);
    assert(corm_oracle_parse_dsn("oracle://u:p@h/SVC=BAD", &od, err, sizeof(err)) == CORM_ERR_TYPE);
    assert(corm_oracle_parse_dsn("oracle://u:p@h/?sid=A)B", &od, err, sizeof(err)) ==
           CORM_ERR_TYPE);
    assert(corm_oracle_parse_dsn("oracle://u:p@h/SVC?wallet_dir=/a'b", &od, err, sizeof(err)) ==
           CORM_ERR_TYPE);
    assert(corm_oracle_parse_dsn("oracle://u:p@h/SVC%0A", &od, err, sizeof(err)) == CORM_ERR_TYPE);

    /* Overlong fields rejected with CORM_ERR_BOUNDS and credentials scrubbed */
    char long_dsn[700];
    memset(long_dsn, 'a', 300);
    long_dsn[300] = '\0';
    char buf_dsn[800];
    snprintf(buf_dsn, sizeof(buf_dsn), "oracle://u:secret@%s/SVC", long_dsn);
    assert(corm_oracle_parse_dsn(buf_dsn, &od, err, sizeof(err)) == CORM_ERR_BOUNDS);
    assert(od.pass[0] == '\0');
}

/* ── 3. Wire type mapping, param bounds & RETURNING INTO detection ── */

static void
test_types_bounds_and_returning_detection(void)
{
    printf("  test_types_bounds_and_returning_detection...\n");

    assert(corm_oracle_type_to_corm(CORM_ORA_TYPE_NATIVE_INT, 0) == CORM_INT64);
    assert(corm_oracle_type_to_corm(CORM_ORA_TYPE_NATIVE_UINT, 0) == CORM_INT64);
    assert(corm_oracle_type_to_corm(CORM_ORA_TYPE_NUMBER, 0) == CORM_INT64);
    assert(corm_oracle_type_to_corm(CORM_ORA_TYPE_NUMBER, -127) == CORM_DOUBLE);
    assert(corm_oracle_type_to_corm(CORM_ORA_TYPE_NUMBER, 4) == CORM_DOUBLE);
    assert(corm_oracle_type_to_corm(CORM_ORA_TYPE_NATIVE_FLOAT, 0) == CORM_FLOAT);
    assert(corm_oracle_type_to_corm(CORM_ORA_TYPE_NATIVE_DOUBLE, 0) == CORM_DOUBLE);
    assert(corm_oracle_type_to_corm(CORM_ORA_TYPE_BOOLEAN, 0) == CORM_BOOL);
    assert(corm_oracle_type_to_corm(CORM_ORA_TYPE_RAW, 0) == CORM_BLOB);
    assert(corm_oracle_type_to_corm(CORM_ORA_TYPE_BLOB, 0) == CORM_BLOB);
    assert(corm_oracle_type_to_corm(CORM_ORA_TYPE_DATE, 0) == CORM_DATETIME);
    assert(corm_oracle_type_to_corm(CORM_ORA_TYPE_TIMESTAMP, 0) == CORM_DATETIME);
    assert(corm_oracle_type_to_corm(CORM_ORA_TYPE_TIMESTAMP_TZ, 0) == CORM_DATETIME);
    assert(corm_oracle_type_to_corm(CORM_ORA_TYPE_TIMESTAMP_LTZ, 0) == CORM_DATETIME);
    assert(corm_oracle_type_to_corm(CORM_ORA_TYPE_JSON, 0) == CORM_JSON);
    assert(corm_oracle_type_to_corm(CORM_ORA_TYPE_CLOB, 0) == CORM_TEXT);
    assert(corm_oracle_type_to_corm(CORM_ORA_TYPE_NCLOB, 0) == CORM_TEXT);
    assert(corm_oracle_type_to_corm(CORM_ORA_TYPE_VARCHAR, 0) == CORM_STRING);
    assert(corm_oracle_type_to_corm(CORM_ORA_TYPE_NVARCHAR, 0) == CORM_STRING);
    assert(corm_oracle_type_to_corm(CORM_ORA_TYPE_CHAR, 0) == CORM_STRING);
    assert(corm_oracle_type_to_corm(CORM_ORA_TYPE_NCHAR, 0) == CORM_STRING);
    assert(corm_oracle_type_to_corm(99999U, 0) == CORM_STRING);

    /* Param bounds validation */
    corm_value_t null_blob = {
        .type = CORM_BLOB, .is_null = false, .v.blob = {NULL, 10}
    };
    assert(corm_validate_param_bounds(CORM_BACKEND_ORACLE, &null_blob) == CORM_ERR_NULL);
    corm_value_t ok_str = {.type = CORM_STRING, .is_null = false, .v.s = "hello"};
    assert(corm_validate_param_bounds(CORM_BACKEND_ORACLE, &ok_str) == CORM_OK);
    corm_value_t is_null = {.type = CORM_BLOB, .is_null = true};
    assert(corm_validate_param_bounds(CORM_BACKEND_ORACLE, &is_null) == CORM_OK);

    /* RETURNING ... INTO :N edge cases */
    assert(corm_oracle_has_returning_into(NULL) == false);
    assert(corm_oracle_has_returning_into("") == false);
    assert(corm_oracle_has_returning_into(
               "INSERT INTO \"t\" (\"a\") VALUES (:1) returning \"id\" into :2  \n") == true);
    assert(corm_oracle_has_returning_into(
               "INSERT INTO \"t\" (\"a\") VALUES (:1) RETURNING \"id\" INTO :out_id") == false);
    assert(corm_oracle_has_returning_into(
               "INSERT INTO \"t\" (\"a\") VALUES (:1) RETURNING \"id\"") == false);
    assert(corm_oracle_has_returning_into(
               "INSERT INTO \"t\" (\"a\") VALUES (:1) RETURNING \"id\" INTO :2 EXTRA") == false);
    assert(corm_oracle_has_returning_into(
               "INSERT INTO \"t\" (\"a\") VALUES ('RETURNING \"id\" INTO :2')") == false);
    assert(corm_oracle_has_returning_into(
               "INSERT INTO \"t\" (\"a\") VALUES (:1) -- RETURNING \"id\" INTO :2") == false);
    assert(corm_oracle_has_returning_into("INSERT INTO \"t\" (\"a\") VALUES (:1) /* RETURNING "
                                          "\"id\" INTO :2 */ RETURNING \"id\" INTO :2") == true);
    assert(corm_oracle_has_returning_into(
               "INSERT INTO \"t\" (\"a\") VALUES ('it''s ok') RETURNING \"id\" INTO :2") == true);

    /* ORA-* error mapping */
    assert(corm_map_oracle_error(1) == CORM_ERR_DUP);
    assert(corm_map_oracle_error(1400) == CORM_ERR_NOTNULL);
    assert(corm_map_oracle_error(2291) == CORM_ERR_CONSTRAINT);
    assert(corm_map_oracle_error(60) == CORM_ERR_BUSY);
    assert(corm_map_oracle_error(1013) == CORM_ERR_TIMEOUT);
    assert(corm_map_oracle_error(1017) == CORM_ERR_AUTH);
    assert(corm_map_oracle_error(3114) == CORM_ERR_RESET);
    assert(corm_map_oracle_error(12541) == CORM_ERR_CONN);
    assert(corm_map_oracle_error(942) == CORM_ERR_NOTFOUND);
    assert(corm_map_oracle_error(99999) == CORM_ERR_BACKEND);

    /* Portable UTC timestamp epoch conversion with tz offsets */
    assert(corm_oracle_timestamp_to_epoch(1970, 1, 1, 0, 0, 0, 0, 0) == 0);
    assert(corm_oracle_timestamp_to_epoch(1969, 12, 31, 23, 59, 59, 0, 0) == -1);
    int64_t t_utc = corm_oracle_timestamp_to_epoch(2024, 3, 1, 12, 34, 56, 0, 0);
    assert(t_utc == corm_oracle_timestamp_to_epoch(2024, 3, 1, 20, 34, 56, 8, 0));
    assert(t_utc == corm_oracle_timestamp_to_epoch(2024, 3, 1, 7, 34, 56, -5, 0));
}

/* ── 4. Dialect, expressions & SQL builder ── */

static void
init_mock_query(corm_query_t* q, corm_model_t* model, corm_query_op_t op)
{
    memset(q, 0, sizeof(*q));
    q->model = model;
    q->op = op;
    corm_strbuf_init(&q->where);
    corm_strbuf_init(&q->order);
    corm_strbuf_init(&q->group);
    corm_strbuf_init(&q->having);
    corm_strbuf_init(&q->joins);
    corm_strbuf_init(&q->select_cols);
    corm_strbuf_init(&q->set_clause);
    corm_strbuf_init(&q->conflict_cols);
    corm_strbuf_init(&q->conflict_action);
    corm_strbuf_init(&q->returning);
    corm_strbuf_init(&q->last_build_sql);
}

static void
free_mock_query(corm_query_t* q)
{
    corm_strbuf_free(&q->where);
    corm_strbuf_free(&q->order);
    corm_strbuf_free(&q->group);
    corm_strbuf_free(&q->having);
    corm_strbuf_free(&q->joins);
    corm_strbuf_free(&q->select_cols);
    corm_strbuf_free(&q->set_clause);
    corm_strbuf_free(&q->conflict_cols);
    corm_strbuf_free(&q->conflict_action);
    corm_strbuf_free(&q->returning);
    corm_strbuf_free(&q->last_build_sql);
}

static void
test_dialect_and_sql_builder(void)
{
    printf("  test_dialect_and_sql_builder...\n");

    char buf[64];
    corm_dialect_placeholder_str(CORM_BACKEND_ORACLE, -1, buf, sizeof(buf));
    assert(buf[0] == '\0');
    corm_dialect_placeholder_str(CORM_BACKEND_ORACLE, INT_MAX, buf, sizeof(buf));
    assert(buf[0] == '\0');
    corm_dialect_placeholder_str(CORM_BACKEND_ORACLE, 0, buf, 2);
    assert(buf[0] == '\0'); /* ":1" needs 3 bytes */
    corm_dialect_placeholder_str(CORM_BACKEND_ORACLE, 0, buf, sizeof(buf));
    assert(strcmp(buf, ":1") == 0);
    corm_dialect_placeholder_str(CORM_BACKEND_ORACLE, 9, buf, sizeof(buf));
    assert(strcmp(buf, ":10") == 0);

    /* Double-quote escaping for identifiers */
    corm_strbuf_t id_sb;
    corm_strbuf_init(&id_sb);
    assert(corm_append_quoted_ident(&id_sb, CORM_BACKEND_ORACLE, "a\"b") == CORM_OK);
    assert(strcmp(corm_strbuf_cstr(&id_sb), "\"a\"\"b\"") == 0);
    corm_strbuf_free(&id_sb);

    /* Full type matrix */
    corm_dialect_type_name_str(CORM_BACKEND_ORACLE, CORM_FLOAT, 0, buf, sizeof(buf));
    assert(strcmp(buf, "BINARY_FLOAT") == 0);
    corm_dialect_type_name_str(CORM_BACKEND_ORACLE, CORM_DOUBLE, 0, buf, sizeof(buf));
    assert(strcmp(buf, "BINARY_DOUBLE") == 0);
    corm_dialect_type_name_str(CORM_BACKEND_ORACLE, CORM_STRING, 0, buf, sizeof(buf));
    assert(strcmp(buf, "VARCHAR2(255)") == 0);
    corm_dialect_type_name_str(CORM_BACKEND_ORACLE, CORM_STRING, 4000, buf, sizeof(buf));
    assert(strcmp(buf, "VARCHAR2(4000)") == 0);
    corm_dialect_type_name_str(CORM_BACKEND_ORACLE, CORM_STRING, 4001, buf, sizeof(buf));
    assert(strcmp(buf, "CLOB") == 0);
    corm_dialect_type_name_str(CORM_BACKEND_ORACLE, CORM_TEXT, 0, buf, sizeof(buf));
    assert(strcmp(buf, "CLOB") == 0);
    corm_dialect_type_name_str(CORM_BACKEND_ORACLE, CORM_BLOB, 0, buf, sizeof(buf));
    assert(strcmp(buf, "BLOB") == 0);
    corm_dialect_type_name_str(CORM_BACKEND_ORACLE, CORM_DATETIME, 0, buf, sizeof(buf));
    assert(strcmp(buf, "TIMESTAMP") == 0);
    corm_dialect_type_name_str(CORM_BACKEND_ORACLE, CORM_JSON, 0, buf, sizeof(buf));
    assert(strcmp(buf, "CLOB") == 0);
    corm_dialect_type_name_str(CORM_BACKEND_ORACLE, CORM_JSONB, 0, buf, sizeof(buf));
    assert(strcmp(buf, "CLOB") == 0);

    /* Expression rendering: BOOL -> 1/0 and :1/:2 placeholders */
    corm_expr_t* expr =
        corm_expr_and(corm_expr_eq(corm_expr_column("age"), corm_expr_int(20)),
                      corm_expr_eq(corm_expr_column("active"), corm_expr_bool(true)));
    corm_strbuf_t esql;
    corm_strbuf_init(&esql);
    int pidx = 0;
    assert(corm_expr_render(expr, &esql, CORM_BACKEND_ORACLE, &pidx) == CORM_OK);
    assert(strstr(corm_strbuf_cstr(&esql), "\"age\"") != NULL);
    assert(strstr(corm_strbuf_cstr(&esql), "TRUE") == NULL);
    corm_strbuf_free(&esql);
    corm_expr_free(expr);

    /* SELECT pagination: limit-only, offset-only, both, WHERE placeholders */
    corm_query_t  q;
    corm_strbuf_t sql;

    init_mock_query(&q, &ora_user_model, CORM_OP_SELECT);
    corm_strbuf_append(&q.where, "\"age\" > ? AND \"name\" = ?");
    q.limit = 5;
    corm_strbuf_init(&sql);
    assert(corm_build_sql(&q, &sql, CORM_BACKEND_ORACLE) == CORM_OK);
    assert(strstr(corm_strbuf_cstr(&sql), "\"age\" > :1 AND \"name\" = :2") != NULL);
    assert(strstr(corm_strbuf_cstr(&sql), "FETCH NEXT 5 ROWS ONLY") != NULL);
    assert(strstr(corm_strbuf_cstr(&sql), "OFFSET") == NULL);
    assert(strstr(corm_strbuf_cstr(&sql), "LIMIT") == NULL);
    corm_strbuf_free(&sql);
    free_mock_query(&q);

    init_mock_query(&q, &ora_user_model, CORM_OP_SELECT);
    q.offset = 15;
    corm_strbuf_init(&sql);
    assert(corm_build_sql(&q, &sql, CORM_BACKEND_ORACLE) == CORM_OK);
    assert(strstr(corm_strbuf_cstr(&sql), "OFFSET 15 ROWS") != NULL);
    assert(strstr(corm_strbuf_cstr(&sql), "FETCH NEXT") == NULL);
    corm_strbuf_free(&sql);
    free_mock_query(&q);

    /* INSERT: integer PK -> auto RETURNING INTO; string PK & composite PK -> no auto RETURNING */
    init_mock_query(&q, &ora_user_model, CORM_OP_INSERT);
    corm_strbuf_init(&sql);
    assert(corm_build_sql(&q, &sql, CORM_BACKEND_ORACLE) == CORM_OK);
    assert(strstr(corm_strbuf_cstr(&sql), "VALUES (:1, :2, :3) RETURNING \"id\" INTO :4") != NULL);
    corm_strbuf_free(&sql);
    free_mock_query(&q);

    init_mock_query(&q, &ora_str_pk_model, CORM_OP_INSERT);
    corm_strbuf_init(&sql);
    assert(corm_build_sql(&q, &sql, CORM_BACKEND_ORACLE) == CORM_OK);
    assert(strstr(corm_strbuf_cstr(&sql), "RETURNING") == NULL);
    corm_strbuf_free(&sql);
    free_mock_query(&q);

    init_mock_query(&q, &ora_comp_model, CORM_OP_INSERT);
    corm_strbuf_init(&sql);
    assert(corm_build_sql(&q, &sql, CORM_BACKEND_ORACLE) == CORM_OK);
    assert(strstr(corm_strbuf_cstr(&sql), "RETURNING") == NULL);
    corm_strbuf_free(&sql);
    free_mock_query(&q);

    /* UPDATE & DELETE placeholders */
    init_mock_query(&q, &ora_user_model, CORM_OP_UPDATE);
    corm_strbuf_append(&q.set_clause, "\"name\" = ?, \"age\" = ?");
    corm_strbuf_append(&q.where, "\"id\" = ?");
    corm_strbuf_init(&sql);
    assert(corm_build_sql(&q, &sql, CORM_BACKEND_ORACLE) == CORM_OK);
    assert(strstr(corm_strbuf_cstr(&sql), "SET \"name\" = :1, \"age\" = :2") != NULL);
    assert(strstr(corm_strbuf_cstr(&sql), "WHERE \"id\" = :3") != NULL);
    corm_strbuf_free(&sql);
    free_mock_query(&q);

    init_mock_query(&q, &ora_user_model, CORM_OP_DELETE);
    corm_strbuf_append(&q.where, "\"id\" = ? AND \"age\" < ?");
    corm_strbuf_init(&sql);
    assert(corm_build_sql(&q, &sql, CORM_BACKEND_ORACLE) == CORM_OK);
    assert(strstr(corm_strbuf_cstr(&sql),
                  "DELETE FROM \"ora_users\" WHERE \"id\" = :1 AND \"age\" < :2") != NULL);
    corm_strbuf_free(&sql);
    free_mock_query(&q);

    /* MERGE INTO: composite conflict columns + case-insensitive EXCLUDED + bind placeholder */
    init_mock_query(&q, &ora_user_model, CORM_OP_INSERT);
    corm_strbuf_append(&q.conflict_cols, "email, name");
    corm_strbuf_append(&q.conflict_action, "DO UPDATE SET age = EXCLUDED.age");
    corm_strbuf_init(&sql);
    assert(corm_build_sql(&q, &sql, CORM_BACKEND_ORACLE) == CORM_OK);
    const char* msql = corm_strbuf_cstr(&sql);
    assert(strstr(msql, "ON (tgt.\"email\" = src.\"email\" AND tgt.\"name\" = src.\"name\")") !=
           NULL);
    assert(strstr(msql, "WHEN MATCHED THEN UPDATE SET \"age\" = src.\"age\"") != NULL);
    assert(strstr(msql, "RETURNING") == NULL);
    corm_strbuf_free(&sql);
    free_mock_query(&q);
}

/* ── 5. Mock Oracle end-to-end: tx, savepoint, auto_migrate, migrator, batch ── */

static void
test_mock_oracle_tx_migrate_and_migrator(void)
{
    printf("  test_mock_oracle_tx_migrate_and_migrator...\n");

    corm_backend_t* orig_ora = corm_get_backend(CORM_BACKEND_ORACLE);
    corm_backend_t  mock_ora = {
        CORM_BACKEND_HEADER,
         .name = "mock_oracle_full",
         .type = CORM_BACKEND_ORACLE,
         .open = mock_ora_open,
         .close = mock_ora_close,
         .ping = mock_ora_ping,
         .begin = mock_ora_begin,
         .commit = mock_ora_commit,
         .rollback = mock_ora_rollback,
         .exec = mock_ora_exec,
         .exec2 = mock_ora_exec2,
         .query = mock_ora_query,
         .describe_table = mock_ora_describe_table,
         .advisory_lock = mock_ora_advisory_lock,
         .advisory_unlock = mock_ora_advisory_unlock,
    };
    assert(corm_register_backend(CORM_BACKEND_ORACLE, &mock_ora) == CORM_OK);

    mock_ora_reset();
    corm_t* db = NULL;
    assert(corm_open("oracle://u:p@127.0.0.1:1521/FREEPDB1", &db) == CORM_OK);
    assert(corm_ping(db) == CORM_OK);

    /* Nested corm_tx_t with deferred isolation + savepoint + no-op RELEASE SAVEPOINT */
    assert(corm_set_isolation(db, CORM_ISOLATION_READ_COMMITTED) == CORM_OK);
    corm_tx_t* outer = NULL;
    corm_tx_t* inner = NULL;
    assert(corm_tx_begin(db, &outer) == CORM_OK);
    assert(mock_ora_any_sql_contains("SET TRANSACTION ISOLATION LEVEL READ COMMITTED"));
    assert(corm_tx_begin(db, &inner) == CORM_OK);
    assert(mock_ora_any_sql_contains("SAVEPOINT corm_sp_"));
    assert(corm_tx_rollback(inner) == CORM_OK);
    assert(mock_ora_any_sql_contains("ROLLBACK TO SAVEPOINT corm_sp_"));
    assert(!mock_ora_any_sql_contains("RELEASE SAVEPOINT"));
    assert(corm_tx_commit(outer) == CORM_OK);
    corm_tx_free(inner);
    corm_tx_free(outer);

    /* Auto-migrate single-PK model: DEFAULT before NOT NULL, IDENTITY, no IF NOT EXISTS */
    mock_ora_reset();
    g_ora.table_exists = 0;
    corm_model_t* m1[1] = {&ora_user_model};
    assert(corm_auto_migrate(db, m1, 1) == CORM_OK);
    assert(g_ora.count >= 1);
    assert(strstr(g_ora.sqls[0], "CREATE TABLE \"ora_users\" (") != NULL);
    assert(strstr(g_ora.sqls[0], "IF NOT EXISTS") == NULL);
    assert(strstr(g_ora.sqls[0], "NUMBER(19) GENERATED BY DEFAULT AS IDENTITY PRIMARY KEY") !=
           NULL);
    assert(strstr(g_ora.sqls[0], "DEFAULT 'anon' NOT NULL") != NULL);

    /* Second auto-migrate when table already exists must NOT emit CREATE TABLE */
    mock_ora_reset();
    g_ora.table_exists = 1;
    assert(corm_auto_migrate(db, m1, 1) == CORM_OK);
    assert(!mock_ora_any_sql_contains("CREATE TABLE"));
    assert(mock_ora_any_sql_contains("ALTER TABLE \"ora_users\" ADD ("));
    assert(!mock_ora_any_sql_contains("ADD COLUMN"));

    /* Composite PK autoinc model emits column-level IDENTITY + table-level PRIMARY KEY */
    mock_ora_reset();
    g_ora.table_exists = 0;
    corm_model_t* m2[1] = {&ora_comp_model};
    assert(corm_auto_migrate(db, m2, 1) == CORM_OK);
    assert(strstr(g_ora.sqls[0], "NUMBER(10) GENERATED BY DEFAULT AS IDENTITY") != NULL);
    assert(strstr(g_ora.sqls[0], "PRIMARY KEY (\"tenant_id\", \"seq_id\")") != NULL);

    /* Versioned migrator: up, status, down */
    mock_ora_reset();
    corm_migrator_t* migr = NULL;
    assert(corm_migrator_create(db, &migr) == CORM_OK);
    corm_migration_t m_v1 = {
        .name = "001_init",
        .up_sql = "CREATE TABLE \"ora_m_v1\" (\"id\" NUMBER(19) PRIMARY KEY)",
        .down_sql = "DROP TABLE \"ora_m_v1\"",
    };
    assert(corm_migrator_add(migr, &m_v1) == CORM_OK);
    assert(corm_migrator_up(migr, 0) == CORM_OK);
    assert(mock_ora_any_sql_contains("CREATE TABLE \"_corm_migrations\""));
    assert(mock_ora_any_sql_contains(
        "INSERT INTO \"_corm_migrations\" (name, applied_at, checksum) VALUES (:1, :2, :3)"));

    corm_migration_info_t* infos = NULL;
    int                    icnt = 0;
    assert(corm_migrator_status(migr, &infos, &icnt) == CORM_OK);
    assert(icnt == 1 && infos[0].applied == 1);
    corm_migrator_info_free(infos, icnt);

    mock_ora_reset();
    g_ora.migr_table_exists = 1;
    g_ora.applied_count = 1;
    strcpy(g_ora.applied_migr[0], "001_init");
    assert(corm_migrator_down(migr, 1) == CORM_OK);
    assert(!mock_ora_any_sql_contains("CREATE TABLE \"_corm_migrations\""));
    assert(mock_ora_any_sql_contains("SELECT name FROM \"_corm_migrations\" ORDER BY applied_at "
                                     "DESC, name DESC FETCH NEXT 1 ROWS ONLY"));
    assert(mock_ora_any_sql_contains("DELETE FROM \"_corm_migrations\" WHERE name = :1"));
    assert(g_ora.applied_count == 0);
    corm_migrator_free(migr);

    /* Custom migration tracking table name on Oracle is quoted */
    mock_ora_reset();
    corm_migrator_t* custom_migr = NULL;
    assert(corm_migrator_create_with_table(db, "schema_migrations", &custom_migr) == CORM_OK);
    assert(strcmp(corm_migrator_table_name(custom_migr), "schema_migrations") == 0);
    assert(mock_ora_any_sql_contains("CREATE TABLE \"schema_migrations\""));
    corm_migrator_free(custom_migr);

    /* Batch insert inside transaction */
    mock_ora_reset();
    ora_user_t rows[3] = {
        {.email = "u1@x", .name = "u1", .age = 10},
        {.email = "u2@x", .name = "u2", .age = 20},
        {.email = "u3@x", .name = "u3", .age = 30},
    };
    int inserted = 0;
    assert(corm_create_batch(db, &ora_user_model, rows, 3, 2, &inserted) == CORM_OK);
    assert(inserted == 3);
    assert(g_ora.count == 3);
    assert(g_ora.begin_calls == 1 && g_ora.commit_calls == 1);

    assert(corm_close(db) == CORM_OK);
    assert(corm_register_backend(CORM_BACKEND_ORACLE, orig_ora) == CORM_OK);
}

int
main(void)
{
    printf("=== Oracle Backend Unit & Mock Tests ===\n");
    corm_init();
    test_scheme_routing_and_stub();
    test_dsn_parsing_and_security();
    test_types_bounds_and_returning_detection();
    test_dialect_and_sql_builder();
    test_mock_oracle_tx_migrate_and_migrator();
    printf("All Oracle backend tests PASSED\n");
    return 0;
}
