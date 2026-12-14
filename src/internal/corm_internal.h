/**
 * @file corm_internal.h
 * @brief Umbrella internal header defining struct corm, model registry, and core/query hooks.
 */
#ifndef CORM_INTERNAL_H
#define CORM_INTERNAL_H

#include "corm/corm.h"
#include "corm_result_internal.h"
#include "corm_expr_internal.h"
#include "corm_query_internal.h"

#define CORM_EXPR_MAX_DEPTH 64

/* Per-connection (ctx) allocator routing: use the connection's hooks when
 * set, else the global atomic hooks. NULL ctx = global behavior. */
void* corm_ctx_alloc(corm_t* ctx, size_t size);
void* corm_ctx_realloc(corm_t* ctx, void* ptr, size_t size);
void  corm_ctx_free(corm_t* ctx, void* ptr);
char* corm_ctx_strdup(corm_t* ctx, const char* s);
void* corm_ctx_calloc(corm_t* ctx, size_t num, size_t size);

#include "hash.h"
#include "stmt_cache.h"
#include "pool.h"
#include <errno.h>
#include <stdatomic.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "corm_util.h"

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

/** Record (copy) the reason for a failed corm_open* on the calling thread;
 *  NULL clears it. Read back through corm_open_error(). */
void corm_error_set_open_msg(const char* msg);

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

    int64_t last_insert_id_val;
    int     rows_affected_val;
    /* Logger callback + user data. Atomic so backend interrupt paths can
     * read them without backend_lock: mysql_interrupt() must be callable
     * while the query it interrupts still holds backend_lock. */
    _Atomic(corm_logger_fn) logger;
    _Atomic(void*)          logger_user_data;
    _Atomic uint64_t        backend_conn_tid; /**< Cached backend connection/thread ID for
                                                 lock-free interrupt */
    corm_stmt_cache_t*      stmt_cache;
    int64_t                 created_at_ms;    /**< Monotonic timestamp at open, for
                             conn_max_lifetime_ms */

    /* Track which pool owns this connection (for deadlock detection) */
    corm_pool_t* owning_pool;

    /* Pointer to this connection's node in the pool's active list, for O(1)
     * untrack during release. NULL when not checked out from a pool. */
    corm_pool_node_t* pool_node;

    /* ── Nested transaction state ── */
    uint64_t tx_seq;
    int      tx_depth;              /**< Current transaction nesting depth (0 = no active tx) */
    int      sp_count;              /**< Number of auto-savepoints created for tx nesting */
    int      sp_seq;                /**< Global sequence counter for auto-savepoint names */
    int      tx_poisoned;           /**< Rollback failed; pool must discard on release */
    int      has_pending_isolation; /**< Deferred SET TRANSACTION ISOLATION LEVEL for next BEGIN */
    corm_isolation_level_t pending_isolation;

    /* ── Async future tracking & deterministic shutdown ── */
    pthread_mutex_t async_lock; /**< Non-recursive: guards async_head, async_inflight, closing */
    pthread_cond_t  async_cond; /**< Signaled when async_inflight drops to 0 */
    struct corm_future* async_head; /**< Doubly-linked list of tracked futures on this handle */
    int async_inflight; /**< Futures running on this handle; tx/async overlap is refused */
    int closing;        /**< Set by corm_close under async_lock: refuses new submits */

    /* ── Attached query cache (non-owning) ── */
    uint8_t             dsn_hash[32];
    corm_cache_t*       cache;
    corm_cache_config_t cache_cfg;
    char                cache_prefix[64];
    char**              cache_dirty_tables;
    int                 cache_dirty_count;
    int                 cache_dirty_cap;
};

#include "corm_error_internal.h"

corm_err_t corm_async_db_init(corm_t* db);
void       corm_async_db_destroy(corm_t* db);
corm_err_t corm_async_begin_close(corm_t* db);
int        corm_async_inflight_count(corm_t* db);
corm_err_t corm_async_tx_guard(corm_t* db, int* out_inflight);

/* Locked backend vtable wrappers (src/core/corm_backend_locks.c). */
void corm_init_locked_backend_ops(corm_t* db);

/* DSN scheme routing (src/core/corm_dsn.c). */
corm_err_t  corm_dsn_parse(const char* dsn, corm_backend_type_t* out_type, const char** out_body);
corm_err_t  corm_dsn_parse_ex(const char*          dsn,
                              corm_backend_type_t* out_type,
                              const char**         out_body,
                              char*                why,
                              size_t               why_sz);
const char* corm_backend_type_name(corm_backend_type_t type);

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

/* Validate a SELECT column list. Allows bare/qualified identifiers, "*",
 * commas, dots, parentheses and aggregate-style tokens (e.g. COUNT(*)).
 * Rejects semicolons, comments, quotes, and DDL/DML keywords. */
bool corm_is_valid_select_clause(const char* s);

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

corm_err_t  corm_update_internal(corm_query_t* q, int* affected, void* record);
corm_err_t  corm_delete_internal(corm_query_t* q, int* affected, void* record);
corm_err_t  corm_preload_execute_relation(corm_query_t* q, corm_result_t* result);
void        corm_query_free_structured_fields(corm_query_t* q);
const char* corm_find_next_placeholder(const char* text, corm_backend_type_t bt);

bool   corm_format_double_c(double val, char* buf, size_t buf_sz);
double corm_parse_double_c(const char* s, bool* ok);
bool   corm_datetime_to_parts(int64_t       ts,
                              unsigned int* year,
                              unsigned int* mon,
                              unsigned int* day,
                              unsigned int* hour,
                              unsigned int* min,
                              unsigned int* sec);

/** Deep-copy string/blob ownership into val, allocating through @p ctx's
 *  per-connection hooks (NULL = global). The copy must later be released
 *  through the same ctx (corm_result_release routes by the owner recorded
 *  at result creation). On OOM, clears borrowed pointers and marks
 *  val->is_null = true so cleanup never frees caller-owned memory. */
static inline bool
corm_param_deep_copy_ctx(corm_t* ctx, corm_value_t* val)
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
            char* copy = corm_ctx_strdup(ctx, val->v.s);
            if (!copy) {
                val->v.s = NULL;
                val->is_null = true;
                return false;
            }
            val->v.s = copy;
        }
    } else if (val->type == CORM_BLOB) {
        if (val->v.blob.data && val->v.blob.len > 0) {
            void* copy = corm_ctx_alloc(ctx, val->v.blob.len);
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

/** Global-allocator variant for call sites with no owning connection. */
static inline bool
corm_param_deep_copy(corm_value_t* val)
{
    return corm_param_deep_copy_ctx(NULL, val);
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

/** Drop previously bound expression-tree parameters tracked on q. */
static inline void
corm_query_drop_expr_params(corm_query_t* q)
{
    if (!q || q->expr_bound_count <= 0 || q->param_count <= 0) {
        if (q) {
            q->expr_bound_count = 0;
        }
        return;
    }
    int n = q->expr_bound_count;
    if (n > q->param_count) {
        n = q->param_count;
    }
    int tail_having = 0;
    if (q->op == CORM_OP_SELECT && q->having.len > 0 && q->having.buf) {
        corm_backend_type_t bt =
            (q->db && q->db->backend) ? q->db->backend->type : CORM_BACKEND_SQLITE;
        const char* p = q->having.buf;
        while ((p = corm_find_next_placeholder(p, bt)) != NULL) {
            tail_having++;
            p++;
        }
    }
    if (tail_having > q->param_count - n) {
        tail_having = 0;
    }
    int start = q->param_count - tail_having - n;
    for (int i = 0; i < n; i++) {
        corm_param_free(&q->params[start + i]);
    }
    if (tail_having > 0) {
        memmove(
            &q->params[start], &q->params[start + n], (size_t)tail_having * sizeof(corm_value_t));
    }
    q->param_count -= n;
    q->expr_bound_count = 0;
}

/** Return true if expr contains any CORM_EXPR_SUBQUERY or CORM_EXPR_EXISTS node. */
bool corm_expr_has_subquery(const corm_expr_t* expr);

/** Find next placeholder ('?' or dialect $N/:N) outside quotes/comments. */
const char*
corm_find_next_renum_placeholder(const char* text, corm_backend_type_t bt, size_t* out_len);

#include "corm_backend_internal.h"
#include "corm_cache_internal.h"

/** Roll back an active transaction if tx_depth > 0 (safe after failed commit). */
void corm_rollback_if_active(corm_t* db);

void corm_result_free_dt_cache(corm_result_t* r);

/** Append a column name to an index descriptor, setting leading `column` if NULL. */
corm_err_t corm_index_info_add_column(corm_index_info_t* info, const char* col);

/* expression.c internals shared with expression_subq.c */
corm_expr_t* corm__expr_alloc(void);
void         corm__expr_free_node(struct corm_expr* root);
bool         corm__expr_value_deep_copy(corm_value_t* dst, const corm_value_t* src);

#endif
