#ifndef CORM_BENCH_COMMON_H
#define CORM_BENCH_COMMON_H

#include "../include/corm/corm.h"
#include <sqlite3.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ── Benchmark record ── */

typedef struct {
    const char* name;
    int         iterations;
    uint64_t    raw_us;     /* raw SQLite time */
    uint64_t    corm_us;    /* CORM time */
    int         raw_qps;    /* raw queries/sec */
    int         corm_qps;   /* CORM queries/sec */
    double      raw_p99_us; /* p99 latency µs */
    double      corm_p99_us;
} bench_result_t;

/* ── Timing ── */

static inline uint64_t
bench_now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

static inline void
bench_print_row(const char* label, uint64_t us, int qps, double p99)
{
    printf("  %-12s %10llu us   %8d qps   p99 %.1f µs\n", label, (unsigned long long)us, qps, p99);
}

/* ── Schema ── */

#define BENCH_SCHEMA                                                                               \
    "CREATE TABLE persons ("                                                                       \
    "  id       INTEGER PRIMARY KEY AUTOINCREMENT,"                                                \
    "  name     TEXT NOT NULL,"                                                                    \
    "  age      INTEGER,"                                                                          \
    "  email    TEXT,"                                                                             \
    "  active   INTEGER DEFAULT 1,"                                                                \
    "  score    REAL DEFAULT 0.0"                                                                  \
    ")"

typedef struct {
    int    id;
    char   name[64];
    int    age;
    char   email[128];
    int    active;
    double score;
} Person;

static corm_field_t bench_person_fields[] = {
    {.name = "id",
     .type = CORM_INT,
     .offset = offsetof(Person, id),
     .size = sizeof(int),
     .flags = CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC},
    {.name = "name",
     .type = CORM_STRING,
     .offset = offsetof(Person, name),
     .size = sizeof(((Person*)0)->name),
     .flags = CORM_FLAG_NOT_NULL},
    {.name = "age", .type = CORM_INT, .offset = offsetof(Person, age), .size = sizeof(int)},
    {.name = "email",
     .type = CORM_STRING,
     .offset = offsetof(Person, email),
     .size = sizeof(((Person*)0)->email)},
    {.name = "active",
     .type = CORM_INT,
     .offset = offsetof(Person, active),
     .size = sizeof(int),
     .default_value = "1"},
    {.name = "score",
     .type = CORM_DOUBLE,
     .offset = offsetof(Person, score),
     .size = sizeof(double),
     .default_value = "0.0"},
};

static corm_model_t bench_person_model = {
    .table_name = "persons",
    .struct_size = sizeof(Person),
    .fields = bench_person_fields,
    .field_count = sizeof(bench_person_fields) / sizeof(bench_person_fields[0]),
    .primary_key = &bench_person_fields[0],
};

#endif /* CORM_BENCH_COMMON_H */
