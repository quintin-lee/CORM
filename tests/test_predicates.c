#include "corm/corm.h"
#include "corm/expr.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static int tests_passed = 0;
static int tests_failed = 0;

#define TEST(name)                                                                                 \
    do {                                                                                           \
        printf("  TEST: %s ... ", name);                                                           \
    } while (0)
#define PASS()                                                                                     \
    do {                                                                                           \
        printf("PASS\n");                                                                          \
        tests_passed++;                                                                            \
    } while (0)
#define FAIL(msg)                                                                                  \
    do {                                                                                           \
        printf("FAIL: %s\n", msg);                                                                 \
        tests_failed++;                                                                            \
    } while (0)

/* ── Helpers ── */

static corm_field_t pred_fields[] = {
    {.name = "id", .type = CORM_INT, .flags = CORM_FLAG_PRIMARY},
};
static corm_model_t pred_model = {
    .table_name = "items",
    .struct_size = sizeof(int),
    .fields = pred_fields,
    .field_count = 1,
    .primary_key = &pred_fields[0],
};

/* Create a bare query on :memory: for SQL-generation tests.
 * Cleaned up via query_free + close. */
static corm_t*
open_test_db(void)
{
    corm_t*    db;
    corm_err_t err = corm_open("sqlite3://:memory:", &db);
    assert(err == CORM_OK);
    return db;
}

/* ── Tests ── */

static void
test_where_in(void)
{
    TEST("corm_query_where_in generates correct SQL");
    corm_t* db = open_test_db();

    corm_query_t* q = corm_query_new(db, &pred_model);
    corm_value_t  vals[3] = {
        {.type = CORM_INT, .v.i = 10},
        {.type = CORM_INT, .v.i = 20},
        {.type = CORM_INT, .v.i = 30},
    };
    corm_query_where_in(q, "age", vals, 3);
    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    assert(corm_build_sql(q, &sql, CORM_BACKEND_SQLITE) == CORM_OK);
    assert(strstr(corm_strbuf_cstr(&sql), "age IN (?, ?, ?)") != NULL);
    assert(corm_query_param_count(q) == 3);

    corm_value_t min_v = {.type = CORM_INT, .v.i = 1};
    corm_value_t max_v = {.type = CORM_INT, .v.i = 100};
    corm_query_where_between(q, "score", min_v, max_v);
    corm_strbuf_clear(&sql);
    assert(corm_build_sql(q, &sql, CORM_BACKEND_SQLITE) == CORM_OK);
    assert(strstr(corm_strbuf_cstr(&sql), "score BETWEEN ? AND ?") != NULL);
    assert(corm_query_param_count(q) == 5);

    corm_strbuf_free(&sql);
    corm_query_free(q);
    corm_close(db);
    PASS();
}

static void
test_where_not_in(void)
{
    TEST("corm_query_where_not_in generates correct SQL");
    corm_t* db = open_test_db();

    corm_query_t* q = corm_query_new(db, &pred_model);
    corm_value_t  vals[2] = {
        {.type = CORM_INT, .v.i = 1},
        {.type = CORM_INT, .v.i = 2},
    };
    corm_query_where_not_in(q, "id", vals, 2);
    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    assert(corm_build_sql(q, &sql, CORM_BACKEND_SQLITE) == CORM_OK);
    assert(strstr(corm_strbuf_cstr(&sql), "id NOT IN (?, ?)") != NULL);
    assert(corm_query_param_count(q) == 2);

    corm_strbuf_free(&sql);
    corm_query_free(q);
    corm_close(db);
    PASS();
}

static void
test_or_where_in(void)
{
    TEST("corm_query_or_where_in uses OR conjunction");
    corm_t* db = open_test_db();

    corm_query_t* q = corm_query_new(db, &pred_model);
    corm_query_where(q, "active = ?");
    corm_query_bind(q, ((corm_value_t){.type = CORM_INT, .v.i = 1}));

    corm_value_t vals[2] = {
        {.type = CORM_INT, .v.i = 10},
        {.type = CORM_INT, .v.i = 20},
    };
    corm_query_or_where_in(q, "dept", vals, 2);

    corm_strbuf_t sb;
    corm_strbuf_init(&sb);
    assert(corm_build_sql(q, &sb, CORM_BACKEND_SQLITE) == CORM_OK);
    const char* sql = corm_strbuf_cstr(&sb);
    assert(strstr(sql, "active = ?") != NULL);
    assert(strstr(sql, " OR dept IN (?, ?)") != NULL);
    assert(corm_query_param_count(q) == 3);

    corm_strbuf_free(&sb);
    corm_query_free(q);
    corm_close(db);
    PASS();
}

static void
test_or_where_not_in(void)
{
    TEST("corm_query_or_where_not_in uses OR + NOT IN");
    corm_t* db = open_test_db();

    corm_query_t* q = corm_query_new(db, &pred_model);
    corm_query_where(q, "status = ?");
    corm_query_bind(q, ((corm_value_t){.type = CORM_STRING, .v.s = "active"}));

    corm_value_t vals[2] = {
        {.type = CORM_INT, .v.i = 5},
        {.type = CORM_INT, .v.i = 6},
    };
    corm_query_or_where_not_in(q, "category", vals, 2);

    corm_strbuf_t sb;
    corm_strbuf_init(&sb);
    assert(corm_build_sql(q, &sb, CORM_BACKEND_SQLITE) == CORM_OK);
    const char* sql = corm_strbuf_cstr(&sb);
    assert(strstr(sql, " OR category NOT IN (?, ?)") != NULL);
    assert(corm_query_param_count(q) == 3);

    corm_strbuf_free(&sb);
    corm_query_free(q);
    corm_close(db);
    PASS();
}

static void
test_or_where_null(void)
{
    TEST("corm_query_or_where_null uses OR IS NULL");
    corm_t* db = open_test_db();

    corm_query_t* q = corm_query_new(db, &pred_model);
    corm_query_where(q, "age > ?");
    corm_query_bind(q, ((corm_value_t){.type = CORM_INT, .v.i = 18}));
    corm_query_or_where_null(q, "nickname");

    corm_strbuf_t sb;
    corm_strbuf_init(&sb);
    assert(corm_build_sql(q, &sb, CORM_BACKEND_SQLITE) == CORM_OK);
    const char* sql = corm_strbuf_cstr(&sb);
    assert(strstr(sql, "nickname IS NULL") != NULL);
    assert(strstr(sql, " OR ") != NULL);

    corm_strbuf_free(&sb);
    corm_query_free(q);
    corm_close(db);
    PASS();
}

static void
test_or_where_not_null(void)
{
    TEST("corm_query_or_where_not_null uses OR IS NOT NULL");
    corm_t* db = open_test_db();

    corm_query_t* q = corm_query_new(db, &pred_model);
    corm_query_where(q, "age < ?");
    corm_query_bind(q, ((corm_value_t){.type = CORM_INT, .v.i = 65}));
    corm_query_or_where_not_null(q, "retired_at");

    corm_strbuf_t sb;
    corm_strbuf_init(&sb);
    assert(corm_build_sql(q, &sb, CORM_BACKEND_SQLITE) == CORM_OK);
    const char* sql = corm_strbuf_cstr(&sb);
    assert(strstr(sql, "retired_at IS NOT NULL") != NULL);
    assert(strstr(sql, " OR ") != NULL);

    corm_strbuf_free(&sb);
    corm_query_free(q);
    corm_close(db);
    PASS();
}

static void
test_or_where_between(void)
{
    TEST("corm_query_or_where_between uses OR BETWEEN");
    corm_t* db = open_test_db();

    corm_query_t* q = corm_query_new(db, &pred_model);
    corm_query_where(q, "name = ?");
    corm_query_bind(q, ((corm_value_t){.type = CORM_STRING, .v.s = "test"}));

    corm_value_t lo = {.type = CORM_INT, .v.i = 10};
    corm_value_t hi = {.type = CORM_INT, .v.i = 20};
    corm_query_or_where_between(q, "score", lo, hi);

    corm_strbuf_t sb;
    corm_strbuf_init(&sb);
    assert(corm_build_sql(q, &sb, CORM_BACKEND_SQLITE) == CORM_OK);
    const char* sql = corm_strbuf_cstr(&sb);
    assert(strstr(sql, " OR score BETWEEN ? AND ?") != NULL);
    assert(corm_query_param_count(q) == 3);

    corm_strbuf_free(&sb);
    corm_query_free(q);
    corm_close(db);
    PASS();
}

static void
test_or_where_first_clause(void)
{
    TEST("OR variant as first clause omits prefix");
    corm_t* db = open_test_db();

    corm_query_t* q = corm_query_new(db, &pred_model);
    corm_query_or_where_null(q, "deleted_at");
    /* First clause: no OR prefix, just "field IS NULL" */
    corm_strbuf_t sb;
    corm_strbuf_init(&sb);
    assert(corm_build_sql(q, &sb, CORM_BACKEND_SQLITE) == CORM_OK);
    assert(strstr(corm_strbuf_cstr(&sb), "WHERE deleted_at IS NULL") != NULL);

    /* Second clause: adds OR */
    corm_query_or_where_null(q, "archived_at");
    corm_strbuf_clear(&sb);
    assert(corm_build_sql(q, &sb, CORM_BACKEND_SQLITE) == CORM_OK);
    assert(strstr(corm_strbuf_cstr(&sb), " OR archived_at IS NULL") != NULL);

    corm_strbuf_free(&sb);
    corm_query_free(q);
    corm_close(db);
    PASS();
}

static void
test_combined_and_or(void)
{
    TEST("AND + OR clauses compose correctly");
    corm_t* db = open_test_db();

    corm_query_t* q = corm_query_new(db, &pred_model);
    corm_query_where(q, "active = ?");
    corm_query_bind(q, ((corm_value_t){.type = CORM_INT, .v.i = 1}));

    corm_query_or_where_null(q, "deleted_at");

    corm_query_where_between(q,
                             "score",
                             ((corm_value_t){.type = CORM_INT, .v.i = 50}),
                             ((corm_value_t){.type = CORM_INT, .v.i = 100}));

    corm_strbuf_t sb;
    corm_strbuf_init(&sb);
    assert(corm_build_sql(q, &sb, CORM_BACKEND_SQLITE) == CORM_OK);
    const char* sql = corm_strbuf_cstr(&sb);
    assert(strstr(sql, "active = ?") != NULL);
    assert(strstr(sql, " OR deleted_at IS NULL") != NULL);
    assert(strstr(sql, " AND score BETWEEN ? AND ?") != NULL);

    corm_strbuf_free(&sb);
    corm_query_free(q);
    corm_close(db);
    PASS();
}

static void
test_not_in_empty(void)
{
    TEST("where_not_in with count=0 is no-op");
    corm_t* db = open_test_db();

    corm_query_t* q = corm_query_new(db, &pred_model);
    corm_query_where_not_in(q, "id", NULL, 0);
    corm_strbuf_t sb;
    corm_strbuf_init(&sb);
    assert(corm_build_sql(q, &sb, CORM_BACKEND_SQLITE) == CORM_OK);
    assert(strstr(corm_strbuf_cstr(&sb), "WHERE") == NULL);
    assert(corm_query_param_count(q) == 0);

    corm_strbuf_free(&sb);
    corm_query_free(q);
    corm_close(db);
    PASS();
}

static void
test_null_helpers_invalid_identifier(void)
{
    TEST("IS NULL helpers reject invalid identifiers with CORM_ERR_TYPE");
    corm_t* db = open_test_db();

    corm_query_t* q = corm_query_new(db, &pred_model);
    corm_query_where(q, "1 = 1");

    corm_query_or_where_null(q, "bad id");
    corm_query_or_where_not_null(q, "DROP TABLE users");
    assert(corm_query_error(q) == CORM_ERR_TYPE);
    corm_strbuf_t sb;
    corm_strbuf_init(&sb);
    assert(corm_build_sql(q, &sb, CORM_BACKEND_SQLITE) == CORM_ERR_TYPE);

    corm_strbuf_free(&sb);
    corm_query_free(q);
    corm_close(db);
    PASS();
}

static void
test_where_in_live_sqlite(void)
{
    TEST("corm_query_where_in works with live SQLite query");
    corm_t* db = open_test_db();

    corm_exec(db, "CREATE TABLE t (id INTEGER PRIMARY KEY, val INT)");
    for (int i = 1; i <= 5; i++) {
        char sql[64];
        snprintf(sql, sizeof(sql), "INSERT INTO t VALUES (%d, %d)", i, i * 10);
        corm_exec(db, sql);
    }

    typedef struct {
        int id;
        int val;
    } pair_t;
    corm_field_t fields[1] = {
        CORM_FIELD(pair_t, id, CORM_INT, CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC, NULL)};
    corm_model_t m = {.table_name = "t",
                      .struct_size = sizeof(pair_t),
                      .fields = fields,
                      .field_count = 1,
                      .primary_key = &fields[0]};

    corm_query_t* q = corm_query_new(db, &m);
    corm_value_t  vals[2] = {
        {.type = CORM_INT, .v.i = 2},
        {.type = CORM_INT, .v.i = 4},
    };
    corm_query_where_in(q, "id", vals, 2);

    int64_t    cnt = 0;
    corm_err_t err = corm_query_count(q, &cnt);
    assert(err == CORM_OK);
    assert(cnt == 2);

    corm_query_free(q);
    corm_close(db);
    PASS();
}

static void
test_where_in_postgres_placeholders(void)
{
    TEST("where_in + where produces sequential PG $N placeholders");
    corm_t* db = open_test_db();

    typedef struct {
        int  id;
        char name[32];
    } pg_row_t;
    corm_field_t fields[2] = {
        CORM_FIELD(pg_row_t, id, CORM_INT, CORM_FLAG_PRIMARY, NULL),
        CORM_FIELD(pg_row_t, name, CORM_STRING, 0, NULL),
    };
    corm_model_t m = {.table_name = "pg_items",
                      .struct_size = sizeof(pg_row_t),
                      .fields = fields,
                      .field_count = 2,
                      .primary_key = &fields[0]};

    corm_query_t* q = corm_query_new(db, &m);
    corm_value_t  vals[2] = {
        {.type = CORM_INT, .v.i = 10},
        {.type = CORM_INT, .v.i = 20},
    };
    corm_query_where_in(q, "id", vals, 2);
    corm_query_where(q, "name = ?");
    corm_query_bind(q, ((corm_value_t){.type = CORM_STRING, .v.s = "x"}));

    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    assert(corm_build_sql(q, &sql, CORM_BACKEND_POSTGRES) == CORM_OK);
    const char* s = corm_strbuf_cstr(&sql);
    assert(strstr(s, "id IN ($1, $2) AND name = $3") != NULL);

    corm_strbuf_free(&sql);
    corm_query_free(q);
    corm_close(db);
    PASS();
}

static void
test_expr_ast_all_ops_clone_and_dialects(void)
{
    TEST("corm_expr AST all ops, clone, bind_params, and multi-dialect rendering");
    corm_t* db = open_test_db();

    typedef struct {
        int  id;
        char name[32];
    } expr_row_t;
    corm_field_t fields[2] = {
        CORM_FIELD(expr_row_t, id, CORM_INT, CORM_FLAG_PRIMARY, NULL),
        CORM_FIELD(expr_row_t, name, CORM_STRING, 0, NULL),
    };
    corm_model_t m = {.table_name = "expr_items",
                      .struct_size = sizeof(expr_row_t),
                      .fields = fields,
                      .field_count = 2,
                      .primary_key = &fields[0]};

    const uint8_t raw_blob[3] = {1, 2, 3};
    corm_value_t  in_vals[2] = {
        {.type = CORM_INT, .v.i = 7},
        {.type = CORM_INT, .v.i = 9},
    };
    corm_expr_t* left_a = corm_expr_and(corm_expr_ne(corm_expr_column("id"), corm_expr_int(1)),
                                        corm_expr_gt(corm_expr_column("age"), corm_expr_int(18)));
    corm_expr_t* left_b =
        corm_expr_and(corm_expr_ge(corm_expr_column("score"), corm_expr_double(1.5)),
                      corm_expr_and(corm_expr_lt(corm_expr_column("rank"), corm_expr_int(10)),
                                    corm_expr_le(corm_expr_column("tier"), corm_expr_int(3))));
    corm_expr_t* right_a =
        corm_expr_and(corm_expr_like(corm_expr_column("name"), corm_expr_text("al%")),
                      corm_expr_in(corm_expr_column("id"), in_vals, 2));
    corm_expr_t* right_b1 = corm_expr_and(corm_expr_not(corm_expr_is_null(corm_expr_column("bio"))),
                                          corm_expr_is_not_null(corm_expr_column("email")));
    corm_expr_t* right_b2 =
        corm_expr_and(corm_expr_eq(corm_expr_column("flag"), corm_expr_bool(false)),
                      corm_expr_eq(corm_expr_column("bin"), corm_expr_blob(raw_blob, 3)));
    corm_expr_t* tree = corm_expr_or(corm_expr_and(left_a, left_b),
                                     corm_expr_and(right_a, corm_expr_and(right_b1, right_b2)));
    assert(tree != NULL);

    /* Deep clone produces identical SQL and independent ownership */
    corm_expr_t* cloned = corm_expr_clone(tree);
    assert(cloned != NULL);
    assert(corm_expr_clone(NULL) == NULL);

    const corm_backend_type_t dialects[] = {
        CORM_BACKEND_SQLITE,
        CORM_BACKEND_MYSQL,
        CORM_BACKEND_POSTGRES,
        CORM_BACKEND_ORACLE,
    };
    for (size_t i = 0; i < sizeof(dialects) / sizeof(dialects[0]); i++) {
        corm_strbuf_t sb1;
        corm_strbuf_t sb2;
        corm_strbuf_init(&sb1);
        corm_strbuf_init(&sb2);
        int idx1 = 0;
        int idx2 = 0;
        assert(corm_expr_render(tree, &sb1, dialects[i], &idx1) == CORM_OK);
        assert(corm_expr_render(cloned, &sb2, dialects[i], &idx2) == CORM_OK);
        assert(strcmp(corm_strbuf_cstr(&sb1), corm_strbuf_cstr(&sb2)) == 0);
        assert(idx1 == idx2 && idx1 > 0);
        if (dialects[i] == CORM_BACKEND_POSTGRES) {
            assert(strstr(corm_strbuf_cstr(&sb1), "$1") != NULL);
        } else if (dialects[i] == CORM_BACKEND_ORACLE) {
            assert(strstr(corm_strbuf_cstr(&sb1), ":1") != NULL);
        } else {
            assert(strstr(corm_strbuf_cstr(&sb1), "?") != NULL);
        }
        corm_strbuf_free(&sb1);
        corm_strbuf_free(&sb2);
    }

    /* Bind params into query */
    corm_query_t* q = corm_query_new(db, &m);
    assert(corm_expr_bind_params(cloned, q) > 0);
    corm_query_free(q);

    /* Null / empty guards */
    assert(corm_expr_column(NULL) == NULL);
    corm_expr_t* null_txt = corm_expr_text(NULL);
    assert(null_txt != NULL);
    corm_strbuf_t null_sb;
    corm_strbuf_init(&null_sb);
    int null_pidx = 0;
    assert(corm_expr_render(null_txt, &null_sb, CORM_BACKEND_SQLITE, &null_pidx) == CORM_OK);
    assert(strcmp(corm_strbuf_cstr(&null_sb), "NULL") == 0);
    corm_strbuf_free(&null_sb);
    corm_expr_free(null_txt);
    assert(corm_expr_in(NULL, NULL, 0) == NULL);

    corm_expr_free(cloned);
    corm_expr_free(tree);
    corm_close(db);
    PASS();
}

/* ── Subquery & CTE tests ── */

typedef struct {
    int  id;
    char name[32];
    int  dept_id;
} sq_emp_t;

typedef struct {
    int  id;
    char title[32];
} sq_dept_t;

static corm_field_t sq_emp_fields[] = {
    CORM_FIELD(sq_emp_t, id, CORM_INT, CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC, NULL),
    CORM_FIELD(sq_emp_t, name, CORM_STRING, 0, NULL),
    CORM_FIELD(sq_emp_t, dept_id, CORM_INT, 0, NULL),
};
static corm_model_t sq_emp_model = {.table_name = "sq_emps",
                                    .struct_size = sizeof(sq_emp_t),
                                    .fields = sq_emp_fields,
                                    .field_count = 3,
                                    .primary_key = &sq_emp_fields[0]};

static corm_field_t sq_dept_fields[] = {
    CORM_FIELD(sq_dept_t, id, CORM_INT, CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC, NULL),
    CORM_FIELD(sq_dept_t, title, CORM_STRING, 0, NULL),
};
static corm_model_t sq_dept_model = {.table_name = "sq_depts",
                                     .struct_size = sizeof(sq_dept_t),
                                     .fields = sq_dept_fields,
                                     .field_count = 2,
                                     .primary_key = &sq_dept_fields[0]};

static void
test_subquery_and_cte(void)
{
    TEST("subquery expr (IN/EXISTS) + CTE (WITH) SQL generation and live execution");
    corm_t*       db = open_test_db();
    corm_model_t* models[2] = {&sq_emp_model, &sq_dept_model};
    assert(corm_auto_migrate(db, models, 2) == CORM_OK);
    assert(corm_exec(db, "INSERT INTO sq_depts (id, title) VALUES (1, 'Eng'), (2, 'HR')") ==
           CORM_OK);
    assert(corm_exec(db,
                     "INSERT INTO sq_emps (id, name, dept_id) VALUES "
                     "(10, 'alice', 1), (11, 'bob', 1), (12, 'carol', 2)") == CORM_OK);

    /* ── 1. IN (subquery) with param renumbering across backends ── */
    corm_query_t* sub = corm_query_new(db, &sq_dept_model);
    corm_query_select(sub, "id");
    corm_query_where(sub, "title = ?");
    corm_query_bind(sub, (corm_value_t){.type = CORM_STRING, .v.s = "Eng"});

    corm_query_t* q = corm_query_new(db, &sq_emp_model);
    corm_expr_t*  sub_expr = corm_expr_subquery(sub);
    assert(sub_expr != NULL);
    /* Build: dept_id IN (SELECT ...) via a raw binop node */
    corm_expr_t* bin = corm_expr_in_subquery(corm_expr_column("dept_id"), sub_expr);
    assert(bin != NULL);
    corm_query_where_expr(q, bin);
    corm_query_free(sub); /* caller may free subquery after snapshot */

    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    /* SQLite: ? placeholders */
    assert(corm_build_sql(q, &sql, CORM_BACKEND_SQLITE) == CORM_OK);
    assert(strstr(corm_strbuf_cstr(&sql), "IN (SELECT") != NULL);
    /* PG: $N renumbering — subquery param must be $1 */
    corm_strbuf_clear(&sql);
    assert(corm_build_sql(q, &sql, CORM_BACKEND_POSTGRES) == CORM_OK);
    assert(strstr(corm_strbuf_cstr(&sql), "IN (SELECT") != NULL);
    assert(strstr(corm_strbuf_cstr(&sql), "$1") != NULL);
    /* Oracle: :N */
    corm_strbuf_clear(&sql);
    assert(corm_build_sql(q, &sql, CORM_BACKEND_ORACLE) == CORM_OK);
    assert(strstr(corm_strbuf_cstr(&sql), ":1") != NULL);
    corm_strbuf_free(&sql);

    /* Live execution on SQLite */
    corm_result_t* res = NULL;
    assert(corm_find(q, &res) == CORM_OK && res != NULL);
    assert(corm_result_row_count(res) == 2); /* alice, bob in Eng */
    corm_result_release(res);
    corm_query_free(q);

    /* ── 2. EXISTS / NOT EXISTS ── */
    corm_query_t* sub2 = corm_query_new(db, &sq_emp_model);
    corm_query_select(sub2, "1");
    corm_query_where(sub2, "dept_id = sq_depts.id");
    corm_expr_t* exists_e = corm_expr_exists(sub2);
    corm_query_free(sub2);
    assert(exists_e != NULL);

    corm_query_t* q2 = corm_query_new(db, &sq_dept_model);
    corm_query_where_expr(q2, exists_e);
    res = NULL;
    assert(corm_find(q2, &res) == CORM_OK && res != NULL);
    assert(corm_result_row_count(res) == 2); /* both depts have emps */
    corm_result_release(res);
    corm_query_free(q2);

    corm_query_t* sub3 = corm_query_new(db, &sq_emp_model);
    corm_query_select(sub3, "1");
    corm_query_where(sub3, "dept_id = sq_depts.id");
    corm_expr_t* not_exists_e = corm_expr_not_exists(sub3);
    corm_query_free(sub3);
    corm_query_t* q3 = corm_query_new(db, &sq_dept_model);
    corm_query_where_expr(q3, not_exists_e);
    res = NULL;
    assert(corm_find(q3, &res) == CORM_OK && res != NULL);
    assert(corm_result_row_count(res) == 0);
    corm_result_release(res);
    corm_query_free(q3);

    /* ── 3. CTE (WITH) — non-recursive ── */
    corm_query_t* cte_sub = corm_query_new(db, &sq_dept_model);
    corm_query_select(cte_sub, "id, title");
    corm_query_where(cte_sub, "id = ?");
    corm_query_bind(cte_sub, (corm_value_t){.type = CORM_INT, .v.i = 1});

    corm_query_t* q4 = corm_query_new(db, &sq_emp_model);
    corm_query_with(q4, "eng_dept", cte_sub);
    corm_query_free(cte_sub);
    corm_query_select(q4, "sq_emps.name");
    corm_query_join(q4, "JOIN eng_dept ON sq_emps.dept_id = eng_dept.id");

    corm_strbuf_init(&sql);
    assert(corm_build_sql(q4, &sql, CORM_BACKEND_SQLITE) == CORM_OK);
    assert(strstr(corm_strbuf_cstr(&sql), "WITH \"eng_dept\" AS (SELECT") != NULL);
    corm_strbuf_free(&sql);

    res = NULL;
    assert(corm_find(q4, &res) == CORM_OK && res != NULL);
    assert(corm_result_row_count(res) == 2);
    corm_result_release(res);
    corm_query_free(q4);

    /* ── 4. Recursive CTE — org hierarchy (WITH RECURSIVE) ── */
    assert(corm_exec(db,
                     "CREATE TABLE sq_nodes (id INTEGER PRIMARY KEY, parent_id INTEGER, "
                     "name TEXT)") == CORM_OK);
    assert(corm_exec(db,
                     "INSERT INTO sq_nodes VALUES (1, NULL, 'root'), (2, 1, 'a'), (3, 1, 'b'), "
                     "(4, 2, 'a1')") == CORM_OK);

    corm_query_t* rec_sub = corm_query_new(db, NULL);
    corm_query_op(rec_sub, CORM_OP_SELECT);
    /* Build raw recursive CTE via corm_raw for the anchor+union, verify WITH RECURSIVE renders */
    corm_query_t* q5 = corm_query_new(db, &sq_dept_model);
    corm_query_t* dummy_cte = corm_query_new(db, &sq_dept_model);
    corm_query_select(dummy_cte, "id");
    corm_query_with_recursive(q5, "rec_cte", dummy_cte);
    corm_query_free(dummy_cte);
    corm_query_free(rec_sub);

    corm_strbuf_init(&sql);
    assert(corm_build_sql(q5, &sql, CORM_BACKEND_SQLITE) == CORM_OK);
    assert(strstr(corm_strbuf_cstr(&sql), "WITH RECURSIVE \"rec_cte\" AS (SELECT") != NULL);
    corm_strbuf_free(&sql);
    corm_query_free(q5);

    /* ── 5. Invalid CTE name fails closed ── */
    corm_query_t* q6 = corm_query_new(db, &sq_emp_model);
    corm_query_t* bad_sub = corm_query_new(db, &sq_dept_model);
    corm_query_with(q6, "bad;name", bad_sub);
    corm_query_free(bad_sub);
    res = NULL;
    assert(corm_find(q6, &res) == CORM_ERR_TYPE);
    corm_query_free(q6);

    /* ── 6. Integer/bool subquery params & qualified column quoting ── */
    corm_query_t* int_sub = corm_query_new(db, &sq_dept_model);
    corm_query_select(int_sub, "id");
    corm_query_where(int_sub, "id = ?");
    corm_query_bind(int_sub, (corm_value_t){.type = CORM_INT64, .v.i = 1});
    corm_expr_t* int_sub_expr = corm_expr_subquery(int_sub);
    corm_query_free(int_sub);

    corm_query_t* qi = corm_query_new(db, &sq_emp_model);
    corm_query_where_expr(qi,
                          corm_expr_in_subquery(corm_expr_column("sq_emps.dept_id"), int_sub_expr));

    corm_strbuf_init(&sql);
    assert(corm_build_sql(qi, &sql, CORM_BACKEND_SQLITE) == CORM_OK);
    assert(strstr(corm_strbuf_cstr(&sql), "\"sq_emps\".\"dept_id\"") != NULL);
    corm_strbuf_clear(&sql);
    assert(corm_build_sql(qi, &sql, CORM_BACKEND_MYSQL) == CORM_OK);
    assert(strstr(corm_strbuf_cstr(&sql), "`sq_emps`.`dept_id`") != NULL);
    corm_strbuf_free(&sql);

    res = NULL;
    assert(corm_find(qi, &res) == CORM_OK && res != NULL);
    assert(corm_result_row_count(res) == 2);
    corm_result_release(res);
    corm_query_free(qi);

    /* ── 7. Multi-CTE $N / :N placeholder renumbering across PG & Oracle ── */
    corm_query_t* pg_q = corm_query_new(db, &sq_emp_model);
    corm_query_t* pg_c1 = corm_query_new(db, &sq_dept_model);
    corm_query_select(pg_c1, "id");
    corm_query_where(pg_c1, "id = ?");
    corm_query_bind(pg_c1, (corm_value_t){.type = CORM_INT, .v.i = 1});
    corm_query_t* pg_c2 = corm_query_new(db, &sq_dept_model);
    corm_query_select(pg_c2, "id");
    corm_query_where(pg_c2, "id = ?");
    corm_query_bind(pg_c2, (corm_value_t){.type = CORM_INT, .v.i = 2});
    corm_query_with(pg_q, "c1", pg_c1);
    corm_query_with(pg_q, "c2", pg_c2);
    corm_query_where(pg_q, "id > ?");
    corm_query_bind(pg_q, (corm_value_t){.type = CORM_INT, .v.i = 0});

    /* Verify standard ? snapshots renumber to $1/$2/$3 on Postgres and :1/:2/:3 on Oracle */
    corm_strbuf_init(&sql);
    assert(corm_build_sql(pg_q, &sql, CORM_BACKEND_POSTGRES) == CORM_OK);
    assert(strstr(corm_strbuf_cstr(&sql), "$1") != NULL);
    assert(strstr(corm_strbuf_cstr(&sql), "$2") != NULL);
    assert(strstr(corm_strbuf_cstr(&sql), "$3") != NULL);
    corm_strbuf_clear(&sql);
    assert(corm_build_sql(pg_q, &sql, CORM_BACKEND_ORACLE) == CORM_OK);
    assert(strstr(corm_strbuf_cstr(&sql), ":1") != NULL);
    assert(strstr(corm_strbuf_cstr(&sql), ":2") != NULL);
    assert(strstr(corm_strbuf_cstr(&sql), ":3") != NULL);

    /* Verify dialect snapshots containing $1 inside CTEs renumber to $1/$2/$3 */
    corm_query_t* pg_q2 = corm_query_new(db, &sq_emp_model);
    corm_query_t* pg_d1 = corm_query_new(db, &sq_dept_model);
    corm_query_select(pg_d1, "id");
    corm_query_where(pg_d1, "id = $1");
    corm_query_bind(pg_d1, (corm_value_t){.type = CORM_INT, .v.i = 1});
    corm_query_t* pg_d2 = corm_query_new(db, &sq_dept_model);
    corm_query_select(pg_d2, "id");
    corm_query_where(pg_d2, "id = $1");
    corm_query_bind(pg_d2, (corm_value_t){.type = CORM_INT, .v.i = 2});
    corm_query_with(pg_q2, "c1", pg_d1);
    corm_query_with(pg_q2, "c2", pg_d2);
    corm_query_where(pg_q2, "id > ?");
    corm_query_bind(pg_q2, (corm_value_t){.type = CORM_INT, .v.i = 0});
    corm_strbuf_clear(&sql);
    assert(corm_build_sql(pg_q2, &sql, CORM_BACKEND_POSTGRES) == CORM_OK);
    assert(strstr(corm_strbuf_cstr(&sql), "$1") != NULL);
    assert(strstr(corm_strbuf_cstr(&sql), "$2") != NULL);
    assert(strstr(corm_strbuf_cstr(&sql), "$3") != NULL);
    corm_query_free(pg_d1);
    corm_query_free(pg_d2);
    corm_query_free(pg_q2);

    corm_strbuf_free(&sql);
    corm_query_free(pg_c1);
    corm_query_free(pg_c2);
    corm_query_free(pg_q);

    corm_close(db);
    PASS();
}

int
main(void)
{
    printf("CORM Predicate Tests\n");
    printf("════════════════════\n\n");

    test_where_in();
    test_where_not_in();
    test_or_where_in();
    test_or_where_not_in();
    test_or_where_null();
    test_or_where_not_null();
    test_or_where_between();
    test_or_where_first_clause();
    test_combined_and_or();
    test_not_in_empty();
    test_null_helpers_invalid_identifier();
    test_where_in_live_sqlite();
    test_where_in_postgres_placeholders();
    test_expr_ast_all_ops_clone_and_dialects();
    test_subquery_and_cte();

    printf("\nResults: %d passed, %d failed\n", tests_passed, tests_failed);
    return tests_failed > 0 ? 1 : 0;
}
