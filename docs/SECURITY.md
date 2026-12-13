# CORM Security Guide

This document describes CORM's security design, known limitations, and
best practices for secure usage.

## Table of Contents

1. [SQL Injection Prevention](#sql-injection-prevention)
2. [Sensitive Data Handling](#sensitive-data-handling)
3. [Error Message Sanitization](#error-message-sanitization)
4. [Connection Pool Security](#connection-pool-security)
5. [Query Complexity Limits](#query-complexity-limits)
6. [Thread Safety](#thread-safety)
7. [Secure Coding Checklist](#secure-coding-checklist)
8. [Threat Model](#threat-model)

---

## SQL Injection Prevention

CORM uses parameterized queries with dialect-aware placeholder rewriting
(`?` for SQLite/MySQL, `$N` for PostgreSQL, `:N` for Oracle). All user data should be passed
through `corm_query_bind()` or `corm_query_set()` rather than string
interpolation.

### Safe APIs (input validated)

The following APIs validate or parameterize their input:

| API | Protection |
|-----|-----------|
| `corm_query_where()` / `corm_query_or_where()` | Supports `?` placeholders + `corm_query_bind()` |
| `corm_query_where_expr()` / `corm_query_or_where_expr()` | Expression tree AST, auto-binds params |
| `corm_query_where_in()` / `corm_query_or_where_in()` | Parameterized IN clause |
| `corm_query_where_between()` / `corm_query_or_where_between()` | Parameterized BETWEEN |
| `corm_query_set()` | Parameterized SET column |
| `corm_query_order()` | Validated via `corm_is_valid_order_clause()` |
| `corm_query_returning()` | Validated via `corm_is_valid_returning_clause()` |
| `corm_query_on_conflict()` | Validated via `corm_is_valid_conflict_cols()` / `corm_is_valid_conflict_action()` |

### Unsafe APIs (raw SQL, caller must sanitize)

The following APIs accept raw SQL fragments and do **not** validate input.
**Do not pass untrusted user input to these APIs.**

| API | Risk | Mitigation |
|-----|------|-----------|
| `corm_query_join()` | Raw JOIN clause | Only pass static, developer-controlled strings |
| `corm_query_group()` | Raw GROUP BY clause | Only pass static, developer-controlled strings |
| `corm_query_having()` | Raw HAVING clause | Only pass static, developer-controlled strings |
| `corm_query_set_raw()` | Raw SET clause | Only pass static, developer-controlled strings |
| `corm_query_set_expr()` | Raw expression RHS | Only pass static, developer-controlled strings |
| `corm_exec()` / `corm_exec_params()` | Raw SQL string | Use `corm_exec_params()` with placeholders |
| `corm_raw()` / `corm_raw_params()` | Raw SQL query | Use `corm_raw_params()` with placeholders |

**Example of unsafe usage (DO NOT DO THIS):**

```c
// UNSAFE: user_input is concatenated directly into SQL
char where[256];
snprintf(where, sizeof(where), "name = '%s'", user_input);
corm_query_where(q, where);
```

**Example of safe usage (DO THIS):**

```c
// SAFE: parameterized query
corm_query_where(q, "name = ?");
corm_query_bind(q, (corm_value_t){.type = CORM_TEXT, .v.s = user_input});
```

---

## Sensitive Data Handling

### Do not embed secrets in SQL

Never include passwords, tokens, or PII directly in SQL strings. If a query
fails, the SQL text may be exposed through `corm_get_error()->sql`.

```c
// UNSAFE: password embedded in SQL
corm_exec(db, "UPDATE users SET password = 'secret123' WHERE id = 1");

// SAFE: use parameterized query
corm_exec_params(db,
    "UPDATE users SET password = ? WHERE id = ?",
    (corm_value_t[]){
        {.type = CORM_TEXT, .v.s = user_password},
        {.type = CORM_INT64, .v.i = user_id}
    }, 2);
```

### DSN credentials

Database credentials in DSN strings (e.g. `mysql://user:pass@host/db`) are
parsed and zeroed immediately after use by the backend driver. CORM does not
retain the plaintext DSN in the `corm_t` handle (only a SHA-256 hash is kept
for cache key separation).

### Error message sanitization

Enable `corm_config_t.sanitize_errors` to redact string literals in error
SQL messages:

```c
corm_config_t cfg = CORM_DEFAULT_CONFIG;
cfg.sanitize_errors = true;
corm_open_with_config("sqlite3://:memory:", &cfg, &db);
```

When enabled, `corm_get_error()->sql` will contain `[REDACTED]` instead of
the original string literal values.

---

## Error Message Sanitization

By default, `corm_get_error()` returns the unredacted SQL that caused the
error. This is useful for debugging but may leak sensitive data.

Set `sanitize_errors = true` in `corm_config_t` to enable automatic redaction
of string literals in error messages. String literals (single-quoted,
double-quoted, backtick-quoted, and PostgreSQL dollar-quoted) are replaced
with `[REDACTED]`.

---

## Connection Pool Security

### Default connection limits

`CORM_DEFAULT_CONFIG` sets `max_open_conns = 100` to prevent file descriptor
exhaustion. Set `max_open_conns = 0` to restore unlimited behavior (not
recommended for production).

```c
corm_config_t cfg = CORM_DEFAULT_CONFIG;
cfg.max_open_conns = 50;  // Limit to 50 concurrent connections
cfg.max_idle_conns = 10;  // Keep at most 10 idle connections
cfg.timeout_ms = 5000;    // 5 second acquire timeout
```

### Connection pooling best practices

- Always call `corm_pool_release()` when done with a pooled connection
- Never call `corm_close()` on a pooled connection (use `corm_pool_release()`)
- Set `conn_max_lifetime_ms` to rotate connections periodically
- Set `idle_timeout_ms` to reclaim stale connections

---

## Query Complexity Limits

`corm_config_t.max_query_complexity` (default 64) limits:

- WHERE expression nesting depth (checked in `corm_query_where_expr()`)
- JOIN clause count (checked in `corm_query_join()`)

Queries exceeding the limit are rejected with `CORM_ERR_BOUNDS`.

```c
corm_config_t cfg = CORM_DEFAULT_CONFIG;
cfg.max_query_complexity = 32;  // Stricter limit for untrusted input
```

---

## Thread Safety

One `corm_t` may be shared across threads. All backend entry points are
serialized by a per-handle recursive `backend_lock`. However, a single handle
is single-lock-bound; use a connection pool for parallel write throughput.

Transactions and async writes are mutually exclusive on one handle by design:
`CORM_ERR_BUSY` is returned if you attempt to begin a transaction while async
futures are in flight, or submit an async write while a transaction is open.

`corm_close()` refuses with `CORM_ERR_BUSY` while futures are in flight or a
transaction is open. Free all futures and commit/rollback transactions first.

---

## Secure Coding Checklist

- [ ] Use `corm_query_bind()` / `corm_query_set()` for all user data
- [ ] Never pass user input to `corm_query_join()`, `corm_query_group()`,
      `corm_query_having()`, `corm_query_set_raw()`, `corm_query_set_expr()`
- [ ] Enable `sanitize_errors = true` in production to redact error SQL
- [ ] Set `max_open_conns` to a reasonable limit (default: 100)
- [ ] Set `max_query_complexity` to limit query nesting (default: 64)
- [ ] Call `corm_pool_release()` (not `corm_close()`) on pooled connections
- [ ] Free all `corm_future_t` before calling `corm_close()`
- [ ] Commit or rollback all transactions before calling `corm_close()`
- [ ] Do not embed secrets (passwords, tokens, PII) in SQL strings
- [ ] Use `corm_exec_params()` / `corm_raw_params()` for parameterized queries

---

## Threat Model

| Threat | Mitigation | Residual Risk |
|--------|-----------|---------------|
| SQL injection via user input | Parameterized queries, placeholder binding | Low (if safe APIs used) |
| SQL injection via raw-clause APIs | Input validation on join/group/having/set_expr | Medium (caller responsibility) |
| Sensitive data in error messages | `sanitize_errors` option, `[REDACTED]` | Low (opt-in) |
| Connection exhaustion | `max_open_conns` default 100 | Low |
| Query DoS (deeply nested WHERE) | `max_query_complexity` default 64 | Low |
| Credential memory leakage | `corm_secure_zero()` on password fields | Low |
| Thread safety violations | Per-handle recursive `backend_lock` | Low (documented) |

---

## Reporting Security Issues

Please report security vulnerabilities to the project maintainers via the
issue tracker. Do not disclose sensitive information in public issues.
