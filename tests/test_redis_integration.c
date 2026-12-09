#define _POSIX_C_SOURCE 200809L
#include "corm_pub.h"
#include <assert.h>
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

int
main(void)
{
    printf("=== CORM Redis Cache & Distributed Lock Integration Tests ===\n");
    const char* uri = getenv("REDIS_URI");
    if (!uri || !uri[0]) {
        uri = "redis://127.0.0.1:6379/0";
    }

    corm_cache_t* cache = NULL;
    corm_err_t    err = corm_cache_redis_open(uri, &cache);
    if (err != CORM_OK) {
        fprintf(stderr, "Redis open failed (%s): %s\n", uri, corm_err_string(err));
        return 1;
    }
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

    corm_cache_config_t cfg = {.default_ttl_ms = 10000,
                               .lock_ttl_ms = 5000,
                               .key_prefix = "corm_it_q",
                               .fail_open = false};
    assert(corm_attach_cache(db, cache, cfg) == CORM_OK);

    redis_user_t u = {.name = "RedisOne"};
    assert(corm_create_one(db, &ru_model, &u, NULL) == CORM_OK);

    corm_query_t*  q = corm_query_new(db, &ru_model);
    corm_result_t* res = NULL;
    assert(corm_find(q, &res) == CORM_OK);
    assert(res->row_count == 1 && strcmp(corm_result_string(res, 0, 1), "RedisOne") == 0);
    corm_result_release(res);

    /* Bypass ORM -> cached hit returns stale "RedisOne" proving Redis served it */
    assert(corm_exec(db, "UPDATE redis_integ_users SET name = 'RawChange'") == CORM_OK);
    res = NULL;
    assert(corm_find(q, &res) == CORM_OK);
    assert(res->row_count == 1 && strcmp(corm_result_string(res, 0, 1), "RedisOne") == 0);
    corm_result_release(res);

    /* ORM update increments table version -> fresh read returns "OrmTwo" */
    corm_query_t* uq = corm_query_new(db, &ru_model);
    corm_query_set(uq, "name", (corm_value_t){.type = CORM_TEXT, .v.s = "OrmTwo"});
    assert(corm_update(uq, NULL) == CORM_OK);
    corm_query_free(uq);

    res = NULL;
    assert(corm_find(q, &res) == CORM_OK);
    assert(res->row_count == 1 && strcmp(corm_result_string(res, 0, 1), "OrmTwo") == 0);
    corm_result_release(res);
    corm_query_free(q);

    corm_detach_cache(db);
    corm_close(db);
    corm_cache_close(cache);
    printf("Redis integration verification passed (all checks OK)\n");
    return 0;
}
