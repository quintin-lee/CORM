#include "corm/corm.h"
#include <stdio.h>
#include <stdlib.h>

typedef struct {
    int64_t id;
    char    name[64];
} demo_user_t;

static corm_field_t demo_fields[] = {
    CORM_FIELD(demo_user_t, id, CORM_INT64, CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC, NULL),
    CORM_FIELD(demo_user_t, name, CORM_STRING, CORM_FLAG_NOT_NULL, NULL),
};

static corm_model_t demo_model = {
    .table_name = "demo_users",
    .struct_size = sizeof(demo_user_t),
    .fields = demo_fields,
    .field_count = 2,
    .primary_key = &demo_fields[0],
};

int
main(void)
{
    corm_t* db = NULL;
    if (corm_open("sqlite3://:memory:", &db) != CORM_OK) {
        return 1;
    }
    corm_model_t* models[1] = {&demo_model};
    corm_auto_migrate(db, models, 1);

    corm_cache_t* cache = NULL;
    const char*   redis_uri = getenv("REDIS_URI");
    if (!redis_uri || !redis_uri[0]) {
        redis_uri = "redis://127.0.0.1:6379/0";
    }
    if (corm_cache_redis_open(redis_uri, &cache) != CORM_OK) {
        printf("Redis unavailable; falling back to in-memory cache\n");
        if (corm_cache_memory_open(&cache) != CORM_OK) {
            corm_close(db);
            return 1;
        }
    }

    corm_cache_config_t cfg = CORM_CACHE_DEFAULT_CONFIG;
    corm_attach_cache(db, cache, &cfg);

    corm_lock_token_t lock = {0};
    if (corm_lock_acquire(cache, "demo:seed", 5000, &lock) == CORM_OK) {
        demo_user_t u = {.name = "Alice"};
        corm_create_one(db, &demo_model, &u, NULL);
        corm_lock_release(cache, &lock);
    }

    corm_query_t*  q = corm_query_new(db, &demo_model);
    corm_result_t* res = NULL;
    if (corm_find(q, &res) == CORM_OK && res) {
        printf("Found %d row(s), first=%s\n",
               corm_result_row_count(res),
               corm_result_string(res, 0, 1));
        corm_result_release(res);
    }
    corm_query_free(q);

    corm_detach_cache(db);
    corm_cache_close(cache);
    corm_close(db);
    return 0;
}
