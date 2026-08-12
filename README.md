# CORM — C Database Adapter

A lightweight, GORM-inspired ORM/query builder for C with multi-backend support (SQLite3, MySQL, PostgreSQL).

## Features

- **Multi-backend**: SQLite3, MySQL, PostgreSQL via vtable dispatch with distributed advisory locking (`pg_advisory_lock`, `GET_LOCK`)
- **Auto-migration**: Create tables and missing columns from model definitions via dynamic buffer SQL generation with parameterized tracking queries
- **Index Management**: Explicit index creation (`corm_create_index`), deletion (`corm_drop_index`), schema introspection (`corm_describe_indexes`), and auto-migration (`corm_auto_migrate_indexes`)
- **Query builder**: Fluent API for SELECT/INSERT/UPDATE/DELETE with SQL injection prevention, aggregate functions (SUM, AVG, MIN, MAX), and set expressions
- **Model hooks**: Before/after callbacks for Create/Update/Delete/Find operations
- **Soft delete**: Mark rows as deleted without physical removal, auto-filtered on queries
- **Connection pool**: High-performance connection reuse with lock granularity optimization (I/O executed outside mutex), idle timeout reclamation, and leak-free node management
- **Prepared statement cache**: Thread-safe O(1) hash + LRU cache with configurable capacity and mutex protection (with PostgreSQL `PQprepare` support)
- **Type-safe records**: Field offsets computed at compile time, automatic value mapping via `corm_value_t` tagged union (supporting DATETIME and JSON)
- **Transaction support**: BEGIN/COMMIT/ROLLBACK + named savepoints and transaction closure helpers (`corm_transaction`)
- **Contiguous Result Allocation**: Efficient single-block memory layout (`_data_block`) reducing N row heap allocations to 1
- **Result iterator**: Forward-only cursor with typed accessors and reference counting
- **Relation Preload**: Eager loading for `BELONGS_TO`, `HAS_ONE`, and `HAS_MANY` relations using batch `IN`-clause queries
- **Automatic Batch Sharding**: `corm_create_batch` and fast-path `corm_delete_batch` capping batch sizes based on database parameter limits (SQLite: 900, PostgreSQL: 10000, MySQL: 65535)
- **Dialect-aware**: Identifier quoting, placeholder format, quote-aware placeholder parsing, type mapping, LIMIT/OFFSET per backend
- **Pluggable logger**: Intercept all SQL execution with timing, error codes, and log levels
- **Static linking & C++ Compatibility**: Backend registration via constructor or explicit calls, with full C++ `extern "C"` header guards and optional shared library build (`BUILD_SHARED_LIBS=ON`)
- **Format-at-build**: `clang-format` runs automatically on every source file before compilation

## Project Structure

```
crom/
├── CMakeLists.txt              # Build configuration
├── .clang-format               # Code formatting standard (LLVM style)
├── .clang-tidy                 # Static analysis configuration
├── include/corm/               # Modular public headers
│   ├── corm.h                  # Aggregate header (includes all below)
│   ├── types.h                 # Error codes, corm_value_t tagged union
│   ├── model.h                 # Model/field definitions, CORM_FIELD macro
│   ├── query.h                 # Query builder API
│   ├── result.h                # Result set iteration & typed accessors
│   ├── config.h                # Connection configuration struct
│   ├── backend.h               # Backend vtable type & index introspection
│   └── pool.h                  # Connection pool API
├── src/                        # Implementation
│   ├── corm.c                  # Core: DSN parsing, open/close/tx/exec/raw/raw_params
│   ├── model.c                 # Model registry & field value helpers
│   ├── query.c                 # Query builder state management
│   ├── query_exec.c            # Query execution, relation preloading, aggregates
│   ├── query_batch.c           # Batch operations (corm_create_batch, update_batch, delete_batch)
│   ├── builder.c               # SQL generation & quote-aware placeholder scanner
│   ├── dialect.c               # Backend-specific SQL fragments
│   ├── migration.c             # Auto-migration (CREATE TABLE & INDEX)
│   ├── migrator.c              # Schema migrations with advisory locking
│   ├── result.c                # Result set single-block memory management
│   ├── internal/               # Internal implementation details
│   │   ├── corm_internal.h     # struct corm definition, registry type
│   │   ├── strbuf.h            # Dynamic string buffer
│   │   ├── hash.h              # String-keyed hash table (djb2 + dynamic rehash)
│   │   ├── pool.c / pool.h     # Connection pool internals
│   │   └── stmt_cache.c / .h   # O(1) hash + LRU prepared statement cache
│   └── backend/                # Database drivers
│       ├── backend.c           # Registry
│       ├── sqlite3.c           # SQLite3 driver
│       ├── mysql.c             # MySQL driver (prepared statements & advisory locks)
│       └── postgres.c          # PostgreSQL driver (PQexecParams, PQprepare & advisory locks)
├── fuzzers/                    # LLVM fuzzer targets (fuzz_builder, fuzz_dialect)
├── tests/                      # 17 CTest suites + benchmarks & integration tests
├── examples/                   # Usage examples (basic.c, sqlite_full.c, mysql_example.c, postgres_example.c)
└── docs/                       # Architecture, Driver Guide, RFCs & design specifications
    ├── ARCHITECTURE.md         # Internal architecture & design details
    ├── BACKEND_DRIVER_GUIDE.md # Custom database backend driver implementation guide
    ├── CONTRIBUTING.md         # Contribution guidelines
    └── rfcs/                   # Request for Comments — design docs
        ├── README.md           # RFC process & lifecycle
        ├── 0000-template.md    # RFC template
        ├── 0001-memory-arena.md # Arena/pool/slab allocators
        ├── 0002-expression-tree.md # Expression AST for queries
        └── 0003-schema-metadata.md # JSON/proto/OpenAPI serialization
```

## Quick Start

### Build

```bash
mkdir build && cd build
cmake .. -DCMAKE_BUILD_TYPE=Release
make -j$(nproc)
ctest
```

### Minimal Example

```c
#include <corm/corm.h>

typedef struct {
    int id;
    char name[256];
} User;

static corm_field_t user_fields[] = {
    CORM_FIELD(User, id,   CORM_INT,    CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC, NULL),
    CORM_FIELD(User, name, CORM_STRING, CORM_FLAG_NOT_NULL, NULL),
};

static corm_model_t user_model = {
    .table_name  = "users",
    .struct_size = sizeof(User),
    .fields      = user_fields,
    .field_count = 2,
    .primary_key = &user_fields[0],
};

int main(void) {
    corm_t *db;
    corm_open("sqlite3://:memory:", &db);

    corm_register_model(db, &user_model);
    corm_model_t *models[] = { &user_model };
    corm_auto_migrate(db, models, 1);

    User u = { .name = "Alice" };
    corm_create_one(db, &user_model, &u, NULL);

    corm_close(db);
    return 0;
}
```

## DSN Format

```
<backend>://<path>
```

| Backend | Example DSN | Notes |
|---------|------------|-------|
| SQLite3 | `sqlite3://:memory:` | `:memory:` for in-memory DB |
| SQLite3 | `sqlite3:///path/to/db.sqlite` | File path |
| MySQL | `mysql://user:pass@host:3306/dbname` | Connection string |
| PostgreSQL | `postgres://user:pass@host:5432/dbname` | Connection string |

Supported scheme prefixes: `sqlite3://`, `sqlite://`, `mysql://`, `postgres://`, `postgresql://`.

## API Reference

### Connection

| Function | Description |
|---|---|
| `corm_open(dsn, &db)` | Open with default config |
| `corm_open_with_config(dsn, config, &db)` | Open with custom config |
| `corm_close(db)` | Close connection |
| `corm_ping(db)` | Health check |
| `corm_get_backend(db)` | Return backend type enum |

### Raw Execution

| Function | Description |
|---|---|
| `corm_exec(db, sql)` | Execute raw SQL (no result set) |
| `corm_exec_params(db, sql, params, n)` | Execute raw SQL with bound parameters |
| `corm_raw(db, sql, &result)` | Execute query, get result set |
| `corm_raw_params(db, sql, params, n, &result)` | Execute query with bound parameters, get result set |

### Transactions

| Function | Description |
|---|---|
| `corm_begin(db)` | Begin transaction |
| `corm_commit(db)` | Commit transaction |
| `corm_rollback(db)` | Rollback transaction |
| `corm_transaction(db, fn, arg)` | Execute closure within auto transaction (BEGIN -> fn -> COMMIT/ROLLBACK) |
| `corm_savepoint(db, name)` | Create named savepoint |
| `corm_rollback_to(db, name)` | Rollback to savepoint |
| `corm_release_savepoint(db, name)` | Release savepoint |

### Logger

| Function | Description |
|---|---|
| `corm_set_logger(db, fn, user_data)` | Install logger callback |

Logger callback signature: `void (*)(void *user_data, corm_log_level_t level, const char *sql, int64_t elapsed_us, corm_err_t err)`.

### Memory Management & RAII

| Function / Macro | Description |
|---|---|
| `corm_set_allocator(malloc, realloc, free, strdup)` | Register custom memory hooks (e.g. jemalloc/tcmalloc) |
| `CORM_AUTO_QUERY` | GCC/Clang RAII auto-cleanup macro for `corm_query_t*` |
| `CORM_AUTO_RESULT` | GCC/Clang RAII auto-cleanup macro for `corm_result_t*` |

### Migration & Index Management

| Function | Description |
|---|---|
| `corm_auto_migrate(db, models[], count)` | Auto-create tables and missing columns from model definitions |
| `corm_create_index(db, table, col, name, flags)` | Create index on table column (`IF NOT EXISTS`) |
| `corm_drop_index(db, name)` | Drop index by name |
| `corm_describe_indexes(db, table, &out, &count)` | Introspect existing database indexes for table |
| `corm_auto_migrate_indexes(db, models[], count)` | Automatically diff model `CORM_FLAG_INDEX` flags against database and sync indexes |
| `corm_index_info_free(info, count)` | Free array of index descriptors returned by `describe_indexes` |

### Query Builder

**Construction / lifecycle:**

| Function | Description |
|---|---|
| `corm_query_new(db, model)` | Create new query for a model |
| `corm_query_free(q)` | Free query resources |
| `corm_query_reset(q)` | Reset query state for reuse |

**Clause builders:**

| Function | Description |
|---|---|
| `corm_query_select(q, cols)` | SELECT columns |
| `corm_query_where(q, cond)` | WHERE condition |
| `corm_query_or_where(q, cond)` | OR WHERE condition |
| `corm_query_where_in(q, col, vals, n)` | WHERE col IN (...) |
| `corm_query_where_between(q, col, a, b)` | WHERE col BETWEEN a AND b |
| `corm_query_where_null(q, col)` | WHERE col IS NULL |
| `corm_query_where_not_null(q, col)` | WHERE col IS NOT NULL |
| `corm_query_join(q, join_type, table, on)` | JOIN clause |
| `corm_query_order(q, expr)` | ORDER BY clause |
| `corm_query_group(q, expr)` | GROUP BY clause |
| `corm_query_having(q, cond)` | HAVING condition |
| `corm_query_limit(q, n)` | LIMIT |
| `corm_query_offset(q, n)` | OFFSET |
| `corm_query_distinct(q)` | SELECT DISTINCT |
| `corm_query_count(q, &count)` | Execute SELECT COUNT(*) query |
| `corm_query_sum(q, field, &out)` | `SELECT SUM(field)` → double output |
| `corm_query_avg(q, field, &out)` | `SELECT AVG(field)` → double output |
| `corm_query_min(q, field, &out)` | `SELECT MIN(field)` → int64 output |
| `corm_query_max(q, field, &out)` | `SELECT MAX(field)` → int64 output |
| `corm_query_set(q, field, val)` | SET field = ? (for UPDATE) |
| `corm_query_set_raw(q, expr)` | SET expression (raw, no quoting) |
| `corm_query_set_expr(q, field, expr)` | `SET field = expr` where expr is SQL literal/expression (e.g., `"views + 1"`) |
| `corm_query_bind(q, val)` | Bind a parameter value (corm_value_t) |
| `corm_query_unscoped(q)` | Disable soft-delete filter |
| `corm_query_preload(q, relation)` | Register relation for eager preloading (`BELONGS_TO`, `HAS_ONE`, `HAS_MANY`) |

**Execution:**

| Function | Description |
|---|---|
| `corm_find(q, &result)` | Execute SELECT, get result set |
| `corm_first(q, record)` | Fetch first row into struct |
| `corm_create(q, record, &id)` | INSERT |
| `corm_update(q, &affected)` | UPDATE (returns rows affected) |
| `corm_delete(q, &affected)` | DELETE (returns rows affected) |
| `corm_create_batch(db, model, records, count)` | Batch INSERT (auto-sharded based on backend parameter limits) |
| `corm_update_batch(db, model, records, count, &affected)` | Batch UPDATE by primary key |
| `corm_delete_batch(db, model, records, count, &affected)` | Batch DELETE (or soft delete) by primary key |

Batch functions (`corm_create_batch`, `corm_update_batch`, `corm_delete_batch`) each process records inside a transaction, updating or deleting by primary key. `corm_create_batch` automatically shards operations into chunks if total placeholders exceed backend maximum parameter limits (SQLite: 900, PostgreSQL: 10000, MySQL: 65535). `corm_delete_batch` detects `CORM_FLAG_SOFT_DELETE` and issues an UPDATE instead.

> [!WARNING]
> **SQL Injection Safety Warning**: Always use parameterized binding (`corm_query_where`, `corm_query_set`, `corm_exec_params`, `corm_raw_params`) when interpolating user data.
> Raw SQL helper APIs (`corm_query_set_expr`, `corm_query_set_raw`, `corm_query_join`, `corm_exec`, `corm_raw`) append strings directly into generated SQL statements without quoting. Never pass unsanitized user input into these raw functions.

> [!NOTE]
> **MySQL DDL Transaction Behavior**: In MySQL, DDL statements (`CREATE TABLE`, `ALTER TABLE`, `DROP TABLE`) cause an implicit transaction commit. Schema migrations performed via `corm_auto_migrate` or `corm_migrator_up` on MySQL cannot roll back structural DDL changes if a subsequent step fails.

### High-Level Convenience

| Function | Description |
|---|---|
| `corm_create_one(db, model, record, &id)` | Insert one record |
| `corm_find_all(db, model, where, records, &count)` | Find all matching rows |

### Result Set Accessors

| Function | Description |
|---|---|
| `corm_result_next(r)` | Advance to next row |
| `corm_result_reset(r)` | Reset to before first row |
| `corm_result_row_count(r)` | Number of rows |
| `corm_result_col_count(r)` | Number of columns |
| `corm_result_col_name(r, i)` | Column name at index |
| `corm_result_col_type(r, i)` | Column type at index |
| `corm_result_int(r, i)` | Get int64 value at column |
| `corm_result_double(r, i)` | Get double value at column |
| `corm_result_string(r, i)` | Get string value at column |
| `corm_result_bool(r, i)` | Get bool value at column |
| `corm_result_is_null(r, i)` | Check if column is NULL |
| `corm_result_value(r, i)` | Get raw corm_value_t pointer |
| `corm_result_retain(r)` | Increment reference count |
| `corm_result_release(r)` | Decrement refcount, free at 0 |

### Utility

| Function | Description |
|---|---|
| `corm_init()` | Register all available backends |
| `corm_last_error(db, buf, size)` | Get last error message |
| `corm_err_string(err)` | Get string for error code |
| `corm_register_backend(type, backend)` | Register a custom backend |
| `corm_find_model(db, name)` | Look up model by struct name |
| `corm_find_field(model, name)` | Look up field by name |

## Configuration

### Connection Settings

```c
typedef struct {
    int max_open_conns;        /* Max connections (0 = unlimited)           */
    int max_idle_conns;        /* Max idle connections (default: 2)        */
    int conn_max_lifetime_ms;  /* Connection lifetime (0 = no limit)       */
    int idle_timeout_ms;       /* Idle connection timeout (0 = no limit)   */
    int timeout_ms;            /* Connection acquire timeout (default: 30000ms) */
    bool verbose_logging;      /* Enable debug logging                     */
    int stmt_cache_size;       /* Statement LRU capacity (0 = default 64) */
} corm_config_t;

#define CORM_DEFAULT_CONFIG {0, 2, 0, 0, 30000, false, 0}
```

### Logger

```c
/* Enable per-connection logging */
corm_set_logger(db, my_logger, my_user_data);

/* Log levels */
typedef enum {
    CORM_LOG_DEBUG,
    CORM_LOG_INFO,
    CORM_LOG_WARN,
    CORM_LOG_ERROR,
} corm_log_level_t;
```

The logger receives every SQL execution event with timing information (`elapsed_us`), the SQL text, the result code, and custom user data.

## Error Codes

| Code | Value | Meaning |
|---|---|---|
| `CORM_OK` | 0 | Success |
| `CORM_ERR_GENERIC` | -1 | Generic error |
| `CORM_ERR_NOMEM` | -2 | Out of memory |
| `CORM_ERR_NOTFOUND` | -3 | Record not found |
| `CORM_ERR_DUP` | -4 | Duplicate key |
| `CORM_ERR_BACKEND` | -5 | Backend unavailable |
| `CORM_ERR_TYPE` | -6 | Type mismatch |
| `CORM_ERR_NULL` | -7 | Null pointer |
| `CORM_ERR_BOUNDS` | -8 | Out of bounds |
| `CORM_ERR_MISMATCH` | -9 | Column/field mismatch |

## Model Definition

```c
#define CORM_FIELD(st, fn, ft, fl, def) \
    {.name=#fn, .type=(ft), .offset=offsetof(st,fn), \
     .size=sizeof(((st*)0)->fn), .flags=(fl), .default_value=(def)}
```

### Field Flags

| Flag | Value | Description |
|---|---|---|
| `CORM_FLAG_PRIMARY` | `(1<<0)` | Primary key |
| `CORM_FLAG_AUTOINC` | `(1<<1)` | Auto-increment |
| `CORM_FLAG_NOT_NULL` | `(1<<2)` | NOT NULL constraint |
| `CORM_FLAG_UNIQUE` | `(1<<3)` | UNIQUE constraint |
| `CORM_FLAG_SOFT_DELETE` | `(1<<4)` | Soft delete field |
| `CORM_FLAG_INDEX` | `(1<<5)` | Create database index on column |

**Composite primary key**: Mark multiple fields with `CORM_FLAG_PRIMARY`, then set `.primary_keys = {&pk1, &pk2}, .primary_key_count = 2` in the model. Used by auto-migration (creates multi-column PRIMARY KEY) and batch operations (multi-column WHERE).

### Supported Types

| Type | SQLite | MySQL | PostgreSQL |
|---|---|---|---|
| `CORM_INT` | INTEGER | INT | INTEGER |
| `CORM_INT64` | INTEGER | BIGINT | BIGINT |
| `CORM_FLOAT` | REAL | FLOAT | REAL |
| `CORM_DOUBLE` | REAL | DOUBLE | DOUBLE PRECISION |
| `CORM_STRING` | TEXT | VARCHAR(n) | VARCHAR(n) |
| `CORM_TEXT` | TEXT | TEXT | TEXT |
| `CORM_BLOB` | BLOB | BLOB | BYTEA |
| `CORM_BOOL` | INTEGER | TINYINT(1) | BOOLEAN |
| `CORM_DATETIME` | TEXT | DATETIME/TIMESTAMP | TIMESTAMP/Timestamp |
| `CORM_JSON` | TEXT | JSON | JSONB |

## Soft Delete

Mark a field with `CORM_FLAG_SOFT_DELETE` to enable soft deletion:

```c
typedef struct {
    int id;
    char name[64];
    char deleted_at[32];     /* Soft-delete timestamp field */
} Item;

static corm_field_t item_fields[] = {
    CORM_FIELD(Item, id,         CORM_INT,    CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC, NULL),
    CORM_FIELD(Item, name,       CORM_STRING, 0, NULL),
    CORM_FIELD(Item, deleted_at, CORM_STRING, CORM_FLAG_SOFT_DELETE, NULL),
};
```

- `corm_delete()` with a soft-delete model issues an UPDATE (sets `deleted_at`) instead of a DELETE
- `corm_find()` / `corm_first()` automatically appends `WHERE deleted_at IS NULL`
- Call `corm_query_unscoped(q)` before `corm_find()`/`corm_delete()` to bypass the filter

## Connection Pool

The library includes a built-in connection pool:

```c
corm_pool_t *pool = corm_pool_create("sqlite3://:memory:", &config, max_size);
corm_t *db = corm_pool_acquire(pool);
/* ... use db ... */
corm_pool_release(pool, db);
corm_pool_destroy(pool);
```

`corm_open_with_config()` internally uses the pool when `max_open_conns > 0`.

## Backend Registration

Backends auto-register via `__attribute__((constructor))`. For static linking without constructors:

```c
/* Call early in main() */
corm_init();  /* Registers all available backends */
/* Or individually: */
corm_register_sqlite3_backend();
corm_register_mysql_backend();
corm_register_postgres_backend();
```

## Query Builder Usage

```c
corm_query_t *q = corm_query_new(db, &user_model);

corm_query_select(q, "name, age")
    ->query_where(q, "age > ?")
    ->query_bind(q, (corm_value_t){.v.i = 18})
    ->query_order(q, "age DESC")
    ->query_limit(q, 10);

corm_result_t *res = NULL;
corm_find(q, &res);

/* Iterate results */
while (corm_result_next(res)) {
    const char *name = corm_result_string(res, 0);
    int64_t age      = corm_result_int(res, 1);
    printf("%s is %ld\n", name, age);
}

corm_result_release(res);
corm_query_free(q);
```

### Error Handling

```c
corm_t *db;
corm_err_t err = corm_open("sqlite3://:memory:", &db);
if (err != CORM_OK) {
    char buf[256];
    corm_last_error(db, buf, sizeof(buf));
    fprintf(stderr, "open failed: %s\n", buf);
    return 1;
}
```

## Testing

```bash
cd build
ctest --output-on-failure
```

16 CTest suites + real-DB integration targets:

| Suite | Type | Purpose |
|---|---|---|
| `test_core` | Unit | Connection lifecycle, transactions, error handling |
| `test_model` | Unit | Model registry, field mapping, type helpers |
| `test_query` | Unit | Query builder, SQL generation, placeholders |
| `test_sqlite` | Integration | SQLite backend, type round-trips, NULL handling |
| `test_backend_drivers` | Integration | Driver registration and validation |
| `test_pool` | Integration | Connection pool acquire/release/destroy |
| `test_pool_torture` | Integration | High-concurrency multithreaded pool stress test |
| `test_migration` | Integration | Auto-migration CREATE TABLE & INDEX handling |
| `test_hooks` | Integration | Before/after CRUD hook callbacks |
| `test_full_hooks` | Integration | End-to-end hook lifecycle |
| `test_predicates` | Integration | WHERE IN, BETWEEN, NULL, NOT NULL |
| `test_preload` | Integration | Relation preloading (`HAS_ONE`, `HAS_MANY`, `BELONGS_TO`) |
| `test_stmt_cache` | Integration | LRU prepared statement cache |
| `test_soft_delete` | Integration | Soft delete mechanism |
| `test_logger` | Integration | Logger callback and timing |
| `test_corm_api` | Unit | Savepoint validation, future API-level tests |
| `test_mysql_integration` | Integration | Real MySQL server integration test (optional) |
| `test_postgres_integration` | Integration | Real PostgreSQL server integration test (optional) |
| `bench_crud` | Benchmark | Performance measurements for CRUD vs raw SQLite |

## Build Options

| CMake Option | Default | Description |
|---|---|---|
| `CORM_WITH_SQLITE3` | ON | Build SQLite3 backend |
| `CORM_WITH_MYSQL` | OFF | Build MySQL backend |
| `CORM_WITH_POSTGRES` | OFF | Build PostgreSQL backend |
| `CORM_BUILD_TESTS` | ON | Build test suites |
| `CORM_BUILD_EXAMPLES` | ON | Build example programs |
| `CORM_ENABLE_BENCHMARKS` | OFF | Build benchmark (`bench_crud`) and LLVM fuzzer targets |
| `CORM_ENABLE_ASAN` | OFF | Enable AddressSanitizer |
| `CMAKE_BUILD_TYPE` | Debug | Debug / Release / RelWithDebInfo |

