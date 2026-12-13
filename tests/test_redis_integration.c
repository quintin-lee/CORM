#define _POSIX_C_SOURCE 200809L
#include "corm/corm.h"
#include <assert.h>
#include <hiredis/hiredis.h>
#include <pthread.h>
#include <stdatomic.h>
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
} redis_user_t;

static corm_field_t ru_fields[] = {
    CORM_FIELD(redis_user_t, id, CORM_INT64, CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC, NULL),
    CORM_FIELD(redis_user_t, name, CORM_STRING, CORM_FLAG_NOT_NULL, NULL),
};

static corm_model_t ru_model = {
    .table_name = "redis_integ_users",
    .struct_size = sizeof(redis_user_t),
    .fields = ru_fields,
    .field_count = 2,
    .primary_key = &ru_fields[0],
};

static void
run_redis_core_suite(corm_cache_t* cache)
{
    printf("=== CORM Redis Cache & Distributed Lock Integration Tests ===\n");
    assert(corm_cache_ping(cache) == CORM_OK);

    /* 1. KV set/get/del + TTL */
    assert(corm_cache_set(cache, "corm_it:k1", "val1", 4, 0) == CORM_OK);
    void*  data = NULL;
    size_t len = 0;
    assert(corm_cache_get(cache, "corm_it:k1", &data, &len) == CORM_OK);
    assert(len == 4 && memcmp(data, "val1", 4) == 0);
    corm_free(data);
    assert(corm_cache_del(cache, "corm_it:k1") == CORM_OK);
    assert(corm_cache_get(cache, "corm_it:k1", &data, &len) == CORM_ERR_NOTFOUND);

    assert(corm_cache_set(cache, "corm_it:ttl", "v", 1, 80) == CORM_OK);
    sleep_ms(140);
    assert(corm_cache_get(cache, "corm_it:ttl", &data, &len) == CORM_ERR_NOTFOUND);

    /* 2. Explicit distributed locks */
    const char*       lock_key = "corm_it:lock:job";
    corm_lock_token_t t1 = {0}, t2 = {0};
    assert(corm_lock_acquire(cache, lock_key, 200, &t1) == CORM_OK);
    assert(corm_lock_acquire(cache, lock_key, 200, &t2) == CORM_ERR_LOCK);

    corm_lock_token_t wrong = t1;
    wrong.token[0] = (wrong.token[0] == 'a') ? 'b' : 'a';
    assert(corm_lock_release(cache, &wrong) == CORM_ERR_LOCK);
    assert(corm_lock_renew(cache, &wrong, 300) == CORM_ERR_LOCK);

    assert(corm_lock_renew(cache, &t1, 300) == CORM_OK);
    assert(corm_lock_release(cache, &t1) == CORM_OK);
    assert(corm_lock_acquire(cache, lock_key, 100, &t2) == CORM_OK);
    assert(corm_lock_release(cache, &t2) == CORM_OK);

    /* 3. End-to-end SQLite + Redis query caching & O(1) version invalidation */
    corm_t* db = NULL;
    assert(corm_open("sqlite3://:memory:", &db) == CORM_OK);
    corm_model_t* models[1] = {&ru_model};
    assert(corm_auto_migrate(db, models, 1) == CORM_OK);

    corm_cache_config_t cfg = {.struct_size = sizeof(corm_cache_config_t),
                               .default_ttl_ms = 10000,
                               .lock_ttl_ms = 5000,
                               .key_prefix = "corm_it_q",
                               .fail_open = false};
    assert(corm_attach_cache(db, cache, &cfg) == CORM_OK);

    redis_user_t u = {.name = "RedisOne"};
    assert(corm_create_one(db, &ru_model, &u, NULL) == CORM_OK);

    corm_query_t*  q = corm_query_new(db, &ru_model);
    corm_result_t* res = NULL;
    assert(corm_find(q, &res) == CORM_OK);
    assert(corm_result_row_count(res) == 1 &&
           strcmp(corm_result_string(res, 0, 1), "RedisOne") == 0);
    corm_result_release(res);

    /* Bypass ORM -> cached hit returns stale "RedisOne" proving Redis served it */
    assert(corm_exec(db, "UPDATE redis_integ_users SET name = 'RawChange'") == CORM_OK);
    res = NULL;
    assert(corm_find(q, &res) == CORM_OK);
    assert(corm_result_row_count(res) == 1 &&
           strcmp(corm_result_string(res, 0, 1), "RedisOne") == 0);
    corm_result_release(res);

    /* ORM update increments table version -> fresh read returns "OrmTwo" */
    corm_query_t* uq = corm_query_new(db, &ru_model);
    corm_query_set(uq, "name", (corm_value_t){.type = CORM_TEXT, .v.s = "OrmTwo"});
    assert(corm_update(uq, NULL) == CORM_OK);
    corm_query_free(uq);

    res = NULL;
    assert(corm_find(q, &res) == CORM_OK);
    assert(corm_result_row_count(res) == 1 && strcmp(corm_result_string(res, 0, 1), "OrmTwo") == 0);
    corm_result_release(res);
    corm_query_free(q);

    corm_detach_cache(db);
    corm_close(db);
}

typedef struct {
    corm_cache_t*         cache;
    int                   worker_id;
    int                   iters;
    atomic_int*           in_cs;
    atomic_int*           shared_counter;
    atomic_uint_fast64_t* last_fencing;
    atomic_int*           failures;
} redis_worker_arg_t;

static void*
redis_pool_worker(void* arg)
{
    redis_worker_arg_t* w = (redis_worker_arg_t*)arg;
    for (int i = 0; i < w->iters; i++) {
        char k[64], val[64];
        snprintf(k, sizeof(k), "corm_it:mt:%d:%d", w->worker_id, i);
        snprintf(val, sizeof(val), "v-%d-%d", w->worker_id, i);
        if (corm_cache_set(w->cache, k, val, strlen(val), 5000) != CORM_OK) {
            atomic_fetch_add(w->failures, 1);
            continue;
        }
        void*  got = NULL;
        size_t got_len = 0;
        if (corm_cache_get(w->cache, k, &got, &got_len) != CORM_OK || !got ||
            got_len != strlen(val) || memcmp(got, val, got_len) != 0) {
            atomic_fetch_add(w->failures, 1);
        }
        corm_free(got);
        corm_cache_del(w->cache, k);

        corm_lock_token_t tok = {0};
        corm_err_t        lerr = CORM_ERR_LOCK;
        for (int attempt = 0; attempt < 5000; attempt++) {
            lerr = corm_lock_acquire(w->cache, "corm_it:shared_lock", 3000, &tok);
            if (lerr != CORM_ERR_LOCK) {
                break;
            }
            sleep_ms(1);
        }
        if (lerr != CORM_OK) {
            atomic_fetch_add(w->failures, 1);
            continue;
        }
        if (atomic_fetch_add(w->in_cs, 1) != 0) {
            atomic_fetch_add(w->failures, 1);
        }
        if (corm_lock_remaining_ms(&tok) <= 0) {
            atomic_fetch_add(w->failures, 1);
        }
        uint64_t prev_f = atomic_load(w->last_fencing);
        if (tok.fencing_token == 0 || tok.fencing_token <= prev_f) {
            atomic_fetch_add(w->failures, 1);
        } else {
            atomic_store(w->last_fencing, tok.fencing_token);
        }
        if (corm_lock_renew(w->cache, &tok, 2500) != CORM_OK) {
            atomic_fetch_add(w->failures, 1);
        }
        atomic_fetch_add(w->shared_counter, 1);
        atomic_fetch_sub(w->in_cs, 1);
        if (corm_lock_release(w->cache, &tok) != CORM_OK) {
            atomic_fetch_add(w->failures, 1);
        }
    }
    return NULL;
}

static void
test_redis_concurrency_and_lock_fencing(corm_cache_t* cache)
{
    corm_cache_del(cache, "corm_it:shared_lock");

    atomic_int           in_cs = 0;
    atomic_int           shared_counter = 0;
    atomic_uint_fast64_t last_fencing = 0;
    atomic_int           failures = 0;

    enum { N_THREADS = 8, N_ITERS = 30 };
    pthread_t          threads[N_THREADS];
    redis_worker_arg_t args[N_THREADS];
    for (int t = 0; t < N_THREADS; t++) {
        args[t] = (redis_worker_arg_t){.cache = cache,
                                       .worker_id = t,
                                       .iters = N_ITERS,
                                       .in_cs = &in_cs,
                                       .shared_counter = &shared_counter,
                                       .last_fencing = &last_fencing,
                                       .failures = &failures};
        assert(pthread_create(&threads[t], NULL, redis_pool_worker, &args[t]) == 0);
    }
    for (int t = 0; t < N_THREADS; t++) {
        pthread_join(threads[t], NULL);
    }
    assert(atomic_load(&failures) == 0);
    assert(atomic_load(&shared_counter) == N_THREADS * N_ITERS);
    printf("Redis concurrency & lock fencing monotonicity passed (%d ops)\n", N_THREADS * N_ITERS);
}

static void
parse_redis_host_port(const char* uri, char* host, size_t host_sz, int* port)
{
    snprintf(host, host_sz, "127.0.0.1");
    *port = 6379;
    if (!uri) {
        return;
    }
    const char* p = strstr(uri, "://");
    p = p ? p + 3 : uri;
    const char* at = strchr(p, '@');
    if (at) {
        p = at + 1;
    }
    const char* slash = strpbrk(p, "/?");
    size_t      auth_len = slash ? (size_t)(slash - p) : strlen(p);
    const char* colon = NULL;
    for (size_t i = 0; i < auth_len; i++) {
        if (p[i] == ':') {
            colon = p + i;
            break;
        }
    }
    size_t hlen = colon ? (size_t)(colon - p) : auth_len;
    if (hlen > 0 && hlen < host_sz) {
        memcpy(host, p, hlen);
        host[hlen] = '\0';
    }
    if (colon) {
        int pv = atoi(colon + 1);
        if (pv > 0 && pv <= 65535) {
            *port = pv;
        }
    }
}

static void
test_redis_disconnect_recovery(const char* uri)
{
    corm_cache_t* rcache = NULL;
    assert(corm_cache_redis_open(uri, &rcache) == CORM_OK && rcache != NULL);
    assert(corm_cache_set(rcache, "corm_it:rec", "alive", 5, 10000) == CORM_OK);

    char host[256];
    int  port = 6379;
    parse_redis_host_port(uri, host, sizeof(host), &port);

    redisContext* killer = redisConnect(host, port);
    assert(killer != NULL && killer->err == 0);
    redisReply* kr = (redisReply*)redisCommand(killer, "CLIENT KILL TYPE normal SKIPME yes");
    assert(kr != NULL && kr->type != REDIS_REPLY_ERROR);
    freeReplyObject(kr);
    redisFree(killer);

    void*  data = NULL;
    size_t len = 0;
    assert(corm_cache_get(rcache, "corm_it:rec", &data, &len) == CORM_OK);
    assert(len == 5 && memcmp(data, "alive", 5) == 0);
    corm_free(data);
    assert(corm_cache_ping(rcache) == CORM_OK);
    corm_cache_del(rcache, "corm_it:rec");
    corm_cache_close(rcache);

    /* Unreachable port must fail closed without hanging */
    corm_cache_t* bad = NULL;
    assert(corm_cache_redis_open("redis://127.0.0.1:1/0?connect_timeout_ms=100&io_timeout_ms=100",
                                 &bad) == CORM_ERR_CONN);
    assert(bad == NULL);
    printf("Redis disconnect recovery & fail-fast passed\n");
}

static void
test_redis_tls(void)
{
    const char* tls_uri = getenv("REDIS_TLS_URI");
    const char* bad_tls_uri = getenv("REDIS_TLS_BAD_CA_URI");
    if (!tls_uri || !tls_uri[0]) {
        printf("Redis TLS test skipped (REDIS_TLS_URI not set)\n");
        return;
    }
    corm_cache_t* tc = NULL;
    assert(corm_cache_redis_open(tls_uri, &tc) == CORM_OK && tc != NULL);
    assert(corm_cache_ping(tc) == CORM_OK);
    assert(corm_cache_set(tc, "corm_it:tls_k", "sec", 3, 5000) == CORM_OK);
    void*  v = NULL;
    size_t vlen = 0;
    assert(corm_cache_get(tc, "corm_it:tls_k", &v, &vlen) == CORM_OK);
    assert(vlen == 3 && memcmp(v, "sec", 3) == 0);
    corm_free(v);
    assert(corm_cache_del(tc, "corm_it:tls_k") == CORM_OK);

    corm_lock_token_t lt = {0};
    assert(corm_lock_acquire(tc, "corm_it:tls_lock", 1000, &lt) == CORM_OK);
    assert(corm_lock_release(tc, &lt) == CORM_OK);
    corm_cache_close(tc);
    printf("Redis TLS rediss:// verification passed\n");

    if (bad_tls_uri && bad_tls_uri[0]) {
        corm_cache_t* bad = NULL;
        assert(corm_cache_redis_open(bad_tls_uri, &bad) != CORM_OK);
        assert(bad == NULL);
        printf("Redis TLS wrong-CA fail-closed passed\n");
    }
}

int
main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    const char* uri = getenv("REDIS_URI");
    if (!uri || !uri[0]) {
        uri = "redis://127.0.0.1:6379/0";
    }
    corm_cache_t* cache = NULL;
    assert(corm_cache_redis_open(uri, &cache) == CORM_OK && cache != NULL);
    run_redis_core_suite(cache);
    test_redis_concurrency_and_lock_fencing(cache);
    corm_cache_close(cache);

    test_redis_disconnect_recovery(uri);
    test_redis_tls();
    printf("Redis integration verification passed (all checks OK)\n");
    return 0;
}
