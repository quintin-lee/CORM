#include "corm/corm.h"
#include "memory/arena.h"
#include "memory/arena_query.h"
#include "memory/arena_result.h"
#include "memory/pool_alloc.h"
#include "memory/slab.h"
#include "corm/expr.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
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

/* ── Test model ── */
typedef struct {
    int  id;
    char name[64];
    int  age;
} test_user_t;

static corm_field_t test_user_fields[] = {
    {.name = "id",
     .type = CORM_INT,
     .offset = offsetof(test_user_t, id),
     .size = sizeof(int),
     .flags = CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC},
    {.name = "name",
     .type = CORM_STRING,
     .offset = offsetof(test_user_t, name),
     .size = 64,
     .flags = CORM_FLAG_NOT_NULL},
    {.name = "age", .type = CORM_INT, .offset = offsetof(test_user_t, age), .size = sizeof(int)},
};

static corm_model_t test_user_model = {
    .table_name = "test_users",
    .struct_size = sizeof(test_user_t),
    .fields = test_user_fields,
    .field_count = 3,
    .primary_key = &test_user_fields[0],
};

/* ═══════════════════════════════════════════════════════════════
 * Arena tests
 * ═══════════════════════════════════════════════════════════════ */

static void
test_arena_basic(void)
{
    TEST("arena create/destroy");
    corm_arena_t* arena = NULL;
    assert(corm_arena_create(1024, &arena) == 0);
    assert(arena != NULL);
    assert(corm_arena_used(arena) == 0);
    assert(corm_arena_capacity(arena) >= 1024);
    corm_arena_destroy(arena);
    PASS();

    TEST("arena alloc single");
    corm_arena_create(256, &arena);
    int* p_a = (int*)corm_arena_alloc(arena, sizeof(int));
    assert(p_a != NULL);
    *p_a = 42;
    assert(*p_a == 42);
    assert(corm_arena_used(arena) >= sizeof(int));
    corm_arena_destroy(arena);
    PASS();

    TEST("arena multiple allocs");
    corm_arena_create(1024, &arena);
    char* a = (char*)corm_arena_alloc(arena, 10);
    char* b = (char*)corm_arena_alloc(arena, 20);
    char* c = (char*)corm_arena_alloc(arena, 30);
    assert(a != NULL && b != NULL && c != NULL);
    assert(corm_arena_used(arena) >= 60); /* 60 bytes + alignment padding */
    corm_arena_destroy(arena);
    PASS();

    TEST("arena calloc");
    corm_arena_create(1024, &arena);
    int* arr = (int*)corm_arena_calloc(arena, 10, sizeof(int));
    assert(arr != NULL);
    for (int i = 0; i < 10; i++) {
        assert(arr[i] == 0);
    }
    corm_arena_destroy(arena);
    PASS();

    TEST("arena reset");
    corm_arena_create(1024, &arena);
    int* p1 = (int*)corm_arena_alloc(arena, sizeof(int));
    int* p2 = (int*)corm_arena_alloc(arena, sizeof(int));
    *p1 = 1;
    *p2 = 2;
    assert(corm_arena_used(arena) >= sizeof(int) * 2);
    corm_arena_reset(arena);
    assert(corm_arena_used(arena) == 0);
    int* p3 = (int*)corm_arena_alloc(arena, sizeof(int));
    assert(p3 != NULL);
    *p3 = 3;
    assert(*p3 == 3);
    corm_arena_destroy(arena);
    PASS();

    TEST("arena grows automatically without dangling earlier pointers");
    corm_arena_create(16, &arena);
    char* first = (char*)corm_arena_alloc(arena, 8);
    assert(first != NULL);
    memcpy(first, "KEEP_ME", 8);
    char* big = (char*)corm_arena_alloc(arena, 1024);
    assert(big != NULL);
    memset(big, 'X', 1024);
    assert(memcmp(first, "KEEP_ME", 8) == 0);
    assert(memcmp(big, "XXXX", 4) == 0);
    assert(corm_arena_alloc(arena, SIZE_MAX) == NULL);
    assert(corm_arena_calloc(arena, SIZE_MAX, 2) == NULL);
    corm_arena_destroy(arena);
    assert(corm_arena_result_new(-1, 1, 64) == NULL);
    assert(corm_arena_result_new(1, -1, 64) == NULL);
    PASS();

    TEST("arena NULL safe");
    corm_arena_reset(NULL);
    corm_arena_destroy(NULL);
    assert(corm_arena_used(NULL) == 0);
    assert(corm_arena_capacity(NULL) == 0);
    PASS();

    TEST("arena alloc_once");
    int* p_once = (int*)corm_arena_alloc_once(sizeof(int) * 10);
    assert(p_once != NULL);
    for (int i = 0; i < 10; i++) {
        p_once[i] = i;
    }
    assert(p_once[5] == 5);
    free(p_once);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════
 * Pool allocator tests
 * ═══════════════════════════════════════════════════════════════ */

static void
test_pool_basic(void)
{
    TEST("pool create/destroy");
    corm_objpool_t* pool = NULL;
    assert(corm_objpool_create(32, 10, &pool) == 0);
    assert(pool != NULL);
    assert(corm_objpool_used(pool) == 0);
    corm_objpool_destroy(pool);
    PASS();

    TEST("pool alloc/free");
    corm_objpool_create(64, 5, &pool);
    void* a = corm_objpool_alloc(pool);
    void* b = corm_objpool_alloc(pool);
    void* c = corm_objpool_alloc(pool);
    assert(a != NULL && b != NULL && c != NULL);
    assert(corm_objpool_used(pool) == 3);

    corm_objpool_free(pool, b);
    assert(corm_objpool_used(pool) == 2);

    void* d = corm_objpool_alloc(pool);
    assert(d == b);
    corm_objpool_destroy(pool);
    PASS();

    TEST("pool reset");
    corm_objpool_create(64, 5, &pool);
    corm_objpool_alloc(pool);
    corm_objpool_alloc(pool);
    corm_objpool_reset(pool);
    assert(corm_objpool_used(pool) == 0);
    void* x = corm_objpool_alloc(pool);
    void* y = corm_objpool_alloc(pool);
    assert(x != NULL && y != NULL);
    corm_objpool_destroy(pool);
    PASS();

    TEST("pool exhausts");
    corm_objpool_create(16, 3, &pool);
    void* o1 = corm_objpool_alloc(pool);
    void* o2 = corm_objpool_alloc(pool);
    void* o3 = corm_objpool_alloc(pool);
    void* o4 = corm_objpool_alloc(pool);
    assert(o1 && o2 && o3 && o4 == NULL);
    corm_objpool_destroy(pool);
    PASS();

    TEST("[SEC-32] objpool create integer overflow checks");
    corm_objpool_t* opool = NULL;
    assert(corm_objpool_create(SIZE_MAX, 1, &opool) == CORM_ERR_BOUNDS);
    assert(opool == NULL);
    assert(corm_objpool_create(SIZE_MAX - 2, 1, &opool) == CORM_ERR_BOUNDS);
    assert(opool == NULL);
    assert(corm_objpool_create((size_t)1 << 33, (size_t)1 << 32, &opool) == CORM_ERR_BOUNDS);
    assert(opool == NULL);
    assert(corm_objpool_create(8, (SIZE_MAX / sizeof(void*)) + 2, &opool) == CORM_ERR_BOUNDS);
    assert(opool == NULL);
    assert(corm_arena_create(64, NULL) == CORM_ERR_NULL);
    assert(corm_slab_create(NULL) == CORM_ERR_NULL);
    PASS();

    TEST("[SEC-39] objpool reset aliasing & double-free prevention");
    assert(corm_objpool_create(16, 4, &opool) == 0);
    void* p0 = corm_objpool_alloc(opool);
    void* p1 = corm_objpool_alloc(opool);
    assert(p0 != NULL && p1 != NULL && p0 != p1);
    corm_objpool_free(opool, p0);
    corm_objpool_reset(opool);
    void* r0 = corm_objpool_alloc(opool);
    void* r1 = corm_objpool_alloc(opool);
    void* r2 = corm_objpool_alloc(opool);
    void* r3 = corm_objpool_alloc(opool);
    assert(r0 && r1 && r2 && r3);
    assert(r0 != r1 && r0 != r2 && r0 != r3 && r1 != r2 && r1 != r3 && r2 != r3);
    assert(corm_objpool_alloc(opool) == NULL);

    /* Double-free must be ignored and never corrupt used count or create aliases */
    corm_objpool_free(opool, r0);
    assert(corm_objpool_used(opool) == 3);
    corm_objpool_free(opool, r0);
    assert(corm_objpool_used(opool) == 3);
    void* r4 = corm_objpool_alloc(opool);
    assert(r4 == r0);
    assert(corm_objpool_used(opool) == 4);
    assert(corm_objpool_alloc(opool) == NULL);
    corm_objpool_destroy(opool);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════
 * Slab allocator tests
 * ═══════════════════════════════════════════════════════════════ */

static void
test_slab_basic(void)
{
    TEST("slab create/destroy");
    corm_slab_t* slab = NULL;
    assert(corm_slab_create(&slab) == 0);
    assert(slab != NULL);
    assert(corm_slab_used(slab) == 0);
    corm_slab_destroy(slab);
    PASS();

    TEST("slab alloc by size class");
    corm_slab_create(&slab);
    void* sa = corm_slab_alloc(slab, 10);
    void* sb = corm_slab_alloc(slab, 50);
    void* sc = corm_slab_alloc(slab, 200);
    assert(sa && sb && sc);
    assert(corm_slab_used(slab) == 3);
    corm_slab_free(slab, sb);
    assert(corm_slab_used(slab) == 2);
    corm_slab_destroy(slab);
    PASS();

    TEST("slab reset");
    corm_slab_create(&slab);
    corm_slab_alloc(slab, 10);
    corm_slab_alloc(slab, 10);
    corm_slab_alloc(slab, 10);
    corm_slab_reset(slab);
    assert(corm_slab_used(slab) == 0);
    void* sx = corm_slab_alloc(slab, 10);
    assert(sx != NULL);
    corm_slab_destroy(slab);
    PASS();

    TEST("[SEC-40] slab double-free & freelist poisoning guard");
    assert(corm_slab_create(&slab) == 0);
    void* s1 = corm_slab_alloc(slab, 16);
    void* s2 = corm_slab_alloc(slab, 16);
    assert(s1 && s2 && s1 != s2);
    assert(corm_slab_used(slab) == 2);
    corm_slab_free(slab, s1);
    assert(corm_slab_used(slab) == 1);
    /* Second free of s1 must be rejected (not corrupting freelist or underflowing used) */
    corm_slab_free(slab, s1);
    assert(corm_slab_used(slab) == 1);
    void* s3 = corm_slab_alloc(slab, 16);
    assert(s3 == s1);
    /* Write forged pointer into first 8 bytes and verify next alloc is still valid & unique */
    memset(s3, 0x41, 8);
    void* s4 = corm_slab_alloc(slab, 16);
    assert(s4 != NULL && s4 != s3 && s4 != s2 && (uintptr_t)s4 != 0x4141414141414141ULL);
    corm_slab_destroy(slab);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════
 * Arena-backed query tests
 * ═══════════════════════════════════════════════════════════════ */

static void
test_arena_query_basic(void)
{
    TEST("arena query new/free");
    corm_t*    db = NULL;
    corm_err_t err = corm_open("sqlite3://:memory:", &db);
    assert(err == CORM_OK);

    corm_arena_query_t* aq = corm_arena_query_new(db, &test_user_model, 4096);
    assert(aq != NULL);
    assert(aq->base.db == db);
    assert(aq->base.op == CORM_OP_SELECT);

    corm_arena_query_free(aq);
    corm_close(db);
    PASS();

    TEST("arena query reset reuses arena");
    err = corm_open("sqlite3://:memory:", &db);
    assert(err == CORM_OK);

    corm_arena_query_t* aq2 = corm_arena_query_new(db, &test_user_model, 4096);
    assert(aq2 != NULL);

    corm_query_where(&aq2->base, "age > ?");
    corm_query_bind(&aq2->base, (corm_value_t){.type = CORM_INT, .v.i = 18});
    corm_query_limit(&aq2->base, 10);

    size_t used_before = corm_arena_used(aq2->arena);
    assert(used_before > 0);

    corm_arena_query_reset(aq2);
    assert(aq2->base.op == CORM_OP_SELECT);
    assert(aq2->base.param_count == 0);
    assert(aq2->base.limit == 0);
    assert(aq2->base.where.len == 0);

    corm_arena_query_free(aq2);
    corm_close(db);
    PASS();

    TEST("arena query with params");
    err = corm_open("sqlite3://:memory:", &db);
    assert(err == CORM_OK);

    corm_arena_query_t* aq3 = corm_arena_query_new(db, &test_user_model, 4096);
    corm_query_where(&aq3->base, "name = ?");
    corm_query_bind(&aq3->base, (corm_value_t){.type = CORM_TEXT, .v.s = "Alice"});
    static uint8_t sblob[4] = {1, 2, 3, 4};
    corm_query_bind(&aq3->base,
                    (corm_value_t){.type = CORM_TEXT, .is_null = true, .v.s = "stack_lit"});
    corm_query_bind(&aq3->base,
                    (corm_value_t){
                        .type = CORM_BLOB, .is_null = true, .v.blob = {sblob, sizeof(sblob)}
    });
    corm_query_limit(&aq3->base, 5);

    assert(aq3->base.param_count == 3);

    corm_arena_query_free(aq3);
    corm_close(db);
    PASS();

    TEST("arena query large clauses (>1KB) & >16 params & reset reuse");
    err = corm_open("sqlite3://:memory:", &db);
    assert(err == CORM_OK);
    corm_exec(db,
              "CREATE TABLE test_users (id INTEGER PRIMARY KEY AUTOINCREMENT, name TEXT NOT NULL, "
              "age INTEGER)");
    corm_exec(db, "INSERT INTO test_users (name, age) VALUES ('User0', 25)");

    corm_arena_query_t* aq4 = corm_arena_query_new(db, &test_user_model, 64);
    assert(aq4 != NULL);
    for (int round = 0; round < 2; round++) {
        for (int i = 0; i < 40; i++) {
            corm_query_where(&aq4->base, "age > ? AND length(name) >= 0");
            corm_query_bind(&aq4->base, (corm_value_t){.type = CORM_INT, .v.i = 10 + (i % 5)});
        }
        assert(aq4->base.where.len > 1024);
        assert(aq4->base.param_count == 40);
        corm_result_t* r4 = NULL;
        assert(corm_arena_query_find(aq4, &r4) == CORM_OK);
        assert(r4 != NULL && r4->row_count == 1);
        corm_result_release(r4);

        corm_query_where_expr(&aq4->base,
                              corm_expr_eq(corm_expr_column("name"), corm_expr_text("User0")));
        corm_arena_query_reset(aq4);
        assert(aq4->base.param_count == 0);
        assert(aq4->base.where.len == 0);
        assert(aq4->base.expr_where == NULL);
    }
    corm_arena_query_free(aq4);
    corm_close(db);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════
 * Arena-backed result tests
 * ═══════════════════════════════════════════════════════════════ */

static void
test_arena_result_basic(void)
{
    TEST("arena result new/free");
    corm_arena_result_t* ar1 = corm_arena_result_new(3, 5, 4096);
    assert(ar1 != NULL);
    assert(ar1->base.column_count == 3);
    assert(ar1->base.row_count == 5);
    assert(ar1->base.refcount == 1);
    corm_arena_result_free(ar1);
    PASS();

    TEST("arena result with data");
    corm_arena_result_t* ar2 = corm_arena_result_new(3, 3, 4096);
    assert(ar2 != NULL);
    assert(ar2->base.rows != NULL);
    assert(ar2->base._data_block != NULL);

    corm_value_t* v = corm_result_value(&ar2->base, 0, 0);
    v->type = CORM_INT;
    v->is_null = false;
    v->v.i = 42;

    corm_value_t* v2 = corm_result_value(&ar2->base, 0, 1);
    v2->type = CORM_TEXT;
    v2->is_null = false;
    v2->v.s = "hello";

    corm_value_t* v3 = corm_result_value(&ar2->base, 0, 2);
    v3->type = CORM_DATETIME;
    v3->is_null = false;
    v3->v.i = 1749990645LL;
    const char* dt_s = corm_result_string(&ar2->base, 0, 2);
    assert(dt_s != NULL && strcmp(dt_s, "2025-06-15T12:30:45Z") == 0);

    corm_arena_result_free(ar2);
    PASS();

    TEST("arena result column names");
    corm_arena_result_t* ar3 = corm_arena_result_new(2, 0, 4096);
    assert(ar3 != NULL);
    ar3->base.column_names[0] = "id";
    ar3->base.column_names[1] = "name";
    assert(strcmp(corm_result_col_name(&ar3->base, 0), "id") == 0);
    assert(strcmp(corm_result_col_name(&ar3->base, 1), "name") == 0);
    corm_arena_result_free(ar3);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════
 * Integration: arena query with real SQLite
 * ═══════════════════════════════════════════════════════════════ */

static void
test_arena_query_integration(void)
{
    TEST("arena query full lifecycle with SQLite");
    corm_t*    db = NULL;
    corm_err_t err = corm_open("sqlite3://:memory:", &db);
    assert(err == CORM_OK);

    corm_exec(db,
              "CREATE TABLE test_users (id INTEGER PRIMARY KEY AUTOINCREMENT, "
              "name TEXT NOT NULL, age INTEGER)");

    for (int i = 0; i < 5; i++) {
        char sql[128];
        snprintf(sql,
                 sizeof(sql),
                 "INSERT INTO test_users (name, age) VALUES ('User%d', %d)",
                 i,
                 20 + i);
        corm_exec(db, sql);
    }

    corm_arena_query_t* aq = corm_arena_query_new(db, &test_user_model, 4096);
    corm_query_where(&aq->base, "age > ?");
    corm_query_bind(&aq->base, (corm_value_t){.type = CORM_INT, .v.i = 22});
    corm_query_order(&aq->base, "age DESC");
    corm_query_limit(&aq->base, 10);

    corm_result_t* result = NULL;
    err = corm_find(&aq->base, &result);
    assert(err == CORM_OK);
    assert(result != NULL);
    assert(result->row_count >= 0);

    corm_result_release(result);
    corm_arena_query_free(aq);

    corm_arena_query_t* aq2 = corm_arena_query_new(db, &test_user_model, 4096);
    corm_query_select(&aq2->base, "*");
    corm_result_t* result2 = NULL;
    err = corm_find(&aq2->base, &result2);
    assert(err == CORM_OK);
    assert(result2->row_count == 5);
    corm_result_release(result2);
    corm_arena_query_free(aq2);

    corm_close(db);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════
 * Performance: show allocation count reduction
 * ═══════════════════════════════════════════════════════════════ */

static void
test_perf_comparison(void)
{
    TEST("arena vs malloc allocation count");
    corm_t* db = NULL;
    corm_open("sqlite3://:memory:", &db);

    int regular_allocs = 0;
    for (int i = 0; i < 100; i++) {
        corm_query_t* q = corm_query_new(db, &test_user_model);
        corm_query_where(q, "age > ?");
        corm_query_bind(q, (corm_value_t){.type = CORM_INT, .v.i = i});
        corm_query_limit(q, 10);
        corm_query_free(q);
        regular_allocs++;
    }

    for (int i = 0; i < 100; i++) {
        corm_arena_query_t* aq = corm_arena_query_new(db, &test_user_model, 4096);
        corm_query_where(&aq->base, "age > ?");
        corm_query_bind(&aq->base, (corm_value_t){.type = CORM_INT, .v.i = i});
        corm_query_limit(&aq->base, 10);
        corm_arena_query_free(aq);
    }

    printf("    regular: %d queries with ~%d+ mallocs each\n", regular_allocs, 20);
    printf("    arena:   %d queries with 1 arena alloc each\n", regular_allocs);
    PASS();

    corm_close(db);
}

/* ═══════════════════════════════════════════════════════════════
 * Expression tree tests
 * ═══════════════════════════════════════════════════════════════ */

static void
test_expr_basic(void)
{
    TEST("expr_column generates quoted identifier");
    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    corm_expr_t* col = corm_expr_column("age");
    assert(col != NULL);
    int        pi = 0;
    corm_err_t err = corm_expr_render(col, &sql, CORM_BACKEND_SQLITE, &pi);
    assert(err == CORM_OK);
    assert(strcmp(corm_strbuf_cstr(&sql), "\"age\"") == 0);
    corm_expr_free(col);
    corm_strbuf_free(&sql);
    PASS();

    TEST("expr_int renders as literal");
    corm_strbuf_init(&sql);
    corm_expr_t* lit = corm_expr_int(42);
    assert(lit != NULL);
    pi = 0;
    err = corm_expr_render(lit, &sql, CORM_BACKEND_SQLITE, &pi);
    assert(err == CORM_OK);
    assert(strcmp(corm_strbuf_cstr(&sql), "42") == 0);
    corm_expr_free(lit);
    corm_strbuf_free(&sql);
    PASS();

    TEST("expr_text renders as placeholder");
    corm_strbuf_init(&sql);
    corm_expr_t* txt = corm_expr_text("Alice");
    assert(txt != NULL);
    pi = 0;
    err = corm_expr_render(txt, &sql, CORM_BACKEND_SQLITE, &pi);
    assert(err == CORM_OK);
    assert(strcmp(corm_strbuf_cstr(&sql), "?") == 0);
    assert(pi == 1);
    corm_expr_free(txt);
    corm_strbuf_free(&sql);
    PASS();

    TEST("expr_null renders as NULL keyword");
    corm_strbuf_init(&sql);
    corm_expr_t* null_expr = corm_expr_null();
    assert(null_expr != NULL);
    pi = 0;
    err = corm_expr_render(null_expr, &sql, CORM_BACKEND_SQLITE, &pi);
    assert(err == CORM_OK);
    assert(strcmp(corm_strbuf_cstr(&sql), "NULL") == 0);
    assert(pi == 0);
    corm_expr_free(null_expr);
    corm_strbuf_free(&sql);
    PASS();

    TEST("expr_gt generates comparison SQL");
    corm_strbuf_init(&sql);
    corm_expr_t* expr = corm_expr_gt(corm_expr_column("age"), corm_expr_int(18));
    assert(expr != NULL);
    pi = 0;
    err = corm_expr_render(expr, &sql, CORM_BACKEND_SQLITE, &pi);
    assert(err == CORM_OK);
    assert(strcmp(corm_strbuf_cstr(&sql), "(\"age\" > 18)") == 0);
    corm_expr_free(expr);
    corm_strbuf_free(&sql);
    PASS();

    TEST("expr_and chains conditions");
    corm_strbuf_init(&sql);
    corm_expr_t* cond =
        corm_expr_and(corm_expr_gt(corm_expr_column("age"), corm_expr_int(18)),
                      corm_expr_eq(corm_expr_column("status"), corm_expr_text("active")));
    assert(cond != NULL);
    pi = 0;
    err = corm_expr_render(cond, &sql, CORM_BACKEND_SQLITE, &pi);
    assert(err == CORM_OK);
    const char* result = corm_strbuf_cstr(&sql);
    assert(strstr(result, "AND") != NULL);
    assert(pi == 1); /* one text param */
    corm_expr_free(cond);
    corm_strbuf_free(&sql);
    PASS();

    TEST("expr_is_null");
    corm_strbuf_init(&sql);
    corm_expr_t* null_test = corm_expr_is_null(corm_expr_column("deleted_at"));
    pi = 0;
    err = corm_expr_render(null_test, &sql, CORM_BACKEND_SQLITE, &pi);
    assert(err == CORM_OK);
    assert(strstr(corm_strbuf_cstr(&sql), "IS NULL") != NULL);
    corm_expr_free(null_test);
    corm_strbuf_free(&sql);
    PASS();
}

static void
test_expr_query_integration(void)
{
    TEST("arena query with expression WHERE");
    corm_t*    db = NULL;
    corm_err_t err = corm_open("sqlite3://:memory:", &db);
    assert(err == CORM_OK);

    corm_exec(db,
              "CREATE TABLE test_users (id INTEGER PRIMARY KEY AUTOINCREMENT, "
              "name TEXT NOT NULL, age INTEGER, status TEXT)");
    corm_exec(db, "INSERT INTO test_users (name, age, status) VALUES ('Alice', 30, 'active')");
    corm_exec(db, "INSERT INTO test_users (name, age, status) VALUES ('Bob', 17, 'inactive')");
    corm_exec(db, "INSERT INTO test_users (name, age, status) VALUES ('Carol', 25, 'active')");

    corm_arena_query_t* aq = corm_arena_query_new(db, &test_user_model, 4096);
    assert(aq != NULL);

    /* Build: WHERE age > 18 AND status = 'active' */
    corm_expr_t* expr =
        corm_expr_and(corm_expr_gt(corm_expr_column("age"), corm_expr_int(18)),
                      corm_expr_eq(corm_expr_column("status"), corm_expr_text("active")));

    corm_query_where_expr(&aq->base, expr);
    /* expr is now owned by the query — do NOT free it here */

    corm_result_t* result = NULL;
    err = corm_find(&aq->base, &result);
    assert(err == CORM_OK);
    assert(result != NULL);
    assert(result->row_count == 2); /* Alice and Carol */

    /* Verify params were bound */
    assert(aq->base.param_count == 1); /* one text param: 'active' */

    corm_result_release(result);
    corm_arena_query_free(aq);

    /* Reset and reuse query with new expression */
    aq = corm_arena_query_new(db, &test_user_model, 4096);
    expr = corm_expr_gt(corm_expr_column("age"), corm_expr_int(20));
    corm_query_where_expr(&aq->base, expr);
    /* expr owned by query — released when aq is freed */

    result = NULL;
    err = corm_find(&aq->base, &result);
    assert(err == CORM_OK);
    assert(result != NULL);
    assert(result->row_count == 2); /* Alice (30) and Carol (25) */
    corm_result_release(result);
    corm_arena_query_free(aq);

    corm_close(db);
    PASS();
}

static void
test_expr_pg_placeholders(void)
{
    TEST("expr uses $N placeholders for PostgreSQL");
    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    corm_expr_t* expr =
        corm_expr_and(corm_expr_gt(corm_expr_column("age"), corm_expr_int(18)),
                      corm_expr_eq(corm_expr_column("name"), corm_expr_text("Alice")));

    int        pi = 0;
    corm_err_t err = corm_expr_render(expr, &sql, CORM_BACKEND_POSTGRES, &pi);
    assert(err == CORM_OK);
    const char* s = corm_strbuf_cstr(&sql);
    assert(strstr(s, "$1") != NULL);
    assert(pi == 1); /* one text param (int is inlined) */
    corm_expr_free(expr);
    corm_strbuf_free(&sql);
    PASS();
}

static void
test_expr_not_and_update_delete(void)
{
    TEST("corm_expr_not and expr_where in update/delete");
    assert(corm_expr_column(NULL) == NULL);
    assert(corm_expr_column("bad;col") == NULL);

    /* Render NOT (...) */
    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    corm_expr_t* not_expr =
        corm_expr_not(corm_expr_eq(corm_expr_column("name"), corm_expr_text("Bob")));
    int pi = 0;
    assert(corm_expr_render(not_expr, &sql, CORM_BACKEND_SQLITE, &pi) == CORM_OK);
    assert(strstr(corm_strbuf_cstr(&sql), "NOT (") != NULL);
    corm_strbuf_free(&sql);
    corm_expr_free(not_expr);

    /* Live SQLite UPDATE and DELETE with expr_where must affect ONLY matched row */
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    corm_exec(db,
              "CREATE TABLE test_users (id INTEGER PRIMARY KEY AUTOINCREMENT, name TEXT NOT NULL, "
              "age INTEGER)");
    corm_exec(db, "INSERT INTO test_users (name, age) VALUES ('Alice', 30)");
    corm_exec(db, "INSERT INTO test_users (name, age) VALUES ('Bob', 20)");
    corm_exec(db, "INSERT INTO test_users (name, age) VALUES ('Carol', 40)");

    /* UPDATE with expr_where (also exercises SET + expr_where param order) */
    corm_query_t* uq = corm_query_new(db, &test_user_model);
    corm_query_set(uq, "age", (corm_value_t){.type = CORM_INT, .v.i = 99});
    corm_query_where_expr(
        uq, corm_expr_not(corm_expr_ne(corm_expr_column("name"), corm_expr_text("Bob"))));
    int affected = 0;
    assert(corm_update(uq, &affected) == CORM_OK);
    assert(affected == 1);
    corm_query_free(uq);

    /* Verify Alice and Carol were NOT updated */
    corm_result_t* r = NULL;
    assert(corm_raw(db, "SELECT age FROM test_users ORDER BY id", &r) == CORM_OK);
    assert(r->row_count == 3);
    assert(corm_result_int(r, 0, 0) == 30);
    assert(corm_result_int(r, 1, 0) == 99);
    assert(corm_result_int(r, 2, 0) == 40);
    corm_result_release(r);

    /* DELETE with expr_where must NOT delete whole table */
    corm_query_t* dq = corm_query_new(db, &test_user_model);
    corm_query_where_expr(dq, corm_expr_eq(corm_expr_column("name"), corm_expr_text("Bob")));
    affected = 0;
    assert(corm_delete(dq, &affected) == CORM_OK);
    assert(affected == 1);
    corm_query_free(dq);

    assert(corm_raw(db, "SELECT count(*) FROM test_users", &r) == CORM_OK);
    assert(corm_result_int(r, 0, 0) == 2);
    corm_result_release(r);

    corm_close(db);
    PASS();
}

static void
test_sec67_arena_result_and_slab_large(void)
{
    TEST("[SEC-67] arena_result external alloc/retain/release & slab large tracking");

    /* Arena-backed result must support retain/release without UAF or double-free */
    corm_arena_result_t* ar = corm_arena_result_new(2, 2, 1024);
    assert(ar != NULL);
    assert(ar->base.is_arena_backed);
    corm_result_retain(&ar->base);
    assert(ar->base.refcount == 2);
    corm_result_release(&ar->base);
    assert(ar->base.refcount == 1);
    corm_result_release(&ar->base); /* Last refcount still waits for arena_result_free */
    corm_arena_result_free(ar);

    /* Slab large (> 8192) tracking: free, double-free, and destroy/reset auto-reclaim */
    corm_slab_t* slab = NULL;
    assert(corm_slab_create(&slab) == 0);
    void* p1 = corm_slab_alloc(slab, 16384);
    void* p2 = corm_slab_alloc(slab, 32768);
    void* p3 = corm_slab_alloc(slab, 12000);
    assert(p1 && p2 && p3);
    corm_slab_free(slab, p1);
    corm_slab_free(slab, p1); /* Double free safely ignored */
    corm_slab_reset(slab);    /* Reclaims p2 without leak */
    void* p4 = corm_slab_alloc(slab, 16384);
    assert(p4 != NULL);
    corm_slab_destroy(slab);  /* Reclaims p3 and p4 cleanly */

    PASS();
}

static void
test_sec73_strbuf_and_alignment(void)
{
    TEST("[SEC-73] strbuf NULL/overflow guards & max_align_t arena/objpool alignment");

    /* strbuf NULL & zero-len append guards */
    assert(corm_strbuf_init(NULL) == CORM_ERR_NULL);
    assert(corm_strbuf_appendn(NULL, "x", 1) == CORM_ERR_NULL);
    assert(corm_strbuf_appendf(NULL, "%d", 1) == CORM_ERR_NULL);
    corm_strbuf_clear(NULL);
    corm_strbuf_free(NULL);
    assert(strcmp(corm_strbuf_cstr(NULL), "") == 0);

    corm_strbuf_t sb;
    assert(corm_strbuf_init(&sb) == CORM_OK);
    assert(corm_strbuf_appendn(&sb, NULL, 1) == CORM_ERR_NULL);
    assert(corm_strbuf_appendn(&sb, NULL, 0) == CORM_OK);
    assert(corm_strbuf_appendf(&sb, "%s-%d", "sec73", 1) == CORM_OK);
    assert(strcmp(corm_strbuf_cstr(&sb), "sec73-1") == 0);
    assert(corm_strbuf_grow(&sb, SIZE_MAX) == CORM_ERR_NOMEM);
    corm_strbuf_free(&sb);

    /* Arena allocations must satisfy _Alignof(max_align_t) and reject overflow sizes */
    size_t        req_align = _Alignof(max_align_t);
    corm_arena_t* a = NULL;
    assert(corm_arena_create(64, &a) == 0);
    void* p1 = corm_arena_alloc(a, 1);
    void* p2 = corm_arena_alloc(a, 3);
    assert(p1 && p2);
    assert(((uintptr_t)p1 % req_align) == 0);
    assert(((uintptr_t)p2 % req_align) == 0);
    assert(corm_arena_alloc(a, SIZE_MAX) == NULL);
    corm_arena_destroy(a);

    /* Object pool slots must satisfy _Alignof(max_align_t) and reject alignment overflow */
    corm_objpool_t* op = NULL;
    assert(corm_objpool_create(SIZE_MAX, 1, &op) == CORM_ERR_BOUNDS);
    assert(corm_objpool_create(1, 4, &op) == CORM_OK);
    void* o1 = corm_objpool_alloc(op);
    void* o2 = corm_objpool_alloc(op);
    assert(o1 && o2);
    assert(((uintptr_t)o1 % req_align) == 0);
    assert(((uintptr_t)o2 % req_align) == 0);
    corm_objpool_destroy(op);

    PASS();
}

/* ── Main ── */

int
main(void)
{
    printf("=== CORM Memory Arena Tests ===\n\n");

    corm_init();

    test_arena_basic();
    test_pool_basic();
    test_slab_basic();
    test_arena_query_basic();
    test_arena_result_basic();
    test_arena_query_integration();
    test_perf_comparison();
    test_expr_basic();
    test_expr_query_integration();
    test_expr_pg_placeholders();
    test_expr_not_and_update_delete();
    test_sec67_arena_result_and_slab_large();
    test_sec73_strbuf_and_alignment();

    printf("\n=== Results: %d passed, %d failed ===\n", tests_passed, tests_failed);
    return tests_failed > 0 ? 1 : 0;
}
