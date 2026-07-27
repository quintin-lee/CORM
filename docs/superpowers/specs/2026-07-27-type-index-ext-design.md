# Type System Extension (DATETIME/JSON) + Index Migration

## Overview

Extend the CORM type system with DATETIME and JSON types, and enhance the
migration system with standalone index management APIs and automatic index
drop in `corm_auto_migrate()`.

---

## 1. DATETIME Type

### Enum

```c
typedef enum {
  CORM_INT,     // (existing)
  // ...
  CORM_BOOL,    // (existing)
  CORM_DATETIME,// <-- new: stored as int64 Unix epoch seconds
  CORM_JSON,    // <-- new: stored as text string (char *)
} corm_field_type_t;
```

### Value Representation

- `corm_value_t.v.i` (int64) holds Unix epoch seconds.
- No new union member needed.
- `corm_value_t.type` discriminates from `CORM_INT`/`CORM_INT64`.

### Deep Copy / Free

`CORM_DATETIME` uses `v.i` → no deep copy or free needed.

### SQL Type Mapping (`corm_dialect_type_name_str`)

| Backend  | SQL Type    |
|----------|-------------|
| SQLite   | `TEXT`      |
| MySQL    | `DATETIME`  |
| Postgres | `TIMESTAMP` |

### Parameter Binding (Backend → SQL)

Each backend converts `v.i` (int64 epoch) → ISO 8601 string → passes as text:

```c
// In switch (val->type) add case CORM_DATETIME:
char iso_buf[32];
time_t t = (time_t)val->v.i;
struct tm tm;
gmtime_r(&t, &tm);
strftime(iso_buf, sizeof(iso_buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
// then pass iso_buf as text param (same path as TEXT)
```

### Result Reading (SQL → Backend)

Backends detect datetime/timestamp columns and convert to int64 epoch:

- **SQLite**: `sqlite3_column_type()` returns `SQLITE_TEXT` for `TEXT/DATETIME`
  → need to detect column affinity → parse ISO string → `v.i`.
  Strategy: store `CORM_DATETIME` in `col_types` when the column declaration
  type matches `DATETIME`/`TIMESTAMP` (via `sqlite3_column_decltype()`).

- **MySQL**: `MYSQL_TYPE_DATETIME`, `MYSQL_TYPE_TIMESTAMP` → parse ISO string
  in `mysql_field_to_corm_type()`.

- **PostgreSQL**: OID 1114 (timestamp), 1184 (timestamptz) → parse ISO string.

```c
// Shared parse helper (see canonical signature in Conversion Helpers)
int64 corm_datetime_from_iso(const char *s, corm_err_t *err);
```

### Conversion Helpers

```c
// ISO 8601 → int64. Returns 0 on parse failure and sets *err to CORM_ERR_TYPE.
// Pass err=NULL if parse errors are not actionable.
int64 corm_datetime_from_iso(const char *s, corm_err_t *err);

// int64 → ISO 8601 (buf must be at least 24 bytes), returns buf.
// Returns NULL if ts is outside representable range.
char *corm_datetime_to_iso(int64 ts, char *buf, size_t bufsz);
```

Declared in `types.h`, implemented in `src/corm.c` or a new `src/datetime.c`.
Note: `gmtime_r` consumes `time_t`. On 32-bit platforms where `time_t` is 32-bit,
values beyond year 2038 overflow. The implementation should use a portable
epoch-to-calendar conversion that works directly with `int64`.

---

## 2. JSON Type

### Enum

`CORM_JSON` added to `corm_field_type_t` (shown above).

### Value Representation

- `corm_value_t.v.s` (char *), identical to `TEXT`.
- SQL value is passed as a text string in all backends.

### Deep Copy / Free

Same path as `CORM_TEXT`/`CORM_STRING` — `corm_param_deep_copy()`
and `corm_param_free()` already handle `v.s`.

### SQL Type Mapping

| Backend  | SQL Type |
|----------|----------|
| SQLite   | `TEXT`   |
| MySQL    | `JSON`   |
| Postgres | `JSONB`  |

### Parameter Binding

Exactly the same as `CORM_TEXT` — pass the string directly.

### Result Reading

- **SQLite**: `sqlite3_column_decltype()` → `"JSON"` → store as `CORM_JSON`.
- **MySQL**: `MYSQL_TYPE_JSON` (MySQL 5.7+) → `CORM_JSON`.
- **PostgreSQL**: OID 114 (JSON), 3802 (JSONB) → `CORM_JSON`.

### Validation (deferred)

No JSON schema validation at the library level. The database engine
rejects invalid JSON when the column is `JSON`/`JSONB` type.

---

## 3. Index Migration

### Current State

`corm_auto_migrate()` creates `CREATE INDEX IF NOT EXISTS idx_{tbl}_{col}`
for each `CORM_FLAG_INDEX` field. No drop logic exists. No standalone API.

### New: `corm_index_info_t`

```c
typedef struct {
  char *name;       // Index name (e.g. "idx_users_email")
  char *column;     // Column the index is on (single-column assumption)
  int unique;       // 1 if UNIQUE index, 0 otherwise
} corm_index_info_t;

// Free an array of index info returned by describe_indexes.
// The caller always owns the array and must call this when done.
void corm_index_info_free(corm_index_info_t *info, int count);
```

### New Backend Hook: `describe_indexes`

Add to `corm_backend_t` (at end, preserving ABI for existing callers):

```c
corm_err_t (*describe_indexes)(struct corm *db, const char *table_name,
                                corm_index_info_t **out, int *count);
```

#### SQLite Implementation

```sql
-- Step 1: list indexes
SELECT name, unique FROM pragma_index_list('<table>')
WHERE name NOT LIKE 'sqlite_%';

-- Step 2: for each index, get column
SELECT name FROM pragma_index_info('<index>');
```

#### MySQL Implementation

```sql
SHOW INDEX FROM `<table>`;
-- Returns: Key_name, Column_name, Non_unique (0 = unique)
-- Group by Key_name, take first column per index.
```

#### PostgreSQL Implementation

```sql
-- Use pg_catalog queries instead of parsing indexdef text:
-- DISTINCT ON ensures one row per index (first column).
-- a.attnum > 0 filters out dropped columns (indkey contains 0 for dropped cols).
SELECT DISTINCT ON (i.relname)
       i.relname AS index_name,
       a.attname AS column_name,
       ix.indisunique AS unique
FROM pg_class t
JOIN pg_index ix ON t.oid = ix.indrelid
JOIN pg_class i ON i.oid = ix.indexrelid
JOIN pg_attribute a ON a.attrelid = t.oid
                    AND a.attnum = ANY(ix.indkey)
WHERE t.relname = '<table>'
  AND i.relname NOT LIKE 'pg_%'
  AND i.relname NOT LIKE 'sqlite_%'
  AND a.attnum > 0
ORDER BY i.relname, a.attnum;
```

### Standalone API

```c
// Create an index. If name is NULL, auto-generate "{prefix}_{table}_{column}"
// where prefix is "uidx" if CORM_FLAG_UNIQUE is set, otherwise "idx".
// table/column are validated as safe SQL identifiers before use.
// flags: bitmask — CORM_FLAG_UNIQUE for UNIQUE index.
// Returns CORM_OK if the index already exists (idempotent across backends).
corm_err_t corm_create_index(corm_t *db, const char *table,
                              const char *column, const char *name,
                              unsigned int flags);

// Drop an index by name. Returns CORM_ERR_NOTFOUND if the index does not exist.
corm_err_t corm_drop_index(corm_t *db, const char *name);
```

### Auto-Migrate Enhancement

In `corm_auto_migrate()`, after creating/altering columns and before
creating new indexes:

1. Guard: if `db->backend->describe_indexes` is NULL (backend vtable slot
   not populated → old compiled backend), skip all index management for
   this table and continue.
2. Call `db->backend->describe_indexes(db, table_name, &existing, &n)`.
   - If `describe_indexes` fails (e.g. table doesn't exist yet, permissions
     error), skip index management for this table and continue — do not
     abort the entire migration. Indexes will be reconciled on the next
     migration run.
3. Build a set of expected index names from the table's model fields:
   - For each field with `CORM_FLAG_INDEX`:
     - If field also has `CORM_FLAG_UNIQUE`:
       expected name = `uidx_{table}_{field_name}`
       SQL = `CREATE UNIQUE INDEX ...`
     - Else:
       expected name = `idx_{table}_{field_name}`
       SQL = `CREATE INDEX ...`
   - If expected name already exists (by matching Name against the
     `existing` array from step 2) → skip (already created).
   - If expected name does not exist → execute the SQL.
4. For each existing index with the `idx_` or `uidx_` naming convention:
   - If the index name matches an expected name from step 3 → keep.
   - If unmatched → `DROP INDEX` (the field was removed or the flag
     was cleared).
   - Skip indexes that don't match the naming convention (user-managed).

### Index Naming Convention

Auto-managed indexes:
- Regular index: `idx_{table}_{column}`
- Unique index: `uidx_{table}_{column}`

Identifiers (table, column) are validated via `corm_is_valid_identifier()` to
prevent SQL injection in auto-generated names.

User-created indexes via `corm_create_index(name=...)` with a custom name
are never auto-dropped by `corm_auto_migrate()`.

### Notes

- The `describe_indexes` → diff → CREATE/DROP sequence in `corm_auto_migrate()`
  is not transactional. Concurrent sessions creating indexes between the
  describe and execute phases may cause `DROP INDEX` to fail on a name that
  no longer exists (harmless, next migration run reconciles) or a `CREATE
  INDEX` on an already-existing index (IF NOT EXISTS handles this on most
  backends).

---

## 4. File Change Summary

| File | Changes |
|------|---------|
| `include/corm/types.h` | Add `CORM_DATETIME`, `CORM_JSON` to enum; add `corm_datetime_from_iso`, `corm_datetime_to_iso` declarations |
| `include/corm/backend.h` | Add `corm_index_info_t`; add `describe_indexes` to `corm_backend_t` |
| `src/dialect.c` | Add DATETIME and JSON type→SQL mappings |
| `src/backend/sqlite3.c` | Bind `CORM_DATETIME`; detect datetime/JSON columns; implement `describe_indexes` |
| `src/backend/mysql.c` | Bind `CORM_DATETIME`; map `MYSQL_TYPE_DATETIME`/`MYSQL_TYPE_TIMESTAMP`/`MYSQL_TYPE_JSON`; implement `describe_indexes` |
| `src/backend/postgres.c` | Bind `CORM_DATETIME`; map OID 1114/1184/114/3802; implement `describe_indexes` |
| `src/query.c` | Add `CORM_DATETIME`/`CORM_JSON` to `corm_param_deep_copy`, `corm_param_free` |
| `src/result.c` / `corm.c` | Add `CORM_DATETIME`/`CORM_JSON` to result release if needed |
| `src/migration.c` | Add `corm_create_index`, `corm_drop_index`; enhance `corm_auto_migrate` with index diff |
| `src/backend/backend.c` | Implement `corm_index_info_free` |
| `tests/test_migration.c` | Add tests for: DATETIME columns, JSON columns, standalone index API, auto index drop |
| `CMakeLists.txt` / `corm.pc.in` | No changes expected |

---

## 5. Backward Compatibility

- New enum values at the end → no ABI break for switch statements that have
  `default:` cases.
- `corm_backend_t` vtable: new pointer added at the end → the vtable struct
  **must be explicitly zero-initialized** (e.g. `= {0}` or `memset(&vtab, 0,
  sizeof(vtab))`), so that old backends compiled without the new slot will
  have a NULL function pointer at that offset. Callers in migration code
  check for NULL before dereferencing the new hook.
- Old serialized data / databases: DATETIME columns in existing SQLite DBs
  are stored as TEXT strings → `corm_datetime_from_iso()` parses them correctly.

---

## 6. Future Considerations

- Add `corm_value_t` helper: `corm_value_datetime(corm_value_t *v)` returns int64.
- Could add `CORM_DATE` and `CORM_TIME` types if needed (deferred).
- JSON path queries (`->`, `->>`) — deferred to query builder enhancement.
