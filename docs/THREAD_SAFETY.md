# CORM Thread-Safety Guide

One `corm_t` may be shared across threads. All backend entry points are
serialized by a per-db recursive `backend_lock`, so concurrent
`corm_exec` / `corm_find` / `corm_create` / `corm_update` calls are safe
(but serialized — throughput on a single handle is single-lock bound;
use a pool for parallel write throughput).

## BUSY matrix

`CORM_ERR_BUSY` (0x0702) is a refusal, not a failure: retry later or
restructure. It is returned when:

| Caller does this … | … while this is true | Result |
|---|---|---|
| `corm_begin` / `corm_tx_begin` | async futures in flight (`async_inflight > 0`) | `CORM_ERR_BUSY` |
| `corm_query_async` submit | a transaction is open (`tx_depth > 0`) | `CORM_ERR_BUSY` |
| `corm_close` | futures in flight or tx open | `CORM_ERR_BUSY`, handle stays valid |
| `corm_pool_destroy` | connections checked out | `CORM_ERR_BUSY`, pool stays valid |

Transactions and async writes are mutually exclusive on one handle by
design: an async write landing inside someone else's transaction window
would silently break atomicity.

## Async ownership

At submit, the future deep-copies the expression tree, bound params and
string buffers. The caller keeps its `corm_query_t` and may modify or
free it immediately after `corm_query_async` returns. The future owns
its copies until `corm_future_free`.

Do not close the db before futures complete — `corm_close` refuses with
`CORM_ERR_BUSY`; wait on / free the futures first. Abandoned futures
(leaked `corm_future_t`) keep their worker thread alive.

### Backend cancellation capability

`corm_backend_supports_interrupt(db)` reports whether `corm_future_cancel()`
can abort an executing query:

| Backend   | Interrupt support | Notes |
|-----------|-------------------|-------|
| SQLite3   | Yes               | `sqlite3_interrupt()` |
| PostgreSQL| Yes               | `PQcancel()` |
| Oracle    | Yes               | `dpiConn_breakExecution()` |
| MySQL     | Yes               | `KILL QUERY <tid>` on a pool-borrowed control conn; degrades to mark-only when the owning pool is exhausted |
| MongoDB   | No                | Cancel only marks the future |

## Raw backend (SPI) contract

`db->backend->exec` and the `last_id` / `affected` getters are two
separate critical sections. Raw-SPI callers must hold `backend_lock`
across exec + getter, or use `exec2`, which returns both attributions
atomically. Never call a getter after releasing the lock and expect it
to describe your exec. `exec2 == NULL` means "not implemented": fall
back to `exec` + getters under one hold.

## What is NOT safe

- SQLite multi-process migration locking is a documented no-op:
  serialize multi-process SQLite migrations externally.
- `corm_raw(db, sql, NULL)` discards the result set — supported, but
  prefer `corm_exec` for statements.
- `corm_build_sql` requires a non-NULL model and returns
  `CORM_ERR_NULL` otherwise.
- Backend structs, statement caches and pooled connections must not be
  touched directly; go through the public API or hold `backend_lock`.
