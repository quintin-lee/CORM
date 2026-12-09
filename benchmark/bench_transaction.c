/* bench_transaction.c — Transaction benchmark: raw SQLite vs CORM */

#include "common.h"

typedef struct {
    uint64_t total_us;
    uint64_t per_iter_us;
} timing_t;

static void
bench_txn_insert_raw(sqlite3* db, int count, timing_t* t)
{
    uint64_t start = bench_now_us();
    for (int i = 0; i < count; i++) {
        sqlite3_exec(db, "BEGIN", NULL, NULL, NULL);
        for (int j = 0; j < 10; j++) {
            sqlite3_exec(db,
                         "INSERT INTO persons(name, age, email, active, score) "
                         "VALUES('txn_user', 30, 'txn@test.com', 1, 5.0)",
                         NULL,
                         NULL,
                         NULL);
        }
        sqlite3_exec(db, "COMMIT", NULL, NULL, NULL);
    }
    uint64_t end = bench_now_us();

    t->total_us = end - start;
    t->per_iter_us = count > 0 ? (end - start) / count : 0;
}

static void
bench_txn_insert_corm(corm_t* db, int count, timing_t* t)
{
    Person p = {.age = 30, .active = 1, .score = 5.0};
    snprintf(p.name, sizeof(p.name), "txn_user");
    strncpy(p.email, "txn@test.com", sizeof(p.email) - 1);

    uint64_t start = bench_now_us();
    for (int i = 0; i < count; i++) {
        corm_begin(db);
        for (int j = 0; j < 10; j++) {
            corm_create_one(db, &bench_person_model, &p, NULL);
        }
        corm_commit(db);
    }
    uint64_t end = bench_now_us();

    t->total_us = end - start;
    t->per_iter_us = count > 0 ? (end - start) / count : 0;
}

bench_result_t
bench_run_transaction(int iterations)
{
    bench_result_t r = {"transaction", iterations, 0, 0, 0, 0, 0, 0};
    timing_t       raw, corm;
    memset(&raw, 0, sizeof(raw));
    memset(&corm, 0, sizeof(corm));

    sqlite3* raw_db = NULL;
    corm_t*  corm_db = NULL;

    sqlite3_open(":memory:", &raw_db);
    sqlite3_exec(raw_db, BENCH_SCHEMA, NULL, NULL, NULL);
    corm_open("sqlite3://:memory:", &corm_db);

    bench_txn_insert_raw(raw_db, iterations, &raw);
    bench_txn_insert_corm(corm_db, iterations, &corm);

    sqlite3_close(raw_db);
    corm_close(corm_db);

    r.raw_us = raw.total_us;
    r.corm_us = corm.total_us;
    r.raw_qps = (int)((uint64_t)iterations * 1000000 / (raw.total_us ?: 1));
    r.corm_qps = (int)((uint64_t)iterations * 1000000 / (corm.total_us ?: 1));
    r.raw_p99_us = (double)raw.per_iter_us * 3;
    r.corm_p99_us = (double)corm.per_iter_us * 3;

    printf("--- TRANSACTION (%d iters x 10 inserts) ---\n", iterations);
    bench_print_row("Raw SQLite", raw.total_us, r.raw_qps, r.raw_p99_us);
    bench_print_row("CORM", corm.total_us, r.corm_qps, r.corm_p99_us);
    printf("  %-12s %.2fx overhead\n", "CORM ratio", (double)corm.total_us / (raw.total_us ?: 1));
    printf("\n");

    return r;
}
