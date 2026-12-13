/*
 * test_oom.c — Systematic Out-Of-Memory (OOM) fault injection test suite.
 *
 * Uses CORM's public corm_set_allocator() hook to inject deterministic allocation
 * failures at every allocation point (1..N) across core subsystems, verifying:
 *   1. No crashes, NULL dereferences, or double-frees on any OOM point.
 *   2. Zero leaked CORM allocations (live_allocs delta == 0 after cleanup).
 */
#define _POSIX_C_SOURCE 200809L

#include "../src/cache/cache_internal.h"
#include "../src/internal/corm_internal.h"
#include "corm/cache.h"
#include "corm/corm.h"
#include "corm/expr.h"
#include "corm/future.h"
#include "corm/pool.h"

#include <assert.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ── Deterministic failing allocator ── */

static pthread_mutex_t g_oom_mu = PTHREAD_MUTEX_INITIALIZER;
static int             g_fail_countdown = -1; /* -1 = disabled, >0 = fail when hitting 0 */
static bool            g_oom_triggered = false;
static int64_t         g_live_allocs = 0;

static bool
oom_should_fail(void)
{
    pthread_mutex_lock(&g_oom_mu);
    bool fail = false;
    if (g_fail_countdown >= 0) {
        if (g_fail_countdown == 0) {
            g_oom_triggered = true;
            fail = true;
        } else {
            g_fail_countdown--;
            if (g_fail_countdown == 0) {
                g_oom_triggered = true;
                fail = true;
            }
        }
    }
    pthread_mutex_unlock(&g_oom_mu);
    return fail;
}

static void*
oom_malloc(size_t sz)
{
    if (oom_should_fail()) {
        return NULL;
    }
    void* p = malloc(sz);
    if (p) {
        pthread_mutex_lock(&g_oom_mu);
        g_live_allocs++;
        pthread_mutex_unlock(&g_oom_mu);
    }
    return p;
}

static void*
oom_realloc(void* ptr, size_t sz)
{
    if (!ptr) {
        return oom_malloc(sz);
    }
    if (oom_should_fail()) {
        return NULL;
    }
    if (sz == 0) {
        free(ptr);
        pthread_mutex_lock(&g_oom_mu);
        g_live_allocs--;
        pthread_mutex_unlock(&g_oom_mu);
        return NULL;
    }
    return realloc(ptr, sz);
}

static void
oom_free(void* ptr)
{
    if (ptr) {
        pthread_mutex_lock(&g_oom_mu);
        g_live_allocs--;
        pthread_mutex_unlock(&g_oom_mu);
        free(ptr);
    }
}

static char*
oom_strdup(const char* s)
{
    if (!s) {
        return NULL;
    }
    if (oom_should_fail()) {
        return NULL;
    }
    size_t len = strlen(s) + 1;
    char*  dup = (char*)malloc(len);
    if (dup) {
        memcpy(dup, s, len);
        pthread_mutex_lock(&g_oom_mu);
        g_live_allocs++;
        pthread_mutex_unlock(&g_oom_mu);
    }
    return dup;
}

static void
oom_arm(int fail_at)
{
    pthread_mutex_lock(&g_oom_mu);
    g_fail_countdown = fail_at;
    g_oom_triggered = false;
    pthread_mutex_unlock(&g_oom_mu);
}

static void
oom_disarm(void)
{
    pthread_mutex_lock(&g_oom_mu);
    g_fail_countdown = -1;
    pthread_mutex_unlock(&g_oom_mu);
}

/* ── Test model ── */

typedef struct {
    int64_t id;
    char    name[64];
    int     age;
} oom_user_t;

static corm_field_t g_user_fields[] = {
    CORM_FIELD(oom_user_t, id, CORM_INT64, CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC, NULL),
    CORM_FIELD(oom_user_t, name, CORM_STRING, CORM_FLAG_NOT_NULL, NULL),
    CORM_FIELD(oom_user_t, age, CORM_INT, 0, NULL),
};

static corm_model_t g_user_model = {
    .table_name = "oom_users",
    .struct_size = sizeof(oom_user_t),
    .fields = g_user_fields,
    .field_count = 3,
    .primary_key = &g_user_fields[0],
};

/* ── OOM scenario runner ── */

typedef void (*oom_scenario_fn)(void* ctx);

static void
run_oom_sweep(const char* name, oom_scenario_fn fn, void* ctx, int max_points)
{
    int tested = 0;
    for (int fail_at = 1; fail_at <= max_points; fail_at++) {
        pthread_mutex_lock(&g_oom_mu);
        int64_t before = g_live_allocs;
        pthread_mutex_unlock(&g_oom_mu);
        oom_arm(fail_at);
        fn(ctx);
        oom_disarm();
        pthread_mutex_lock(&g_oom_mu);
        int64_t after = g_live_allocs;
        bool    triggered = g_oom_triggered;
        pthread_mutex_unlock(&g_oom_mu);
        if (after != before) {
            fprintf(stderr,
                    "  FAIL [%s] fail_at=%d leaked %lld alloc(s)!\n",
                    name,
                    fail_at,
                    (long long)(after - before));
            assert(after == before);
        }
        tested++;
        if (!triggered) {
            break;
        }
    }
    printf("  PASS: %-42s (%d OOM points verified)\n", name, tested);
}

/* ── Scenario 1: corm_open / corm_close ── */

static void
scenario_open_close(void* ctx)
{
    (void)ctx;
    corm_t* db = NULL;
    if (corm_open("sqlite3://:memory:", &db) == CORM_OK && db) {
        corm_close(db);
    }
}

/* ── Scenario 2: Query builder + Expression AST + Render/Clone ── */

static void
scenario_query_and_expr(void* ctx)
{
    corm_t* db = (corm_t*)ctx;

    corm_value_t in_vals[2] = {
        {.type = CORM_INT64, .v.i = 1},
        {.type = CORM_INT64, .v.i = 2},
    };
    corm_expr_t* e1 = corm_expr_eq(corm_expr_column("name"), corm_expr_text("alice"));
    corm_expr_t* e2 = corm_expr_in(corm_expr_column("id"), in_vals, 2);
    corm_expr_t* e3 = corm_expr_and(e1, e2);
    if (!e3) {
        /* binop() always consumes and frees its non-NULL children on failure */
        return;
    }

    corm_expr_t*  cloned = corm_expr_clone(e3);
    corm_strbuf_t sb;
    corm_strbuf_init(&sb);
    int idx = 0;
    (void)corm_expr_render(e3, &sb, CORM_BACKEND_POSTGRES, &idx);
    corm_strbuf_free(&sb);
    corm_expr_free(cloned);

    corm_query_t* q = corm_query_new(db, &g_user_model);
    if (q) {
        corm_query_where_expr(q, e3);
        corm_query_order(q, "id DESC");
        corm_query_limit(q, 10);
        corm_result_t* res = NULL;
        if (corm_find(q, &res) == CORM_OK && res) {
            corm_result_release(res);
        }
        corm_query_free(q);
    } else {
        corm_expr_free(e3);
    }
}

/* ── Scenario 3: Cache codec encode / decode / SHA-256 key ── */

typedef struct {
    corm_t*        db;
    corm_result_t* sample_res;
    uint8_t*       wire;
    size_t         wire_len;
} codec_ctx_t;

static void
scenario_cache_codec(void* raw_ctx)
{
    codec_ctx_t* c = (codec_ctx_t*)raw_ctx;

    uint8_t* out_buf = NULL;
    size_t   out_len = 0;
    if (corm_cache_result_encode(c->sample_res, &out_buf, &out_len) && out_buf) {
        corm_free(out_buf);
    }

    corm_result_t* decoded = NULL;
    if (corm_cache_result_decode(c->wire, c->wire_len, &decoded) == CORM_OK && decoded) {
        corm_result_release(decoded);
    }

    corm_query_t* q = corm_query_new(c->db, &g_user_model);
    if (q) {
        corm_query_where(q, "age > ?");
        corm_value_t v = {.type = CORM_INT, .v.i = 18};
        corm_query_bind(q, v);
        char hex[65] = {0};
        (void)corm_cache_hash_query_sha256(c->db, q, hex);
        corm_query_free(q);
    }
}

/* ── Scenario 4: In-memory LRU cache lifecycle ── */

static void
scenario_cache_mem(void* raw_ctx)
{
    codec_ctx_t*  c = (codec_ctx_t*)raw_ctx;
    corm_cache_t* cache = NULL;
    if (corm_cache_memory_open(&cache) != CORM_OK || !cache) {
        return;
    }
    (void)corm_cache_set(cache, "k1", c->wire, c->wire_len, 60000);
    void*  out_data = NULL;
    size_t out_len = 0;
    if (corm_cache_get(cache, "k1", &out_data, &out_len) == CORM_OK && out_data) {
        corm_free(out_data);
    }
    (void)corm_cache_del(cache, "k1");
    corm_cache_close(cache);
}

/* ── Scenario 5: CRUD + JSON serialization / deserialization ── */

static void
scenario_crud_and_json(void* ctx)
{
    corm_t*    db = (corm_t*)ctx;
    oom_user_t u = {.id = 0, .name = "oom_alice", .age = 30};

    char* json = NULL;
    if (corm_model_to_json(&g_user_model, &u, &json) == CORM_OK && json) {
        oom_user_t parsed = {0};
        (void)corm_model_from_json(&g_user_model, &parsed, json);
        corm_free(json);
    }

    corm_query_t* q = corm_query_new(db, &g_user_model);
    if (q) {
        int64_t ins_id = 0;
        if (corm_create(q, &u, &ins_id) == CORM_OK) {
            oom_user_t rows[4] = {0};
            int        count = 4;
            (void)corm_find_all(db, &g_user_model, NULL, rows, &count);
        }
        corm_query_free(q);
    }
}

/* ── Scenario 6: Connection pool create / acquire / release / destroy ── */

static void
scenario_pool(void* ctx)
{
    (void)ctx;
    corm_config_t cfg = {
        .struct_size = sizeof(corm_config_t),
        .max_open_conns = 2,
        .max_idle_conns = 1,
        .timeout_ms = 5000,
    };
    corm_pool_t* pool = NULL;
    if (corm_pool_create("sqlite3://:memory:", &cfg, &pool) != CORM_OK || !pool) {
        return;
    }
    corm_t* conn = NULL;
    if (corm_pool_acquire(pool, &conn) == CORM_OK && conn) {
        corm_pool_release(pool, conn);
    }
    corm_pool_destroy(pool);
}

/* ── Scenario 7: Migrator create / add / up / down / free ── */

static void
scenario_migrator(void* ctx)
{
    corm_t*          db = (corm_t*)ctx;
    corm_migrator_t* m = NULL;
    if (corm_migrator_create(db, &m) != CORM_OK || !m) {
        return;
    }
    corm_migration_t mig = {
        .name = "001_init_oom_mig",
        .up_sql = "CREATE TABLE IF NOT EXISTS oom_mig (id INTEGER PRIMARY KEY, v TEXT)",
        .down_sql = "DROP TABLE IF EXISTS oom_mig",
    };
    if (corm_migrator_add(m, &mig) == CORM_OK) {
        (void)corm_migrator_up(m, 0);
        (void)corm_migrator_down(m, 1);
    }
    corm_migrator_free(m);
}

/* ── Scenario 8: Async query + CTE clone/exec ── */

static void
scenario_async_cte_oom(void* ctx)
{
    corm_query_t*  q = (corm_query_t*)ctx;
    corm_future_t* f = NULL;
    if (corm_query_async(q, &f) == CORM_OK && f) {
        corm_future_free(f);
    }
}

int
main(void)
{
    printf("Running CORM OOM Fault Injection Tests:\n");

    /* Pre-warm one-time thread-local error slot before arming the failing allocator */
    corm_t* warm = NULL;
    assert(corm_open("sqlite3://:memory:", &warm) == CORM_OK && warm != NULL);
    corm_close(warm);

    corm_set_allocator(oom_malloc, oom_realloc, oom_free, oom_strdup);

    /* 1. Open / Close */
    run_oom_sweep("corm_open / corm_close", scenario_open_close, NULL, 256);

    /* Shared healthy SQLite DB for scenarios 2-5, 7 */
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK && db != NULL);
    corm_model_t* models[1] = {&g_user_model};
    assert(corm_auto_migrate(db, models, 1) == CORM_OK);

    /* 2. Query + Expression AST */
    run_oom_sweep("query builder + expr AST", scenario_query_and_expr, db, 256);

    /* Prepare sample result & wire bytes for scenarios 3 & 4 */
    corm_result_t* sample = corm_result_new(3, 1);
    assert(sample != NULL);
    sample->column_names[0] = corm_strdup("id");
    sample->column_names[1] = corm_strdup("name");
    sample->column_names[2] = corm_strdup("payload");
    sample->column_types[0] = CORM_INT64;
    sample->column_types[1] = CORM_STRING;
    sample->column_types[2] = CORM_BLOB;
    sample->rows[0][0].type = CORM_INT64;
    sample->rows[0][0].v.i = 7;
    sample->rows[0][1].type = CORM_STRING;
    sample->rows[0][1].v.s = corm_strdup("hello");
    sample->rows[0][2].type = CORM_BLOB;
    sample->rows[0][2].v.blob.data = corm_malloc(4);
    memcpy(sample->rows[0][2].v.blob.data, "\xde\xad\xbe\xef", 4);
    sample->rows[0][2].v.blob.len = 4;

    uint8_t* wire = NULL;
    size_t   wire_len = 0;
    assert(corm_cache_result_encode(sample, &wire, &wire_len));

    codec_ctx_t cctx = {.db = db, .sample_res = sample, .wire = wire, .wire_len = wire_len};

    /* 3. Cache codec */
    run_oom_sweep("cache_codec encode/decode/sha256", scenario_cache_codec, &cctx, 256);

    /* 4. In-memory LRU cache */
    run_oom_sweep("cache_mem put/get/del/close", scenario_cache_mem, &cctx, 256);

    /* 5. CRUD + JSON */
    run_oom_sweep("CRUD + model JSON", scenario_crud_and_json, db, 256);

    /* 6. Connection pool */
    run_oom_sweep("pool create/acquire/release/destroy", scenario_pool, NULL, 256);

    /* 7. Migrator */
    run_oom_sweep("migrator create/add/up/down", scenario_migrator, db, 256);

    /* 8. Async query + CTE */
    corm_query_t* cte1 = corm_query_new(db, &g_user_model);
    assert(cte1 != NULL);
    corm_query_where(cte1, "age >= ? AND name != ?");
    corm_query_bind(cte1, (corm_value_t){.type = CORM_INT, .v.i = 18});
    corm_query_bind(cte1, (corm_value_t){.type = CORM_STRING, .v.s = "nobody"});

    corm_query_t* cte2 = corm_query_new(db, &g_user_model);
    assert(cte2 != NULL);
    corm_query_table(cte2, "c1");
    corm_query_where(cte2, "age <= ?");
    corm_query_bind(cte2, (corm_value_t){.type = CORM_INT, .v.i = 99});

    corm_query_t* async_q = corm_query_new(db, &g_user_model);
    assert(async_q != NULL);
    corm_query_with(async_q, "c1", cte1);
    corm_query_with(async_q, "c2", cte2);
    corm_query_free(cte1);
    corm_query_free(cte2);
    corm_query_table(async_q, "c2");
    corm_query_select(async_q, "id, name");
    corm_query_order(async_q, "id ASC");
    corm_query_where_expr(async_q,
                          corm_expr_eq(corm_expr_column("name"), corm_expr_text("oom_alice")));

    run_oom_sweep("async query + CTE clone/exec", scenario_async_cte_oom, async_q, 256);
    corm_query_free(async_q);

    corm_free(wire);
    corm_result_release(sample);
    corm_close(db);

    assert(g_live_allocs == 0);
    corm_set_allocator(NULL, NULL, NULL, NULL);

    printf("All OOM fault injection tests passed (0 leaks, 0 crashes)!\n");
    return 0;
}
