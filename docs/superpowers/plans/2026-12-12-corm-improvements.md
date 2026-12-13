# CORM Improvements Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Land 6 improvements on a single branch `feat/corm-improvements` (off `master` @ 770e8a8) and open one PR: dead-code triage + doc fix, two oversized backend-file splits, six complexity-function splits, hashed cache-key table names (dropping the 128-char limit), MySQL `KILL QUERY` interrupt, and real per-connection allocator wiring.

**Architecture:** Pure-refactor tasks (T6, T1, T2) must be zero-behavior-change and are guarded by the full 30-suite CTest suite + ASan. Behavior-change tasks (T5, T4, T3) get TDD failing tests first, then implementation. Each task is one or more focused commits passing the per-commit gates.

**Tech Stack:** C11, CMake, CTest (30 suites), SQLite3/MySQL/PostgreSQL/MongoDB/Oracle backends, pthread, OpenSSL/bundled SHA-256.

**Per-commit gates (run after EVERY commit, before moving on):**

```bash
clang-format-19 --dry-run -Werror <files-you-touched>
python3 scripts/check_style_layout.py
cmake --build build --parallel "$(nproc)"     # then
cd build && ctest --output-on-failure          # expect 30/30
g++ -fsyntax-only -xc++ -std=c++17 -Iinclude include/corm/*.h
```

For T1/T2/T4/T3 additionally run the ASan suite (and T4/T3 the TSan suite) before committing that task:

```bash
cmake -B build-asan -DCMAKE_BUILD_TYPE=Debug -DCORM_BUILD_TESTS=ON -DCORM_ENABLE_ASAN=ON
cmake --build build-asan --parallel "$(nproc)" && cd build-asan && ctest --output-on-failure
```

`clang-format-19` is at `~/.local/bin/clang-format-19` (v19.1.0). NEVER use another major version.

**Design spec (source of truth):** `docs/superpowers/specs/2026-12-12-corm-improvements-design.md`
**Execution order:** T6 → T1 → T2 → T5 → T4 → T3.

---

## Task 6 (T6): Dead-code triage + test-count doc fix

**Files:**
- Annotate (do NOT delete): `src/core/corm_error.c:234` (`corm_error_tls_key_init`), `src/backend/mongodb/mongodb_admin.c:322` (`mongo_cmp_index_info`), `src/backend/mongodb/mongodb.c:243` (`mongo_global_init`), `src/backend/mysql/mysql_ddl.c:40` (`mysql_cmp_idx_row`), `src/backend/mysql/mysql.c:73` (`mysql_lib_init_once`), `src/cache/redis_cache.c:381` (`redis_ssl_init_once`), `src/backend/sqlite3/sqlite3.c:51` (`sqlite_finalize_stmt`), `tests/test_security.c:1413/1419` (`sec45_free`/`sec45_strdup`), `tests/test_security.c:2566/2573` (`sec76_fail_malloc`/`sec76_fail_realloc`).
- Modify: `AGENTS.md:93`, `README.md:97`, `README.md:708`, `docs/ARCHITECTURE.md:68`.

All 11 items are **dynamic-dispatch false positives** — each is referenced only by address (qsort comparator, `pthread_once` init, stmt-cache destroy callback, or allocator callback passed to `corm_set_allocator`). They are live. Triage ruling: **keep every one**, add a one-line annotation so future dead-code scans don't flag them. Do NOT delete any.

- [ ] **Step 1: Annotate each item** — add a single `/* ... */` line directly above the function definition, naming the dispatch mechanism. Use exactly these:

```c
/* Referenced only by address via pthread_once — keep. */
corm_error_tls_key_init(void)          /* corm_error.c:234 */

/* qsort comparator (passed by address) — keep. */
mongo_cmp_index_info(const void* a, const void* b)   /* mongodb_admin.c:322 */

/* Referenced only by address via pthread_once — keep. */
mongo_global_init(void)                /* mongodb.c:243 */

/* qsort comparator (passed by address) — keep. */
mysql_cmp_idx_row(const void* a, const void* b)      /* mysql_ddl.c:40 */

/* Referenced only by address via pthread_once — keep. */
mysql_lib_init_once(void)              /* mysql.c:73 */

/* Referenced only by address via pthread_once — keep. */
redis_ssl_init_once(void)             /* redis_cache.c:381 */

/* stmt-cache destroy callback (passed by address) — keep. */
sqlite_finalize_stmt(void* s)         /* sqlite3.c:51 */

/* Allocator callbacks (passed by address to corm_set_allocator) — keep. */
sec45_free(void* p)                   /* test_security.c:1413 */
sec45_strdup(const char* s)           /* test_security.c:1419 */
sec76_fail_malloc(size_t sz)          /* test_security.c:2566 */
sec76_fail_realloc(void* p, size_t sz)/* test_security.c:2573 */
```

- [ ] **Step 2: Fix the test-count drift (29 → 30)** in four places (the suite count at 770e8a8 is 30):

```
AGENTS.md:93           - 测试框架: CTest (29 个测试套件)      → 30 个测试套件
README.md:97           # 29 CTest suites + live-DB ...        → 30 CTest suites
README.md:708          29 CTest suites (plus 6 integration ...)→ 30 CTest suites
docs/ARCHITECTURE.md:68 # 29 CTest suites + benchmarks ...    → 30 CTest suites
```

- [ ] **Step 3: Verify + commit**

Run:
```bash
python3 scripts/check_style_layout.py
cd build && ctest --output-on-failure        # 30/30, unchanged
clang-format-19 --dry-run -Werror src/core/corm_error.c src/backend/mongodb/mongodb_admin.c src/backend/mongodb/mongodb.c src/backend/mysql/mysql_ddl.c src/backend/mysql/mysql.c src/cache/redis_cache.c src/backend/sqlite3/sqlite3.c tests/test_security.c
```

```bash
git add -A
git commit -m "refactor: triage dead-code false positives; fix 29→30 suite count"
```

---

## Task 1 (T1): Split oversized backend files

**Files:** `src/backend/sqlite3/sqlite3.c` (1200 L, at hard cap), `src/backend/postgres/postgres.c` (1135 L). Both CMake target source lists.

This is a **pure move + scope-shrink**: cut functions verbatim into new files, demote moved functions to `static`, keep only vtable-bound and `corm_register_*` ctors external, and add an internal header per backend for shared helpers. **Zero behavior change.**

### 1a — sqlite3.c → 3 files

- [ ] **Step 1: Create `src/backend/sqlite3/sqlite3_internal.h`** declaring the shared static helpers the three TUs will share. Promote to the header (drop `static`) any helper used by more than one of the three files. Candidates observed: `sqlite_get_stmt`, error-mapping (`corm_map_sqlite_err`), and any row/schema helpers shared. Declare the exact set as you identify cross-file use; do NOT promote a helper that stays in one file.

- [ ] **Step 2: Move row/cell functions into new `src/backend/sqlite3/sqlite3_rows.c`** (cut verbatim from sqlite3.c, make `static`, add `#include "sqlite3_internal.h"` + backend deps):
  `sqlite_free_rows`, `sqlite_resolve_decl_type`, `sqlite_resolve_runtime_type`, `sqlite_read_cell`, `sqlite_fetch_row`, `sqlite_grow_array`, `sqlite_step_query_rows`.

- [ ] **Step 3: Move schema/DDL functions into new `src/backend/sqlite3/sqlite3_schema.c`** (cut verbatim, make `static`):
  `sqlite_escape`, `sqlite_describe_table`, `sqlite_populate_index_columns`, `sqlite_describe_indexes`, `sqlite_create_index`, `sqlite_drop_index`.

- [ ] **Step 4: Trim `sqlite3.c` to core** (stmt-cache, bind, exec, query, tx, lifecycle, both vtable ctors). Keep `sqlite_finalize_stmt` + the T6 annotation. Every moved call-site in core now calls the (non-static, header-declared) shared helpers or is removed with the moved functions.

- [ ] **Step 5: Add the new .c files to the SQLite3 CMake target.** The backend source lists are in the **top-level `CMakeLists.txt`** (`sqlite3.c` at line ~276 under `CORM_WITH_SQLITE3`, `postgres.c` at ~281 under `CORM_WITH_POSTGRES`): add `src/backend/sqlite3/sqlite3_rows.c` and `src/backend/sqlite3/sqlite3_schema.c` next to `sqlite3.c`.

- [ ] **Step 6: Verify + commit**

Run:
```bash
cmake --build build --parallel "$(nproc)"
python3 scripts/check_style_layout.py          # all files ≤1200 lines now
cd build && ctest --output-on-failure          # 30/30
cmake -B build-asan -DCMAKE_BUILD_TYPE=Debug -DCORM_BUILD_TESTS=ON -DCORM_ENABLE_ASAN=ON
cmake --build build-asan --parallel "$(nproc)" && cd build-asan && ctest --output-on-failure
clang-format-19 --dry-run -Werror src/backend/sqlite3/sqlite3.c src/backend/sqlite3/sqlite3_rows.c src/backend/sqlite3/sqlite3_schema.c src/backend/sqlite3/sqlite3_internal.h
```

```bash
git add -A
git commit -m "refactor(sqlite3): split sqlite3.c into core/rows/schema TUs"
```

### 1b — postgres.c → 3 files

- [ ] **Step 7: Create `src/backend/postgres/postgres_internal.h`** for shared static helpers (`pg_destroy_cached_stmt`, `pg_get_or_prepare_stmt`, pending-dealloc helpers, `pg_build_result` if shared).

- [ ] **Step 8: Move param/exec functions into new `src/backend/postgres/postgres_params.c`** (verbatim, `static`):
  `pg_free_params`, `pg_bind_params`, `pg_run_param_stmt`, `pg_exec`, `pg_extract_cell`.

- [ ] **Step 9: Move schema/DDL + id functions into new `src/backend/postgres/postgres_schema.c`** (verbatim, `static`):
  `pg_last_id`, `pg_describe_table`, `pg_affected`, `pg_describe_indexes`, `pg_advisory_lock`, `pg_advisory_unlock`, `pg_create_index`, `pg_drop_index`.

- [ ] **Step 10: Trim `postgres.c` to core** (pending-dealloc, stmt-cache, lifecycle, `pg_build_result`, both vtable ctors `pg_register`/`pg_stub_register`).

- [ ] **Step 11: Add `src/backend/postgres/postgres_params.c` and `src/backend/postgres/postgres_schema.c` to the top-level `CMakeLists.txt`** Postgres source list (next to `postgres.c`, line ~281).

- [ ] **Step 12: Verify + commit**

Run (same gate block as 1a Step 6, with the postgres files):
```bash
cmake --build build --parallel "$(nproc)" && python3 scripts/check_style_layout.py
cd build && ctest --output-on-failure
cmake --build build-asan --parallel "$(nproc)" && cd build-asan && ctest --output-on-failure
clang-format-19 --dry-run -Werror src/backend/postgres/postgres.c src/backend/postgres/postgres_params.c src/backend/postgres/postgres_schema.c src/backend/postgres/postgres_internal.h
```

```bash
git add -A
git commit -m "refactor(postgres): split postgres.c into core/params/schema TUs"
```

---

## Task 2 (T2): Split 6 high-complexity functions (zero behavior change)

**Files:** `src/query/expression.c` (`expr_free_node`, `expr_clone_depth`, `expr_render`), `src/query/builder.c` (`corm_find_next_placeholder`, `build_insert_sql`), `src/core/corm_error.c` (`corm_sanitize_sql`).

Each function is refactored to a dispatcher that delegates per-node-type / per-dialect / per-check logic to focused `static` helpers with **cognitive complexity ≤ 30** and **nesting depth ≤ 5**. **No public signature changes. No behavior change.** Guard suite: `test_query`, `test_upsert`, `test_soft_delete`, `test_preload`, `test_predicates`, `test_corm_api` + full 30/30 + ASan.

Strategy per function:
- **Per-node-type functions** (`expr_free_node`, `expr_clone_depth`, `expr_render`): replace the large `switch`/`if` chain with a table of static per-type handler functions (e.g. `expr_free_scalar`, `expr_free_binary`, `expr_free_subquery`, ...) selected by a small switch that only dispatches. Each handler is short.
- **Per-dialect functions** (`corm_find_next_placeholder`): extract one static scanner per dialect (sqlite `?`, mysql `?`, postgres `$n`, oracle `:n`, ...) behind a thin dispatcher.
- **Per-check functions** (`corm_sanitize_sql` — currently at the 120-line hard cap): extract each validation into its own static `bool corm_sql_<check>(...)` and make `corm_sanitize_sql` a short AND-chain of checks.
- **`build_insert_sql`**: extract cols-list builder, values-list builder, and upsert/on-conflict builder into static helpers; keep `build_insert_sql` as a short composer.

- [ ] **Step 1: Refactor `expr_free_node`, `expr_clone_depth`, `expr_render` in expression.c** into per-type static handlers + thin dispatchers.
- [ ] **Step 2: Refactor `corm_find_next_placeholder` in builder.c** into per-dialect static scanners + dispatcher.
- [ ] **Step 3: Refactor `build_insert_sql` in builder.c** into cols/values/upsert static sub-builders.
- [ ] **Step 4: Refactor `corm_sanitize_sql` in corm_error.c** into per-check static helpers + short composer.
- [ ] **Step 5: Verify + commit**

Run:
```bash
cmake --build build --parallel "$(nproc)"
python3 scripts/check_style_layout.py
cd build && ctest --output-on-failure            # 30/30
cmake --build build-asan --parallel "$(nproc)" && cd build-asan && ctest --output-on-failure
clang-format-19 --dry-run -Werror src/query/expression.c src/query/builder.c src/core/corm_error.c
```

Confirm each refactored function now reports cognitive complexity ≤ 30 (the same codebase-memory measure used to find them) before committing.

```bash
git add src/query/expression.c src/query/builder.c src/core/corm_error.c
git commit -m "refactor: reduce cognitive complexity of expr/placeholder/sanitize/insert builders"
```

---

## Task 5 (T5): Hash effective table in cache keys + drop the 128-char limit

**Files:**
- Modify: `src/cache/cache_codec.c` (add `corm_cache_hash_table_sha256`), `src/cache/cache_internal.h` (declare it), `src/cache/cache.c` (`format_ver_key_prefix`, `build_query_cache_key_with`), `include/corm/types.h:25` (delete define), `src/model/model.c:209` (drop the check), `tests/test_model.c:307` (rewrite test), `docs/ARCHITECTURE.md` (cache-key section).

The cache key currently embeds the **plaintext** effective table name in two families:
- `ver_key[256]` = `"%s:ver:%s"` → `prefix:ver:<table>` (cache.c:366 `format_ver_key_prefix`)
- `qkey[320]`  = `"%s:q:%s:v%s:%s"` → `prefix:q:<table>:v<ver>:<qhex>` (cache.c:444 `build_query_cache_key_with`)

Replace `<table>` with the **SHA-256 64-hex of the effective table name** so the key is fixed-length and the table name is unbounded. Invalidation paths all route through these two helpers, so hashing there is automatically consistent. Redis-persisted old keys are orphaned but TTL out.

- [ ] **Step 1: Add the table-hash helper.** In `src/cache/cache_codec.c`, add a sibling of `corm_cache_hash_query_sha256` (line 671) using the existing `corm_sha256_bytes` (line 660) and the file-local `k_hex_digits` table (line 50). NULL/empty table names hash the empty string (same NULL-safety as `sha256_str`), so it never fails:

```c
bool
corm_cache_hash_table_sha256(const char* table, char out_hex[65])
{
    uint8_t digest[32];
    corm_sha256_bytes(table ? table : "", table ? strlen(table) : 0, digest);
    for (int i = 0; i < 32; i++) {
        out_hex[i * 2]     = k_hex_digits[(digest[i] >> 4) & 0xF];
        out_hex[i * 2 + 1] = k_hex_digits[digest[i] & 0xF];
    }
    out_hex[64] = '\0';
    return true;
}
```

Declare it in `src/cache/cache_internal.h` next to the query-hash decl (line 20):

```c
bool corm_cache_hash_table_sha256(const char* table, char out_hex[65]);
```

- [ ] **Step 2: Route both key families through the table hash** in `src/cache/cache.c` — exactly two functions, since `read_table_version` (line 376) and `cache_invalidate_with_snapshot` (line 453) both route through `format_ver_key_prefix`:

In `format_ver_key_prefix` (line 366), replace the body:

```c
static corm_err_t
format_ver_key_prefix(const char* prefix, const char* table_name, char* buf, size_t bufsz)
{
    char tbl_hex[65];
    if (!corm_cache_hash_table_sha256(table_name, tbl_hex)) {
        return CORM_ERR_BOUNDS;
    }
    int n = snprintf(buf, bufsz, "%s:ver:%s", prefix, tbl_hex);
    if (n < 0 || (size_t)n >= bufsz) {
        return CORM_ERR_BOUNDS;
    }
    return CORM_OK;
}
```

In `build_query_cache_key_with` (line 409), compute the table hash once and use it in both the version lookup and the key format. After the `ver_str` block, before `char qhex[65];`:

```c
    const char* eff_table = corm_query_effective_table(q);
    char        tbl_hex[65];
    if (!corm_cache_hash_table_sha256(eff_table, tbl_hex)) {
        return CORM_ERR_BOUNDS;
    }
```

Change the `read_table_version` call (line 427) to pass `eff_table`, and the final snprintf (line 449) to use `tbl_hex`:

```c
    int n = snprintf(key_buf, key_bufsz, "%s:q:%s:v%s:%s", prefix, tbl_hex, ver_str, qhex);
```

Caller buffers `ver_key[256]` (line 382) and `qkey[320]` (lines 638, 719) remain adequate — a 64-hex hash is far shorter than an unbounded raw name. No caller changes needed.

- [ ] **Step 3: Remove the 128-char limit.**
  - `include/corm/types.h:25` — delete `#define CORM_MAX_TABLE_NAME_LEN 128` (and its doc comment block).
  - `src/model/model.c:209` — drop the `table_len > CORM_MAX_TABLE_NAME_LEN` clause; keep the empty-name check (`table_len == 0`) and the `corm_is_simple_identifier` check. The line becomes just `if (table_len == 0) return CORM_ERR_BOUNDS;`.
  - `tests/test_model.c:307` — rewrite `test_table_name_length_limit` as `test_table_name_unbounded`: a 200-char simple table name registers with `CORM_OK` (it no longer needs `CORM_MAX_TABLE_NAME_LEN`).

- [ ] **Step 4: Update docs.** `docs/ARCHITECTURE.md` cache-key section: keys now carry the SHA-256 table hash; remove any "128-char table-name limit" statement. Grep `grep -rn "CORM_MAX_TABLE_NAME_LEN\|128-char\|128 char" docs/ README.md` and fix any surviving references (ignore the historical `docs/superpowers/plans/2026-12-11-corm-hardening.md`).

- [ ] **Step 5: Verify + commit**

Run:
```bash
cmake --build build --parallel "$(nproc)"
python3 scripts/check_style_layout.py
cd build && ctest --output-on-failure          # 30/30 incl. test_table_name_unbounded
clang-format-19 --dry-run -Werror src/cache/cache_codec.c src/cache/cache_internal.h src/cache/cache.c include/corm/types.h src/model/model.c tests/test_model.c
g++ -fsyntax-only -xc++ -std=c++17 -Iinclude include/corm/types.h
```

```bash
git add -A
git commit -m "feat(cache): hash table name in cache keys; drop 128-char limit"
```

---

## Task 4 (T4): MySQL `KILL QUERY` interrupt + `corm_pool_try_acquire`

**Files:**
- Modify: `include/corm/pool.h` (public decl of `corm_pool_try_acquire`), `src/runtime/pool.c` (implement it), `src/backend/mysql/mysql.c` (add `mysql_interrupt`, set vtable `.interrupt`), `docs/THREAD_SAFETY.md` (interrupt table), `tests/test_pool.c` (unit: try_acquire), `tests/test_mysql_integration.c` (KILL QUERY, CI-gated).

The MySQL vtable currently sets `.interrupt = NULL` (mysql.c:643) with a comment that KILL QUERY would require retaining plaintext credentials (incompatible with `corm_secure_zero`). We instead **borrow a second connection from the owning pool** — that connection is already authenticated by the pool, so no credentials are retained.

- [ ] **Step 1 (TDD): Write the failing unit test** in the **existing** `tests/test_pool.c` (already registered in top-level `CMakeLists.txt` — no new suite, count stays 30). Add a `test_pool_try_acquire()` and call it from the file's main test list: build a **single-connection** pool (`corm_config_t` with `max_open_conns = 1`), `corm_pool_acquire` its only connection, then `corm_pool_try_acquire` on the same pool → **`CORM_ERR_BUSY` immediately** (never blocks). Also `corm_pool_try_acquire(NULL, &db)` → `CORM_ERR_NULL`, and `corm_pool_try_acquire(pool, NULL)` → `CORM_ERR_NULL`. Then release the first conn and `corm_pool_try_acquire` again → `CORM_OK` (idle reuse works).

Run (RED): `cmake --build build --parallel "$(nproc)"` → compile fails (`corm_pool_try_acquire` undeclared).

- [ ] **Step 2: Implement `corm_pool_try_acquire`** in `src/runtime/pool.c` (non-blocking variant of `corm_pool_acquire` at line 664) and declare it in the **public** `include/corm/pool.h` next to `corm_pool_acquire` (line 50) with a doc comment stating it never opens a new connection and never blocks. `include/corm/pool.h` is already visible to `src/backend/mysql/mysql.c` (via `corm_pub.h` → `corm/corm.h`), so the interrupt can call it with no new includes. **Design: reuse-idle-only — it never opens a new connection and never waits on the condvar**, so an exhausted single-connection pool returns `CORM_ERR_BUSY` immediately (self-deadlock guard). Slot/baton bookkeeping mirrors `corm_pool_acquire`'s idle branch (pool.c:702-733):

```c
corm_err_t
corm_pool_try_acquire(corm_pool_t* pool, corm_t** out_db)
{
    if (!pool || !out_db) {
        return CORM_ERR_NULL;
    }
    pthread_mutex_lock(&pool->lock);
    if (atomic_load_explicit(&pool->shutdown, memory_order_acquire)) {
        pthread_mutex_unlock(&pool->lock);
        return CORM_ERR_GENERIC;
    }
    if (!pool->idle_head) {
        /* No idle connection. Do NOT open a new one and do NOT block:
         * a single-connection pool whose only conn is in use must return
         * CORM_ERR_BUSY immediately. */
        pthread_mutex_unlock(&pool->lock);
        return CORM_ERR_BUSY;
    }
    corm_pool_node_t* node = pool->idle_head;
    pool->idle_head        = node->next;
    pool->idle_count--;
    corm_t*  db        = node->db;
    int64_t  created   = node->created_at_ms;
    int64_t  last_used = node->last_used_at_ms;
    free(node);
    pool_pass_baton_locked(pool);
    pthread_mutex_unlock(&pool->lock);

    int64_t now_ms = (pool->config.conn_max_lifetime_ms > 0 || pool->config.idle_timeout_ms > 0)
                         ? pool_now_ms()
                         : 0;
    bool reusable =
        !pool_conn_is_stale(pool, created, last_used, now_ms) && corm_ping(db) == CORM_OK;
    if (reusable) {
        pthread_mutex_lock(&pool->lock);
        corm_err_t terr = pool_track_active(pool, db);
        if (terr == CORM_OK) {
            db->owning_pool = pool;
            atomic_fetch_add_explicit(&pool->active_count, 1, memory_order_relaxed);
            pthread_mutex_unlock(&pool->lock);
            *out_db = db;
            return CORM_OK;
        }
        pthread_mutex_unlock(&pool->lock);
    }
    corm_close(db);
    pthread_mutex_lock(&pool->lock);
    pool_release_slot_locked(pool);
    pthread_mutex_unlock(&pool->lock);
    return CORM_ERR_BUSY;
}
```

Existing helpers it relies on (all in `src/runtime/pool.c`): `pool_pass_baton_locked`, `pool_now_ms` (line 540), `pool_conn_is_stale` (line 548), `pool_track_active` (line 298), `pool_release_slot_locked` (line 575).

- [ ] **Step 3 (TDD): Write the failing interrupt test** in the **existing** `tests/test_mysql_integration.c` (already CI-gated: needs MySQL on `127.0.0.1:3306`, uses `MYSQL_ROOT_PASSWORD` env). Add a `test_mysql_kill_query()` that (a) opens a pool with `max_open_conns >= 2` on the integration DSN, acquires conn A, starts `SELECT SLEEP(5)` in a worker thread (or via a future), then on conn A calls the backend interrupt (`db->backend->interrupt(db)` — `corm_backend_supports_interrupt(db)` must now be **true** for MySQL), and asserts the worker's query **returns in well under 5 s**; (b) exhausts a single-connection pool, calls the interrupt on its only in-use connection, and asserts it degrades to mark-only (no crash, query completes naturally). Register the new test in the file's main list. Locally this suite is skipped without a MySQL service (matching the file's existing gating); CI runs it against the MySQL service container.

- [ ] **Step 4: Implement `mysql_interrupt` in `src/backend/mysql/mysql.c`** and wire the vtable. There is no free-form `corm_log()` API — warnings go through the connection's `corm_logger_fn` callback (`db->logger(level, msg, 0, db->logger_user_data)`); copy the logger out under `db->backend_lock` exactly like `corm_record_op_result` does (corm.c:855-869). `mysql_interrupt` is defined inside the `#ifdef CORM_HAVE_MYSQL` block, next to the other `mysql_*` functions:

```c
static void
mysql_interrupt(corm_t* db)
{
    if (!db || !db->conn) {
        return;
    }
    MYSQL* handle = (MYSQL*)db->conn;
    unsigned long tid = mysql_thread_id(handle);

    corm_logger_fn logger = NULL;
    void*          logger_ud = NULL;
    pthread_mutex_lock(&db->backend_lock);
    logger    = db->logger;
    logger_ud = db->logger_user_data;
    pthread_mutex_unlock(&db->backend_lock);

    if (!db->owning_pool) {
        if (logger) {
            logger(CORM_LOG_WARN, "mysql_interrupt: no owning pool; degrade to mark-only",
                   0, logger_ud);
        }
        return;
    }
    corm_t*    ctrl = NULL;
    corm_err_t rc   = corm_pool_try_acquire(db->owning_pool, &ctrl);
    if (rc != CORM_OK || !ctrl) {
        if (logger) {
            logger(CORM_LOG_WARN, "mysql_interrupt: pool exhausted; degrade to mark-only",
                   0, logger_ud);
        }
        return;
    }
    char stmt[64];
    int  stmt_len = snprintf(stmt, sizeof(stmt), "KILL QUERY %lu", tid);
    if (mysql_real_query(ctrl, stmt, (unsigned long)stmt_len) != 0) {
        if (logger) {
            logger(CORM_LOG_WARN, "mysql_interrupt: KILL QUERY failed", 0, logger_ud);
        }
    }
    corm_pool_release(db->owning_pool, ctrl);
}
```

Replace the `.interrupt = NULL` block (mysql.c:640-644, including its comment) with `.interrupt = mysql_interrupt,`. `corm_pool_try_acquire`/`corm_pool_release` are visible via `mysql_internal.h` → `internal/corm_internal.h` (struct fields) and the public `corm/pool.h` declarations (pulled in through the `corm/corm_pub.h` chain).

- [ ] **Step 5: Update `docs/THREAD_SAFETY.md`** interrupt-capability table: MySQL → **Yes** (degrades to mark-only when the owning pool is exhausted).

- [ ] **Step 6: Verify + commit**

Run:
```bash
cmake --build build --parallel "$(nproc)" && cd build && ctest --output-on-failure   # 30/30 (new tests in existing suites)
python3 scripts/check_style_layout.py
cmake --build build-asan --parallel "$(nproc)" && cd build-asan && ctest --output-on-failure
cmake -B build-tsan -DCMAKE_BUILD_TYPE=Debug -DCORM_BUILD_TESTS=ON -DCORM_ENABLE_TSAN=ON
cmake --build build-tsan --parallel "$(nproc)" && cd build-tsan && ctest --output-on-failure
clang-format-19 --dry-run -Werror include/corm/pool.h src/runtime/pool.c src/backend/mysql/mysql.c tests/test_pool.c tests/test_mysql_integration.c
```

(CI MySQL integration test runs in CI, not locally, unless a MySQL service is up.)

```bash
git add -A
git commit -m "feat(mysql): KILL QUERY interrupt via pool-borrowed control conn"
```

---

## Task 3 (T3): Real per-connection allocator wiring (ctx-routed helpers)

**Files:**
- Modify: `src/internal/corm_internal.h` (declare the 5 ctx helpers + `corm_result_set_owner`), `src/core/corm.c` (implement them), `include/corm/result.h` (add one internal owner field to `struct corm_result`), `src/core/result.c` (route all its alloc/free sites through the owner), `src/query/*.c` (route all `corm_*alloc/free` sites via `q->db`), `src/runtime/pool.c` (route the two per-connection err-string frees), `include/corm/corm.h` (rewrite the "reserved/no-op" doc), `tests/test_core.c` (rewrite `test_connection_allocator_api` as the counting test).

Today `db->malloc_fn/realloc_fn/free_fn/strdup_fn` are written (open-time snapshot in `corm_open_init_fields`, corm.c:568-581; setter `corm_set_connection_allocator`, corm.c:1063-1083) but **never read** — a documented reserved no-op. Make them real by routing CORM-layer allocation paths through ctx helpers that use the per-connection fns when set, else fall back to the global atomics. **Driver-internal (backend `.c`) allocations stay global.**

Key structural facts (verified at 770e8a8):
- `corm_query_t` already has `struct corm* db` — every `src/query/*.c` site has `q->db` (or a `corm_t* db` parameter) in scope.
- `corm_result_t` has **no** owner — add an internal field `struct corm* _alloc_ctx; /**< Allocator context (NULL = global allocator; internal) */` to `struct corm_result` in `include/corm/result.h` (precedent: `_data_block`/`_dt_cache` are internal fields of the same public struct).
- `result.c` sites use `corm_calloc`/`corm_free` → need a 5th helper `corm_ctx_calloc`.
- CORM-layer `corm_result_new` call sites: `src/query/query_preload.c:477` (set owner `q->db`). `src/cache/cache_codec.c:607` (decode) has **no** `corm_t` in scope → owner stays NULL (global) — documented, not a defect. Backend `corm_result_new` sites (sqlite3.c:678/738, postgres.c:636, mysql_query.c:60/430, etc.) stay global by spec.
- Pool: `pool->dsn` strdup (pool.c:362) is pool-level (no connection) → stays global; per-connection cleanup `corm_free(db->err_msg)` / `corm_free(db->err_sql)` (pool.c:781/783) → route via `db`.

- [ ] **Step 1 (TDD): Write the failing counting test** by **rewriting the existing** `test_connection_allocator_api` in `tests/test_core.c` (line 219, currently asserts only "setter is safe, connection stays usable"). Reuse the file's existing counting hooks `my_malloc/my_realloc/my_free/my_strdup` + `g_alloc_count` (lines ~140-172). New body:
  1. `corm_open("sqlite3://:memory:", &db)`; `g_alloc_count = 0;`
  2. `corm_set_connection_allocator(db, my_malloc, my_realloc, my_free, my_strdup);`
  3. Exercise CORM-layer ctx paths: `CREATE TABLE` + `INSERT` + `corm_raw` SELECT (rows + strings + datetime if cheap), a `corm_query` build with a where-clause (query-build buffers), and `corm_result_release`.
  4. `assert(g_alloc_count > 0)` — the custom allocator **was used** (fails before wiring: it's never consulted).
  5. `corm_close(db); assert(g_alloc_count == 0)` — net-zero: every custom byte freed through the custom free.
  Keep the suite count at 30 (existing test, no new file).

  Run (RED): `cmake --build build --parallel "$(nproc)" && cd build && ctest -R test_core --output-on-failure` → assert #4 fails.

- [ ] **Step 2: Implement the 5 ctx helpers in `src/core/corm.c`** and declare in `src/internal/corm_internal.h` next to `corm_malloc` (line 12):

```c
/* corm_ctx_alloc — use ctx->malloc_fn when set, else the global atomic (NULL-safe).
 * The four per-connection fields are written under backend_lock by
 * corm_set_connection_allocator, so read them out under the same lock (same
 * pattern as corm_record_op_result, corm.c:855-869) to stay TSan-clean. */
void*
corm_ctx_alloc(corm_t* ctx, size_t size)
{
    corm_malloc_fn fn = NULL;
    if (ctx) {
        pthread_mutex_lock(&ctx->backend_lock);
        fn = ctx->malloc_fn;
        pthread_mutex_unlock(&ctx->backend_lock);
    }
    if (fn) {
        return fn(size);
    }
    corm_malloc_fn g = atomic_load_explicit(&g_malloc_fn, memory_order_acquire);
    return g ? g(size) : malloc(size);
}
/* corm_ctx_realloc(ctx, p, size): ctx->realloc_fn else global (NULL p OK).
 * corm_ctx_free(ctx, p): ctx->free_fn else global; free(NULL) is a no-op.
 * corm_ctx_strdup(ctx, s): ctx->strdup_fn else global; NULL s → NULL.
 * corm_ctx_calloc(ctx, n, size): ctx->malloc_fn(n*size) + memset 0,
 *   else corm_calloc(n, size); (n*size overflow-checked like corm_result_new). */
```

All five: NULL `ctx` → pure global fallback (identical to today's behavior).

- [ ] **Step 3: Route the allocation sites.**
  - `include/corm/result.h`: add the `_alloc_ctx` field to `struct corm_result`.
  - `src/internal/corm_internal.h`: declare `void corm_result_set_owner(corm_result_t* r, corm_t* owner);` (inline in `src/core/result.c`: sets `r->_alloc_ctx` when `r` non-NULL, NULL owner allowed).
  - `src/core/result.c`: replace every `corm_calloc/corm_malloc/corm_realloc/corm_free/corm_strdup` with `corm_ctx_calloc(r->_alloc_ctx, ...)` / `corm_ctx_alloc(...)` / `corm_ctx_free(r->_alloc_ctx, ...)` etc. (the container `r` itself is allocated via `corm_calloc` — that one stays global; it is created before an owner can be attached, and every backend-created result has `_alloc_ctx == NULL` → same behavior as today).
  - `src/query/*.c` (88 sites in `dialect.c, expression.c, expression_subq.c, query_batch.c, query.c, query_cte.c, query_exec.c, query_preload.c`): replace with `corm_ctx_*` passing `q->db` (or the `corm_t* db` parameter where the function has one).
  - `src/query/query_preload.c:477`: after `corm_result_new`, call `corm_result_set_owner(sub, q->db);`.
  - `src/runtime/pool.c:781/783`: `corm_free(db->err_msg)` → `corm_ctx_free(db, db->err_msg)`; same for `err_sql`. Leave `pool->dsn` (pool.c:362) global.
  - **Do not touch** `src/backend/**`, the global helpers themselves (`corm_malloc/corm_free/...` in corm.c:94-130), or anything in `src/core/result.c`'s `retain/release` refcount logic (only its allocation calls change).

- [ ] **Step 4: Rewrite the public doc.** In `include/corm/corm.h` (lines 229-237), replace the "Reserved / currently not applied … Do not rely on per-connection allocators yet" note with:
  "Effective for CORM-layer result-set, query-build, preload/batch, and pool per-connection allocations on this connection. The open-time snapshot of the global allocator is the initial per-connection value; passing NULL for a callback falls back to the corresponding global hook. Driver-internal (backend) allocations still use the global allocator. Allocations and frees are always paired through the same context, so a custom allocator is safe for the lifetime of the connection."

- [ ] **Step 5: Verify + commit**

Run:
```bash
cmake --build build --parallel "$(nproc)" && cd build && ctest --output-on-failure   # 30/30, counting test net-zero
python3 scripts/check_style_layout.py
cmake --build build-asan --parallel "$(nproc)" && cd build-asan && ctest --output-on-failure
cmake --build build-tsan --parallel "$(nproc)" && cd build-tsan && ctest --output-on-failure
clang-format-19 --dry-run -Werror src/core/corm.c src/core/result.c src/internal/corm_internal.h include/corm/result.h include/corm/corm.h src/query/*.c src/runtime/pool.c
g++ -fsyntax-only -xc++ -std=c++17 -Iinclude include/corm/*.h
```

```bash
git add -A
git commit -m "feat(alloc): route CORM-layer result/query/pool allocations through per-connection allocator"
```

---

## Final: whole-branch review + PR

- [ ] **Step 1: Full-branch regression**

Run:
```bash
cmake --build build --parallel "$(nproc)" && cd build && ctest --output-on-failure   # 30/30 (all new tests live in existing suites)
python3 scripts/check_style_layout.py
clang-format-19 --dry-run -Werror $(git diff --name-only 770e8a8..HEAD -- '*.c' '*.h' | tr '\n' ' ')
cmake --build build-asan --parallel "$(nproc)" && cd build-asan && ctest --output-on-failure
```

- [ ] **Step 2: Run the whole-branch code review** (superpowers:subagent-driven-development final review) and fix any Important/Critical findings in one fix-wave, then a scoped re-review.

- [ ] **Step 3: Open the PR** (like the hardening cycle) and monitor CI:

```bash
git push -u origin feat/corm-improvements
gh pr create --base master --title "refactor: CORM improvements — backend splits, complexity, hashed cache keys, MySQL KILL QUERY, ctx allocator"
gh pr checks <n> --watch --interval 60 --repo quintin-lee/CORM
```

---

## Acceptance criteria

1. 11 dead-code items annotated (none deleted); suite-count docs read 30.
2. `sqlite3.c` and `postgres.c` split into 3 TUs each; `check_style_layout.py` reports no file > 1200 lines; ctest 30/30 + ASan clean.
3. `expr_free_node`, `corm_find_next_placeholder`, `corm_sanitize_sql`, `expr_clone_depth`, `expr_render`, `build_insert_sql` all at cognitive ≤ 30; zero behavior change (30/30 + ASan).
4. Cache keys carry the SHA-256 table hash; `CORM_MAX_TABLE_NAME_LEN` removed; `test_table_name_unbounded` passes (200-char name → `CORM_OK`).
5. `corm_pool_try_acquire` returns `CORM_ERR_BUSY` (not block) on an exhausted single-conn pool; `mysql_interrupt` issues `KILL QUERY` via a pool-borrowed control conn and degrades to mark-only when exhausted; THREAD_SAFETY.md updated.
6. `corm_ctx_alloc/realloc/free/strdup/calloc` route CORM-layer result/query/pool allocations via the `corm_result_t._alloc_ctx` owner field; the rewritten counting-allocator test reaches net-zero at `corm_close` and proves the custom allocator was used; `corm_set_connection_allocator` doc no longer says reserved/no-op.
7. All per-commit gates green; ASan + TSan clean; one PR.

## Out of scope
- Real allocator wiring inside backend driver code (stays global).
- Complex-file splits beyond sqlite3.c and postgres.c.
- Oracle/MongoDB interrupt support.
- Multi-backend integration matrix (CI-only).
