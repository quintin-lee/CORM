/**
 * @file postgres_internal.h
 * @brief Internal cross-TU declarations for PostgreSQL driver (core / params / schema).
 */
#ifndef CORM_POSTGRES_INTERNAL_H
#define CORM_POSTGRES_INTERNAL_H

#include <pthread.h>

#include "corm/corm.h"

#include "internal/corm_internal.h"

#ifdef CORM_HAVE_POSTGRES

#include <libpq-fe.h>

typedef struct {
    PGconn*         conn;
    char**          pending_dealloc;
    int             pending_count;
    int             pending_cap;
    pthread_mutex_t cancel_lock;
    PGcancel*       cancel;
} pg_conn_t;

typedef struct {
    pg_conn_t* pconn;
    char*      name;
} pg_cached_stmt_t;

typedef struct {
    const char** values;
    int*         lengths;
    int*         formats;
    char**       tmp_strs;
    int          count;
} pg_prepared_params_t;

/* Core TU — shared with the params TU (prepared-stmt execution) and the
 * schema TU (advisory locks go through the core query path). */
corm_err_t corm__pg_get_or_prepare_stmt(
    corm_t* db, pg_conn_t* pconn, const char* sql, int param_count, const char** out_name);
void corm__pg_handle_exec_failure(corm_t* db, pg_conn_t* pconn, PGresult* pgres, const char* sql);
corm_err_t corm__pg_query(
    corm_t* db, const char* sql, corm_value_t* params, int param_count, corm_result_t** out);

/* Params TU — shared with the core TU (exec/query) and the schema TU (index DDL). */
corm_err_t corm__pg_exec(corm_t* db, const char* sql, corm_value_t* params, int param_count);
corm_err_t corm__pg_run_param_stmt(corm_t*       db,
                                   pg_conn_t*    pconn,
                                   const char*   sql,
                                   corm_value_t* params,
                                   int           param_count,
                                   PGresult**    out_pgres);
corm_err_t corm__pg_extract_cell(PGresult* pgres, int row, int col, corm_value_t* v);

/* Schema TU — vtable-bound, referenced by the core TU's backend vtable. */
int64_t corm__pg_last_id(corm_t* db);
int     corm__pg_affected(corm_t* db);
corm_err_t
corm__pg_describe_table(corm_t* db, const char* table_name, corm_column_info_t** out, int* count);
corm_err_t
corm__pg_describe_indexes(corm_t* db, const char* table_name, corm_index_info_t** out, int* count);
corm_err_t corm__pg_advisory_lock(corm_t* db, int64_t lock_id);
corm_err_t corm__pg_advisory_unlock(corm_t* db, int64_t lock_id);
corm_err_t corm__pg_create_index(
    corm_t* db, const char* table, const char* column, const char* name, unsigned int flags);
corm_err_t corm__pg_drop_index(corm_t* db, const char* table, const char* name);

#endif /* CORM_HAVE_POSTGRES */

#endif
