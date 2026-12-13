# CORM Improvements — Design (6 tasks, single PR)

Branch: `feat/corm-improvements` off `master` @ 770e8a8.
Execution order: **T6 → T1 → T2 → T5 → T4 → T3**. One PR at the end.
All tasks: per-task TDD where behavior changes, dual review (spec + quality),
zero scope creep, per-commit gates (clang-format-19, check_style_layout.py,
ctest 30/30, C++ header compat, conventional commits).

## T6 — Dead-code triage + doc drift fix

Triage the 11 degree-0 items from the codebase-memory graph. Ruling
categories:

- **truly-dead** → delete
- **dynamic-dispatch-alive** (qsort comparators, TLS ctor, once-init
  helpers, stmt-cache destroy callback, test-macro wrappers) → keep +
  add a one-line annotation comment explaining why it appears
  unreferenced
- **test-only** → keep

Items: `corm_error_tls_key_init`, `mongo_cmp_index_info`,
`mongo_global_init`, `mysql_cmp_idx_row` (mysql_ddl.c),
`mysql_lib_init_once`, `redis_ssl_init_once`, `sqlite_finalize_stmt`,
`sec45_free`, `sec45_strdup`, `sec76_fail_malloc`, `sec76_fail_realloc`.

Also: fix doc drift "29 CTest suites" → "30 CTest suites" in
`AGENTS.md` and `README.md` (the suite count is now 30 at 770e8a8).

Gate: `check_style_layout.py` + ctest 30/30 unchanged. No behavior
change expected.

## T1 — Split oversized backend files

Only two files exceed the 1200-line hard cap or are close:

- `src/backend/sqlite3/sqlite3.c` (1200 lines, exactly at hard cap)
- `src/backend/postgres/postgres.c` (1135 lines)

All other backend DSN/DDL/QUERY files are already split
(mysql_dsn.c 382, mysql_query.c 629, mysql_ddl.c 518, oracle_dsn.c 529,
oracle_query.c 579, postgres_dsn.c 471).

### sqlite3.c → 3 files

| File | Contents | ~Lines |
|---|---|---|
| `sqlite3.c` (core) | stmt-cache, bind, exec, query, tx, lifecycle, vtable ctors | ~580 |
| `sqlite3_rows.c` | `sqlite_free_rows`, `sqlite_resolve_decl_type`, `sqlite_resolve_runtime_type`, `sqlite_read_cell`, `sqlite_fetch_row`, `sqlite_grow_array`, `sqlite_step_query_rows` | ~250 |
| `sqlite3_schema.c` | `sqlite_escape`, `sqlite_describe_table`, `sqlite_populate_index_columns`, `sqlite_describe_indexes`, `sqlite_create_index`, `sqlite_drop_index` | ~370 |

Shared helpers (e.g. `sqlite_get_stmt`, error-mapping) promoted to a
new internal header `src/backend/sqlite3/sqlite3_internal.h` if needed.
All moved functions become `static`; only the vtable entries and the
`corm_register_*` ctors remain external.

### postgres.c → 3 files

| File | Contents | ~Lines |
|---|---|---|
| `postgres.c` (core) | pending-dealloc, stmt-cache, lifecycle, build_result, vtable ctors | ~460 |
| `postgres_params.c` | `pg_free_params`, `pg_bind_params`, `pg_run_param_stmt`, `pg_exec`, `pg_extract_cell` | ~340 |
| `postgres_schema.c` | `pg_last_id`, `pg_describe_table`, `pg_affected`, `pg_describe_indexes`, `pg_advisory_lock/unlock`, `pg_create_index`, `pg_drop_index` | ~330 |

Shared helpers promoted to `src/backend/postgres/postgres_internal.h`.

Pure moves + `static` → file-local. No behavior change. Gate:
`check_style_layout.py` (all files ≤ 1200 lines) + ctest 30/30 +
ASan build regression.

## T2 — Split 6 high-complexity functions (zero behavior change)

Current cognitive-complexity hotspots (from codebase-memory at 770e8a8):

| Function | Cog / Lines | File | Target |
|---|---|---|---|
| `expr_free_node` | 123 / 113 | `src/query/expression.c` | extract per-node-type free builders |
| `corm_find_next_placeholder` | 84 / 108 | `src/query/builder.c` | extract dialect-specific placeholder scanners |
| `corm_sanitize_sql` | 81 / 120 | `src/core/corm_error.c` | at 120-line hard cap; extract per-check helpers |
| `expr_clone_depth` | 83 / 116 | `src/query/expression.c` | extract per-node-type clone builders |
| `expr_render` | 65 / 87 | `src/query/expression.c` | extract per-node-type renderers |
| `build_insert_sql` | 55 / 106 | `src/query/builder.c` | extract cols/values/upsert sub-builders |

Cognitive target ≤ 30 per extracted function. Nested depth ≤ 5.
Existing test suites (`test_query`, `test_batch`, `test_upsert`,
`test_soft_delete`, `test_preload`, `test_predicates`) are the guard.
ASan regression.

## T5 — Hash effective table name in cache keys + remove 128-char limit

Replace the plaintext table name in **both** cache-key families with
SHA-256 64-hex of the **effective** table
(`corm_query_effective_table(q)`):

- `ver_key[256]` format `"%s:v%s"` (cache.c:382/461)
- `qkey[320]` format `"%s:q:%s:v%s:%s"` (cache.c:440-445/638/719)

New SHA-256 table-hash helper reuses the existing query-hash
infrastructure (`corm_cache_hash_query_sha256`). Invalidation paths
all route through the same two key helpers, so hashing there is
automatically consistent. Redis-persisted old keys are orphaned but
TTL out naturally.

**Remove** `CORM_MAX_TABLE_NAME_LEN=128`:
- `include/corm/types.h:25` — delete the `#define`
- `src/model/model.c:209` — remove the length check in
  `corm_validate_model()`
- `tests/test_model.c:307` — `test_table_name_length_limit` →
  `test_table_name_unbounded`: a 200-char table name registers with
  `CORM_OK`

Doc updates: `docs/ARCHITECTURE.md` cache-key section, any mention of
the 128-char limit in README/ARCHITECTURE.

Gate: ctest 30/30 + new test + Redis cache integration test if
available locally.

## T4 — MySQL `KILL QUERY` interrupt + `corm_pool_try_acquire`

Add non-blocking pool API:

```c
// pool.h
corm_err_t corm_pool_try_acquire(corm_pool_t* pool, corm_t** out_db);
```

Single-connection pool: returns `CORM_ERR_BUSY` immediately instead of
deadlocking.

`mysql_interrupt(db)` in `src/backend/mysql/mysql.c`:

1. `mysql_thread_id((MYSQL*)db->conn)` → `tid`
2. `corm_pool_try_acquire(db->owning_pool, &ctrl)` → on failure:
   degrade to mark-only (log warning, return); no KILL issued
3. On success: `mysql_real_query(ctrl, "KILL QUERY <tid>")` on `ctrl`
4. `corm_pool_release(db->owning_pool, ctrl)`
5. vtable `.interrupt = mysql_interrupt` replaces `NULL` at
   mysql.c:643

Update `docs/THREAD_SAFETY.md` interrupt-capability table:
MySQL → "Yes (degrades to mark-only when pool exhausted)".

Tests:
- Unit: stub backend, pool-exhausted path → mark-only, no crash
- Integration (CI MySQL): start a `SELECT SLEEP(5)`, call
  `corm_future_cancel()`, assert the future returns early

Gate: ctest 30/30 + new tests + ASan + TSan regression.

## T3 — Per-connection allocator wiring (ctx-routed helpers)

New internal helpers in `src/internal/corm_internal.h`:

```c
void* corm_ctx_alloc(corm_t* ctx, size_t size);
void* corm_ctx_realloc(corm_t* ctx, void* p, size_t size);
void  corm_ctx_free(corm_t* ctx, void* p);
char* corm_ctx_strdup(corm_t* ctx, const char* s);
```

Semantics: if `ctx != NULL` and `ctx->malloc_fn` is set, use it;
otherwise fall back to the global atomics (`g_malloc_fn` etc.).
No TLS. `ctx` may be NULL (always falls back to globals).

Routing sites:
- Result row/cell/datetime allocation → `corm_ctx_alloc(q->db, ...)`
- Query build (param buffers, where strbuf) → `corm_ctx_alloc(q->db, ...)`
- Pool path allocations → `corm_ctx_alloc(ctx, ...)`

Driver-internal allocations (inside backend `.c` files) stay global —
the C-level allocators are not routed through the ctx helpers.

Update `include/corm/corm.h` doc for `corm_set_connection_allocator`:
the "reserved / not applied" note is replaced with the real semantics:
"Effective for result-set, query-build, and pool allocations on this
connection. Open-time snapshot of the global allocator is used as the
initial per-connection value. Driver-internal allocations still use
the global allocator."

Test: counting allocator — set a custom allocator on a sqlite3
connection, exercise query + result paths, assert at `corm_close`
that all custom-allocator bytes are net-zero (everything freed).
ASan regression.

Gate: ctest 30/30 + new counting test + ASan + TSan regression.

---

## Verification gates (per commit)

| Check | Command |
|---|---|
| Format | `clang-format-19 --dry-run -Werror <files>` |
| Layout | `python3 scripts/check_style_layout.py` |
| Tests | `cd build && ctest --output-on-failure` (30/30) |
| C++ headers | `g++ -fsyntax-only -xc++ -std=c++17 -Iinclude include/corm/*.h` |
| ASan (T1/T2/T4/T3) | `cmake -B build-asan -DCORM_ENABLE_ASAN=ON && ctest` |
| TSan (T4/T3) | `cmake -B build-tsan -DCORM_ENABLE_TSAN=ON && ctest` |

## Out of scope

- Real allocator wiring inside backend driver code (mysql.c,
  postgres.c internal allocs) — remains global
- Complex-file splits beyond sqlite3.c and postgres.c
- Oracle/MongoDB interrupt support (out of scope for this PR)
- Multi-backend integration matrix (CI-only)
