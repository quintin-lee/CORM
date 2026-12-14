# CORM Thread-Safety, Ownership & Shutdown Guide

This document defines the exact concurrency, memory-ownership, cross-thread
pointer, and deterministic teardown guarantees for every public CORM handle.
Host servers and shims (such as `csilk`) can audit every wrapper function
directly against the matrix below.

---

## 1. Complete Thread-Safety & Ownership Matrix

| Handle / API | Concurrent calls on same instance? | Cross-thread handoff? | Ownership & Destruction | Synchronization |
|---|---|---|---|---|
| **`corm_pool_t`** | **Yes.** `corm_pool_acquire`, `corm_pool_acquire_timeout`, `corm_pool_try_acquire`, `corm_pool_release`, `corm_pool_with_conn`, `corm_pool_get_stats`, `corm_pool_set_on_open` are all safe across arbitrary worker threads. | **Yes** — designed to be shared globally across worker threads. | Caller owns pool; destroy exactly once via `corm_pool_destroy()`. Concurrent `acquire`/`try_acquire`/`get_stats` during destroy are synchronized; double-destroy or post-destroy use is UB. | Internal `pool->lock` + FIFO per-waiter condvars + drain barrier (`acquiring == 0`) + lock-free atomic stats. |
| **`corm_t`** (standalone) | **Serialized.** Backend entry points (`corm_exec*`, `corm_raw*`, `corm_find*`, `corm_create*`, `corm_update*`, `corm_delete*`, `corm_ping`, `corm_backup`) are serialized by a per-handle recursive `backend_lock`. Throughput is single-lock bound; use `corm_pool_t` for parallel throughput. | **Yes** with care, except active transactions and `corm_get_error()` snapshots (see below). | Destroy exactly once via `corm_close()` / `corm_close_ptr()`. Never call `corm_close()` concurrently on the same handle. | Per-handle recursive `backend_lock` + non-recursive `async_lock`. |
| **`corm_t`** (borrowed from `corm_pool_t`) | **Treat as borrower-owned.** Do not share a single borrowed `corm_t*` concurrently across workers for transactions or error reads. | **Only with external happens-before** (e.g. pass exclusive custody from thread A to thread B, never concurrent use). | **Pool owns handle.** MUST be returned to the same pool via `corm_pool_release(pool, db)` — **never** call `corm_close(db)` on a pooled connection. | Caller custody between `corm_pool_acquire*` and `corm_pool_release`. |
| **`corm_tx_t`** & explicit tx (`corm_begin`..`corm_commit`/`rollback`) | **No.** Transactions are single-thread affine and mutually exclusive with `corm_query_async()` on the same `corm_t`. | **No** (unless serialized externally with strict happens-before and no concurrent queries on the parent `corm_t`). | Caller owns `corm_tx_t*`; commit/rollback and call `corm_tx_free()` before releasing or closing `corm_t`. | Parent `db->backend_lock` only protects backend calls, not multi-statement tx isolation between threads. |
| **`corm_query_t`** & **`corm_expr_t`** | **No.** Mutable builders with zero internal locking. | **Only with external happens-before** and no concurrent mutation. | Caller owns builder; free with `corm_query_free()` / `corm_expr_free()`. At `corm_query_async()` submit, CORM deep-copies everything so the caller may immediately reuse or free the original `corm_query_t`. | None (thread-confined). |
| **`corm_future_t`** | **Yes** for `corm_future_wait`, `corm_future_wait_timeout`, `corm_future_ready`, `corm_future_status`, `corm_future_cancel`, `corm_future_get_error`, `corm_future_get_result`, `corm_future_get_affected_rows`. | **Yes.** `corm_future_wait()` / `corm_future_wait_timeout() == 1` establishes a happens-before edge with the worker's completion. | Caller owns future; call `corm_future_free()` **exactly once** (never concurrently with other calls on the same `f`). Safe to call before, concurrently with, or after `corm_close(db)`. | Internal `f->lock` + `f->cond` + single-join guard + 2-owner refcount. |
| **`corm_result_t`** | **Read-only indexed accessors: Yes** (if each thread holds a retained reference via `corm_result_retain()`). **Cursor/cache accessors (`corm_result_next`, `corm_result_reset`, `corm_result_datetime_str`): No** (mutate `current_row` / `_dt_cache` without locks). | **Yes.** After `corm_future_wait()` + `corm_future_get_result()` (or sync `corm_raw`/`corm_find`), the returned `corm_result_t*` **belongs to the calling thread** and is completely decoupled from `corm_t` and `corm_future_t`. | Reference-counted (starts at 1). Every creator/retainer must pair with `corm_result_release()`. Safe to use and release even after `corm_future_free()` and `corm_close()`. | `refcount_lock` guards retain/release; row/column payload is immutable once returned. |
| **`corm_cache_t`** | **Yes.** `corm_cache_get`/`set`/`del`/`invalidate_table` and attachment to multiple `corm_t` handles across threads are thread-safe. | **Yes.** | Caller owns cache. Detach from all connections (`corm_detach_cache` / `corm_close`) before `corm_cache_close()`. | Internal mutex/drain barrier (`closing` + `inflight`). |
| **`corm_model_t`** | **Yes (read-only).** Treat as immutable metadata after initialization. | **Yes.** | Caller/static storage; must outlive every connection and query referencing it. | Immutable after setup. |
| **`corm_migrator_t`** | **No.** Run sequentially during startup/admin phase. | **No.** | Caller owns migrator; free with `corm_migrator_free()`. Multi-process locking uses backend advisory locks (no-op on SQLite: serialize externally). | None (single-runner). |
| **Callbacks** (`on_open_fn`, `corm_logger_fn`) | **May fire concurrently** from multiple worker threads (and async worker threads for logger). `on_open_fn` runs **outside** `pool->lock` and must **not** re-enter `corm_pool_acquire*()` on the same pool. | `ctx` / `user_data` must be thread-safe and outlive all pools/connections using it. | Caller manages `ctx` / `user_data` lifetime. Clearing via `NULL` stops *future* dials/logs but does **not** drain an already-snapshotted in-progress invocation: keep `ctx` alive until `corm_pool_destroy()` / `corm_close()` completes (or use external sync). | `on_open_fn` snapshotted under `pool->lock`; logger stored atomically. |
| **Init-time globals** (`corm_init`, `corm_set_allocator`, `corm_register_backend`) | **No (init-time only).** Call once at startup before spawning worker threads. | N/A | Process-wide; never call `corm_set_allocator()` after any CORM allocation. | None (must precede multi-threaded use). |
| **Pure / TLS helpers** (`corm_dsn_parse`, `corm_err_string`, `corm_version`, `corm_dialect_*`, `corm_open_error`) | **Yes.** | `corm_open_error()` is **thread-local** — never pass its pointer to another thread. | Read-only static or thread-local buffers; never free. | Pure / `_Thread_local`. |

---

## 2. Cross-Thread Raw Pointer Rules (Shim Audit Checklist)

When wrapping CORM in a multi-threaded server or shim layer, **never** pass
any of these borrowed raw pointers across thread boundaries without copying
or retaining ownership first:

1. **`corm_get_error(db)`** and its `message` / `sql` / `backend` strings:
   owned by `db`, overwritten by the next CORM call on that `db`. Copy into
   caller-owned storage immediately while holding exclusive custody of `db`.
2. **`corm_open_error()`**: points to `_Thread_local` storage on the thread
   that called `corm_open*()`. Copy immediately on that thread; never hand
   the pointer to another thread.
3. **`corm_result_str()` / `corm_result_blob()` / `corm_result_col_name()`**:
   zero-copy views into `corm_result_t`. Valid only while the calling thread
   holds a live `corm_result_t` reference (or copy before `corm_result_release()`).
4. **`corm_dsn_parse()` `out_body`**: points directly into the caller's `dsn`
   buffer (not a heap copy).
5. **`corm_field_get_value()`**: zero-copy pointer into the caller's record
   struct.
6. **Pooled `corm_t*`**: check out per unit of work on a worker thread via
   `corm_pool_acquire*()` and return via `corm_pool_release()`. Do not stash
   a borrowed `corm_t*` in global state shared by concurrent workers.
7. **`corm_result_t*` across threads**: if a result set must move from a
   worker thread (or `corm_future_wait()` caller) to another thread, either
   transfer sole ownership (caller stops touching it after hand-off) or call
   `corm_result_retain()` before hand-off and use only read-only indexed
   accessors (not `corm_result_next()` / `corm_result_datetime_str()`).

---

## 3. Deterministic Shutdown & LIFO Teardown Semantics

CORM registers **no `atexit()` or global destructor teardown hooks** (backend
registration uses load-time constructors only, or explicit `corm_init()`).
Embedders have full control over teardown order.

> **Note on `CORM_AUTO_DB` / `CORM_AUTO_POOL`:** These are **lexical-scope**
> GCC/Clang `__attribute__((cleanup(...)))` stack macros (not `atexit`
> handlers). Because they discard errors from `corm_close_ptr()` /
> `corm_pool_destroy()`, library integrators managing long-lived handles
> should invoke `corm_close()`, `corm_close_ptr()`, and `corm_pool_destroy()`
> explicitly during LIFO shutdown and inspect their return codes.

### `corm_close(db)` / `corm_close_ptr(&db)` contract

1. Atomically sets `db->closing = 1` under `db->async_lock`, so any
   concurrent `corm_query_async()` submission fails immediately with
   `CORM_ERR_BUSY`, and any concurrent `corm_begin()` / `corm_tx_begin()`
   fails immediately with `CORM_ERR_CLOSED`.
2. If a transaction is still open (`tx_depth > 0`), reverts `db->closing = 0`
   and returns `CORM_ERR_BUSY` (leaving `db` valid so the caller can commit
   or roll back first).
3. For every tracked `corm_future_t` associated with `db`:
   - Unlinks the future from `db` and pins it so concurrent
     `corm_future_free()` cannot race.
   - Marks any incomplete future as cancelled (`CORM_ASYNC_CANCEL_REQ`) and
     calls `db->backend->interrupt(db)` when supported (with bounded
     exponential backoff retries to close the pre-step race window without
     flooding remote backends).
   - **Joins every async worker `pthread_t`** (`pthread_join`) and frees the
     future's internal query copy while `db` is still alive.
   - Incomplete futures deterministically complete with `CORM_ERR_ABORTED`
     and `result == NULL`; futures that already completed prior to close keep
     their completed status and decoupled `corm_result_t`.
4. Waits until `db->async_inflight == 0`, destroys the statement cache,
   closes the backend connection, scrubs config memory, destroys mutexes and
   condvars, and frees `db`.
5. **Zero leaked worker threads** remain when `corm_close()` returns `CORM_OK`.
   Any caller still holding a `corm_future_t*` may safely inspect its status
   / error / result and call `corm_future_free(f)` afterward (no double-join,
   no access to the closed `db`).

### `corm_pool_destroy(pool)` contract

1. Refuses with `CORM_ERR_BUSY` (without toggling shutdown) while any
   connection is checked out or dialing (`active > 0`).
2. Sets `pool->shutdown = 1`, wakes all queued FIFO waiters and the
   background health-reaper thread. In-flight `corm_pool_acquire*()` and
   `corm_pool_try_acquire()` calls fail immediately with `CORM_ERR_GENERIC`.
3. Blocks on `pool->drain_cond` until `pool->acquiring == 0`.
4. Joins the background health-reaper `pthread_t` (`pthread_join`).
5. Closes every idle connection via `corm_close()` outside `pool->lock`,
   scrubs the stored DSN, destroys synchronization primitives, and frees
   `pool`. **Zero background threads** remain on return.

### Recommended LIFO Server Teardown Order

1. Stop accepting new work / stop issuing new pool acquires or async submits.
2. Complete or cancel active work on borrowed connections and return every
   borrowed `corm_t*` via `corm_pool_release()` (wait/free any futures on
   borrowed connections first, as `corm_pool_release()` refuses with
   `CORM_ERR_BUSY` while `async_inflight > 0`).
3. Destroy connection pools via `corm_pool_destroy()`.
4. Close standalone connections via `corm_close()` / `corm_close_ptr()` (drains
   and joins any remaining async workers) and free remaining `corm_future_t*`
   handles via `corm_future_free()`.
5. Close shared `corm_cache_t*` handles via `corm_cache_close()`.
6. Release any retained `corm_result_t*` handles via `corm_result_release()`.

---

## 4. SQLite File-Based Single-Writer Pool Default

SQLite allows only one active writer at a time per database file. Multiple
writable pooled connections contending on the same file starve inside
`sqlite3_busy_timeout()` polling and eventually surface `CORM_ERR_BUSY`
(`database is locked`).

- **Default (`sqlite_single_writer >= 0`, i.e. `DEFAULT` or `ON`)**:
  `corm_pool_create()` automatically clamps writable file-based SQLite DSNs
  (`sqlite3:///path/to/app.db`, `/path/to/app.db`, `file:/path/to/app.db`) to
  `max_open_conns = 1` and `max_idle_conns = 1`. Concurrent writer threads
  serialize fairly through the pool's FIFO waiter queue without lock
  starvation.
- **Concurrent reads**: open a separate read-only pool using a SQLite URI
  with `mode=ro` or `immutable=1` (e.g.
  `sqlite3://file:/path/to/app.db?mode=ro`). Read-only URIs are **not**
  clamped and run concurrently against WAL snapshots.
- **Isolated `:memory:`**: always clamped to `1/1` (cannot be disabled).
- **Shared-cache in-memory (`mode=memory&cache=shared`)**: not clamped.
- **Explicit opt-out**: set
  `cfg.sqlite_single_writer = CORM_SQLITE_SINGLE_WRITER_OFF` (`-1`) to honor
  caller-supplied `max_open_conns` / `max_idle_conns` on file-based SQLite.

---

## 5. BUSY Matrix

`CORM_ERR_BUSY` (0x0702) is a refusal, not a failure: retry later or
restructure. It is returned when:

| Caller does this … | … while this is true | Result |
|---|---|---|
| `corm_begin` / `corm_tx_begin` | async futures in flight (`async_inflight > 0`) | `CORM_ERR_BUSY` |
| `corm_query_async` submit | a transaction is open (`tx_depth > 0`), handle is closing, or `async_inflight >= 64` | `CORM_ERR_BUSY` |
| `corm_close` | a transaction is open (`tx_depth > 0`) | `CORM_ERR_BUSY`, handle stays valid |
| `corm_pool_release` | async futures in flight on that connection (`async_inflight > 0`) | `CORM_ERR_BUSY`, connection stays checked out |
| `corm_pool_try_acquire` | no idle connection available | `CORM_ERR_BUSY` |
| `corm_pool_destroy` | connections checked out (`active > 0`) | `CORM_ERR_BUSY`, pool stays valid |

Transactions and async queries are mutually exclusive on one `corm_t` by
design: an async write landing inside someone else's transaction window
would silently break atomicity.

---

## 6. Async Ownership & Cancellation Capability

At submit, `corm_query_async()` deep-copies the expression tree, CTEs, bound
params, and string buffers. The caller keeps its `corm_query_t` and may
modify or free it immediately after `corm_query_async()` returns.

`corm_backend_supports_interrupt(db)` reports whether `corm_future_cancel()`
and `corm_close()` can abort an already-executing query:

| Backend | Interrupt support | Notes |
|---|---|---|
| SQLite3 | Yes | `sqlite3_interrupt()` |
| PostgreSQL | Yes | `PQcancel()` |
| Oracle | Yes | `dpiConn_breakExecution()` |
| MySQL | Yes | `KILL QUERY <tid>` on a pool-borrowed control conn; degrades to mark-only when the owning pool is exhausted |
| MongoDB | No | Cancel only marks the future (`CORM_ERR_ABORTED` on completion) |

---

## 7. Raw Backend (SPI) Contract

`db->backend->exec` and the `last_id` / `affected` getters are two separate
critical sections. Raw-SPI callers must hold `backend_lock` across exec +
getter, or use `exec2`, which returns both attributions atomically. Never
call a getter after releasing the lock and expect it to describe your exec.
`exec2 == NULL` means "not implemented": fall back to `exec` + getters under
one hold.

## 8. What Is NOT Safe

- SQLite multi-process migration locking is a documented no-op: serialize
  multi-process SQLite migrations externally.
- `corm_raw(db, sql, NULL)` discards the result set — supported, but prefer
  `corm_exec` for statements.
- `corm_build_sql` requires a non-NULL model and returns `CORM_ERR_NULL`
  otherwise.
- Backend structs, statement caches, and pooled connections must not be
  touched directly; go through the public API or hold `backend_lock`.
