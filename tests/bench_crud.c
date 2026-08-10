/* bench_crud.c — Performance benchmark: CORM vs raw API */

#include "corm/corm.h"
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static uint64_t
get_time_us()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000 + (uint64_t)ts.tv_nsec / 1000;
}

typedef struct {
    int  id;
    char name[64];
    int  age;
} Person;

int
main(void)
{
    sqlite3*  raw_db = NULL;
    corm_t*   corm_db = NULL;
    const int iterations = 5000;
    const int batch_size = 100;

    /* Open raw SQLite DB */
    if (sqlite3_open(":memory:", &raw_db)) {
        fprintf(stderr, "Failed to open raw DB\n");
        return 1;
    }

    /* Create table */
    sqlite3_exec(raw_db,
                 "CREATE TABLE persons(id INTEGER PRIMARY KEY AUTOINCREMENT, "
                 "name TEXT, age INTEGER);",
                 NULL,
                 NULL,
                 NULL);

    /* Open CORM DB */
    if (corm_open("sqlite3://:memory:", &corm_db) != CORM_OK) {
        fprintf(stderr, "Failed to open CORM DB\n");
        sqlite3_close(raw_db);
        return 1;
    }

    /* Setup CORM model */
    static corm_field_t person_fields[] = {
        CORM_FIELD(Person, id, CORM_INT, CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC, NULL),
        CORM_FIELD(Person, name, CORM_STRING, CORM_FLAG_NOT_NULL, NULL),
        CORM_FIELD(Person, age, CORM_INT, 0, NULL),
    };
    static corm_model_t person_model = {
        .table_name = "persons",
        .struct_size = sizeof(Person),
        .fields = person_fields,
        .field_count = 3,
        .primary_key = &person_fields[0],
    };
    corm_register_model(corm_db, &person_model);

    printf("Benchmarking %d iterations\n", iterations);
    printf("=============================\n");

    /* ---- BENCHMARK INSERT ---- */
    printf("\n--- INSERT ---\n");
    Person p = {.age = 30};

    /* Raw SQLite insert */
    sqlite3_stmt* stmt;
    const char*   insert_sql = "INSERT INTO persons(name, age) VALUES(?, ?)";
    sqlite3_prepare_v2(raw_db, insert_sql, -1, &stmt, NULL);
    uint64_t start = get_time_us();
    for (int i = 0; i < iterations; ++i) {
        snprintf(p.name, sizeof(p.name), "user_%d", i);
        sqlite3_bind_text(stmt, 1, p.name, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(stmt, 2, p.age);
        sqlite3_step(stmt);
        sqlite3_reset(stmt);
    }
    sqlite3_finalize(stmt);
    uint64_t raw_insert_time = get_time_us() - start;
    printf("Raw SQLite : %lu us\n", raw_insert_time);

    /* CORM insert */
    start = get_time_us();
    for (int i = 0; i < iterations; ++i) {
        p.id = 0;
        snprintf(p.name, sizeof(p.name), "user_%d", i);
        corm_create_one(corm_db, &person_model, &p, NULL);
    }
    uint64_t corm_insert_time = get_time_us() - start;
    printf("CORM       : %lu us (%.2fx overhead)\n",
           corm_insert_time,
           (double)corm_insert_time / raw_insert_time);

    /* ---- BENCHMARK SELECT (COUNT) ---- */
    printf("\n--- SELECT COUNT ---\n");
    sqlite3_stmt* select_stmt;
    const char*   select_sql = "SELECT COUNT(*) FROM persons";
    sqlite3_prepare_v2(raw_db, select_sql, -1, &select_stmt, NULL);
    start = get_time_us();
    for (int i = 0; i < iterations; ++i) {
        while (sqlite3_step(select_stmt) == SQLITE_ROW) {
            /* ignore count */
        }
        sqlite3_reset(select_stmt);
    }
    sqlite3_finalize(select_stmt);
    uint64_t raw_select_time = get_time_us() - start;
    printf("Raw SQLite : %lu us\n", raw_select_time);

    start = get_time_us();
    corm_query_t* q = corm_query_new(corm_db, &person_model);
    for (int i = 0; i < iterations; ++i) {
        corm_query_count(q, NULL);
    }
    corm_query_free(q);
    uint64_t corm_select_time = get_time_us() - start;
    printf("CORM       : %lu us (%.2fx overhead)\n",
           corm_select_time,
           (double)corm_select_time / raw_select_time);

    /* Cleanup */
    corm_close(corm_db);
    sqlite3_close(raw_db);

    printf("\nAll benchmarks completed.\n");
    return 0;
}