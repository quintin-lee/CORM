/* fuzzers/fuzz_builder.c — fuzz entry point for the query builder API.
 * Uses a tiny in-memory SQLite instance to exercise query generation
 * with randomized inputs. The goal is to detect buffer overflows,
 * assertion failures, or crashes when extremely long strings or
 * malformed input reach the builder.
 */

#include "corm/corm_pub.h"
#include <sqlite3.h>
#include <stddef.h>
#include <string.h>

#define MAX_FIELD_LEN 2048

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

int
LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
    if (size == 0) {
        return 0;
    }
    size_t safe_size = (size > MAX_FIELD_LEN) ? MAX_FIELD_LEN : size;

    sqlite3* handle = NULL;
    if (sqlite3_open(":memory:", &handle) != SQLITE_OK) {
        return 0;
    }

    corm_init();

    corm_t*     db = NULL;
    const char* dsn = "sqlite3://:memory:";
    if (corm_open(dsn, &db) != CORM_OK) {
        sqlite3_close(handle);
        return 0;
    }

    const char* create = "CREATE TABLE IF NOT EXISTS test_data(id INTEGER "
                         "PRIMARY KEY, name TEXT, content TEXT)";
    corm_raw(db, create, NULL);

    char where_buf[MAX_FIELD_LEN + 1];
    strncpy(where_buf, (const char*)data, safe_size);
    where_buf[safe_size] = '\0';

    corm_query_t* q = corm_query_new(db, &fuzz_model);
    if (!q) {
        corm_close(db);
        sqlite3_close(handle);
        return 0;
    }

    corm_query_select(q, "id, name, content");
    corm_query_where(q, "name = ?");
    corm_query_bind(q, (corm_value_t){.type = CORM_TEXT, .v.s = where_buf});
    corm_query_order(q, "id DESC");

    corm_result_t* res = NULL;
    corm_find(q, &res);

    if (res) {
        corm_result_release(res);
    }
    corm_query_free(q);
    corm_close(db);
    sqlite3_close(handle);

    return 0;
}
