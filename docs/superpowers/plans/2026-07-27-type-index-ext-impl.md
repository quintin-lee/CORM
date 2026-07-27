# DATETIME/JSON Types + Index Migration Implementation Plan

> **For agentic workers:** REQUIRED: Use superpowers:subagent-driven-development (if subagents available) or superpowers:executing-plans to implement this plan. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Add CORM_DATETIME and CORM_JSON types to CORM's type system, add
index management standalone API + auto-migrate index drop.

**Architecture:** Three-layer change: (1) type enum + dialect mappings +
conversion helpers + resource management; (2) per-backend binding + column
detection for the new types; (3) backend vtable hook + migration logic for
standalone and auto-migrate index management.

**Tech Stack:** C11, SQLite3/MySQL/PostgreSQL backends, CMake build.

---

## Files Changed

| File | Change Summary |
|------|----------------|
| `include/corm/types.h` | Add `CORM_DATETIME`, `CORM_JSON` to enum; declare `corm_datetime_from_iso`, `corm_datetime_to_iso` |
| `include/corm/backend.h` | Add `corm_index_info_t`; add `describe_indexes` to `corm_backend_t`; declare `corm_is_valid_identifier` |
| `src/dialect.c` | Add `CORM_DATETIME` and `CORM_JSON` cases to `corm_dialect_type_name_str` |
| `src/query.c` | Add `CORM_DATETIME`(no-op) and `CORM_JSON`(=TEXT) to `corm_param_deep_copy`/`corm_param_free` |
| `src/result.c` | Add `CORM_JSON` to `corm_result_release` free condition |
| `src/datetime.c` **NEW** | Implement `corm_datetime_from_iso`, `corm_datetime_to_iso` |
| `CMakeLists.txt` | Add `src/datetime.c` to build |
| `src/backend/sqlite3.c` | Bind `CORM_DATETIME`(ISO→text) + `CORM_JSON`(=TEXT); detect datetime/JSON columns via `sqlite3_column_decltype`; implement `describe_indexes` |
| `src/backend/mysql.c` | Same for MySQL: binding type matching → ISO; column type detection via `enum_field_types`; implement `describe_indexes` |
| `src/backend/postgres.c` | Same for PG: binding `CORM_DATETIME` (int64→ISO text), column type detection via OID; implement `describe_indexes` |
| `src/backend/backend.c` | Implement `corm_index_info_free` |
| `src/migration.c` | Add `corm_create_index`, `corm_drop_index`; enhance `corm_auto_migrate` with describe→diff→create/drop |
| `tests/test_migration.c` | Add tests for DATETIME columns, JSON columns, standalone index API, auto index drop, conversion helpers |
| `include/internal/corm_internal.h` | If needed: prototype for `corm_is_valid_identifier` check |

---

## Chunk 1: Type System Foundation

### Task 1.1: Add enum values and function declarations

**Files:** `include/corm/types.h`

- [ ] Add `CORM_DATETIME` (after `CORM_BOOL`) and `CORM_JSON` (after `CORM_DATETIME`) to `corm_field_type_t`
- [ ] Add declarations for `corm_datetime_from_iso` and `corm_datetime_to_iso` after the `corm_calloc` declaration block (line 91)

```c
extern int64_t corm_datetime_from_iso(const char *s, corm_err_t *err);
extern char *corm_datetime_to_iso(int64_t ts, char *buf, size_t bufsz);
```

- [ ] Build + LSP check to confirm no unexpected errors

### Task 1.2: Conversion helper implementation

**Create:** `src/datetime.c`
**Modify:** `CMakeLists.txt`

- [ ] Create `src/datetime.c` with:

```c
#include "corm_pub.h"
#include <time.h>
#include <string.h>

int64_t corm_datetime_from_iso(const char *s, corm_err_t *err) {
    struct tm tm = {0};
    int n = 0;
    // Parse "YYYY-MM-DDTHH:MM:SSZ" or "YYYY-MM-DD HH:MM:SS"
    int r = sscanf(s, "%d-%d-%d%*c%d:%d:%d%*c%n",
                   &tm.tm_year, &tm.tm_mon, &tm.tm_mday,
                   &tm.tm_hour, &tm.tm_min, &tm.tm_sec, &n);
    if (r < 6 || (s[n] != '\0' && s[n] != '.' && s[n] != 'Z')) {
        if (err) *err = CORM_ERR_TYPE;
        return 0;
    }
    tm.tm_year -= 1900;
    tm.tm_mon -= 1;
    tm.tm_isdst = 0;
    // Use portable timegm. On non-GLIBC, use a custom epoch conversion
    // to avoid 32-bit time_t issues. Here we use timegm for simplicity;
    // 64-bit time_t is assumed on glibc/musl.
    time_t t = timegm(&tm);
    return (int64_t)t;
}

char *corm_datetime_to_iso(int64_t ts, char *buf, size_t bufsz) {
    struct tm tm;
    time_t t = (time_t)ts;
    if (bufsz < 24) return NULL;
    gmtime_r(&t, &tm);
    strftime(buf, bufsz, "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
}
```

- [ ] Add `src/datetime.c` to `CMakeLists.txt` source list (find the `add_library` or source file list)
- [ ] Build check

### Task 1.3: Deep copy / free + result release

**Files:** `src/query.c`, `src/result.c`

- [ ] In `src/query.c` `corm_param_deep_copy()` (line 7-19):
  - Add `val->type == CORM_JSON` to the condition on line 8 (alongside `CORM_TEXT || CORM_STRING`)
  - `CORM_DATETIME` is no-op (v.i), nothing to add

- [ ] In `src/query.c` `corm_param_free()` (line 22-30):
  - Add `val->type == CORM_JSON` to the condition on line 23
  - `CORM_DATETIME` is no-op, nothing to add

- [ ] In `src/result.c` `corm_result_release()` (line 63-88):
  - Add `v->type == CORM_JSON` to the condition on line 73

- [ ] Build + LSP check

### Task 1.4: Dialect SQL type mappings

**Files:** `src/dialect.c`

- [ ] In `corm_dialect_type_name_str()`:
  - For each backend's switch, add cases:
    - `CORM_DATETIME`: SQLite→`"TEXT"`, MySQL→`"DATETIME"`, PG→`"TIMESTAMP"`
    - `CORM_JSON`: SQLite→`"TEXT"`, MySQL→`"JSON"`, PG→`"JSONB"`

- [ ] Build + LSP check

---

## Chunk 2: Backend DATETIME/JSON Support

### Task 2.1: SQLite backend — binding + column detection + index describe

**Files:** `src/backend/sqlite3.c`

#### Binding (sqlite_bind_params)

- [ ] In `sqlite_bind_params()` switch (line 30-52):
  - Add `case CORM_DATETIME:` — convert v.i to ISO string on stack, bind as text

```c
case CORM_DATETIME: {
    char iso_buf[32];
    corm_datetime_to_iso(val->v.i, iso_buf, sizeof(iso_buf));
    sqlite3_bind_text(stmt, idx, iso_buf, -1, SQLITE_TRANSIENT);
    break;
}
```

  - Add `case CORM_JSON:` — bind same as TEXT

```c
case CORM_JSON:
    sqlite3_bind_text(stmt, idx, val->v.s, -1, SQLITE_TRANSIENT);
    break;
```

#### Column type detection (sqlite_query)

- [ ] In `sqlite_query()`, after detecting `col_types[i]` from `sqlite3_column_type()` (line 193-210):
  - For columns where `sqlite3_column_type(stmt, i) == SQLITE_TEXT`:
    - Check `sqlite3_column_decltype(stmt, i)` and store `CORM_DATETIME` or `CORM_JSON` in `col_types[i]` if matching
  - Strategy: replace the `default: col_types[i] = CORM_TEXT` in the initial detection block (line 204-206) with a helper that checks decltype

```c
default: {
    const char *decl = sqlite3_column_decltype(stmt, i);
    if (decl) {
        if (strcasecmp(decl, "DATETIME") == 0 ||
            strncasecmp(decl, "TIMESTAMP", 9) == 0)
            col_types[i] = CORM_DATETIME;
        else if (strcasecmp(decl, "JSON") == 0)
            col_types[i] = CORM_JSON;
        else
            col_types[i] = CORM_TEXT;
    } else {
        col_types[i] = CORM_TEXT;
    }
    break;
}
```

  - The case for these column types in the second switch (line 216-248) already falls through to `CORM_TEXT` via `default:` — no change needed since the string is already stored as `v.s` in `CORM_TEXT` case.

- [ ] Build check

#### describe_indexes implementation

- [ ] Add `sqlite_describe_indexes()` function:

```c
static corm_err_t sqlite_describe_indexes(corm_t *db, const char *table_name,
                                           corm_index_info_t **out, int *count) {
    sqlite3 *handle = (sqlite3 *)db->conn;
    char *qtable = sqlite3_mprintf("%w", table_name);
    char sql[512];
    
    // Step 1: list all indexes for this table
    snprintf(sql, sizeof(sql), "SELECT name, \"unique\" FROM pragma_index_list('%s') "
             "WHERE name NOT LIKE 'sqlite_%%'", qtable);
    sqlite3_free(qtable);
    
    sqlite3_stmt *stmt;
    if (sqlite3_prepare_v2(handle, sql, -1, &stmt, NULL) != SQLITE_OK)
        return CORM_ERR_BACKEND;
    
    int cap = 16;
    *out = calloc((size_t)cap, sizeof(corm_index_info_t));
    if (!*out) { sqlite3_finalize(stmt); return CORM_ERR_NOMEM; }
    int n = 0;
    
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        if (n >= cap) {
            cap *= 2;
            corm_index_info_t *tmp = realloc(*out, (size_t)cap * sizeof(corm_index_info_t));
            if (!tmp) { corm_index_info_free(*out, n); *out = NULL; sqlite3_finalize(stmt); return CORM_ERR_NOMEM; }
            *out = tmp;
        }
        corm_index_info_t *info = &(*out)[n++];
        const char *idx_name = (const char *)sqlite3_column_text(stmt, 0);
        info->name = idx_name ? strdup(idx_name) : NULL;
        info->unique = sqlite3_column_int(stmt, 1);
        info->column = NULL;  // fetched in step 2
    }
    sqlite3_finalize(stmt);
    
    // Step 2: get column for each index
    for (int i = 0; i < n; i++) {
        if (!(*out)[i].name) continue;
        snprintf(sql, sizeof(sql), "SELECT name FROM pragma_index_info('%s')",
                 (*out)[i].name);
        sqlite3_prepare_v2(handle, sql, -1, &stmt, NULL);
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            const char *col = (const char *)sqlite3_column_text(stmt, 0);
            (*out)[i].column = col ? strdup(col) : NULL;
        }
        sqlite3_finalize(stmt);
    }
    
    *count = n;
    return CORM_OK;
}
```

- [ ] Add `.describe_indexes = sqlite_describe_indexes` to the `sqlite3_backend` struct (line 372-387)
- [ ] Build check

### Task 2.2: MySQL backend

**Files:** `src/backend/mysql.c`

- [ ] In `mysql_bind_params()` (or equivalent binding function): add `CORM_DATETIME` (ISO text) and `CORM_JSON` (text) cases
- [ ] In column type mapping (look for `enum_field_types` → `corm_field_type_t` mapping): add `MYSQL_TYPE_DATETIME`, `MYSQL_TYPE_TIMESTAMP` → `CORM_DATETIME`; `MYSQL_TYPE_JSON` → `CORM_JSON`
- [ ] Implement `mysql_describe_indexes`:

```c
static corm_err_t mysql_describe_indexes(corm_t *db, const char *table_name,
                                          corm_index_info_t **out, int *count) {
    // SHOW INDEX FROM `table_name`;
    // Group by Key_name, take first column, Non_unique=0 → unique=1.
    // Return allocated array via *out, *count.
}
```

- [ ] Add `.describe_indexes = mysql_describe_indexes` to backend struct
- [ ] Build check

### Task 2.3: PostgreSQL backend

**Files:** `src/backend/postgres.c`

- [ ] In `pg_bind_params()` (or equivalent): add `CORM_DATETIME` (ISO text) and `CORM_JSON` (text) cases
- [ ] In column type detection via OID: add OID 1114 (timestamp), 1184 (timestamptz) → `CORM_DATETIME`; OID 114 (json), 3802 (jsonb) → `CORM_JSON`
- [ ] Implement `pg_describe_indexes` using the `pg_catalog` query from the spec
- [ ] Add `.describe_indexes = pg_describe_indexes` to backend struct
- [ ] Build check

---

## Chunk 3: Backend Infrastructure + Index Migration

### Task 3.1: corm_index_info_t and backend vtable update

**Files:** `include/corm/backend.h`, `src/backend/backend.c`, `include/corm/types.h`

- [ ] In `include/corm/backend.h`: add `corm_index_info_t` struct (before `corm_backend_t`), declare `corm_index_info_free`
- [ ] In `include/corm/backend.h`: add `describe_indexes` to `corm_backend_t` (after `describe_table`, line 53)

```c
corm_err_t (*describe_indexes)(struct corm *db, const char *table_name,
                                corm_index_info_t **out, int *count);
```

- [ ] In `src/backend/backend.c` (or a new file if needed): implement `corm_index_info_free`

```c
void corm_index_info_free(corm_index_info_t *info, int count) {
    if (!info) return;
    for (int i = 0; i < count; i++) {
        free(info[i].name);
        free(info[i].column);
    }
    free(info);
}
```

- [ ] Ensure all backend struct initializations use `= {0}` or list all fields (check sqlite3 stub + mysql + pg backends)
- [ ] Build + LSP check

### Task 3.2: Standalone index API + auto-migrate enhancement

**Files:** `src/migration.c`, `include/corm/migration.h` (or declare in `include/corm/corm.h`)

- [ ] At top of `src/migration.c` (or a new `src/index.c`): implement `corm_create_index`

```c
corm_err_t corm_create_index(corm_t *db, const char *table,
                              const char *column, const char *name,
                              unsigned int flags) {
    // Validate identifiers
    if (!corm_is_valid_identifier(table) || !corm_is_valid_identifier(column))
        return CORM_ERR_TYPE;
    
    corm_backend_type_t bt = db->backend->type;
    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    
    // Generate name if NULL
    char name_buf[256];
    if (!name) {
        const char *prefix = (flags & CORM_FLAG_UNIQUE) ? "uidx" : "idx";
        snprintf(name_buf, sizeof(name_buf), "%s_%s_%s", prefix, table, column);
        name = name_buf;
    }
    
    const char *uq = corm_dialect_quote(bt, "");
    const char *unique_str = (flags & CORM_FLAG_UNIQUE) ? "UNIQUE " : "";
    
    corm_strbuf_appendf(&sql,
        "CREATE %sINDEX IF NOT EXISTS %s%s%s ON %s%s%s(%s%s%s)",
        unique_str, uq, name, uq, uq, table, uq, uq, column, uq);
    
    corm_err_t err = corm_exec(db, corm_strbuf_cstr(&sql));
    corm_strbuf_free(&sql);
    return err;  // Returns CORM_OK even if index exists (IF NOT EXISTS)
}
```

- [ ] Implement `corm_drop_index`:

```c
corm_err_t corm_drop_index(corm_t *db, const char *name) {
    if (!corm_is_valid_identifier(name))
        return CORM_ERR_TYPE;
    
    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    corm_strbuf_appendf(&sql, "DROP INDEX %s%s%s",
                        corm_dialect_quote(db->backend->type, ""),
                        name,
                        corm_dialect_quote(db->backend->type, ""));
    
    corm_err_t err = corm_exec(db, corm_strbuf_cstr(&sql));
    corm_strbuf_free(&sql);
    // Map "no such index" error to CORM_ERR_NOTFOUND
    if (err == CORM_ERR_BACKEND) {
        // Check if the error is "no such index" and return NOTFOUND instead
        // This is backend-specific; for portability we return NOTFOUND for
        // any backend error from DROP INDEX (callers can retry if needed).
        return CORM_ERR_NOTFOUND;
    }
    return err;
}
```

- [ ] Enhance `corm_auto_migrate()` — after the incremental column loop (line 170)
  and before the current index loop (line 174), add index management logic:

```c
/* ── Index management: describe → diff → create/drop ── */
if (db->backend->describe_indexes) {
    corm_index_info_t *existing = NULL;
    int existing_count = 0;
    corm_err_t di_err = db->backend->describe_indexes(
        db, m->table_name, &existing, &existing_count);
    
    if (di_err == CORM_OK && existing) {
        // Build expected index names set
        char expected_idxs[128][256];
        int n_expected = 0;
        int expected_unique[128] = {0};
        
        for (int j = 0; j < m->field_count; j++) {
            corm_field_t *f = &m->fields[j];
            if (!(f->flags & CORM_FLAG_INDEX))
                continue;
            const char *prefix = (f->flags & CORM_FLAG_UNIQUE) ? "uidx" : "idx";
            snprintf(expected_idxs[n_expected], sizeof(expected_idxs[0]),
                     "%s_%s_%s", prefix, m->table_name, f->name);
            expected_unique[n_expected] = !!(f->flags & CORM_FLAG_UNIQUE);
            n_expected++;
        }
        
        // Create missing indexes
        for (int j = 0; j < m->field_count; j++) {
            corm_field_t *f = &m->fields[j];
            if (!(f->flags & CORM_FLAG_INDEX))
                continue;
            
            const char *prefix = (f->flags & CORM_FLAG_UNIQUE) ? "uidx" : "idx";
            char exp_name[256];
            snprintf(exp_name, sizeof(exp_name), "%s_%s_%s",
                     prefix, m->table_name, f->name);
            
            // Check if already exists
            int found = 0;
            for (int k = 0; k < existing_count; k++) {
                if (existing[k].name &&
                    strcmp(existing[k].name, exp_name) == 0) {
                    found = 1;
                    break;
                }
            }
            if (!found) {
                corm_create_index(db, m->table_name, f->name, NULL,
                                  f->flags);
            }
        }
        
        // Drop indexes no longer in model
        for (int k = 0; k < existing_count; k++) {
            if (!existing[k].name)
                continue;
            
            // Only touch idx_/uidx_ prefixed indexes
            if (strncmp(existing[k].name, "idx_", 4) != 0 &&
                strncmp(existing[k].name, "uidx_", 5) != 0)
                continue;
            
            // Check if expected
            int found = 0;
            for (int j = 0; j < n_expected; j++) {
                if (strcmp(existing[k].name, expected_idxs[j]) == 0) {
                    found = 1;
                    break;
                }
            }
            
            if (!found) {
                corm_drop_index(db, existing[k].name);
                // Ignore error (race: another session may have dropped it)
            }
        }
    }
    
    corm_index_info_free(existing, existing_count);
} else {
    // Fallback: old-style index creation (current logic)
    // ... existing code at line 174-190 ...
}
```

- [ ] Remove the old index creation loop (line 174-190) — it's now handled in the new block
- [ ] Add declarations for `corm_create_index`, `corm_drop_index` to the appropriate header (check `include/corm/corm.h` or `include/corm/migration.h`)
- [ ] Build + LSP check

---

## Chunk 4: Verification

### Task 4.1: Compilation check

- [ ] Full build: `cmake --build build` (or whatever the build command is)
- [ ] Fix any compiler warnings (especially unhandled enum values in switch statements)

### Task 4.2: Run existing tests

- [ ] Run all existing tests to confirm no regressions
- [ ] Expected: all pass (7 tests in test_migration, plus test_core, test_pool)

### Task 4.3: Write new tests

**Files:** `tests/test_migration.c`

- [ ] Add `test_datetime_type()`:
  - Create model with `CORM_DATETIME` field
  - Auto-migrate to create table
  - Insert a row with a datetime value (int64 timestamp)
  - Read back and verify value matches

- [ ] Add `test_json_type()`:
  - Create model with `CORM_JSON` field
  - Auto-migrate to create table
  - Insert a row with a JSON string
  - Read back and verify string matches

- [ ] Add `test_create_index_api()`:
  - Create table manually
  - Call `corm_create_index(db, "test_table", "email", NULL, 0)`
  - Verify the index `idx_test_table_email` exists via `sqlite_master`

- [ ] Add `test_drop_index_api()`:
  - Create index, then drop it
  - Verify it's gone

- [ ] Add `test_auto_migrate_index_drop()`:
  - Create table with model that has `CORM_FLAG_INDEX` on a field
  - Run auto_migrate, verify index created
  - Remove the `CORM_FLAG_INDEX` flag from the model
  - Run auto_migrate again, verify index was dropped

- [ ] Add `test_datetime_conversion_helpers()`:
  - Test `corm_datetime_from_iso` with valid ISO string → correct int64
  - Test with invalid string → returns 0, sets err
  - Test `corm_datetime_to_iso` with valid int64 → correct ISO string

- [ ] Register all new tests in `main()`
- [ ] Build test binary, run, verify all pass

---

## Commit Strategy

After each Chunk completes and tests pass, commit:

1. `feat(types): add CORM_DATETIME and CORM_JSON enum values + conversion helpers`
2. `feat(core): add deep copy/free/result-release for new types + dialect mappings`
3. `feat(backend): add DATETIME/JSON support to SQLite, MySQL, PostgreSQL backends`
4. `feat(backend): add describe_indexes hook and corm_index_info_t`
5. `feat(migration): add corm_create_index, corm_drop_index, auto-migrate index diff`
6. `test(migration): add tests for DATETIME, JSON, index API, auto index drop`

---

## Verification Gate

Before claiming done:

1. `cmake --build build` → exit 0
2. `./build/test_core` → all pass
3. `./build/test_pool` → all pass  
4. `./build/test_migration` → all pass (including new tests)
5. Review code for any `switch` without new enum cases
