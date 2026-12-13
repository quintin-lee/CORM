/**
 * @file postgres.c
 * @brief PostgreSQL libpq driver: lifecycle, transactions, stmt cache (params in
 *        postgres_params.c, schema/DDL in postgres_schema.c).
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef CORM_HAVE_POSTGRES
#include <libpq-fe.h>
#include <pthread.h>
#include <stdatomic.h>
#endif

#include "corm/corm.h"

#include "internal/corm_internal.h"
#include "postgres_internal.h"

/* ── PostgreSQL backend ── */

#ifdef CORM_HAVE_POSTGRES

static _Atomic uint64_t g_pg_stmt_seq = 0;

static void
pg_queue_pending_dealloc(pg_conn_t* pconn, const char* name)
{
    if (!pconn || !name || pconn->pending_count >= 1024) {
        return;
    }
    if (pconn->pending_count >= pconn->pending_cap) {
        int    ncap = pconn->pending_cap > 0 ? pconn->pending_cap * 2 : 16;
        char** tmp = (char**)corm_realloc(pconn->pending_dealloc, (size_t)ncap * sizeof(char*));
        if (!tmp) {
            return;
        }
        pconn->pending_dealloc = tmp;
        pconn->pending_cap = ncap;
    }
    char* copy = corm_strdup(name);
    if (!copy) {
        return;
    }
    pconn->pending_dealloc[pconn->pending_count++] = copy;
}

static void
pg_flush_pending_dealloc(pg_conn_t* pconn)
{
    if (!pconn || !pconn->conn || pconn->pending_count == 0) {
        return;
    }
    if (PQstatus(pconn->conn) != CONNECTION_OK ||
        PQtransactionStatus(pconn->conn) == PQTRANS_INERROR) {
        return;
    }
    for (int i = 0; i < pconn->pending_count; i++) {
        char dealloc[96];
        snprintf(dealloc, sizeof(dealloc), "DEALLOCATE %s", pconn->pending_dealloc[i]);
        PGresult* dr = PQexec(pconn->conn, dealloc);
        if (dr) {
            PQclear(dr);
        }
        corm_free(pconn->pending_dealloc[i]);
    }
    pconn->pending_count = 0;
}

static void
pg_free_pending_dealloc(pg_conn_t* pconn)
{
    if (!pconn) {
        return;
    }
    for (int i = 0; i < pconn->pending_count; i++) {
        corm_free(pconn->pending_dealloc[i]);
    }
    corm_free(pconn->pending_dealloc);
    pconn->pending_dealloc = NULL;
    pconn->pending_count = 0;
    pconn->pending_cap = 0;
}

static void
pg_deallocate_stmt_name(pg_conn_t* pconn, const char* name)
{
    if (!pconn || !pconn->conn || !name || PQstatus(pconn->conn) != CONNECTION_OK) {
        return;
    }
    if (PQtransactionStatus(pconn->conn) == PQTRANS_INERROR) {
        pg_queue_pending_dealloc(pconn, name);
        return;
    }
    char dealloc[96];
    snprintf(dealloc, sizeof(dealloc), "DEALLOCATE %s", name);
    PGresult* dr = PQexec(pconn->conn, dealloc);
    if (dr) {
        PQclear(dr);
    }
}

static void
pg_destroy_cached_stmt(void* p)
{
    pg_cached_stmt_t* entry = (pg_cached_stmt_t*)p;
    if (!entry) {
        return;
    }
    pg_deallocate_stmt_name(entry->pconn, entry->name);
    corm_free(entry->name);
    corm_free(entry);
}

void
corm__pg_handle_exec_failure(corm_t* db, pg_conn_t* pconn, PGresult* pgres, const char* sql)
{
    if (!db->stmt_cache) {
        return;
    }
    const char* sqlstate = pgres ? PQresultErrorField(pgres, PG_DIAG_SQLSTATE) : NULL;
    if (PQstatus(pconn->conn) != CONNECTION_OK || (sqlstate && strncmp(sqlstate, "08", 2) == 0)) {
        corm_stmt_cache_clear(db->stmt_cache);
        return;
    }
    if (sql) {
        void* evicted = corm_stmt_cache_remove(db->stmt_cache, sql);
        if (evicted) {
            pg_cached_stmt_t* entry = (pg_cached_stmt_t*)evicted;
            if (sqlstate && strcmp(sqlstate, "26000") == 0) {
                /* Server reports prepared statement does not exist; skip DEALLOCATE */
                corm_free(entry->name);
                corm_free(entry);
            } else {
                pg_destroy_cached_stmt(entry);
            }
        }
    }
}

corm_err_t
corm__pg_get_or_prepare_stmt(
    corm_t* db, pg_conn_t* pconn, const char* sql, int param_count, const char** out_name)
{
    pg_flush_pending_dealloc(pconn);
    pg_cached_stmt_t* cached = (pg_cached_stmt_t*)corm_stmt_cache_get(db->stmt_cache, sql);
    if (cached) {
        *out_name = cached->name;
        return CORM_OK;
    }

    PGconn*  handle = pconn->conn;
    uint64_t seq = atomic_fetch_add_explicit(&g_pg_stmt_seq, 1, memory_order_relaxed) + 1;
    char     stmt_name[64];
    snprintf(stmt_name, sizeof(stmt_name), "corm_s_%" PRIu64, seq);

    PGresult* pp = PQprepare(handle, stmt_name, sql, param_count, NULL);
    if (!pp || PQresultStatus(pp) != PGRES_COMMAND_OK) {
        const char* sqlstate = pp ? PQresultErrorField(pp, PG_DIAG_SQLSTATE) : NULL;
        corm_err_t  mapped =
            (PQstatus(handle) != CONNECTION_OK) ? CORM_ERR_RESET : corm_map_pg_sqlstate(sqlstate);
        corm_set_err_msg(db, "%s", PQerrorMessage(handle));
        corm_set_err_sql(db, sql);
        if (pp) {
            PQclear(pp);
        }
        return mapped;
    }
    PQclear(pp);

    pg_cached_stmt_t* entry = (pg_cached_stmt_t*)corm_malloc(sizeof(pg_cached_stmt_t));
    if (!entry) {
        pg_deallocate_stmt_name(pconn, stmt_name);
        return CORM_ERR_NOMEM;
    }
    entry->pconn = pconn;
    entry->name = corm_strdup(stmt_name);
    if (!entry->name) {
        corm_free(entry);
        pg_deallocate_stmt_name(pconn, stmt_name);
        return CORM_ERR_NOMEM;
    }

    corm_err_t cerr = corm_stmt_cache_put(db->stmt_cache, sql, entry);
    if (cerr != CORM_OK) {
        pg_destroy_cached_stmt(entry);
        return cerr;
    }

    *out_name = entry->name;
    return CORM_OK;
}

static corm_err_t
pg_open(corm_t* db, const char* dsn)
{
    if (!db || !dsn) {
        return CORM_ERR_NULL;
    }
    char       conninfo[4096] = "";
    char       err_buf[256] = "";
    corm_err_t kv_err = corm_pg_build_conninfo_ex(
        dsn, db->config.timeout_ms, conninfo, sizeof(conninfo), err_buf, sizeof(err_buf));
    if (kv_err != CORM_OK) {
        corm_secure_zero(conninfo, sizeof(conninfo));
        corm_set_err_msg(db, "%s", err_buf[0] ? err_buf : "Invalid PostgreSQL DSN");
        return kv_err;
    }

    PGconn* handle = PQconnectdb(conninfo);
    corm_secure_zero(conninfo, sizeof(conninfo));
    if (PQstatus(handle) != CONNECTION_OK) {
        corm_set_err_msg(db, "%s", PQerrorMessage(handle));
        PQfinish(handle);
        return CORM_ERR_BACKEND;
    }

    /* Skip session-level SET timeouts when stmt_cache_size < 0 (e.g. PgBouncer
     * transaction pooling where session state bleeds or breaks). */
    if (db->config.timeout_ms > 0 && db->config.stmt_cache_size >= 0) {
        char stmt_sql[96];
        snprintf(stmt_sql,
                 sizeof(stmt_sql),
                 "SET statement_timeout = %d; SET lock_timeout = %d",
                 db->config.timeout_ms,
                 db->config.timeout_ms);
        PGresult* tr = PQexec(handle, stmt_sql);
        if (!tr || PQresultStatus(tr) != PGRES_COMMAND_OK) {
            corm_set_err_msg(db, "%s", PQerrorMessage(handle));
            corm_set_err_sql(db, stmt_sql);
            if (tr) {
                PQclear(tr);
            }
            PQfinish(handle);
            return CORM_ERR_BACKEND;
        }
        PQclear(tr);
    }

    pg_conn_t* pconn = (pg_conn_t*)corm_calloc(1, sizeof(pg_conn_t));
    if (!pconn) {
        PQfinish(handle);
        return CORM_ERR_NOMEM;
    }
    if (pthread_mutex_init(&pconn->cancel_lock, NULL) != 0) {
        corm_free(pconn);
        PQfinish(handle);
        return CORM_ERR_LOCK;
    }
    pconn->cancel = PQgetCancel(handle);
    pconn->conn = handle;
    db->conn = pconn;
    /* Wire up statement cache: on eviction, DEALLOCATE and free entry */
    if (db->stmt_cache) {
        corm_stmt_cache_set_destroy_fn(db->stmt_cache, pg_destroy_cached_stmt);
    }
    return CORM_OK;
}

static corm_err_t
pg_close(corm_t* db)
{
    if (!db) {
        return CORM_ERR_NULL;
    }
    pg_conn_t* pconn = (pg_conn_t*)db->conn;
    db->conn = NULL;
    if (pconn) {
        pg_free_pending_dealloc(pconn);
        pthread_mutex_lock(&pconn->cancel_lock);
        PGcancel* cancel = pconn->cancel;
        pconn->cancel = NULL;
        pthread_mutex_unlock(&pconn->cancel_lock);
        if (cancel) {
            PQfreeCancel(cancel);
        }
        pthread_mutex_destroy(&pconn->cancel_lock);
        if (pconn->conn) {
            PQfinish(pconn->conn);
            pconn->conn = NULL;
        }
        corm_free(pconn);
    }
    return CORM_OK;
}

/* Cancel an in-flight PostgreSQL query using a preallocated PGcancel object. */
static void
pg_interrupt(corm_t* db)
{
    if (!db || !db->conn) {
        return;
    }
    pg_conn_t* pconn = (pg_conn_t*)db->conn;
    pthread_mutex_lock(&pconn->cancel_lock);
    if (pconn->cancel) {
        char errbuf[256];
        (void)PQcancel(pconn->cancel, errbuf, (int)sizeof(errbuf));
    }
    pthread_mutex_unlock(&pconn->cancel_lock);
}

static corm_err_t
pg_ping(corm_t* db)
{
    if (!db) {
        return CORM_ERR_NULL;
    }
    pg_conn_t* pconn = (pg_conn_t*)db->conn;
    PGconn*    handle = pconn ? pconn->conn : NULL;
    if (!handle || PQstatus(handle) != CONNECTION_OK) {
        return CORM_ERR_BACKEND;
    }
    PGresult* pr = PQexec(handle, "SELECT 1");
    if (!pr || PQresultStatus(pr) != PGRES_TUPLES_OK) {
        if (pr) {
            PQclear(pr);
        }
        return CORM_ERR_BACKEND;
    }
    PQclear(pr);
    return CORM_OK;
}

static corm_err_t
pg_build_result(PGresult* pgres, corm_result_t** out)
{
    int            col_count = PQnfields(pgres);
    int            row_count = PQntuples(pgres);
    corm_result_t* res = corm_result_new(col_count, row_count);
    if (!res) {
        return CORM_ERR_NOMEM;
    }

    for (int i = 0; i < col_count; i++) {
        const char* cname = PQfname(pgres, i);
        res->column_names[i] = corm_strdup(cname ? cname : "");
        if (!res->column_names[i]) {
            corm_result_release(res);
            return CORM_ERR_NOMEM;
        }
        res->column_types[i] = corm_pg_oid_to_corm_type((unsigned int)PQftype(pgres, i));
    }

    for (int r = 0; r < row_count; r++) {
        for (int i = 0; i < col_count; i++) {
            corm_value_t* v = &res->rows[r][i];
            v->type = res->column_types[i];
            if (PQgetisnull(pgres, r, i)) {
                v->is_null = true;
                continue;
            }
            corm_err_t cerr = corm__pg_extract_cell(pgres, r, i, v);
            if (cerr != CORM_OK) {
                corm_result_release(res);
                return cerr;
            }
        }
    }

    *out = res;
    return CORM_OK;
}

corm_err_t
corm__pg_query(
    corm_t* db, const char* sql, corm_value_t* params, int param_count, corm_result_t** out)
{
    if (!db || !sql || !out) {
        return CORM_ERR_NULL;
    }
    *out = NULL;
    if (param_count < 0) {
        return CORM_ERR_BOUNDS;
    }
    pg_conn_t* pconn = (pg_conn_t*)db->conn;
    PGconn*    handle = pconn ? pconn->conn : NULL;
    if (!handle) {
        return CORM_ERR_BACKEND;
    }
    PGresult* pgres;

    if (param_count > 0) {
        corm_err_t rerr = corm__pg_run_param_stmt(db, pconn, sql, params, param_count, &pgres);
        if (rerr != CORM_OK) {
            return rerr;
        }
    } else {
        pgres = PQexec(handle, sql);
    }

    if (!pgres ||
        (PQresultStatus(pgres) != PGRES_TUPLES_OK && PQresultStatus(pgres) != PGRES_COMMAND_OK)) {
        const char* sqlstate = pgres ? PQresultErrorField(pgres, PG_DIAG_SQLSTATE) : NULL;
        corm_err_t  mapped =
            (PQstatus(handle) != CONNECTION_OK) ? CORM_ERR_RESET : corm_map_pg_sqlstate(sqlstate);
        corm_set_err_msg(db, "%s", PQerrorMessage(handle));
        corm_set_err_sql(db, sql);
        if (param_count > 0) {
            corm__pg_handle_exec_failure(db, pconn, pgres, sql);
        }
        PQclear(pgres);
        return mapped;
    }

    corm_err_t berr = pg_build_result(pgres, out);
    PQclear(pgres);
    return berr;
}

static corm_err_t
pg_begin(corm_t* db)
{
    return corm__pg_exec(db, "BEGIN", NULL, 0);
}

static corm_err_t
pg_commit(corm_t* db)
{
    corm_err_t err = corm__pg_exec(db, "COMMIT", NULL, 0);
    if (db && db->conn) {
        pg_flush_pending_dealloc((pg_conn_t*)db->conn);
    }
    return err;
}

static corm_err_t
pg_rollback(corm_t* db)
{
    corm_err_t err = corm__pg_exec(db, "ROLLBACK", NULL, 0);
    if (db && db->conn) {
        pg_flush_pending_dealloc((pg_conn_t*)db->conn);
    }
    return err;
}

static size_t
pg_escape(corm_t* db, char* dst, const char* src, size_t len)
{
    if (!src) {
        if (dst) {
            dst[0] = '\0';
        }
        return 0;
    }
    pg_conn_t* pconn = db ? (pg_conn_t*)db->conn : NULL;
    PGconn*    handle = pconn ? pconn->conn : NULL;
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
    int    pg_err = 0;
    size_t written = PQescapeStringConn(handle, dst, src, len, &pg_err);
    if (pg_err != 0) {
        dst[0] = '\0';
        return 0;
    }
    return written;
}

static corm_err_t
pg_exec2(corm_t*       db,
         const char*   sql,
         corm_value_t* params,
         int           param_count,
         int64_t*      out_last_id,
         int*          out_affected)
{
    corm_err_t err = corm__pg_exec(db, sql, params, param_count);
    if (err == CORM_OK) {
        if (out_last_id != NULL) {
            *out_last_id = corm__pg_last_id(db);
        }
        if (out_affected != NULL) {
            *out_affected = corm__pg_affected(db);
        }
    }
    return err;
}

static corm_backend_t postgres_backend = {
    CORM_BACKEND_HEADER,
    .name = "postgres",
    .type = CORM_BACKEND_POSTGRES,
    .open = pg_open,
    .close = pg_close,
    .ping = pg_ping,
    .exec = corm__pg_exec,
    .query = corm__pg_query,
    .begin = pg_begin,
    .commit = pg_commit,
    .rollback = pg_rollback,
    .escape_string = pg_escape,
    .last_insert_id = corm__pg_last_id,
    .rows_affected = corm__pg_affected,
    .describe_table = corm__pg_describe_table,
    .describe_indexes = corm__pg_describe_indexes,
    .advisory_lock = corm__pg_advisory_lock,
    .advisory_unlock = corm__pg_advisory_unlock,
    .exec2 = pg_exec2,
    .create_index = corm__pg_create_index,
    .drop_index = corm__pg_drop_index,
    .interrupt = pg_interrupt,
};

__attribute__((constructor)) static void
pg_register(void)
{
    corm_register_backend(CORM_BACKEND_POSTGRES, &postgres_backend);
}

corm_err_t
corm_register_postgres_backend(void)
{
    return corm_register_backend(CORM_BACKEND_POSTGRES, &postgres_backend);
}

#else  /* CORM_HAVE_POSTGRES */

static corm_backend_t postgres_stub_backend = {
    CORM_BACKEND_HEADER,
    .name = "postgres (unavailable)",
    .type = CORM_BACKEND_POSTGRES,
};

__attribute__((constructor)) static void
pg_stub_register(void)
{
    corm_register_backend(CORM_BACKEND_POSTGRES, &postgres_stub_backend);
}

corm_err_t
corm_register_postgres_backend(void)
{
    return corm_register_backend(CORM_BACKEND_POSTGRES, &postgres_stub_backend);
}

#endif /* CORM_HAVE_POSTGRES */
