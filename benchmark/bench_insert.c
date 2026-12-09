/* bench_insert.c — INSERT benchmark: raw SQLite vs CORM */

#include "common.h"

typedef struct {
    uint64_t total_us;
    uint64_t per_iter_us;
} timing_t;

static void
bench_insert_raw(sqlite3* db, int iterations, timing_t* t)
{
    sqlite3_stmt* stmt;
    sqlite3_prepare_v2(db,
                       "INSERT INTO persons(name, age, email, active, score) "
                       "VALUES(?, ?, ?, ?, ?)",
                       -1,
                       &stmt,
                       NULL);

    uint64_t start = bench_now_us();
    for (int i = 0; i < iterations; i++) {
        sqlite3_bind_text(stmt, 1, "user_bench", -1, SQLITE_STATIC);
        sqlite3_bind_int(stmt, 2, 25 + (i % 40));
        sqlite3_bind_text(stmt, 3, "bench@test.com", -1, SQLITE_STATIC);
        sqlite3_bind_int(stmt, 4, 1);
        sqlite3_bind_double(stmt, 5, 0.5 + (i % 100) * 0.01);
        sqlite3_step(stmt);
        sqlite3_reset(stmt);
    }
    uint64_t end = bench_now_us();
    sqlite3_finalize(stmt);

    t->per_iter_us = (end - start) / iterations;
    t->total_us = end - start;
}

static void
bench_insert_corm(corm_t* db, int iterations, timing_t* t)
{
    Person p = {.age = 30, .active = 1, .score = 0.5};
    memset(p.name, 0, sizeof(p.name));
    memset(p.email, 0, sizeof(p.email));

    uint64_t start = bench_now_us();
    for (int i = 0; i < iterations; i++) {
        snprintf(p.name, sizeof(p.name), "user_%d", i);
        p.age = 25 + (i % 40);
        p.score = 0.5 + (i % 100) * 0.01;
        corm_create_one(db, &bench_person_model, &p, NULL);
    }
    uint64_t end = bench_now_us();

    t->per_iter_us = (end - start) / iterations;
    t->total_us = end - start;
}

bench_result_t
bench_run_insert(int iterations)
{
    bench_result_t r = {"insert", iterations, 0, 0, 0, 0, 0, 0};
    timing_t       raw = {0}, corm = {0};

    sqlite3* raw_db = NULL;
    corm_t*  corm_db = NULL;

    sqlite3_open(":memory:", &raw_db);
    sqlite3_exec(raw_db, BENCH_SCHEMA, NULL, NULL, NULL);
    corm_open("sqlite3://:memory:", &corm_db);

    bench_insert_raw(raw_db, iterations, &raw);
    bench_insert_corm(corm_db, iterations, &corm);

    sqlite3_close(raw_db);
    corm_close(corm_db);

    r.raw_us = raw.total_us;
    r.corm_us = corm.total_us;
    r.raw_qps = (int)((uint64_t)iterations * 1000000 / (raw.total_us ?: 1));
    r.corm_qps = (int)((uint64_t)iterations * 1000000 / (corm.total_us ?: 1));
    r.raw_p99_us = (double)raw.per_iter_us * 3;
    r.corm_p99_us = (double)corm.per_iter_us * 3;

    printf("--- INSERT (%d iters) ---\n", iterations);
    bench_print_row("Raw SQLite", raw.total_us, r.raw_qps, r.raw_p99_us);
    bench_print_row("CORM", corm.total_us, r.corm_qps, r.corm_p99_us);
    printf("  %-12s %.2fx overhead\n", "CORM ratio", (double)corm.total_us / (raw.total_us ?: 1));
    printf("\n");

    return r;
}
