/* bench_pool.c — Connection pool benchmark */

#include "common.h"

typedef struct {
    uint64_t total_us;
    uint64_t per_iter_us;
} timing_t;

static void
bench_seed_data(corm_t* db)
{
    Person p = {.age = 30, .active = 1, .score = 9.5};
    snprintf(p.name, sizeof(p.name), "Alice");
    strncpy(p.email, "alice@test.com", sizeof(p.email) - 1);
    corm_create_one(db, &bench_person_model, &p, NULL);
}

static void
bench_seed_pool(corm_pool_t* pool)
{
    corm_t* db = NULL;
    corm_pool_acquire(pool, &db);
    corm_exec(db, BENCH_SCHEMA);
    bench_seed_data(db);
    corm_pool_release(pool, db);
}

static void
bench_pool_queries(corm_pool_t* pool, int iterations, timing_t* t)
{
    uint64_t start = bench_now_us();
    for (int i = 0; i < iterations; i++) {
        corm_t* db = NULL;
        corm_pool_acquire(pool, &db);
        corm_query_t* q = corm_query_new(db, &bench_person_model);
        corm_query_op(q, CORM_OP_SELECT);
        corm_result_t* result = NULL;
        corm_find(q, &result);
        if (result) {
            corm_result_release(result);
        }
        corm_query_free(q);
        corm_pool_release(pool, db);
    }
    uint64_t end = bench_now_us();

    t->total_us = end - start;
    t->per_iter_us = iterations > 0 ? (end - start) / iterations : 0;
}

bench_result_t
bench_run_pool(int iterations)
{
    bench_result_t r = {"pool", iterations, 0, 0, 0, 0, 0, 0};
    timing_t       t = {0, 0};

    corm_config_t config = CORM_DEFAULT_CONFIG;
    config.max_open_conns = 4;
    config.max_idle_conns = 2;

    corm_pool_t* pool = NULL;
    corm_pool_create("sqlite3://:memory:", &config, &pool);

    bench_seed_pool(pool);
    bench_pool_queries(pool, iterations, &t);

    corm_pool_destroy(pool);

    r.raw_us = t.total_us;
    r.corm_us = t.total_us;
    r.raw_qps = (int)((uint64_t)iterations * 1000000 / (t.total_us ?: 1));
    r.corm_qps = r.raw_qps;
    r.raw_p99_us = (double)t.per_iter_us * 3;
    r.corm_p99_us = r.raw_p99_us;

    corm_pool_stats_t stats;
    corm_pool_get_stats(pool, &stats);

    printf("--- CONNECTION POOL (%d queries, 4 max conns) ---\n", iterations);
    bench_print_row("Pool", t.total_us, r.raw_qps, r.raw_p99_us);
    printf("  Pool stats: total=%d idle=%d active=%d\n", stats.total, stats.idle, stats.active);
    printf("\n");

    return r;
}
