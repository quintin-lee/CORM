/**
 * @file corm_backend_internal.h
 * @brief Internal driver helpers (DSN parsers, OID/wire mappers, circuit breaker, locked vtable
 * wrappers).
 */
#ifndef CORM_BACKEND_INTERNAL_H
#define CORM_BACKEND_INTERNAL_H

#include "corm/corm.h"

#include <limits.h>
#include <stdint.h>
#include <string.h>

/* ── MySQL DSN, parameter & wire-type helpers (always compiled for unit tests) ── */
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

corm_err_t        corm_mysql_escape_ident(const char* name, char* out, size_t out_sz);
corm_err_t        corm_mysql_check_param_count(unsigned long expected, int param_count);
unsigned int      corm_mysql_timeout_sec(int timeout_ms);
corm_field_type_t corm_mysql_wire_type_to_corm(int field_type, unsigned int charsetnr);
corm_err_t
corm_mysql_parse_dsn(const char* dsn, corm_mysql_dsn_t* out, char* err_buf, size_t err_buf_sz);

/* ── PostgreSQL OID & conninfo builder helpers (always compiled for unit tests) ── */
corm_field_type_t corm_pg_oid_to_corm_type(unsigned int oid);
corm_err_t        corm_pg_build_conninfo_ex(const char* dsn,
                                            int         timeout_ms,
                                            char*       conninfo,
                                            size_t      conninfo_sz,
                                            char*       err_buf,
                                            size_t      err_buf_sz);
corm_err_t        corm_pg_build_conninfo(
           const char* dsn, char* conninfo, size_t conninfo_sz, char* err_buf, size_t err_buf_sz);

/* ── Oracle DSN, connect-string & type helpers (always compiled for unit tests) ── */
typedef struct corm_oracle_dsn {
    char     user[256];
    char     pass[256];
    char     host[256];
    int      port;
    char     service_name[256];
    char     sid[128];
    char     protocol[16]; /**< "tcp" (default) or "tcps" */
    char     wallet_dir[512];
    char     edition[128];
    char     encoding[64];
    bool     ssl_server_dn_match;
    int      connect_timeout_sec;
    uint32_t stmt_cache_size;
} corm_oracle_dsn_t;

corm_err_t
corm_oracle_parse_dsn(const char* dsn, corm_oracle_dsn_t* out, char* err_buf, size_t err_buf_sz);
corm_err_t corm_oracle_build_connect_str(const corm_oracle_dsn_t* dsn, char* out, size_t out_sz);
corm_field_type_t corm_oracle_type_to_corm(uint32_t oracle_type_num, int scale);
bool              corm_oracle_has_returning_into(const char* sql);
corm_err_t        corm_map_oracle_error(int ora_code);
int64_t           corm_oracle_timestamp_to_epoch(int16_t year,
                                                 uint8_t month,
                                                 uint8_t day,
                                                 uint8_t hour,
                                                 uint8_t minute,
                                                 uint8_t second,
                                                 int8_t  tz_hour,
                                                 int8_t  tz_min);

/* ── Redis DSN, namespaced key formatter & exponential-backoff circuit breaker ── */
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

corm_err_t corm_mongo_like_to_regex(const char* pattern, corm_strbuf_t* out);
corm_err_t corm_mongo_validate_model(const corm_model_t* model);
corm_err_t corm_mongo_validate_filter_query(corm_t* db, const corm_query_t* q);
corm_err_t corm_mongo_validate_update_query(corm_t* db, const corm_query_t* q);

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
        if (bt == CORM_BACKEND_ORACLE && v->v.blob.len > (size_t)UINT32_MAX) {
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
    } else if (bt == CORM_BACKEND_ORACLE && (v->type == CORM_STRING || v->type == CORM_TEXT ||
                                             v->type == CORM_JSON || v->type == CORM_JSONB)) {
        if (v->v.s && strlen(v->v.s) > (size_t)UINT32_MAX) {
            return CORM_ERR_BOUNDS;
        }
    }
    return CORM_OK;
}

#endif
