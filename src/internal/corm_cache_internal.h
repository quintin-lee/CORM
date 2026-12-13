/**
 * @file corm_cache_internal.h
 * @brief Internal read-through query cache hooks, dirty-table snapshots, and SHA-256 helpers.
 */
#ifndef CORM_CACHE_INTERNAL_H
#define CORM_CACHE_INTERNAL_H

#include "corm/corm.h"
#include <pthread.h>

/** Internal read-through & lock cache handle. */
struct corm_cache {
    const char*             name;
    const corm_cache_ops_t* ops;
    void*                   impl;
    bool                    life_init;
    bool                    closing;
    int                     inflight;
    pthread_mutex_t         life_mu;
    pthread_cond_t          life_cond;
    bool                    owns_ops;
    corm_cache_ops_t        ops_copy;
};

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
void       corm_cache_hash_table_sha256(const char* table, char out_hex[65]);
bool       corm_contains_subquery_ci(const char* s);
corm_err_t corm_cache_query_get(
    corm_t* db, const corm_query_t* q, corm_result_t** out, char* ver_snapshot, size_t ver_sz);
void       corm_cache_query_put(corm_t*              db,
                                const corm_query_t*  q,
                                const corm_result_t* res,
                                const char*          ver_snapshot);
corm_err_t corm_cache_on_table_write(corm_t* db, const char* table_name);
corm_err_t corm_cache_invalidate_all_registered(corm_t* db);
/** Detach tx dirty-table list while holding backend_lock (call flush_dirty_unlocked outside lock). */
void corm_cache_take_dirty_locked(corm_t* db, corm_cache_dirty_snap_t* out);
/** Bump table version counters for a detached dirty snapshot without holding backend_lock. */
corm_err_t corm_cache_flush_dirty_unlocked(corm_cache_dirty_snap_t* snap);
corm_err_t corm_cache_on_tx_commit(corm_t* db);
void       corm_cache_on_tx_rollback(corm_t* db);

#endif
