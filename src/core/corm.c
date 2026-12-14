/**
 * @file corm.c
 * @brief Core handle lifecycle (open/close/ping), DSN routing, allocators, and raw SQL execution.
 */
#include "corm/corm.h"
#include <ctype.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "internal/corm_internal.h"

/*
 * Macro to generate a locked wrapper for a corm_err_t-returning backend
 * hook that takes only (corm_t* db). Acquires db->backend_lock around the
 * call so concurrent exec/query and attribution getters cannot interleave.
 */
#define CORM_LOCKED_ERR_FUNC1(name, fn)                                                            \
    static corm_err_t name(corm_t* db)                                                             \
    {                                                                                              \
        if (!db || !db->backend_real || !db->backend_real->fn)                                     \
            return CORM_ERR_NULL;                                                                  \
        pthread_mutex_lock(&db->backend_lock);                                                     \
        corm_err_t err = db->backend_real->fn(db);                                                 \
        pthread_mutex_unlock(&db->backend_lock);                                                   \
        return err;                                                                                \
    }

/*
 * Macro to generate a locked wrapper for a value-returning backend hook
 * that takes only (corm_t* db). Returns null_val when db or fn is NULL.
 */
#define CORM_LOCKED_VAL_FUNC1(name, ret_type, fn, null_val)                                        \
    static ret_type name(corm_t* db)                                                               \
    {                                                                                              \
        if (!db || !db->backend_real || !db->backend_real->fn)                                     \
            return (null_val);                                                                     \
        pthread_mutex_lock(&db->backend_lock);                                                     \
        ret_type v = db->backend_real->fn(db);                                                     \
        pthread_mutex_unlock(&db->backend_lock);                                                   \
        return v;                                                                                  \
    }

/* Build a DSN scheme table entry; the length is derived from the literal so
 * the prefix and the number of bytes stripped can never drift apart. */
#define CORM_DSN_SCHEME(prefix, type, keep) {(prefix), sizeof(prefix) - 1, (type), (keep)}

/* One recognised DSN scheme. keep_scheme: hand the whole URI to the driver
 * (libmongoc parses it itself) instead of stripping the prefix. */
typedef struct {
    const char*         prefix; /* lowercase, including "://" */
    size_t              len;
    corm_backend_type_t type;
    bool                keep_scheme;
} corm_dsn_scheme_t;

static const corm_dsn_scheme_t k_dsn_schemes[] = {
    CORM_DSN_SCHEME("sqlite3://", CORM_BACKEND_SQLITE, false),
    CORM_DSN_SCHEME("sqlite://", CORM_BACKEND_SQLITE, false),
    CORM_DSN_SCHEME("mysql://", CORM_BACKEND_MYSQL, false),
    CORM_DSN_SCHEME("postgres://", CORM_BACKEND_POSTGRES, false),
    CORM_DSN_SCHEME("postgresql://", CORM_BACKEND_POSTGRES, false),
    CORM_DSN_SCHEME("mongodb://", CORM_BACKEND_MONGODB, true),
    CORM_DSN_SCHEME("mongodb+srv://", CORM_BACKEND_MONGODB, true),
    CORM_DSN_SCHEME("oracle://", CORM_BACKEND_ORACLE, false),
    CORM_DSN_SCHEME("oci://", CORM_BACKEND_ORACLE, false),
};

/* ASCII case-insensitive prefix test (RFC 3986: schemes are case-insensitive).
 * @p prefix must be lowercase. Stops safely at the end of @p s. */
static bool
corm_dsn_prefix_ieq(const char* s, const char* prefix, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        if (s[i] == '\0' || tolower((unsigned char)s[i]) != (unsigned char)prefix[i]) {
            return false;
        }
    }
    return true;
}

/* Find the table entry whose scheme prefixes @p dsn, or NULL. Entries that
 * keep the scheme for the driver must match exactly, because libmongoc only
 * accepts the lowercase spelling. */
static const corm_dsn_scheme_t*
corm_dsn_lookup_scheme(const char* dsn)
{
    for (size_t i = 0; i < sizeof(k_dsn_schemes) / sizeof(k_dsn_schemes[0]); i++) {
        const corm_dsn_scheme_t* e = &k_dsn_schemes[i];
        if (!corm_dsn_prefix_ieq(dsn, e->prefix, e->len)) {
            continue;
        }
        if (e->keep_scheme && strncmp(dsn, e->prefix, e->len) != 0) {
            continue;
        }
        return e;
    }
    return NULL;
}

/* Human-readable backend name used in open-time diagnostics. */
static const char*
corm_backend_type_name(corm_backend_type_t type)
{
    switch (type) {
    case CORM_BACKEND_SQLITE:
        return "sqlite3";
    case CORM_BACKEND_MYSQL:
        return "mysql";
    case CORM_BACKEND_POSTGRES:
        return "postgres";
    case CORM_BACKEND_MONGODB:
        return "mongodb";
    case CORM_BACKEND_ORACLE:
        return "oracle";
    }
    return "unknown";
}

/* Length of a leading RFC 3986 scheme (ALPHA *(ALPHA / DIGIT / "+" / "-" /
 * ".")) that is immediately followed by "://"; 0 when @p s is not URI-like. */
static size_t
corm_dsn_scheme_span(const char* s)
{
    if (!isalpha((unsigned char)s[0])) {
        return 0;
    }
    size_t n = 1;
    while (isalnum((unsigned char)s[n]) || s[n] == '+' || s[n] == '-' || s[n] == '.') {
        n++;
    }
    return strncmp(s + n, "://", 3) == 0 ? n : 0;
}

/* Resolve a DSN that matched no table entry. Plain paths, ":memory:" and
 * SQLite "file:" URIs go to SQLite; any other "scheme://" is rejected rather
 * than silently opened as a local file. */
static corm_err_t
corm_dsn_parse_fallback(const char* dsn, corm_backend_type_t* out_type, char* why, size_t why_sz)
{
    const char* p = dsn;
    while (isspace((unsigned char)*p)) {
        p++;
    }
    size_t span = corm_dsn_scheme_span(p);
    if (span > 0 && p != dsn) {
        snprintf(why, why_sz, "leading whitespace before the scheme");
        return CORM_ERR_DSN;
    }
    if (span > 0 && !(span == 4 && corm_dsn_prefix_ieq(p, "file", 4))) {
        int shown = span > 32 ? 32 : (int)span; /* scheme chars only: no credentials */
        for (size_t i = 0; i < sizeof(k_dsn_schemes) / sizeof(k_dsn_schemes[0]); i++) {
            if (corm_dsn_prefix_ieq(p, k_dsn_schemes[i].prefix, k_dsn_schemes[i].len)) {
                snprintf(why, why_sz, "scheme '%.*s' must be lowercase", shown, p);
                return CORM_ERR_DSN;
            }
        }
        snprintf(why, why_sz, "unsupported scheme '%.*s'", shown, p);
        return CORM_ERR_DSN;
    }
    *out_type = CORM_BACKEND_SQLITE;
    return CORM_OK;
}

/* Full DSN parser; on CORM_ERR_DSN writes a credential-free reason to @p why. */
static corm_err_t
corm_dsn_parse_ex(
    const char* dsn, corm_backend_type_t* out_type, const char** out_body, char* why, size_t why_sz)
{
    if (dsn[0] == '\0') {
        snprintf(why, why_sz, "empty DSN");
        return CORM_ERR_DSN;
    }
    const corm_dsn_scheme_t* e = corm_dsn_lookup_scheme(dsn);
    if (!e) {
        corm_err_t err = corm_dsn_parse_fallback(dsn, out_type, why, why_sz);
        if (err == CORM_OK) {
            *out_body = dsn;
        }
        return err;
    }
    if (dsn[e->len] == '\0') {
        snprintf(why, why_sz, "nothing after '%s'", e->prefix);
        return CORM_ERR_DSN;
    }
    if (isspace((unsigned char)dsn[strlen(dsn) - 1])) {
        snprintf(why, why_sz, "trailing whitespace");
        return CORM_ERR_DSN;
    }
    *out_type = e->type;
    *out_body = e->keep_scheme ? dsn : dsn + e->len;
    return CORM_OK;
}

corm_err_t
corm_dsn_parse(const char* dsn, corm_backend_type_t* out_type, const char** out_body)
{
    if (!dsn || !out_type || !out_body) {
        return CORM_ERR_NULL;
    }
    char why[96];
    return corm_dsn_parse_ex(dsn, out_type, out_body, why, sizeof(why));
}

/* ── Core API ── */

void
corm_config_init(corm_config_t* cfg)
{
    if (!cfg) {
        return;
    }
    corm_config_t def = CORM_DEFAULT_CONFIG;
    *cfg = def;
}

corm_err_t
corm_open(const char* dsn, corm_t** out)
{
    corm_config_t config = CORM_DEFAULT_CONFIG;
    return corm_open_with_config(dsn, &config, out);
}

/* Serialize backend traffic on one handle: async workers and sync callers
 * share db->conn, db->stmt_cache and db error state. Recursive: backend
 * begin/commit call back into exec. */

static corm_err_t
corm_locked_exec(corm_t* db, const char* sql, corm_value_t* params, int param_count)
{
    if (!db || !db->backend_real || !db->backend_real->exec) {
        return CORM_ERR_NULL;
    }
    pthread_mutex_lock(&db->backend_lock);
    corm_err_t err = db->backend_real->exec(db, sql, params, param_count);
    pthread_mutex_unlock(&db->backend_lock);
    return err;
}

static corm_err_t
corm_locked_exec2(corm_t*       db,
                  const char*   sql,
                  corm_value_t* params,
                  int           param_count,
                  int64_t*      out_last_id,
                  int*          out_affected)
{
    if (!db || !db->backend_real || !db->backend_real->exec2) {
        return CORM_ERR_NULL;
    }
    pthread_mutex_lock(&db->backend_lock);
    corm_err_t err =
        db->backend_real->exec2(db, sql, params, param_count, out_last_id, out_affected);
    pthread_mutex_unlock(&db->backend_lock);
    return err;
}

static corm_err_t
corm_locked_query(
    corm_t* db, const char* sql, corm_value_t* params, int param_count, struct corm_result** out)
{
    if (!db || !db->backend_real || !db->backend_real->query) {
        return CORM_ERR_NULL;
    }
    pthread_mutex_lock(&db->backend_lock);
    corm_err_t err = db->backend_real->query(db, sql, params, param_count, out);
    pthread_mutex_unlock(&db->backend_lock);
    return err;
}

CORM_LOCKED_ERR_FUNC1(corm_locked_ping, ping);

/* Attribution getters run under the same lock so a value can never be read
 * while another thread's exec is in flight (see exec->getter pairing at the
 * call sites, which extends this critical section across both calls). */
CORM_LOCKED_VAL_FUNC1(corm_locked_last_id, int64_t, last_insert_id, 0);
CORM_LOCKED_VAL_FUNC1(corm_locked_affected, int, rows_affected, 0);

static corm_err_t
corm_locked_find_query(corm_t* db, const struct corm_query* q, struct corm_result** out)
{
    if (!db || !db->backend_real || !db->backend_real->find_query) {
        return CORM_ERR_NULL;
    }
    pthread_mutex_lock(&db->backend_lock);
    corm_err_t err = db->backend_real->find_query(db, q, out);
    pthread_mutex_unlock(&db->backend_lock);
    return err;
}

static corm_err_t
corm_locked_insert_record(corm_t*                  db,
                          const struct corm_model* model,
                          const void*              record,
                          int64_t*                 out_insert_id)
{
    if (!db || !db->backend_real || !db->backend_real->insert_record) {
        return CORM_ERR_NULL;
    }
    pthread_mutex_lock(&db->backend_lock);
    corm_err_t err = db->backend_real->insert_record(db, model, record, out_insert_id);
    pthread_mutex_unlock(&db->backend_lock);
    return err;
}

static corm_err_t
corm_locked_insert_batch(
    corm_t* db, const struct corm_model* model, const void* records, int count, int* out_inserted)
{
    if (!db || !db->backend_real || !db->backend_real->insert_batch) {
        return CORM_ERR_NULL;
    }
    pthread_mutex_lock(&db->backend_lock);
    corm_err_t err = db->backend_real->insert_batch(db, model, records, count, out_inserted);
    pthread_mutex_unlock(&db->backend_lock);
    return err;
}

static corm_err_t
corm_locked_update_query(corm_t* db, const struct corm_query* q, int* out_affected)
{
    if (!db || !db->backend_real || !db->backend_real->update_query) {
        return CORM_ERR_NULL;
    }
    pthread_mutex_lock(&db->backend_lock);
    corm_err_t err = db->backend_real->update_query(db, q, out_affected);
    pthread_mutex_unlock(&db->backend_lock);
    return err;
}

static corm_err_t
corm_locked_delete_query(corm_t* db, const struct corm_query* q, int* out_affected)
{
    if (!db || !db->backend_real || !db->backend_real->delete_query) {
        return CORM_ERR_NULL;
    }
    pthread_mutex_lock(&db->backend_lock);
    corm_err_t err = db->backend_real->delete_query(db, q, out_affected);
    pthread_mutex_unlock(&db->backend_lock);
    return err;
}

static corm_err_t
corm_locked_aggregate_query(corm_t*                  db,
                            const struct corm_query* q,
                            corm_agg_op_t            op,
                            const char*              field,
                            corm_value_t*            out_val)
{
    if (!db || !db->backend_real || !db->backend_real->aggregate_query) {
        return CORM_ERR_NULL;
    }
    pthread_mutex_lock(&db->backend_lock);
    corm_err_t err = db->backend_real->aggregate_query(db, q, op, field, out_val);
    pthread_mutex_unlock(&db->backend_lock);
    return err;
}

static corm_err_t
corm_locked_ensure_model(corm_t* db, const struct corm_model* model)
{
    if (!db || !db->backend_real || !db->backend_real->ensure_model) {
        return CORM_ERR_NULL;
    }
    pthread_mutex_lock(&db->backend_lock);
    corm_err_t err = db->backend_real->ensure_model(db, model);
    pthread_mutex_unlock(&db->backend_lock);
    return err;
}

CORM_LOCKED_ERR_FUNC1(corm_locked_begin, begin);
CORM_LOCKED_ERR_FUNC1(corm_locked_commit, commit);
CORM_LOCKED_ERR_FUNC1(corm_locked_rollback, rollback);

static size_t
corm_locked_escape_string(corm_t* db, char* dst, const char* src, size_t len)
{
    if (!db || !db->backend_real || !db->backend_real->escape_string) {
        return 0;
    }
    pthread_mutex_lock(&db->backend_lock);
    size_t n = db->backend_real->escape_string(db, dst, src, len);
    pthread_mutex_unlock(&db->backend_lock);
    return n;
}

static corm_err_t
corm_locked_describe_table(corm_t* db, const char* table_name, corm_column_info_t** out, int* count)
{
    if (!db || !db->backend_real || !db->backend_real->describe_table) {
        return CORM_ERR_NULL;
    }
    pthread_mutex_lock(&db->backend_lock);
    corm_err_t err = db->backend_real->describe_table(db, table_name, out, count);
    pthread_mutex_unlock(&db->backend_lock);
    return err;
}

static corm_err_t
corm_locked_describe_indexes(corm_t*             db,
                             const char*         table_name,
                             corm_index_info_t** out,
                             int*                count)
{
    if (!db || !db->backend_real || !db->backend_real->describe_indexes) {
        return CORM_ERR_NULL;
    }
    pthread_mutex_lock(&db->backend_lock);
    corm_err_t err = db->backend_real->describe_indexes(db, table_name, out, count);
    pthread_mutex_unlock(&db->backend_lock);
    return err;
}

static corm_err_t
corm_locked_advisory_lock(corm_t* db, int64_t lock_id)
{
    if (!db || !db->backend_real || !db->backend_real->advisory_lock) {
        return CORM_ERR_NULL;
    }
    pthread_mutex_lock(&db->backend_lock);
    corm_err_t err = db->backend_real->advisory_lock(db, lock_id);
    pthread_mutex_unlock(&db->backend_lock);
    return err;
}

static corm_err_t
corm_locked_advisory_unlock(corm_t* db, int64_t lock_id)
{
    if (!db || !db->backend_real || !db->backend_real->advisory_unlock) {
        return CORM_ERR_NULL;
    }
    pthread_mutex_lock(&db->backend_lock);
    corm_err_t err = db->backend_real->advisory_unlock(db, lock_id);
    pthread_mutex_unlock(&db->backend_lock);
    return err;
}

static corm_err_t
corm_locked_create_index(
    corm_t* db, const char* table, const char* column, const char* name, unsigned int flags)
{
    if (!db || !db->backend_real || !db->backend_real->create_index) {
        return CORM_ERR_NULL;
    }
    pthread_mutex_lock(&db->backend_lock);
    corm_err_t err = db->backend_real->create_index(db, table, column, name, flags);
    pthread_mutex_unlock(&db->backend_lock);
    return err;
}

static corm_err_t
corm_locked_drop_index(corm_t* db, const char* table, const char* name)
{
    if (!db || !db->backend_real || !db->backend_real->drop_index) {
        return CORM_ERR_NULL;
    }
    pthread_mutex_lock(&db->backend_lock);
    corm_err_t err = db->backend_real->drop_index(db, table, name);
    pthread_mutex_unlock(&db->backend_lock);
    return err;
}

static corm_err_t
corm_locked_backup(corm_t* db, const char* dst_path)
{
    if (!db || !db->backend_real || !db->backend_real->backup) {
        return CORM_ERR_NULL;
    }
    pthread_mutex_lock(&db->backend_lock);
    corm_err_t err = db->backend_real->backup(db, dst_path);
    pthread_mutex_unlock(&db->backend_lock);
    return err;
}

static void
corm_init_locked_backend_ops(corm_t* db)
{
    db->backend_real = db->backend;
    memset(&db->backend_ops, 0, sizeof(db->backend_ops));
    size_t copy_sz = db->backend->struct_size;
    if (copy_sz == 0 || copy_sz > sizeof(db->backend_ops)) {
        copy_sz = sizeof(db->backend_ops);
    }
    memcpy(&db->backend_ops, db->backend, copy_sz);
    db->backend_ops.struct_size = sizeof(db->backend_ops);
    db->backend_ops.abi_version = CORM_ABI_VERSION;
    db->backend_ops.exec = db->backend_real->exec ? corm_locked_exec : NULL;
    db->backend_ops.exec2 = db->backend_real->exec2 ? corm_locked_exec2 : NULL;
    db->backend_ops.query = db->backend_real->query ? corm_locked_query : NULL;
    db->backend_ops.last_insert_id = db->backend_real->last_insert_id ? corm_locked_last_id : NULL;
    db->backend_ops.rows_affected = db->backend_real->rows_affected ? corm_locked_affected : NULL;
    db->backend_ops.find_query = db->backend_real->find_query ? corm_locked_find_query : NULL;
    db->backend_ops.insert_record =
        db->backend_real->insert_record ? corm_locked_insert_record : NULL;
    db->backend_ops.insert_batch = db->backend_real->insert_batch ? corm_locked_insert_batch : NULL;
    db->backend_ops.update_query = db->backend_real->update_query ? corm_locked_update_query : NULL;
    db->backend_ops.delete_query = db->backend_real->delete_query ? corm_locked_delete_query : NULL;
    db->backend_ops.aggregate_query =
        db->backend_real->aggregate_query ? corm_locked_aggregate_query : NULL;
    db->backend_ops.ensure_model = db->backend_real->ensure_model ? corm_locked_ensure_model : NULL;
    db->backend_ops.ping = db->backend_real->ping ? corm_locked_ping : NULL;
    db->backend_ops.begin = db->backend_real->begin ? corm_locked_begin : NULL;
    db->backend_ops.commit = db->backend_real->commit ? corm_locked_commit : NULL;
    db->backend_ops.rollback = db->backend_real->rollback ? corm_locked_rollback : NULL;
    db->backend_ops.escape_string =
        db->backend_real->escape_string ? corm_locked_escape_string : NULL;
    db->backend_ops.describe_table =
        db->backend_real->describe_table ? corm_locked_describe_table : NULL;
    db->backend_ops.describe_indexes =
        db->backend_real->describe_indexes ? corm_locked_describe_indexes : NULL;
    db->backend_ops.advisory_lock =
        db->backend_real->advisory_lock ? corm_locked_advisory_lock : NULL;
    db->backend_ops.advisory_unlock =
        db->backend_real->advisory_unlock ? corm_locked_advisory_unlock : NULL;
    db->backend_ops.create_index = db->backend_real->create_index ? corm_locked_create_index : NULL;
    db->backend_ops.drop_index = db->backend_real->drop_index ? corm_locked_drop_index : NULL;
    if (db->backend_ops.backup) {
        db->backend_ops.backup = corm_locked_backup;
    }
    db->backend = &db->backend_ops;
}

/* Validate and bounded-copy caller config into dst (defaulting on NULL). */
static corm_err_t
corm_copy_config(const corm_config_t* src, corm_config_t* dst)
{
    corm_config_t def = CORM_DEFAULT_CONFIG;
    *dst = def;
    if (!src) {
        return CORM_OK;
    }
    if (src->struct_size < sizeof(size_t)) {
        return CORM_ERR_MISMATCH;
    }
    size_t copy_sz = src->struct_size < sizeof(*dst) ? src->struct_size : sizeof(*dst);
    memcpy(dst, src, copy_sz);
    dst->struct_size = sizeof(*dst);
    return CORM_OK;
}

/* Populate a freshly calloc'd handle with its config, ABI tag and DSN
 * fingerprint. Cannot fail. */
static void
corm_open_init_fields(corm_t* db, const char* dsn, const corm_config_t* config)
{
    db->config = *config;
    db->abi_version = CORM_ABI_VERSION;
    db->last_err = CORM_OK;
    corm_sha256_bytes(dsn, strlen(dsn), db->dsn_hash);
}

corm_err_t
corm_open_with_config(const char* dsn, const corm_config_t* config, corm_t** out)
{
    if (!dsn || !out) {
        corm_error_set_open_msg("NULL dsn or output pointer");
        return CORM_ERR_NULL;
    }

    corm_config_t local_cfg;
    if (corm_copy_config(config, &local_cfg) != CORM_OK) {
        corm_error_set_open_msg("Invalid config->struct_size (call corm_config_init)");
        return CORM_ERR_MISMATCH;
    }

    corm_t*    db = NULL;
    corm_err_t err = CORM_OK;
    bool       lock_init = false;
    bool       reg_init = false;
    bool       cache_created = false;

    db = (corm_t*)corm_calloc(1, sizeof(corm_t));
    if (!db) {
        corm_error_set_open_msg("Out of memory allocating connection");
        return CORM_ERR_NOMEM;
    }

    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    if (pthread_mutex_init(&db->backend_lock, &attr) != 0) {
        pthread_mutexattr_destroy(&attr);
        corm_free(db);
        corm_error_set_open_msg("Failed to initialise connection mutex");
        return CORM_ERR_NOMEM;
    }
    pthread_mutexattr_destroy(&attr);
    lock_init = true;

    corm_open_init_fields(db, dsn, &local_cfg);

    err = corm_model_registry_init(&db->registry);
    if (err != CORM_OK) {
        goto cleanup;
    }
    reg_init = true;

    db->stmt_cache = NULL;
    if (db->config.stmt_cache_size >= 0) {
        size_t cache_size =
            (size_t)(db->config.stmt_cache_size > 0 ? db->config.stmt_cache_size : 64);
        err = corm_stmt_cache_create(cache_size, &db->stmt_cache);
        if (err != CORM_OK || !db->stmt_cache) {
            err = (err != CORM_OK) ? err : CORM_ERR_NOMEM;
            goto cleanup;
        }
        cache_created = true;
    }

    const char*         dsn_body;
    corm_backend_type_t backend_type;
    char                dsn_why[96];
    err = corm_dsn_parse_ex(dsn, &backend_type, &dsn_body, dsn_why, sizeof(dsn_why));
    if (err != CORM_OK) {
        corm_set_err_msg(db, "Invalid DSN: %s", dsn_why);
        goto cleanup;
    }

    db->backend = corm_get_backend(backend_type);
    if (!db->backend) {
        corm_set_err_msg(
            db, "Backend '%s' is not registered", corm_backend_type_name(backend_type));
        err = CORM_ERR_NOBACKEND;
        goto cleanup;
    }

    corm_init_locked_backend_ops(db);

    if (!db->backend->open) {
        corm_set_err_msg(
            db, "Backend '%s' was not compiled in", corm_backend_type_name(backend_type));
        err = CORM_ERR_NOBACKEND;
        goto cleanup;
    }

    /* Open connection */
    err = db->backend->open(db, dsn_body);
    if (err != CORM_OK) {
        goto cleanup;
    }

    /* Record creation time for conn_max_lifetime_ms enforcement */
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    db->created_at_ms = (int64_t)ts.tv_sec * 1000 + (int64_t)ts.tv_nsec / 1000000;

    corm_error_set_open_msg(NULL);
    *out = db;
    return CORM_OK;

cleanup:
    /* No handle survives a failed open: hand the reason to thread-local
     * storage, then release every buffer the error helpers allocated. */
    corm_error_set_open_msg(db->err_msg ? db->err_msg : corm_err_string(err));
    corm_ctx_free(db, db->err_msg);
    corm_ctx_free(db, db->err_sql);
    if (cache_created && db->stmt_cache) {
        corm_stmt_cache_destroy(db->stmt_cache);
    }
    if (reg_init) {
        corm_model_registry_free(&db->registry);
    }
    if (lock_init) {
        pthread_mutex_destroy(&db->backend_lock);
    }
    corm_free(db);
    return err;
}

corm_err_t
corm_close(corm_t* db)
{
    if (!db) {
        return CORM_ERR_NULL;
    }
    /* Fail closed while futures are in flight: the workers still touch
   * db (backend ops, backend_lock, conn). Free all futures first.
   * closing is set under the same lock so a concurrent submit cannot
   * slip in between this check and teardown. */
    pthread_mutex_lock(&db->backend_lock);
    if (db->closing) {
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_ERR_CLOSED;
    }
    if (db->async_inflight > 0) {
        corm_set_error(
            db, CORM_ERR_BUSY, "Cannot close: %d async operation(s) in flight", db->async_inflight);
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_ERR_BUSY;
    }
    if (db->tx_depth > 0) {
        corm_set_error(
            db, CORM_ERR_BUSY, "Cannot close: transaction still open, commit or roll back first");
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_ERR_BUSY;
    }
    db->closing = 1;
    pthread_mutex_unlock(&db->backend_lock);
    corm_stmt_cache_destroy(db->stmt_cache);
    if (db->backend && db->backend->close && db->conn) {
        db->backend->close(db);
    }
    db->stmt_cache = NULL;
    corm_cache_on_tx_rollback(db);
    corm_free(db->cache_dirty_tables);
    db->cache_dirty_tables = NULL;
    corm_model_registry_free(&db->registry);
    corm_ctx_free(db, db->err_msg);
    corm_ctx_free(db, db->err_sql);
    /* Scrub config (may contain sensitive data in future extensions) */
    corm_secure_zero(&db->config, sizeof(db->config));
    pthread_mutex_destroy(&db->backend_lock);
    corm_free(db);
    return CORM_OK;
}

corm_err_t
corm_close_ptr(corm_t** dbp)
{
    if (!dbp || !*dbp) {
        return CORM_OK;
    }
    corm_err_t err = corm_close(*dbp);
    if (err == CORM_OK) {
        *dbp = NULL;
    }
    return err;
}

corm_err_t
corm_ping(corm_t* db)
{
    if (!db || !db->backend) {
        return CORM_ERR_NULL;
    }
    if (!db->backend->ping) {
        pthread_mutex_lock(&db->backend_lock);
        corm_set_error(db, CORM_ERR_UNSUPPORTED, "Backend does not support ping");
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_ERR_UNSUPPORTED;
    }
    pthread_mutex_lock(&db->backend_lock);
    corm_record_op_begin_locked(db);
    corm_err_t rc = db->backend->ping(db);
    corm_record_op_finish_locked(db, rc, NULL, NULL, NULL);
    pthread_mutex_unlock(&db->backend_lock);
    return rc;
}

corm_err_t
corm_backup(corm_t* db, const char* dst_path)
{
    if (!db || !db->backend || !dst_path) {
        return CORM_ERR_NULL;
    }
    if (dst_path[0] == '\0') {
        pthread_mutex_lock(&db->backend_lock);
        corm_set_error(db, CORM_ERR_TYPE, "Backup destination path cannot be empty");
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_ERR_TYPE;
    }
    pthread_mutex_lock(&db->backend_lock);
    if (!db->backend->backup) {
        corm_set_error(db, CORM_ERR_UNSUPPORTED, "Backend does not support online backup");
        pthread_mutex_unlock(&db->backend_lock);
        return CORM_ERR_UNSUPPORTED;
    }
    corm_record_op_begin_locked(db);
    corm_err_t rc = db->backend->backup(db, dst_path);
    corm_record_op_finish_locked(db, rc, NULL, NULL, NULL);
    pthread_mutex_unlock(&db->backend_lock);
    return rc;
}

bool
corm_backend_supports_interrupt(const corm_t* db)
{
    return db != NULL && db->backend != NULL && db->backend->interrupt != NULL;
}

/* ── Raw SQL ── */

void
corm_set_logger(corm_t* db, corm_logger_fn logger, void* user_data)
{
    if (!db) {
        return;
    }
    pthread_mutex_lock(&db->backend_lock);
    atomic_store_explicit(&db->logger, logger, memory_order_release);
    atomic_store_explicit(&db->logger_user_data, user_data, memory_order_release);
    pthread_mutex_unlock(&db->backend_lock);
}

typedef corm_err_t (*corm_backend_op_fn)(
    corm_t* db, const char* sql, corm_value_t* params, int param_count, void* out_arg);

void
corm_record_op_begin_locked(corm_t* db)
{
    if (!db) {
        return;
    }
    db->last_err = CORM_OK;
    corm_ctx_free(db, db->err_msg);
    db->err_msg = NULL;
    db->last_error_sql = NULL;
    db->os_errno = 0;
}

void
corm_record_op_finish_locked(
    corm_t* db, corm_err_t err, const char* sql, corm_logger_fn* out_fn, void** out_ud)
{
    if (!db) {
        if (out_fn) {
            *out_fn = NULL;
        }
        if (out_ud) {
            *out_ud = NULL;
        }
        return;
    }
    if (err != CORM_OK) {
        db->last_err = err;
        if (sql) {
            corm_set_err_sql(db, sql);
        }
        if (db->err_msg == NULL || db->err_msg[0] == '\0') {
            corm_set_err_msg(db, "%s", corm_err_string(err));
        }
    } else {
        db->last_err = CORM_OK;
        corm_ctx_free(db, db->err_msg);
        db->err_msg = NULL;
        db->last_error_sql = NULL;
        db->os_errno = 0;
    }
    if (out_fn) {
        *out_fn = atomic_load_explicit(&db->logger, memory_order_acquire);
    }
    if (out_ud) {
        *out_ud = atomic_load_explicit(&db->logger_user_data, memory_order_acquire);
    }
}

void
corm_record_op_begin(corm_t* db)
{
    if (!db) {
        return;
    }
    pthread_mutex_lock(&db->backend_lock);
    corm_record_op_begin_locked(db);
    pthread_mutex_unlock(&db->backend_lock);
}

void
corm_record_op_result(corm_t* db, corm_err_t err, const char* sql, uint64_t elapsed_us)
{
    if (!db) {
        return;
    }
    corm_logger_fn log_fn = NULL;
    void*          log_ud = NULL;
    pthread_mutex_lock(&db->backend_lock);
    corm_record_op_finish_locked(db, err, sql, &log_fn, &log_ud);
    pthread_mutex_unlock(&db->backend_lock);

    if (log_fn) {
        corm_log_level_t lvl = err ? CORM_LOG_ERROR : CORM_LOG_INFO;
        log_fn(lvl, sql, elapsed_us, log_ud);
    }
}

static corm_err_t
corm_exec_scaffold(corm_t*            db,
                   const char*        sql,
                   corm_value_t*      params,
                   int                param_count,
                   corm_backend_op_fn op,
                   void*              out_arg)
{
    if (!db || !db->backend) {
        return CORM_ERR_NULL;
    }

    struct timespec start, end;
    clock_gettime(CLOCK_MONOTONIC, &start);

    pthread_mutex_lock(&db->backend_lock);
    corm_record_op_begin_locked(db);
    corm_err_t err = op(db, sql, params, param_count, out_arg);
    clock_gettime(CLOCK_MONOTONIC, &end);
    uint64_t       elapsed_us = corm_elapsed_us_monot(start, end);
    corm_logger_fn log_fn = NULL;
    void*          log_ud = NULL;
    corm_record_op_finish_locked(db, err, sql, &log_fn, &log_ud);
    pthread_mutex_unlock(&db->backend_lock);

    if (log_fn) {
        corm_log_level_t lvl = err ? CORM_LOG_ERROR : CORM_LOG_INFO;
        log_fn(lvl, sql, elapsed_us, log_ud);
    }

    return err;
}

corm_err_t
corm_exec_write_recorded(corm_t*       db,
                         const char*   sql,
                         corm_value_t* params,
                         int           param_count,
                         int64_t*      out_last_id,
                         int*          out_affected)
{
    if (!db || !db->backend) {
        return CORM_ERR_NULL;
    }

    struct timespec start, end;
    clock_gettime(CLOCK_MONOTONIC, &start);

    pthread_mutex_lock(&db->backend_lock);
    corm_record_op_begin_locked(db);
    corm_err_t err;
    if (db->backend->exec2 != NULL) {
        err = db->backend->exec2(db, sql, params, param_count, out_last_id, out_affected);
    } else if (db->backend->exec != NULL) {
        err = db->backend->exec(db, sql, params, param_count);
        if (err == CORM_OK) {
            if (out_last_id && db->backend->last_insert_id) {
                *out_last_id = db->backend->last_insert_id(db);
            }
            if (out_affected && db->backend->rows_affected) {
                *out_affected = db->backend->rows_affected(db);
            }
        }
    } else {
        corm_set_err_msg(db, "Backend does not support SQL execution");
        err = CORM_ERR_UNSUPPORTED;
    }
    clock_gettime(CLOCK_MONOTONIC, &end);
    uint64_t       elapsed_us = corm_elapsed_us_monot(start, end);
    corm_logger_fn log_fn = NULL;
    void*          log_ud = NULL;
    corm_record_op_finish_locked(db, err, sql, &log_fn, &log_ud);
    pthread_mutex_unlock(&db->backend_lock);

    if (log_fn) {
        corm_log_level_t lvl = err ? CORM_LOG_ERROR : CORM_LOG_INFO;
        log_fn(lvl, sql, elapsed_us, log_ud);
    }

    return err;
}

corm_err_t
corm_exec_op_recorded(corm_t* db, corm_recorded_op_fn fn, void* ctx)
{
    if (!db || !db->backend || !fn) {
        return CORM_ERR_NULL;
    }

    struct timespec start, end;
    clock_gettime(CLOCK_MONOTONIC, &start);

    pthread_mutex_lock(&db->backend_lock);
    corm_record_op_begin_locked(db);
    corm_err_t err = fn(db, ctx);
    clock_gettime(CLOCK_MONOTONIC, &end);
    uint64_t       elapsed_us = corm_elapsed_us_monot(start, end);
    corm_logger_fn log_fn = NULL;
    void*          log_ud = NULL;
    corm_record_op_finish_locked(db, err, NULL, &log_fn, &log_ud);
    pthread_mutex_unlock(&db->backend_lock);

    if (log_fn) {
        corm_log_level_t lvl = err ? CORM_LOG_ERROR : CORM_LOG_INFO;
        log_fn(lvl, NULL, elapsed_us, log_ud);
    }

    return err;
}

static corm_err_t
op_exec_adaptor(corm_t* db, const char* sql, corm_value_t* params, int param_count, void* unused)
{
    (void)unused;
    if (!db->backend->exec) {
        corm_set_err_msg(db, "Backend does not support raw SQL execution");
        return CORM_ERR_UNSUPPORTED;
    }
    return db->backend->exec(db, sql, params, param_count);
}

static corm_err_t
op_query_adaptor(corm_t* db, const char* sql, corm_value_t* params, int param_count, void* out)
{
    if (!db->backend->query) {
        corm_set_err_msg(db, "Backend does not support raw SQL queries");
        return CORM_ERR_UNSUPPORTED;
    }
    if (out == NULL) {
        /* Result not wanted (e.g. corm_raw DDL): run and drop it so backends
     * can keep writing *out unconditionally. */
        corm_result_t* dropped = NULL;
        corm_err_t     err = db->backend->query(db, sql, params, param_count, &dropped);
        corm_result_release(dropped);
        return err;
    }
    return db->backend->query(db, sql, params, param_count, (corm_result_t**)out);
}

corm_err_t
corm_query_sql_recorded(
    corm_t* db, const char* sql, corm_value_t* params, int param_count, corm_result_t** out)
{
    return corm_exec_scaffold(db, sql, params, param_count, op_query_adaptor, out);
}

static corm_err_t
rewrite_raw_placeholders(
    corm_t* db, const char* sql, int param_count, corm_strbuf_t* out, bool* out_rewritten)
{
    *out_rewritten = false;
    if (!db || !db->backend || !sql || param_count <= 0 || !db->config.rewrite_placeholders) {
        return CORM_OK;
    }
    corm_backend_type_t bt = db->backend->type;
    if (bt != CORM_BACKEND_POSTGRES && bt != CORM_BACKEND_ORACLE) {
        return CORM_OK;
    }
    const char* first = corm_find_next_placeholder(sql, bt);
    if (!first) {
        return CORM_OK;
    }
    corm_strbuf_init(out);
    int         pi = 0;
    char        ph_buf[16];
    const char* cur = sql;
    const char* qm = first;
    while (qm) {
        corm_err_t err = corm_strbuf_appendn(out, cur, (size_t)(qm - cur));
        if (err != CORM_OK) {
            corm_strbuf_free(out);
            return err;
        }
        corm_dialect_placeholder_str(bt, pi++, ph_buf, sizeof(ph_buf));
        err = corm_strbuf_append(out, ph_buf);
        if (err != CORM_OK) {
            corm_strbuf_free(out);
            return err;
        }
        cur = qm + 1;
        qm = corm_find_next_placeholder(cur, bt);
    }
    corm_err_t err = corm_strbuf_append(out, cur);
    if (err != CORM_OK) {
        corm_strbuf_free(out);
        return err;
    }
    *out_rewritten = true;
    return CORM_OK;
}

corm_err_t
corm_exec(corm_t* db, const char* sql)
{
    return corm_exec_scaffold(db, sql, NULL, 0, op_exec_adaptor, NULL);
}

corm_err_t
corm_exec_params(corm_t* db, const char* sql, corm_value_t* params, int param_count)
{
    corm_strbuf_t rewritten;
    bool          did_rewrite = false;
    corm_err_t    rerr = rewrite_raw_placeholders(db, sql, param_count, &rewritten, &did_rewrite);
    if (rerr != CORM_OK) {
        corm_record_op_result(db, rerr, sql, 0);
        return rerr;
    }
    const char* exec_sql = did_rewrite ? corm_strbuf_cstr(&rewritten) : sql;
    corm_err_t  err = corm_exec_scaffold(db, exec_sql, params, param_count, op_exec_adaptor, NULL);
    if (did_rewrite) {
        corm_strbuf_free(&rewritten);
    }
    return err;
}

corm_err_t
corm_raw(corm_t* db, const char* sql, corm_result_t** out)
{
    return corm_exec_scaffold(db, sql, NULL, 0, op_query_adaptor, out);
}

corm_err_t
corm_raw_params(
    corm_t* db, const char* sql, corm_value_t* params, int param_count, corm_result_t** out)
{
    corm_strbuf_t rewritten;
    bool          did_rewrite = false;
    corm_err_t    rerr = rewrite_raw_placeholders(db, sql, param_count, &rewritten, &did_rewrite);
    if (rerr != CORM_OK) {
        corm_record_op_result(db, rerr, sql, 0);
        return rerr;
    }
    const char* exec_sql = did_rewrite ? corm_strbuf_cstr(&rewritten) : sql;
    corm_err_t  err = corm_exec_scaffold(db, exec_sql, params, param_count, op_query_adaptor, out);
    if (did_rewrite) {
        corm_strbuf_free(&rewritten);
    }
    return err;
}

/* ── Utility ── */

const char*
corm_version(void)
{
    return CORM_VERSION_STRING;
}

uint32_t
corm_library_abi_version(void)
{
    return CORM_ABI_VERSION;
}

uint32_t
corm_abi_version(const corm_t* db)
{
    return db ? db->abi_version : 0;
}

corm_err_t
corm_check_abi_version(const corm_t* db, uint32_t expected_abi)
{
    if (!db) {
        return CORM_ERR_NULL;
    }
    if (expected_abi != CORM_ABI_VERSION || db->abi_version != CORM_ABI_VERSION) {
        return CORM_ERR_MISMATCH;
    }
    return CORM_OK;
}

/* ── Backend initialization ── */

extern corm_err_t corm_register_sqlite3_backend(void);
extern corm_err_t corm_register_mysql_backend(void);
extern corm_err_t corm_register_postgres_backend(void);
extern corm_err_t corm_register_mongodb_backend(void);
extern corm_err_t corm_register_oracle_backend(void);

corm_err_t
corm_init(void)
{
    corm_err_t err;
    err = corm_register_sqlite3_backend();
    if (err) {
        return err;
    }
    err = corm_register_mysql_backend();
    if (err) {
        return err;
    }
    err = corm_register_postgres_backend();
    if (err) {
        return err;
    }
    err = corm_register_mongodb_backend();
    if (err) {
        return err;
    }
    err = corm_register_oracle_backend();
    if (err) {
        return err;
    }
    return CORM_OK;
}
