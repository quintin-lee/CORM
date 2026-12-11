#include "corm/corm_pub.h"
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

    corm_query_t* q = corm_query_new(db, NULL);
    corm_value_t  vals[3] = {
        {.type = CORM_INT, .v.i = 10},
        {.type = CORM_INT, .v.i = 20},
        {.type = CORM_INT, .v.i = 30},
    };
    corm_query_where_in(q, "age", vals, 3);
    assert(strstr(corm_strbuf_cstr(&q->where), "age IN (?, ?, ?)") != NULL);
    assert(q->param_count == 3);

    corm_value_t min_v = {.type = CORM_INT, .v.i = 1};
    corm_value_t max_v = {.type = CORM_INT, .v.i = 100};
    corm_query_where_between(q, "score", min_v, max_v);
    assert(strstr(corm_strbuf_cstr(&q->where), "score BETWEEN ? AND ?") != NULL);
    assert(q->param_count == 5);

    corm_query_free(q);
    corm_close(db);
    PASS();
}

static void
test_where_not_in(void)
{
    TEST("corm_query_where_not_in generates correct SQL");
    corm_t* db = open_test_db();

    corm_query_t* q = corm_query_new(db, NULL);
    corm_value_t  vals[2] = {
        {.type = CORM_INT, .v.i = 1},
        {.type = CORM_INT, .v.i = 2},
    };
    corm_query_where_not_in(q, "id", vals, 2);
    assert(strstr(corm_strbuf_cstr(&q->where), "id NOT IN (?, ?)") != NULL);
    assert(q->param_count == 2);

    corm_query_free(q);
    corm_close(db);
    PASS();
}

static void
test_or_where_in(void)
{
    TEST("corm_query_or_where_in uses OR conjunction");
    corm_t* db = open_test_db();

    corm_query_t* q = corm_query_new(db, NULL);
    corm_query_where(q, "active = ?");
    corm_query_bind(q, ((corm_value_t){.type = CORM_INT, .v.i = 1}));

    corm_value_t vals[2] = {
        {.type = CORM_INT, .v.i = 10},
        {.type = CORM_INT, .v.i = 20},
    };
    corm_query_or_where_in(q, "dept", vals, 2);

    const char* sql = corm_strbuf_cstr(&q->where);
    assert(strstr(sql, "active = ?") != NULL);
    assert(strstr(sql, " OR dept IN (?, ?)") != NULL);
    assert(q->param_count == 3);

    corm_query_free(q);
    corm_close(db);
    PASS();
}

static void
test_or_where_not_in(void)
{
    TEST("corm_query_or_where_not_in uses OR + NOT IN");
    corm_t* db = open_test_db();

    corm_query_t* q = corm_query_new(db, NULL);
    corm_query_where(q, "status = ?");
    corm_query_bind(q, ((corm_value_t){.type = CORM_STRING, .v.s = "active"}));

    corm_value_t vals[2] = {
        {.type = CORM_INT, .v.i = 5},
        {.type = CORM_INT, .v.i = 6},
    };
    corm_query_or_where_not_in(q, "category", vals, 2);

    const char* sql = corm_strbuf_cstr(&q->where);
    assert(strstr(sql, " OR category NOT IN (?, ?)") != NULL);
    assert(q->param_count == 3);

    corm_query_free(q);
    corm_close(db);
    PASS();
}

static void
test_or_where_null(void)
{
    TEST("corm_query_or_where_null uses OR IS NULL");
    corm_t* db = open_test_db();

    corm_query_t* q = corm_query_new(db, NULL);
    corm_query_where(q, "age > ?");
    corm_query_bind(q, ((corm_value_t){.type = CORM_INT, .v.i = 18}));
    corm_query_or_where_null(q, "nickname");

    const char* sql = corm_strbuf_cstr(&q->where);
    assert(strstr(sql, "nickname IS NULL") != NULL);
    assert(strstr(sql, " OR ") != NULL);

    corm_query_free(q);
    corm_close(db);
    PASS();
}

static void
test_or_where_not_null(void)
{
    TEST("corm_query_or_where_not_null uses OR IS NOT NULL");
    corm_t* db = open_test_db();

    corm_query_t* q = corm_query_new(db, NULL);
    corm_query_where(q, "age < ?");
    corm_query_bind(q, ((corm_value_t){.type = CORM_INT, .v.i = 65}));
    corm_query_or_where_not_null(q, "retired_at");

    const char* sql = corm_strbuf_cstr(&q->where);
    assert(strstr(sql, "retired_at IS NOT NULL") != NULL);
    assert(strstr(sql, " OR ") != NULL);

    corm_query_free(q);
    corm_close(db);
    PASS();
}

static void
test_or_where_between(void)
{
    TEST("corm_query_or_where_between uses OR BETWEEN");
    corm_t* db = open_test_db();

    corm_query_t* q = corm_query_new(db, NULL);
    corm_query_where(q, "name = ?");
    corm_query_bind(q, ((corm_value_t){.type = CORM_STRING, .v.s = "test"}));

    corm_value_t lo = {.type = CORM_INT, .v.i = 10};
    corm_value_t hi = {.type = CORM_INT, .v.i = 20};
    corm_query_or_where_between(q, "score", lo, hi);

    const char* sql = corm_strbuf_cstr(&q->where);
    assert(strstr(sql, " OR score BETWEEN ? AND ?") != NULL);
    assert(q->param_count == 3);

    corm_query_free(q);
    corm_close(db);
    PASS();
}

static void
test_or_where_first_clause(void)
{
    TEST("OR variant as first clause omits prefix");
    corm_t* db = open_test_db();

    corm_query_t* q = corm_query_new(db, NULL);
    corm_query_or_where_null(q, "deleted_at");
    /* First clause: no OR prefix, just "field IS NULL" */
    assert(strcmp(corm_strbuf_cstr(&q->where), "deleted_at IS NULL") == 0);

    /* Second clause: adds OR */
    corm_query_or_where_null(q, "archived_at");
    assert(strstr(corm_strbuf_cstr(&q->where), " OR archived_at IS NULL") != NULL);

    corm_query_free(q);
    corm_close(db);
    PASS();
}

static void
test_combined_and_or(void)
{
    TEST("AND + OR clauses compose correctly");
    corm_t* db = open_test_db();

    corm_query_t* q = corm_query_new(db, NULL);
    corm_query_where(q, "active = ?");
    corm_query_bind(q, ((corm_value_t){.type = CORM_INT, .v.i = 1}));

    corm_query_or_where_null(q, "deleted_at");

    corm_query_where_between(q,
                             "score",
                             ((corm_value_t){.type = CORM_INT, .v.i = 50}),
                             ((corm_value_t){.type = CORM_INT, .v.i = 100}));

    const char* sql = corm_strbuf_cstr(&q->where);
    assert(strstr(sql, "active = ?") != NULL);
    assert(strstr(sql, " OR deleted_at IS NULL") != NULL);
    assert(strstr(sql, " AND score BETWEEN ? AND ?") != NULL);

    corm_query_free(q);
    corm_close(db);
    PASS();
}

static void
test_not_in_empty(void)
{
    TEST("where_not_in with count=0 is no-op");
    corm_t* db = open_test_db();

    corm_query_t* q = corm_query_new(db, NULL);
    corm_query_where_not_in(q, "id", NULL, 0);
    assert(corm_strbuf_cstr(&q->where)[0] == '\0');
    assert(q->param_count == 0);

    corm_query_free(q);
    corm_close(db);
    PASS();
}

static void
test_null_helpers_invalid_identifier(void)
{
    TEST("IS NULL helpers reject invalid identifiers silently");
    corm_t* db = open_test_db();

    corm_query_t* q = corm_query_new(db, NULL);
    corm_query_where(q, "1 = 1");

    corm_query_or_where_null(q, "bad id");
    corm_query_or_where_not_null(q, "DROP TABLE users");
    /* WHERE clause unchanged — no extra clauses appended */
    assert(strcmp(corm_strbuf_cstr(&q->where), "1 = 1") == 0);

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
    assert(null_txt != NULL && null_txt->data.lit.value.is_null);
    corm_expr_free(null_txt);
    assert(corm_expr_in(NULL, NULL, 0) == NULL);

    corm_expr_free(cloned);
    corm_expr_free(tree);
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

    printf("\nResults: %d passed, %d failed\n", tests_passed, tests_failed);
    return tests_failed > 0 ? 1 : 0;
}
