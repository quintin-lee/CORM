# CORM Production Deployment & Infrastructure Guide

This guide covers peripheral infrastructure patterns, configuration guidelines, and pre-cutover verification commands for running CORM in production.

## 1. High-Availability Proxies & Connection Pooling

CORM manages an in-process thread-safe connection pool (`corm_pool_t`) with `CLOCK_MONOTONIC` wait timeouts and background health eviction, but does not implement server-side read/write splitting or automatic failover. Pair CORM with an external proxy for HA topologies:

### PgBouncer (`pool_mode = transaction`)

* **PgBouncer 1.21+** (protocol-level prepared statement tracking, `max_prepared_statements > 0`):
  * Works out of the box with CORM's default `stmt_cache_size = 0` (64-entry LRU cache).
  * Keep `max_prepared_statements` on PgBouncer larger than `max_open_conns * distinct_queries_per_service` (e.g. `max_prepared_statements = 100+`).
  * Ensure PgBouncer `server_reset_query` / transaction boundaries match `auth_type = scram-sha-256` on PostgreSQL 15+.
* **Stateless / legacy proxies** (`max_prepared_statements = 0` or proxies prohibiting named `PQprepare` across transaction switches):
  * Disable CORM's prepared statement cache in `corm_config_t`:
    ```c
    corm_config_t cfg = CORM_DEFAULT_CONFIG;
    cfg.stmt_cache_size = -1; /* uses unnamed PQexecParams on PostgreSQL and skips session SET statement_timeout/lock_timeout */
    ```
* **Verification**: Verified in CI by [tests/test_pgbouncer_integration.c](../tests/test_pgbouncer_integration.c) against both `max_prepared_statements = 100` (`stmt_cache_size = 64`) and `max_prepared_statements = 0` (`stmt_cache_size = -1`).

### ProxySQL / Cloud RDS Proxy (MySQL)

* **Timeouts & interrupt**: MySQL implements `.interrupt` (`mysql_interrupt()`) by issuing `KILL QUERY <tid>` on a separate control connection borrowed via `corm_pool_try_acquire()`, degrading to mark-only if no pool is attached or the pool is exhausted. Also configure server-side limits (`MAX_EXECUTION_TIME`, `wait_timeout`) and `cfg.timeout_ms`.
* **Session pinning**: Prefer ProxySQL transaction-level multiplexing or set `cfg.stmt_cache_size = -1` if multiplexing drops prepared statement handles mid-session.

### Oracle Database (ODPI-C / Instant Client)

* **TLS / Wallet**: Pass `protocol=tcps`, `wallet_dir=/path/to/wallet`, and `ssl_server_dn_match=true` query parameters in `oracle://` or `oci://` DSNs, or pair Instant Client `tnsnames.ora` / `sqlnet.ora`.
* **Advisory locks & migration safety**: Oracle advisory locks use `DBMS_LOCK.ALLOCATE_UNIQUE` inside an autonomous transaction + `DBMS_LOCK.REQUEST`/`RELEASE`. Ensure the schema user has `EXECUTE ON DBMS_LOCK` privilege when running concurrent `corm_migrator_*` deployments.

## 2. MongoDB TLS + SCRAM + Replica Set Transactions

* **DSN format**:
  ```text
  mongodb://user:pass@host1:27017,host2:27017/appdb?authSource=admin&replicaSet=rs0&tls=true&tlsCAFile=/etc/ssl/certs/ca.crt
  ```
* **Multi-document transactions**: MongoDB requires collections and indexes to exist before writing inside a replica set transaction; call `corm_auto_migrate()` at startup prior to transactional traffic.
* **Verification**: Verified in CI against a live TLS + SCRAM + `rs0` MongoDB 7 replica set via [tests/test_mongodb_tls_txn.c](../tests/test_mongodb_tls_txn.c) (`CORM_REQUIRE_MONGO_TLS_TXN=1`).

## 3. Redis Cache & Distributed Locks (`fencing_token`)

* Redis locking (`corm_lock_acquire` / `corm_lock_renew` / `corm_lock_release`) implements single-instance atomic Lua locking with a monotonically increasing `fencing_token` (not Redlock).
* Downstream storage writers holding a lock should pass and validate `fencing_token` monotonically to guard against stale writes after GC/OS scheduling pauses. See [tests/test_redis_fencing.c](../tests/test_redis_fencing.c).

## 4. Observability (Prometheus / OpenTelemetry Bridge)

CORM exports metrics through two non-intrusive hooks rather than linking HTTP/OTLP dependencies:
* `corm_set_logger(db, logger_fn, user_data)` — per-query latency (`elapsed_us`) and error level
* `corm_pool_get_stats(pool, &stats)` — connection pool snapshot (`total`, `idle`, `active`, `waiters`)

Reference implementation: [examples/corm_prometheus_bridge.c](../examples/corm_prometheus_bridge.c) (built when `-DCORM_BUILD_EXAMPLES=ON`, verified in CI on `/metrics` scrape + `SIGTERM` graceful exit).

## 5. Pre-Cutover Soak & Continuous Fuzzing

* **Multi-backend soak test** ([tests/test_soak.c](../tests/test_soak.c)):
  ```bash
  # 2-hour pre-cutover soak against PostgreSQL:
  CORM_SOAK_DSN="postgres://app:pass@db-host:5432/appdb" \
  CORM_SOAK_DURATION_SEC=7200 \
  CORM_SOAK_WORKERS=8 \
  CORM_SOAK_OPS=0 \
  ./build/test_soak
  ```
  Monitor `rss_delta_kb`, `fd_delta`, and `db_connections` (`Threads_connected` / `pg_stat_activity`).
* **Automated schedule**: [.github/workflows/nightly.yml](../.github/workflows/nightly.yml) runs nightly multi-backend soak and `libFuzzer` + ASan runs (`fuzz_builder`, `fuzz_dialect`), and supports manual `workflow_dispatch` with custom `soak_duration_sec` / `fuzz_seconds`.
