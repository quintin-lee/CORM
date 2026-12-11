/**
 * @file oracle_internal.h
 * @brief Internal cross-TU declarations for Oracle driver (ODPI-C connection, query & metadata).
 */
#ifndef CORM_ORACLE_INTERNAL_H
#define CORM_ORACLE_INTERNAL_H

#include "corm/corm_pub.h"
#include "internal/corm_internal.h"

/* Stable ODPI-C / Oracle type numbers mirrored for header-independent mapping tests. */
#define CORM_ORA_TYPE_VARCHAR 2001U
#define CORM_ORA_TYPE_NVARCHAR 2002U
#define CORM_ORA_TYPE_CHAR 2003U
#define CORM_ORA_TYPE_NCHAR 2004U
#define CORM_ORA_TYPE_RAW 2006U
#define CORM_ORA_TYPE_NATIVE_FLOAT 2007U
#define CORM_ORA_TYPE_NATIVE_DOUBLE 2008U
#define CORM_ORA_TYPE_NATIVE_INT 2009U
#define CORM_ORA_TYPE_NUMBER 2010U
#define CORM_ORA_TYPE_DATE 2011U
#define CORM_ORA_TYPE_TIMESTAMP 2012U
#define CORM_ORA_TYPE_TIMESTAMP_TZ 2013U
#define CORM_ORA_TYPE_TIMESTAMP_LTZ 2014U
#define CORM_ORA_TYPE_CLOB 2017U
#define CORM_ORA_TYPE_NCLOB 2018U
#define CORM_ORA_TYPE_BLOB 2019U
#define CORM_ORA_TYPE_BOOLEAN 2022U
#define CORM_ORA_TYPE_NATIVE_UINT 2023U
#define CORM_ORA_TYPE_JSON 2027U

#ifdef CORM_HAVE_ORACLE

#include <dpi.h>

typedef struct {
    dpiContext* ctx;
    dpiConn*    conn;
    bool        in_tx;
} corm_oracle_conn_t;

corm_err_t corm_oracle_set_dpi_error(corm_t* db, dpiContext* ctx, const char* fallback_msg);
corm_err_t corm_oracle_exec(corm_t* db, const char* sql, corm_value_t* params, int param_count);
corm_err_t corm_oracle_query(
    corm_t* db, const char* sql, corm_value_t* params, int param_count, corm_result_t** out);

#endif /* CORM_HAVE_ORACLE */

#endif /* CORM_ORACLE_INTERNAL_H */
