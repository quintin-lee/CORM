#define _POSIX_C_SOURCE 200809L
#include "../src/internal/corm_internal.h"
#include "corm/corm.h"
#include <assert.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static void
sleep_ms(int64_t ms)
{
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

typedef struct {
    int64_t id;
    char    name[64];
    double  score;
    bool    active;
    uint8_t blob[16];
    size_t  blob_len;
} cache_user_t;

static corm_field_t cu_fields[] = {
    CORM_FIELD(cache_user_t, id, CORM_INT64, CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC, NULL),
    CORM_FIELD(cache_user_t, name, CORM_STRING, CORM_FLAG_NOT_NULL, NULL),
    CORM_FIELD(cache_user_t, score, CORM_DOUBLE, 0, NULL),
    CORM_FIELD(cache_user_t, active, CORM_BOOL, 0, NULL),
    {
                                                .name = "blob",
                                                .type = CORM_BLOB,
                                                .offset = offsetof(cache_user_t, blob),
                                                .size = sizeof(((cache_user_t*)0)->blob),
                                                .flags = 0,
                                                .default_value = NULL,
                                                .fk_ref = NULL,
                                                },
};

static corm_model_t cu_model = {
    .table_name = "cache_users",
    .struct_size = sizeof(cache_user_t),
    .fields = cu_fields,
    .field_count = 5,
    .primary_key = &cu_fields[0],
};

static void
test_memory_kv_and_ttl(void)
{
    corm_cache_t* cache = NULL;
    assert(corm_cache_memory_open(&cache) == CORM_OK);
    assert(corm_cache_ping(cache) == CORM_OK);

    const char* payload = "hello-corm-cache";
    assert(corm_cache_set(cache, "k1", payload, strlen(payload), 0) == CORM_OK);

    void*  out = NULL;
    size_t out_len = 0;
    assert(corm_cache_get(cache, "k1", &out, &out_len) == CORM_OK);
    assert(out_len == strlen(payload) && memcmp(out, payload, out_len) == 0);
    corm_free(out);

    assert(corm_cache_del(cache, "k1") == CORM_OK);
    assert(corm_cache_get(cache, "k1", &out, &out_len) == CORM_ERR_NOTFOUND);

    assert(corm_cache_set(cache, "k_ttl", "v", 1, 30) == CORM_OK);
    assert(corm_cache_get(cache, "k_ttl", &out, &out_len) == CORM_OK);
    corm_free(out);
    sleep_ms(60);
    assert(corm_cache_get(cache, "k_ttl", &out, &out_len) == CORM_ERR_NOTFOUND);

#ifndef CORM_HAVE_REDIS
    corm_cache_t* rc = NULL;
    assert(corm_cache_redis_open("redis://127.0.0.1:6379", &rc) == CORM_ERR_NOBACKEND);
    assert(rc == NULL);
#endif

    corm_cache_close(cache);
    printf("  TEST: memory KV, TTL, and Redis stub ... PASS\n");
}

static corm_err_t
failing_get(void* impl, const char* key, void** out_data, size_t* out_len)
{
    (void)impl;
    (void)key;
    (void)out_data;
    (void)out_len;
    return CORM_ERR_CONN;
}

static corm_err_t
failing_set(void* impl, const char* key, const void* data, size_t len, int64_t ttl_ms)
{
    (void)impl;
    (void)key;
    (void)data;
    (void)len;
    (void)ttl_ms;
    return CORM_ERR_CONN;
}

static corm_err_t
failing_del(void* impl, const char* key)
{
    (void)impl;
    (void)key;
    return CORM_ERR_CONN;
}

static corm_err_t
failing_incr(void* impl, const char* key, int64_t* out_val)
{
    (void)impl;
    (void)key;
    (void)out_val;
    return CORM_ERR_CONN;
}

static corm_err_t
failing_ping(void* impl)
{
    (void)impl;
    return CORM_ERR_CONN;
}

static const corm_cache_ops_t g_failing_ops = {
    .struct_size = sizeof(corm_cache_ops_t),
    .abi_version = CORM_ABI_VERSION,
    .get = failing_get,
    .set = failing_set,
    .del = failing_del,
    .incr = failing_incr,
    .ping = failing_ping,
};

static void
test_query_caching_and_invalidation(void)
{
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    corm_model_t* models[1] = {&cu_model};
    assert(corm_auto_migrate(db, models, 1) == CORM_OK);

    corm_cache_t* cache = NULL;
    assert(corm_cache_memory_open(&cache) == CORM_OK);
    corm_cache_config_t cfg = {.struct_size = sizeof(corm_cache_config_t),
                               .default_ttl_ms = 5000,
                               .lock_ttl_ms = 5000,
                               .key_prefix = "utest",
                               .fail_open = true};
    assert(corm_attach_cache(db, cache, &cfg) == CORM_OK);

    cache_user_t u1 = {.name = "Alice", .score = 9.25, .active = true};
    assert(corm_create_one(db, &cu_model, &u1, NULL) == CORM_OK);

    /* 1st query populates cache */
    corm_query_t*  q = corm_query_new(db, &cu_model);
    corm_result_t* res = NULL;
    assert(corm_find(q, &res) == CORM_OK);
    assert(res->row_count == 1 && strcmp(corm_result_string(res, 0, 1), "Alice") == 0);
    assert(corm_result_double(res, 0, 2) == 9.25);
    corm_result_release(res);

    /* Bypass ORM with raw SQL so table version is NOT bumped */
    assert(corm_exec(db, "UPDATE cache_users SET name = 'DirectSQL'") == CORM_OK);

    /* 2nd query MUST return cached "Alice" (proves DB was bypassed) */
    res = NULL;
    assert(corm_find(q, &res) == CORM_OK);
    assert(res->row_count == 1 && strcmp(corm_result_string(res, 0, 1), "Alice") == 0);
    corm_result_release(res);
    corm_query_free(q);

    /* no_cache bypasses cache and sees DirectSQL */
    q = corm_query_new(db, &cu_model);
    corm_query_no_cache(q);
    res = NULL;
    assert(corm_find(q, &res) == CORM_OK);
    assert(res->row_count == 1 && strcmp(corm_result_string(res, 0, 1), "DirectSQL") == 0);
    corm_result_release(res);
    corm_query_free(q);

    /* ORM update bumps table version -> cache sees updated row */
    q = corm_query_new(db, &cu_model);
    corm_query_set(q, "name", (corm_value_t){.type = CORM_TEXT, .v.s = "OrmUpdated"});
    assert(corm_update(q, NULL) == CORM_OK);
    corm_query_free(q);

    q = corm_query_new(db, &cu_model);
    res = NULL;
    assert(corm_find(q, &res) == CORM_OK);
    assert(res->row_count == 1 && strcmp(corm_result_string(res, 0, 1), "OrmUpdated") == 0);
    corm_result_release(res);

    /* Rollback inside tx must NOT invalidate or pollute cache */
    assert(corm_begin(db) == CORM_OK);
    corm_query_t* uq = corm_query_new(db, &cu_model);
    corm_query_set(uq, "name", (corm_value_t){.type = CORM_TEXT, .v.s = "RolledBack"});
    assert(corm_update(uq, NULL) == CORM_OK);
    corm_query_free(uq);
    /* In-tx read must bypass cache and see uncommitted "RolledBack" */
    res = NULL;
    assert(corm_find(q, &res) == CORM_OK);
    assert(res->row_count == 1 && strcmp(corm_result_string(res, 0, 1), "RolledBack") == 0);
    corm_result_release(res);
    assert(corm_rollback(db) == CORM_OK);

    /* After rollback, cache still serves "OrmUpdated" without pollution */
    res = NULL;
    assert(corm_find(q, &res) == CORM_OK);
    assert(res->row_count == 1 && strcmp(corm_result_string(res, 0, 1), "OrmUpdated") == 0);
    corm_result_release(res);

    /* Commit tx bumps version and reveals new row */
    corm_tx_t* tx = NULL;
    assert(corm_tx_begin(db, &tx) == CORM_OK);
    uq = corm_query_new(db, &cu_model);
    corm_query_set(uq, "name", (corm_value_t){.type = CORM_TEXT, .v.s = "Committed"});
    assert(corm_update(uq, NULL) == CORM_OK);
    corm_query_free(uq);
    assert(corm_tx_commit(tx) == CORM_OK);
    corm_tx_free(tx);

    res = NULL;
    assert(corm_find(q, &res) == CORM_OK);
    assert(res->row_count == 1 && strcmp(corm_result_string(res, 0, 1), "Committed") == 0);
    corm_result_release(res);

    /* Batch create invalidates cache */
    cache_user_t batch[2] = {
        {.name = "B1", .score = 1.0},
        {.name = "B2", .score = 2.0}
    };
    assert(corm_create_batch(db, &cu_model, batch, 2, 10, NULL) == CORM_OK);
    res = NULL;
    assert(corm_find(q, &res) == CORM_OK);
    assert(res->row_count == 3);
    corm_result_release(res);
    corm_query_free(q);

    /* fail_open=true falls back on cache failure; fail_open=false surfaces error */
    corm_cache_t* bad_cache = NULL;
    assert(corm_cache_custom_open("failing", &g_failing_ops, &cfg, &bad_cache) == CORM_OK);
    assert(corm_attach_cache(db, bad_cache, &cfg) == CORM_OK);
    q = corm_query_new(db, &cu_model);
    res = NULL;
    assert(corm_find(q, &res) == CORM_OK);
    assert(corm_result_row_count(res) == 3);
    corm_result_release(res);

    cfg.fail_open = false;
    assert(corm_attach_cache(db, bad_cache, &cfg) == CORM_OK);
    res = NULL;
    assert(corm_find(q, &res) == CORM_ERR_CONN);
    corm_query_free(q);

    corm_detach_cache(db);
    corm_cache_close(bad_cache);
    corm_cache_close(cache);
    corm_close(db);
    printf("  TEST: query read-through cache, O(1) invalidation, tx, fail_open ... PASS\n");
}

typedef struct {
    corm_cache_t* cache;
    int*          shared_counter;
} lock_worker_arg_t;

static void*
lock_worker(void* arg)
{
    lock_worker_arg_t* w = (lock_worker_arg_t*)arg;
    for (int i = 0; i < 20; i++) {
        corm_lock_token_t tok = {0};
        while (corm_lock_acquire(w->cache, "lock:shared", 1000, &tok) == CORM_ERR_LOCK) {
            sleep_ms(1);
        }
        int cur = *w->shared_counter;
        *w->shared_counter = cur + 1;
        assert(corm_lock_release(w->cache, &tok) == CORM_OK);
    }
    return NULL;
}

static void
test_distributed_locks(void)
{
    corm_cache_t* cache = NULL;
    assert(corm_cache_memory_open(&cache) == CORM_OK);

    corm_lock_token_t t1 = {0}, t2 = {0};
    assert(corm_lock_acquire(cache, "lock:job:1", 80, &t1) == CORM_OK);
    assert(strlen(t1.token) == 32);

    /* Mutual exclusion */
    assert(corm_lock_acquire(cache, "lock:job:1", 80, &t2) == CORM_ERR_LOCK);

    /* Wrong token cannot release or renew */
    corm_lock_token_t bad = t1;
    bad.token[0] = (bad.token[0] == 'a') ? 'b' : 'a';
    assert(corm_lock_release(cache, &bad) == CORM_ERR_LOCK);
    assert(corm_lock_renew(cache, &bad, 200) == CORM_ERR_LOCK);

    /* Valid renew extends lease, then valid release frees lock */
    assert(corm_lock_renew(cache, &t1, 200) == CORM_OK);
    assert(corm_lock_release(cache, &t1) == CORM_OK);
    assert(corm_lock_acquire(cache, "lock:job:1", 40, &t2) == CORM_OK);

    /* Lease expiry allows re-acquire */
    sleep_ms(70);
    assert(corm_lock_acquire(cache, "lock:job:1", 100, &t1) == CORM_OK);
    assert(corm_lock_release(cache, &t1) == CORM_OK);

    /* Concurrent lock mutual exclusion under TSan */
    int               counter = 0;
    pthread_t         threads[4];
    lock_worker_arg_t warg = {.cache = cache, .shared_counter = &counter};
    for (int i = 0; i < 4; i++) {
        assert(pthread_create(&threads[i], NULL, lock_worker, &warg) == 0);
    }
    for (int i = 0; i < 4; i++) {
        pthread_join(threads[i], NULL);
    }
    assert(counter == 80);

    /* SEC-17: 100 rapid lock acquires produce unique 32-char lowercase hex CSPRNG tokens */
    char prev_tokens[100][64];
    for (int i = 0; i < 100; i++) {
        corm_lock_token_t lt = {0};
        assert(corm_lock_acquire(cache, "lock:entropy:test", 1000, &lt) == CORM_OK);
        assert(strlen(lt.token) == 32);
        for (int c = 0; c < 32; c++) {
            char ch = lt.token[c];
            assert((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'));
        }
        for (int j = 0; j < i; j++) {
            assert(strcmp(prev_tokens[j], lt.token) != 0);
        }
        snprintf(prev_tokens[i], sizeof(prev_tokens[i]), "%s", lt.token);
        assert(corm_lock_release(cache, &lt) == CORM_OK);
    }

    corm_cache_close(cache);
    printf("  TEST: explicit distributed locks & concurrency ... PASS\n");
}

static void
test_memory_lru_eviction(void)
{
    corm_cache_t* cache = NULL;
    assert(corm_cache_memory_open(&cache) == CORM_OK);

    /* Insert hot key first, touch it later so it stays at LRU head */
    assert(corm_cache_set(cache, "hot", "HOT", 3, 0) == CORM_OK);
    for (int i = 0; i < 4200; i++) {
        char k[32];
        snprintf(k, sizeof(k), "k:%d", i);
        assert(corm_cache_set(cache, k, "v", 1, 0) == CORM_OK);
        if (i == 2000) {
            void*  hot_v = NULL;
            size_t hot_l = 0;
            assert(corm_cache_get(cache, "hot", &hot_v, &hot_l) == CORM_OK);
            corm_free(hot_v);
        }
    }

    /* Oldest cold keys must have been evicted, hot key and newest keys retained */
    void*  v = NULL;
    size_t vl = 0;
    assert(corm_cache_get(cache, "k:0", &v, &vl) == CORM_ERR_NOTFOUND);
    assert(corm_cache_get(cache, "hot", &v, &vl) == CORM_OK);
    assert(vl == 3 && memcmp(v, "HOT", 3) == 0);
    corm_free(v);
    assert(corm_cache_get(cache, "k:4199", &v, &vl) == CORM_OK);
    corm_free(v);

    corm_cache_close(cache);
    printf("  TEST: memory cache bounded LRU eviction ... PASS\n");
}

typedef struct {
    corm_t*       db;
    corm_model_t* model;
    corm_cache_t* cache;
    int           tid;
} sec43_ctx_t;

static void*
sec43_worker(void* arg)
{
    sec43_ctx_t* ctx = (sec43_ctx_t*)arg;
    for (int i = 0; i < 30; i++) {
        corm_query_t*  q = corm_query_new(ctx->db, ctx->model);
        corm_result_t* r = NULL;
        (void)corm_find(q, &r);
        corm_result_release(r);
        corm_query_free(q);

        if ((ctx->tid + i) % 3 == 0) {
            corm_query_t* uq = corm_query_new(ctx->db, ctx->model);
            corm_query_set(uq, "name", (corm_value_t){.type = CORM_TEXT, .v.s = "b"});
            corm_query_where(uq, "id = ?");
            corm_query_bind(uq, (corm_value_t){.type = CORM_INT, .v.i = 1});
            int aff = 0;
            (void)corm_update(uq, &aff);
            corm_query_free(uq);
        } else if ((ctx->tid + i) % 5 == 0) {
            corm_detach_cache(ctx->db);
            corm_cache_config_t cfg = CORM_CACHE_DEFAULT_CONFIG;
            cfg.key_prefix = "sec43";
            corm_attach_cache(ctx->db, ctx->cache, &cfg);
        }
    }
    return NULL;
}

static void
test_cache_sec43_concurrency(void)
{
    printf("  TEST: [SEC-43] concurrent cache attach/detach, tx dirty_tables, and find ... ");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    assert(corm_exec(db, "CREATE TABLE sec43_tbl (id INTEGER PRIMARY KEY, name TEXT)") == CORM_OK);
    assert(corm_exec(db, "INSERT INTO sec43_tbl (id, name) VALUES (1, 'a')") == CORM_OK);

    typedef struct {
        int   id;
        char* name;
    } rec43_t;
    static corm_field_t f43[] = {
        {.name = "id",
         .type = CORM_INT,
         .offset = 0,
         .size = sizeof(int),
         .flags = CORM_FLAG_PRIMARY},
        {.name = "name", .type = CORM_TEXT, .offset = sizeof(int), .size = sizeof(char*)},
    };
    static corm_model_t m43 = {
        .table_name = "sec43_tbl",
        .struct_size = sizeof(rec43_t),
        .fields = f43,
        .field_count = 2,
        .primary_key = &f43[0],
    };

    corm_cache_t* cache = NULL;
    assert(corm_cache_memory_open(&cache) == CORM_OK);
    corm_cache_config_t cfg = CORM_CACHE_DEFAULT_CONFIG;
    cfg.key_prefix = "sec43";
    assert(corm_attach_cache(db, cache, &cfg) == CORM_OK);

    /* Concurrent writes & reads during an active transaction + attach/detach */
    assert(corm_begin(db) == CORM_OK);
    pthread_t   threads[4];
    sec43_ctx_t ctxs[4];
    for (int t = 0; t < 4; t++) {
        ctxs[t] = (sec43_ctx_t){.db = db, .model = &m43, .cache = cache, .tid = t};
        assert(pthread_create(&threads[t], NULL, sec43_worker, &ctxs[t]) == 0);
    }
    for (int t = 0; t < 4; t++) {
        pthread_join(threads[t], NULL);
    }
    assert(corm_commit(db) == CORM_OK);

    corm_detach_cache(db);
    corm_cache_close(cache);
    corm_close(db);
    printf("PASS\n");
}

static void
test_sec52_mem_incr_bounds(void)
{
    printf("  TEST: [SEC-52] mem_incr INT64_MAX & byte-cap eviction ... ");
    corm_cache_t* cache = NULL;
    assert(corm_cache_memory_open(&cache) == CORM_OK);

    /* INT64_MAX overflow must return CORM_ERR_BOUNDS without UB */
    assert(corm_cache_set(cache, "max_ctr", "9223372036854775807", 19, 0) == CORM_OK);
    int64_t val = 0;
    assert(corm_cache_incr(cache, "max_ctr", &val) == CORM_ERR_BOUNDS);

    /* Small byte cap: updating "b" from "9" (1B) to "10" (2B) must evict "a" (5B) */
    corm_cache_memory_set_limits(cache, 16, 6);
    assert(corm_cache_set(cache, "a", "12345", 5, 0) == CORM_OK);
    assert(corm_cache_set(cache, "b", "9", 1, 0) == CORM_OK);
    assert(corm_cache_incr(cache, "b", &val) == CORM_OK);
    assert(val == 10);

    void*  v = NULL;
    size_t l = 0;
    assert(corm_cache_get(cache, "a", &v, &l) == CORM_ERR_NOTFOUND);
    assert(corm_cache_get(cache, "b", &v, &l) == CORM_OK);
    assert(l == 2 && memcmp(v, "10", 2) == 0);
    corm_free(v);

    /* New key increment exceeding max_bytes fails closed without underflow */
    corm_cache_memory_set_limits(cache, 16, 2);
    assert(corm_cache_set(cache, "c", "99", 2, 0) == CORM_OK);
    assert(corm_cache_incr(cache, "c", &val) == CORM_ERR_BOUNDS);

    /* Value size > max_bytes on fresh key fails closed */
    corm_cache_memory_set_limits(cache, 16, 0);
    assert(corm_cache_incr(cache, "d", &val) == CORM_ERR_BOUNDS);

    corm_cache_close(cache);
    printf("PASS\n");
}

static void
test_sec54_ttl_saturating_add(void)
{
    printf("  TEST: [SEC-54] cache & lock TTL saturating int64 add ... ");
    corm_cache_t* cache = NULL;
    assert(corm_cache_memory_open(&cache) == CORM_OK);

    /* Huge TTL must saturate instead of wrapping negative (instant expiry / UB) */
    assert(corm_cache_set(cache, "ttl_max", "alive", 5, INT64_MAX) == CORM_OK);
    void*  v = NULL;
    size_t l = 0;
    assert(corm_cache_get(cache, "ttl_max", &v, &l) == CORM_OK);
    assert(l == 5 && memcmp(v, "alive", 5) == 0);
    corm_free(v);

    corm_lock_token_t tok = {0};
    assert(corm_lock_acquire(cache, "lock:max", INT64_MAX, &tok) == CORM_OK);
    assert(corm_lock_renew(cache, &tok, INT64_MAX) == CORM_OK);
    /* Still locked (did not expire immediately) */
    corm_lock_token_t tok2 = {0};
    assert(corm_lock_acquire(cache, "lock:max", 1000, &tok2) == CORM_ERR_LOCK);
    assert(corm_lock_release(cache, &tok) == CORM_OK);

    corm_cache_close(cache);
    printf("PASS\n");
}

static void
test_sec72_prefix_and_lock_token_hardening(void)
{
    printf("  TEST: [SEC-72] key_prefix validation & lock token mismatch ... ");
    corm_t* db = NULL;
    assert(corm_open(":memory:", &db) == CORM_OK);

    corm_cache_t* cache = NULL;
    assert(corm_cache_memory_open(&cache) == CORM_OK);

    /* Reject oversized prefix (64+ bytes) */
    char long_pfx[80];
    memset(long_pfx, 'a', sizeof(long_pfx) - 1);
    long_pfx[sizeof(long_pfx) - 1] = '\0';
    corm_cache_config_t bad_len_cfg = CORM_CACHE_DEFAULT_CONFIG;
    bad_len_cfg.key_prefix = long_pfx;
    assert(corm_attach_cache(db, cache, &bad_len_cfg) == CORM_ERR_BOUNDS);

    /* Reject delimiter/control chars in prefix */
    corm_cache_config_t bad_char_cfg = CORM_CACHE_DEFAULT_CONFIG;
    bad_char_cfg.key_prefix = "app:ver:users";
    assert(corm_attach_cache(db, cache, &bad_char_cfg) == CORM_ERR_TYPE);
    bad_char_cfg.key_prefix = "app prefix\n";
    assert(corm_attach_cache(db, cache, &bad_char_cfg) == CORM_ERR_TYPE);

    /* Valid prefix works */
    corm_cache_config_t ok_cfg = CORM_CACHE_DEFAULT_CONFIG;
    ok_cfg.key_prefix = "svc_v1.prod-2";
    assert(corm_attach_cache(db, cache, &ok_cfg) == CORM_OK);

    /* Lock release/renew with wrong token (same length & different length) must fail */
    corm_lock_token_t tok = {0};
    assert(corm_lock_acquire(cache, "sec72_lock", 5000, &tok) == CORM_OK);
    corm_lock_token_t wrong = tok;
    wrong.token[0] = (wrong.token[0] == 'a') ? 'b' : 'a';
    assert(corm_lock_renew(cache, &wrong, 5000) == CORM_ERR_LOCK);
    assert(corm_lock_release(cache, &wrong) == CORM_ERR_LOCK);
    wrong.token[4] = '\0';
    assert(corm_lock_release(cache, &wrong) == CORM_ERR_LOCK);
    assert(corm_lock_renew(cache, &tok, 5000) == CORM_OK);
    assert(corm_lock_release(cache, &tok) == CORM_OK);

    corm_detach_cache(db);
    corm_cache_close(cache);
    corm_close(db);
    printf("PASS\n");
}

static void
test_prod14_cache_toctou_and_tx_guard(void)
{
    printf("  TEST: [PROD-14] query cache version snapshot TOCTOU & tx_seq guard ... ");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    assert(corm_exec(db, "CREATE TABLE p14_t (id INTEGER PRIMARY KEY, name TEXT)") == CORM_OK);
    assert(corm_exec(db, "INSERT INTO p14_t (id, name) VALUES (1, 'v1')") == CORM_OK);

    typedef struct {
        int  id;
        char name[32];
    } p14_row_t;
    corm_field_t f[] = {
        CORM_FIELD(p14_row_t, id, CORM_INT, CORM_FLAG_PRIMARY, NULL),
        CORM_FIELD(p14_row_t, name, CORM_STRING, 0, NULL),
    };
    corm_model_t m = {
        .table_name = "p14_t",
        .struct_size = sizeof(p14_row_t),
        .fields = f,
        .field_count = 2,
        .primary_key = &f[0],
    };
    assert(corm_register_model(db, &m) == CORM_OK);

    corm_cache_t* cache = NULL;
    assert(corm_cache_memory_open(&cache) == CORM_OK);
    corm_cache_config_t cfg = CORM_CACHE_DEFAULT_CONFIG;
    cfg.key_prefix = "p14";
    assert(corm_attach_cache(db, cache, &cfg) == CORM_OK);

    corm_query_t* q = corm_query_new(db, &m);
    q->op = CORM_OP_SELECT;
    corm_query_where(q, "id = 1");

    /* 1. Simulate read before write invalidation -> put with stale ver_snapshot must not poison new version */
    corm_result_t* r = NULL;
    char           ver_snap[32] = "";
    assert(corm_cache_query_get(db, q, &r, ver_snap, sizeof(ver_snap)) == CORM_ERR_NOTFOUND);
    assert(strcmp(ver_snap, "0") == 0);

    corm_result_t* stale = NULL;
    assert(corm_raw(db, "SELECT id, name FROM p14_t WHERE id = 1", &stale) == CORM_OK);

    /* Concurrent writer updates DB and invalidates cache table version to "1" */
    assert(corm_exec(db, "UPDATE p14_t SET name = 'v2' WHERE id = 1") == CORM_OK);
    corm_cache_on_table_write(db, "p14_t");

    /* Stale reader finishes late and attempts put with ver_snap="0" */
    corm_cache_query_put(db, q, stale, ver_snap);
    corm_result_release(stale);

    /* Subsequent corm_find must NOT read stale 'v1' */
    assert(corm_find(q, &r) == CORM_OK);
    assert(r->row_count == 1);
    assert(strcmp(corm_result_string(r, 0, 1), "v2") == 0);
    corm_result_release(r);

    /* 2. Reading with active tx must never populate cache */
    assert(corm_cache_invalidate_table(db, "p14_t") == CORM_OK);
    uint64_t seq_before = db->tx_seq;
    assert(corm_begin(db) == CORM_OK);
    assert(db->tx_seq > seq_before);
    assert(corm_exec(db, "UPDATE p14_t SET name = 'uncommitted' WHERE id = 1") == CORM_OK);
    assert(corm_find(q, &r) == CORM_OK);
    assert(strcmp(corm_result_string(r, 0, 1), "uncommitted") == 0);
    corm_result_release(r);
    /* Even explicit corm_cache_query_put while tx_depth > 0 is ignored */
    corm_result_t* fake_res = NULL;
    assert(corm_raw(db, "SELECT id, name FROM p14_t WHERE id = 1", &fake_res) == CORM_OK);
    corm_cache_query_put(db, q, fake_res, "2");
    corm_result_release(fake_res);
    assert(corm_rollback(db) == CORM_OK);

    /* After rollback, corm_find sees committed 'v2' (not cached 'uncommitted') */
    assert(corm_find(q, &r) == CORM_OK);
    assert(strcmp(corm_result_string(r, 0, 1), "v2") == 0);
    corm_result_release(r);

    corm_query_free(q);
    corm_detach_cache(db);
    corm_cache_close(cache);
    corm_close(db);
    printf("PASS\n");
}

static corm_err_t
fail_get(void* impl, const char* key, void** out, size_t* out_len)
{
    (void)impl;
    (void)key;
    (void)out;
    (void)out_len;
    return CORM_ERR_BACKEND;
}

static corm_err_t
fail_set(void* impl, const char* key, const void* val, size_t len, int64_t ttl)
{
    (void)impl;
    (void)key;
    (void)val;
    (void)len;
    (void)ttl;
    return CORM_ERR_BACKEND;
}

static corm_err_t
fail_del(void* impl, const char* key)
{
    (void)impl;
    (void)key;
    return CORM_ERR_BACKEND;
}

static corm_err_t
fail_incr(void* impl, const char* key, int64_t* out_val)
{
    (void)impl;
    (void)key;
    (void)out_val;
    return CORM_ERR_BACKEND;
}

static void
fail_close(void* impl)
{
    (void)impl;
}

static const corm_cache_ops_t g_fail_cache_ops = {
    .struct_size = sizeof(corm_cache_ops_t),
    .abi_version = CORM_ABI_VERSION,
    .get = fail_get,
    .set = fail_set,
    .del = fail_del,
    .incr = fail_incr,
    .close = fail_close,
};

static void
test_prod15_isolation_lru_ver_and_fail_closed(void)
{
    printf("  TEST: [PROD-15] JOIN/subquery skip, DSN hash, ver LRU isolation, !fail_open & "
           "migrations ... ");

    /* 1. JOIN / subquery skipping */
    corm_t* db1 = NULL;
    assert(corm_open("sqlite3:///tmp/p15_db1.sqlite", &db1) == CORM_OK);
    assert(corm_exec(db1, "DROP TABLE IF EXISTS p15_u; DROP TABLE IF EXISTS p15_o") == CORM_OK);
    assert(corm_exec(db1, "CREATE TABLE p15_u (id INTEGER PRIMARY KEY, name TEXT)") == CORM_OK);
    assert(corm_exec(db1, "CREATE TABLE p15_o (id INTEGER PRIMARY KEY, uid INT, note TEXT)") ==
           CORM_OK);
    assert(corm_exec(db1, "INSERT INTO p15_u VALUES (1, 'Alice')") == CORM_OK);
    assert(corm_exec(db1, "INSERT INTO p15_o VALUES (1, 1, 'old')") == CORM_OK);

    typedef struct {
        int  id;
        char name[32];
    } p15_u_t;
    corm_field_t uf[] = {
        CORM_FIELD(p15_u_t, id, CORM_INT, CORM_FLAG_PRIMARY, NULL),
        CORM_FIELD(p15_u_t, name, CORM_STRING, 0, NULL),
    };
    corm_model_t um = {
        .table_name = "p15_u",
        .struct_size = sizeof(p15_u_t),
        .fields = uf,
        .field_count = 2,
        .primary_key = &uf[0],
    };
    assert(corm_register_model(db1, &um) == CORM_OK);

    corm_cache_t* cache = NULL;
    assert(corm_cache_memory_open(&cache) == CORM_OK);
    corm_cache_memory_set_limits(cache, 4, 1024 * 1024);
    corm_cache_config_t cfg = CORM_CACHE_DEFAULT_CONFIG;
    cfg.key_prefix = "p15";
    assert(corm_attach_cache(db1, cache, &cfg) == CORM_OK);

    /* Subquery WHERE must NOT cache */
    corm_query_t* q_sub = corm_query_new(db1, &um);
    corm_query_where(q_sub, "id IN (SELECT uid FROM p15_o WHERE note = 'old')");
    corm_result_t* r = NULL;
    assert(corm_find(q_sub, &r) == CORM_OK);
    assert(r->row_count == 1);
    corm_result_release(r);
    assert(corm_exec(db1, "UPDATE p15_o SET note = 'new' WHERE id = 1") == CORM_OK);
    assert(corm_find(q_sub, &r) == CORM_OK);
    assert(r->row_count == 0);
    corm_result_release(r);
    corm_query_free(q_sub);

    /* JOIN must NOT cache */
    assert(corm_exec(db1, "UPDATE p15_o SET note = 'old' WHERE id = 1") == CORM_OK);
    corm_query_t* q_join = corm_query_new(db1, &um);
    corm_query_join(q_join, "INNER JOIN p15_o ON p15_o.uid = p15_u.id AND p15_o.note = 'old'");
    assert(corm_find(q_join, &r) == CORM_OK);
    assert(r->row_count == 1);
    corm_result_release(r);
    assert(corm_exec(db1, "UPDATE p15_o SET note = 'new' WHERE id = 1") == CORM_OK);
    assert(corm_find(q_join, &r) == CORM_OK);
    assert(r->row_count == 0);
    corm_result_release(r);
    corm_query_free(q_join);

    /* 2. Two different DSNs sharing one cache must not collide */
    corm_t* db2 = NULL;
    assert(corm_open("sqlite3:///tmp/p15_db2.sqlite", &db2) == CORM_OK);
    assert(corm_exec(db2, "DROP TABLE IF EXISTS p15_u") == CORM_OK);
    assert(corm_exec(db2, "CREATE TABLE p15_u (id INTEGER PRIMARY KEY, name TEXT)") == CORM_OK);
    assert(corm_exec(db2, "INSERT INTO p15_u VALUES (1, 'Bob')") == CORM_OK);
    assert(corm_register_model(db2, &um) == CORM_OK);
    assert(corm_attach_cache(db2, cache, &cfg) == CORM_OK);

    corm_query_t* q1 = corm_query_new(db1, &um);
    corm_query_t* q2 = corm_query_new(db2, &um);
    assert(corm_find(q1, &r) == CORM_OK);
    assert(strcmp(corm_result_string(r, 0, 1), "Alice") == 0);
    corm_result_release(r);
    assert(corm_find(q2, &r) == CORM_OK);
    assert(strcmp(corm_result_string(r, 0, 1), "Bob") == 0);
    corm_result_release(r);

    /* 3. Memory cache LRU eviction must NOT evict table version counter */
    assert(corm_cache_invalidate_table(db1, "p15_u") == CORM_OK);
    char p15_ver_key[128];
    {
        char tbl_hex[65];
        corm_cache_hash_table_sha256("p15_u", tbl_hex);
        assert(snprintf(p15_ver_key, sizeof(p15_ver_key), "p15:ver:%s", tbl_hex) > 0);
    }
    void*  vdata = NULL;
    size_t vlen = 0;
    assert(corm_cache_get(cache, p15_ver_key, &vdata, &vlen) == CORM_OK);
    corm_free(vdata);
    for (int i = 0; i < 16; i++) {
        char k[32];
        snprintf(k, sizeof(k), "lru_flood_%d", i);
        assert(corm_cache_set(cache, k, "payload", 7, 0) == CORM_OK);
    }
    assert(corm_cache_get(cache, p15_ver_key, &vdata, &vlen) == CORM_OK);
    assert(vlen == 1 && ((char*)vdata)[0] == '1');
    corm_free(vdata);

    /* 4. !fail_open invalidation errors propagate on write and tx commit */
    corm_cache_t* fail_cache = NULL;
    assert(corm_cache_custom_open("failing", &g_fail_cache_ops, (void*)0x1, &fail_cache) ==
           CORM_OK);

    corm_t* dbf = NULL;
    assert(corm_open("sqlite3://:memory:", &dbf) == CORM_OK);
    assert(corm_exec(dbf, "CREATE TABLE p15_u (id INTEGER PRIMARY KEY, name TEXT)") == CORM_OK);
    assert(corm_register_model(dbf, &um) == CORM_OK);
    corm_cache_config_t strict_cfg = CORM_CACHE_DEFAULT_CONFIG;
    strict_cfg.fail_open = false;
    strict_cfg.key_prefix = "p15f";
    assert(corm_attach_cache(dbf, fail_cache, &strict_cfg) == CORM_OK);

    p15_u_t rec = {.id = 1, .name = "FailTest"};
    assert(corm_create_one(dbf, &um, &rec, NULL) == CORM_ERR_BACKEND);

    assert(corm_begin(dbf) == CORM_OK);
    p15_u_t rec2 = {.id = 2, .name = "TxCommitFail"};
    assert(corm_create_one(dbf, &um, &rec2, NULL) == CORM_OK); /* deferred inside tx */
    assert(corm_commit(dbf) == CORM_ERR_BACKEND); /* commit invalidation fails closed */

    corm_detach_cache(dbf);
    corm_cache_close(fail_cache);
    corm_close(dbf);

    corm_query_free(q1);
    corm_query_free(q2);
    corm_detach_cache(db1);
    corm_detach_cache(db2);
    corm_cache_close(cache);
    corm_close(db1);
    corm_close(db2);
    remove("/tmp/p15_db1.sqlite");
    remove("/tmp/p15_db1.sqlite-wal");
    remove("/tmp/p15_db1.sqlite-shm");
    remove("/tmp/p15_db2.sqlite");
    remove("/tmp/p15_db2.sqlite-wal");
    remove("/tmp/p15_db2.sqlite-shm");
    printf("PASS\n");
}

static void
test_prod16_redis_dsn_timeouts_and_percent_decode(void)
{
    printf("  TEST: [PROD-16] URI percent-decoding, Redis timeouts, ACL nopass & TLS options ... ");

    char out[32];
    assert(corm_uri_percent_decode("p%40ss%3A1%25", 14, out, sizeof(out)) == CORM_OK);
    assert(strcmp(out, "p@ss:1%") == 0);
    assert(corm_uri_percent_decode("bad%00val", 9, out, sizeof(out)) == CORM_ERR_TYPE);
    assert(corm_uri_percent_decode("bad%ZZ", 6, out, sizeof(out)) == CORM_ERR_TYPE);
    assert(corm_uri_percent_decode("trunc%", 6, out, sizeof(out)) == CORM_ERR_TYPE);
    assert(corm_uri_percent_decode("toolong", 7, out, 4) == CORM_ERR_BOUNDS);

    corm_redis_dsn_t rd;
    assert(corm_redis_parse_dsn("rediss://alice%40corp:s%3Aecret%251@redis.local:6380/2"
                                "?connect_timeout_ms=1500&io_timeout_ms=4500&ssl_ca=%2Fetc%2Fca.pem"
                                "&ssl_sni=redis.internal",
                                &rd) == CORM_OK);
    assert(rd.use_tls == true);
    assert(strcmp(rd.user, "alice@corp") == 0);
    assert(strcmp(rd.pass, "s:ecret%1") == 0);
    assert(strcmp(rd.host, "redis.local") == 0);
    assert(rd.port == 6380);
    assert(rd.db_index == 2);
    assert(rd.connect_timeout_ms == 1500);
    assert(rd.io_timeout_ms == 4500);
    assert(strcmp(rd.tls_ca_cert, "/etc/ca.pem") == 0);
    assert(strcmp(rd.tls_sni, "redis.internal") == 0);

    /* ACL nopass: username with empty password */
    assert(corm_redis_parse_dsn("redis://ro_user:@localhost:6379/0?timeout_ms=2500", &rd) ==
           CORM_OK);
    assert(strcmp(rd.user, "ro_user") == 0);
    assert(rd.pass[0] == '\0');
    assert(rd.connect_timeout_ms == 2500);
    assert(rd.io_timeout_ms == 2500);

    /* Reject invalid timeouts or %00 NUL smuggling */
    assert(corm_redis_parse_dsn("redis://localhost:6379?connect_timeout_ms=0", &rd) != CORM_OK);
    assert(corm_redis_parse_dsn("redis://localhost:6379?io_timeout_ms=abc", &rd) != CORM_OK);
    assert(corm_redis_parse_dsn("redis://u:p%00w@localhost:6379/0", &rd) == CORM_ERR_TYPE);

    printf("PASS\n");
}

static void
test_prod17_redis_circuit_breaker_backoff(void)
{
    printf("  TEST: [PROD-17] Redis circuit breaker & exponential backoff ... ");

    corm_redis_cb_t cb;
    corm_redis_cb_init(&cb);
    assert(corm_redis_cb_allow(&cb, 1000) == true);

    /* First 2 failures keep circuit closed (< threshold 3) */
    corm_redis_cb_on_failure(&cb, 1000);
    assert(corm_redis_cb_allow(&cb, 1000) == true);
    corm_redis_cb_on_failure(&cb, 1010);
    assert(corm_redis_cb_allow(&cb, 1010) == true);

    /* 3rd failure opens circuit for min_backoff_ms (50ms -> 1070) */
    corm_redis_cb_on_failure(&cb, 1020);
    assert(corm_redis_cb_allow(&cb, 1020) == false);
    assert(corm_redis_cb_allow(&cb, 1069) == false);
    assert(corm_redis_cb_allow(&cb, 1070) == true);

    /* Half-open failure doubles backoff to 100ms (1070 -> 1170) */
    corm_redis_cb_on_failure(&cb, 1070);
    assert(corm_redis_cb_allow(&cb, 1169) == false);
    assert(corm_redis_cb_allow(&cb, 1170) == true);

    /* Success resets circuit breaker */
    corm_redis_cb_on_success(&cb);
    assert(cb.consecutive_failures == 0);
    assert(corm_redis_cb_allow(&cb, 1170) == true);

    printf("PASS\n");
}

static corm_err_t
ambiguous_lock_acquire(
    void* impl, const char* key, const char* token, int64_t ttl_ms, uint64_t* out_fence)
{
    (void)impl;
    (void)key;
    (void)token;
    (void)ttl_ms;
    if (out_fence) {
        *out_fence = 0;
    }
    return CORM_ERR_TIMEOUT;
}

static corm_err_t
ambiguous_lock_release(void* impl, const char* key, const char* token)
{
    corm_lock_token_t* captured = (corm_lock_token_t*)impl;
    snprintf(captured->key, sizeof(captured->key), "%s", key);
    snprintf(captured->token, sizeof(captured->token), "%s", token);
    return CORM_OK;
}

static const corm_cache_ops_t g_ambiguous_lock_ops = {
    .struct_size = sizeof(corm_cache_ops_t),
    .abi_version = CORM_ABI_VERSION,
    .lock_acquire = ambiguous_lock_acquire,
    .lock_release = ambiguous_lock_release,
    .close = fail_close,
};

static void
test_prod18_lock_fencing_timestamps_and_namespaces(void)
{
    printf("  TEST: [PROD-18] lock timestamps, fencing tokens, ambiguous timeout token, & "
           "namespaces ... ");

    /* Custom cache ops struct_size & abi_version rejection */
    corm_cache_t*    bad_custom = NULL;
    corm_cache_ops_t zero_ops = {0};
    assert(corm_cache_custom_open("zero", &zero_ops, NULL, &bad_custom) == CORM_ERR_MISMATCH);
    corm_cache_ops_t ver_ops = {.struct_size = sizeof(corm_cache_ops_t),
                                .abi_version = CORM_ABI_VERSION + 1};
    assert(corm_cache_custom_open("ver", &ver_ops, NULL, &bad_custom) == CORM_ERR_MISMATCH);

    /* 1. Ambiguous CORM_ERR_TIMEOUT preserves out_token key/token for idempotent release */
    corm_lock_token_t captured = {0};
    corm_cache_t*     amb = NULL;
    assert(corm_cache_custom_open("ambiguous", &g_ambiguous_lock_ops, &captured, &amb) == CORM_OK);

    corm_lock_token_t tok = {0};
    assert(corm_lock_acquire(amb, "amb_key", 2000, &tok) == CORM_ERR_TIMEOUT);
    assert(strcmp(tok.key, "amb_key") == 0);
    assert(tok.token[0] != '\0');
    assert(tok.acquired_at_ms == 0);
    assert(tok.fencing_token == 0);
    assert(corm_lock_remaining_ms(&tok) == 0);
    assert(corm_lock_release(amb, &tok) == CORM_OK);
    assert(strcmp(captured.key, "amb_key") == 0);
    assert(strcmp(captured.token, tok.token) == 0);
    corm_cache_close(amb);

    /* 2. Memory cache lock: timestamps + monotonic fencing tokens survive release/reacquire */
    corm_cache_t* mc = NULL;
    assert(corm_cache_memory_open(&mc) == CORM_OK);

    corm_t* tmp_db = NULL;
    assert(corm_open("sqlite3://:memory:", &tmp_db) == CORM_OK);
    corm_cache_config_t zero_ccfg = {0};
    assert(corm_attach_cache(tmp_db, mc, &zero_ccfg) == CORM_ERR_MISMATCH);
    corm_close(tmp_db);

    int64_t cval = 0;
    assert(corm_cache_incr(mc, "custom_ctr", &cval) == CORM_OK && cval == 1);
    assert(corm_cache_incr(mc, "custom_ctr", &cval) == CORM_OK && cval == 2);

    corm_lock_token_t l1 = {0}, l2 = {0};
    assert(corm_lock_acquire(mc, "fence_job", 1000, &l1) == CORM_OK);
    assert(l1.acquired_at_ms > 0);
    assert(l1.lease_ms == 1000);
    assert(l1.fencing_token == 1);
    assert(corm_lock_remaining_ms(&l1) > 0 && corm_lock_remaining_ms(&l1) <= 1000);
    assert(corm_lock_renew(mc, &l1, 2000) == CORM_OK);
    assert(l1.lease_ms == 2000);
    assert(corm_lock_release(mc, &l1) == CORM_OK);

    assert(corm_lock_acquire(mc, "fence_job", 1000, &l2) == CORM_OK);
    assert(l2.fencing_token > l1.fencing_token);
    assert(corm_lock_release(mc, &l2) == CORM_OK);
    corm_cache_close(mc);

    /* 3. Redis namespaced lock / qver / kv keys & key_prefix validation */
    char ns_buf[128];
    assert(corm_redis_format_ns_key("svc1", "lock", "job1", ns_buf, sizeof(ns_buf)) == CORM_OK);
    assert(strcmp(ns_buf, "svc1:lock:job1") == 0);
    assert(corm_redis_format_ns_key(NULL, "qver", "svc1:ver:users", ns_buf, sizeof(ns_buf)) ==
           CORM_OK);
    assert(strcmp(ns_buf, "corm:qver:svc1:ver:users") == 0);

    corm_redis_dsn_t rd;
    assert(corm_redis_parse_dsn("redis://localhost:6379/0?key_prefix=svc_a", &rd) == CORM_OK);
    assert(strcmp(rd.key_prefix, "svc_a") == 0);
    assert(corm_redis_parse_dsn("redis://localhost:6379/0?key_prefix=bad:pfx", &rd) ==
           CORM_ERR_TYPE);

    printf("PASS\n");
}

static void
test_prod19_memory_cache_hardening(void)
{
    printf("  test_prod19_memory_cache_hardening... ");

    corm_cache_t* mc = NULL;
    assert(corm_cache_memory_open(&mc) == CORM_OK);

    /* Public corm_cache_memory_set_limits + concurrent read/overwrite via refcounted blob */
    const char payload[] = "hello_refcounted_blob";
    assert(corm_cache_set(mc, "k1", payload, sizeof(payload), 1000) == CORM_OK);
    void*  out = NULL;
    size_t out_len = 0;
    assert(corm_cache_get(mc, "k1", &out, &out_len) == CORM_OK);
    assert(out_len == sizeof(payload));
    assert(memcmp(out, payload, sizeof(payload)) == 0);
    corm_free(out);

    corm_cache_memory_set_limits(mc, 0, 1024);
    assert(corm_cache_set(mc, "k2", payload, sizeof(payload), 1000) == CORM_ERR_BOUNDS);
    corm_cache_memory_set_limits(mc, 64, 1024);
    assert(corm_cache_set(mc, "k2", payload, sizeof(payload), 1000) == CORM_OK);

    /* Hash-bucketed locks with upper bound (4096 active locks) */
    corm_lock_token_t* toks = (corm_lock_token_t*)calloc(4096, sizeof(corm_lock_token_t));
    assert(toks != NULL);
    for (int i = 0; i < 4096; i++) {
        char kbuf[32];
        snprintf(kbuf, sizeof(kbuf), "prod19:lk:%d", i);
        assert(corm_lock_acquire(mc, kbuf, 60000, &toks[i]) == CORM_OK);
    }
    corm_lock_token_t extra = {0};
    assert(corm_lock_acquire(mc, "prod19:lk:overflow", 60000, &extra) == CORM_ERR_BOUNDS);
    assert(corm_lock_release(mc, &toks[0]) == CORM_OK);
    assert(corm_lock_acquire(mc, "prod19:lk:overflow", 60000, &extra) == CORM_OK);
    assert(corm_lock_release(mc, &extra) == CORM_OK);
    for (int i = 1; i < 4096; i++) {
        assert(corm_lock_release(mc, &toks[i]) == CORM_OK);
    }
    free(toks);

    corm_cache_close(mc);
    printf("PASS\n");
}

static void
test_expr_subquery_bypasses_cache(void)
{
    printf("  test_expr_subquery_bypasses_cache... ");
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    corm_cache_t* cache = NULL;
    assert(corm_cache_memory_open(&cache) == CORM_OK);
    corm_cache_config_t ccfg = CORM_CACHE_DEFAULT_CONFIG;
    corm_attach_cache(db, cache, &ccfg);

    typedef struct {
        int  id;
        char name[32];
    } ce_dept_t;
    typedef struct {
        int  id;
        int  dept_id;
        char name[32];
    } ce_emp_t;
    corm_field_t df[] = {CORM_FIELD(ce_dept_t, id, CORM_INT, CORM_FLAG_PRIMARY, NULL),
                         CORM_FIELD(ce_dept_t, name, CORM_STRING, 0, NULL)};
    corm_field_t ef[] = {CORM_FIELD(ce_emp_t, id, CORM_INT, CORM_FLAG_PRIMARY, NULL),
                         CORM_FIELD(ce_emp_t, dept_id, CORM_INT, 0, NULL),
                         CORM_FIELD(ce_emp_t, name, CORM_STRING, 0, NULL)};
    corm_model_t dm = {
        .table_name = "ce_depts", .struct_size = sizeof(ce_dept_t), .fields = df, .field_count = 2};
    corm_model_t em = {
        .table_name = "ce_emps", .struct_size = sizeof(ce_emp_t), .fields = ef, .field_count = 3};
    corm_model_t* ms[] = {&dm, &em};
    assert(corm_auto_migrate(db, ms, 2) == CORM_OK);
    assert(corm_exec(db, "INSERT INTO ce_depts VALUES (1, 'Eng')") == CORM_OK);

    corm_query_t* sub = corm_query_new(db, &em);
    corm_query_select(sub, "1");
    corm_query_where(sub, "dept_id = ce_depts.id");
    corm_expr_t* ex = corm_expr_exists(sub);
    corm_query_free(sub);

    corm_query_t* q = corm_query_new(db, &dm);
    corm_query_where_expr(q, ex);

    corm_result_t* r1 = NULL;
    assert(corm_find(q, &r1) == CORM_OK && r1 && r1->row_count == 0);
    corm_result_release(r1);

    /* Write inner table through ORM; outer EXISTS query must NOT return stale 0 rows */
    ce_emp_t e1 = {.id = 10, .dept_id = 1, .name = "Alice"};
    assert(corm_create_one(db, &em, &e1, NULL) == CORM_OK);

    corm_result_t* r2 = NULL;
    assert(corm_find(q, &r2) == CORM_OK && r2 && r2->row_count == 1);
    corm_result_release(r2);

    corm_query_free(q);
    corm_detach_cache(db);
    corm_cache_close(cache);
    corm_close(db);
    printf("PASS\n");
}

/* SEC-79: table-version (:ver:/fence:) keys bypass the LRU eviction path
 * (mem_set returns early before the max_bytes check), so the public
 * corm_cache_set API must not be able to grow ver_buckets without bound. */
static void
test_sec79_mem_ver_key_bounds(void)
{
    corm_cache_t* cache = NULL;
    assert(corm_cache_memory_open(&cache) == CORM_OK);
    corm_cache_memory_set_limits(cache, 4096, 65536); /* small ver budget */

    /* 1. Oversized value for a version key is rejected (max_bytes applies). */
    size_t         big_len = 8 * 1024 * 1024; /* 8MB > 64KB budget */
    unsigned char* big = (unsigned char*)malloc(big_len);
    assert(big != NULL);
    memset(big, 'x', big_len);
    assert(corm_cache_set(cache, "tbl:ver:huge", big, big_len, 0) == CORM_ERR_BOUNDS);
    free(big);

    /* 2. Entry-count cap on distinct version keys. */
    char key[80];
    for (int i = 0; i < 4096; i++) {
        assert(snprintf(key, sizeof(key), "tbl%d:ver:col%d", i % 64, i) > 0);
        assert(corm_cache_set(cache, key, "5", 1, 0) == CORM_OK);
    }
    assert(snprintf(key, sizeof(key), "tbl4097:ver:overflow") > 0);
    assert(corm_cache_set(cache, key, "5", 1, 0) == CORM_ERR_BOUNDS);

    /* 3. Existing version keys remain readable and updatable. */
    void*  out = NULL;
    size_t out_len = 0;
    assert(snprintf(key, sizeof(key), "tbl%d:ver:col%d", 0 % 64, 0) > 0);
    assert(corm_cache_get(cache, key, &out, &out_len) == CORM_OK);
    assert(out_len == 1 && memcmp(out, "5", 1) == 0);
    corm_free(out);
    assert(corm_cache_set(cache, key, "6", 1, 0) == CORM_OK);

    corm_cache_close(cache);
    printf("PASS\n");
}

int
main(void)
{
    printf("=== CORM Cache & Distributed Lock Tests ===\n\n");
    test_memory_kv_and_ttl();
    test_query_caching_and_invalidation();
    test_distributed_locks();
    test_memory_lru_eviction();
    test_cache_sec43_concurrency();
    test_sec52_mem_incr_bounds();
    test_sec54_ttl_saturating_add();
    test_sec72_prefix_and_lock_token_hardening();
    test_prod14_cache_toctou_and_tx_guard();
    test_prod15_isolation_lru_ver_and_fail_closed();
    test_prod16_redis_dsn_timeouts_and_percent_decode();
    test_prod17_redis_circuit_breaker_backoff();
    test_prod18_lock_fencing_timestamps_and_namespaces();
    test_prod19_memory_cache_hardening();
    test_sec79_mem_ver_key_bounds();
    test_expr_subquery_bypasses_cache();
    printf("\nAll cache & lock tests passed!\n");
    return 0;
}
