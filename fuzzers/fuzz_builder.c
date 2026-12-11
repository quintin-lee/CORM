/* fuzzers/fuzz_builder.c — fuzz entry point for the query builder & expression AST.
 * Exercises SQL generation across SQLite/MySQL/PostgreSQL dialects and
 * executes generated queries on a reusable in-memory SQLite handle.
 */

#include "corm/corm_pub.h"
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define MAX_FIELD_LEN 1024

typedef struct {
    int   id;
    char  name[256];
    char* content;
} fuzz_row_t;

static corm_field_t fuzz_fields[] = {
    {.name = "id",
     .type = CORM_INT,
     .offset = offsetof(fuzz_row_t, id),
     .size = sizeof(int),
     .flags = CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC},
    {.name = "name",
     .type = CORM_TEXT,
     .offset = offsetof(fuzz_row_t, name),
     .size = 256,
     .flags = CORM_FLAG_NOT_NULL},
    {.name = "content", .type = CORM_TEXT, .offset = offsetof(fuzz_row_t, content), .size = 0},
};

static corm_model_t fuzz_model = {
    .table_name = "test_data",
    .struct_size = sizeof(fuzz_row_t),
    .fields = fuzz_fields,
    .field_count = 3,
    .primary_key = &fuzz_fields[0],
};

static corm_t*
get_fuzz_db(void)
{
    static corm_t* db = NULL;
    if (!db) {
        corm_init();
        if (corm_open("sqlite3://:memory:", &db) == CORM_OK && db) {
            corm_raw(db,
                     "CREATE TABLE IF NOT EXISTS test_data("
                     "id INTEGER PRIMARY KEY, name TEXT, content TEXT)",
                     NULL);
        }
    }
    return db;
}

int
LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
    if (size < 2 || size > MAX_FIELD_LEN) {
        return 0;
    }

    corm_t* db = get_fuzz_db();
    if (!db) {
        return 0;
    }

    char input[MAX_FIELD_LEN + 1];
    memcpy(input, data, size);
    input[size] = '\0';

    size_t mid = size / 2;
    char   part1[MAX_FIELD_LEN + 1];
    char   part2[MAX_FIELD_LEN + 1];
    memcpy(part1, input, mid);
    part1[mid] = '\0';
    memcpy(part2, input + mid, size - mid);
    part2[size - mid] = '\0';

    corm_query_t* q = corm_query_new(db, &fuzz_model);
    if (!q) {
        return 0;
    }

    corm_query_select(q, part1);
    corm_query_where_expr(
        q,
        corm_expr_and(corm_expr_like(corm_expr_column(part1), corm_expr_text(part2)),
                      corm_expr_eq(corm_expr_column("name"), corm_expr_text(part2))));
    corm_query_order(q, part2);
    corm_query_limit(q, 10);

    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    (void)corm_build_sql(q, &sql, CORM_BACKEND_POSTGRES);
    corm_strbuf_free(&sql);

    corm_strbuf_init(&sql);
    (void)corm_build_sql(q, &sql, CORM_BACKEND_MYSQL);
    corm_strbuf_free(&sql);

    corm_result_t* res = NULL;
    (void)corm_find(q, &res);
    corm_result_release(res);
    corm_query_free(q);

    return 0;
}
