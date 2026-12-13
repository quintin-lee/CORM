/**
 * @file oracle.c
 * @brief Oracle Database backend driver via ODPI-C (connection, tx, introspection, advisory locks).
 */
#include "backend/oracle/oracle_internal.h"
#include "corm/corm.h"
#include "internal/corm_internal.h"

#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef CORM_HAVE_ORACLE

/* ── Process-wide ODPI-C Context ── */

static pthread_mutex_t g_oracle_ctx_mutex = PTHREAD_MUTEX_INITIALIZER;
static dpiContext*     g_oracle_ctx = NULL;

static corm_err_t
oracle_get_context(corm_t* db, dpiContext** out_ctx)
{
    pthread_mutex_lock(&g_oracle_ctx_mutex);
    if (!g_oracle_ctx) {
        dpiContextCreateParams params;
        memset(&params, 0, sizeof(params));
        params.defaultDriverName = "CORM";
        dpiErrorInfo ei;
        memset(&ei, 0, sizeof(ei));
        if (dpiContext_createWithParams(
                DPI_MAJOR_VERSION, DPI_MINOR_VERSION, &params, &g_oracle_ctx, &ei) != DPI_SUCCESS) {
            pthread_mutex_unlock(&g_oracle_ctx_mutex);
            if (db) {
                corm_set_error(db,
                               CORM_ERR_DRIVER,
                               "Oracle ODPI-C context init failed: %.*s",
                               (int)ei.messageLength,
                               ei.message ? ei.message : "unknown error");
            }
            return CORM_ERR_DRIVER;
        }
    }
    *out_ctx = g_oracle_ctx;
    pthread_mutex_unlock(&g_oracle_ctx_mutex);
    return CORM_OK;
}

/* ── Connection Lifecycle ── */

static corm_err_t
oracle_open(corm_t* db, const char* dsn)
{
    if (!db || !dsn) {
        return CORM_ERR_NULL;
    }

    corm_oracle_dsn_t parsed;
    char              err_buf[256] = {0};
    corm_err_t        err = corm_oracle_parse_dsn(dsn, &parsed, err_buf, sizeof(err_buf));
    if (err != CORM_OK) {
        corm_set_error(db, err, "%s", err_buf[0] ? err_buf : "Invalid Oracle DSN");
        return err;
    }

    char connect_str[1024];
    err = corm_oracle_build_connect_str(&parsed, connect_str, sizeof(connect_str));
    if (err != CORM_OK) {
        corm_secure_zero(&parsed, sizeof(parsed));
        corm_set_error(db, err, "Failed to build Oracle connect string");
        return err;
    }

    dpiContext* ctx = NULL;
    err = oracle_get_context(db, &ctx);
    if (err != CORM_OK) {
        corm_secure_zero(&parsed, sizeof(parsed));
        return err;
    }

    dpiCommonCreateParams common_params;
    dpiConnCreateParams   conn_params;
    if (dpiContext_initCommonCreateParams(ctx, &common_params) != DPI_SUCCESS ||
        dpiContext_initConnCreateParams(ctx, &conn_params) != DPI_SUCCESS) {
        corm_secure_zero(&parsed, sizeof(parsed));
        return corm_oracle_set_dpi_error(db, ctx, "Oracle initCreateParams failed");
    }
    common_params.encoding = parsed.encoding[0] ? parsed.encoding : "UTF-8";
    common_params.nencoding = common_params.encoding;
    if (db->config.stmt_cache_size < 0) {
        common_params.stmtCacheSize = 0;
    } else if (db->config.stmt_cache_size > 0) {
        common_params.stmtCacheSize = (uint32_t)db->config.stmt_cache_size;
    } else {
        common_params.stmtCacheSize = parsed.stmt_cache_size;
    }
    if (parsed.edition[0]) {
        common_params.edition = parsed.edition;
        common_params.editionLength = (uint32_t)strlen(parsed.edition);
    }

    dpiConn* conn = NULL;
    int      rc = dpiConn_create(ctx,
                            parsed.user[0] ? parsed.user : NULL,
                            (uint32_t)strlen(parsed.user),
                            parsed.pass[0] ? parsed.pass : NULL,
                            (uint32_t)strlen(parsed.pass),
                            connect_str,
                            (uint32_t)strlen(connect_str),
                            &common_params,
                            &conn_params,
                            &conn);
    corm_secure_zero(&parsed, sizeof(parsed));
    if (rc != DPI_SUCCESS || !conn) {
        return corm_oracle_set_dpi_error(db, ctx, "Oracle connection failed");
    }

    if (db->config.timeout_ms > 0) {
        (void)dpiConn_setCallTimeout(conn, (uint32_t)db->config.timeout_ms);
    }

    corm_oracle_conn_t* oconn = (corm_oracle_conn_t*)corm_calloc(1, sizeof(corm_oracle_conn_t));
    if (!oconn) {
        (void)dpiConn_close(conn, DPI_MODE_CONN_CLOSE_DEFAULT, NULL, 0);
        dpiConn_release(conn);
        return CORM_ERR_NOMEM;
    }
    oconn->ctx = ctx;
    oconn->conn = conn;
    oconn->in_tx = false;
    db->conn = oconn;
    return CORM_OK;
}

static corm_err_t
oracle_close(corm_t* db)
{
    if (!db || !db->conn) {
        return CORM_OK;
    }
    corm_oracle_conn_t* oconn = (corm_oracle_conn_t*)db->conn;
    if (oconn->conn) {
        (void)dpiConn_close(oconn->conn, DPI_MODE_CONN_CLOSE_DEFAULT, NULL, 0);
        dpiConn_release(oconn->conn);
        oconn->conn = NULL;
    }
    corm_free(oconn);
    db->conn = NULL;
    return CORM_OK;
}

static corm_err_t
oracle_ping(corm_t* db)
{
    if (!db || !db->conn) {
        return CORM_ERR_BACKEND;
    }
    corm_oracle_conn_t* oconn = (corm_oracle_conn_t*)db->conn;
    if (!oconn->conn) {
        return CORM_ERR_BACKEND;
    }
    if (dpiConn_ping(oconn->conn) != DPI_SUCCESS) {
        return corm_oracle_set_dpi_error(db, oconn->ctx, "Oracle ping failed");
    }
    return CORM_OK;
}

/* ── Transactions & Interruption ── */

static corm_err_t
oracle_begin(corm_t* db)
{
    if (!db || !db->conn) {
        return CORM_ERR_BACKEND;
    }
    corm_oracle_conn_t* oconn = (corm_oracle_conn_t*)db->conn;
    oconn->in_tx = true;
    return CORM_OK;
}

static corm_err_t
oracle_commit(corm_t* db)
{
    if (!db || !db->conn) {
        return CORM_ERR_BACKEND;
    }
    corm_oracle_conn_t* oconn = (corm_oracle_conn_t*)db->conn;
    int                 rc = dpiConn_commit(oconn->conn);
    oconn->in_tx = false;
    if (rc != DPI_SUCCESS) {
        return corm_oracle_set_dpi_error(db, oconn->ctx, "Oracle commit failed");
    }
    return CORM_OK;
}

static corm_err_t
oracle_rollback(corm_t* db)
{
    if (!db || !db->conn) {
        return CORM_ERR_BACKEND;
    }
    corm_oracle_conn_t* oconn = (corm_oracle_conn_t*)db->conn;
    int                 rc = dpiConn_rollback(oconn->conn);
    oconn->in_tx = false;
    if (rc != DPI_SUCCESS) {
        return corm_oracle_set_dpi_error(db, oconn->ctx, "Oracle rollback failed");
    }
    return CORM_OK;
}

static void
oracle_interrupt(corm_t* db)
{
    if (!db || !db->conn) {
        return;
    }
    corm_oracle_conn_t* oconn = (corm_oracle_conn_t*)db->conn;
    if (oconn->conn) {
        (void)dpiConn_breakExecution(oconn->conn);
    }
}

/* ── Utility, Attribution & Introspection ── */

static size_t
oracle_escape(corm_t* db, char* dst, const char* src, size_t len)
{
    (void)db;
    if (!src) {
        if (dst) {
            dst[0] = '\0';
        }
        return 0;
    }
    size_t extra = 0;
    for (size_t i = 0; i < len; i++) {
        if (src[i] == '\'') {
            extra++;
        }
    }
    if (!dst) {
        if (len > SIZE_MAX - extra - 1) {
            return 0;
        }
        return len + extra + 1;
    }
    size_t j = 0;
    for (size_t i = 0; i < len; i++) {
        if (src[i] == '\'') {
            dst[j++] = '\'';
        }
        dst[j++] = src[i];
    }
    dst[j] = '\0';
    return j;
}

static int64_t
oracle_last_id(corm_t* db)
{
    return db ? db->last_insert_id_val : 0;
}

static int
oracle_affected(corm_t* db)
{
    return db ? db->rows_affected_val : 0;
}

static corm_err_t
oracle_exec2(corm_t*       db,
             const char*   sql,
             corm_value_t* params,
             int           param_count,
             int64_t*      out_last_id,
             int*          out_affected)
{
    corm_err_t err = corm_oracle_exec(db, sql, params, param_count);
    if (err == CORM_OK) {
        if (out_last_id) {
            *out_last_id = oracle_last_id(db);
        }
        if (out_affected) {
            *out_affected = oracle_affected(db);
        }
    }
    return err;
}

static corm_err_t
oracle_describe_table_query(corm_t* db, const char* table_name, corm_result_t** out_res)
{
    const char* sql = "SELECT c.column_name, c.data_type, c.nullable, "
                      "  CASE WHEN pk.column_name IS NOT NULL THEN 1 ELSE 0 END AS is_pk, "
                      "  c.data_default "
                      "FROM user_tab_columns c "
                      "LEFT JOIN ("
                      "  SELECT cc.column_name "
                      "  FROM user_constraints uc "
                      "  JOIN user_cons_columns cc ON uc.constraint_name = cc.constraint_name "
                      "  WHERE uc.table_name = :1 AND uc.constraint_type = 'P'"
                      ") pk ON c.column_name = pk.column_name "
                      "WHERE c.table_name = :2 "
                      "ORDER BY c.column_id";

    corm_value_t params[2] = {
        {.type = CORM_STRING, .is_null = false, .v.s = (char*)table_name},
        {.type = CORM_STRING, .is_null = false, .v.s = (char*)table_name},
    };
    return corm_oracle_query(db, sql, params, 2, out_res);
}

static corm_err_t
oracle_describe_table(corm_t* db, const char* table_name, corm_column_info_t** out, int* count)
{
    if (!db || !table_name || !out || !count) {
        return CORM_ERR_NULL;
    }
    *out = NULL;
    *count = 0;

    corm_result_t* res = NULL;
    corm_err_t     err = oracle_describe_table_query(db, table_name, &res);
    if (err != CORM_OK) {
        return err;
    }
    if (!res || res->row_count == 0) {
        corm_result_release(res);
        res = NULL;
        char upper[128];
        if (strlen(table_name) < sizeof(upper)) {
            bool changed = false;
            for (size_t i = 0; table_name[i]; i++) {
                unsigned char ch = (unsigned char)table_name[i];
                if (ch >= 'a' && ch <= 'z') {
                    upper[i] = (char)(ch - ('a' - 'A'));
                    changed = true;
                } else {
                    upper[i] = (char)ch;
                }
            }
            upper[strlen(table_name)] = '\0';
            if (changed) {
                err = oracle_describe_table_query(db, upper, &res);
                if (err != CORM_OK) {
                    return err;
                }
            }
        }
    }
    if (!res || res->row_count == 0) {
        corm_result_release(res);
        return CORM_OK;
    }

    int                 n = res->row_count;
    corm_column_info_t* cols = (corm_column_info_t*)corm_calloc((size_t)n, sizeof(*cols));
    if (!cols) {
        corm_result_release(res);
        return CORM_ERR_NOMEM;
    }
    for (int i = 0; i < n; i++) {
        const char* cname = corm_result_string(res, i, 0);
        const char* dtype = corm_result_string(res, i, 1);
        const char* nullable = corm_result_string(res, i, 2);
        const char* def = corm_result_string(res, i, 4);
        cols[i].name = cname ? corm_strdup(cname) : NULL;
        cols[i].type_name = dtype ? corm_strdup(dtype) : NULL;
        cols[i].default_value = (def && def[0]) ? corm_strdup(def) : NULL;
        cols[i].not_null = (nullable && nullable[0] == 'N');
        cols[i].is_pk = (corm_result_int(res, i, 3) != 0);
        if ((cname && !cols[i].name) || (dtype && !cols[i].type_name) ||
            (def && def[0] && !cols[i].default_value)) {
            corm_column_info_free(cols, n);
            corm_result_release(res);
            return CORM_ERR_NOMEM;
        }
    }
    corm_result_release(res);
    *out = cols;
    *count = n;
    return CORM_OK;
}

static corm_err_t
oracle_describe_indexes(corm_t* db, const char* table_name, corm_index_info_t** out, int* count)
{
    if (!db || !table_name || !out || !count) {
        return CORM_ERR_NULL;
    }
    *out = NULL;
    *count = 0;

    const char* sql = "SELECT i.index_name, i.uniqueness, ic.column_name "
                      "FROM user_indexes i "
                      "JOIN user_ind_columns ic ON i.index_name = ic.index_name "
                      "WHERE i.table_name = :1 "
                      "ORDER BY i.index_name, ic.column_position";

    corm_value_t   param = {.type = CORM_STRING, .is_null = false, .v.s = (char*)table_name};
    corm_result_t* res = NULL;
    corm_err_t     err = corm_oracle_query(db, sql, &param, 1, &res);
    if (err != CORM_OK) {
        return err;
    }
    if (!res || res->row_count == 0) {
        corm_result_release(res);
        return CORM_OK;
    }

    corm_index_info_t* infos = NULL;
    int                info_cnt = 0;
    for (int r = 0; r < res->row_count; r++) {
        const char* iname = corm_result_string(res, r, 0);
        const char* uniq = corm_result_string(res, r, 1);
        const char* cname = corm_result_string(res, r, 2);
        if (!iname || !cname) {
            continue;
        }
        int idx = -1;
        for (int k = 0; k < info_cnt; k++) {
            if (infos[k].name && strcmp(infos[k].name, iname) == 0) {
                idx = k;
                break;
            }
        }
        if (idx < 0) {
            corm_index_info_t* grown = (corm_index_info_t*)corm_realloc(
                infos, (size_t)(info_cnt + 1) * sizeof(corm_index_info_t));
            if (!grown) {
                err = CORM_ERR_NOMEM;
                goto cleanup;
            }
            infos = grown;
            memset(&infos[info_cnt], 0, sizeof(corm_index_info_t));
            infos[info_cnt].name = corm_strdup(iname);
            if (!infos[info_cnt].name) {
                err = CORM_ERR_NOMEM;
                goto cleanup;
            }
            infos[info_cnt].unique = (uniq && strcmp(uniq, "UNIQUE") == 0);
            idx = info_cnt++;
        }
        err = corm_index_info_add_column(&infos[idx], cname);
        if (err != CORM_OK) {
            goto cleanup;
        }
    }
    corm_result_release(res);
    *out = infos;
    *count = info_cnt;
    return CORM_OK;

cleanup:
    corm_index_info_free(infos, info_cnt);
    corm_result_release(res);
    return err;
}

/* ── Distributed Advisory Locks via DBMS_LOCK ── */

static corm_err_t
oracle_advisory_lock(corm_t* db, int64_t lock_id)
{
    if (!db) {
        return CORM_ERR_NULL;
    }
    char lock_name[64];
    snprintf(lock_name, sizeof(lock_name), "corm_lock_%lld", (long long)lock_id);
    const char* plsql =
        "DECLARE "
        "  l_handle VARCHAR2(128); "
        "  l_res    INTEGER; "
        "  PROCEDURE alloc_handle(p_name IN VARCHAR2, p_h OUT VARCHAR2) IS "
        "    PRAGMA AUTONOMOUS_TRANSACTION; "
        "  BEGIN "
        "    DBMS_LOCK.ALLOCATE_UNIQUE(p_name, p_h); "
        "  END; "
        "BEGIN "
        "  alloc_handle(:1, l_handle); "
        "  l_res := DBMS_LOCK.REQUEST(l_handle, DBMS_LOCK.X_MODE, 30, FALSE); "
        "  IF l_res NOT IN (0, 4) THEN "
        "    RAISE_APPLICATION_ERROR(-20901, 'CORM advisory lock failed: ' || l_res); "
        "  END IF; "
        "END;";
    corm_value_t param = {.type = CORM_STRING, .is_null = false, .v.s = lock_name};
    corm_err_t   err = corm_oracle_exec(db, plsql, &param, 1);
    return (err == CORM_OK) ? CORM_OK : CORM_ERR_LOCK;
}

static corm_err_t
oracle_advisory_unlock(corm_t* db, int64_t lock_id)
{
    if (!db) {
        return CORM_ERR_NULL;
    }
    char lock_name[64];
    snprintf(lock_name, sizeof(lock_name), "corm_lock_%lld", (long long)lock_id);
    const char* plsql =
        "DECLARE "
        "  l_handle VARCHAR2(128); "
        "  l_res    INTEGER; "
        "  PROCEDURE alloc_handle(p_name IN VARCHAR2, p_h OUT VARCHAR2) IS "
        "    PRAGMA AUTONOMOUS_TRANSACTION; "
        "  BEGIN "
        "    DBMS_LOCK.ALLOCATE_UNIQUE(p_name, p_h); "
        "  END; "
        "BEGIN "
        "  alloc_handle(:1, l_handle); "
        "  l_res := DBMS_LOCK.RELEASE(l_handle); "
        "  IF l_res <> 0 THEN "
        "    RAISE_APPLICATION_ERROR(-20902, 'CORM advisory unlock failed: ' || l_res); "
        "  END IF; "
        "END;";
    corm_value_t param = {.type = CORM_STRING, .is_null = false, .v.s = lock_name};
    corm_err_t   err = corm_oracle_exec(db, plsql, &param, 1);
    return (err == CORM_OK) ? CORM_OK : CORM_ERR_LOCK;
}

static corm_err_t
oracle_create_index(
    corm_t* db, const char* table, const char* column, const char* name, unsigned int flags)
{
    if (!db || !table || !column || !name) {
        return CORM_ERR_NULL;
    }
    if (!corm_is_valid_identifier(table) || !corm_is_valid_identifier(column) ||
        !corm_is_simple_identifier(name)) {
        corm_set_error(db, CORM_ERR_TYPE, "Invalid identifier in oracle_create_index");
        return CORM_ERR_TYPE;
    }
    char sql[512];
    int  n = snprintf(sql,
                     sizeof(sql),
                     "CREATE %sINDEX \"%s\" ON \"%s\" (\"%s\")",
                     (flags & CORM_FLAG_UNIQUE) ? "UNIQUE " : "",
                     name,
                     table,
                     column);
    if (n < 0 || (size_t)n >= sizeof(sql)) {
        return CORM_ERR_BOUNDS;
    }
    corm_err_t err = corm_oracle_exec(db, sql, NULL, 0);
    if (err != CORM_OK && (db->os_errno == 955 || db->os_errno == 1408)) {
        corm_ctx_free(db, db->err_msg);
        db->err_msg = NULL;
        db->last_error_sql = NULL;
        db->last_err = CORM_OK;
        db->os_errno = 0;
        return CORM_OK;
    }
    return err;
}

static corm_err_t
oracle_drop_index(corm_t* db, const char* table, const char* name)
{
    (void)table;
    if (!db || !name) {
        return CORM_ERR_NULL;
    }
    if (!corm_is_simple_identifier(name)) {
        corm_set_error(db, CORM_ERR_TYPE, "Invalid index identifier in oracle_drop_index");
        return CORM_ERR_TYPE;
    }
    char sql[256];
    int  n = snprintf(sql, sizeof(sql), "DROP INDEX \"%s\"", name);
    if (n < 0 || (size_t)n >= sizeof(sql)) {
        return CORM_ERR_BOUNDS;
    }
    return corm_oracle_exec(db, sql, NULL, 0);
}

/* ── Backend Registration ── */

static corm_backend_t oracle_backend = {
    CORM_BACKEND_HEADER,
    .name = "oracle",
    .type = CORM_BACKEND_ORACLE,
    .open = oracle_open,
    .close = oracle_close,
    .ping = oracle_ping,
    .exec = corm_oracle_exec,
    .query = corm_oracle_query,
    .begin = oracle_begin,
    .commit = oracle_commit,
    .rollback = oracle_rollback,
    .escape_string = oracle_escape,
    .last_insert_id = oracle_last_id,
    .rows_affected = oracle_affected,
    .describe_table = oracle_describe_table,
    .describe_indexes = oracle_describe_indexes,
    .advisory_lock = oracle_advisory_lock,
    .advisory_unlock = oracle_advisory_unlock,
    .exec2 = oracle_exec2,
    .create_index = oracle_create_index,
    .drop_index = oracle_drop_index,
    .interrupt = oracle_interrupt,
};

__attribute__((constructor)) static void
oracle_register(void)
{
    corm_register_backend(CORM_BACKEND_ORACLE, &oracle_backend);
}

corm_err_t
corm_register_oracle_backend(void)
{
    return corm_register_backend(CORM_BACKEND_ORACLE, &oracle_backend);
}

#else  /* CORM_HAVE_ORACLE */

/* Diagnostics for corm_open(): report, via corm_open_error(), exactly why
 * the Oracle backend is unavailable and how to build the real one. */
static corm_err_t
oracle_stub_open(corm_t* db, const char* dsn)
{
    (void)dsn;
    corm_set_err_msg(db,
                     "Oracle backend is a stub: ODPI-C was not found at build time. "
                     "Install the ODPI-C driver (e.g. apt install libodpic-dev) and "
                     "rebuild with -DCORM_WITH_ORACLE=ON");
    return CORM_ERR_NOBACKEND;
}

static corm_backend_t oracle_stub_backend = {
    CORM_BACKEND_HEADER,
    .name = "oracle (unavailable)",
    .type = CORM_BACKEND_ORACLE,
    .open = oracle_stub_open,
};

__attribute__((constructor)) static void
oracle_stub_register(void)
{
    corm_register_backend(CORM_BACKEND_ORACLE, &oracle_stub_backend);
}

corm_err_t
corm_register_oracle_backend(void)
{
    return corm_register_backend(CORM_BACKEND_ORACLE, &oracle_stub_backend);
}

#endif /* CORM_HAVE_ORACLE */
