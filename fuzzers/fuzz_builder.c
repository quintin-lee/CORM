/* fuzzers/fuzz_builder.c — fuzz entry point for the query builder API.
 * Uses a tiny in-memory SQLite instance to exercise query generation
 * with randomized inputs. The goal is to detect buffer overflows,
 * assertion failures, or crashes when extremely long strings or
 * malformed input reach the builder.
 */

#include "corm_pub.h"
#include <sqlite3.h>
#include <stddef.h>
#include <string.h>

#define MAX_FIELD_LEN 2048

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  if (size == 0)
    return 0;
  size_t safe_size = (size > MAX_FIELD_LEN) ? MAX_FIELD_LEN : size;

  sqlite3 *handle = NULL;
  if (sqlite3_open(":memory:", &handle) != SQLITE_OK)
    return 0;

  corm_init();

  corm_t *db = NULL;
  const char *dsn = "sqlite3://:memory:";
  if (corm_open(dsn, &db) != CORM_OK) {
    sqlite3_close(handle);
    return 0;
  }

  const char *create = "CREATE TABLE IF NOT EXISTS test_data(id INTEGER "
                       "PRIMARY KEY, name TEXT, content TEXT)";
  corm_raw(db, create, NULL);

  char where_buf[MAX_FIELD_LEN];
  strncpy(where_buf, (const char *)data, safe_size);
  where_buf[safe_size] = '\0';

  corm_query_t *q = corm_query_new(db, NULL);
  if (!q) {
    corm_close(db);
    sqlite3_close(handle);
    return 0;
  }

  corm_query_select(q, "id, name, content");
  corm_query_where(q, "name = ?", (corm_value_t){.s = where_buf});
  corm_query_order(q, "id DESC");

  corm_result_t *res = NULL;
  corm_find(q, &res);

  if (res)
    corm_result_release(res);
  corm_query_free(q);
  corm_close(db);
  sqlite3_close(handle);

  return 0;
}
