# CORM — C Database Adapter

A lightweight, GORM-inspired ORM/query builder for C with multi-backend support (SQLite3, MySQL, PostgreSQL, MongoDB, Oracle) and pluggable Redis caching & distributed locks.

## Features

- **Multi-backend**: SQLite3, MySQL, PostgreSQL, MongoDB, and Oracle (ODPI-C) via vtable dispatch (SQL builder + optional structured document hooks) with distributed advisory locking (`pg_advisory_lock`, `GET_LOCK`, `DBMS_LOCK`)
- **Redis Cache & Distributed Locks**: Pluggable `corm_cache_t` (in-memory & `hiredis` Redis) with query read-through caching, O(1) table-version invalidation, tx rollback isolation, `fail_open` fallback, and explicit `corm_lock_acquire` / `corm_lock_release` / `corm_lock_renew` APIs
- **Auto-migration**: Create tables and missing columns from model definitions via dynamic buffer SQL generation with parameterized tracking queries
- **Index Management**: Explicit index creation (`corm_create_index`) and deletion (`corm_drop_index`); `corm_auto_migrate()` creates indexes for fields carrying `CORM_FLAG_INDEX`. Index introspection is exposed through the backend vtable's `describe_indexes` hook (see `docs/BACKEND_DRIVER_GUIDE.md`).
- **Query builder**: Fluent API for SELECT/INSERT/UPDATE/DELETE with SQL injection prevention, aggregate functions (SUM, AVG, MIN, MAX), and set expressions
- **Expression tree**: AST-based WHERE conditions (`corm_expr_t`) with renderer into SQL and auto-parameter binding — supports comparisons, logical AND/OR/NOT, null tests, and infix operators
- **Model hooks**: Before/after callbacks for Create/Update/Delete/Find operations
- **Soft delete**: Mark rows as deleted without physical removal, auto-filtered on queries
- **Connection pool**: High-performance connection reuse with lock granularity optimization (I/O executed outside mutex), idle timeout reclamation, leak-free node management, and health checker thread
- **Prometheus stats**: `corm_pool_stats_t` with lock-free total/active counts, mutex-guarded idle count — designed for scraping via HTTP endpoint
- **Async queries**: `corm_future_t` with pthread worker threads, condvar wait, non-blocking poll, and result extraction
- **Prepared statement cache**: Thread-safe O(1) hash + LRU cache with configurable capacity and mutex protection (with PostgreSQL `PQprepare` support)
- **Type-safe records**: Field offsets computed at compile time, automatic value mapping via `corm_value_t` tagged union (supporting DATETIME, JSON, and JSONB)
- **Arena allocator (experimental)**: Bump-pointer arena, fixed-size object pool (`corm_objpool`), and multi-size-class slab allocator — all with O(1) reset. Implemented in `src/memory/`; **not part of the `corm` library target** and not installed — only `test_arena` compiles these sources.
- **Arena-backed query/result (experimental)**: `corm_arena_query_t` and `corm_arena_result_t` embed arenas for O(1) cleanup instead of N individual frees. Same experimental status as above.
- **Schema metadata**: `corm_model_to_json()`, `corm_model_from_json()`, `corm_model_to_proto()`, `corm_model_to_openapi()` for record serialization and schema generation
- **Transaction support**: BEGIN/COMMIT/ROLLBACK + named savepoints and nested transactions via `corm_tx_t` with auto-savepoint naming
- **Contiguous Result Allocation**: Efficient single-block memory layout (`_data_block`) reducing N row heap allocations to 1
- **Result iterator**: Forward-only cursor with typed accessors and reference counting
- **Relation Preload**: Eager loading for `BELONGS_TO`, `HAS_ONE`, and `HAS_MANY` relations using batch `IN`-clause queries
- **Automatic Batch Sharding**: `corm_create_batch` and fast-path `corm_delete_batch` capping batch sizes based on database parameter limits (SQLite: 900, PostgreSQL: 10000, MySQL: 65535)
- **Dialect-aware**: Identifier quoting, placeholder format, quote-aware placeholder parsing, type mapping, LIMIT/OFFSET per backend
- **Pluggable logger**: Intercept all SQL execution with timing, error codes, and log levels
- **Structured errors**: `corm_error_t` with hex error codes (`0xXYZZ`), SQL text, backend name, and OS errno
- **ABI version & Packaging**: `CORM_ABI_VERSION 4` (`corm_version()`, `corm_library_abi_version()`, `corm_abi_version()`, `corm_check_abi()`), opaque public handles, `-fvisibility=hidden` with `CORM_API` exports, `SOVERSION 1` shared library support, and CMake (`corm::corm`) + `pkg-config` packaging
- **Code generator**: `corm-gen` CLI tool generates CORM model `.h`/`.c` files from SQL DDL or existing SQLite databases
- **Benchmark suite**: Structured benchmarks comparing CORM vs raw SQLite for INSERT, SELECT, UPDATE, transactions, and connection pool throughput
- **Static linking & C++ Compatibility**: Backend registration via constructor or explicit calls, with full C++ `extern "C"` header guards and shared library build support (`BUILD_SHARED_LIBS=ON`)
- **Format-at-build**: Optional build-time `clang-format-19` enforcement via `-DCORM_ENFORCE_FORMAT_ON_BUILD=ON`

## Project Structure

```
corm/
├── CMakeLists.txt              # Build configuration
├── .clang-format               # Code formatting standard (LLVM style)
├── .clang-tidy                 # Static analysis configuration
├── include/corm/               # Modular public headers
│   ├── corm.h                  # Aggregate header (includes all public headers below)
│   ├── types.h                 # Version 1.0.0, ABI v4, error codes (hex 0xXYZZ), corm_value_t, corm_error_t
│   ├── model.h                 # Model/field definitions, CORM_FIELD macro
│   ├── query.h                 # Opaque query builder API + expression tree WHERE
│   ├── result.h                # Opaque result set iteration & typed accessors
│   ├── config.h                # Connection configuration struct
│   ├── backend.h               # Backend vtable type & index introspection
│   ├── pool.h                  # Opaque connection pool API + Prometheus stats
│   ├── expr.h                  # Expression tree AST (corm_expr_t)
│   ├── future.h                # Opaque async query future API (corm_future_t)
│   ├── cache.h                 # Pluggable cache & distributed lock interface (in-memory & Redis)
│   ├── migrator.h              # Advisory-locked schema migration API
│   ├── model_schema.h          # JSON/proto/OpenAPI model serialization
│   └── strbuf.h                # Dynamic string buffer
├── src/                        # Implementation
│   ├── core/                   # Core entry, allocator, tx, error, result, datetime
│   ├── model/                  # Model registry & JSON/proto/OpenAPI schema
│   ├── query/                  # Query builder, validate/exec/preload/batch, dialect & expr AST
│   ├── migration/              # Auto-migration & versioned migrator
│   ├── runtime/                # Connection pool, prepared stmt cache, async worker
│   ├── cache/                  # Pluggable cache providers (in-memory LRU & Redis)
│   ├── internal/               # Private internal headers (corm_internal.h, pool.h, hash.h, ...)
│   ├── memory/                 # Experimental allocators + headers (arena*.h/slab.h; not in libcorm)
│   │   ├── arena.c             # Bump-pointer arena allocator
│   │   ├── pool_alloc.c        # Fixed-size object pool (corm_objpool)
│   │   ├── slab.c              # Multi-size-class slab allocator
│   │   ├── arena_query.c       # Arena-backed corm_query_t wrapper
│   │   └── arena_result.c      # Arena-backed corm_result_t wrapper
│   └── backend/                # Database drivers
│       ├── backend.c           # Registry
│       ├── sqlite3/            # SQLite3 driver
│       ├── mysql/              # MySQL driver (core, DSN, query, DDL)
│       ├── postgres/           # PostgreSQL driver (core, params, schema, DSN)
│       ├── mongodb/            # MongoDB driver (core, CRUD, admin/locks/indexes)
│       └── oracle/             # Oracle Database driver (ODPI-C core, DSN, query)
├── tools/corm-gen/             # Code generator CLI (corm-gen)
│   ├── corm_gen.c              # SQL/SQLite → CORM model file generator
│   └── CMakeLists.txt
├── benchmark/                  # Performance benchmark suite
│   ├── main.c                  # Benchmark orchestrator
│   ├── common.h                # Shared types (bench_result_t, Person model)
│   ├── bench_insert.c          # INSERT: raw SQLite vs CORM
│   ├── bench_select.c          # SELECT: raw SQLite vs CORM
│   ├── bench_update.c          # UPDATE: raw SQLite vs CORM
│   ├── bench_transaction.c     # Transactions: BEGIN/COMMIT loop
│   └── bench_pool.c            # Connection pool throughput
├── fuzzers/                    # LLVM fuzzer targets (fuzz_builder, fuzz_dialect)
├── tests/                      # 30 CTest suites + live-DB integration test binaries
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
| MongoDB | `mongodb://user:pass@host:27017/dbname` | Document store (`libmongoc`, structured AST queries) |
| Oracle | `oracle://user:pass@host:1521/FREEPDB1` | Oracle Database (`ODPI-C`, `oci://` alias supported) |
| Redis (cache/lock) | `redis://user:pass@host:6379/0` | Used via `corm_cache_redis_open()` + `corm_attach_cache()` |

Supported DB scheme prefixes: `sqlite3://`, `sqlite://`, `mysql://`, `postgres://`, `postgresql://`, `mongodb://`, `mongodb+srv://`, `oracle://`, `oci://`.

## API Reference

### Connection

| Function | Description |
|---|---|
| `corm_open(dsn, &db)` | Open with default config |
| `corm_open_with_config(dsn, &config, &db)` | Open with custom config (`NULL` = `CORM_DEFAULT_CONFIG`) |
| `corm_close(db)` | Close connection |
| `corm_close_ptr(&db)` | Idempotent close; sets pointer to `NULL` on success |
| `corm_ping(db)` | Health check |
| `corm_open_error()` | Thread-local error message from the last failed `corm_open*()` |
| `corm_backend_supports_interrupt(db)` | Whether backend supports `corm_future_cancel()` query interrupt |

### Raw Execution

| Function | Description |
|---|---|
| `corm_exec(db, sql)` | Execute raw SQL (no result set) |
| `corm_exec_params(db, sql, params, n)` | Execute raw SQL with bound parameters |
| `corm_raw(db, sql, &result)` | Execute query, get result set |
| `corm_raw_params(db, sql, params, n, &result)` | Execute query with bound parameters, get result set |

### Transactions

**Legacy API** (auto-managed):

| Function | Description |
|---|---|
| `corm_begin(db)` | Begin transaction |
| `corm_commit(db)` | Commit transaction |
| `corm_rollback(db)` | Rollback transaction |
| `corm_transaction(db, fn, arg)` | Execute closure within auto transaction (BEGIN → fn → COMMIT/ROLLBACK) |
| `corm_savepoint(db, name)` | Create named savepoint |
| `corm_rollback_to(db, name)` | Rollback to savepoint |
| `corm_release_savepoint(db, name)` | Release savepoint |

**Nested transaction API** (`corm_tx_t`) — supports nested savepoints:

| Function | Description |
|---|---|
| `corm_tx_begin(db, &tx)` | Begin transaction (BEGIN at depth 0, SAVEPOINT at depth > 0) |
| `corm_tx_commit(tx)` | Commit (COMMIT at depth 0, RELEASE SAVEPOINT at depth > 0) |
| `corm_tx_rollback(tx)` | Rollback (ROLLBACK at depth 0, ROLLBACK TO + RELEASE at depth > 0) |
| `corm_tx_savepoint(tx, name)` | Create named savepoint within nested tx |
| `corm_tx_rollback_to(tx, name)` | Rollback to named savepoint |
| `corm_tx_release_savepoint(tx, name)` | Release named savepoint |
| `corm_tx_free(tx)` | Free transaction handle |

RAII macro: `CORM_AUTO_TX corm_tx_t* tx;` — auto-calls `corm_tx_free()` on scope exit.

### Logger

| Function | Description |
|---|---|
| `corm_set_logger(db, fn, user_data)` | Install logger callback |

Logger callback signature: `void (*corm_logger_fn)(corm_log_level_t level, const char *sql, uint64_t elapsed_us, void *user_data)`.

### Memory Management & RAII

| Function / Macro | Description |
|---|---|
| `corm_set_allocator(malloc, realloc, free, strdup)` | Register custom memory hooks (e.g. jemalloc/tcmalloc) |
| `CORM_AUTO_QUERY` | GCC/Clang RAII auto-cleanup macro for `corm_query_t*` |
| `CORM_AUTO_RESULT` | GCC/Clang RAII auto-cleanup macro for `corm_result_t*` |

### Migration & Index Management

| Function | Description |
|---|---|
| `corm_auto_migrate(db, models[], count)` | Auto-create tables, missing columns, and indexes from `CORM_FLAG_INDEX` fields |
| `corm_create_index(db, table, col, name, flags)` | Create index on table column (`IF NOT EXISTS`) |
| `corm_drop_index(db, name)` | Drop index by name |
| `corm_index_info_free(info, count)` | Free array of index descriptors returned by the backend `describe_indexes` hook |

> [!NOTE]
> There is no standalone `corm_describe_indexes()` or `corm_auto_migrate_indexes()` public function. Index introspection is available through the `describe_indexes` backend vtable hook (`include/corm/backend.h`), and `corm_auto_migrate()` handles `CORM_FLAG_INDEX` fields (`src/migration/migration.c`).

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
| `corm_create_batch(db, model, records, count, batch_size, inserted_count)` | Batch INSERT (`batch_size` chunks; auto-capped by backend parameter limits) |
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

### Expression Tree

Build WHERE conditions as an AST instead of raw SQL strings:

```c
corm_expr_t* expr =
    corm_expr_and(
        corm_expr_gt(corm_expr_column("age"), corm_expr_int(18)),
        corm_expr_eq(corm_expr_column("status"), corm_expr_text("active")));

corm_query_where_expr(q, expr);  /* expr is owned by the query */
```

**Literal constructors** (deep-copies text/blob, inline int/bool):

| Function | SQL Output |
|---|---|
| `corm_expr_column("name")` | `name` |
| `corm_expr_int(42)` | `42` (inline) |
| `corm_expr_bool(true)` | `1` (inline) |
| `corm_expr_text("hello")` | `?` + param bind |
| `corm_expr_null()` | `NULL` |

**Comparison operators**: `corm_expr_eq`, `corm_expr_ne`, `corm_expr_gt`, `corm_expr_ge`, `corm_expr_lt`, `corm_expr_le`, `corm_expr_like`

**Logical operators**: `corm_expr_and()`, `corm_expr_or()`, `corm_expr_not()`

**Null tests**: `corm_expr_is_null()`, `corm_expr_is_not_null()`

**Rendering**: `corm_expr_render(expr, sql_buf, backend_type, &param_idx)` — visitor-based SQL generation with dialect-aware placeholders (`?` or `$N`)

**Param binding**: `corm_expr_bind_params(expr, query)` — auto-binds text/blob literals into query params (int/bool are inlined, no params needed)

### Result Set Accessors

| Function | Description |
|---|---|
| `corm_result_next(r)` | Advance to next row |
| `corm_result_reset(r)` | Reset to before first row |
| `corm_result_row_count(r)` | Number of rows |
| `corm_result_col_count(r)` | Number of columns |
| `corm_result_col_name(r, col)` | Column name at index |
| `corm_result_col_type(r, col)` | Column type at index |
| `corm_result_int(r, row, col)` | Get int64 value at `(row, col)` |
| `corm_result_double(r, row, col)` | Get double value at `(row, col)` |
| `corm_result_string(r, row, col)` | Get string value at `(row, col)` (UTC ISO-8601 for `CORM_DATETIME`) |
| `corm_result_string_dup(r, row, col)` | Copy string at `(row, col)` (caller frees with `corm_free()`) |
| `corm_result_datetime_iso(r, row, col, buf, sz)` | Format `CORM_DATETIME` cell into caller buffer |
| `corm_result_bool(r, row, col)` | Get bool value at `(row, col)` |
| `corm_result_is_null(r, row, col)` | Check if cell `(row, col)` is NULL |
| `corm_result_value(r, row, col)` | Get raw `corm_value_t*` pointer at `(row, col)` |
| `corm_result_json(r, row, col)` | Get JSON/JSONB string value at `(row, col)` |
| `corm_result_preloaded(r, row)` / `_by_name(r, row, rel)` | Access preloaded relation result for row |
| `corm_result_retain(r)` | Increment reference count |
| `corm_result_release(r)` | Decrement refcount, free at 0 |
| `corm_result_new` / `_set_column` / `_set_cell` | Backend SPI constructors to allocate and populate opaque results |

### Utility & Versioning

| Function | Description |
|---|---|
| `corm_init()` | Register all available backends |
| `corm_last_error(db, buf, size)` | Get last error message (deprecated; prefer `corm_get_error()`) |
| `corm_get_error(db)` | Get structured `corm_error_t*` with code, message, SQL |
| `corm_err_string(err)` | Get string for error code |
| `corm_register_backend(type, backend)` | Register a custom backend (`CORM_BACKEND_HEADER` required) |
| `corm_find_model(db, name)` | Look up model by table name |
| `corm_find_field(model, name)` | Look up field by name |
| `corm_config_init(&cfg)` | Initialize a `corm_config_t` descriptor with 1.0.0 defaults |
| `corm_version()` | Return library version string (`"1.0.0"`) |
| `corm_library_abi_version()` | Return compiled library `CORM_ABI_VERSION` |
| `corm_abi_version(db)` | Return ABI version embedded in connection handle |
| `corm_check_abi(db)` / `corm_check_abi_version(db, v)` | Runtime ABI check (`CORM_OK` if compatible, `CORM_ERR_MISMATCH` on mismatch) |

### Async Queries (`corm_future_t`)

Submit queries for background execution with pthread workers:

```c
corm_query_t* q = corm_query_new(db, &user_model);
corm_query_op(q, CORM_OP_SELECT);
corm_query_where(q, "age > ?");
corm_query_bind(q, (corm_value_t){.type = CORM_INT64, .v.i = 18});

corm_future_t* f = NULL;
corm_query_async(q, &f);   /* submits to worker thread */
corm_future_wait(f);       /* blocks until done */

corm_result_t* r = corm_future_get_result(f);
int64_t rows = corm_future_get_affected_rows(f);
corm_result_release(r);
corm_future_free(f);       /* joins thread, cleans up */
```

| Function | Description |
|---|---|
| `corm_query_async(query, &future)` | Submit query for async execution |
| `corm_future_wait(future)` | Block until completion |
| `corm_future_ready(future)` | Non-blocking poll (returns int) |
| `corm_future_status(future)` | `CORM_FUTURE_PENDING` or `CORM_FUTURE_DONE` |
| `corm_future_get_error(future)` | Error code (CORM_OK if success) |
| `corm_future_get_result(future)` | Result set (caller must release) |
| `corm_future_get_affected_rows(future)` | INSERT/UPDATE/DELETE count |
| `corm_future_free(future)` | Cleanup — blocks if still pending |

> [!NOTE]
> Relation preloading is not supported on the async path. `corm_query_async()` rejects a query that has `corm_query_preload()` / `corm_query_preload_scoped()` with `CORM_ERR_UNSUPPORTED` on every backend; run preloading queries synchronously with `corm_find()`.

### Arena Allocator

> [!WARNING]
> **Experimental — not part of `libcorm`.** The implementations in `src/memory/*.c` are compiled only into the `test_arena` target, and their headers (`arena.h`, `arena_query.h`, `arena_result.h`, `pool_alloc.h`, `slab.h`) are excluded from `make install`. To use them, add `src/memory/*.c` to your own build and include headers from the source tree.

Bump-pointer arena, fixed-size pool, and multi-class slab allocator:

```c
/* Arena — O(1) reset by advancing pointer */
corm_arena_t* arena = NULL;
corm_arena_create(4096, &arena);
void* p = corm_arena_alloc(arena, sizeof(int) * 100);
corm_arena_reset(arena);  /* instant — no per-block free */
corm_arena_destroy(arena);

/* Object pool — O(1) alloc/free for fixed-size objects */
corm_objpool_t* pool = NULL;
corm_objpool_create(sizeof(MyStruct), 64, &pool);
MyStruct* s = corm_objpool_alloc(pool);
corm_objpool_free(pool, s);
corm_objpool_destroy(pool);

/* Slab — multi-size-class free lists */
corm_slab_t* slab = NULL;
corm_slab_create(16, 8192, &slab);  /* classes 16B..8KB, powers of 2 */
void* p = corm_slab_alloc(slab, 37);  /* rounds up to 64B class */
corm_slab_free(slab, p);
corm_slab_destroy(slab);
```

### Arena-Backed Query & Result

> [!WARNING]
> Same experimental status as the arena allocator above — not built into `libcorm` and not installed.

`corm_arena_query_t` embeds a `corm_query_t` + arena. All internal buffers are allocated from the arena, so cleanup is O(1):

```c
corm_arena_query_t* aq = corm_arena_query_new(db, &model, 4096);
corm_query_where_expr(&aq->base, expr);
corm_result_t* result = NULL;
corm_find(&aq->base, &result);
corm_arena_query_free(aq);  /* O(1) arena reset + destroy */
```

### Schema Metadata (JSON / Protocol Buffers / OpenAPI)

Serialize model records to common formats:

```c
/* Record → JSON */
char* json = NULL;
corm_model_to_json(&user_model, &user, &json);
printf("%s\n", json);
/* → {"id":1,"name":"Alice","age":30} */
corm_free(json);

/* JSON → Record */
corm_model_from_json(&user_model, &restored, "{\"id\":1,\"name\":\"Bob\"}");

/* Model → Protobuf .proto definition */
char proto[1024];
corm_model_to_proto(&user_model, proto, sizeof(proto));
/* → message User { optional int32 id = 1; required string name = 2; ... } */

/* Model → OpenAPI 3.0 schema fragment */
char oa[2048];
corm_model_to_openapi(&user_model, oa, sizeof(oa));
/* → {"type":"object","properties":{"id":{"type":"integer",...}},...} */
```

### Connection Pool Stats (Prometheus)

```c
corm_pool_stats_t stats = {0};
corm_pool_get_stats(pool, &stats);
/* stats.total  — total open connections (atomic, lock-free) */
/* stats.active — connections currently in use (atomic, lock-free) */
/* stats.idle   — connections in idle queue (mutex-protected) */
/* stats.waiters— threads currently waiting in FIFO queue (atomic) */
```

The health checker thread runs at `conn_max_lifetime_ms / 4` intervals (min 1s), evicting stale connections by both max lifetime and idle timeout.

## Configuration

### Connection Settings

```c
typedef struct {
    size_t struct_size;          /* sizeof(corm_config_t) for ABI compatibility */
    int    max_open_conns;       /* Maximum simultaneous connections (default: 100; 0 = unlimited) */
    int    max_idle_conns;       /* Maximum idle connections (default: 2; 0 = unlimited) */
    int    conn_max_lifetime_ms; /* Connection lifetime (0 = no limit) */
    int    idle_timeout_ms;      /* Idle connection timeout (0 = no limit) */
    int    timeout_ms;           /* Pool acquire timeout (default: 30000ms) */
    bool   verbose_logging;      /* Enable debug logging */
    int    stmt_cache_size;      /* 0 = default 64, > 0 = capacity, < 0 = disable cache */
    bool   sanitize_errors;      /* Redact string literals in error SQL */
    int    max_query_complexity; /* Max query complexity (0 = default 64) */
} corm_config_t;

#define CORM_DEFAULT_CONFIG {sizeof(corm_config_t), 100, 2, 0, 0, 30000, false, 0, false, 64}
/* Or use corm_config_init(&cfg) to zero-initialize and populate defaults + struct_size. */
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

Error codes use hex layout `0xXYZZ` for category and sub-code identification:

| Code | Value | Meaning |
|---|---|---|
| `CORM_OK` | `0x0000` | Success |
| `CORM_ERR_GENERIC` | `0xFF00` | Generic / catch-all error |
| `CORM_ERR_NOMEM` | `0x0100` | Memory allocation failure |
| `CORM_ERR_CONN` | `0x0200` | Connection failed |
| `CORM_ERR_AUTH` | `0x0201` | Authentication failed |
| `CORM_ERR_RESET` | `0x0202` | Connection reset |
| `CORM_ERR_CLOSED` | `0x0203` | Connection already closed |
| `CORM_ERR_DSN` | `0x0204` | Malformed DSN or unsupported scheme |
| `CORM_ERR_QUERY` | `0x0300` | Generic query execution error |
| `CORM_ERR_DUP` | `0x0301` | Duplicate key / unique constraint |
| `CORM_ERR_NOTNULL` | `0x0302` | NOT NULL constraint violation |
| `CORM_ERR_CONSTRAINT` | `0x0303` | Generic constraint violation |
| `CORM_ERR_TIMEOUT` | `0x0304` | Query execution timeout |
| `CORM_ERR_NOTFOUND` | `0x0400` | Table / record not found |
| `CORM_ERR_MISMATCH` | `0x0401` | Schema/model mismatch |
| `CORM_ERR_BACKEND` | `0x0402` | Backend unavailable or unsupported |
| `CORM_ERR_NOBACKEND` | `0x0403` | Backend driver not compiled in |
| `CORM_ERR_UNSUPPORTED` | `0x0404` | Operation unsupported by backend |
| `CORM_ERR_TYPE` | `0x0500` | Type mismatch |
| `CORM_ERR_NULL` | `0x0501` | NULL argument where prohibited |
| `CORM_ERR_BOUNDS` | `0x0502` | Index or array out of bounds |
| `CORM_ERR_NESTED` | `0x0600` | Nested transaction not allowed |
| `CORM_ERR_TX` | `0x0601` | Transaction error |
| `CORM_ERR_ABORTED` | `0x0602` | Operation aborted (e.g. async future cancelled) |
| `CORM_ERR_POOL` | `0x0700` | Pool error |
| `CORM_ERR_LOCK` | `0x0701` | Lock acquisition failed |
| `CORM_ERR_BUSY` | `0x0702` | Resource busy (tx/async/close interleaving refused) |
| `CORM_ERR_CONFLICT` | `0x0703` | Optimistic lock version conflict |
| `CORM_ERR_DRIVER` | `0x0800` | Driver registration error |

### Getting Error Details

```c
const corm_error_t* err = corm_get_error(db);
fprintf(stderr, "code=0x%04X msg=%s sql=%s backend=%d\n",
        err->code, err->message, err->sql, err->backend);
```

`corm_error_t` contains: `code`, `message`, `sql`, `backend`, `os_errno`.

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

| Type | SQLite | MySQL | PostgreSQL | Oracle | MongoDB |
|---|---|---|---|---|---|
| `CORM_INT` | INTEGER | INT | INTEGER | NUMBER(10) | BSON int64 |
| `CORM_INT64` | INTEGER | BIGINT | BIGINT | NUMBER(19) | BSON int64 |
| `CORM_FLOAT` | REAL | FLOAT | REAL | BINARY_FLOAT | BSON double |
| `CORM_DOUBLE` | REAL | DOUBLE | DOUBLE PRECISION | BINARY_DOUBLE | BSON double |
| `CORM_STRING` | TEXT | VARCHAR(n) | VARCHAR(n) | VARCHAR2(n) / CLOB | BSON string (UTF-8) |
| `CORM_TEXT` | TEXT | TEXT | TEXT | CLOB | BSON string (UTF-8) |
| `CORM_BLOB` | BLOB | BLOB | BYTEA | BLOB | BSON binary |
| `CORM_BOOL` | INTEGER | TINYINT(1) | BOOLEAN | NUMBER(1) | BSON bool |
| `CORM_DATETIME` | DATETIME | DATETIME | TIMESTAMP | TIMESTAMP | BSON int64 (Unix epoch seconds) |
| `CORM_JSON` | TEXT | JSON | JSONB | CLOB | BSON string (UTF-8) |
| `CORM_JSONB` | TEXT | JSON | JSONB | CLOB | BSON string (UTF-8) |

> [!NOTE]
> SQL mappings come from `corm_dialect_type_name_str()` (`src/query/dialect.c`); MongoDB mappings come from the BSON helpers (`src/backend/mongodb/mongodb.c` and `src/backend/mongodb/mongodb_crud.c`) and do not use SQL DDL. `CORM_INT64` with `CORM_FLAG_AUTOINC` is `BIGSERIAL` on PostgreSQL and `GENERATED BY DEFAULT AS IDENTITY` on Oracle. On read, the backend infers the value type: `CORM_BOOL` returns as `CORM_INT64` on SQLite/MySQL/Oracle, and JSON/JSONB returns as `CORM_JSON` (PostgreSQL/MySQL) or `CORM_TEXT` (SQLite/Oracle). In MongoDB, JSON/JSONB is stored as a UTF-8 string, not a BSON document.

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
corm_config_t config = CORM_DEFAULT_CONFIG;
config.max_open_conns = 16;

corm_pool_t *pool = NULL;
corm_pool_create("sqlite3://:memory:", &config, &pool);

corm_t *db = NULL;
corm_pool_acquire(pool, &db);
/* ... use db ... */
corm_pool_release(pool, db);
corm_pool_destroy(pool);
```

`corm_open_with_config()` internally attaches a connection pool when `max_open_conns > 0` or manages pooled lifetime automatically via `corm_pool_create()`.

## Backend Registration

Backends auto-register via `__attribute__((constructor))`. For static linking without constructors, call `corm_init()` early in `main()` — it registers every backend that was compiled in (`src/core/corm.c`). The individual `corm_register_<backend>_backend()` functions are internal symbols, not declared in public headers; prefer `corm_init()`.

## Query Builder Usage

```c
corm_query_t *q = corm_query_new(db, &user_model);
corm_query_select(q, "name, age");
corm_query_where(q, "age > ?");
corm_query_bind(q, (corm_value_t){.type = CORM_INT64, .v.i = 18});
corm_query_order(q, "age DESC");
corm_query_limit(q, 10);

corm_result_t *res = NULL;
corm_find(q, &res);

/* Iterate results */
int row = 0;
while (corm_result_next(res)) {
    const char *name = corm_result_string(res, row, 0);
    int64_t age      = corm_result_int(res, row, 1);
    printf("%s is %" PRId64 "\n", name ? name : "", age);
    row++;
}

corm_result_release(res);
corm_query_free(q);
```

### Error Handling

```c
corm_t *db = NULL;
corm_err_t err = corm_open("sqlite3:///nonexistent/path/db.sqlite", &db);
if (err != CORM_OK) {
    fprintf(stderr, "open failed (%s): %s\n",
            corm_err_string(err),
            corm_open_error() ? corm_open_error() : "unknown error");
    return 1;
}
```

## Testing

```bash
cd build
ctest --output-on-failure
```

30 CTest suites (plus conditional `test_oracle_integration` when ODPI-C is found, which skips cleanly unless `CORM_ORACLE_DSN` is set, and 7 other live-DB integration test binaries built when their backend libraries are available):

| Suite | Type | Purpose |
|---|---|---|
| `test_core` | Unit | Connection lifecycle, transactions, error handling, ABI checks |
| `test_model` | Unit | Model registry, field mapping, type helpers |
| `test_jsonb` | Integration | JSONB type round-trip |
| `test_upsert` | Integration | INSERT ON CONFLICT / ON DUPLICATE KEY |
| `test_migrator` | Integration | Schema migrations with advisory locking |
| `test_query` | Unit | Query builder, SQL generation, placeholders |
| `test_sqlite` | Integration | SQLite backend, type round-trips, NULL handling |
| `test_oracle` | Unit | Oracle DSN/connect-string parser, wire types, error mapping, mock lifecycle |
| `test_backend_drivers` | Integration | Driver registration, validation, and wire-type helpers |
| `test_pool` | Integration | Connection pool acquire/release/destroy + FIFO stats |
| `test_pool_torture` | Integration | High-concurrency multithreaded pool stress test |
| `test_migration` | Integration | Auto-migration CREATE TABLE & INDEX handling |
| `test_hooks` | Integration | Before/after CRUD hook callbacks |
| `test_full_hooks` | Integration | End-to-end hook lifecycle |
| `test_predicates` | Integration | WHERE IN, BETWEEN, NULL, NOT NULL |
| `test_oom` | Unit | Out-of-memory fault injection & leak-free cleanup |
| `test_preload` | Integration | Relation preloading (`HAS_ONE`, `HAS_MANY`, `BELONGS_TO`) |
| `test_stmt_cache` | Integration | LRU prepared statement cache |
| `test_soft_delete` | Integration | Soft delete mechanism |
| `test_logger` | Integration | Logger callback and timing |
| `test_corm_api` | Unit | Savepoint validation, future API-level tests |
| `test_optimization` | Unit | Performance sanity checks |
| `test_arena` | Unit | Experimental arena, objpool, slab, arena query/result, expression tree (these sources are compiled only into this target) |
| `test_model_schema` | Unit | JSON/proto/OpenAPI serialization, field introspection |
| `test_structured_backend` | Integration | Structured backend hooks (`find_query`/`insert_record`/`aggregate_query`) |
| `test_cache` | Integration | Query cache, table-version invalidation, Redis adapter (stub fallback) |
| `test_async` | Unit | Async future API (pthread workers, condvar wait, cancel) |
| `test_security` | Integration | SQL injection, identifier validation, DSN parsing hardening |
| `test_soak` | Integration | Long-run SQLite soak test (RSS/FD/connection stability; short by default) |
| `test_corm_gen` | Unit | Code generator from SQL DDL |

The 8 live-DB integration binaries built when their backend libraries are available: `test_mysql_integration`, `test_postgres_integration`, `test_pgbouncer_integration`, `test_mongodb_integration`, `test_mongodb_tls_txn`, `test_oracle_integration`, `test_redis_integration`, `test_redis_fencing`.

Sanitizer builds (each run in isolation — ASan/UBSan can combine; TSan is mutually exclusive):
- `CORM_ENABLE_ASAN=ON` — AddressSanitizer (heap buffer overflows, use-after-free)
- `CORM_ENABLE_UBSAN=ON` — UndefinedBehaviorSanitizer (signed overflow, alignment)
- `CORM_ENABLE_TSAN=ON` — ThreadSanitizer (data races, lock-order inversions)

## Build Options

| CMake Option | Default | Description |
|---|---|---|
| `BUILD_SHARED_LIBS` | OFF | Build shared library (`libcorm.so.1.0.0`, `SOVERSION 1`) instead of static archive |
| `CORM_WITH_SQLITE3` | ON | Build SQLite3 backend |
| `CORM_WITH_MYSQL` | ON | Build MySQL backend |
| `CORM_WITH_POSTGRES` | ON | Build PostgreSQL backend |
| `CORM_WITH_MONGODB` | ON | Build MongoDB backend (`libmongoc-1.0` / `libbson-1.0`, falls back to stub if absent) |
| `CORM_WITH_ORACLE` | ON | Build Oracle backend (`odpic`, falls back to stub if absent) |
| `CORM_WITH_REDIS` | ON | Build Redis cache & lock adapter (`hiredis`, falls back to stub if absent) |
| `CORM_BUILD_TESTS` | ON | Build test suites |
| `CORM_BUILD_EXAMPLES` | ON | Build example programs |
| `CORM_BUILD_TOOLS` | ON | Build CLI tool (`corm-gen`) |
| `CORM_ENABLE_BENCHMARKS` | OFF | Build benchmark suite (`benchmark/`) and LLVM fuzzer targets |
| `CORM_ENFORCE_FORMAT_ON_BUILD` | OFF | Run `clang-format --dry-run -Werror` as part of build |
| `CORM_ENABLE_ASAN` | OFF | Enable AddressSanitizer (Debug only) |
| `CORM_ENABLE_UBSAN` | OFF | Enable UndefinedBehaviorSanitizer (Debug only) |
| `CORM_ENABLE_TSAN` | OFF | Enable ThreadSanitizer (Debug only, mutually exclusive with ASan/UBSan) |
| `CMAKE_BUILD_TYPE` | Debug | Debug / Release / RelWithDebInfo |

## Installation, Packaging & 1.0.0 ABI Stability

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=ON
cmake --build build --parallel $(nproc)
cmake --install build --prefix /usr/local
```

Consuming CORM from CMake or `pkg-config`:

```cmake
find_package(corm 1.0 CONFIG REQUIRED)
target_link_libraries(my_app PRIVATE corm::corm)
```

```bash
gcc -std=c11 main.c $(pkg-config --cflags --libs corm) -o my_app
# Or add --static when linking libcorm.a
```

- **1.0.0 ABI guarantee (`CORM_ABI_VERSION 4`, `SOVERSION 1`)**: Public handles (`corm_t`, `corm_query_t`, `corm_result_t`, `corm_future_t`, `corm_pool_t`, `corm_tx_t`, `corm_cache_t`, `corm_migrator_t`) are opaque. Shared and static builds hide internal symbols (`-fvisibility=hidden`) and export only `CORM_API`-annotated `corm_*` functions. Call `corm_check_abi(db)` (or `corm_version()`) at startup when linking dynamically.

## Code Generator (`corm-gen`)

Generate CORM model files from an existing SQLite database or SQL DDL:

```bash
# From an existing SQLite database
corm-gen --db mydb.sqlite --output models/ --prefix m_

# From a SQL schema file
corm-gen --sql schema.sql --output models/ --prefix m_

# Filter to a specific table
corm-gen --db mydb.sqlite --table users --output models/ -v
```

Output: per-table `.h` + `.c` files with PascalCase struct typedef, `extern corm_field_t <Model>_fields[];` declaration in `.h`, `corm_model_t` + composite PK definitions in `.c`, C++ `extern "C"` header guards, and C/C++ keyword member escaping.

## Production Readiness & Known Caveats

- **Verification matrix**: Core C11 codebase, SQLite3 backend, connection pool, query builder, AST expressions, migrator, in-memory cache, `model_schema`, `async`, and `corm-gen` are continuously validated under GCC Debug/Release, Clang Release, ASan, UBSan (`halt_on_error=1`), TSan, C++ header syntax checks (`g++ -fsyntax-only`), and `clang-format-19`.
- **Live-DB CI coverage**: `.github/workflows/ci.yml`'s `integration-tests` job runs both Debug and ASan+UBSan (`detect_leaks=0`) builds against live MySQL 8.0, PostgreSQL 15, MongoDB 7, and Redis 7 containers—covering multi-threaded pool concurrency, logger/stats observability, server disconnect recovery, and real TLS (`VERIFY_IDENTITY` / `verify-full` / `rediss://`) positive & fail-closed checks.
- **Redis distributed locks**: `corm_lock_acquire` / `corm_lock_release` / `corm_lock_renew` target single-instance Redis with random ownership tokens and `DEL`/`PEXPIRE` Lua guards (not multi-master Redlock).
- **MongoDB & driver integration**: MongoDB/MySQL/PostgreSQL/Redis live driver code paths compile when their system libraries are installed and require live service containers (as in `.github/workflows/ci.yml`'s `integration-tests` job) for end-to-end execution.
- **Query builder ownership**: Query errors fail closed via `build_err` rather than emitting partial SQL; `corm_query_async()` deep-copies the query expression tree, ordering, projections, and assignments so callers retain ownership.

