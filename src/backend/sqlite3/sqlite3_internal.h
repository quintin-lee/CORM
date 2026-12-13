/**
 * @file sqlite3_internal.h
 * @brief Internal cross-TU declarations for SQLite3 driver (core / rows / schema).
 */
#ifndef CORM_SQLITE3_INTERNAL_H
#define CORM_SQLITE3_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>

#include "corm/corm.h"

#include "internal/corm_internal.h"

#ifdef CORM_HAVE_SQLITE3

#include <sqlite3.h>

/* Core TU — shared with the schema TU (index DDL executes SQL via the core
 * executor). */
corm_err_t corm__sqlite_exec(corm_t* db, const char* sql, corm_value_t* params, int param_count);

/* Rows TU — shared with the core TU (query fetch) and schema TU (DDL arrays). */
void              corm__sqlite_free_rows(corm_value_t** rows, int row_count, int col_count);
corm_err_t        corm__sqlite_grow_array(void** buf, int* cap, size_t elem_sz);
corm_field_type_t corm__sqlite_resolve_decl_type(const char* decl);
corm_err_t        corm__sqlite_step_query_rows(corm_t*            db,
                                               sqlite3*           handle,
                                               sqlite3_stmt*      stmt,
                                               const char*        sql,
                                               int                col_count,
                                               corm_field_type_t* col_types,
                                               bool*              col_resolved,
                                               corm_value_t***    out_rows,
                                               int*               out_row_count,
                                               int*               out_rows_to_free);

/* Schema TU — vtable-bound, referenced by the core TU's backend vtable. */
size_t     corm__sqlite_escape(corm_t* db, char* dst, const char* src, size_t len);
corm_err_t corm__sqlite_describe_table(corm_t*              db,
                                       const char*          table_name,
                                       corm_column_info_t** out,
                                       int*                 count);
corm_err_t corm__sqlite_describe_indexes(corm_t*             db,
                                         const char*         table_name,
                                         corm_index_info_t** out,
                                         int*                count);
corm_err_t corm__sqlite_create_index(
    corm_t* db, const char* table, const char* column, const char* name, unsigned int flags);
corm_err_t corm__sqlite_drop_index(corm_t* db, const char* table, const char* name);

#endif /* CORM_HAVE_SQLITE3 */

#endif
