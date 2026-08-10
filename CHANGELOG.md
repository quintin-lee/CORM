# Changelog

All notable changes to CORM will be documented in this file.

## [Unreleased]

### Added
- Distributed advisory lock hooks (`advisory_lock`, `advisory_unlock`) to `corm_backend_t` virtual method table (implemented for PostgreSQL and MySQL)
- Parameterized raw query API `corm_raw_params()` for executing custom SELECT queries with typed parameters
- Hash table dynamic rehash (`corm_hash_rehash`) when load factor > 0.75 in `hash.h`
- O(1) hash bucket index (djb2) in prepared statement cache `corm_stmt_cache_t`
- Fast-path batch deletion (`DELETE FROM ... WHERE pk IN (...)`) for single primary key models without hooks
- Comprehensive optimization test suite `tests/test_optimization.c`
- Custom backend driver development guide `docs/BACKEND_DRIVER_GUIDE.md`

### Changed
- Refactored `src/query.c` (1340 lines) into three focused modules: `query.c` (builder), `query_exec.c` (exec/aggregates), `query_batch.c` (batch ops)
- Consolidated parameter binding in PostgreSQL backend into `pg_bind_params` helper, replacing duplicate allocations with `corm_allocator` calls
- Consolidated query execution scaffolding (`corm_exec_scaffold`) in `src/corm.c` for timing, error reporting, and logging
- Consolidated result set memory allocation into single contiguous block allocation (`r->_data_block`) to reduce N heap allocations to 1
- Removed misleading variadic parameter (`...`) signatures from `corm_query_where()` and `corm_query_or_where()`
- Removed hardcoded `STATIC` from `add_library(corm)` in `CMakeLists.txt` to support `BUILD_SHARED_LIBS=ON`

### Fixed
- **Memory Allocator Consistency**: Replaced raw `calloc`/`free`/`strdup` with `corm_calloc`/`corm_free`/`corm_strdup` in `src/corm.c` and `src/model.c`
- **SQL Injection**: Rewrote all string-formatted SQL queries in `src/migrator.c` to use parameterized queries (`corm_exec_params` and `corm_raw_params`)
- **Placeholder Parser**: Replaced naive `strchr('?')` in `src/builder.c` with quote-aware scanner `find_next_placeholder()` to avoid treating `?` inside string literals as placeholders
- **Datetime Validation**: Added return value check for `timegm()` in `src/datetime.c` to handle invalid date strings correctly
- Index management API: `corm_create_index()`, `corm_drop_index()`, `corm_describe_indexes()`, `corm_auto_migrate_indexes()`, `corm_index_info_free()` with `CORM_FLAG_INDEX`
- Extended data types: `CORM_DATETIME` and `CORM_JSON` with conversion helpers and dialect type mappings
- Query Builder aggregate functions: `corm_query_sum()`, `corm_query_avg()`, `corm_query_min()`, `corm_query_max()`
- Query Builder expression SET API: `corm_query_set_expr()` for field modification expressions (e.g., `views = views + 1`)
- Composite primary key support: multi-column primary keys with multi-column WHERE and RETURNING clause generation
- Eager relation preloading: extended `corm_find()` preload to support `CORM_REL_BELONGS_TO` alongside `HAS_ONE` and `HAS_MANY` via batch `IN`-clause queries
- Automatic batch sharding: `corm_create_batch()` automatically caps `batch_size` according to backend parameter limits (SQLite: 900, PostgreSQL: 10000, MySQL: 65535)
- Connection pool idle timeout: `idle_timeout_ms` connection reclamation and creation timestamp tracking in idle nodes
- PostgreSQL prepared statement caching: backend prepared statement cache using `PQprepare` and `PQexecPrepared`
- C++ compatibility & isolation: `extern "C"` header guards and backend-specific transaction isolation level support
- Benchmarks and fuzzers: `bench_crud` benchmark suite and LLVM fuzzer entry points (`fuzz_builder`, `fuzz_dialect`)
- CI & Integration tests: `test_pool_torture` concurrent pool stress test, real-DB integration test targets (`test_mysql_integration`, `test_postgres_integration`), and `clang-tidy` static analysis CI job
- Multi-backend support: SQLite3, MySQL, PostgreSQL via vtable dispatch
- Auto-migration: `corm_auto_migrate()` creates tables from model definitions
- Insert hooks: `before_create`, `after_create`, `before_batch_create`, `after_batch_create`
- Update hooks: `before_update`, `after_update`
- Delete hooks: `before_delete`, `after_delete`
- Find hook: `after_find`
- Soft delete: `CORM_FLAG_SOFT_DELETE` — `corm_delete()` turns into UPDATE, `corm_find()` auto-filters deleted rows, `corm_query_unscoped()` bypasses filter
- Connection pool: `corm_pool_create()`, `corm_pool_acquire()`, `corm_pool_release()`, `corm_pool_destroy()` — configurable max/idle conns, lifetime, and idle timeout
- Prepared statement cache: LRU cache with TTL and max capacity
- Pluggable logger: `corm_set_logger()` with per-execution timing and log levels
- Savepoint support: `corm_savepoint()`, `corm_rollback_to()`, `corm_release_savepoint()`
- Predicate queries: `corm_query_where_in()`, `corm_query_where_between()`, `corm_query_where_null()`, `corm_query_where_not_null()`
- JOIN support: `corm_query_join()` with arbitrary join types
- Batch insert: `corm_create_batch()` inserts multiple rows in one statement with parameter overflow protection
- PostgreSQL example program: `examples/postgres_example.c` demonstrates model registration, auto-migration with SERIAL PKs, Query Builder with COUNT, and `corm_transaction()` closures
- Custom memory allocator injection: `corm_set_allocator()` enables custom allocation hooks (`jemalloc`, `tcmalloc`, `mimalloc`)
- RAII scope cleanup: `CORM_AUTO_QUERY` and `CORM_AUTO_RESULT` provide compiler-supported automatic scope guards for query and result pointers
- Transaction closure helper: `corm_transaction()` executes closure functions inside automatic BEGIN/COMMIT/ROLLBACK blocks
- Model schema validation: `corm_validate_model()` validates table names, identifier formats, struct sizes, and duplicate field names upon registration
- Query DISTINCT API: `corm_query_distinct()` adds `DISTINCT` keyword to generated SELECT SQL
- Query COUNT API: `corm_query_count()` calculates row count using current query filters
- Migration composite primary key: `corm_auto_migrate()` detects multiple `CORM_FLAG_PRIMARY` fields and generates table-level `PRIMARY KEY (col1, col2)` constraints
- Connection pool concurrency: optimized lock granularity by executing network/disk I/O (`corm_ping`, connection creation, and retry sleeps) outside the pool mutex lock
- Statement cache thread safety: added `pthread_mutex_t` lock protection to `corm_stmt_cache_t`
- SQL security validation: added `corm_is_valid_identifier()` check to Query Builder field APIs (`where_null`, `where_not_null`, `where_in`, `where_between`, `set`, `preload`) to prevent SQL injection vulnerabilities
- Migration dynamic buffers: replaced static 512-byte SQL buffers in `corm_auto_migrate()` with dynamic `corm_strbuf_t` instances
- Relation Preload: updated `corm_query_preload()` to store relation table targets on `corm_query_t`
- CMake export: `cormConfig.cmake` and `pkg-config corm.pc` for downstream integration
- CI pipeline: GitHub Actions with GCC/Clang, Debug/Release, ASAN builds
- AddressSanitizer build option: `CORM_ENABLE_ASAN=ON`
- `.clang-format` config: explicit LLVM-based formatting standard checked in CI
- Convenience functions: `corm_find_all()`, `corm_create_one()`
- Field value helpers: `corm_field_get_value()`, `corm_field_set_value()`
- Error introspection: `corm_last_error()`, `corm_err_string()`
- Model/field lookup: `corm_find_model()`, `corm_find_field()`
- Public headers refactored into modular headers under `include/corm/`

### Changed
- **MySQL backend**: Replaced `mysql_query()` with prepared statements (`mysql_stmt_prepare` + `mysql_stmt_bind_param`) — parameterized queries now work correctly instead of ignoring parameter values
- **LIMIT/OFFSET**: All backends now use inline literal integers instead of PostgreSQL `$n` placeholders — avoids parameter binding mismatch and is safe since limits are never user-provided strings
- **corm_internal.h**: Reformatted struct members one per line for readability; fixed `corm_backet_t` typo to `corm_backend_t`
- **corm_pub.h** → modular headers: API split into `corm/types.h`, `corm/model.h`, `corm/query.h`, `corm/result.h`, `corm/config.h`, `corm/backend.h`, `corm/pool.h` under `include/corm/` — include `<corm/corm.h>` for the full API

### Fixed
- **query.c**: Fixed `corm_query_where` copy-paste bug — removed erroneous `q->op = CORM_OP_SELECT` inside where clause body
- **query.c**: Fixed `corm_query_or_where` — removed stale `(void)condition` that ignored the condition parameter
- **query.c**: Fixed variadic args UB in `corm_query_where` — removed broken `va_arg` usage, now requires explicit `corm_query_bind()`
- **query.c**: Fixed SQL injection in `corm_query_set` — field names now properly quoted via dialect-aware identifier quoting
- **sqlite3.c**: Fixed `sqlite_escape()` single-quote escaping bug — both branches checked `src[i] == '\''`, escape char was never inserted
- **postgres.c**: Fixed memory leak in `pg_exec`/`pg_query` parameter loop — each INT/FLOAT/DOUBLE param strdup leaked all but last allocation; replaced with `char **tmp_strs` array
- **postgres.c**: Implemented `pg_affected()` using `PQcmdTuples()` from last result instead of always returning 0
- **builder.c**: Added dialect-aware identifier quoting for all table/field references in generated SQL
- **migration.c**: Table name now quoted via `corm_dialect_quote()`
- **dialect.c**: `corm_dialect_limit_offset()` now returns dialect-specific formats
- **builder.c**: INSERT/UPDATE now use dialect-aware placeholders (`$1,$2` for PostgreSQL)
- **model.c**: Fixed heap corruption in `corm_model_registry_free()` — registry does not own static model/field memory
- **sqlite3.c**: Fixed column type detection after `sqlite3_reset()` — types queried post-reset returned SQLITE_NULL for all columns; fixed by determining types during first row fetch
- **corm_open_with_config()**: Added NULL backend function pointer guard — prevents crashes when backend library unavailable
- **All source files**: Applied clang-format LLVM style to eliminate all formatting violations caught by CI lint job

## [0.1.0] - 2026-07-22

### Initial Release
- Core library: connection management, model registry, query builder
- SQLite3 backend with full type support
- 4 test suites: core (5), model (13), query (8), sqlite (32) = 58 tests total
- Basic usage example
