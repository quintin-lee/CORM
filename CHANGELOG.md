# Changelog

All notable changes to CORM will be documented in this file.

## [Unreleased]

## [1.0.3] - 2026-12-14

### Added
- **core**: add `corm_exec_affected()` and `corm_exec_params_affected()` to execute raw / parameterized SQL and return backend rows-affected atomically under `backend_lock` (`f98988f`)
- **config/sqlite3**: append `raw_datetime_as_text` to `corm_config_t` (default `false`, 1.x ABI-compatible) to preserve SQLite `DATETIME`/`TIMESTAMP` TEXT cells verbatim as `CORM_TEXT` and preserve per-cell SQLite dynamic runtime types across mixed-type rows (`f98988f`)
- **pool**: add `corm_pool_acquire_timeout()` for per-call acquire timeouts (negative = pool default, 0 = block indefinitely) and `corm_pool_set_on_open()` dial-time hook (`d5ab2d7`)
- **pool**: default writable file-based SQLite pools to single-writer (`max_open_conns=1`, `max_idle_conns=1`) via `corm_config_t.sqlite_single_writer` (`CORM_SQLITE_SINGLE_WRITER_DEFAULT`/`ON`; opt-out via `CORM_SQLITE_SINGLE_WRITER_OFF`; `mode=ro`/`immutable=1` and shared-cache memory URIs unclamped) (`b6a735b`)
- **migrator**: support custom migration tracking table names (`9f84e94`)

### Changed
- **core/async**: make `corm_close()` / `corm_close_ptr()` deterministically cancel & interrupt incomplete in-flight async futures (`CORM_ERR_ABORTED`, bounded backoff re-interrupt), reject concurrent `corm_begin()` / `corm_tx_begin()` during close with `CORM_ERR_CLOSED`, join all async worker pthreads, and drain `async_inflight` to 0 before returning; `corm_future_free()` is safe before, concurrently with, or after `corm_close()` (`b6a735b`, `6c227c4`)
- **core/query**: extract `corm_dsn.c`, `corm_backend_locks.c`, and `corm_exec_record.c` from `corm.c`, split long functions in `builder.c`, fold `corm_tx_begin()` cleanup exits, and move query-private cache-eligibility scan outside `backend_lock` (`75fd021`, `2a22174`, `a2cee3f`, `1a2531e`, `9388fbf`, `0078991`, `87db4cb`)

### Fixed
- **pool**: match SQLite `file:` URIs case-insensitively, clamp empty `file:` temporary DBs unconditionally to single-writer, and cap dial-retry backoff sleep to the caller's remaining timeout deadline (`6b9988d`)
- **async/tx**: close `corm_begin()` / `corm_tx_begin()` vs `corm_close()` TOCTOU race and cap `async_wait_and_interrupt()` backoff retries (`6c227c4`); deep-copy error-context strbufs in async query clone (`9add017`); poison tx handle when isolation `SET` fails without rollback path (`0f05969`)
- **cache/tsan**: read `db->cache` under `backend_lock` in `corm_find` (`104c7f5`); bound cache codec encode & table-version keys by entry/byte budgets (`4e22e49`, `3fffbf9`, `6933549`); surface cache invalidation failures from migrator (`4c20ac6`)
- **backends/query/schema**: fail closed on SQLite param count mismatch (`11ac15e`), non-column-list SELECT clauses (`ea13acb`), mixing structured `set()` with raw `set_expr()` (`6d37f71`), NULL first-chunk column count comparisons (`0cb2ebf`), and `corm-gen` column overflow / unwritten output files (`47cd0f1`); refresh MySQL `last_insert_id`/`rows_affected` on query path (`4871152`); hex-encode BLOB fields and propagate datetime decode errors (`6455461`); escape field names in OpenAPI schema output (`bb0bc3f`)

### Documentation
- **docs**: expand `docs/THREAD_SAFETY.md` with full thread-safety, ownership, cross-thread pointer, `on_open_fn` lifetime/re-entrancy, and deterministic LIFO teardown matrix (`b6a735b`, `5792124`)

### Build & Tooling
- **cmake**: scope `format`, `check-format`, `check-tidy`, and `check-tidy-src` targets to top-level builds so `add_subdirectory()` / `FetchContent` embedding does not collide with parent targets (`87890a1`)
- **style**: report per-function nesting depth as advisory in `check_style_layout.py` (`33ead62`, `cd299a1`)

## [1.0.2] - 2026-12-14

### Added
- **migrator**: add directory loader, SHA-256 checksums, and baseline support (`f874f1a`)
- **tx**: expose corm_in_transaction and corm_tx_depth queries (`d182b48`)
- **result**: add corm_result_col_index for column lookup by name (`dce4d8c`)
- **sqlite3**: add optional backend backup hook and corm_backup API (`9fae804`)
- **pool**: guard isolated SQLite :memory: pools and add corm_pool_with_conn (`fcfb44c`)
- **core**: add rewrite_placeholders option for raw parameterized SQL (`9cdd895`)

### Fixed
- **scripts**: preserve leading porcelain status column in release.py dirty_files (`e5c81f2`)
- **scripts**: avoid consuming blank lines in release.py multiline regexes (`b45cc3b`)
- **migrator**: zero-fill SQL buffer via corm_calloc (`cc9f14a`)
- **tests**: guard _POSIX_C_SOURCE on macOS so mkdtemp is declared (`7789391`)

### Other
- **scripts**: add release preparation and verification script (scripts/release.py) (`5ab99cd`)

## [1.0.1] - 2026-12-14

### Fixed
- **Oracle error code & idempotent index DDL (`src/backend/oracle/`)**: Preserved the native `ORA-*` error code in `db->os_errno` after `corm_set_error()` in `corm_oracle_set_dpi_error()`, handled `ORA-01408` ("such column list already indexed") alongside `ORA-00955` in `oracle_create_index()` while clearing error state (`err_msg`, `last_error_sql`, `last_err`, `os_errno`), and verified `ORA-00001` `os_errno` propagation and `TIMESTAMP` round-trip in `test_oracle_integration`.

## [1.0.0] - 2026-12-13

First stable 1.0.0 release with a frozen ABI (`CORM_ABI_VERSION 4`), opaque public handles, hidden internal symbols, CMake/pkg-config packaging, and full five-backend production hardening. Post-1.0 versioning follows SemVer 2.0.0 (breaking changes → major, new features → minor, bug fixes → patch); frozen ABI version: `CORM_ABI_VERSION 4` (`SOVERSION 1`).

### Breaking Changes
- **1.0.0 ABI v4 freeze & opaque handles**: Converted `corm_t`, `corm_query_t`, `corm_result_t`, `corm_future_t`, `corm_pool_t`, `corm_tx_t`, `corm_cache_t`, and `corm_migrator_t` into opaque handles in public headers. Added `CORM_VERSION_MAJOR=1`, `CORM_VERSION_MINOR=0`, `CORM_VERSION_PATCH=0`, `CORM_VERSION_STRING="1.0.0"`, and bumped `CORM_ABI_VERSION` to `4` (plus `_reserved[]` padding on public value structs).
- **By-pointer descriptor signatures**: Changed `corm_open_with_config(dsn, const corm_config_t*, out)` and `corm_migrator_add(m, const corm_migration_t*)` to take const pointers (`struct_size` validated).
- **Extensible vtable headers**: Added `struct_size` + `abi_version` (and `CORM_BACKEND_HEADER`) to `corm_backend_t` and `corm_cache_ops_t`.
- **Symbol visibility & shared-library SONAME**: Built `corm` with `C_VISIBILITY_PRESET hidden`, `VERSION 1.0.0`, `SOVERSION 1`, and `CORM_API` export annotations (zero non-`corm_*` symbols exported from `libcorm.a` or `libcorm.so`).
- **Removed legacy surfaces**: Removed `CORM_MAX_TABLE_NAME_LEN`, deprecated `include/corm/corm_pub.h`, and excluded experimental arena headers from `include/corm/` (kept under `src/memory/`).

### Added
- **Oracle backend (`oracle://`, `oci://`, `CORM_WITH_ORACLE`)**: Full ODPI-C driver (`src/backend/oracle/`), `CORM_HAVE_ORACLE` compile/link verification in main CI across all matrix lanes, `test_oracle` unit suite, and live `test_oracle_integration` (runs in nightly soak against `FREEPDB1`).
- **1.0.0 ABI & SPI constructors**: Added `corm_version()`, `corm_library_abi_version()`, `corm_check_abi_version()`, `corm_config_init()`, `corm_close_ptr()`, `corm_open_error()`, `corm_result_set_column()`, `corm_result_set_cell()`, `corm_cache_custom_open()`, `corm_pool_try_acquire()`, and `CORM_FLAG_VERSION` / `CORM_ERR_CONFLICT` optimistic locking.
- **MySQL query interrupt, observability & proxy/TLS CI**: Implemented lock-free `KILL QUERY <tid>` interrupt in `mysql.c` logging issued interrupts at `CORM_LOG_INFO` and degrade/failure paths at `CORM_LOG_WARN` (asserted in `test_mysql_integration`), plus `stmt_cache_size < 0` unnamed/uncached mode, `test_pgbouncer_integration`, `test_mongodb_tls_txn` (`CORM_REQUIRE_MONGO_TLS_TXN=1`), and `test_redis_fencing`.
- **1.0 readiness gate, maintainer policy & coverage gates**: Added `docs/1_0_READINESS.md` with release gates G1–G5, conditional `SOVERSION` enforcement (`1` at `>= 1.0.0`), maintainer rotation policy & `CODEOWNERS` (`docs/MAINTENANCE.md`, `.github/CODEOWNERS`, `docs/CONTRIBUTING.md`), and per-backend `gcovr` coverage gates in `integration-tests` and nightly Oracle lanes.
- **Shared-library CI, packaging & observability**: Added shared-lib (`-DBUILD_SHARED_LIBS=ON`) build + `nm -D` export check + `cmake --install` (`corm::corm`, `corm.pc`) consumer smoke tests, expanded Valgrind (13 targets) and multi-backend `clang-tidy` CI, Prometheus bridge (`corm_prometheus_bridge`), `docs/PRODUCTION_DEPLOYMENT.md`, and nightly multi-backend soak + `libFuzzer` workflows.

### Changed
- **Per-connection allocators live (`corm_set_connection_allocator`)**: Connection-owned CORM allocations (`err_msg`/`err_sql`, query-builder state, batch params, preload sub-results) route lock-free through atomic per-connection hooks (`src/core/alloc.c`).
- **SHA-256 query-cache namespaces, strict DSN parsing & async preload contract**: Hashed table names in cache keys (removing the 128-char limit); failed malformed/unsupported DSNs with `CORM_ERR_DSN` and uncompiled/stub backends with `CORM_ERR_NOBACKEND`; rejected `corm_query_async()` with preload up front (`CORM_ERR_UNSUPPORTED`).
- **Modularization & layout gates**: Split large TUs, standardized top-down declaration order, and enforced `<= 1200` lines/file and `<= 120` lines/function (`scripts/check_style_layout.py` and `.clang-tidy`).

### Fixed
- **Backend driver hardening**: Mapped Oracle `ORA-*` errors, fixed `CORM_BLOB` (`LONG_RAW`) / `CORM_DATETIME` UTC epochs / `NUMBER(-127)` & `NUMBER(<=19,0)` precision / `CORM_JSON` preservation / quote-comment-aware `RETURNING INTO` / autonomous `DBMS_LOCK` / idempotent index DDL; fixed MySQL `BINARY`/`VARBINARY` wire mapping, atomic `backend_conn_tid`, `schema.table` DDL quoting & multi-result draining; guarded SQLite3 0-col query/OOM & PostgreSQL `describe_table` OOM; guarded MongoDB re-entrant tx, `CORM_ERR_AUTH`, NULL collection/cursor checks & buffer bounds.
- **Runtime, concurrency, validator & leak fixes**: Eliminated pool waiter starvation (FIFO queue + per-waiter condvars), fixed async CTE snapshot/OOM leaks and preload cloning bounds, fixed `corm_open` error loss/leak, eliminated `mysql_interrupt()` `backend_lock` deadlock, rewrote `corm_sanitize_sql()`, closed internal header include boundaries (`src/` `PRIVATE`), and resolved ASan/TSan/Valgrind/clang-tidy findings.

## [0.2.0] - 2026-12-10

### Changed
- **Error handling**: `corm_open_with_config()`, `corm_stmt_cache_create()`, and `corm_pool_create()` refactored to `goto cleanup` pattern, ensuring complete resource release on all error paths
- **Query builder**: `corm_build_sql()` split into `build_select_sql()`, `build_insert_sql()`, `build_update_sql()`, `build_delete_sql()`; `last_build_sql` field added to `corm_query_t` for error-context debugging
- **SQLite backend**: `sqlite_bind_params()` split into `sqlite_bind_value()` per-type binding helper
- **Migration**: `create_table()` split into `build_column_def()` per-field column definition helper
- **Connection pool**: `active_head` untrack changed from O(N) linear scan to O(1) via `db->pool_node` pointer + doubly-linked list
- **Result datetime cache**: `_dt_cache` changed from linked list O(N) lookup to 32-bucket hash table O(1)
- **Async future**: Added `corm_future_wait_timeout()` and `corm_future_cancel()`; new `CORM_ERR_ABORTED` (0x0602) error code
- **Connection pool health check**: Check interval now dynamically adjusts based on idle connection count (50ms–30000s range)
- **Build**: Added `CORM_ENFORCE_FORMAT_ON_BUILD` CMake option to run `clang-format --dry-run -Werror` during build
- **Locked wrappers**: `CORM_LOCKED_ERR_FUNC1` / `CORM_LOCKED_VAL_FUNC1` macros cover single-parameter backend hooks (ping, last_id, affected, begin, commit, rollback)

### Fixed
- **Memory leaks**: Fixed ASan-detected leaks in `last_build_sql` handling across `test_upsert`, `test_query`, `test_arena`, and `corm_future_free()`
- **Codegen tests**: `test_upsert.c` / `test_query.c` stack-allocated `corm_query_t` now initialize/free `last_build_sql`
- **Arena query**: `corm_arena_query_new/free/reset` now manage `last_build_sql` strbuf

### Docs
- Added `AGENTS.md` with coding standards, build commands, and format-check workflow
- Added `IMPROVEMENT_PLAN.md` with prioritized P0/P1/P2 improvement tasks and acceptance criteria
- Marked `arena.h`, `arena_query.h`, `arena_result.h`, `pool_alloc.h`, `slab.h` as `@experimental` (not part of libcorm target)

## [0.1.0] - 2026-12-10

### Added
- **MongoDB backend (`CORM_WITH_MONGODB`)**: `src/backend/mongodb.c` powered by `libmongoc-1.0` / `libbson-1.0` with structured AST filtering (`corm_expr_t` -> BSON), `IN` (`corm_expr_in`), `corm_expr_double`, autoinc counters (`_corm_counters`), CRUD, batch inserts, soft-delete, aggregations, index auto-migration, and session transactions
- **Redis cache & explicit distributed locks (`CORM_WITH_REDIS`)**: `include/corm/cache.h`, `src/cache/cache.c`, `src/cache/redis_cache.c` providing in-memory and `hiredis` Redis KV cache, read-through query caching (`corm_attach_cache`), O(1) table-version invalidation (`INCR`), transaction rollback isolation, `fail_open` degradation, and `corm_lock_acquire` / `corm_lock_release` / `corm_lock_renew`
- **Structured backend SPI hooks**: Optional `find_query`, `insert_record`, `insert_batch`, `update_query`, `delete_query`, `aggregate_query`, `ensure_model` on `corm_backend_t` plus `CORM_ERR_UNSUPPORTED`
- **Public strbuf header**: `corm_strbuf_t` promoted from `src/internal/` to `include/corm/strbuf.h`; no public header reaches outside `include/` anymore
- **Atomic exec attribution**: optional `exec2` SPI hook (exec + last-id/affected out-params, called under `backend_lock`); all in-tree call sites migrated, legacy `exec` + getters kept as fallback
- **Concurrency hardening**: per-db recursive `backend_lock`, `CORM_ERR_BUSY` tx/async mutual rejection, async submit deep-copies the expr tree (caller retains query ownership)
- **Expression tree**: `corm_expr_t` AST with column/literal/binop/unop/not types; visitor-based SQL rendering with dialect-aware placeholders; auto-parameter binding for text/blob literals
- **ABI version**: `CORM_ABI_VERSION 2`, `corm_abi_version()`, `corm_check_abi()` for shared-library runtime safety
- **Structured error system**: Hex error codes `0xXYZZ`, `corm_error_t` struct (code, message, sql, backend, os_errno), `corm_get_error()`
- **Schema metadata**: `corm_model_to_json()`, `corm_model_from_json()`, `corm_model_to_proto()`, `corm_model_to_openapi()` for record serialization and schema generation
- **Async future API**: `corm_future_t` with pthread worker threads, `corm_query_async()`, condvar wait, non-blocking poll
- **Nested transactions**: `corm_tx_t` with auto-savepoint naming, `CORM_AUTO_TX` RAII macro
- **Connection pool stats**: `corm_pool_stats_t` with lock-free total/active counts and mutex-guarded idle count — Prometheus-compatible
- **Health checker thread**: Background pthread evicts stale connections by max lifetime and idle timeout at `conn_max_lifetime_ms/4` intervals (min 1s)
- **corm-gen CLI tool**: `tools/corm-gen/corm_gen.c` — generates CORM model `.h`/`.c` files from SQL DDL or existing SQLite databases
- **Benchmark suite**: `benchmark/` with INSERT, SELECT, UPDATE, transaction, and pool throughput benchmarks vs raw SQLite
- **RFC document system**: `docs/rfcs/` with lifecycle states and 3 completed design docs
- **CORM_FIELD2 macro**: Extended field macro with label and description fields
- **CORM_FLAG_INDEX**: Index flag with auto-migration support
- Test suites: `test_arena`, `test_model_schema`, `test_async`, `test_corm_gen` (28 CTest suites total)
- Refactored `src/query.c` (1340 lines) into three focused modules: `query.c` (builder), `query_exec.c` (exec/aggregates), `query_batch.c` (batch ops)
- Consolidated parameter binding in PostgreSQL backend into `pg_bind_params` helper, replacing duplicate allocations with `corm_allocator` calls
- Consolidated query execution scaffolding (`corm_exec_scaffold`) in `src/corm.c` for timing, error reporting, and logging
- Consolidated result set memory allocation into single contiguous block allocation (`r->_data_block`) to reduce N heap allocations to 1
- Removed misleading variadic parameter (`...`) signatures from `corm_query_where()` and `corm_query_or_where()`
- Removed hardcoded `STATIC` from `add_library(corm)` in `CMakeLists.txt` to support `BUILD_SHARED_LIBS=ON`
- Core library: connection management, model registry, query builder
- SQLite3 backend with full type support
- 4 test suites: core (5), model (13), query (8), sqlite (32) = 58 tests total
- Basic usage example

### Changed
- **Documentation**: Aligned README, ARCHITECTURE, BACKEND_DRIVER_GUIDE, CONTRIBUTING and public header comments with the implementation — removed non-existent public APIs (`corm_describe_indexes`, `corm_auto_migrate_indexes`), corrected the `corm_create_batch` signature and error-code table, refreshed the backend vtable and test inventory, and marked the arena allocators as experimental/test-only. Type mapping tables now cover all 11 `corm_field_type_t` values plus MongoDB BSON mappings and read-side type inference.
- `CORM_ABI_VERSION` bumped from `1` to `2` for structured query/backend SPI extensions
- Error codes migrated from negative integers to positive hex codes (`0xXYZZ`)
- `struct corm` gains `abi_version` (first field), `corm_error_t last_err` (structured)
- `corm_pool_t` gains atomic `total_count`, `active_count`, `health_check_seq` fields and `_Atomic bool shutdown`
- `corm_result_t` gains `pthread_mutex_t refcount_lock` for thread-safe retain/release
- `corm_future_t` is now an opaque type with full struct definition in public header
- C standard upgraded from C99 to C11 (required for `_Atomic` and `<stdatomic.h>`)
- Pool stats read `idle` under mutex to stay consistent with `current_open` snapshot
- Benchmark results: INSERT 1.60x, SELECT 1.74x, UPDATE 1.30x, TXN 0.86x (CORM faster via stmt cache)
- **MySQL backend**: Replaced `mysql_query()` with prepared statements (`mysql_stmt_prepare` + `mysql_stmt_bind_param`) — parameterized queries now work correctly instead of ignoring parameter values
- **LIMIT/OFFSET**: All backends now use inline literal integers instead of PostgreSQL `$n` placeholders — avoids parameter binding mismatch and is safe since limits are never user-provided strings
- **corm_internal.h**: Reformatted struct members one per line for readability; fixed `corm_backet_t` typo to `corm_backend_t`
- **corm_pub.h** → modular headers: API split into `corm/types.h`, `corm/model.h`, `corm/query.h`, `corm/result.h`, `corm/config.h`, `corm/backend.h`, `corm/pool.h` under `include/corm/` — include `<corm/corm.h>` for the full API

### Fixed
- **Core, query, dialect, and migrations (`PROD-01`..`PROD-08`, `PROD-24`)**: Fail-closed `corm_query_t` build error propagation (`build_err`), NULL/bounds guards on `result`/`model`/`tx`/`expr`/`query_exec`, `CLOCK_MONOTONIC` pool waits and stale eviction (`PROD-20`), `corm_preload` type coercion/chunked `IN`/soft-delete filtering (`PROD-21`), PostgreSQL `BIGSERIAL`/composite PK DDL, MySQL index lookup for `corm_drop_index`, and `_corm_migrations.applied_at` `BIGINT` schema
- **Backends (`PROD-09`..`PROD-13`, `PROD-22`..`PROD-23`, `PROD-29`)**: SQLite multi-statement/URI/constraint error mapping and `O_NOFOLLOW` symlink defense; MySQL/PostgreSQL DSN percent-decoding via shared `corm_uri_percent_decode`, bounded timeout propagation, deterministic `describe_indexes` ordering, and `escape_string` handle/overflow guards; MongoDB stack `bson_t` safety, `db_name` bounds, `maxTimeMS` wiring, batch `$inc` sequence allocation, and fail-closed validation on unsupported SQL features
- **Cache, Redis, concurrency, schema, and async (`PROD-14`..`PROD-19`, `PROD-25`)**: Refcounted in-memory KV blobs copied outside locks (`PROD-19`), hash-bucketed lock table with `CORM_LOCK_MAX_ENTRIES` cap, deterministic `redis_cache` DSN/TLS/timeout/fail-open handling, unified `CORM_OK`/`CORM_ERR_*` returns in `arena`/`objpool`/`slab`, deep-copied query metadata in `corm_query_async`, C++ header guard fixes (`query.h`/`result.h`/`pool.h`), and dynamic JSON/finite-float validation in `model_schema.c`
- **Code generator & CI (`PROD-26`..`PROD-30`)**: Quote-aware SQL comment stripping and table constraint lookahead in `corm-gen`, multi-TU `extern` fields + `extern "C"` header guards + composite PK metadata, unbounded dynamic SQL file reads up to 16 MiB, SQLite `--db` composite PK bitfield/readonly fixes, and CI `UBSAN_OPTIONS=halt_on_error=1` + C++ header checks
- **CI / test build**: Added missing `<inttypes.h>` / `<assert.h>` includes to `test_mongodb_tls_txn.c` and `test_redis_fencing.c`, formatted the four files introduced by the soak/fencing/TLS test commit with clang-format 19, and included `internal/corm_internal.h` in `test_mongodb_integration.c` so `db->backend` is a complete type — restoring a fully green CI run.
- **SQLite row leak**: `rows[]` individually-allocated pointers not freed in `corm_result_release()` — added `_data_block` overlap check before free
- **MySQL build**: Missing `#include <inttypes.h>` for `PRId64`
- **Arena query lifetime**: `arena_query_t` allocated from arena via `calloc` so it survives arena destroy
- **corm_pool_create name clash**: Renamed to `corm_objpool_*` to avoid conflicting with connection pool
- **Circular include**: `expr.h → result.h → query.h → expr.h` — fixed by including `internal/strbuf.h` directly in `expr.h`
- **Expr ownership**: `corm_expr_free()` only called for `expr_where` when not arena-backed
- **Pool mutex const**: Cast away const on `pool->lock` in `corm_pool_get_stats()`
- **Bit-field truncation**: Changed 1-bit `int` fields to `unsigned int` in `corm_gen.c` col_t struct
- **JSONB handling**: Added `CORM_JSONB` cases to `corm_field_get_value()`, `corm_field_set_value()`, and `sqlite_bind_params()`
- **TSan data race**: Moved `completed = 1` write inside mutex lock in `corm_future_worker()`
- **TSan thread leak**: Added `pthread_join()` in `corm_future_free()`
- **Pool lifecycle**: `corm_pool_destroy()` returns `CORM_ERR_BUSY` while connections are checked out (active list), double-release returns `CORM_ERR_NOTFOUND`; migrator advisory-lock errors propagate instead of being swallowed
- **Driver input hardening**: bounded DSN parsing (`CORM_ERR_BOUNDS`), quoted PostgreSQL conninfo values, plugged MySQL DATETIME per-exec bind leaks, bounded `describe` escaping, checked SQLite PRAGMAs
- **JSON `\uXXXX` decoding**: `corm_model_from_json()` now decodes BMP escapes to UTF-8; truncated/invalid sequences and lone surrogates return errors instead of being silently dropped
- **Close contracts**: `corm_close()` returns `CORM_ERR_BUSY` while futures are in flight or a transaction is open; missing-backend open failures return the distinct `CORM_ERR_NOBACKEND`
- **Model/migrator null safety**: `corm_field_get/set_value()` tolerate NULLs, portable `migrator_down` ordering (no `rowid`), honest migrator/model error codes
- **ASan struct size mismatch**: Exposed full `corm_future_t` in public header instead of opaque forward declaration
- **Query leak in async tests**: Added `corm_query_free()` calls and proper query array tracking in `test_async.c`
- **Pool health-checker & accounting**: Replaced `EINVAL` `nanosleep` busy-spin with `health_cond` timed wait, fixed `total_count` idle double-counting, prevented `shutdown` transient toggle and slot leak on `destroy`/`release`, and moved stale-connection closing outside `pool->lock`
- **Async params & data races**: Fixed `corm_query_async()` parameter wipe before clone, synced worker-bound `expr_where` params back to `f`, guarded worker completion fields under `f->lock`, and avoided unlocked `completed` check in `corm_future_free()`
- **Allocator & header safety**: Removed unshipped arena includes from `corm.h`, fixed `extern "C"` guards in `types.h`/`backend.h`/`config.h`/`model.h`, switched global allocator hooks to lock-free atomics, and unified backend result allocations onto `corm_malloc`/`corm_strdup`
- **Query/migrator semantics**: Enforced soft-delete filtering for `expr_where` and repeated `corm_find`, respected `corm_query_unscoped()` on `corm_delete()`, preserved outer transactions in batch ops, fixed PostgreSQL `where_in` placeholders, fixed LIFO rollback order in `corm_migrator_down()`, and added `BELONGS_TO` + identifier quoting to `corm_query_preload()`
- **Expression & query safety**: Supported `expr_where` in `UPDATE`/`DELETE` (eliminating silent full-table writes), fixed `corm_expr_not()` rendering and uninitialized node memory, propagated `CORM_EXPR_BINOP` param OOM errors, validated `corm_expr_column()` identifiers, and formatted PostgreSQL `CORM_BOOL` literals as `TRUE`/`FALSE`
- **Transaction & schema safety**: Unified `corm_tx_commit()`/`corm_tx_rollback()`/`corm_tx_free()` ownership so `CORM_AUTO_TX` cannot double-free, fixed `corm_model_to_openapi()` description buffer overflow, fixed `json_find_key()` colon/nested skipping and trailing backslash bounds, and added `\b`/`\f`/`\/` JSON unescaping
- **Backend, model & codegen hardening**: Fixed `mysql_describe_indexes()` column indices and bounds, checked `GET_LOCK`/`RELEASE_LOCK` results and `mysql_stmt_*` attribution, added PostgreSQL `DEALLOCATE` + sequence-named SQL-keyed statement cache + schema filtering, added NULL/uninitialized struct safety in `model.c`/`query_exec.c`, propagated errors and MySQL DDL fixes in `migration.c`, fixed `corm-gen` (`BIGINT`, `TEXT`/`BLOB` struct layout, `IF NOT EXISTS`, 4-flag buffer, bare `NULL` default), and added `dialect`/`datetime`/`hash` bounds guards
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

### Removed
- **Arena allocators no longer shipped in the library**: `arena.c`, `pool_alloc.c`, `slab.c`, `arena_query.c`, `arena_result.c` moved out of `libcorm` (test-only via `test_arena`); the corresponding `include/corm/{arena,arena_query,arena_result,pool_alloc,slab}.h` headers are no longer installed
