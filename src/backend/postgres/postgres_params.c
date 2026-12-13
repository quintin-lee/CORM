/**
 * @file postgres_params.c
 * @brief PostgreSQL parameter binding and execution helpers (split from postgres.c).
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "postgres_internal.h"

/* Every declaration below is behind #ifdef CORM_HAVE_POSTGRES, so this TU is empty
 * when the driver is disabled; the assertion keeps it a valid C11
 * translation unit without emitting a symbol. */
#if !defined(CORM_HAVE_POSTGRES)
_Static_assert(1, "postgres_params has no symbols without CORM_HAVE_POSTGRES");
#endif

#ifdef CORM_HAVE_POSTGRES

static void
pg_free_params(pg_prepared_params_t* p)
{
    if (!p) {
        return;
    }
    if (p->tmp_strs) {
        for (int i = 0; i < p->count; i++) {
            if (p->tmp_strs[i]) {
                corm_free(p->tmp_strs[i]);
            }
        }
        corm_free(p->tmp_strs);
    }
    if (p->values) {
        corm_free((void*)p->values);
    }
    if (p->lengths) {
        corm_free(p->lengths);
    }
    if (p->formats) {
        corm_free(p->formats);
    }
    memset(p, 0, sizeof(*p));
}

static corm_err_t
pg_bind_params(const corm_value_t* params, int count, pg_prepared_params_t* out)
{
    out->count = count;
    out->values = (const char**)corm_calloc((size_t)count, sizeof(char*));
    out->lengths = (int*)corm_calloc((size_t)count, sizeof(int));
    out->formats = (int*)corm_calloc((size_t)count, sizeof(int));
    out->tmp_strs = (char**)corm_calloc((size_t)count, sizeof(char*));

    if (!out->values || !out->lengths || !out->formats || !out->tmp_strs) {
        pg_free_params(out);
        return CORM_ERR_NOMEM;
    }

    for (int i = 0; i < count; i++) {
        out->formats[i] = 0; /* text format by default */
        if (params[i].is_null) {
            out->values[i] = NULL;
            out->lengths[i] = 0;
        } else {
            corm_err_t bcheck = corm_validate_param_bounds(CORM_BACKEND_POSTGRES, &params[i]);
            if (bcheck != CORM_OK) {
                pg_free_params(out);
                return bcheck;
            }
            switch (params[i].type) {
            case CORM_INT:
            case CORM_INT64: {
                char buf[32];
                snprintf(buf, sizeof(buf), "%" PRId64, params[i].v.i);
                out->tmp_strs[i] = corm_strdup(buf);
                if (!out->tmp_strs[i]) {
                    pg_free_params(out);
                    return CORM_ERR_NOMEM;
                }
                out->values[i] = out->tmp_strs[i];
                out->lengths[i] = (int)strlen(out->tmp_strs[i]);
                break;
            }
            case CORM_FLOAT:
            case CORM_DOUBLE: {
                char buf[64];
                if (!corm_format_double_c(params[i].v.f, buf, sizeof(buf))) {
                    pg_free_params(out);
                    return CORM_ERR_TYPE;
                }
                out->tmp_strs[i] = corm_strdup(buf);
                if (!out->tmp_strs[i]) {
                    pg_free_params(out);
                    return CORM_ERR_NOMEM;
                }
                out->values[i] = out->tmp_strs[i];
                out->lengths[i] = (int)strlen(out->tmp_strs[i]);
                break;
            }
            case CORM_STRING:
            case CORM_TEXT:
            case CORM_JSON:
            case CORM_JSONB:
                out->values[i] = params[i].v.s;
                out->lengths[i] = params[i].v.s ? (int)strlen(params[i].v.s) : 0;
                break;
            case CORM_DATETIME: {
                char iso_buf[32];
                if (!corm_datetime_to_iso(params[i].v.i, iso_buf, sizeof(iso_buf))) {
                    pg_free_params(out);
                    return CORM_ERR_BOUNDS;
                }
                out->tmp_strs[i] = corm_strdup(iso_buf);
                if (!out->tmp_strs[i]) {
                    pg_free_params(out);
                    return CORM_ERR_NOMEM;
                }
                out->values[i] = out->tmp_strs[i];
                out->lengths[i] = (int)strlen(out->tmp_strs[i]);
                break;
            }
            case CORM_BOOL:
                out->values[i] = params[i].v.b ? "t" : "f";
                out->lengths[i] = 1;
                break;
            case CORM_BLOB: {
                static const char empty_blob = 0;
                out->formats[i] = 1; /* binary format */
                out->values[i] =
                    (params[i].v.blob.len > 0) ? (const char*)params[i].v.blob.data : &empty_blob;
                out->lengths[i] = (int)params[i].v.blob.len;
                break;
            }
            default:
                pg_free_params(out);
                return CORM_ERR_TYPE;
            }
        }
    }
    return CORM_OK;
}

corm_err_t
corm__pg_run_param_stmt(corm_t*       db,
                        pg_conn_t*    pconn,
                        const char*   sql,
                        corm_value_t* params,
                        int           param_count,
                        PGresult**    out_pgres)
{
    if (!params) {
        return CORM_ERR_NULL;
    }
    pg_prepared_params_t p = {0};
    corm_err_t           berr = pg_bind_params(params, param_count, &p);
    if (berr != CORM_OK) {
        return berr;
    }
    PGresult* pgres = NULL;
    if (db->stmt_cache) {
        const char* stmt_name = NULL;
        corm_err_t  perr = corm__pg_get_or_prepare_stmt(db, pconn, sql, param_count, &stmt_name);
        if (perr != CORM_OK) {
            pg_free_params(&p);
            return perr;
        }
        pgres =
            PQexecPrepared(pconn->conn, stmt_name, param_count, p.values, p.lengths, p.formats, 0);
    } else {
        pgres =
            PQexecParams(pconn->conn, sql, param_count, NULL, p.values, p.lengths, p.formats, 0);
    }
    pg_free_params(&p);
    *out_pgres = pgres;
    return CORM_OK;
}

corm_err_t
corm__pg_exec(corm_t* db, const char* sql, corm_value_t* params, int param_count)
{
    if (!db || !sql) {
        return CORM_ERR_NULL;
    }
    if (param_count < 0) {
        return CORM_ERR_BOUNDS;
    }
    pg_conn_t* pconn = (pg_conn_t*)db->conn;
    PGconn*    handle = pconn ? pconn->conn : NULL;
    if (!handle) {
        return CORM_ERR_BACKEND;
    }
    db->last_insert_id_val = 0;
    db->rows_affected_val = 0;

    if (param_count > 0) {
        PGresult*  pgres = NULL;
        corm_err_t rerr = corm__pg_run_param_stmt(db, pconn, sql, params, param_count, &pgres);
        if (rerr != CORM_OK) {
            return rerr;
        }

        ExecStatusType status = PQresultStatus(pgres);
        if (status != PGRES_COMMAND_OK && status != PGRES_TUPLES_OK) {
            const char* sqlstate = pgres ? PQresultErrorField(pgres, PG_DIAG_SQLSTATE) : NULL;
            corm_err_t  mapped = (PQstatus(handle) != CONNECTION_OK)
                                     ? CORM_ERR_RESET
                                     : corm_map_pg_sqlstate(sqlstate);
            corm_set_err_msg(db, "%s", PQerrorMessage(handle));
            corm_set_err_sql(db, sql);
            corm__pg_handle_exec_failure(db, pconn, pgres, sql);
            PQclear(pgres);
            return mapped;
        }
        db->rows_affected_val = PQcmdTuples(pgres) ? atoi(PQcmdTuples(pgres)) : 0;
        if (PQntuples(pgres) == 1 && PQnfields(pgres) >= 1 && !PQgetisnull(pgres, 0, 0)) {
            const char* oid_str = PQgetvalue(pgres, 0, 0);
            if (oid_str && oid_str[0]) {
                char*   end = NULL;
                int64_t parsed_id = strtoll(oid_str, &end, 10);
                if (end != oid_str && *end == '\0') {
                    db->last_insert_id_val = parsed_id;
                }
            }
        }
        PQclear(pgres);
    } else {
        PGresult*      pgres = PQexec(handle, sql);
        ExecStatusType status = PQresultStatus(pgres);
        if (status != PGRES_COMMAND_OK && status != PGRES_TUPLES_OK) {
            const char* sqlstate = pgres ? PQresultErrorField(pgres, PG_DIAG_SQLSTATE) : NULL;
            corm_err_t  mapped = (PQstatus(handle) != CONNECTION_OK)
                                     ? CORM_ERR_RESET
                                     : corm_map_pg_sqlstate(sqlstate);
            corm_set_err_msg(db, "%s", PQerrorMessage(handle));
            corm_set_err_sql(db, sql);
            PQclear(pgres);
            return mapped;
        }
        db->rows_affected_val = PQcmdTuples(pgres) ? atoi(PQcmdTuples(pgres)) : 0;
        if (PQntuples(pgres) == 1 && PQnfields(pgres) >= 1 && !PQgetisnull(pgres, 0, 0)) {
            const char* oid_str = PQgetvalue(pgres, 0, 0);
            if (oid_str && oid_str[0]) {
                char*   end = NULL;
                int64_t parsed_id = strtoll(oid_str, &end, 10);
                if (end != oid_str && *end == '\0') {
                    db->last_insert_id_val = parsed_id;
                }
            }
        }
        PQclear(pgres);
    }

    return CORM_OK;
}

corm_err_t
corm__pg_extract_cell(PGresult* pgres, int row, int col, corm_value_t* v)
{
    const char* raw = PQgetvalue(pgres, row, col);
    switch (v->type) {
    case CORM_INT64:
        v->v.i = strtoll(raw, NULL, 10);
        return CORM_OK;
    case CORM_DOUBLE:
        v->v.f = corm_parse_double_c(raw, NULL);
        return CORM_OK;
    case CORM_BOOL:
        v->v.b = (raw[0] == 't');
        return CORM_OK;
    case CORM_DATETIME: {
        corm_err_t derr = CORM_OK;
        v->v.i = corm_datetime_from_iso(raw, &derr);
        return derr;
    }
    case CORM_JSON:
        v->v.s = corm_strdup(raw);
        return v->v.s ? CORM_OK : CORM_ERR_NOMEM;
    case CORM_BLOB: {
        size_t         len = 0;
        unsigned char* blob = PQunescapeBytea((unsigned char*)raw, &len);
        if (!blob) {
            return CORM_ERR_NOMEM;
        }
        if (len > 0) {
            v->v.blob.data = corm_malloc(len);
            if (!v->v.blob.data) {
                PQfreemem(blob);
                return CORM_ERR_NOMEM;
            }
            memcpy(v->v.blob.data, blob, len);
            v->v.blob.len = len;
        } else {
            v->v.blob.data = NULL;
            v->v.blob.len = 0;
        }
        PQfreemem(blob);
        return CORM_OK;
    }
    default:
        v->v.s = corm_strdup(raw);
        return v->v.s ? CORM_OK : CORM_ERR_NOMEM;
    }
}

#endif /* CORM_HAVE_POSTGRES */
