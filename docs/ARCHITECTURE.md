# CORM Architecture

Internal architecture of the CORM database adapter. This document is for contributors who want to understand or extend the codebase.

## Overview

CORM is a lightweight GORM-inspired ORM/query builder for C. It provides:

- Model-to-table mapping via struct field descriptors
- A fluent query builder that assembles SQL from fragments
- Expression tree AST for parameterized WHERE conditions
- Async query execution via pthread worker threads
- Backend abstraction via vtable dispatch (SQLite3, MySQL, PostgreSQL, MongoDB, Oracle)
- Auto-migration from model definitions
- Result sets with typed accessors and reference counting
- Experimental arena-backed query/result for O(1) cleanup (see §19)
- Schema metadata serialization (JSON, Protocol Buffers, OpenAPI)

**Public API surface**: `include/corm/corm.h` (or individual headers under `include/corm/`) exposes CORM 1.0.0's ABI v4 opaque handle surface (`CORM_API`-exported symbols with `-fvisibility=hidden`).

## Directory Structure

```
corm/
├── CMakeLists.txt              # Build configuration
├── .clang-format               # Code formatting standard (LLVM style)
├── .clang-tidy                 # Static analysis configuration
├── include/corm/               # Public modular headers
│   ├── corm.h                  # Aggregate header (includes all below)
│   ├── types.h                 # Error codes (hex 0xXYZZ), corm_value_t, corm_error_t
│   ├── model.h                 # Model/field definitions, CORM_FIELD macro
│   ├── query.h                 # Query builder API + expr_where integration
│   ├── result.h                # Result set iteration & typed accessors
│   ├── config.h                # Connection configuration
│   ├── backend.h               # Backend vtable type + index introspection
│   ├── pool.h                  # Connection pool API + Prometheus stats
│   ├── expr.h                  # Expression tree AST (corm_expr_t)
│   ├── future.h                # Async query future (corm_future_t)
│   ├── migrator.h              # Versioned advisory-locked schema migrator
│   ├── model_schema.h          # Record JSON / Proto / OpenAPI serialization
│   ├── cache.h                 # Pluggable cache and distributed lock API
│   └── strbuf.h                # Dynamic string buffer
├── src/
│   ├── core/                   # Core entry, allocator, tx, error, result, datetime
│   ├── model/                  # Model registry & JSON/proto/OpenAPI schema
│   ├── query/                  # Query builder, validate/exec/preload/batch, dialect & expr AST
│   ├── migration/              # Auto-migration & versioned migrator
│   ├── runtime/                # Connection pool, prepared stmt cache, async worker
│   ├── backend/                # Database drivers (sqlite3/, mysql/, postgres/, mongodb/, oracle/)
│   ├── cache/                  # Pluggable cache providers (memory LRU & Redis)
│   ├── memory/                 # Experimental allocators (not in libcorm; test_arena only)
│   │   ├── arena.c             # Bump-pointer arena (O(1) reset)
│   │   ├── pool_alloc.c        # Fixed-size object pool (corm_objpool)
│   │   ├── slab.c              # Multi-size-class slab allocator (16B–8KB)
│   │   ├── arena_query.c       # Arena-backed corm_query_t wrapper
│   │   └── arena_result.c      # Arena-backed corm_result_t wrapper
│   └── internal/               # Private internal headers (corm_internal.h, pool.h, hash.h, ...)
├── tools/corm-gen/             # Code generator CLI
│   └── corm_gen.c              # SQL/SQLite → CORM model file generator
├── benchmark/                  # Performance benchmark suite
│   ├── main.c                  # Orchestrator with summary table
│   ├── common.h                # Shared types (bench_result_t, Person model)
│   ├── bench_insert.c          # INSERT benchmark
│   ├── bench_select.c          # SELECT benchmark
│   ├── bench_update.c          # UPDATE benchmark
│   ├── bench_transaction.c     # Transaction benchmark
│   └── bench_pool.c            # Connection pool throughput
├── fuzzers/                    # LLVM fuzzer targets (fuzz_builder, fuzz_dialect)
├── tests/                      # 30 CTest suites + benchmarks & integration binaries
├── examples/                   # Usage examples
└── docs/                       # Architecture & design specifications
```

## Core Data Flow

```
User Code
    │
    ▼
corm_open("sqlite3://:memory:", &db)        ← DSN parsing → backend selection
    │
    ▼
corm_register_model(db, &user_model)         ← Hash table insert (table_name → model)
    │
    ▼
corm_auto_migrate(db, models[], n)           ← CREATE TABLE per model
    │
    ▼
corm_query_new(db, model)                    ← Allocate query state (strbufs for fragments)
    │
    ├─ corm_query_select(q, "name")
    ├─ corm_query_where(q, "age > ?")
    ├─ corm_query_bind(q, {.v.i = 18})
    ├─ corm_query_order(q, "name ASC")
    │
    ▼
corm_find(q, &result)                        ← corm_build_sql() → backend->query()
    │
    ▼
corm_result_next(r) / corm_result_int()      ← Iterate rows, typed access
```

## Key Components

### 1. Connection (`corm.c`)

**DSN Parsing**: URI parser recognizes `sqlite3://`, `sqlite://`, `mysql://`, `postgres://`, `postgresql://`, `mongodb://`, `mongodb+srv://`, `oracle://`, and `oci://` (plain paths and `:memory:` default to SQLite3; unknown schemes fail closed with `CORM_ERR_DSN`).

**struct corm** (defined in `src/internal/corm_internal.h:164` — condensed):
```c
struct corm {
    uint32_t              abi_version;   /* Runtime ABI check */
    corm_backend_t*       backend;       /* Per-db ops copy with locked wrappers */
    const corm_backend_t* backend_real;  /* Static backend ops backing the copy */
    corm_backend_t        backend_ops;   /* exec/query replaced with locked wrappers */
    pthread_mutex_t       backend_lock;  /* Recursive: serializes backend traffic,
                                            tx bookkeeping and async_inflight */
    void*                 conn;          /* Backend-specific handle (sqlite3*/PGconn*) */
    corm_config_t         config;        /* Connection pool settings */
    corm_registry_t       registry;      /* table_name -> corm_model_t* hash table */
    /* error state; cached last_id/rows_affected; logger; stmt_cache;
       per-connection allocator hooks; owning_pool; nested-tx state;
       attached query cache + dirty-table tracking */
};
```

The `backend` pointer references `backend_ops`, a per-connection copy of the static backend vtable whose `exec`/`query` slots are wrapped with `backend_lock`. The `last_insert_id_val` and `rows_affected_val` fields cache values from the last exec/query call so they can be retrieved later via `backend->last_insert_id()` and `backend->rows_affected()`.

### 2. Model Registry (`model.c`)

Uses two hash tables (via `internal/hash.h`) for O(1) lookup:
- `models_by_table`: table_name → corm_model_t*
- `models_by_name`: struct_type_name → corm_model_t* (reserved)

**Field Value Mapping**: `corm_field_get_value()` and `corm_field_set_value()` use `field->offset` (from `offsetof()`) to compute the address of each field within a struct instance. Values are packed into `corm_value_t` unions before passing to the backend layer.

Memory ownership:
- **Registry does NOT own** `corm_model_t` and `corm_field_t` memory — these are typically static or stack-allocated by the user
- Registry DOES own hash entry keys (strdup'd) and entries themselves

### 3. Query Builder (`query.c` / `query_where.c`)

Assembles SQL from fragments stored in `corm_strbuf_t` members:

| Member | Purpose |
|---|---|
| `select_cols` | Column list for SELECT |
| `where` | WHERE condition (AND/OR chaining) |
| `order` | ORDER BY clause |
| `group` | GROUP BY clause |
| `having` | HAVING condition |
| `joins` | JOIN clauses |
| `set_clause` | SET assignments for UPDATE |
| `params[]` | Bound parameter values (dynamic array) |

**Execution flow** (e.g., `corm_find`):
1. Call `corm_build_sql(q, &sql, backend_type)` to assemble complete SQL
2. Call `backend->query(db, sql_cstr, params, param_count, &result)`
3. Backend fills `corm_result_t` with column metadata and row data

**Design note**: `corm_query_where()` and `corm_query_or_where()` accept variadic args in signature but do NOT process them — users must use `corm_query_bind()` for parameterized conditions. This was a deliberate fix after a UB bug was discovered.

### 4. SQL Builder (`builder.c` / `builder_insert.c` / `builder_placeholder.c`)

`corm_build_sql()` generates SQL from query state. Key design decisions:

- **Identifier quoting**: All table and field names are wrapped via `corm__builder_qident()` which calls `corm_append_quoted_ident()` — prevents SQL injection on structural elements
- **Placeholder strategy**: INSERT/UPDATE use `?` (SQLite/MySQL) or `$1, $2` (PostgreSQL) based on `corm_dialect_placeholder_str(bt, index, buf, bufsz)`
- **LIMIT/OFFSET**: All backends use inline literal integers — limits and offsets are always set programmatically, never from user input, so there is no injection risk. This avoids PostgreSQL `$n` placeholder complexity.
- **UPDATE SET**: Two paths — if `set_clause` has content, it scans for `?` and replaces with dialect placeholders; otherwise iterates non-PK fields

### 5. Migration & Index Management (`migration.c`)

`corm_auto_migrate()` creates tables and missing columns from model definitions. Generated SQL:

1. Starts with `CREATE TABLE IF NOT EXISTS <quoted_table_name> (`
2. For each field:
   - Quoted column name + dialect type name
   - If AUTOINC: uses `corm_dialect_autoinc()` (e.g., `SERIAL PRIMARY KEY` for PG, `AUTO_INCREMENT` for MySQL, `INTEGER PRIMARY KEY AUTOINCREMENT` for SQLite)
   - If NOT_NULL: appends `NOT NULL`
   - If UNIQUE: appends `UNIQUE`
   - If default_value set: appends `DEFAULT <value>`
   - If PRIMARY KEY (non-autoinc): appends `PRIMARY KEY`
3. If composite primary key is specified (`primary_key_count > 1`), appends `PRIMARY KEY (col1, col2)` table constraint.
4. Ends with `)`

**Index Migration**:
- `corm_create_index()` generates `CREATE [UNIQUE] INDEX IF NOT EXISTS <name> ON <table> (<column>)`.
- `corm_drop_index()` generates `DROP INDEX <name>`.
- The backend `describe_indexes()` vtable hook inspects database catalog/PRAGMA tables. There is no standalone `corm_describe_indexes()` public function.
- `corm_auto_migrate()` creates indexes for fields carrying `CORM_FLAG_INDEX` (`src/migration.c:329`). There is no standalone `corm_auto_migrate_indexes()` public function, and no automatic dropping of redundant indexes.

### 6. Dialect Abstraction (`dialect.c`)

Provides backend-specific SQL fragments:

| Function | SQLite | MySQL | PostgreSQL | MongoDB |
|---|---|---|---|---|
| `corm_dialect_quote()` | `"` | `` ` `` | `"` | (empty — not used) |
| `corm_dialect_placeholder_str()` | `?` | `?` | `$n` | n/a (structured hooks) |
| `corm_dialect_autoinc()` | `INTEGER PRIMARY KEY AUTOINCREMENT` | `INTEGER AUTO_INCREMENT` | `BIGSERIAL PRIMARY KEY` | (empty — not used) |
| (inlined in `builder.c`) | `LIMIT %d OFFSET %d` (all backends use literal integers; no standalone dialect helper) | | | n/a |
| `corm_dialect_if_not_exists()` | `IF NOT EXISTS` | `IF NOT EXISTS` | `IF NOT EXISTS` | n/a (no DDL) |
| `corm_dialect_type_name_str()` | INTEGER/REAL/TEXT/BLOB/DATETIME | INT/BIGINT/FLOAT/DOUBLE/VARCHAR(n)/TEXT/BLOB/TINYINT(1)/DATETIME/JSON | INTEGER/BIGINT/REAL/DOUBLE PRECISION/VARCHAR(n)/TEXT/BYTEA/BOOLEAN/TIMESTAMP/JSONB | n/a (BSON types below) |

The full per-field mapping for all 11 `corm_field_type_t` values (including `CORM_JSONB`) is in README.md §"Supported Types". MongoDB uses structured BSON hooks rather than SQL DDL: values are stored as BSON int64 (`CORM_INT`/`CORM_INT64`/`CORM_DATETIME`), double (`CORM_FLOAT`/`CORM_DOUBLE`), bool, UTF-8 string (`CORM_STRING`/`CORM_TEXT`/`CORM_JSON`/`CORM_JSONB`), or binary (`CORM_BLOB`) — see `src/backend/mongodb/mongodb.c` and `src/backend/mongodb/mongodb_crud.c`. On read, SQL backends infer `corm_value_t.type`: SQLite/MySQL return `CORM_INT64` for BOOL columns, and JSON/JSONB returns as `CORM_JSON` (PostgreSQL/MySQL) or `CORM_TEXT` (SQLite).

### 7. Backend Vtable Pattern

Each backend implements `corm_backend_t`:

```c
typedef struct corm_backend {
    size_t struct_size; /* sizeof(corm_backend_t) (CORM_BACKEND_HEADER) */
    uint32_t abi_version; /* CORM_ABI_VERSION (or 0 to skip) */
    const char* name;
    corm_backend_type_t type;
    /* connection lifecycle */
    corm_err_t (*open)(corm_t*, const char*);
    corm_err_t (*close)(corm_t*);
    corm_err_t (*ping)(corm_t*);
    /* SQL execution */
    corm_err_t (*exec)(corm_t*, const char*, corm_value_t*, int);
    corm_err_t (*query)(corm_t*, const char*, corm_value_t*, int, corm_result_t**);
    corm_err_t (*exec2)(corm_t*, const char*, corm_value_t*, int,
                        int64_t*, int*);  /* atomic exec + attribution; required in-tree */
    /* transactions */
    corm_err_t (*begin)(corm_t*);
    corm_err_t (*commit)(corm_t*);
    corm_err_t (*rollback)(corm_t*);
    /* utility / introspection */
    size_t (*escape_string)(corm_t*, char*, const char*, size_t);
    int64_t (*last_insert_id)(corm_t*);
    int (*rows_affected)(corm_t*);
    corm_err_t (*describe_table)(corm_t*, const char*, corm_column_info_t**, int*);
    corm_err_t (*describe_indexes)(corm_t*, const char*, corm_index_info_t**, int*);
    corm_err_t (*advisory_lock)(corm_t*, int64_t);
    corm_err_t (*advisory_unlock)(corm_t*, int64_t);
    /* optional structured hooks for non-SQL backends (NULL = use SQL builder) */
    corm_err_t (*find_query)(corm_t*, const corm_query_t*, corm_result_t**);
    corm_err_t (*insert_record)(corm_t*, const corm_model_t*, const void*, int64_t*);
    corm_err_t (*insert_batch)(corm_t*, const corm_model_t*, const void*, int, int*);
    corm_err_t (*update_query)(corm_t*, const corm_query_t*, int*);
    corm_err_t (*delete_query)(corm_t*, const corm_query_t*, int*);
    corm_err_t (*aggregate_query)(corm_t*, const corm_query_t*, corm_agg_op_t,
                                  const char*, corm_value_t*);
    corm_err_t (*ensure_model)(corm_t*, const corm_model_t*);
    corm_err_t (*create_index)(corm_t*, const char*, const char*, const char*, unsigned int);
    corm_err_t (*drop_index)(corm_t*, const char*, const char*);
    void (*interrupt)(corm_t*);
} corm_backend_t;
```

**Registration**: Each backend file defines a static `corm_backend_t` instance and registers it via `__attribute__((constructor))`. For environments without constructors, `corm_init()` (`src/core/corm.c`) registers every compiled-in backend. The individual `corm_register_<backend>_backend()` functions are internal symbols, not declared in the public headers.

**Stub backends**: When a backend library is not found at build time, stub implementations with NULL function pointers are compiled in. `corm_open_with_config()` checks `db->backend->open != NULL` before calling.

#### Backend-Specific Notes

**SQLite3** (`backend/sqlite3/sqlite3.c`):
- Uses `sqlite3_prepare_v2` + `sqlite3_step` pattern (not `sqlite3_exec` for queries)
- Query results are materialized in two passes: first counts rows, then fetches all data
- Column types determined during first row fetch (after `sqlite3_reset`, column type info is lost)
- WAL mode enabled for better concurrency
- Foreign keys enabled via PRAGMA
- `describe_indexes` uses `PRAGMA index_list` and `PRAGMA index_info`

**MySQL** (`backend/mysql/mysql.c`):
- Uses `mysql_stmt_prepare` + `mysql_stmt_bind_param`/`mysql_stmt_bind_result` for prepared statements
- Parameter binding converts `corm_value_t` to MYSQL_BIND structures
- Result fetching uses `mysql_stmt_fetch` with column buffers
- `describe_indexes` queries `INFORMATION_SCHEMA.STATISTICS`

**PostgreSQL** (`backend/postgres/postgres.c`):
- Uses `PQprepare` + `PQexecPrepared` / `PQexecParams` for parameterized statements
- Internal LRU statement cache assigns unique statement names (`stmt_1`, `stmt_2`) to optimize repeated queries
- Parameters passed as `const char**` array with type OIDs
- `PQcmdTuples()` captured after exec/query to implement `rows_affected()`
- Memory leak fixed: `char **tmp_strs` array tracks all strdup'd param strings, freed after execution
- `describe_indexes` queries `pg_indexes` system catalog table

**Oracle** (`backend/oracle/`):
- Uses ODPI-C (`dpiConn`, `dpiStmt`, `dpiVar`) with `:1`, `:2` positional placeholders and double-quoted identifiers
- Maps `ORA-*` codes (`corm_map_oracle_error()`), preserves `CORM_BLOB` (`LONG_RAW`), `CORM_DATETIME` UTC epochs, `NUMBER(19)` int64 precision, and `CORM_JSON`
- Uses autonomous transactions around `DBMS_LOCK.ALLOCATE_UNIQUE` and idempotent index DDL

### 8. Result Set (`result.c`)

**Reference counting**: `corm_result_t` has a `refcount` field. Created with refcount=1, incremented by `corm_result_retain()`, decremented by `corm_result_release()`. When refcount reaches 0, all owned memory (row data, column names, strings, blobs) is freed.

**Row storage**: `corm_value_t** rows` — each row is an array of `corm_value_t`. Text and blob values are heap-allocated (strdup/malloc) and freed during release. Integer/double/bool values are stored inline in the union.

**Column type detection**: Backends populate `column_types[]` during result creation. SQLite determines types from first row's `sqlite3_column_type()` because post-reset returns SQLITE_NULL.

### 9. Soft Delete (`query.c` / `model.h`)

The soft delete mechanism marks rows as deleted without physical removal:

1. **Field flag**: A model field tagged with `CORM_FLAG_SOFT_DELETE` identifies the "deleted at" timestamp column.
2. **Delete conversion**: `corm_delete()` detects the flag and generates `UPDATE table SET deleted_at = <now> WHERE ...` instead of `DELETE FROM`.
3. **Auto-filtering**: `corm_find()` and `corm_first()` automatically append `AND <soft_delete_col> IS NULL` to the WHERE clause.
4. **Unscoped bypass**: `corm_query_unscoped(q)` clears the soft-delete filter, allowing queries to see soft-deleted rows.

The auto-filter is applied in `corm_build_sql()` when:
- The model has a field with `CORM_FLAG_SOFT_DELETE`
- `corm_query_unscoped()` has NOT been called on the query
- The operation is SELECT (via `corm_find`/`corm_first`) or DELETE (via `corm_delete`)

### 10. Hooks (`query.c`)

Model hooks provide lifecycle callbacks for CRUD operations. Hooks are defined as function pointers in `corm_model_t`:

| Hook | Signature | Triggered by |
|---|---|---|
| `before_create` | `corm_err_t (*)(corm_t*, corm_model_t*, void*)` | `corm_create()` / `corm_create_one()` |
| `after_create` | `corm_err_t (*)(corm_t*, corm_model_t*, void*)` | After successful INSERT |
| `before_update` | `corm_err_t (*)(corm_t*, corm_model_t*, void*)` | `corm_update()` |
| `after_update` | `corm_err_t (*)(corm_t*, corm_model_t*, void*)` | After successful UPDATE |
| `before_delete` | `corm_err_t (*)(corm_t*, corm_model_t*, void*)` | `corm_delete()` |
| `after_delete` | `corm_err_t (*)(corm_t*, corm_model_t*, void*)` | After successful DELETE |
| `after_find` | `corm_err_t (*)(corm_t*, corm_model_t*, void*)` | After row data is read into struct |

**Execution flow**: Hooks run in the order: `before_*` → execute SQL → `after_*`. If a `before_*` hook returns non-OK, the SQL execution is skipped. The `void*` argument is the record being operated on, cast to the model's struct type.

### 11. Connection Pool (`internal/pool.c` / `internal/pool_wait.c` / `include/corm/pool.h`)

The connection pool manages reuse of database connections with high-performance concurrent locking:

- **Public API**: `corm_pool_create()`, `corm_pool_acquire()`, `corm_pool_try_acquire()`, `corm_pool_release()`, `corm_pool_destroy()`
- **Max connections**: Guarded by `max_open_conns` in `corm_config_t`. Reaching the limit causes `acquire` to wait or timed-wait on a condition variable.
- **Idle management**: `max_idle_conns` controls how many connections remain open after release. Excess idle connections are closed.
  A value of `0` means "unlimited idle connections"; use a positive value to cap
  the number of connections kept open after release.
- **Idle timeout reclamation**: `idle_timeout_ms` — idle connections older than this threshold are reclaimed automatically upon acquire or periodic pool sweeps.
- **Lifetime limit**: `conn_max_lifetime_ms` — connections older than this are closed and replaced on next acquire.
- **Lock Granularity Optimization**: All slow network and disk I/O operations (`corm_ping`, connection creation, and retry sleeps) are executed *outside* the pool mutex. Slots are atomically reserved/released under lock, ensuring ultra-low lock contention.
- **Leak-Free Safety**: Node memory allocation failures during release trigger immediate connection teardown and counter decrements to prevent resource leaks.

`corm_open_with_config()` internally uses the pool when `max_open_conns > 0`.

### 12. Batch Operations & Sharding (`query.c` / `builder.c`)

- **Parameter Limit Awareness**: `corm_create_batch()` calculates total bound parameters (`record_count * column_count`). If parameter count exceeds backend limits (SQLite: 900, PostgreSQL: 10000, MySQL: 65535), batch operations are automatically split into smaller sub-batches executed sequentially inside a single transaction.
- **Batch Primary Keys**: `corm_update_batch()` and `corm_delete_batch()` match records by single or composite primary keys. `corm_delete_batch()` respects `CORM_FLAG_SOFT_DELETE`.

### 13. Relation Preloading (`query.c`)

- **Eager Loading**: `corm_query_preload(q, "relation_table")` registers relation tables for eager preloading.
- **Relation Types**: Supports `CORM_REL_HAS_ONE`, `CORM_REL_HAS_MANY`, and `CORM_REL_BELONGS_TO`.
- **N+1 Avoidance**: Preload queries perform single batch `IN (...)` SQL queries to fetch all related records in a single round-trip, attaching results to parent record result sets.

### 14. Prepared Statement Cache (`internal/stmt_cache.c`)

The statement cache stores backend-specific prepared statement handles keyed by SQL text:

- **LRU eviction**: A doubly-linked list tracks usage order. When `max_capacity` is reached, the least recently used entry is evicted.
- **Thread Safety**: Access to the cache (`get`, `put`, `remove`, `destroy`) is protected by a `pthread_mutex_t` mutex.
- **Hash table / Linked list**: Double linked-list combined with string key lookup provides O(1) LRU promotion and eviction.

### 15. Logger (`corm.c`)

The pluggable logger intercepts all SQL execution events:

- **Installation**: `corm_set_logger(db, callback_fn, user_data)`
- **Callback type**: `void (*corm_logger_fn)(corm_log_level_t level, const char* sql, uint64_t elapsed_us, void* user_data)`
- **Log levels**: `CORM_LOG_DEBUG`, `CORM_LOG_INFO`, `CORM_LOG_WARN`, `CORM_LOG_ERROR`
- **Timing**: `elapsed_us` measures microseconds between SQL submission and completion
- **Coverage**: Both `corm_exec()` and `corm_raw()` invoke the logger. All backend exec/query operations are timed.

### 16. Benchmarking & Fuzzing (`tests/bench_crud.c`, `fuzzers/`)

- **CRUD Benchmark**: `bench_crud.c` measures execution latency and throughput for CORM operations vs raw backend driver handles (e.g., SQLite3).
- **LLVM Fuzzing**: `fuzzers/fuzz_builder.c` and `fuzzers/fuzz_dialect.c` provide entry points for LLVMFuzzer (`LLVMFuzzerTestOneInput`) to test query builder stability and dialect quoting against arbitrary inputs. Enabled via `CORM_ENABLE_BENCHMARKS=ON`.

### 17. Expression Tree (`src/expression.c` / `include/corm/expr.h`)

The expression tree provides an AST-based alternative to raw SQL WHERE strings:

```
corm_expr_t
├── CORM_EXPR_COLUMN   — bare column reference
├── CORM_EXPR_LITERAL  — value literal (int, text, blob, bool, null)
├── CORM_EXPR_BINOP    — binary operation (=, <>, >, >=, <, <=, LIKE, AND, OR)
├── CORM_EXPR_UNOP     — unary operation (IS NULL, IS NOT NULL)
└── CORM_EXPR_NOT      — logical NOT
```

**Rendering**: `corm_expr_render(expr, sql_buf, backend_type, &param_idx)` walks the AST and emits SQL with dialect-aware placeholders (`?` for SQLite/MySQL, `$N` for PostgreSQL). Integer and boolean literals are inlined directly; text/blob literals become placeholders.

**Param binding**: `corm_expr_bind_params(expr, query)` collects placeholder-bound literals into the query's param array. Only TEXT/BLOB/JSON types need binding — INT/BOOL/DATETIME are rendered inline.

**Integration**: `corm_query_where_expr(q, expr)` stores the expression on the query. `builder.c` checks `q->expr_where` first and falls back to `q->where` string if the expression is NULL.

### 18. Async Future (`src/async.c` / `src/future.c` / `include/corm/future.h`)

Async queries use per-future pthread workers:

```
corm_query_async(query, &future)
    │
    ├─ Deep-copy query strbufs and params into corm_future_t
    ├─ Steal params from original query (caller must NOT free)
    ├─ Start worker thread
    └─ Return immediately
         │
         ▼
    worker thread:
    ├─ Build SQL via corm_build_sql()
    ├─ Execute via backend->query() or backend->exec()
    ├─ Store result or error in future
    ├─ Set completed=1 under mutex lock
    └─ Broadcast condvar
         │
         ▼
    corm_future_wait(future) ← blocks on condvar until completed=1
```

**Thread safety**: The `completed` flag is written under `future->lock` and read under the same lock in `corm_future_wait()`, preventing TSan data races. `pthread_join()` in `corm_future_free()` ensures the worker thread is reaped.

### 19. Arena Allocator (`src/memory/`) — experimental

> [!WARNING]
> Not part of the `corm` library target: `src/memory/*.c` is compiled only into `test_arena`, and the arena headers are excluded from `make install`. Consumers must add these sources to their own build.

Three allocator types for different allocation patterns:

**Arena** (`arena.c`) — bump-pointer allocator:
- `corm_arena_create(capacity, &arena)` — allocates initial buffer
- `corm_arena_alloc(arena, size)` — O(1) bump; auto-grows buffer (doubles)
- `corm_arena_reset(arena)` — O(1) by advancing pointer; no per-block free
- `corm_arena_destroy(arena)` — frees entire buffer

**Object Pool** (`pool_alloc.c`) — fixed-size pre-allocated pool:
- `corm_objpool_create(obj_size, count, &pool)` — pre-allocates N objects
- `corm_objpool_alloc(pool)` — O(1) from free list
- `corm_objpool_free(pool, obj)` — O(1) back to free list

**Slab Allocator** (`slab.c`) — multi-size-class free lists:
- Classes: 16B, 32B, 64B, ..., 8KB (powers of 2)
- Oversized allocs fall back to `malloc()`
- `corm_slab_alloc(slab, size)` — finds smallest fitting class

### 20. Schema Metadata (`src/model_schema.c` / `src/model_json.c` / `include/corm/model_schema.h`)

Four serialization formats for model records:

**JSON** (`corm_model_to_json` / `corm_model_from_json`):
- Two-pass approach: first pass calculates exact buffer length, second pass writes
- Minimal hand-rolled tokenizer (no external deps)
- Handles strings with escape sequences, numbers, true/false/null
- Text fields are strdup'd during decode; caller owns the output buffer

**Protocol Buffers** (`corm_model_to_proto`):
- Emits `.proto` message definition with PascalCase message name
- Maps CORM types to protobuf scalar types (int32, int64, string, bool, etc.)
- Returns -1 on truncation, positive byte count on success

**OpenAPI 3.0** (`corm_model_to_openapi`):
- Emits JSON schema fragment with `type`, `properties`, `required` array
- Datetime fields get `format: date-time`
- Supports `description` field metadata

### 21. Error System (`include/corm/types.h`)

Hex error codes replace negative integers: `0xXYZZ` where XX = category, ZZ = sub-code.

| Category | Range | Meaning |
|---|---|---|
| Memory | `0x01xx` | Allocation failures |
| Connection | `0x02xx` | Connect/auth/reset/closed |
| Query | `0x03xx` | Execution/dup/notnull/constraint/timeout |
| Schema | `0x04xx` | Notfound/mismatch/backend |
| Type | `0x05xx` | Type/null/bounds |
| Transaction | `0x06xx` | Nested/tx errors |
| Pool | `0x07xx` | Pool/lock errors |
| Driver | `0x08xx` | Registration errors |
| Generic | `0xFF00` | Catch-all |
| Abort | `0x8000` | Assertion failure |

`corm_error_t` struct carries `code`, `message`, `sql`, `backend`, `os_errno`. `corm_get_error(db)` returns a pointer to the most recent error.

### 22. ABI Version (`include/corm/types.h`)

Runtime ABI safety for shared-library usage (`libcorm.so.1`, `SOVERSION 1`):

- `CORM_VERSION_STRING "1.0.0"` and `CORM_ABI_VERSION 4` in `include/corm/types.h`
- Public handles (`corm_t`, `corm_query_t`, `corm_result_t`, `corm_future_t`, `corm_pool_t`, `corm_tx_t`, `corm_cache_t`, `corm_migrator_t`) are opaque in 1.0.0
- `corm_version()`, `corm_library_abi_version()`, `corm_abi_version(db)`
- `corm_check_abi(db)` — returns `CORM_OK` (0) if both runtime library and handle match `CORM_ABI_VERSION`, `CORM_ERR_MISMATCH` otherwise

### 23. Internal Utilities

**strbuf.h** — Dynamic string buffer for SQL assembly:
- Exponential growth (doubling from initial 64 bytes)
- `append()`, `appendn()`, `appendf()` (printf-style)
- `clear()` resets length to 0 without freeing buffer
- Used by query builder fragments and SQL builder

**hash.h** — Simple string-keyed hash table:
- djb2 hash algorithm
- Separate chaining for collision resolution
- Buckets initialized to size 32
- Used by model registry (table_name → model mapping)

## Adding a New Backend

1. Create `src/backend/<name>/<name>.c`
2. Implement all `corm_backend_t` function pointers
3. Define a static `corm_backend_t` instance with `.name` and `.type`
4. Add `__attribute__((constructor))` registration OR expose `corm_register_<name>_backend()`
5. Add `#ifdef CORM_HAVE_<NAME>` guards for optional compilation
6. Update `CMakeLists.txt`:
   - Find dependency (find_library/find_package)
   - Add `-DCORM_HAVE_<NAME>` definition when found
   - Add source file to `CORM_SOURCES`
   - Link library to `corm` target
7. Update `include/corm/backend.h`: add `CORM_BACKEND_<NAME>` to `corm_backend_type_t` enum
8. Update `dialect.c`: add case for new backend in `corm_dialect_quote()`, `corm_dialect_placeholder_str()`, `corm_dialect_type_name_str()`, etc. (LIMIT/OFFSET is emitted inline in `builder.c`.)
9. Write tests in `tests/test_<name>.c`

## Design Decisions

### Why vtable dispatch over inheritance?
C doesn't have OOP. The vtable pattern (function pointer struct) provides polymorphism with minimal overhead — just one pointer dereference per backend call.

### Why struct offsets instead of reflection?
C has no runtime reflection. `offsetof()` computed at compile time gives zero-cost field access. The `CORM_FIELD` macro hides the boilerplate.

### Why two-pass query materialization (SQLite)?
SQLite's `sqlite3_column_type()` returns meaningful data only while the statement is stepped. After `sqlite3_reset()`, all columns return SQLITE_NULL. So we step once to count rows and detect types, then reset and step again to collect data.

### Why no variadic params in where()?
Early versions used `va_arg(ap, corm_value_t)` which caused undefined behavior when called with no variadic arguments. The fix was to remove the variadic body entirely and require explicit `corm_query_bind()` calls. This is safer and more explicit.

### Why static linking for backends?
Shared library backends would require `dlopen`/`dlsym` and `.so` deployment. Static linking with `__attribute__((constructor))` auto-registers backends at load time. Users link `libcorm.a` and get all available backends automatically.

### Why expression tree over raw strings?
Raw SQL strings in WHERE clauses are prone to injection and typos. The expression tree provides compile-time type safety, automatic parameter binding, and dialect-aware placeholder generation. The renderer is a pure visitor — it mutates no state.

### Why per-future pthread workers over a thread pool?
Per-future threads simplify the API: each future is independent, no queue ordering surprises, and cancellation is just `pthread_join`. A shared pool would need task queues, reference counting, and lifetime management across threads. For CORM's use case (bursty queries, not continuous streaming), the overhead of thread creation is acceptable.

### Why arena-backed query/result types?
Experimental (see §19; not part of `libcorm`). CORM queries allocate N strbufs, M params, and result rows from the heap. Arena-backed types do a single allocation and O(1) reset, reducing malloc overhead dramatically in hot loops. The arena layout means `corm_arena_query_free()` is a single `free()` call instead of N individual frees.
