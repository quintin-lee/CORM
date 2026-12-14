/**
 * @file corm_backend_locks.c
 * @brief Serialized backend vtable wrappers — every backend call on one
 *        handle runs under db->backend_lock.
 */
#include <string.h>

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

void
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
