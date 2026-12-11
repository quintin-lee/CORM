#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>

#ifdef CORM_HAVE_MYSQL
#include <mysql/mysql.h>
#include <pthread.h>
#endif

#include "corm/corm_pub.h"

#include "../internal/corm_internal.h"

/* ── MySQL backend ── */

#ifdef CORM_HAVE_MYSQL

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

typedef struct {
    char* key_name;
    char* col_name;
    int   seq;
    int   unique;
} mysql_idx_row_t;

static pthread_once_t  g_mysql_lib_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t g_mysql_init_mu = PTHREAD_MUTEX_INITIALIZER;
static int             g_mysql_lib_init_rc = 0;

#endif /* CORM_HAVE_MYSQL */

corm_err_t
corm_mysql_escape_ident(const char* name, char* out, size_t out_sz)
{
    if (!name || !out) {
        return CORM_ERR_NULL;
    }
    if (!name[0] || out_sz == 0) {
        return CORM_ERR_BOUNDS;
    }
    size_t j = 0;
    for (const char* p = name; *p; p++) {
        size_t need = (*p == '`') ? 2 : 1;
        if (j + need >= out_sz) {
            out[0] = '\0';
            return CORM_ERR_BOUNDS;
        }
        if (*p == '`') {
            out[j++] = '`';
        }
        out[j++] = *p;
    }
    out[j] = '\0';
    return CORM_OK;
}

corm_err_t
corm_mysql_check_param_count(unsigned long expected, int param_count)
{
    if (param_count < 0 || expected != (unsigned long)param_count) {
        return CORM_ERR_BOUNDS;
    }
    return CORM_OK;
}

unsigned int
corm_mysql_timeout_sec(int timeout_ms)
{
    if (timeout_ms <= 0) {
        return 30;
    }
    uint64_t secs = ((uint64_t)timeout_ms + 999ULL) / 1000ULL;
    return secs > UINT_MAX ? UINT_MAX : (unsigned int)secs;
}

corm_field_type_t
corm_mysql_wire_type_to_corm(int field_type, unsigned int charsetnr)
{
    /* Wire protocol type IDs matching MySQL enum_field_types (usable even
     * when libmysqlclient headers are absent in stub builds). */
    switch (field_type) {
    case 1:   /* MYSQL_TYPE_TINY */
    case 2:   /* MYSQL_TYPE_SHORT */
    case 3:   /* MYSQL_TYPE_LONG */
    case 8:   /* MYSQL_TYPE_LONGLONG */
    case 9:   /* MYSQL_TYPE_INT24 */
        return CORM_INT64;
    case 0:   /* MYSQL_TYPE_DECIMAL */
    case 4:   /* MYSQL_TYPE_FLOAT */
    case 5:   /* MYSQL_TYPE_DOUBLE */
    case 246: /* MYSQL_TYPE_NEWDECIMAL */
        return CORM_DOUBLE;
    case 249: /* MYSQL_TYPE_TINY_BLOB */
    case 250: /* MYSQL_TYPE_MEDIUM_BLOB */
    case 251: /* MYSQL_TYPE_LONG_BLOB */
    case 252: /* MYSQL_TYPE_BLOB */
        /* MySQL/MariaDB send TEXT/TINYTEXT/MEDIUMTEXT/LONGTEXT as *BLOB wire
         * types with non-binary charsetnr; binary charsetnr is always 63. */
        return charsetnr == 63 ? CORM_BLOB : CORM_TEXT;
    case 7:   /* MYSQL_TYPE_TIMESTAMP */
    case 12:  /* MYSQL_TYPE_DATETIME */
    case 17:  /* MYSQL_TYPE_TIMESTAMP2 */
        return CORM_DATETIME;
    case 245: /* MYSQL_TYPE_JSON */
        return CORM_JSON;
    default:
        return CORM_TEXT;
    }
}

static bool
mysql_ci_eq(const char* a, const char* b)
{
    while (*a && *b) {
        unsigned char ca = (unsigned char)*a++;
        unsigned char cb = (unsigned char)*b++;
        if (ca >= 'A' && ca <= 'Z') {
            ca = (unsigned char)(ca - 'A' + 'a');
        }
        if (cb >= 'A' && cb <= 'Z') {
            cb = (unsigned char)(cb - 'A' + 'a');
        }
        if (ca != cb) {
            return false;
        }
    }
    return *a == '\0' && *b == '\0';
}

corm_err_t
corm_mysql_parse_dsn(const char* dsn, corm_mysql_dsn_t* out, char* err_buf, size_t err_buf_sz)
{
    if (!dsn || !out) {
        return CORM_ERR_NULL;
    }
    corm_secure_zero(out, sizeof(*out));
    snprintf(out->user, sizeof(out->user), "root");
    snprintf(out->host, sizeof(out->host), "127.0.0.1");
    out->port = 3306;
    if (err_buf && err_buf_sz > 0) {
        err_buf[0] = '\0';
    }

    char   buf[1024];
    size_t dsn_len = strlen(dsn);
    if (dsn_len >= sizeof(buf)) {
        if (err_buf && err_buf_sz > 0) {
            snprintf(err_buf, err_buf_sz, "DSN too long (%zu bytes)", dsn_len);
        }
        corm_secure_zero(out, sizeof(*out));
        return CORM_ERR_BOUNDS;
    }

    corm_err_t rc = CORM_OK;
    memcpy(buf, dsn, dsn_len + 1);

    /* Find last '@' strictly before authority boundary ('/' or '?') */
    const char* p = buf;
    char*       auth_end = corm_find_authority_end(buf);
    char*       at = corm_find_last_at_before(buf, auth_end);
    if (at) {
        *at = '\0';
        char* colon = strchr(buf, ':');
        if (colon) {
            corm_err_t uerr =
                corm_uri_percent_decode(buf, (size_t)(colon - buf), out->user, sizeof(out->user));
            corm_err_t perr = (uerr == CORM_OK)
                                  ? corm_uri_percent_decode(
                                        colon + 1, strlen(colon + 1), out->pass, sizeof(out->pass))
                                  : CORM_OK;
            if (uerr != CORM_OK || perr != CORM_OK) {
                rc = (uerr != CORM_OK) ? uerr : perr;
                if (err_buf && err_buf_sz > 0) {
                    snprintf(err_buf,
                             err_buf_sz,
                             rc == CORM_ERR_BOUNDS
                                 ? "DSN user/password too long"
                                 : "Malformed percent-encoding in DSN user/password");
                }
                goto cleanup;
            }
        } else {
            corm_err_t uerr =
                corm_uri_percent_decode(buf, strlen(buf), out->user, sizeof(out->user));
            if (uerr != CORM_OK) {
                rc = uerr;
                if (err_buf && err_buf_sz > 0) {
                    snprintf(err_buf,
                             err_buf_sz,
                             rc == CORM_ERR_BOUNDS ? "DSN user too long"
                                                   : "Malformed percent-encoding in DSN user");
                }
                goto cleanup;
            }
        }
        p = at + 1;
    }

    /* Split optional ?query from host_part before parsing host[:port][/dbname] */
    char* query_str = strchr(p, '?');
    if (query_str) {
        *query_str = '\0';
        query_str++;
    }

    char*  slash = strchr(p, '/');
    size_t host_part_len = slash ? (size_t)(slash - p) : strlen(p);
    if (slash) {
        corm_err_t derr =
            corm_uri_percent_decode(slash + 1, strlen(slash + 1), out->dbname, sizeof(out->dbname));
        if (derr != CORM_OK) {
            rc = derr;
            if (err_buf && err_buf_sz > 0) {
                snprintf(err_buf,
                         err_buf_sz,
                         rc == CORM_ERR_BOUNDS ? "DSN dbname too long"
                                               : "Malformed percent-encoding in DSN dbname");
            }
            goto cleanup;
        }
    }
    if (host_part_len > 0) {
        rc = corm_split_host_port(p, host_part_len, out->host, sizeof(out->host), &out->port);
        if (rc != CORM_OK) {
            if (err_buf && err_buf_sz > 0) {
                snprintf(err_buf,
                         err_buf_sz,
                         rc == CORM_ERR_BOUNDS ? "DSN host/port out of bounds"
                                               : "Malformed DSN host/port");
            }
            goto cleanup;
        }
        char       host_dec[sizeof(out->host)];
        corm_err_t herr =
            corm_uri_percent_decode(out->host, strlen(out->host), host_dec, sizeof(host_dec));
        if (herr != CORM_OK) {
            corm_secure_zero(host_dec, sizeof(host_dec));
            rc = herr;
            if (err_buf && err_buf_sz > 0) {
                snprintf(err_buf, err_buf_sz, "Malformed percent-encoding in DSN host");
            }
            goto cleanup;
        }
        snprintf(out->host, sizeof(out->host), "%s", host_dec);
        corm_secure_zero(host_dec, sizeof(host_dec));
    }

    if (query_str && query_str[0]) {
        char* cur = query_str;
        while (cur && *cur) {
            char* amp = strchr(cur, '&');
            if (amp) {
                *amp = '\0';
            }
            if (*cur) {
                char* eq = strchr(cur, '=');
                if (!eq || eq == cur || !eq[1]) {
                    if (err_buf && err_buf_sz > 0) {
                        snprintf(err_buf, err_buf_sz, "Malformed MySQL DSN query parameter");
                    }
                    rc = CORM_ERR_TYPE;
                    goto cleanup;
                }
                *eq = '\0';
                const char* qkey = cur;
                const char* qval = eq + 1;
                if (strcmp(qkey, "ssl-mode") == 0) {
                    char       ssl_dec[64];
                    corm_err_t serr =
                        corm_uri_percent_decode(qval, strlen(qval), ssl_dec, sizeof(ssl_dec));
                    if (serr != CORM_OK) {
                        rc = serr;
                        if (err_buf && err_buf_sz > 0) {
                            snprintf(err_buf, err_buf_sz, "Malformed MySQL ssl-mode encoding");
                        }
                        goto cleanup;
                    }
                    if (mysql_ci_eq(ssl_dec, "disabled")) {
                        out->ssl_mode = CORM_MYSQL_SSL_DISABLED;
                    } else if (mysql_ci_eq(ssl_dec, "preferred")) {
                        out->ssl_mode = CORM_MYSQL_SSL_PREFERRED;
                    } else if (mysql_ci_eq(ssl_dec, "required")) {
                        out->ssl_mode = CORM_MYSQL_SSL_REQUIRED;
                    } else if (mysql_ci_eq(ssl_dec, "verify_ca")) {
                        out->ssl_mode = CORM_MYSQL_SSL_VERIFY_CA;
                    } else if (mysql_ci_eq(ssl_dec, "verify_identity")) {
                        out->ssl_mode = CORM_MYSQL_SSL_VERIFY_IDENTITY;
                    } else {
                        if (err_buf && err_buf_sz > 0) {
                            snprintf(
                                err_buf, err_buf_sz, "Unsupported MySQL ssl-mode: %s", ssl_dec);
                        }
                        rc = CORM_ERR_TYPE;
                        goto cleanup;
                    }
                } else if (strcmp(qkey, "ssl-ca") == 0) {
                    corm_err_t perr = corm_uri_percent_decode(
                        qval, strlen(qval), out->ssl_ca, sizeof(out->ssl_ca));
                    if (perr != CORM_OK) {
                        if (err_buf && err_buf_sz > 0) {
                            snprintf(err_buf,
                                     err_buf_sz,
                                     perr == CORM_ERR_BOUNDS ? "MySQL DSN ssl-ca path too long"
                                                             : "Malformed MySQL DSN ssl-ca");
                        }
                        rc = perr;
                        goto cleanup;
                    }
                } else if (strcmp(qkey, "ssl-cert") == 0) {
                    corm_err_t perr = corm_uri_percent_decode(
                        qval, strlen(qval), out->ssl_cert, sizeof(out->ssl_cert));
                    if (perr != CORM_OK) {
                        if (err_buf && err_buf_sz > 0) {
                            snprintf(err_buf,
                                     err_buf_sz,
                                     perr == CORM_ERR_BOUNDS ? "MySQL DSN ssl-cert path too long"
                                                             : "Malformed MySQL DSN ssl-cert");
                        }
                        rc = perr;
                        goto cleanup;
                    }
                } else if (strcmp(qkey, "ssl-key") == 0) {
                    corm_err_t perr = corm_uri_percent_decode(
                        qval, strlen(qval), out->ssl_key, sizeof(out->ssl_key));
                    if (perr != CORM_OK) {
                        if (err_buf && err_buf_sz > 0) {
                            snprintf(err_buf,
                                     err_buf_sz,
                                     perr == CORM_ERR_BOUNDS ? "MySQL DSN ssl-key path too long"
                                                             : "Malformed MySQL DSN ssl-key");
                        }
                        rc = perr;
                        goto cleanup;
                    }
                } else {
                    if (err_buf && err_buf_sz > 0) {
                        snprintf(err_buf, err_buf_sz, "Unsupported MySQL DSN parameter: %s", qkey);
                    }
                    rc = CORM_ERR_TYPE;
                    goto cleanup;
                }
            }
            cur = amp ? amp + 1 : NULL;
        }
    }

cleanup:
    corm_secure_zero(buf, sizeof(buf));
    if (rc != CORM_OK) {
        corm_secure_zero(out, sizeof(*out));
    }
    return rc;
}

corm_err_t
corm_map_mysql_err(unsigned int myerr)
{
    switch (myerr) {
    case 1062: /* ER_DUP_ENTRY */
    case 1022: /* ER_DUP_KEY */
    case 1586: /* ER_DUP_ENTRY_WITH_KEY_NAME */
        return CORM_ERR_DUP;
    case 1048: /* ER_BAD_NULL_ERROR */
    case 1364: /* ER_NO_DEFAULT_FOR_FIELD */
        return CORM_ERR_NOTNULL;
    case 1451: /* ER_ROW_IS_REFERENCED_2 */
    case 1452: /* ER_NO_REFERENCED_ROW_2 */
    case 1216: /* ER_NO_REFERENCED_ROW */
    case 1217: /* ER_ROW_IS_REFERENCED */
    case 3819: /* ER_CHECK_CONSTRAINT_VIOLATED */
        return CORM_ERR_CONSTRAINT;
    case 1205: /* ER_LOCK_WAIT_TIMEOUT */
    case 1213: /* ER_LOCK_DEADLOCK */
        return CORM_ERR_BUSY;
    case 2006: /* CR_SERVER_GONE_ERROR */
    case 2013: /* CR_SERVER_LOST */
    case 2055: /* CR_SERVER_LOST_EXTENDED */
        return CORM_ERR_RESET;
    case 2002: /* CR_CONNECTION_ERROR */
    case 2003: /* CR_CONN_HOST_ERROR */
    case 2005: /* CR_UNKNOWN_HOST */
        return CORM_ERR_CONN;
    case 1044: /* ER_DBACCESS_DENIED_ERROR */
    case 1045: /* ER_ACCESS_DENIED_ERROR */
        return CORM_ERR_AUTH;
    case 1317: /* ER_QUERY_INTERRUPTED */
    case 3024: /* ER_QUERY_TIMEOUT */
    case 2062: /* CR_NET_READ_INTERRUPTED */
        return CORM_ERR_TIMEOUT;
    default:
        return CORM_ERR_BACKEND;
    }
}

#ifdef CORM_HAVE_MYSQL

static void
mysql_stmt_free_result_buffers(corm_mysql_stmt_entry_t* entry)
{
    if (!entry) {
        return;
    }
    free(entry->res_bind);
    free(entry->res_is_null);
    free(entry->res_lengths);
    free(entry->res_errors);
    if (entry->res_buffers) {
        for (int i = 0; i < entry->res_cols; i++) {
            free(entry->res_buffers[i]);
        }
        free(entry->res_buffers);
    }
    free(entry->res_buf_lens);
    entry->res_bind = NULL;
    entry->res_is_null = NULL;
    entry->res_lengths = NULL;
    entry->res_errors = NULL;
    entry->res_buffers = NULL;
    entry->res_buf_lens = NULL;
    entry->res_cols = 0;
    entry->res_bound = false;
}

/* Adapter matching corm_stmt_cache destroy_fn signature; closes stmt BEFORE
 * freeing bound result buffers so mysql_stmt_close never touches freed ptrs. */
static void
mysql_stmt_entry_destroy(void* ptr)
{
    corm_mysql_stmt_entry_t* entry = (corm_mysql_stmt_entry_t*)ptr;
    if (!entry) {
        return;
    }
    if (entry->stmt) {
        mysql_stmt_close(entry->stmt);
        entry->stmt = NULL;
    }
    mysql_stmt_free_result_buffers(entry);
    free(entry);
}

static void
mysql_lib_init_once(void)
{
    g_mysql_lib_init_rc = mysql_library_init(0, NULL, NULL);
}

static corm_err_t
mysql_open(corm_t* db, const char* dsn)
{
    pthread_once(&g_mysql_lib_once, mysql_lib_init_once);
    if (g_mysql_lib_init_rc != 0) {
        corm_set_err_msg(db, "mysql_library_init failed");
        return CORM_ERR_DRIVER;
    }

    corm_mysql_dsn_t parsed;
    char             err_buf[256] = "";
    corm_err_t       rc = corm_mysql_parse_dsn(dsn, &parsed, err_buf, sizeof(err_buf));
    if (rc != CORM_OK) {
        corm_set_err_msg(db, "%s", err_buf[0] ? err_buf : "Invalid MySQL DSN");
        corm_secure_zero(&parsed, sizeof(parsed));
        return rc;
    }

    pthread_mutex_lock(&g_mysql_init_mu);
    MYSQL* handle = mysql_init(NULL);
    pthread_mutex_unlock(&g_mysql_init_mu);
    if (!handle) {
        corm_set_err_msg(db, "mysql_init failed");
        rc = CORM_ERR_NOMEM;
        goto cleanup;
    }

    unsigned int conn_timeout = corm_mysql_timeout_sec(db->config.timeout_ms);
    mysql_options(handle, MYSQL_OPT_CONNECT_TIMEOUT, &conn_timeout);
    mysql_options(handle, MYSQL_OPT_READ_TIMEOUT, &conn_timeout);
    mysql_options(handle, MYSQL_OPT_WRITE_TIMEOUT, &conn_timeout);
    mysql_options(handle, MYSQL_SET_CHARSET_NAME, "utf8mb4");

    if (parsed.ssl_mode != CORM_MYSQL_SSL_UNSET) {
#if !defined(MARIADB_BASE_VERSION)
        unsigned int mode = SSL_MODE_PREFERRED;
        switch (parsed.ssl_mode) {
        case CORM_MYSQL_SSL_DISABLED:
            mode = SSL_MODE_DISABLED;
            break;
        case CORM_MYSQL_SSL_PREFERRED:
            mode = SSL_MODE_PREFERRED;
            break;
        case CORM_MYSQL_SSL_REQUIRED:
            mode = SSL_MODE_REQUIRED;
            break;
        case CORM_MYSQL_SSL_VERIFY_CA:
            mode = SSL_MODE_VERIFY_CA;
            break;
        case CORM_MYSQL_SSL_VERIFY_IDENTITY:
            mode = SSL_MODE_VERIFY_IDENTITY;
            break;
        default:
            break;
        }
        if (mysql_options(handle, MYSQL_OPT_SSL_MODE, &mode) != 0) {
            corm_set_err_msg(db, "Failed to set MySQL SSL mode");
            mysql_close(handle);
            rc = CORM_ERR_BACKEND;
            goto cleanup;
        }
#else
        if (parsed.ssl_mode == CORM_MYSQL_SSL_DISABLED) {
            bool disable = false;
            mysql_options(handle, MYSQL_OPT_SSL_ENFORCE, &disable);
            mysql_options(handle, MYSQL_OPT_SSL_VERIFY_SERVER_CERT, &disable);
        } else if (parsed.ssl_mode != CORM_MYSQL_SSL_PREFERRED) {
            bool enforce = true;
            if (mysql_options(handle, MYSQL_OPT_SSL_ENFORCE, &enforce) != 0) {
                corm_set_err_msg(db, "Failed to enforce MariaDB TLS");
                mysql_close(handle);
                rc = CORM_ERR_BACKEND;
                goto cleanup;
            }
            if (parsed.ssl_mode == CORM_MYSQL_SSL_VERIFY_CA ||
                parsed.ssl_mode == CORM_MYSQL_SSL_VERIFY_IDENTITY) {
                if (mysql_options(handle, MYSQL_OPT_SSL_VERIFY_SERVER_CERT, &enforce) != 0) {
                    corm_set_err_msg(db, "Failed to enable MariaDB server cert verification");
                    mysql_close(handle);
                    rc = CORM_ERR_BACKEND;
                    goto cleanup;
                }
            }
        }
#endif
    }
    if (parsed.ssl_ca[0] && mysql_options(handle, MYSQL_OPT_SSL_CA, parsed.ssl_ca) != 0) {
        corm_set_err_msg(db, "Failed to set MySQL SSL CA");
        mysql_close(handle);
        rc = CORM_ERR_BACKEND;
        goto cleanup;
    }
    if (parsed.ssl_cert[0] && mysql_options(handle, MYSQL_OPT_SSL_CERT, parsed.ssl_cert) != 0) {
        corm_set_err_msg(db, "Failed to set MySQL SSL cert");
        mysql_close(handle);
        rc = CORM_ERR_BACKEND;
        goto cleanup;
    }
    if (parsed.ssl_key[0] && mysql_options(handle, MYSQL_OPT_SSL_KEY, parsed.ssl_key) != 0) {
        corm_set_err_msg(db, "Failed to set MySQL SSL key");
        mysql_close(handle);
        rc = CORM_ERR_BACKEND;
        goto cleanup;
    }

    if (!mysql_real_connect(handle,
                            parsed.host,
                            parsed.user,
                            parsed.pass,
                            parsed.dbname[0] ? parsed.dbname : NULL,
                            (unsigned int)parsed.port,
                            NULL,
                            0)) {
        unsigned int myerr = mysql_errno(handle);
        db->os_errno = (int)myerr;
        corm_set_err_msg(db, "%s", mysql_error(handle));
        mysql_close(handle);
        rc = corm_map_mysql_err(myerr);
        goto cleanup;
    }

    db->conn = handle;

    /* Set up statement cache destroy function */
    corm_stmt_cache_set_destroy_fn(db->stmt_cache, mysql_stmt_entry_destroy);

cleanup:
    corm_secure_zero(&parsed, sizeof(parsed));
    return rc;
}

static corm_err_t
corm_mysql_close(corm_t* db)
{
    if (!db) {
        return CORM_ERR_NULL;
    }
    MYSQL* handle = (MYSQL*)db->conn;
    if (handle) {
        mysql_close(handle);
        db->conn = NULL;
    }
    return CORM_OK;
}

static corm_err_t
corm_mysql_ping(corm_t* db)
{
    if (!db) {
        return CORM_ERR_NULL;
    }
    MYSQL* handle = (MYSQL*)db->conn;
    if (!handle) {
        return CORM_ERR_BACKEND;
    }
    return mysql_ping(handle) == 0 ? CORM_OK : CORM_ERR_BACKEND;
}

/* Free a MYSQL_BIND array from mysql_bind_params, releasing the
 * per-param DATETIME string buffers (all other buffers are borrowed). */
static void
mysql_free_bind(MYSQL_BIND* bind, corm_value_t* params, int param_count)
{
    if (!bind) {
        return;
    }
    for (int i = 0; i < param_count; i++) {
        if (!params[i].is_null && params[i].type == CORM_DATETIME) {
            free(bind[i].buffer);
        }
    }
    free(bind);
}

/* Bind corm_value_t params into a MYSQL_BIND array (caller frees with
 * mysql_free_bind, which also releases DATETIME string buffers) */
static corm_err_t
mysql_bind_params(corm_value_t* params, int param_count, MYSQL_BIND** out_bind)
{
    if (!params || param_count <= 0 || !out_bind) {
        return CORM_ERR_NULL;
    }
    *out_bind = NULL;

    MYSQL_BIND* bind = (MYSQL_BIND*)calloc((size_t)param_count, sizeof(MYSQL_BIND));
    if (!bind) {
        return CORM_ERR_NOMEM;
    }
    for (int i = 0; i < param_count; i++) {
        if (params[i].is_null) {
            bind[i].buffer_type = MYSQL_TYPE_NULL;
        } else {
            corm_err_t bcheck = corm_validate_param_bounds(CORM_BACKEND_MYSQL, &params[i]);
            if (bcheck != CORM_OK) {
                mysql_free_bind(bind, params, i);
                return bcheck;
            }
            switch (params[i].type) {
            case CORM_INT:
            case CORM_INT64:
                bind[i].buffer_type = MYSQL_TYPE_LONGLONG;
                bind[i].buffer = (char*)&params[i].v.i;
                break;
            case CORM_FLOAT:
            case CORM_DOUBLE:
                bind[i].buffer_type = MYSQL_TYPE_DOUBLE;
                bind[i].buffer = (char*)&params[i].v.f;
                break;
            case CORM_STRING:
            case CORM_TEXT:
            case CORM_JSON:
            case CORM_JSONB:
                if (!params[i].v.s) {
                    bind[i].buffer_type = MYSQL_TYPE_NULL;
                } else {
                    bind[i].buffer_type = MYSQL_TYPE_STRING;
                    bind[i].buffer = params[i].v.s;
                    bind[i].buffer_length = (unsigned long)strlen(params[i].v.s);
                }
                break;
            case CORM_DATETIME: {
                MYSQL_TIME* mt = (MYSQL_TIME*)calloc(1, sizeof(MYSQL_TIME));
                if (!mt) {
                    mysql_free_bind(bind, params, i);
                    return CORM_ERR_NOMEM;
                }
                if (!corm_datetime_to_parts(params[i].v.i,
                                            &mt->year,
                                            &mt->month,
                                            &mt->day,
                                            &mt->hour,
                                            &mt->minute,
                                            &mt->second)) {
                    free(mt);
                    mysql_free_bind(bind, params, i);
                    return CORM_ERR_BOUNDS;
                }
                mt->time_type = MYSQL_TIMESTAMP_DATETIME;
                bind[i].buffer_type = MYSQL_TYPE_DATETIME;
                bind[i].buffer = mt;
                bind[i].buffer_length = sizeof(*mt);
                break;
            }
            case CORM_BOOL:
                bind[i].buffer_type = MYSQL_TYPE_TINY;
                bind[i].buffer = (char*)&params[i].v.b;
                break;
            case CORM_BLOB: {
                static unsigned char empty_blob = 0;
                bind[i].buffer_type = MYSQL_TYPE_BLOB;
                bind[i].buffer = (params[i].v.blob.len > 0) ? params[i].v.blob.data : &empty_blob;
                bind[i].buffer_length = (unsigned long)params[i].v.blob.len;
                break;
            }
            default:
                mysql_free_bind(bind, params, i);
                return CORM_ERR_TYPE;
            }
        }
    }
    *out_bind = bind;
    return CORM_OK;
}

static corm_err_t
mysql_get_or_prepare_stmt(corm_t*                   db,
                          MYSQL*                    handle,
                          const char*               sql,
                          corm_mysql_stmt_entry_t** out_entry)
{
    corm_mysql_stmt_entry_t* entry =
        (corm_mysql_stmt_entry_t*)corm_stmt_cache_get(db->stmt_cache, sql);
    if (!entry) {
        entry = (corm_mysql_stmt_entry_t*)calloc(1, sizeof(corm_mysql_stmt_entry_t));
        if (!entry) {
            corm_set_err_msg(db, "Out of memory allocating MySQL statement entry");
            corm_set_err_sql(db, sql);
            return CORM_ERR_NOMEM;
        }
        entry->stmt = mysql_stmt_init(handle);
        if (!entry->stmt) {
            mysql_stmt_entry_destroy(entry);
            corm_set_err_msg(db, "mysql_stmt_init failed");
            corm_set_err_sql(db, sql);
            return CORM_ERR_NOMEM;
        }

        if (mysql_stmt_prepare(entry->stmt, sql, (unsigned long)strlen(sql)) != 0) {
            unsigned int myerr = mysql_stmt_errno(entry->stmt);
            db->os_errno = (int)myerr;
            corm_set_err_msg(db, "%s", mysql_stmt_error(entry->stmt));
            corm_set_err_sql(db, sql);
            mysql_stmt_entry_destroy(entry);
            return corm_map_mysql_err(myerr);
        }

        corm_err_t cerr = corm_stmt_cache_put(db->stmt_cache, sql, entry);
        if (cerr != CORM_OK) {
            mysql_stmt_entry_destroy(entry);
            corm_set_err_msg(db, "Failed to cache prepared statement");
            corm_set_err_sql(db, sql);
            return cerr == CORM_ERR_NOMEM ? CORM_ERR_NOMEM : CORM_ERR_BACKEND;
        }
    } else {
        mysql_stmt_reset(entry->stmt);
    }
    *out_entry = entry;
    return CORM_OK;
}

static void
mysql_evict_or_clear_stmt(corm_t* db, corm_mysql_stmt_entry_t* entry, const char* sql)
{
    unsigned int myerr = (entry && entry->stmt) ? mysql_stmt_errno(entry->stmt) : 0;
    if (myerr == 2006 || myerr == 2013) {
        /* CR_SERVER_GONE_ERROR / CR_SERVER_LOST: clear stale statements across session */
        corm_stmt_cache_clear(db->stmt_cache);
    } else {
        void* evicted = corm_stmt_cache_remove(db->stmt_cache, sql);
        if (evicted) {
            mysql_stmt_entry_destroy(evicted);
        }
    }
}

static corm_err_t
mysql_exec(corm_t* db, const char* sql, corm_value_t* params, int param_count)
{
    if (!db || !sql) {
        return CORM_ERR_NULL;
    }
    if (param_count < 0) {
        return CORM_ERR_BOUNDS;
    }
    MYSQL* handle = (MYSQL*)db->conn;
    if (!handle) {
        return CORM_ERR_BACKEND;
    }

    if (param_count == 0 && !corm_find_next_placeholder(sql, CORM_BACKEND_MYSQL)) {
        if (mysql_query(handle, sql) != 0) {
            unsigned int myerr = mysql_errno(handle);
            db->os_errno = (int)myerr;
            corm_set_err_msg(db, "%s", mysql_error(handle));
            corm_set_err_sql(db, sql);
            return corm_map_mysql_err(myerr);
        }
        db->last_insert_id_val = (int64_t)mysql_insert_id(handle);
        db->rows_affected_val = (int)mysql_affected_rows(handle);

        /* Drain any returned or trailing multi-statement result sets so the
         * connection never wedges in Commands out of sync (error 2014). */
        int nrc = 0;
        do {
            MYSQL_RES* extra = mysql_store_result(handle);
            if (extra) {
                mysql_free_result(extra);
            } else if (mysql_field_count(handle) != 0 || mysql_errno(handle) != 0) {
                unsigned int myerr = mysql_errno(handle);
                db->os_errno = (int)myerr;
                corm_set_err_msg(db, "%s", mysql_error(handle));
                corm_set_err_sql(db, sql);
                return corm_map_mysql_err(myerr);
            }
            nrc = mysql_next_result(handle);
        } while (nrc == 0);
        if (nrc > 0) {
            unsigned int myerr = mysql_errno(handle);
            db->os_errno = (int)myerr;
            corm_set_err_msg(db, "%s", mysql_error(handle));
            corm_set_err_sql(db, sql);
            return corm_map_mysql_err(myerr);
        }
        return CORM_OK;
    }

    corm_mysql_stmt_entry_t* entry = NULL;
    corm_err_t               perr = mysql_get_or_prepare_stmt(db, handle, sql, &entry);
    if (perr != CORM_OK || !entry) {
        return perr != CORM_OK ? perr : CORM_ERR_BACKEND;
    }
    MYSQL_STMT* stmt = entry->stmt;

    unsigned long expected = mysql_stmt_param_count(stmt);
    if (corm_mysql_check_param_count(expected, param_count) != CORM_OK) {
        corm_set_err_msg(
            db, "Parameter count mismatch: expected %lu, got %d", expected, param_count);
        corm_set_err_sql(db, sql);
        return CORM_ERR_BOUNDS;
    }

    MYSQL_BIND* bind = NULL;
    corm_err_t  berr = mysql_bind_params(params, param_count, &bind);
    if (berr != CORM_OK) {
        return berr;
    }

    if (mysql_stmt_bind_param(stmt, bind) != 0) {
        unsigned int myerr = mysql_stmt_errno(stmt);
        db->os_errno = (int)myerr;
        corm_set_err_msg(db, "%s", mysql_stmt_error(stmt));
        corm_set_err_sql(db, sql);
        mysql_evict_or_clear_stmt(db, entry, sql);
        mysql_free_bind(bind, params, param_count);
        return corm_map_mysql_err(myerr);
    }

    if (mysql_stmt_execute(stmt) != 0) {
        unsigned int myerr = mysql_stmt_errno(stmt);
        db->os_errno = (int)myerr;
        corm_set_err_msg(db, "%s", mysql_stmt_error(stmt));
        corm_set_err_sql(db, sql);
        mysql_evict_or_clear_stmt(db, entry, sql);
        mysql_free_bind(bind, params, param_count);
        return corm_map_mysql_err(myerr);
    }

    db->last_insert_id_val = (int64_t)mysql_stmt_insert_id(stmt);
    db->rows_affected_val = (int)mysql_stmt_affected_rows(stmt);

    mysql_stmt_reset(stmt);
    mysql_free_bind(bind, params, param_count);
    /* Do NOT close cached stmt — reuse next time */
    return CORM_OK;
}

/* Map a MYSQL_FIELD metadata descriptor to corm_field_type_t */
static corm_field_type_t
mysql_field_to_corm_type(const MYSQL_FIELD* field)
{
    if (!field) {
        return CORM_TEXT;
    }
    return corm_mysql_wire_type_to_corm((int)field->type, field->charsetnr);
}

/* Query using MySQL's simple (non-param) API */
static corm_err_t
mysql_simple_query(corm_t* db, MYSQL* handle, corm_result_t** out)
{
    MYSQL_RES* mysql_res = mysql_store_result(handle);
    if (!mysql_res) {
        if (mysql_field_count(handle) != 0 || mysql_errno(handle) != 0) {
            corm_set_err_msg(db, "%s", mysql_error(handle));
            *out = NULL;
            return CORM_ERR_BACKEND;
        }
        *out = NULL;
        return CORM_OK;
    }

    unsigned int raw_cols = mysql_num_fields(mysql_res);
    MYSQL_FIELD* fields = mysql_fetch_fields(mysql_res);
    if (raw_cols == 0 || raw_cols > (unsigned int)INT_MAX || !fields) {
        mysql_free_result(mysql_res);
        *out = NULL;
        return raw_cols == 0 ? CORM_OK : CORM_ERR_BOUNDS;
    }
    my_ulonglong raw_rows = mysql_num_rows(mysql_res);
    if (raw_rows > (my_ulonglong)INT_MAX) {
        mysql_free_result(mysql_res);
        return CORM_ERR_BOUNDS;
    }
    int col_count = (int)raw_cols;
    int row_count = (int)raw_rows;

    corm_result_t* res = corm_result_new(col_count, row_count);
    if (!res) {
        mysql_free_result(mysql_res);
        return CORM_ERR_NOMEM;
    }
    for (int i = 0; i < col_count; i++) {
        res->column_names[i] = corm_strdup(fields[i].name ? fields[i].name : "");
        if (!res->column_names[i]) {
            mysql_free_result(mysql_res);
            corm_result_release(res);
            return CORM_ERR_NOMEM;
        }
        res->column_types[i] = mysql_field_to_corm_type(&fields[i]);
    }

    MYSQL_ROW row;
    int       r = 0;
    while (r < row_count && (row = mysql_fetch_row(mysql_res))) {
        unsigned long* lengths = mysql_fetch_lengths(mysql_res);
        for (int i = 0; i < col_count; i++) {
            corm_value_t* v = &res->rows[r][i];
            v->type = res->column_types[i];
            if (row[i] == NULL) {
                v->is_null = true;
                continue;
            }
            switch (v->type) {
            case CORM_INT64:
                v->v.i = strtoll(row[i], NULL, 10);
                break;
            case CORM_DOUBLE:
                v->v.f = corm_parse_double_c(row[i], NULL);
                break;
            case CORM_TEXT:
            case CORM_JSON:
                v->v.s = corm_strdup(row[i]);
                if (!v->v.s) {
                    mysql_free_result(mysql_res);
                    corm_result_release(res);
                    return CORM_ERR_NOMEM;
                }
                break;
            case CORM_DATETIME:
                v->v.i = corm_datetime_from_iso(row[i], NULL);
                break;
            case CORM_BLOB:
                if (lengths && lengths[i] > 0) {
                    v->v.blob.data = corm_malloc(lengths[i]);
                    if (!v->v.blob.data) {
                        mysql_free_result(mysql_res);
                        corm_result_release(res);
                        return CORM_ERR_NOMEM;
                    }
                    memcpy(v->v.blob.data, row[i], lengths[i]);
                    v->v.blob.len = lengths[i];
                } else {
                    v->v.blob.data = NULL;
                    v->v.blob.len = 0;
                }
                break;
            default:
                v->v.s = corm_strdup(row[i]);
                if (!v->v.s) {
                    mysql_free_result(mysql_res);
                    corm_result_release(res);
                    return CORM_ERR_NOMEM;
                }
                v->type = CORM_TEXT;
                break;
            }
        }
        r++;
    }
    if (mysql_errno(handle) != 0) {
        corm_set_err_msg(db, "%s", mysql_error(handle));
        mysql_free_result(mysql_res);
        corm_result_release(res);
        return CORM_ERR_BACKEND;
    }

    mysql_free_result(mysql_res);
    *out = res;
    return CORM_OK;
}

static void
mysql_result_bind_spec(corm_field_type_t      type,
                       enum enum_field_types* out_type,
                       unsigned long*         out_len)
{
    switch (type) {
    case CORM_INT64:
        *out_type = MYSQL_TYPE_LONGLONG;
        *out_len = sizeof(long long);
        break;
    case CORM_DOUBLE:
        *out_type = MYSQL_TYPE_DOUBLE;
        *out_len = sizeof(double);
        break;
    case CORM_BLOB:
        *out_type = MYSQL_TYPE_BLOB;
        *out_len = CORM_MYSQL_STMT_BUF_CAP;
        break;
    default:
        *out_type = MYSQL_TYPE_STRING;
        *out_len = CORM_MYSQL_STMT_BUF_CAP;
        break;
    }
}

static corm_err_t
mysql_stmt_bind_result_buffers(corm_mysql_stmt_entry_t* entry,
                               const corm_result_t*     res,
                               int                      col_count)
{
    if (entry->res_bound && entry->res_cols == col_count) {
        bool layout_match = true;
        for (int i = 0; i < col_count; i++) {
            enum enum_field_types want_type;
            unsigned long         want_len = 0;
            mysql_result_bind_spec(res->column_types[i], &want_type, &want_len);
            if (entry->res_bind[i].buffer_type != want_type) {
                layout_match = false;
                break;
            }
        }
        if (layout_match) {
            memset(entry->res_is_null, 0, (size_t)col_count * sizeof(*entry->res_is_null));
            memset(entry->res_lengths, 0, (size_t)col_count * sizeof(*entry->res_lengths));
            memset(entry->res_errors, 0, (size_t)col_count * sizeof(*entry->res_errors));
            return mysql_stmt_bind_result(entry->stmt, entry->res_bind) == 0 ? CORM_OK
                                                                             : CORM_ERR_BACKEND;
        }
    }

    MYSQL_BIND*     new_bind = (MYSQL_BIND*)calloc((size_t)col_count, sizeof(MYSQL_BIND));
    corm_my_bool_t* new_is_null =
        (corm_my_bool_t*)calloc((size_t)col_count, sizeof(corm_my_bool_t));
    unsigned long*  new_lengths = (unsigned long*)calloc((size_t)col_count, sizeof(unsigned long));
    corm_my_bool_t* new_errors = (corm_my_bool_t*)calloc((size_t)col_count, sizeof(corm_my_bool_t));
    char**          new_buffers = (char**)calloc((size_t)col_count, sizeof(char*));
    unsigned long*  new_buf_lens = (unsigned long*)calloc((size_t)col_count, sizeof(unsigned long));

    if (!new_bind || !new_is_null || !new_lengths || !new_errors || !new_buffers || !new_buf_lens) {
        free(new_bind);
        free(new_is_null);
        free(new_lengths);
        free(new_errors);
        free(new_buffers);
        free(new_buf_lens);
        return CORM_ERR_NOMEM;
    }

    bool alloc_ok = true;
    for (int i = 0; i < col_count; i++) {
        enum enum_field_types btype;
        mysql_result_bind_spec(res->column_types[i], &btype, &new_buf_lens[i]);
        new_buffers[i] = (char*)calloc(1, new_buf_lens[i]);
        if (!new_buffers[i]) {
            alloc_ok = false;
            break;
        }
        new_bind[i].buffer_type = btype;
        new_bind[i].is_null = &new_is_null[i];
        new_bind[i].length = &new_lengths[i];
        new_bind[i].error = &new_errors[i];
        new_bind[i].buffer = new_buffers[i];
        new_bind[i].buffer_length = new_buf_lens[i];
    }

    if (!alloc_ok || mysql_stmt_bind_result(entry->stmt, new_bind) != 0) {
        free(new_bind);
        free(new_is_null);
        free(new_lengths);
        free(new_errors);
        for (int i = 0; i < col_count; i++) {
            free(new_buffers[i]);
        }
        free(new_buffers);
        free(new_buf_lens);
        return alloc_ok ? CORM_ERR_BACKEND : CORM_ERR_NOMEM;
    }

    mysql_stmt_free_result_buffers(entry);
    entry->res_bind = new_bind;
    entry->res_is_null = new_is_null;
    entry->res_lengths = new_lengths;
    entry->res_errors = new_errors;
    entry->res_buffers = new_buffers;
    entry->res_buf_lens = new_buf_lens;
    entry->res_cols = col_count;
    entry->res_bound = true;
    return CORM_OK;
}

/* Query using MySQL prepared statements (supports parameter binding) */
static corm_err_t
mysql_stmt_query(corm_t*         db,
                 MYSQL*          handle,
                 const char*     sql,
                 corm_value_t*   params,
                 int             param_count,
                 corm_result_t** out)
{
    corm_mysql_stmt_entry_t* entry = NULL;
    corm_err_t               perr = mysql_get_or_prepare_stmt(db, handle, sql, &entry);
    if (perr != CORM_OK || !entry) {
        return perr != CORM_OK ? perr : CORM_ERR_BACKEND;
    }
    MYSQL_STMT* stmt = entry->stmt;

    unsigned long expected = mysql_stmt_param_count(stmt);
    if (corm_mysql_check_param_count(expected, param_count) != CORM_OK) {
        corm_set_err_msg(
            db, "Parameter count mismatch: expected %lu, got %d", expected, param_count);
        corm_set_err_sql(db, sql);
        return CORM_ERR_BOUNDS;
    }

    MYSQL_BIND* bind = NULL;
    if (param_count > 0) {
        corm_err_t berr = mysql_bind_params(params, param_count, &bind);
        if (berr != CORM_OK) {
            return berr;
        }
        if (mysql_stmt_bind_param(stmt, bind) != 0) {
            unsigned int myerr = mysql_stmt_errno(stmt);
            db->os_errno = (int)myerr;
            corm_set_err_msg(db, "%s", mysql_stmt_error(stmt));
            corm_set_err_sql(db, sql);
            mysql_evict_or_clear_stmt(db, entry, sql);
            mysql_free_bind(bind, params, param_count);
            return corm_map_mysql_err(myerr);
        }
    }

    int exec_rc = mysql_stmt_execute(stmt);
    if (exec_rc != 0) {
        unsigned int myerr = mysql_stmt_errno(stmt);
        db->os_errno = (int)myerr;
        corm_set_err_msg(db, "%s", mysql_stmt_error(stmt));
        corm_set_err_sql(db, sql);
        mysql_evict_or_clear_stmt(db, entry, sql);
        mysql_free_bind(bind, params, param_count);
        return corm_map_mysql_err(myerr);
    }

    if (mysql_stmt_field_count(stmt) == 0) {
        mysql_stmt_reset(stmt);
        mysql_free_bind(bind, params, param_count);
        *out = NULL;
        return CORM_OK;
    }

    if (mysql_stmt_store_result(stmt) != 0) {
        unsigned int myerr = mysql_stmt_errno(stmt);
        db->os_errno = (int)myerr;
        corm_set_err_msg(db, "%s", mysql_stmt_error(stmt));
        corm_set_err_sql(db, sql);
        mysql_evict_or_clear_stmt(db, entry, sql);
        mysql_free_bind(bind, params, param_count);
        return corm_map_mysql_err(myerr);
    }

    MYSQL_RES* meta = mysql_stmt_result_metadata(stmt);
    if (!meta) {
        mysql_stmt_free_result(stmt);
        mysql_stmt_reset(stmt);
        mysql_free_bind(bind, params, param_count);
        *out = NULL;
        return CORM_OK;
    }

    unsigned int raw_cols = mysql_num_fields(meta);
    MYSQL_FIELD* fields = mysql_fetch_fields(meta);
    if (raw_cols == 0 || raw_cols > (unsigned int)INT_MAX || !fields) {
        corm_set_err_msg(db, "Invalid MySQL prepared statement metadata");
        mysql_free_result(meta);
        mysql_stmt_free_result(stmt);
        mysql_stmt_reset(stmt);
        mysql_free_bind(bind, params, param_count);
        return CORM_ERR_BOUNDS;
    }
    int col_count = (int)raw_cols;

    my_ulonglong raw_rows = mysql_stmt_num_rows(stmt);
    if (raw_rows > (my_ulonglong)INT_MAX) {
        corm_set_err_msg(db, "MySQL result row count exceeds INT_MAX");
        mysql_free_result(meta);
        mysql_stmt_free_result(stmt);
        mysql_stmt_reset(stmt);
        mysql_free_bind(bind, params, param_count);
        return CORM_ERR_BOUNDS;
    }
    int row_count = (int)raw_rows;

    corm_result_t* res = corm_result_new(col_count, row_count);
    if (!res) {
        mysql_free_result(meta);
        mysql_stmt_free_result(stmt);
        mysql_stmt_reset(stmt);
        mysql_free_bind(bind, params, param_count);
        return CORM_ERR_NOMEM;
    }

    /* Column info */
    for (int i = 0; i < col_count; i++) {
        res->column_names[i] = corm_strdup(fields[i].name ? fields[i].name : "");
        if (!res->column_names[i]) {
            mysql_free_result(meta);
            mysql_stmt_free_result(stmt);
            mysql_stmt_reset(stmt);
            mysql_free_bind(bind, params, param_count);
            corm_result_release(res);
            return CORM_ERR_NOMEM;
        }
        res->column_types[i] = mysql_field_to_corm_type(&fields[i]);
    }

    if (row_count > 0) {
        corm_err_t rberr = mysql_stmt_bind_result_buffers(entry, res, col_count);
        if (rberr != CORM_OK) {
            if (rberr == CORM_ERR_BACKEND) {
                unsigned int myerr = mysql_stmt_errno(stmt);
                db->os_errno = (int)myerr;
                corm_set_err_msg(db, "%s", mysql_stmt_error(stmt));
                mysql_free_result(meta);
                mysql_stmt_free_result(stmt);
                mysql_evict_or_clear_stmt(db, entry, sql);
                mysql_free_bind(bind, params, param_count);
                corm_result_release(res);
                return corm_map_mysql_err(myerr);
            }
            mysql_free_result(meta);
            mysql_stmt_free_result(stmt);
            mysql_stmt_reset(stmt);
            mysql_free_bind(bind, params, param_count);
            corm_result_release(res);
            return rberr;
        }

        /* Fetch rows */
        int        r = 0;
        int        fetch_rc = 0;
        corm_err_t row_err = CORM_OK;
        while (r < row_count &&
               ((fetch_rc = mysql_stmt_fetch(stmt)) == 0 || fetch_rc == MYSQL_DATA_TRUNCATED)) {
            for (int i = 0; i < col_count; i++) {
                corm_value_t* v = &res->rows[r][i];
                v->type = res->column_types[i];
                if (entry->res_is_null[i]) {
                    v->is_null = true;
                    continue;
                }
                unsigned long actual_len = entry->res_lengths[i];
                switch (v->type) {
                case CORM_INT64:
                    v->v.i = *(long long*)entry->res_buffers[i];
                    break;
                case CORM_DOUBLE:
                    v->v.f = *(double*)entry->res_buffers[i];
                    break;
                case CORM_BLOB: {
                    if (actual_len == 0) {
                        v->v.blob.data = NULL;
                        v->v.blob.len = 0;
                        break;
                    }
                    v->v.blob.data = corm_malloc((size_t)actual_len);
                    if (!v->v.blob.data) {
                        row_err = CORM_ERR_NOMEM;
                        break;
                    }
                    if (actual_len > entry->res_buf_lens[i]) {
                        MYSQL_BIND     refetch = {0};
                        unsigned long  dummy_len = 0;
                        corm_my_bool_t dummy_null = 0;
                        corm_my_bool_t dummy_err = 0;
                        refetch.buffer_type = MYSQL_TYPE_BLOB;
                        refetch.buffer = v->v.blob.data;
                        refetch.buffer_length = actual_len;
                        refetch.length = &dummy_len;
                        refetch.is_null = &dummy_null;
                        refetch.error = &dummy_err;
                        if (mysql_stmt_fetch_column(stmt, &refetch, (unsigned int)i, 0) != 0) {
                            corm_free(v->v.blob.data);
                            v->v.blob.data = NULL;
                            corm_set_err_msg(db, "%s", mysql_stmt_error(stmt));
                            row_err = CORM_ERR_BACKEND;
                            break;
                        }
                    } else {
                        memcpy(v->v.blob.data, entry->res_buffers[i], (size_t)actual_len);
                    }
                    v->v.blob.len = (size_t)actual_len;
                    break;
                }
                case CORM_TEXT:
                case CORM_JSON:
                case CORM_DATETIME:
                default: {
                    char* str_val = NULL;
                    if (actual_len >= entry->res_buf_lens[i]) {
                        /* Re-fetch untruncated value using reported actual_len */
                        if (actual_len >= (unsigned long)SIZE_MAX) {
                            row_err = CORM_ERR_BOUNDS;
                            break;
                        }
                        str_val = (char*)corm_malloc((size_t)actual_len + 1);
                        if (!str_val) {
                            row_err = CORM_ERR_NOMEM;
                            break;
                        }
                        MYSQL_BIND     refetch = {0};
                        unsigned long  dummy_len = 0;
                        corm_my_bool_t dummy_null = 0;
                        corm_my_bool_t dummy_err = 0;
                        refetch.buffer_type = MYSQL_TYPE_STRING;
                        refetch.buffer = str_val;
                        refetch.buffer_length = actual_len + 1;
                        refetch.length = &dummy_len;
                        refetch.is_null = &dummy_null;
                        refetch.error = &dummy_err;
                        if (mysql_stmt_fetch_column(stmt, &refetch, (unsigned int)i, 0) != 0) {
                            corm_free(str_val);
                            corm_set_err_msg(db, "%s", mysql_stmt_error(stmt));
                            row_err = CORM_ERR_BACKEND;
                            break;
                        }
                        str_val[actual_len] = '\0';
                    } else {
                        entry->res_buffers[i][actual_len] = '\0';
                        str_val = corm_strdup(entry->res_buffers[i]);
                        if (!str_val) {
                            row_err = CORM_ERR_NOMEM;
                            break;
                        }
                    }
                    if (v->type == CORM_DATETIME) {
                        v->v.i = corm_datetime_from_iso(str_val, NULL);
                        corm_free(str_val);
                    } else {
                        if (v->type != CORM_TEXT && v->type != CORM_JSON) {
                            v->type = CORM_TEXT;
                        }
                        v->v.s = str_val;
                    }
                    break;
                }
                }
                if (row_err != CORM_OK) {
                    break;
                }
            }
            if (row_err != CORM_OK) {
                break;
            }
            r++;
        }

        if (row_err == CORM_OK && r < row_count && fetch_rc != MYSQL_NO_DATA) {
            corm_set_err_msg(db, "%s", mysql_stmt_error(stmt));
            row_err = CORM_ERR_BACKEND;
        }

        mysql_free_result(meta);
        mysql_stmt_free_result(stmt);
        mysql_stmt_reset(stmt);
        mysql_free_bind(bind, params, param_count);

        if (row_err != CORM_OK) {
            corm_result_release(res);
            return row_err;
        }
    } else {
        mysql_free_result(meta);
        mysql_stmt_free_result(stmt);
        mysql_stmt_reset(stmt);
        mysql_free_bind(bind, params, param_count);
    }

    *out = res;
    return CORM_OK;
}

static corm_err_t
corm_mysql_query(
    corm_t* db, const char* sql, corm_value_t* params, int param_count, corm_result_t** out)
{
    if (!db || !sql || !out) {
        return CORM_ERR_NULL;
    }
    if (param_count < 0) {
        return CORM_ERR_BOUNDS;
    }
    MYSQL* handle = (MYSQL*)db->conn;
    if (!handle) {
        return CORM_ERR_BACKEND;
    }

    if (param_count == 0 && !corm_find_next_placeholder(sql, CORM_BACKEND_MYSQL)) {
        if (mysql_query(handle, sql) != 0) {
            unsigned int myerr = mysql_errno(handle);
            db->os_errno = (int)myerr;
            corm_set_err_msg(db, "%s", mysql_error(handle));
            corm_set_err_sql(db, sql);
            return corm_map_mysql_err(myerr);
        }
        corm_err_t qerr = mysql_simple_query(db, handle, out);
        if (qerr != CORM_OK) {
            corm_set_err_sql(db, sql);
        }
        return qerr;
    }

    return mysql_stmt_query(db, handle, sql, params, param_count, out);
}

static corm_err_t
corm_mysql_begin(corm_t* db)
{
    return mysql_exec(db, "START TRANSACTION", NULL, 0);
}

static corm_err_t
corm_mysql_commit(corm_t* db)
{
    return mysql_exec(db, "COMMIT", NULL, 0);
}

static corm_err_t
corm_mysql_rollback(corm_t* db)
{
    return mysql_exec(db, "ROLLBACK", NULL, 0);
}

static size_t
mysql_escape(corm_t* db, char* dst, const char* src, size_t len)
{
    if (!src) {
        if (dst) {
            dst[0] = '\0';
        }
        return 0;
    }
    MYSQL* handle = db ? (MYSQL*)db->conn : NULL;
    if (!dst) {
        return (len > (SIZE_MAX - 1) / 2) ? 0 : (len * 2 + 1);
    }
    if (!handle) {
        dst[0] = '\0';
        return 0;
    }
    if (len == 0) {
        dst[0] = '\0';
        return 0;
    }
#if SIZE_MAX > ULONG_MAX
    if (len > (size_t)ULONG_MAX) {
        dst[0] = '\0';
        return 0;
    }
#endif
    unsigned long written = mysql_real_escape_string(handle, dst, src, (unsigned long)len);
    if (written == (unsigned long)-1) {
        dst[0] = '\0';
        return 0;
    }
    return (size_t)written;
}

static int64_t
mysql_last_id(corm_t* db)
{
    return db ? db->last_insert_id_val : 0;
}

static int
mysql_affected(corm_t* db)
{
    return db ? db->rows_affected_val : 0;
}

static corm_err_t
mysql_exec2(corm_t*       db,
            const char*   sql,
            corm_value_t* params,
            int           param_count,
            int64_t*      out_last_id,
            int*          out_affected)
{
    corm_err_t err = mysql_exec(db, sql, params, param_count);
    if (err == CORM_OK) {
        if (out_last_id != NULL) {
            *out_last_id = mysql_last_id(db);
        }
        if (out_affected != NULL) {
            *out_affected = mysql_affected(db);
        }
    }
    return err;
}

static corm_err_t
mysql_describe_table(corm_t* db, const char* table_name, corm_column_info_t** out, int* count)
{
    if (!db || !table_name || !out || !count) {
        return CORM_ERR_NULL;
    }
    MYSQL* handle = (MYSQL*)db->conn;
    if (!handle) {
        return CORM_ERR_BACKEND;
    }
    if (!corm_is_valid_identifier(table_name)) {
        corm_set_err_msg(db, "invalid table identifier");
        return CORM_ERR_TYPE;
    }

    char       escaped[256];
    corm_err_t eerr = corm_mysql_escape_ident(table_name, escaped, sizeof(escaped));
    if (eerr != CORM_OK) {
        corm_set_err_msg(db, "table name too long");
        return eerr;
    }

    char sql[512];
    int  sn = snprintf(sql, sizeof(sql), "SHOW COLUMNS FROM `%s`", escaped);
    if (sn < 0 || (size_t)sn >= sizeof(sql)) {
        return CORM_ERR_BOUNDS;
    }

    if (mysql_query(handle, sql) != 0) {
        corm_set_err_msg(db, "%s", mysql_error(handle));
        corm_set_err_sql(db, sql);
        return CORM_ERR_BACKEND;
    }

    MYSQL_RES* mysql_res = mysql_store_result(handle);
    if (!mysql_res) {
        if (mysql_field_count(handle) != 0 || mysql_errno(handle) != 0) {
            corm_set_err_msg(db, "%s", mysql_error(handle));
            corm_set_err_sql(db, sql);
            return CORM_ERR_BACKEND;
        }
        *out = NULL;
        *count = 0;
        return CORM_OK;
    }

    int n = 0, cap = 32;
    *out = (corm_column_info_t*)corm_calloc((size_t)cap, sizeof(corm_column_info_t));
    if (!*out) {
        mysql_free_result(mysql_res);
        return CORM_ERR_NOMEM;
    }

    MYSQL_ROW row;
    while ((row = mysql_fetch_row(mysql_res))) {
        if (n >= cap) {
            if (cap > INT_MAX / 2) {
                corm_column_info_free(*out, n);
                *out = NULL;
                mysql_free_result(mysql_res);
                return CORM_ERR_BOUNDS;
            }
            cap *= 2;
            corm_column_info_t* tmp =
                (corm_column_info_t*)corm_realloc(*out, (size_t)cap * sizeof(corm_column_info_t));
            if (!tmp) {
                corm_column_info_free(*out, n);
                *out = NULL;
                mysql_free_result(mysql_res);
                return CORM_ERR_NOMEM;
            }
            *out = tmp;
        }
        corm_column_info_t* col = &(*out)[n++];
        col->name = row[0] ? corm_strdup(row[0]) : NULL;
        col->type_name = row[1] ? corm_strdup(row[1]) : NULL;
        col->not_null = (row[2] && strcmp(row[2], "YES") != 0) ? 1 : 0;
        col->is_pk = (row[3] && strcmp(row[3], "PRI") == 0) ? 1 : 0;
        col->default_value = row[4] ? corm_strdup(row[4]) : NULL;
        if ((row[0] && !col->name) || (row[1] && !col->type_name) ||
            (row[4] && !col->default_value)) {
            corm_column_info_free(*out, n);
            *out = NULL;
            mysql_free_result(mysql_res);
            return CORM_ERR_NOMEM;
        }
    }
    if (mysql_errno(handle) != 0) {
        corm_set_err_msg(db, "%s", mysql_error(handle));
        corm_set_err_sql(db, sql);
        corm_column_info_free(*out, n);
        *out = NULL;
        mysql_free_result(mysql_res);
        return CORM_ERR_BACKEND;
    }

    mysql_free_result(mysql_res);
    *count = n;
    return CORM_OK;
}

static void
mysql_idx_rows_free(mysql_idx_row_t* rows, int count)
{
    if (!rows) {
        return;
    }
    for (int i = 0; i < count; i++) {
        corm_free(rows[i].key_name);
        corm_free(rows[i].col_name);
    }
    corm_free(rows);
}

static int
mysql_cmp_idx_row(const void* a, const void* b)
{
    const mysql_idx_row_t* ra = (const mysql_idx_row_t*)a;
    const mysql_idx_row_t* rb = (const mysql_idx_row_t*)b;
    const char*            na = ra->key_name ? ra->key_name : "";
    const char*            nb = rb->key_name ? rb->key_name : "";
    int                    c = strcmp(na, nb);
    if (c != 0) {
        return c;
    }
    if (ra->seq != rb->seq) {
        return (ra->seq < rb->seq) ? -1 : 1;
    }
    const char* ca = ra->col_name ? ra->col_name : "";
    const char* cb = rb->col_name ? rb->col_name : "";
    return strcmp(ca, cb);
}

static corm_err_t
mysql_describe_indexes(corm_t* db, const char* table_name, corm_index_info_t** out, int* count)
{
    if (!db || !table_name || !out || !count) {
        return CORM_ERR_NULL;
    }
    *out = NULL;
    *count = 0;

    MYSQL* handle = (MYSQL*)db->conn;
    if (!handle) {
        return CORM_ERR_BACKEND;
    }
    if (!corm_is_valid_identifier(table_name)) {
        corm_set_err_msg(db, "invalid table identifier");
        return CORM_ERR_TYPE;
    }

    char       escaped[256];
    corm_err_t eerr = corm_mysql_escape_ident(table_name, escaped, sizeof(escaped));
    if (eerr != CORM_OK) {
        corm_set_err_msg(db, "table name too long");
        return eerr;
    }

    char sql[512];
    int  sn = snprintf(sql, sizeof(sql), "SHOW INDEX FROM `%s`", escaped);
    if (sn < 0 || (size_t)sn >= sizeof(sql)) {
        return CORM_ERR_BOUNDS;
    }

    if (mysql_query(handle, sql) != 0) {
        corm_set_err_msg(db, "%s", mysql_error(handle));
        corm_set_err_sql(db, sql);
        return CORM_ERR_BACKEND;
    }

    MYSQL_RES* mysql_res = mysql_store_result(handle);
    if (!mysql_res) {
        if (mysql_field_count(handle) != 0 || mysql_errno(handle) != 0) {
            corm_set_err_msg(db, "%s", mysql_error(handle));
            corm_set_err_sql(db, sql);
            return CORM_ERR_BACKEND;
        }
        return CORM_OK;
    }

    if (mysql_num_fields(mysql_res) < 5) {
        mysql_free_result(mysql_res);
        return CORM_ERR_BACKEND;
    }

    int              row_cap = 32;
    int              row_cnt = 0;
    mysql_idx_row_t* rows = (mysql_idx_row_t*)corm_calloc((size_t)row_cap, sizeof(mysql_idx_row_t));
    if (!rows) {
        mysql_free_result(mysql_res);
        return CORM_ERR_NOMEM;
    }

    /* SHOW INDEX columns: 0=Table, 1=Non_unique, 2=Key_name, 3=Seq_in_index, 4=Column_name */
    MYSQL_ROW row;
    while ((row = mysql_fetch_row(mysql_res))) {
        if (row_cnt >= row_cap) {
            if (row_cap > INT_MAX / 2) {
                mysql_idx_rows_free(rows, row_cnt);
                mysql_free_result(mysql_res);
                return CORM_ERR_BOUNDS;
            }
            row_cap *= 2;
            mysql_idx_row_t* tmp =
                (mysql_idx_row_t*)corm_realloc(rows, (size_t)row_cap * sizeof(mysql_idx_row_t));
            if (!tmp) {
                mysql_idx_rows_free(rows, row_cnt);
                mysql_free_result(mysql_res);
                return CORM_ERR_NOMEM;
            }
            rows = tmp;
        }

        mysql_idx_row_t* r = &rows[row_cnt++];
        memset(r, 0, sizeof(*r));
        r->key_name = corm_strdup(row[2] ? row[2] : "");
        r->col_name = (row[4] && row[4][0]) ? corm_strdup(row[4]) : NULL;
        r->seq = row[3] ? atoi(row[3]) : 0;
        r->unique = (row[1] && strcmp(row[1], "0") == 0) ? 1 : 0;
        if (!r->key_name || ((row[4] && row[4][0]) && !r->col_name)) {
            mysql_idx_rows_free(rows, row_cnt);
            mysql_free_result(mysql_res);
            return CORM_ERR_NOMEM;
        }
    }
    if (mysql_errno(handle) != 0) {
        corm_set_err_msg(db, "%s", mysql_error(handle));
        corm_set_err_sql(db, sql);
        mysql_idx_rows_free(rows, row_cnt);
        mysql_free_result(mysql_res);
        return CORM_ERR_BACKEND;
    }
    mysql_free_result(mysql_res);

    if (row_cnt == 0) {
        mysql_idx_rows_free(rows, row_cnt);
        return CORM_OK;
    }

    if (row_cnt > 1) {
        qsort(rows, (size_t)row_cnt, sizeof(mysql_idx_row_t), mysql_cmp_idx_row);
    }

    int unique_cnt = 0;
    for (int i = 0; i < row_cnt; i++) {
        if (i == 0 || strcmp(rows[i].key_name, rows[i - 1].key_name) != 0) {
            unique_cnt++;
        }
    }

    corm_index_info_t* infos =
        (corm_index_info_t*)corm_calloc((size_t)unique_cnt, sizeof(corm_index_info_t));
    if (!infos) {
        mysql_idx_rows_free(rows, row_cnt);
        return CORM_ERR_NOMEM;
    }

    int cur = -1;
    for (int i = 0; i < row_cnt; i++) {
        if (i == 0 || strcmp(rows[i].key_name, rows[i - 1].key_name) != 0) {
            cur++;
            infos[cur].name = corm_strdup(rows[i].key_name);
            if (!infos[cur].name) {
                corm_index_info_free(infos, cur + 1);
                mysql_idx_rows_free(rows, row_cnt);
                return CORM_ERR_NOMEM;
            }
            infos[cur].unique = rows[i].unique;
        }
        corm_err_t aerr = corm_index_info_add_column(&infos[cur], rows[i].col_name);
        if (aerr != CORM_OK) {
            corm_index_info_free(infos, cur + 1);
            mysql_idx_rows_free(rows, row_cnt);
            return aerr;
        }
    }

    mysql_idx_rows_free(rows, row_cnt);
    *out = infos;
    *count = unique_cnt;
    return CORM_OK;
}

static corm_err_t
mysql_advisory_lock(corm_t* db, int64_t lock_id)
{
    char buf[128];
    snprintf(buf, sizeof(buf), "SELECT GET_LOCK('corm_lock_%" PRId64 "', 30)", lock_id);
    corm_result_t* res = NULL;
    corm_err_t     err = corm_mysql_query(db, buf, NULL, 0, &res);
    if (err != CORM_OK) {
        corm_result_release(res);
        return err;
    }
    bool ok = (res && res->row_count > 0 && !corm_result_is_null(res, 0, 0) &&
               corm_result_int(res, 0, 0) == 1);
    corm_result_release(res);
    return ok ? CORM_OK : CORM_ERR_LOCK;
}

static corm_err_t
mysql_advisory_unlock(corm_t* db, int64_t lock_id)
{
    char buf[128];
    snprintf(buf, sizeof(buf), "SELECT RELEASE_LOCK('corm_lock_%" PRId64 "')", lock_id);
    corm_result_t* res = NULL;
    corm_err_t     err = corm_mysql_query(db, buf, NULL, 0, &res);
    if (err != CORM_OK) {
        corm_result_release(res);
        return err;
    }
    bool ok = (res && res->row_count > 0 && !corm_result_is_null(res, 0, 0) &&
               corm_result_int(res, 0, 0) == 1);
    corm_result_release(res);
    return ok ? CORM_OK : CORM_ERR_LOCK;
}

static corm_err_t
mysql_create_index(
    corm_t* db, const char* table, const char* column, const char* name, unsigned int flags)
{
    if (!db || !db->conn || !table || !column) {
        return CORM_ERR_NULL;
    }
    if (!corm_is_simple_identifier(table) || !corm_is_simple_identifier(column)) {
        return CORM_ERR_TYPE;
    }
    if (name && !corm_is_simple_identifier(name)) {
        return CORM_ERR_TYPE;
    }

    char name_buf[256];
    if (!name) {
        const char* prefix = (flags & CORM_FLAG_UNIQUE) ? "uidx" : "idx";
        int         n = snprintf(name_buf, sizeof(name_buf), "%s_%s_%s", prefix, table, column);
        if (n < 0 || (size_t)n >= sizeof(name_buf)) {
            return CORM_ERR_BOUNDS;
        }
        name = name_buf;
    }

    /* Idempotent CREATE INDEX check because MySQL lacks CREATE INDEX IF NOT EXISTS. */
    corm_value_t check_params[2] = {
        {.type = CORM_STRING, .is_null = false, .v.s = (char*)table},
        {.type = CORM_STRING, .is_null = false, .v.s = (char*)name },
    };
    corm_result_t* exists_res = NULL;
    corm_err_t     qerr =
        corm_mysql_query(db,
                         "SELECT 1 FROM information_schema.STATISTICS "
                         "WHERE TABLE_SCHEMA = DATABASE() AND TABLE_NAME = ? AND INDEX_NAME = ? "
                         "LIMIT 1",
                         check_params,
                         2,
                         &exists_res);
    if (qerr != CORM_OK) {
        corm_result_release(exists_res);
        return qerr;
    }
    if (exists_res && exists_res->row_count > 0) {
        corm_result_release(exists_res);
        return CORM_OK;
    }
    corm_result_release(exists_res);

    const char*   unique_str = (flags & CORM_FLAG_UNIQUE) ? "UNIQUE " : "";
    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    corm_err_t sb_err = corm_strbuf_appendf(&sql, "CREATE %sINDEX ", unique_str);
    if (sb_err == CORM_OK) {
        sb_err = corm_append_quoted_ident(&sql, CORM_BACKEND_MYSQL, name);
    }
    if (sb_err == CORM_OK) {
        sb_err = corm_strbuf_append(&sql, " ON ");
    }
    if (sb_err == CORM_OK) {
        sb_err = corm_append_quoted_ident(&sql, CORM_BACKEND_MYSQL, table);
    }
    if (sb_err == CORM_OK) {
        sb_err = corm_strbuf_append(&sql, "(");
    }
    if (sb_err == CORM_OK) {
        sb_err = corm_append_quoted_ident(&sql, CORM_BACKEND_MYSQL, column);
    }
    if (sb_err == CORM_OK) {
        sb_err = corm_strbuf_append(&sql, ")");
    }
    if (sb_err != CORM_OK) {
        corm_strbuf_free(&sql);
        return sb_err;
    }

    corm_err_t err = mysql_exec(db, corm_strbuf_cstr(&sql), NULL, 0);
    corm_strbuf_free(&sql);
    return err;
}

static corm_err_t
mysql_drop_index(corm_t* db, const char* table, const char* name)
{
    if (!db || !db->conn || !name) {
        return CORM_ERR_NULL;
    }
    if (!corm_is_simple_identifier(name) || (table && !corm_is_simple_identifier(table))) {
        return CORM_ERR_TYPE;
    }

    char*       tbl_copy = NULL;
    const char* target_tbl = table;
    if (!target_tbl) {
        corm_value_t   param = {.type = CORM_STRING, .is_null = false, .v.s = (char*)name};
        corm_result_t* res = NULL;
        corm_err_t     qerr =
            corm_mysql_query(db,
                             "SELECT TABLE_NAME FROM information_schema.STATISTICS "
                             "WHERE TABLE_SCHEMA = DATABASE() AND INDEX_NAME = ? LIMIT 1",
                             &param,
                             1,
                             &res);
        if (qerr != CORM_OK) {
            corm_result_release(res);
            return qerr;
        }
        if (!res || res->row_count == 0) {
            corm_result_release(res);
            return CORM_ERR_NOTFOUND;
        }
        const char* tbl_s = corm_result_string(res, 0, 0);
        tbl_copy = tbl_s ? corm_strdup(tbl_s) : NULL;
        corm_result_release(res);
        if (!tbl_copy) {
            return CORM_ERR_NOMEM;
        }
        if (!corm_is_simple_identifier(tbl_copy)) {
            corm_free(tbl_copy);
            return CORM_ERR_TYPE;
        }
        target_tbl = tbl_copy;
    }

    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    corm_err_t sb_err = corm_strbuf_append(&sql, "DROP INDEX ");
    if (sb_err == CORM_OK) {
        sb_err = corm_append_quoted_ident(&sql, CORM_BACKEND_MYSQL, name);
    }
    if (sb_err == CORM_OK) {
        sb_err = corm_strbuf_append(&sql, " ON ");
    }
    if (sb_err == CORM_OK) {
        sb_err = corm_append_quoted_ident(&sql, CORM_BACKEND_MYSQL, target_tbl);
    }
    corm_free(tbl_copy);
    if (sb_err != CORM_OK) {
        corm_strbuf_free(&sql);
        return sb_err;
    }

    corm_err_t err = mysql_exec(db, corm_strbuf_cstr(&sql), NULL, 0);
    corm_strbuf_free(&sql);
    if (err != CORM_OK && db->os_errno == 1091) { /* ER_CANT_DROP_FIELD_OR_KEY */
        return CORM_ERR_NOTFOUND;
    }
    return err;
}

static corm_backend_t mysql_backend = {
    .name = "mysql",
    .type = CORM_BACKEND_MYSQL,
    .open = mysql_open,
    .close = corm_mysql_close,
    .ping = corm_mysql_ping,
    .exec = mysql_exec,
    .query = corm_mysql_query,
    .begin = corm_mysql_begin,
    .commit = corm_mysql_commit,
    .rollback = corm_mysql_rollback,
    .escape_string = mysql_escape,
    .last_insert_id = mysql_last_id,
    .rows_affected = mysql_affected,
    .describe_table = mysql_describe_table,
    .describe_indexes = mysql_describe_indexes,
    .advisory_lock = mysql_advisory_lock,
    .advisory_unlock = mysql_advisory_unlock,
    .exec2 = mysql_exec2,
    .create_index = mysql_create_index,
    .drop_index = mysql_drop_index,
    /* MySQL KILL QUERY requires a secondary control connection, which would force
     * retaining plaintext credentials instead of scrubbing them via corm_secure_zero().
     * Long-running queries rely on MYSQL_OPT_READ_TIMEOUT / server MAX_EXECUTION_TIME. */
    .interrupt = NULL,
};

__attribute__((constructor)) static void
mysql_register(void)
{
    corm_register_backend(CORM_BACKEND_MYSQL, &mysql_backend);
}

corm_err_t
corm_register_mysql_backend(void)
{
    return corm_register_backend(CORM_BACKEND_MYSQL, &mysql_backend);
}

#else  /* CORM_HAVE_MYSQL */

static corm_backend_t mysql_stub_backend = {
    .name = "mysql (unavailable)",
    .type = CORM_BACKEND_MYSQL,
};

__attribute__((constructor)) static void
mysql_stub_register(void)
{
    corm_register_backend(CORM_BACKEND_MYSQL, &mysql_stub_backend);
}

corm_err_t
corm_register_mysql_backend(void)
{
    return corm_register_backend(CORM_BACKEND_MYSQL, &mysql_stub_backend);
}

#endif /* CORM_HAVE_MYSQL */
