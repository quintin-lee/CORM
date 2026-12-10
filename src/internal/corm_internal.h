#ifndef CORM_INTERNAL_H
#define CORM_INTERNAL_H

#include "corm/corm_pub.h"

#define CORM_EXPR_MAX_DEPTH 64

void* corm_malloc(size_t size);
void* corm_realloc(void* ptr, size_t size);
void  corm_free(void* ptr);
char* corm_strdup(const char* s);
void* corm_calloc(size_t num, size_t size);

#include "hash.h"
#include "stmt_cache.h"
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static inline uint64_t
corm_elapsed_us_monot(struct timespec start, struct timespec end)
{
    int64_t sec_diff = (int64_t)end.tv_sec - (int64_t)start.tv_sec;
    int64_t nsec_diff = (int64_t)end.tv_nsec - (int64_t)start.tv_nsec;
    if (sec_diff < 0) {
        return 0;
    }
    if (sec_diff > (INT64_MAX - 1000000) / 1000000) {
        return (uint64_t)INT64_MAX;
    }
    int64_t total_us = sec_diff * 1000000 + nsec_diff / 1000;
    return total_us > 0 ? (uint64_t)total_us : 0;
}

typedef corm_err_t (*corm_recorded_op_fn)(corm_t* db, void* ctx);

void corm_record_op_begin(corm_t* db);
void corm_record_op_begin_locked(corm_t* db);
void corm_record_op_finish_locked(
    corm_t* db, corm_err_t err, const char* sql, corm_logger_fn* out_fn, void** out_ud);
void       corm_record_op_result(corm_t* db, corm_err_t err, const char* sql, uint64_t elapsed_us);
corm_err_t corm_query_sql_recorded(
    corm_t* db, const char* sql, corm_value_t* params, int param_count, corm_result_t** out);
corm_err_t corm_exec_write_recorded(corm_t*       db,
                                    const char*   sql,
                                    corm_value_t* params,
                                    int           param_count,
                                    int64_t*      out_last_id,
                                    int*          out_affected);
corm_err_t corm_exec_op_recorded(corm_t* db, corm_recorded_op_fn fn, void* ctx);

static inline int64_t
corm_safe_double_to_i64(double f)
{
    if (!isfinite(f) || f < -0x1p63 || f >= 0x1p63) {
        return 0;
    }
    return (int64_t)f;
}

/* Bounded field copy for DSN parsing: copies exactly len bytes, always
 * NUL-terminates. Returns CORM_OK, or CORM_ERR_BOUNDS when len overflows. */
static inline corm_err_t
corm_copy_field(char* dst, size_t dstsz, const char* src, size_t len)
{
    if (len >= dstsz) {
        return CORM_ERR_BOUNDS;
    }
    memcpy(dst, src, len);
    dst[len] = '\0';
    return CORM_OK;
}

static inline corm_err_t
corm_parse_nonneg_int_strict(const char* s, size_t len, int min_val, int max_val, int* out_val)
{
    if (!s || len == 0 || !out_val || len > 10) {
        return len == 0 ? CORM_ERR_TYPE : CORM_ERR_BOUNDS;
    }
    char buf[12];
    for (size_t i = 0; i < len; i++) {
        if (s[i] < '0' || s[i] > '9') {
            return CORM_ERR_TYPE;
        }
        buf[i] = s[i];
    }
    buf[len] = '\0';
    errno = 0;
    char* endp = NULL;
    long  v = strtol(buf, &endp, 10);
    if (errno != 0 || endp != buf + len) {
        return CORM_ERR_BOUNDS;
    }
    if (v < (long)min_val || v > (long)max_val) {
        return CORM_ERR_BOUNDS;
    }
    *out_val = (int)v;
    return CORM_OK;
}

static inline corm_err_t
corm_split_host_port(const char* hp, size_t len, char* host_out, size_t host_sz, int* port_out)
{
    if (!hp || !host_out || !port_out || host_sz == 0) {
        return CORM_ERR_NULL;
    }
    if (len == 0) {
        return CORM_OK;
    }
    if (hp[0] == '[') {
        const char* close = (const char*)memchr(hp, ']', len);
        if (!close || close == hp + 1) {
            return CORM_ERR_TYPE;
        }
        size_t inner_len = (size_t)(close - (hp + 1));
        size_t tail_off = (size_t)(close - hp) + 1;
        if (tail_off < len) {
            if (hp[tail_off] != ':') {
                return CORM_ERR_TYPE;
            }
            corm_err_t perr = corm_parse_nonneg_int_strict(
                hp + tail_off + 1, len - tail_off - 1, 1, 65535, port_out);
            if (perr != CORM_OK) {
                return perr;
            }
        }
        return corm_copy_field(host_out, host_sz, hp + 1, inner_len);
    }

    const char* c1 = (const char*)memchr(hp, ':', len);
    if (c1) {
        /* Reject unbracketed IPv6 or extra colons */
        const char* rest = c1 + 1;
        size_t      rest_len = len - (size_t)(rest - hp);
        if (memchr(rest, ':', rest_len) != NULL) {
            return CORM_ERR_TYPE;
        }
        corm_err_t perr = corm_parse_nonneg_int_strict(rest, rest_len, 1, 65535, port_out);
        if (perr != CORM_OK) {
            return perr;
        }
        size_t hlen = (size_t)(c1 - hp);
        if (hlen > 0) {
            return corm_copy_field(host_out, host_sz, hp, hlen);
        }
        return CORM_OK;
    }

    return corm_copy_field(host_out, host_sz, hp, len);
}

typedef struct {
    corm_hash_t models_by_table;
} corm_registry_t;
corm_err_t corm_model_registry_init(corm_registry_t* reg);
void       corm_model_registry_free(corm_registry_t* reg);

struct corm {
    uint32_t              abi_version;  /**< CORM_ABI_VERSION — runtime ABI check */
    corm_backend_t*       backend;      /**< Per-db ops copy (exec/query lock backend_lock) */
    const corm_backend_t* backend_real; /**< Static backend ops backing the copy */
    corm_backend_t        backend_ops; /**< Per-db copy: exec/query replaced with locked wrappers */
    pthread_mutex_t       backend_lock; /**< Recursive: serializes backend traffic on this handle;
                              also guards tx bookkeeping and async_inflight below */
    void*                 conn;
    corm_config_t         config;
    corm_registry_t       registry;

    /* ── Error state ── */
    corm_err_t  last_err; /**< Current error code */
    char*       err_msg;  /**< Dynamically-allocated error message (NULL = none) */
    char*       err_sql;  /**< Dynamically-allocated SQL that caused the error (NULL = none) */
    const char* last_error_sql; /**< Snapshot pointer into err_sql (do not free) */
    int         os_errno;       /**< Underlying OS errno, 0 if N/A */

    int64_t            last_insert_id_val;
    int                rows_affected_val;
    corm_logger_fn     logger;
    void*              logger_user_data;
    corm_stmt_cache_t* stmt_cache;
    int64_t            created_at_ms; /**< Monotonic timestamp at open, for
                             conn_max_lifetime_ms */

    /* Custom memory allocator per connection (NULL = use global default) */
    corm_malloc_fn  malloc_fn;
    corm_realloc_fn realloc_fn;
    corm_free_fn    free_fn;
    corm_strdup_fn  strdup_fn;

    /* Track which pool owns this connection (for deadlock detection) */
    corm_pool_t* owning_pool;

    /* ── Nested transaction state ── */
    uint64_t tx_seq;
    int      tx_depth;              /**< Current transaction nesting depth (0 = no active tx) */
    int      sp_count;              /**< Number of auto-savepoints created for tx nesting */
    int      sp_seq;                /**< Global sequence counter for auto-savepoint names */
    int      tx_poisoned;           /**< Rollback failed; pool must discard on release */
    int      has_pending_isolation; /**< Deferred SET TRANSACTION ISOLATION LEVEL for next BEGIN */
    corm_isolation_level_t pending_isolation;
    int async_inflight; /**< Futures running on this handle; tx/async overlap is refused */
    int closing;        /**< Set by corm_close under backend_lock: refuses new submits so
                      check-then-teardown cannot race a concurrent submit */

    /* ── Attached query cache (non-owning) ── */
    uint8_t             dsn_hash[32];
    corm_cache_t*       cache;
    corm_cache_config_t cache_cfg;
    char                cache_prefix[64];
    char**              cache_dirty_tables;
    int                 cache_dirty_count;
    int                 cache_dirty_cap;
};

/** Set db->last_err with a formatted message and optional SQL.
 *  Stores the SQL pointer directly (caller must keep it valid).
 *  Also sets os_errno if err_code > 0. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 3, 4)))
#endif
static inline void
corm_set_error(corm_t* db, corm_err_t err_code, const char* fmt, ...)
{
    if (!db) {
        return;
    }
    db->last_err = err_code;
    db->os_errno = 0;
    db->last_error_sql = NULL;
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(NULL, 0, fmt, args);
    va_end(args);
    if (n < 0) {
        return;
    }
    size_t needed = (size_t)n + 1;
    char*  nb = (char*)corm_realloc(db->err_msg, needed);
    if (!nb) {
        return;
    }
    db->err_msg = nb;
    va_start(args, fmt);
    vsnprintf(db->err_msg, needed, fmt, args);
    va_end(args);
}

/** Same as corm_set_error but stores a SQL string pointer. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 4, 5)))
#endif
static inline void
corm_set_error_sql(corm_t* db, corm_err_t err_code, const char* sql, const char* fmt, ...)
{
    if (!db) {
        return;
    }
    db->last_err = err_code;
    db->os_errno = 0;
    if (sql) {
        size_t len = strlen(sql) + 1;
        char*  ns = (char*)corm_realloc(db->err_sql, len);
        if (ns) {
            db->err_sql = ns;
            memcpy(db->err_sql, sql, len);
            db->last_error_sql = db->err_sql;
        } else {
            db->last_error_sql = NULL;
        }
    } else {
        db->last_error_sql = NULL;
    }
    va_list args;
    va_start(args, fmt);
    int m = vsnprintf(NULL, 0, fmt, args);
    va_end(args);
    if (m < 0) {
        return;
    }
    size_t needed = (size_t)m + 1;
    char*  nm = (char*)corm_realloc(db->err_msg, needed);
    if (!nm) {
        return;
    }
    db->err_msg = nm;
    va_start(args, fmt);
    vsnprintf(db->err_msg, needed, fmt, args);
    va_end(args);
}

/** Set the OS errno on the last error. Call after corm_set_error_sql(). */
static inline void
corm_set_errno(corm_t* db, int err)
{
    if (!db) {
        return;
    }
    db->os_errno = err;
}

/** Set db->err_msg with truncation marker ("...") if the formatted message
 * overflows the buffer. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 2, 3)))
#endif
static inline void
corm_set_err_msg(corm_t* db, const char* fmt, ...)
{
    if (!db) {
        return;
    }
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(NULL, 0, fmt, args);
    va_end(args);
    if (n < 0) {
        return;
    }
    size_t needed = (size_t)n + 1;
    char*  nb = (char*)corm_realloc(db->err_msg, needed);
    if (!nb) {
        return;
    }
    db->err_msg = nb;
    va_start(args, fmt);
    vsnprintf(db->err_msg, needed, fmt, args);
    va_end(args);
}

/** Copy a SQL string into db->err_sql with truncation marker if it overflows.
 */
static inline void
corm_set_err_sql(corm_t* db, const char* sql)
{
    if (!db || !sql) {
        return;
    }
    size_t len = strlen(sql) + 1;
    char*  ns = (char*)corm_realloc(db->err_sql, len);
    if (!ns) {
        return;
    }
    db->err_sql = ns;
    memcpy(db->err_sql, sql, len);
    db->last_error_sql = db->err_sql;
}

/** Check if an identifier is a simple un-qualified name ([A-Za-z_][A-Za-z0-9_]*).
 *  Rejects '*', '.', '$', leading digits, and whitespace. */
static inline bool
corm_is_simple_identifier(const char* name)
{
    if (!name || !*name) {
        return false;
    }
    unsigned char first = (unsigned char)name[0];
    if (!((first >= 'a' && first <= 'z') || (first >= 'A' && first <= 'Z') || first == '_')) {
        return false;
    }
    for (const char* p = name + 1; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '_')) {
            return false;
        }
    }
    return true;
}

/** Check if a field or table identifier is a simple identifier or a single
 *  table.column qualified identifier. Forbids '*' and multi-dot paths. */
static inline bool
corm_is_valid_identifier(const char* name)
{
    if (!name || !*name) {
        return false;
    }
    const char* dot = strchr(name, '.');
    if (!dot) {
        return corm_is_simple_identifier(name);
    }
    /* Qualified: exactly one dot, non-empty simple ident on both sides */
    if (dot == name || !dot[1] || strchr(dot + 1, '.') != NULL) {
        return false;
    }
    size_t left_len = (size_t)(dot - name);
    if (left_len >= 128) {
        return false;
    }
    char left[128];
    memcpy(left, name, left_len);
    left[left_len] = '\0';
    return corm_is_simple_identifier(left) && corm_is_simple_identifier(dot + 1);
}

/** Append an identifier wrapped in dialect quotes, doubling any embedded quote
 *  characters so identifier names cannot break out of quoting. */
static inline corm_err_t
corm_append_quoted_ident(corm_strbuf_t* sql, corm_backend_type_t bt, const char* name)
{
    if (!sql || !name) {
        return CORM_ERR_NULL;
    }
    const char* q = corm_dialect_quote(bt, name);
    if (!q || !q[0]) {
        return corm_strbuf_append(sql, name);
    }
    char       qch = q[0];
    corm_err_t err = corm_strbuf_appendn(sql, &qch, 1);
    if (err != CORM_OK) {
        return err;
    }
    for (const char* p = name; *p; p++) {
        if (*p == qch) {
            err = corm_strbuf_appendn(sql, &qch, 1);
            if (err != CORM_OK) {
                return err;
            }
        }
        err = corm_strbuf_appendn(sql, p, 1);
        if (err != CORM_OK) {
            return err;
        }
    }
    return corm_strbuf_appendn(sql, &qch, 1);
}

bool corm_is_valid_order_clause(const char* s);
bool corm_is_valid_returning_clause(const char* s);
bool corm_is_valid_conflict_cols(const char* s);
bool corm_is_valid_conflict_action(const char* s);
bool corm_is_valid_fk_ref(const char* ref);
bool corm_is_valid_default_value(const char* val);

/* ── SQL fragment validation for raw-clause APIs ── */

/* Validate a raw JOIN clause. Allows JOIN keywords, identifiers, ON/USING/AS,
 * parentheses, comparison operators, commas, dots. Rejects semicolons,
 * comments, and DDL/DML keywords (SELECT/INSERT/UPDATE/DELETE/DROP/etc.). */
bool corm_is_valid_join_clause(const char* s);

/* Validate a raw GROUP BY clause. Allows identifiers, commas, ASC/DESC,
 * NULLS FIRST/LAST. Rejects dangerous characters and keywords. */
bool corm_is_valid_group_clause(const char* s);

/* Validate a raw HAVING clause. Allows identifiers, aggregate functions,
 * comparison/logical operators, placeholders (?). Rejects dangerous
 * characters and keywords. */
bool corm_is_valid_having_clause(const char* s);

/* Validate a raw SET expression (right-hand side of field = expr).
 * Allows identifiers, numeric/string literals, arithmetic operators,
 * placeholders (?). Rejects dangerous characters and keywords. */
bool corm_is_valid_set_expr(const char* s);

/* ── SQL fragment validation for raw-clause APIs ── */

/* Validate a raw JOIN clause. Allows JOIN keywords, identifiers, comments,
 * string literals, operators. Rejects semicolons and DDL/DML keywords. */
bool corm_is_valid_join_clause(const char* s);

/* Validate a raw GROUP BY clause. */
bool corm_is_valid_group_clause(const char* s);

/* Validate a raw HAVING clause. */
bool corm_is_valid_having_clause(const char* s);

/* Validate a raw SET expression (right-hand side of field = expr). */
bool corm_is_valid_set_expr(const char* s);

/* ── SQL fragment validation for raw-clause APIs ── */

/* Validate a raw JOIN clause. Allows JOIN keywords, identifiers, comments,
 * string literals, operators. Rejects semicolons and DDL/DML keywords. */
bool corm_is_valid_join_clause(const char* s);

/* Validate a raw GROUP BY clause. */
bool corm_is_valid_group_clause(const char* s);

/* Validate a raw HAVING clause. */
bool corm_is_valid_having_clause(const char* s);

/* Validate a raw SET expression (right-hand side of field = expr). */
bool corm_is_valid_set_expr(const char* s);

/* ── SQL fragment validation for raw-clause APIs ── */

/* Validate a raw JOIN clause. Allows JOIN keywords, identifiers, comments,
 * string literals, operators. Rejects semicolons and DDL/DML keywords. */
bool corm_is_valid_join_clause(const char* s);

/* Validate a raw GROUP BY clause. */
bool corm_is_valid_group_clause(const char* s);

/* Validate a raw HAVING clause. */
bool corm_is_valid_having_clause(const char* s);

/* Validate a raw SET expression (right-hand side of field = expr). */
bool corm_is_valid_set_expr(const char* s);

corm_err_t  corm_update_internal(corm_query_t* q, int* affected, void* record);
corm_err_t  corm_delete_internal(corm_query_t* q, int* affected, void* record);
void        corm_query_free_structured_fields(corm_query_t* q);
const char* corm_find_next_placeholder(const char* text, corm_backend_type_t bt);

corm_err_t        corm_mysql_escape_ident(const char* name, char* out, size_t out_sz);
corm_err_t        corm_mysql_check_param_count(unsigned long expected, int param_count);
unsigned int      corm_mysql_timeout_sec(int timeout_ms);
corm_field_type_t corm_mysql_wire_type_to_corm(int field_type, unsigned int charsetnr);
corm_field_type_t corm_pg_oid_to_corm_type(unsigned int oid);
corm_err_t        corm_pg_build_conninfo_ex(const char* dsn,
                                            int         timeout_ms,
                                            char*       conninfo,
                                            size_t      conninfo_sz,
                                            char*       err_buf,
                                            size_t      err_buf_sz);
bool              corm_format_double_c(double val, char* buf, size_t buf_sz);
double            corm_parse_double_c(const char* s, bool* ok);
bool              corm_datetime_to_parts(int64_t       ts,
                                         unsigned int* year,
                                         unsigned int* mon,
                                         unsigned int* day,
                                         unsigned int* hour,
                                         unsigned int* min,
                                         unsigned int* sec);

typedef enum corm_mysql_ssl_mode {
    CORM_MYSQL_SSL_UNSET = 0,
    CORM_MYSQL_SSL_DISABLED,
    CORM_MYSQL_SSL_PREFERRED,
    CORM_MYSQL_SSL_REQUIRED,
    CORM_MYSQL_SSL_VERIFY_CA,
    CORM_MYSQL_SSL_VERIFY_IDENTITY
} corm_mysql_ssl_mode_t;

typedef struct corm_mysql_dsn {
    char                  user[256];
    char                  pass[256];
    char                  host[256];
    int                   port;
    char                  dbname[256];
    corm_mysql_ssl_mode_t ssl_mode;
    char                  ssl_ca[512];
    char                  ssl_cert[512];
    char                  ssl_key[512];
} corm_mysql_dsn_t;

corm_err_t
corm_mysql_parse_dsn(const char* dsn, corm_mysql_dsn_t* out, char* err_buf, size_t err_buf_sz);

typedef struct corm_redis_dsn {
    char host[256];
    int  port;
    char user[128];
    char pass[128];
    int  db_index;
    bool use_tls;
    int  connect_timeout_ms;
    int  io_timeout_ms;
    char key_prefix[64];
    char tls_ca_cert[256];
    char tls_cert[256];
    char tls_key[256];
    char tls_sni[256];
} corm_redis_dsn_t;

corm_err_t corm_redis_parse_dsn(const char* dsn, corm_redis_dsn_t* out);
corm_err_t corm_redis_format_key(const char* kind, const char* key, char* out, size_t out_sz);
corm_err_t corm_redis_format_ns_key(
    const char* prefix, const char* kind, const char* key, char* out, size_t out_sz);

typedef struct corm_redis_cb {
    int     consecutive_failures;
    int64_t open_until_ms;
    int64_t current_backoff_ms;
    int     failure_threshold;
    int64_t min_backoff_ms;
    int64_t max_backoff_ms;
} corm_redis_cb_t;

void corm_redis_cb_init(corm_redis_cb_t* cb);
bool corm_redis_cb_allow(const corm_redis_cb_t* cb, int64_t now_ms);
void corm_redis_cb_on_success(corm_redis_cb_t* cb);
void corm_redis_cb_on_failure(corm_redis_cb_t* cb, int64_t now_ms);

corm_err_t corm_pg_build_conninfo(
    const char* dsn, char* conninfo, size_t conninfo_sz, char* err_buf, size_t err_buf_sz);

corm_err_t corm_mongo_like_to_regex(const char* pattern, corm_strbuf_t* out);
corm_err_t corm_mongo_validate_model(const corm_model_t* model);
corm_err_t corm_mongo_validate_filter_query(corm_t* db, const corm_query_t* q);
corm_err_t corm_mongo_validate_update_query(corm_t* db, const corm_query_t* q);

/** Deep-copy string/blob ownership into val. On OOM, clears borrowed pointers
 *  and marks val->is_null = true so cleanup never frees caller-owned memory. */
static inline bool
corm_param_deep_copy(corm_value_t* val)
{
    if (!val) {
        return true;
    }
    if (val->is_null) {
        memset(&val->v, 0, sizeof(val->v));
        return true;
    }
    if (val->type == CORM_TEXT || val->type == CORM_STRING || val->type == CORM_JSON ||
        val->type == CORM_JSONB) {
        if (val->v.s) {
            char* copy = corm_strdup(val->v.s);
            if (!copy) {
                val->v.s = NULL;
                val->is_null = true;
                return false;
            }
            val->v.s = copy;
        }
    } else if (val->type == CORM_BLOB) {
        if (val->v.blob.data && val->v.blob.len > 0) {
            void* copy = corm_malloc(val->v.blob.len);
            if (!copy) {
                val->v.blob.data = NULL;
                val->v.blob.len = 0;
                val->is_null = true;
                return false;
            }
            memcpy(copy, val->v.blob.data, val->v.blob.len);
            val->v.blob.data = (uint8_t*)copy;
        } else {
            val->v.blob.data = NULL;
            val->v.blob.len = 0;
        }
    }
    return true;
}

static inline void
corm_param_free(corm_value_t* val)
{
    if (!val || val->is_null) {
        return;
    }
    if ((val->type == CORM_TEXT || val->type == CORM_STRING || val->type == CORM_JSON ||
         val->type == CORM_JSONB) &&
        val->v.s) {
        corm_free(val->v.s);
        val->v.s = NULL;
    }
    if (val->type == CORM_BLOB && val->v.blob.data) {
        corm_free(val->v.blob.data);
        val->v.blob.data = NULL;
        val->v.blob.len = 0;
    }
}

/** Drop previously bound expression-tree tail parameters tracked on q. */
static inline void
corm_query_drop_expr_params(corm_query_t* q)
{
    if (!q) {
        return;
    }
    while (q->expr_bound_count > 0 && q->param_count > 0) {
        corm_value_t* v = &q->params[--q->param_count];
        corm_param_free(v);
        q->expr_bound_count--;
    }
    q->expr_bound_count = 0;
}

/** Validate string/blob parameter lengths and NULL data pointers against
 *  backend-specific integer narrowing bounds before driver binding. */
static inline corm_err_t
corm_validate_param_bounds(corm_backend_type_t bt, const corm_value_t* v)
{
    if (!v || v->is_null) {
        return CORM_OK;
    }
    if (v->type == CORM_BLOB) {
        if (!v->v.blob.data && v->v.blob.len > 0) {
            return CORM_ERR_NULL;
        }
        if ((bt == CORM_BACKEND_SQLITE || bt == CORM_BACKEND_POSTGRES) &&
            v->v.blob.len > (size_t)INT_MAX) {
            return CORM_ERR_BOUNDS;
        }
        if (bt == CORM_BACKEND_MONGODB && v->v.blob.len > (size_t)UINT32_MAX) {
            return CORM_ERR_BOUNDS;
        }
        if (bt == CORM_BACKEND_MYSQL && v->v.blob.len > (size_t)ULONG_MAX) {
            return CORM_ERR_BOUNDS;
        }
    } else if (bt == CORM_BACKEND_POSTGRES && (v->type == CORM_STRING || v->type == CORM_TEXT ||
                                               v->type == CORM_JSON || v->type == CORM_JSONB)) {
        if (v->v.s && strlen(v->v.s) > (size_t)INT_MAX) {
            return CORM_ERR_BOUNDS;
        }
    }
    return CORM_OK;
}

/** Bind parameter values from an expression tree into query params.
 *  Returns number of params bound, or -1 on OOM. */
int corm_expr_bind_params(corm_expr_t* expr, corm_query_t* q);

/* ── Internal query cache hooks ── */
void corm_cache_lifecycle_init(corm_cache_t* cache);
typedef struct {
    corm_cache_t* cache;
    bool          fail_open;
    char          prefix[64];
    char**        tables;
    int           count;
} corm_cache_dirty_snap_t;

void       corm_sha256_bytes(const void* data, size_t len, uint8_t out[32]);
bool       corm_contains_subquery_ci(const char* s);
corm_err_t corm_cache_query_get(
    corm_t* db, const corm_query_t* q, corm_result_t** out, char* ver_snapshot, size_t ver_sz);
void       corm_cache_query_put(corm_t*              db,
                                const corm_query_t*  q,
                                const corm_result_t* res,
                                const char*          ver_snapshot);
corm_err_t corm_cache_on_table_write(corm_t* db, const char* table_name);
corm_err_t corm_cache_invalidate_all_registered(corm_t* db);
void       corm_cache_take_dirty_locked(corm_t* db, corm_cache_dirty_snap_t* out);
corm_err_t corm_cache_flush_dirty_unlocked(corm_cache_dirty_snap_t* snap);
corm_err_t corm_cache_on_tx_commit(corm_t* db);
void       corm_cache_on_tx_rollback(corm_t* db);

corm_err_t corm_map_sqlite_err(int extended_rc);
corm_err_t corm_map_mysql_err(unsigned int myerr);
corm_err_t corm_map_pg_sqlstate(const char* sqlstate);

/** Roll back an active transaction if tx_depth > 0 (safe after failed commit). */
void corm_rollback_if_active(corm_t* db);

/** Scrub sensitive memory (e.g. DSNs/passwords) using volatile writes so the
 *  compiler cannot optimize away the zeroing before stack/heap release. */
static inline void
corm_secure_zero(void* ptr, size_t len)
{
    if (!ptr || len == 0) {
        return;
    }
    volatile unsigned char* p = (volatile unsigned char*)ptr;
    while (len--) {
        *p++ = 0;
    }
}

/** Decode URI %XX escapes into dst (NUL-terminated). Rejects malformed '%',
 *  %00 NUL-byte smuggling (CORM_ERR_TYPE), and buffer overflow (CORM_ERR_BOUNDS). */
static inline int
corm_hex_digit_val(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return 10 + (c - 'a');
    }
    if (c >= 'A' && c <= 'F') {
        return 10 + (c - 'A');
    }
    return -1;
}

static inline corm_err_t
corm_uri_percent_decode(const char* src, size_t len, char* dst, size_t dstsz)
{
    if (!dst || dstsz == 0) {
        return CORM_ERR_BOUNDS;
    }
    if (!src && len > 0) {
        return CORM_ERR_NULL;
    }
    size_t j = 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char ch = (unsigned char)src[i];
        if (ch == '%') {
            if (i + 2 >= len) {
                dst[0] = '\0';
                return CORM_ERR_TYPE;
            }
            int hi = corm_hex_digit_val(src[i + 1]);
            int lo = corm_hex_digit_val(src[i + 2]);
            if (hi < 0 || lo < 0) {
                dst[0] = '\0';
                return CORM_ERR_TYPE;
            }
            unsigned char decoded = (unsigned char)((hi << 4) | lo);
            if (decoded == '\0') {
                dst[0] = '\0';
                return CORM_ERR_TYPE;
            }
            ch = decoded;
            i += 2;
        }
        if (j + 1 >= dstsz) {
            dst[0] = '\0';
            return CORM_ERR_BOUNDS;
        }
        dst[j++] = (char)ch;
    }
    dst[j] = '\0';
    return CORM_OK;
}

/** Return the earliest '/' or '?' delimiter (or NULL if neither exists), so
 *  authority '@' scanning stops before both path and query components. */
static inline char*
corm_find_authority_end(char* s)
{
    if (!s) {
        return NULL;
    }
    char* slash = strchr(s, '/');
    char* qmark = strchr(s, '?');
    if (slash && qmark) {
        return slash < qmark ? slash : qmark;
    }
    return slash ? slash : qmark;
}

/** Find the last '@' strictly before limit (or end of string if limit is NULL). */
static inline char*
corm_find_last_at_before(char* start, const char* limit)
{
    if (!start) {
        return NULL;
    }
    const char* end = limit ? limit : start + strlen(start);
    for (char* p = (char*)end; p > start;) {
        p--;
        if (*p == '@') {
            return p;
        }
    }
    return NULL;
}

/** ASCII-only tolower helper (C11, locale-independent). */
static inline unsigned char
corm_ascii_tolower(unsigned char c)
{
    return (c >= 'A' && c <= 'Z') ? (unsigned char)(c + ('a' - 'A')) : c;
}

/** Locale-independent case-insensitive string equality (C11, replaces strcasecmp). */
static inline int
corm_ascii_strcasecmp(const char* a, const char* b)
{
    if (!a || !b) {
        return (a == b) ? 0 : (a ? 1 : -1);
    }
    while (*a && *b) {
        unsigned char ca = corm_ascii_tolower((unsigned char)*a);
        unsigned char cb = corm_ascii_tolower((unsigned char)*b);
        if (ca != cb) {
            return (int)ca - (int)cb;
        }
        a++;
        b++;
    }
    return (int)corm_ascii_tolower((unsigned char)*a) - (int)corm_ascii_tolower((unsigned char)*b);
}

/** Locale-independent case-insensitive prefix comparison (C11, replaces strncasecmp). */
static inline int
corm_ascii_strncasecmp(const char* a, const char* b, size_t n)
{
    if (n == 0) {
        return 0;
    }
    if (!a || !b) {
        return (a == b) ? 0 : (a ? 1 : -1);
    }
    for (size_t i = 0; i < n; i++) {
        unsigned char ca = corm_ascii_tolower((unsigned char)a[i]);
        unsigned char cb = corm_ascii_tolower((unsigned char)b[i]);
        if (ca != cb || ca == '\0') {
            return (int)ca - (int)cb;
        }
    }
    return 0;
}

void corm_result_free_dt_cache(corm_result_t* r);

#endif
