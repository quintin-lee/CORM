/**
 * @file mysql_internal.h
 * @brief Internal cross-TU declarations for MySQL driver (DSN, query execution, DDL & locking).
 */
#ifndef CORM_MYSQL_INTERNAL_H
#define CORM_MYSQL_INTERNAL_H

#include "corm/corm_pub.h"
#include "internal/corm_internal.h"

#ifdef CORM_HAVE_MYSQL

#include <mysql/mysql.h>

#if defined(MARIADB_BASE_VERSION)
typedef my_bool corm_my_bool_t;
#else
typedef bool corm_my_bool_t;
#endif

/* Persistent output bindings for cached MYSQL_STMT entries:
 * mysql_stmt_free_result() / mysql_stmt_reset() retain stmt->bind across
 * re-executions, so freeing result buffers per call left dangling pointers
 * that libmysqlclient later overwrote on the next mysql_stmt_execute(). */
#define CORM_MYSQL_STMT_BUF_CAP 4096UL

typedef struct {
    MYSQL_STMT*     stmt;
    MYSQL_BIND*     res_bind;
    corm_my_bool_t* res_is_null;
    unsigned long*  res_lengths;
    corm_my_bool_t* res_errors;
    char**          res_buffers;
    unsigned long*  res_buf_lens;
    int             res_cols;
    bool            res_bound;
} corm_mysql_stmt_entry_t;

void       corm_mysql_stmt_free_result_buffers(corm_mysql_stmt_entry_t* entry);
void       corm_mysql_stmt_entry_destroy(void* ptr);
void       corm_mysql_free_bind(MYSQL_BIND* bind, corm_value_t* params, int param_count);
corm_err_t corm_mysql_bind_params(corm_value_t* params, int param_count, MYSQL_BIND** out_bind);
corm_err_t corm_mysql_get_or_prepare_stmt(corm_t*                   db,
                                          MYSQL*                    handle,
                                          const char*               sql,
                                          corm_mysql_stmt_entry_t** out_entry,
                                          bool*                     out_owned);
void corm_mysql_evict_or_clear_stmt(corm_t* db, corm_mysql_stmt_entry_t* entry, const char* sql);
corm_err_t corm_mysql_exec(corm_t* db, const char* sql, corm_value_t* params, int param_count);
corm_err_t corm_mysql_query(
    corm_t* db, const char* sql, corm_value_t* params, int param_count, corm_result_t** out);
corm_err_t
corm_mysql_describe_table(corm_t* db, const char* table_name, corm_column_info_t** out, int* count);
corm_err_t corm_mysql_describe_indexes(corm_t*             db,
                                       const char*         table_name,
                                       corm_index_info_t** out,
                                       int*                count);
corm_err_t corm_mysql_advisory_lock(corm_t* db, int64_t lock_id);
corm_err_t corm_mysql_advisory_unlock(corm_t* db, int64_t lock_id);
corm_err_t corm_mysql_create_index(
    corm_t* db, const char* table, const char* column, const char* name, unsigned int flags);
corm_err_t corm_mysql_drop_index(corm_t* db, const char* table, const char* name);

#endif /* CORM_HAVE_MYSQL */

#endif
