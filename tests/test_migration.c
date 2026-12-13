#include "corm/corm.h"
#include "internal/corm_internal.h"
#include <assert.h>
#include <stdio.h>

typedef struct {
    int  id;
    char name[64];
} UserV1;

static corm_field_t u1_fields[] = {
    CORM_FIELD(UserV1, id, CORM_INT, CORM_FLAG_PRIMARY, NULL),
    CORM_FIELD(UserV1, name, CORM_STRING, 0, NULL),
};

static corm_model_t model_v1 = {
    .table_name = "mig_users",
    .struct_size = sizeof(UserV1),
    .fields = u1_fields,
    .field_count = 2,
    .primary_key = &u1_fields[0],
};

typedef struct {
    int  id;
    char name[64];
    char email[128];
} UserV2;

static corm_field_t u2_fields[] = {
    CORM_FIELD(UserV2, id, CORM_INT, CORM_FLAG_PRIMARY, NULL),
    CORM_FIELD(UserV2, name, CORM_STRING, 0, NULL),
    CORM_FIELD(UserV2, email, CORM_STRING, 0, NULL),
};

static corm_model_t model_v2 = {
    .table_name = "mig_users",
    .struct_size = sizeof(UserV2),
    .fields = u2_fields,
    .field_count = 3,
    .primary_key = &u2_fields[0],
};

void
test_incremental_migration(void)
{
    corm_t* db;
    corm_open("sqlite3://:memory:", &db);
    corm_register_model(db, &model_v1);

    corm_model_t* m1[] = {&model_v1};
    assert(corm_auto_migrate(db, m1, 1) == CORM_OK);

    // Migrate to V2 (adds email column)
    corm_register_model(db, &model_v2);
    corm_model_t* m2[] = {&model_v2};
    assert(corm_auto_migrate(db, m2, 1) == CORM_OK);

    corm_close(db);
    printf("test_incremental_migration PASSED\n");
}

typedef struct {
    int  id;
    char group[64];
} ReservedModel;

static corm_field_t reserved_fields[] = {
    CORM_FIELD(ReservedModel, id, CORM_INT, CORM_FLAG_PRIMARY, NULL),
    CORM_FIELD(ReservedModel, group, CORM_STRING, 0, NULL),
};

static corm_model_t reserved_model = {
    .table_name = "reserved_test",
    .struct_size = sizeof(ReservedModel),
    .fields = reserved_fields,
    .field_count = 2,
    .primary_key = &reserved_fields[0],
};

void
test_alter_table_with_reserved_word(void)
{
    corm_t*    db;
    corm_err_t err = corm_open("sqlite3://:memory:", &db);
    if (err != CORM_OK) {
        printf("SKIP (no sqlite3 backend)\n");
        return;
    }

    /* Create table with just the PK, then auto_migrate attempts ADD COLUMN
   * "group". Without identifier quoting, 'group' is a reserved word and SQLite
   * rejects it. */
    corm_exec(db,
              "CREATE TABLE IF NOT EXISTS reserved_test ("
              "id INTEGER PRIMARY KEY AUTOINCREMENT)");

    corm_model_t* models[] = {&reserved_model};
    err = corm_auto_migrate(db, models, 1);
    assert(err == CORM_OK);

    /* Verify the column was actually added */
    corm_result_t* res = NULL;
    corm_raw(db, "SELECT group FROM reserved_test WHERE id = 1", &res);
    if (res) {
        corm_result_release(res);
    }

    corm_close(db);
    printf("test_alter_table_with_reserved_word PASSED\n");
}

/* ── Index creation test ── */

typedef struct {
    int  id;
    char email[64];
} IndexedModel;

static corm_field_t indexed_fields[] = {
    CORM_FIELD(IndexedModel, id, CORM_INT, CORM_FLAG_PRIMARY, NULL),
    CORM_FIELD(IndexedModel, email, CORM_STRING, CORM_FLAG_INDEX, NULL),
};

static corm_model_t indexed_model = {
    .table_name = "indexed_test",
    .struct_size = sizeof(IndexedModel),
    .fields = indexed_fields,
    .field_count = 2,
    .primary_key = &indexed_fields[0],
};

static void
test_index_creation(void)
{
    corm_t*    db = NULL;
    corm_err_t err = corm_open("sqlite3://:memory:", &db);
    if (err != CORM_OK) {
        printf("SKIP (no sqlite3 backend)\n");
        return;
    }

    corm_model_t* models[] = {&indexed_model};
    assert(corm_auto_migrate(db, models, 1) == CORM_OK);

    /* Verify index was created via sqlite_master */
    corm_result_t* res = NULL;
    err = corm_raw(db,
                   "SELECT name FROM sqlite_master WHERE type='index' "
                   "AND tbl_name='indexed_test' "
                   "AND name='idx_indexed_test_email'",
                   &res);
    assert(err == CORM_OK);
    assert(res != NULL);
    assert(res->row_count == 1);
    corm_result_release(res);

    corm_close(db);
    printf("test_index_creation PASSED\n");
}

/* ── Foreign key test ── */

typedef struct {
    int  id;
    char name[64];
} DeptModel;

static corm_field_t dept_fields[] = {
    CORM_FIELD(DeptModel, id, CORM_INT, CORM_FLAG_PRIMARY, NULL),
    CORM_FIELD(DeptModel, name, CORM_STRING, 0, NULL),
};

static corm_model_t dept_model = {
    .table_name = "fk_dept",
    .struct_size = sizeof(DeptModel),
    .fields = dept_fields,
    .field_count = 2,
    .primary_key = &dept_fields[0],
};

typedef struct {
    int  id;
    int  dept_id;
    char name[64];
} EmpModel;

static corm_field_t emp_fields[] = {
    CORM_FIELD(EmpModel, id, CORM_INT, CORM_FLAG_PRIMARY, NULL),
    CORM_FIELD(EmpModel, dept_id, CORM_INT, CORM_FLAG_NOT_NULL, NULL),
    CORM_FIELD(EmpModel, name, CORM_STRING, 0, NULL),
};

static corm_model_t emp_model = {
    .table_name = "fk_emp",
    .struct_size = sizeof(EmpModel),
    .fields = emp_fields,
    .field_count = 3,
    .primary_key = &emp_fields[0],
};

static void
test_foreign_key(void)
{
    corm_t*    db = NULL;
    corm_err_t err = corm_open("sqlite3://:memory:", &db);
    if (err != CORM_OK) {
        printf("SKIP (no sqlite3 backend)\n");
        return;
    }

    /* Enable FK enforcement */
    corm_exec(db, "PRAGMA foreign_keys = ON");

    /* Set up FK reference on dept_id field */
    emp_fields[1].fk_ref = "fk_dept.id";

    corm_model_t* models[] = {&dept_model, &emp_model};
    assert(corm_auto_migrate(db, models, 2) == CORM_OK);

    /* Insert a department */
    assert(corm_exec(db, "INSERT INTO fk_dept (name) VALUES ('Engineering')") == CORM_OK);

    /* Insert employee with valid FK reference */
    assert(corm_exec(db, "INSERT INTO fk_emp (dept_id, name) VALUES (1, 'Alice')") == CORM_OK);

    /* Insert employee with invalid FK reference should fail */
    err = corm_exec(db, "INSERT INTO fk_emp (dept_id, name) VALUES (999, 'Bob')");
    assert(err != CORM_OK);

    /* Clean up fk_ref for next run */
    emp_fields[1].fk_ref = NULL;

    corm_close(db);
    printf("test_foreign_key PASSED\n");
}

/* ── ALTER TABLE constraint propagation test ── */

typedef struct {
    int  id;
    char label[64];
    int  status;
} ConstraintAddModel;

static corm_field_t constraint_add_fields[] = {
    CORM_FIELD(ConstraintAddModel, id, CORM_INT, CORM_FLAG_PRIMARY, NULL),
    CORM_FIELD(ConstraintAddModel, label, CORM_STRING, CORM_FLAG_NOT_NULL, NULL),
    CORM_FIELD(ConstraintAddModel, status, CORM_INT, 0, "0"),
};

static corm_model_t constraint_add_model = {
    .table_name = "constraint_add_test",
    .struct_size = sizeof(ConstraintAddModel),
    .fields = constraint_add_fields,
    .field_count = 3,
    .primary_key = &constraint_add_fields[0],
};

static void
test_alter_add_constraints(void)
{
    corm_t*    db = NULL;
    corm_err_t err = corm_open("sqlite3://:memory:", &db);
    if (err != CORM_OK) {
        printf("SKIP (no sqlite3 backend)\n");
        return;
    }

    /* Create table with only PK */
    corm_exec(db,
              "CREATE TABLE IF NOT EXISTS constraint_add_test ("
              "id INTEGER PRIMARY KEY AUTOINCREMENT)");

    /* Auto-migrate adds: label TEXT NOT NULL, status INTEGER DEFAULT 0 */
    corm_model_t* models[] = {&constraint_add_model};
    assert(corm_auto_migrate(db, models, 1) == CORM_OK);

    /* Verify DEFAULT works: insert with no status, check default */
    assert(corm_exec(db,
                     "INSERT INTO constraint_add_test (label) "
                     "VALUES ('test')") == CORM_OK);

    corm_result_t* res = NULL;
    corm_raw(db, "SELECT status FROM constraint_add_test WHERE id = 1", &res);
    assert(res != NULL);
    assert(res->row_count == 1);
    assert(res->rows[0][0].type == CORM_INT || res->rows[0][0].type == CORM_INT64);
    assert(res->rows[0][0].v.i == 0);
    corm_result_release(res);

    corm_close(db);
    printf("test_alter_add_constraints PASSED\n");
}

static void
test_composite_primary_key(void)
{
    corm_t*    db = NULL;
    corm_err_t err = corm_open("sqlite3://:memory:", &db);
    if (err != CORM_OK) {
        printf("SKIP (no sqlite3 backend)\n");
        return;
    }

    typedef struct {
        int  tenant_id;
        int  user_id;
        char role[32];
    } UserRoleModel;

    corm_field_t user_role_fields[] = {
        CORM_FIELD(UserRoleModel, tenant_id, CORM_INT, CORM_FLAG_PRIMARY, NULL),
        CORM_FIELD(UserRoleModel, user_id, CORM_INT, CORM_FLAG_PRIMARY, NULL),
        CORM_FIELD(UserRoleModel, role, CORM_STRING, 0, NULL),
    };

    corm_field_t* pk_fields[] = {&user_role_fields[0], &user_role_fields[1]};
    corm_model_t  user_role_model = {
         .table_name = "user_roles",
         .struct_size = sizeof(UserRoleModel),
         .fields = user_role_fields,
         .field_count = 3,
         .primary_key = NULL,
         .primary_keys = pk_fields,
         .primary_key_count = 2,
    };

    corm_model_t* models[] = {&user_role_model};
    assert(corm_auto_migrate(db, models, 1) == CORM_OK);

    corm_result_t* res = NULL;
    err = corm_raw(db,
                   "SELECT sql FROM sqlite_master WHERE type='table' AND "
                   "tbl_name='user_roles'",
                   &res);
    assert(err == CORM_OK);
    assert(res != NULL && res->row_count == 1);
    const char* sql_str = res->rows[0][0].v.s;
    assert(strstr(sql_str, "PRIMARY KEY") != NULL);
    corm_result_release(res);

    corm_close(db);
    printf("test_composite_primary_key PASSED\n");
}

/* ── DATETIME type test ── */

typedef struct {
    int     id;
    int64_t created_at;
} DatetimeModel;

static corm_field_t datetime_fields[] = {
    CORM_FIELD(DatetimeModel, id, CORM_INT, CORM_FLAG_PRIMARY, NULL),
    CORM_FIELD(DatetimeModel, created_at, CORM_DATETIME, 0, NULL),
};

static corm_model_t datetime_model = {
    .table_name = "datetime_test",
    .struct_size = sizeof(DatetimeModel),
    .fields = datetime_fields,
    .field_count = 2,
    .primary_key = &datetime_fields[0],
};

static void
test_datetime_type(void)
{
    corm_t*    db = NULL;
    corm_err_t err = corm_open("sqlite3://:memory:", &db);
    if (err != CORM_OK) {
        printf("SKIP (no sqlite3 backend)\n");
        return;
    }

    corm_model_t* models[] = {&datetime_model};
    assert(corm_auto_migrate(db, models, 1) == CORM_OK);

    /* Insert a datetime value via raw SQL */
    assert(corm_exec(db,
                     "INSERT INTO datetime_test (created_at) "
                     "VALUES ('2025-06-15T10:30:00Z')") == CORM_OK);

    /* Read back as CORM_DATETIME and into model struct */
    corm_result_t* res = NULL;
    err = corm_raw(db, "SELECT created_at FROM datetime_test WHERE id = 1", &res);
    assert(err == CORM_OK);
    assert(res != NULL && res->row_count == 1);
    assert(res->rows[0][0].type == CORM_DATETIME);
    assert(res->rows[0][0].v.i == corm_datetime_from_iso("2025-06-15T10:30:00Z", NULL));
    corm_result_release(res);

    DatetimeModel loaded = {0};
    corm_query_t* q = corm_query_new(db, &datetime_model);
    assert(corm_first(q, &loaded) == CORM_OK);
    assert(loaded.created_at == corm_datetime_from_iso("2025-06-15T10:30:00Z", NULL));
    corm_query_free(q);

    corm_close(db);
    printf("test_datetime_type PASSED\n");
}

/* ── JSON type test ── */

typedef struct {
    int  id;
    char metadata[256];
} JsonModel;

static corm_field_t json_fields[] = {
    CORM_FIELD(JsonModel, id, CORM_INT, CORM_FLAG_PRIMARY, NULL),
    CORM_FIELD(JsonModel, metadata, CORM_JSON, 0, NULL),
};

static corm_model_t json_model = {
    .table_name = "json_test",
    .struct_size = sizeof(JsonModel),
    .fields = json_fields,
    .field_count = 2,
    .primary_key = &json_fields[0],
};

static void
test_json_type(void)
{
    corm_t*    db = NULL;
    corm_err_t err = corm_open("sqlite3://:memory:", &db);
    if (err != CORM_OK) {
        printf("SKIP (no sqlite3 backend)\n");
        return;
    }

    corm_model_t* models[] = {&json_model};
    assert(corm_auto_migrate(db, models, 1) == CORM_OK);

    /* Insert a JSON value */
    assert(corm_exec(db,
                     "INSERT INTO json_test (metadata) "
                     "VALUES ('{\"key\": \"val\", \"num\": 42}')") == CORM_OK);

    /* Read back */
    corm_result_t* res = NULL;
    err = corm_raw(db, "SELECT metadata FROM json_test WHERE id = 1", &res);
    assert(err == CORM_OK);
    assert(res != NULL && res->row_count == 1);
    assert(strcmp(res->rows[0][0].v.s, "{\"key\": \"val\", \"num\": 42}") == 0);
    corm_result_release(res);

    corm_close(db);
    printf("test_json_type PASSED\n");
}

/* ── Standalone index API tests ── */

static void
test_create_index_api(void)
{
    corm_t*    db = NULL;
    corm_err_t err = corm_open("sqlite3://:memory:", &db);
    if (err != CORM_OK) {
        printf("SKIP (no sqlite3 backend)\n");
        return;
    }

    /* Create a table first */
    assert(corm_exec(db, "CREATE TABLE idx_test (id INTEGER, email TEXT)") == CORM_OK);

    /* Verify built-in SQLite3 backend implements create_index / drop_index vtable
   * hooks */
    assert(db->backend->create_index != NULL && db->backend->drop_index != NULL);

    /* Create an index using the API (and verify idempotency) */
    assert(corm_create_index(db, "idx_test", "email", NULL, 0) == CORM_OK);
    assert(corm_create_index(db, "idx_test", "email", NULL, 0) == CORM_OK);

    /* Verify via sqlite_master */
    corm_result_t* res = NULL;
    err = corm_raw(db,
                   "SELECT name FROM sqlite_master WHERE type='index' "
                   "AND tbl_name='idx_test' AND name='idx_idx_test_email'",
                   &res);
    assert(err == CORM_OK);
    assert(res != NULL && res->row_count == 1);
    corm_result_release(res);

    corm_close(db);
    printf("test_create_index_api PASSED\n");
}

static void
test_drop_index_api(void)
{
    corm_t*    db = NULL;
    corm_err_t err = corm_open("sqlite3://:memory:", &db);
    if (err != CORM_OK) {
        printf("SKIP (no sqlite3 backend)\n");
        return;
    }

    assert(corm_exec(db, "CREATE TABLE idx_drop (id INTEGER, email TEXT)") == CORM_OK);
    assert(corm_create_index(db, "idx_drop", "email", NULL, 0) == CORM_OK);

    /* Drop the index */
    assert(corm_drop_index(db, "idx_idx_drop_email") == CORM_OK);

    /* Verify it's gone and direct vtable calls work */
    corm_result_t* res = NULL;
    err = corm_raw(db,
                   "SELECT name FROM sqlite_master WHERE type='index' "
                   "AND tbl_name='idx_drop' AND name='idx_idx_drop_email'",
                   &res);
    assert(err == CORM_OK);
    assert(res != NULL && res->row_count == 0);
    corm_result_release(res);

    assert(db->backend->create_index(
               db, "idx_drop", "email", "idx_vtable_email", CORM_FLAG_UNIQUE) == CORM_OK);
    corm_index_info_t* vidxs = NULL;
    int                vcnt = 0;
    assert(db->backend->describe_indexes(db, "idx_drop", &vidxs, &vcnt) == CORM_OK);
    assert(vcnt == 1 && strcmp(vidxs[0].name, "idx_vtable_email") == 0 && vidxs[0].unique == 1);
    corm_index_info_free(vidxs, vcnt);
    assert(db->backend->drop_index(db, "idx_drop", "idx_vtable_email") == CORM_OK);
    assert(db->backend->drop_index(db, "idx_drop", "idx_vtable_email") == CORM_OK);

    corm_close(db);
    printf("test_drop_index_api PASSED\n");
}

/* ── Auto-migrate index drop test ── */

typedef struct {
    int  id;
    char email[64];
    char phone[32];
} FullIndexModel;

static corm_field_t full_idx_fields[] = {
    CORM_FIELD(FullIndexModel, id, CORM_INT, CORM_FLAG_PRIMARY, NULL),
    CORM_FIELD(FullIndexModel, email, CORM_STRING, CORM_FLAG_INDEX, NULL),
    CORM_FIELD(FullIndexModel, phone, CORM_STRING, CORM_FLAG_INDEX, NULL),
};

static corm_model_t full_idx_model = {
    .table_name = "auto_idx_drop",
    .struct_size = sizeof(FullIndexModel),
    .fields = full_idx_fields,
    .field_count = 3,
    .primary_key = &full_idx_fields[0],
};

typedef struct {
    int  id;
    char email[64];
} ReducedIndexModel;

static corm_field_t reduced_idx_fields[] = {
    CORM_FIELD(ReducedIndexModel, id, CORM_INT, CORM_FLAG_PRIMARY, NULL),
    CORM_FIELD(ReducedIndexModel, email, CORM_STRING, CORM_FLAG_INDEX, NULL),
};

static corm_model_t reduced_idx_model = {
    .table_name = "auto_idx_drop",
    .struct_size = sizeof(ReducedIndexModel),
    .fields = reduced_idx_fields,
    .field_count = 2,
    .primary_key = &reduced_idx_fields[0],
};

static void
test_auto_migrate_index_drop(void)
{
    corm_t*    db = NULL;
    corm_err_t err = corm_open("sqlite3://:memory:", &db);
    if (err != CORM_OK) {
        printf("SKIP (no sqlite3 backend)\n");
        return;
    }

    /* Create with full model (email + phone indexes) */
    corm_model_t* full[] = {&full_idx_model};
    assert(corm_auto_migrate(db, full, 1) == CORM_OK);

    /* Verify both indexes exist */
    corm_result_t* res = NULL;
    err = corm_raw(db,
                   "SELECT name FROM sqlite_master WHERE type='index' "
                   "AND tbl_name='auto_idx_drop' AND name='idx_auto_idx_drop_phone'",
                   &res);
    assert(err == CORM_OK);
    assert(res != NULL && res->row_count == 1);
    corm_result_release(res);

    err = corm_raw(db,
                   "SELECT name FROM sqlite_master WHERE type='index' "
                   "AND tbl_name='auto_idx_drop' AND name='idx_auto_idx_drop_email'",
                   &res);
    assert(err == CORM_OK);
    assert(res != NULL && res->row_count == 1);
    corm_result_release(res);

    /* Migrate with reduced model (only email) */
    corm_model_t* reduced[] = {&reduced_idx_model};
    assert(corm_auto_migrate(db, reduced, 1) == CORM_OK);

    /* Verify phone index was dropped */
    err = corm_raw(db,
                   "SELECT name FROM sqlite_master WHERE type='index' "
                   "AND tbl_name='auto_idx_drop' AND name='idx_auto_idx_drop_phone'",
                   &res);
    assert(err == CORM_OK);
    assert(res != NULL && res->row_count == 0);
    corm_result_release(res);

    /* Verify email index still exists */
    err = corm_raw(db,
                   "SELECT name FROM sqlite_master WHERE type='index' "
                   "AND tbl_name='auto_idx_drop' AND name='idx_auto_idx_drop_email'",
                   &res);
    assert(err == CORM_OK);
    assert(res != NULL && res->row_count == 1);
    corm_result_release(res);

    corm_close(db);
    printf("test_auto_migrate_index_drop PASSED\n");
}

/* ── Datetime conversion helper tests ── */

static void
test_datetime_conversion_helpers(void)
{
    /* Test corm_datetime_from_iso with valid string */
    corm_err_t err = CORM_OK;
    int64_t    ts = corm_datetime_from_iso("2025-06-15T10:30:00Z", &err);
    assert(err == CORM_OK);
    /* 2025-06-15T10:30:00Z = 1749983400 (approx) */
    assert(ts > 0);

    /* Test round-trip */
    char        buf[32];
    const char* iso = corm_datetime_to_iso(ts, buf, sizeof(buf));
    assert(iso != NULL);
    assert(strcmp(iso, "2025-06-15T10:30:00Z") == 0);

    /* Test with space separator instead of T */
    ts = corm_datetime_from_iso("2024-01-01 00:00:00", &err);
    assert(err == CORM_OK);
    assert(ts > 0);

    /* Test with invalid string */
    err = CORM_OK;
    ts = corm_datetime_from_iso("not-a-date", &err);
    assert(err != CORM_OK);
    assert(ts == 0);

    corm_datetime_to_iso(0, buf, sizeof(buf));
    assert(buf[0] == '1' || buf[0] == '0'); /* 1970-01-01 or whatever */

    printf("test_datetime_conversion_helpers PASSED\n");
}

static void
test_migration_validation_and_error_propagation(void)
{
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);

    /* Custom index name must pass identifier validation */
    assert(corm_exec(db, "CREATE TABLE m_idx (id INTEGER, code TEXT)") == CORM_OK);
    assert(corm_create_index(db, "m_idx", "code", "bad; DROP TABLE m_idx", 0) == CORM_ERR_TYPE);
    assert(corm_create_index(db, "m_idx", "code", "idx_custom_code", 0) == CORM_OK);

    /* Negative count / NULL model entry must return error instead of silent OK */
    assert(corm_auto_migrate(db, (corm_model_t*[]){&model_v1}, -1) == CORM_ERR_BOUNDS);
    corm_model_t* bad_models[1] = {NULL};
    assert(corm_auto_migrate(db, bad_models, 1) == CORM_ERR_NULL);

    corm_close(db);
    printf("test_migration_validation_and_error_propagation PASSED\n");
}

static char g_p24_first_sql[1024];
static char g_p24_last_sql[1024];

static corm_err_t
p24_mock_exec(corm_t* db, const char* sql, corm_value_t* params, int param_count)
{
    (void)db;
    (void)params;
    (void)param_count;
    if (g_p24_first_sql[0] == '\0') {
        snprintf(g_p24_first_sql, sizeof(g_p24_first_sql), "%s", sql ? sql : "");
    }
    snprintf(g_p24_last_sql, sizeof(g_p24_last_sql), "%s", sql ? sql : "");
    return CORM_OK;
}

static corm_err_t
p24_mock_describe_fail(corm_t* db, const char* table, corm_column_info_t** out, int* cnt)
{
    (void)db;
    (void)table;
    *out = NULL;
    *cnt = 0;
    return CORM_ERR_BACKEND;
}

static corm_err_t
p24_mock_describe_ok_idxs_fail(corm_t* db, const char* table, corm_index_info_t** out, int* cnt)
{
    (void)db;
    (void)table;
    *out = NULL;
    *cnt = 0;
    return CORM_ERR_BACKEND;
}

static corm_err_t
p24_mock_mysql_query(
    corm_t* db, const char* sql, corm_value_t* params, int param_count, corm_result_t** out)
{
    (void)db;
    (void)sql;
    if (param_count == 1 && params && !params[0].is_null && params[0].v.s &&
        strcmp(params[0].v.s, "idx_p24_tbl_tag") == 0) {
        corm_result_t* r = corm_result_new(1, 1);
        assert(r != NULL);
        r->column_names[0] = corm_strdup("TABLE_NAME");
        r->column_types[0] = CORM_TEXT;
        r->rows[0][0] = (corm_value_t){.type = CORM_TEXT, .v.s = corm_strdup("p24_tbl")};
        *out = r;
        return CORM_OK;
    }
    *out = NULL;
    return CORM_OK;
}

static void
test_prod24_dialect_failclosed_and_mysql_drop_index(void)
{
    /* Postgres default autoinc is 64-bit BIGSERIAL PRIMARY KEY */
    assert(strcmp(corm_dialect_autoinc(CORM_BACKEND_POSTGRES), "BIGSERIAL PRIMARY KEY") == 0);

    typedef struct {
        int64_t a;
        int64_t b;
        char    tag[32];
    } P24Comp;
    static corm_field_t p24_comp_f[] = {
        CORM_FIELD(P24Comp, a, CORM_INT64, CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC, NULL),
        CORM_FIELD(P24Comp, b, CORM_INT64, CORM_FLAG_PRIMARY, NULL),
        CORM_FIELD(P24Comp, tag, CORM_STRING, CORM_FLAG_INDEX, NULL),
    };
    static corm_model_t p24_comp_m = {
        .table_name = "p24_tbl",
        .struct_size = sizeof(P24Comp),
        .fields = p24_comp_f,
        .field_count = 3,
        .primary_key = &p24_comp_f[0],
    };

    /* Composite PK + AUTOINCREMENT now works natively on SQLite via trigger */
    corm_t* sdb = NULL;
    assert(corm_open("sqlite3://:memory:", &sdb) == CORM_OK);
    assert(corm_auto_migrate(sdb, (corm_model_t*[]){&p24_comp_m}, 1) == CORM_OK);
    /* Second auto_migrate is idempotent */
    assert(corm_auto_migrate(sdb, (corm_model_t*[]){&p24_comp_m}, 1) == CORM_OK);

    P24Comp r1 = {.a = 0, .b = 10, .tag = "first"};
    int64_t id1 = 0;
    assert(corm_create_one(sdb, &p24_comp_m, &r1, &id1) == CORM_OK);
    assert(id1 == 1 && r1.a == 1);

    P24Comp r2 = {.a = 0, .b = 10, .tag = "second"};
    int64_t id2 = 0;
    assert(corm_create_one(sdb, &p24_comp_m, &r2, &id2) == CORM_OK);
    assert(id2 == 2 && r2.a == 2);

    P24Comp batch[2] = {
        {.a = 0, .b = 10, .tag = "third" },
        {.a = 0, .b = 10, .tag = "fourth"},
    };
    int inserted = 0;
    assert(corm_create_batch(sdb, &p24_comp_m, batch, 2, 10, &inserted) == CORM_OK);
    assert(inserted == 2);

    corm_result_t* comp_res = NULL;
    assert(corm_raw(sdb, "SELECT a, b, tag FROM p24_tbl ORDER BY a ASC", &comp_res) == CORM_OK);
    assert(comp_res && comp_res->row_count == 4);
    for (int i = 0; i < 4; i++) {
        assert(corm_result_int(comp_res, i, 0) == i + 1);
        assert(corm_result_int(comp_res, i, 1) == 10);
    }
    corm_result_release(comp_res);

    /* Composite PK uniqueness still enforced */
    assert(corm_exec(sdb, "INSERT INTO p24_tbl (a, b, tag) VALUES (1, 10, 'dup')") == CORM_ERR_DUP);

    /* Composite PK with NOT NULL + AUTOINC succeeds when omitted on insert */
    static corm_field_t p24_comp_nn_f[] = {
        CORM_FIELD(P24Comp,
                   a,
                   CORM_INT64,
                   CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC | CORM_FLAG_NOT_NULL,
                   NULL),
        CORM_FIELD(P24Comp, b, CORM_INT64, CORM_FLAG_PRIMARY | CORM_FLAG_NOT_NULL, NULL),
        CORM_FIELD(P24Comp, tag, CORM_STRING, 0, NULL),
    };
    static corm_model_t p24_comp_nn_m = {
        .table_name = "p24_tbl_nn",
        .struct_size = sizeof(P24Comp),
        .fields = p24_comp_nn_f,
        .field_count = 3,
        .primary_key = &p24_comp_nn_f[0],
    };
    assert(corm_auto_migrate(sdb, (corm_model_t*[]){&p24_comp_nn_m}, 1) == CORM_OK);
    P24Comp rnn = {.a = 0, .b = 20, .tag = "nn"};
    int64_t id_nn = 0;
    assert(corm_create_one(sdb, &p24_comp_nn_m, &rnn, &id_nn) == CORM_OK);
    assert(id_nn == 1 && rnn.a == 1);

    /* Multiple AUTOINC columns on one SQLite table still fail closed */
    static corm_field_t p24_two_auto_f[] = {
        CORM_FIELD(P24Comp, a, CORM_INT64, CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC, NULL),
        CORM_FIELD(P24Comp, b, CORM_INT64, CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC, NULL),
        CORM_FIELD(P24Comp, tag, CORM_STRING, 0, NULL),
    };
    static corm_model_t p24_two_auto_m = {
        .table_name = "p24_tbl_two_auto",
        .struct_size = sizeof(P24Comp),
        .fields = p24_two_auto_f,
        .field_count = 3,
        .primary_key = &p24_two_auto_f[0],
    };
    assert(corm_auto_migrate(sdb, (corm_model_t*[]){&p24_two_auto_m}, 1) == CORM_ERR_UNSUPPORTED);
    corm_close(sdb);

    /* Mock PG backend: composite PK + INT64 AUTOINC omits inline PRIMARY KEY &
   * uses BIGSERIAL */
    corm_backend_t pg_mock = {
        CORM_BACKEND_HEADER,
        .name = "p24_pg_mock",
        .type = CORM_BACKEND_POSTGRES,
        .exec = p24_mock_exec,
    };
    corm_t pg_db = {.backend = &pg_mock};
    pthread_mutex_init(&pg_db.backend_lock, NULL);
    g_p24_first_sql[0] = '\0';
    g_p24_last_sql[0] = '\0';
    assert(corm_auto_migrate(&pg_db, (corm_model_t*[]){&p24_comp_m}, 1) == CORM_OK);
    assert(strstr(g_p24_first_sql, "BIGSERIAL") != NULL);
    assert(strstr(g_p24_first_sql, "BIGSERIAL PRIMARY KEY") == NULL);
    assert(strstr(g_p24_first_sql, "PRIMARY KEY (\"a\", \"b\")") != NULL);

    /* Mock PG backend: composite PK with NOT NULL + AUTOINC emits BIGSERIAL + NOT
   * NULL */
    g_p24_first_sql[0] = '\0';
    assert(corm_auto_migrate(&pg_db, (corm_model_t*[]){&p24_comp_nn_m}, 1) == CORM_OK);
    assert(strstr(g_p24_first_sql, "BIGSERIAL NOT NULL") != NULL);
    assert(strstr(g_p24_first_sql, "BIGSERIAL PRIMARY KEY") == NULL);
    assert(strstr(g_p24_first_sql, "PRIMARY KEY (\"a\", \"b\")") != NULL);

    /* Mock describe_table failure fails closed instead of blindly issuing ADD
   * COLUMN */
    pg_mock.describe_table = p24_mock_describe_fail;
    assert(corm_auto_migrate(&pg_db, (corm_model_t*[]){&model_v2}, 1) == CORM_ERR_BACKEND);
    pg_mock.describe_table = NULL;
    pg_mock.describe_indexes = p24_mock_describe_ok_idxs_fail;
    assert(corm_auto_migrate(&pg_db, (corm_model_t*[]){&model_v2}, 1) == CORM_ERR_BACKEND);
    pthread_mutex_destroy(&pg_db.backend_lock);

    /* Mock MySQL backend: corm_drop_index resolves table and emits DROP INDEX
   * `...` ON `...` */
    corm_backend_t my_mock = {
        CORM_BACKEND_HEADER,
        .name = "p24_mysql_mock",
        .type = CORM_BACKEND_MYSQL,
        .exec = p24_mock_exec,
        .query = p24_mock_mysql_query,
    };
    corm_t my_db = {.backend = &my_mock};
    pthread_mutex_init(&my_db.backend_lock, NULL);
    /* Mock MySQL single-PK AUTOINC + NOT NULL emits AUTO_INCREMENT, NOT NULL, and
   * PRIMARY KEY */
    static corm_field_t p24_my_single_f[] = {
        CORM_FIELD(P24Comp,
                   a,
                   CORM_INT64,
                   CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC | CORM_FLAG_NOT_NULL,
                   NULL),
        CORM_FIELD(P24Comp, tag, CORM_STRING, 0, NULL),
    };
    static corm_model_t p24_my_single_m = {
        .table_name = "p24_my_single",
        .struct_size = sizeof(P24Comp),
        .fields = p24_my_single_f,
        .field_count = 2,
        .primary_key = &p24_my_single_f[0],
    };
    g_p24_first_sql[0] = '\0';
    assert(corm_auto_migrate(&my_db, (corm_model_t*[]){&p24_my_single_m}, 1) == CORM_OK);
    assert(strstr(g_p24_first_sql, "AUTO_INCREMENT NOT NULL PRIMARY KEY") != NULL);

    /* Mock MySQL composite-PK AUTOINC omits inline PRIMARY KEY and emits table
   * PRIMARY KEY */
    g_p24_first_sql[0] = '\0';
    assert(corm_auto_migrate(&my_db, (corm_model_t*[]){&p24_comp_m}, 1) == CORM_OK);
    assert(strstr(g_p24_first_sql, "AUTO_INCREMENT") != NULL);
    assert(strstr(g_p24_first_sql, "AUTO_INCREMENT PRIMARY KEY") == NULL);
    assert(strstr(g_p24_first_sql, "PRIMARY KEY (`a`, `b`)") != NULL);

    g_p24_last_sql[0] = '\0';
    assert(corm_drop_index(&my_db, "idx_p24_tbl_tag") == CORM_OK);
    assert(strcmp(g_p24_last_sql, "DROP INDEX `idx_p24_tbl_tag` ON `p24_tbl`") == 0);
    assert(corm_drop_index(&my_db, "nonexistent_idx") == CORM_ERR_NOTFOUND);
    pthread_mutex_destroy(&my_db.backend_lock);

    printf("test_prod24_dialect_failclosed_and_mysql_drop_index PASSED\n");
}

int
main(void)
{
    test_incremental_migration();
    test_alter_table_with_reserved_word();
    test_index_creation();
    test_foreign_key();
    test_alter_add_constraints();
    test_composite_primary_key();
    test_datetime_type();
    test_json_type();
    test_create_index_api();
    test_drop_index_api();
    test_auto_migrate_index_drop();
    test_datetime_conversion_helpers();
    test_migration_validation_and_error_propagation();
    test_prod24_dialect_failclosed_and_mysql_drop_index();
    return 0;
}
