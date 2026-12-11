/**
 * @file mongodb_internal.h
 * @brief Internal cross-TU declarations for MongoDB driver (connection state, CRUD, admin/DDL).
 */
#ifndef CORM_MONGODB_INTERNAL_H
#define CORM_MONGODB_INTERNAL_H

#include "corm/corm_pub.h"

#include "internal/corm_internal.h"

#ifdef CORM_HAVE_MONGODB
#include <bson/bson.h>
#include <mongoc/mongoc.h>
#include <stdbool.h>
#include <stdint.h>

#define CORM_MONGO_MAX_HELD_LOCKS 16
#define CORM_MONGO_LOCK_LEASE_MS 30000LL

typedef struct {
    mongoc_client_t*         client;
    char                     db_name[128];
    mongoc_client_session_t* session;
    bool                     in_tx;
    int64_t                  last_insert_id_val;
    int                      rows_affected_val;
    char                     lock_owner[64];
    int64_t                  held_locks[CORM_MONGO_MAX_HELD_LOCKS];
    int                      held_lock_count;
} mongo_conn_t;

corm_err_t corm_mongo_append_session_opt(mongo_conn_t* mc, bson_t* opts, corm_t* db);
bool       corm_mongo_append_max_time_opt(const corm_t* db, bson_t* opts);
bool       corm_mongo_bson_append_value(bson_t* doc, const char* key, const corm_value_t* v);
corm_err_t corm_mongo_build_filter(corm_t* db, const corm_query_t* q, bson_t* filter);

corm_err_t corm_mongo_insert_record(corm_t*                  db,
                                    const struct corm_model* model,
                                    const void*              record,
                                    int64_t*                 out_insert_id);
corm_err_t corm_mongo_insert_batch(
    corm_t* db, const struct corm_model* model, const void* records, int count, int* out_inserted);
corm_err_t corm_mongo_find_query(corm_t* db, const struct corm_query* q, struct corm_result** out);
corm_err_t corm_mongo_update_query(corm_t* db, const struct corm_query* q, int* out_affected);
corm_err_t corm_mongo_delete_query(corm_t* db, const struct corm_query* q, int* out_affected);
corm_err_t corm_mongo_aggregate_query(corm_t*                  db,
                                      const struct corm_query* q,
                                      corm_agg_op_t            op,
                                      const char*              field,
                                      corm_value_t*            out_val);

corm_err_t corm_mongo_advisory_lock(corm_t* db, int64_t lock_id);
corm_err_t corm_mongo_advisory_unlock(corm_t* db, int64_t lock_id);
corm_err_t corm_mongo_create_index(
    corm_t* db, const char* table, const char* column, const char* name, unsigned int flags);
corm_err_t corm_mongo_describe_indexes(corm_t*             db,
                                       const char*         table_name,
                                       corm_index_info_t** out,
                                       int*                count);
corm_err_t corm_mongo_drop_index(corm_t* db, const char* table, const char* name);
corm_err_t corm_mongo_ensure_model(corm_t* db, const struct corm_model* model);

#endif /* CORM_HAVE_MONGODB */

#endif /* CORM_MONGODB_INTERNAL_H */
