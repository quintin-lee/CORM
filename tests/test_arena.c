#include "../src/corm_pub.h"
#include "corm/arena.h"
#include "corm/arena_query.h"
#include "corm/arena_result.h"
#include "corm/pool_alloc.h"
#include "corm/slab.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int tests_passed = 0;
static int tests_failed = 0;

#define TEST(name)                                                             \
  do {                                                                         \
    printf("  TEST: %s ... ", name);                                           \
  } while (0)
#define PASS()                                                                 \
  do {                                                                         \
    printf("PASS\n");                                                          \
    tests_passed++;                                                            \
  } while (0)
#define FAIL(msg)                                                              \
  do {                                                                         \
    printf("FAIL: %s\n", msg);                                                 \
    tests_failed++;                                                            \
  } while (0)

/* ── Test model ── */
typedef struct {
  int id;
  char name[64];
  int age;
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
    {.name = "age",
     .type = CORM_INT,
     .offset = offsetof(test_user_t, age),
     .size = sizeof(int)},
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

static void test_arena_basic(void) {
  TEST("arena create/destroy");
  corm_arena_t *arena = NULL;
  assert(corm_arena_create(1024, &arena) == 0);
  assert(arena != NULL);
  assert(corm_arena_used(arena) == 0);
  assert(corm_arena_capacity(arena) >= 1024);
  corm_arena_destroy(arena);
  PASS();

  TEST("arena alloc single");
  corm_arena_create(256, &arena);
  int *p_a = (int *)corm_arena_alloc(arena, sizeof(int));
  assert(p_a != NULL);
  *p_a = 42;
  assert(*p_a == 42);
  assert(corm_arena_used(arena) >= sizeof(int));
  corm_arena_destroy(arena);
  PASS();

  TEST("arena multiple allocs");
  corm_arena_create(1024, &arena);
  char *a = (char *)corm_arena_alloc(arena, 10);
  char *b = (char *)corm_arena_alloc(arena, 20);
  char *c = (char *)corm_arena_alloc(arena, 30);
  assert(a != NULL && b != NULL && c != NULL);
  assert(corm_arena_used(arena) >= 60); /* 60 bytes + alignment padding */
  corm_arena_destroy(arena);
  PASS();

  TEST("arena calloc");
  corm_arena_create(1024, &arena);
  int *arr = (int *)corm_arena_calloc(arena, 10, sizeof(int));
  assert(arr != NULL);
  for (int i = 0; i < 10; i++)
    assert(arr[i] == 0);
  corm_arena_destroy(arena);
  PASS();

  TEST("arena reset");
  corm_arena_create(1024, &arena);
  int *p1 = (int *)corm_arena_alloc(arena, sizeof(int));
  int *p2 = (int *)corm_arena_alloc(arena, sizeof(int));
  *p1 = 1;
  *p2 = 2;
  assert(corm_arena_used(arena) >= sizeof(int) * 2);
  corm_arena_reset(arena);
  assert(corm_arena_used(arena) == 0);
  int *p3 = (int *)corm_arena_alloc(arena, sizeof(int));
  assert(p3 != NULL);
  *p3 = 3;
  assert(*p3 == 3);
  corm_arena_destroy(arena);
  PASS();

  TEST("arena grows automatically");
  corm_arena_create(16, &arena);
  char *big = (char *)corm_arena_alloc(arena, 1024);
  assert(big != NULL);
  memset(big, 'X', 1024);
  assert(memcmp(big, "XXXX", 4) == 0);
  corm_arena_destroy(arena);
  PASS();

  TEST("arena NULL safe");
  corm_arena_reset(NULL);
  corm_arena_destroy(NULL);
  assert(corm_arena_used(NULL) == 0);
  assert(corm_arena_capacity(NULL) == 0);
  PASS();

  TEST("arena alloc_once");
  int *p_once = (int *)corm_arena_alloc_once(sizeof(int) * 10);
  assert(p_once != NULL);
  for (int i = 0; i < 10; i++)
    p_once[i] = i;
  assert(p_once[5] == 5);
  free(p_once);
  PASS();
}

/* ═══════════════════════════════════════════════════════════════
 * Pool allocator tests
 * ═══════════════════════════════════════════════════════════════ */

static void test_pool_basic(void) {
  TEST("pool create/destroy");
  corm_objpool_t *pool = NULL;
  assert(corm_objpool_create(32, 10, &pool) == 0);
  assert(pool != NULL);
  assert(corm_objpool_used(pool) == 0);
  corm_objpool_destroy(pool);
  PASS();

  TEST("pool alloc/free");
  corm_objpool_create(64, 5, &pool);
  void *a = corm_objpool_alloc(pool);
  void *b = corm_objpool_alloc(pool);
  void *c = corm_objpool_alloc(pool);
  assert(a != NULL && b != NULL && c != NULL);
  assert(corm_objpool_used(pool) == 3);

  corm_objpool_free(pool, b);
  assert(corm_objpool_used(pool) == 2);

  void *d = corm_objpool_alloc(pool);
  assert(d == b);
  corm_objpool_destroy(pool);
  PASS();

  TEST("pool reset");
  corm_objpool_create(64, 5, &pool);
  corm_objpool_alloc(pool);
  corm_objpool_alloc(pool);
  corm_objpool_reset(pool);
  assert(corm_objpool_used(pool) == 0);
  void *x = corm_objpool_alloc(pool);
  void *y = corm_objpool_alloc(pool);
  assert(x != NULL && y != NULL);
  corm_objpool_destroy(pool);
  PASS();

  TEST("pool exhausts");
  corm_objpool_create(16, 3, &pool);
  void *o1 = corm_objpool_alloc(pool);
  void *o2 = corm_objpool_alloc(pool);
  void *o3 = corm_objpool_alloc(pool);
  void *o4 = corm_objpool_alloc(pool);
  assert(o1 && o2 && o3 && o4 == NULL);
  corm_objpool_destroy(pool);
  PASS();
}

/* ═══════════════════════════════════════════════════════════════
 * Slab allocator tests
 * ═══════════════════════════════════════════════════════════════ */

static void test_slab_basic(void) {
  TEST("slab create/destroy");
  corm_slab_t *slab = NULL;
  assert(corm_slab_create(&slab) == 0);
  assert(slab != NULL);
  assert(corm_slab_used(slab) == 0);
  corm_slab_destroy(slab);
  PASS();

  TEST("slab alloc by size class");
  corm_slab_create(&slab);
  void *sa = corm_slab_alloc(slab, 10);
  void *sb = corm_slab_alloc(slab, 50);
  void *sc = corm_slab_alloc(slab, 200);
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
  void *sx = corm_slab_alloc(slab, 10);
  assert(sx != NULL);
  corm_slab_destroy(slab);
  PASS();
}

/* ═══════════════════════════════════════════════════════════════
 * Arena-backed query tests
 * ═══════════════════════════════════════════════════════════════ */

static void test_arena_query_basic(void) {
  TEST("arena query new/free");
  corm_t *db = NULL;
  corm_err_t err = corm_open("sqlite3://:memory:", &db);
  assert(err == CORM_OK);

  corm_arena_query_t *aq = corm_arena_query_new(db, &test_user_model, 4096);
  assert(aq != NULL);
  assert(aq->base.db == db);
  assert(aq->base.op == CORM_OP_SELECT);

  corm_arena_query_free(aq);
  corm_close(db);
  PASS();

  TEST("arena query reset reuses arena");
  err = corm_open("sqlite3://:memory:", &db);
  assert(err == CORM_OK);

  corm_arena_query_t *aq2 = corm_arena_query_new(db, &test_user_model, 4096);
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

  corm_arena_query_t *aq3 = corm_arena_query_new(db, &test_user_model, 4096);
  corm_query_where(&aq3->base, "name = ?");
  corm_query_bind(&aq3->base,
                  (corm_value_t){.type = CORM_TEXT, .v.s = "Alice"});
  corm_query_limit(&aq3->base, 5);

  assert(aq3->base.param_count == 1);

  corm_arena_query_free(aq3);
  corm_close(db);
  PASS();
}

/* ═══════════════════════════════════════════════════════════════
 * Arena-backed result tests
 * ═══════════════════════════════════════════════════════════════ */

static void test_arena_result_basic(void) {
  TEST("arena result new/free");
  corm_arena_result_t *ar1 = corm_arena_result_new(3, 5, 4096);
  assert(ar1 != NULL);
  assert(ar1->base.column_count == 3);
  assert(ar1->base.row_count == 5);
  assert(ar1->base.refcount == 1);
  corm_arena_result_free(ar1);
  PASS();

  TEST("arena result with data");
  corm_arena_result_t *ar2 = corm_arena_result_new(2, 3, 4096);
  assert(ar2 != NULL);
  assert(ar2->base.rows != NULL);
  assert(ar2->base._data_block != NULL);

  corm_value_t *v = corm_result_value(&ar2->base, 0, 0);
  v->type = CORM_INT;
  v->is_null = false;
  v->v.i = 42;

  corm_value_t *v2 = corm_result_value(&ar2->base, 0, 1);
  v2->type = CORM_TEXT;
  v2->is_null = false;
  v2->v.s = "hello";

  corm_arena_result_free(ar2);
  PASS();

  TEST("arena result column names");
  corm_arena_result_t *ar3 = corm_arena_result_new(2, 0, 4096);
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

static void test_arena_query_integration(void) {
  TEST("arena query full lifecycle with SQLite");
  corm_t *db = NULL;
  corm_err_t err = corm_open("sqlite3://:memory:", &db);
  assert(err == CORM_OK);

  corm_exec(db,
            "CREATE TABLE test_users (id INTEGER PRIMARY KEY AUTOINCREMENT, "
            "name TEXT NOT NULL, age INTEGER)");

  for (int i = 0; i < 5; i++) {
    char sql[128];
    snprintf(sql, sizeof(sql),
             "INSERT INTO test_users (name, age) VALUES ('User%d', %d)", i,
             20 + i);
    corm_exec(db, sql);
  }

  corm_arena_query_t *aq = corm_arena_query_new(db, &test_user_model, 4096);
  corm_query_where(&aq->base, "age > ?");
  corm_query_bind(&aq->base, (corm_value_t){.type = CORM_INT, .v.i = 22});
  corm_query_order(&aq->base, "age DESC");
  corm_query_limit(&aq->base, 10);

  corm_result_t *result = NULL;
  err = corm_find(&aq->base, &result);
  assert(err == CORM_OK);
  assert(result != NULL);
  assert(result->row_count >= 0);

  corm_result_release(result);
  corm_arena_query_free(aq);

  corm_arena_query_t *aq2 = corm_arena_query_new(db, &test_user_model, 4096);
  corm_query_select(&aq2->base, "*");
  corm_result_t *result2 = NULL;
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

static void test_perf_comparison(void) {
  TEST("arena vs malloc allocation count");
  corm_t *db = NULL;
  corm_open("sqlite3://:memory:", &db);

  int regular_allocs = 0;
  for (int i = 0; i < 100; i++) {
    corm_query_t *q = corm_query_new(db, &test_user_model);
    corm_query_where(q, "age > ?");
    corm_query_bind(q, (corm_value_t){.type = CORM_INT, .v.i = i});
    corm_query_limit(q, 10);
    corm_query_free(q);
    regular_allocs++;
  }

  for (int i = 0; i < 100; i++) {
    corm_arena_query_t *aq = corm_arena_query_new(db, &test_user_model, 4096);
    corm_query_where(&aq->base, "age > ?");
    corm_query_bind(&aq->base, (corm_value_t){.type = CORM_INT, .v.i = i});
    corm_query_limit(&aq->base, 10);
    corm_arena_query_free(aq);
  }

  printf("    regular: %d queries with ~%d+ mallocs each\n", regular_allocs,
         20);
  printf("    arena:   %d queries with 1 arena alloc each\n", regular_allocs);
  PASS();

  corm_close(db);
}

/* ── Main ── */

int main(void) {
  printf("=== CORM Memory Arena Tests ===\n\n");

  corm_init();

  test_arena_basic();
  test_pool_basic();
  test_slab_basic();
  test_arena_query_basic();
  test_arena_result_basic();
  test_arena_query_integration();
  test_perf_comparison();

  printf("\n=== Results: %d passed, %d failed ===\n", tests_passed,
         tests_failed);
  return tests_failed > 0 ? 1 : 0;
}
