# CORM Backend Driver Development Guide

This guide explains how to develop, register, and integrate custom database backend drivers for the **CORM** library.

---

## 1. Architecture Overview

CORM abstracts database access through the `corm_backend_t` virtual method table defined in [`include/corm/backend.h`](../include/corm/backend.h). 

Each backend driver implements functions for connection lifecycle, query execution, transaction control, table introspection, and distributed advisory locking. The in-tree backends are SQLite3, MySQL, PostgreSQL, MongoDB, and Oracle (via ODPI-C); non-SQL backends may implement the optional structured hooks instead of relying on the SQL builder.

```
+-------------------------------------------------------------+
|                      CORM Public API                        |
|   corm_open(), corm_exec_params(), corm_find(), migrator   |
+-------------------------------------------------------------+
                               |
                               v
                     +-------------------+
                     |  corm_backend_t   |
                     +-------------------+
                       /     |     |     \
                      v      v     v      v
           +---------+ +-----+ +------+ +-------+ +--------+
           | sqlite3 | |mysql| |pg/lib| |mongodb| | oracle |
           +---------+ +-----+ +------+ +-------+ +--------+
```

---

## 2. Virtual Method Table (`corm_backend_t`)

A backend implementation defines a static `corm_backend_t` struct with the following function pointers:

```c
typedef struct corm_backend {
  size_t struct_size;       /**< sizeof(corm_backend_t) — required (CORM_BACKEND_HEADER) */
  uint32_t abi_version;     /**< CORM_ABI_VERSION (or 0 to skip check) */
  const char *name;         /**< Backend identifier (e.g., "sqlite3", "custom") */
  corm_backend_type_t type; /**< Enum matching dialect logic (SQLITE, MYSQL, POSTGRES, ...) */

  /* Connection Lifecycle */
  corm_err_t (*open)(struct corm *db, const char *dsn);
  corm_err_t (*close)(struct corm *db);
  corm_err_t (*ping)(struct corm *db);

  /* Query Execution */
  corm_err_t (*exec)(struct corm *db, const char *sql, corm_value_t *params, int param_count);
  corm_err_t (*query)(struct corm *db, const char *sql, corm_value_t *params, int param_count, struct corm_result **out);

  /* Transactions */
  corm_err_t (*begin)(struct corm *db);
  corm_err_t (*commit)(struct corm *db);
  corm_err_t (*rollback)(struct corm *db);

  /* Utility & Introspection */
  size_t (*escape_string)(struct corm *db, char *dst, const char *src, size_t len);
  int64_t (*last_insert_id)(struct corm *db);
  int (*rows_affected)(struct corm *db);
  corm_err_t (*describe_table)(struct corm *db, const char *table_name, corm_column_info_t **out, int *count);
  corm_err_t (*describe_indexes)(struct corm *db, const char *table_name, corm_index_info_t **out, int *count);

  /* Distributed Locks */
  corm_err_t (*advisory_lock)(struct corm *db, int64_t lock_id);
  corm_err_t (*advisory_unlock)(struct corm *db, int64_t lock_id);

  /* Atomic exec + attribution (required for in-tree backends).
   * NULL = core falls back to exec + getters. Invoked with backend_lock
   * already held; must NOT lock. */
  corm_err_t (*exec2)(struct corm *db, const char *sql, corm_value_t *params, int param_count,
                      int64_t *out_last_id, int *out_affected);

  /* Optional structured hooks for non-SQL backends (NULL = use SQL builder) */
  corm_err_t (*find_query)(struct corm *db, const struct corm_query *q, struct corm_result **out);
  corm_err_t (*insert_record)(struct corm *db, const struct corm_model *model,
                              const void *record, int64_t *out_insert_id);
  corm_err_t (*insert_batch)(struct corm *db, const struct corm_model *model,
                             const void *records, int count, int *out_inserted);
  corm_err_t (*update_query)(struct corm *db, const struct corm_query *q, int *out_affected);
  corm_err_t (*delete_query)(struct corm *db, const struct corm_query *q, int *out_affected);
  corm_err_t (*aggregate_query)(struct corm *db, const struct corm_query *q, corm_agg_op_t op,
                                const char *field, corm_value_t *out_val);
  corm_err_t (*ensure_model)(struct corm *db, const struct corm_model *model);
  corm_err_t (*create_index)(struct corm *db, const char *table, const char *column,
                             const char *name, unsigned int flags);
  corm_err_t (*drop_index)(struct corm *db, const char *table, const char *name);
  void (*interrupt)(struct corm *db); /**< Optional thread-safe non-blocking query cancel */
} corm_backend_t;
```

---

## 3. Step-by-Step Implementation

### Step 1: Implement `open` and `close`
- `open`: Parses driver-specific parameters from the DSN string, initializes the database client handle, and attaches it to `db->conn`.
- `close`: Releases all client resources and frees `db->conn`.

### Step 2: Implement `exec` and `query`
- `exec`: Executes write queries (`INSERT`, `UPDATE`, `DELETE`, `DDL`). Sets `db->rows_affected_val` and `db->last_insert_id_val`.
- `query`: Executes read queries (`SELECT`). Allocates and populates an opaque `corm_result_t` using `corm_result_new(column_count, row_count)`, `corm_result_set_column()`, and `corm_result_set_cell()`.
- `exec2` (required for in-tree backends): returns `last_insert_id` and `rows_affected` atomically with the exec, avoiding a race between separate exec and getter calls. It is invoked with `backend_lock` already held and must not lock; set it to `NULL` only if you accept the fallback race.

### Step 3: Implement Advisory Locking (`advisory_lock` / `advisory_unlock`)
- Required for safe concurrent schema migrations across processes/nodes.
- PostgreSQL: `SELECT pg_advisory_lock(id)` / `SELECT pg_advisory_unlock(id)`
- MySQL: `SELECT GET_LOCK('corm_lock_id', timeout)` / `SELECT RELEASE_LOCK('corm_lock_id')`
- Oracle: `DBMS_LOCK.ALLOCATE_UNIQUE` + `DBMS_LOCK.REQUEST` / `DBMS_LOCK.RELEASE`
- Embedded DBs (SQLite): Can be no-ops (`return CORM_OK;`).

---

## 4. Registering a Custom Backend

Register your driver at link time or runtime via `corm_register_backend()`:

```c
corm_err_t corm_register_custom_backend(void) {
  static corm_backend_t custom_backend = {
    CORM_BACKEND_HEADER,
    .name = "custom",
    .type = CORM_BACKEND_SQLITE,
    .open = custom_open,
    .close = custom_close,
    .ping = custom_ping,
    .exec = custom_exec,
    .query = custom_query,
    .begin = custom_begin,
    .commit = custom_commit,
    .rollback = custom_rollback,
    .escape_string = custom_escape,
    .last_insert_id = custom_last_id,
    .rows_affected = custom_affected,
    .describe_table = custom_describe_table,
    .describe_indexes = custom_describe_indexes,
    .advisory_lock = custom_advisory_lock,
    .advisory_unlock = custom_advisory_unlock,
  };

  return corm_register_backend(CORM_BACKEND_SQLITE, &custom_backend);
}
```

GCC/Clang constructor attributes can be used for automatic registration on library load:

```c
__attribute__((constructor)) static void auto_register(void) {
  corm_register_custom_backend();
}
```
