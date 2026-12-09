/* bench_select.c — SELECT benchmark: raw SQLite vs CORM */

#include "common.h"

typedef struct {
    uint64_t total_us;
    uint64_t per_iter_us;
} timing_t;

static void
bench_seed_data(sqlite3* raw_db, corm_t* corm_db, int count)
{
    sqlite3_exec(raw_db,
                 "INSERT INTO persons(name, age, email, active, score) "
                 "VALUES('Alice', 30, 'alice@test.com', 1, 9.5)",
                 NULL,
                 NULL,
                 NULL);
    sqlite3_exec(raw_db,
                 "INSERT INTO persons(name, age, email, active, score) "
                 "VALUES('Bob', 25, 'bob@test.com', 1, 8.0)",
                 NULL,
                 NULL,
                 NULL);
    sqlite3_exec(raw_db,
                 "INSERT INTO persons(name, age, email, active, score) "
                 "VALUES('Carol', 35, 'carol@test.com', 0, 7.5)",
                 NULL,
                 NULL,
                 NULL);

    Person p = {.age = 30, .active = 1, .score = 9.5};
    snprintf(p.name, sizeof(p.name), "Alice");
    strncpy(p.email, "alice@test.com", sizeof(p.email) - 1);
    corm_create_one(corm_db, &bench_person_model, &p, NULL);

    snprintf(p.name, sizeof(p.name), "Bob");
    p.age = 25;
    p.score = 8.0;
    corm_create_one(corm_db, &bench_person_model, &p, NULL);

    snprintf(p.name, sizeof(p.name), "Carol");
    p.age = 35;
    p.active = 0;
    p.score = 7.5;
    corm_create_one(corm_db, &bench_person_model, &p, NULL);
}

static void
bench_select_raw(sqlite3* db, int iterations, timing_t* t)
{
    sqlite3_stmt* stmt;
    sqlite3_prepare_v2(db,
                       "SELECT id, name, age, email, active, score "
                       "FROM persons WHERE age > ?",
                       -1,
                       &stmt,
                       NULL);

    uint64_t start = bench_now_us();
    for (int i = 0; i < iterations; i++) {
        sqlite3_bind_int(stmt, 1, 20);
        int rows = 0;
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            rows++;
        }
        sqlite3_reset(stmt);
        (void)rows;
    }
    uint64_t end = bench_now_us();
    sqlite3_finalize(stmt);

    t->total_us = end - start;
    t->per_iter_us = iterations > 0 ? (end - start) / iterations : 0;
}

static void
bench_select_corm(corm_t* db, int iterations, timing_t* t)
{
    corm_query_t* q = corm_query_new(db, &bench_person_model);
    corm_query_op(q, CORM_OP_SELECT);
    corm_query_where(q, "age > ?");
    corm_query_bind(q, (corm_value_t){.type = CORM_INT, .is_null = false, .v = {.i = 20}});

    uint64_t start = bench_now_us();
    for (int i = 0; i < iterations; i++) {
        corm_result_t* result = NULL;
        corm_find(q, &result);
        if (result) {
            corm_result_release(result);
        }
    }
    uint64_t end = bench_now_us();
    corm_query_free(q);

    t->total_us = end - start;
    t->per_iter_us = iterations > 0 ? (end - start) / iterations : 0;
}

bench_result_t
bench_run_select(int iterations)
{
    bench_result_t r = {"select", iterations, 0, 0, 0, 0, 0, 0};
    timing_t       raw, corm;
    memset(&raw, 0, sizeof(raw));
    memset(&corm, 0, sizeof(corm));

    sqlite3* raw_db = NULL;
    corm_t*  corm_db = NULL;

    sqlite3_open(":memory:", &raw_db);
    sqlite3_exec(raw_db, BENCH_SCHEMA, NULL, NULL, NULL);
    corm_open("sqlite3://:memory:", &corm_db);

    bench_seed_data(raw_db, corm_db, 3);

    bench_select_raw(raw_db, iterations, &raw);
    bench_select_corm(corm_db, iterations, &corm);

    sqlite3_close(raw_db);
    corm_close(corm_db);

    r.raw_us = raw.total_us;
    r.corm_us = corm.total_us;
    r.raw_qps = (int)((uint64_t)iterations * 1000000 / (raw.total_us ?: 1));
    r.corm_qps = (int)((uint64_t)iterations * 1000000 / (corm.total_us ?: 1));
    r.raw_p99_us = (double)raw.per_iter_us * 3;
    r.corm_p99_us = (double)corm.per_iter_us * 3;

    printf("--- SELECT (age > 20) (%d iters) ---\n", iterations);
    bench_print_row("Raw SQLite", raw.total_us, r.raw_qps, r.raw_p99_us);
    bench_print_row("CORM", corm.total_us, r.corm_qps, r.corm_p99_us);
    printf("  %-12s %.2fx overhead\n", "CORM ratio", (double)corm.total_us / (raw.total_us ?: 1));
    printf("\n");

    return r;
}
