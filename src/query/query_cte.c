/**
 * @file query_cte.c
 * @brief CTE (WITH clause) and subquery snapshot management for corm_query_t.
 */
#include "corm/corm_pub.h"
#include "corm/expr.h"
#include "internal/corm_internal.h"

static inline void
cte_set_err(corm_query_t* q, corm_err_t err)
{
    if (q && q->build_err == CORM_OK && err != CORM_OK) {
        q->build_err = err;
    }
}

/* Snapshot a subquery's rendered SQL + params into heap-owned storage.
 * Returns CORM_OK and fills out_sql/out_params/out_count on success. */
static corm_err_t
snapshot_subquery(const corm_query_t* sub,
                  corm_backend_type_t bt,
                  corm_t*             ctx,
                  char**              out_sql,
                  corm_value_t**      out_params,
                  int*                out_count)
{
    *out_sql = NULL;
    *out_params = NULL;
    *out_count = 0;
    if (!sub || !sub->db || !sub->model) {
        return CORM_ERR_NULL;
    }
    if (sub->build_err != CORM_OK) {
        return sub->build_err;
    }
    corm_strbuf_t sql;
    corm_strbuf_init(&sql);
    corm_err_t err = corm_build_sql((corm_query_t*)sub, &sql, bt);
    if (err != CORM_OK) {
        corm_strbuf_free(&sql);
        return err;
    }
    char* sql_dup = corm_ctx_strdup(ctx, corm_strbuf_cstr(&sql));
    corm_strbuf_free(&sql);
    if (!sql_dup) {
        return CORM_ERR_NOMEM;
    }
    corm_value_t* params_copy = NULL;
    if (sub->param_count > 0) {
        params_copy =
            (corm_value_t*)corm_ctx_calloc(ctx, (size_t)sub->param_count, sizeof(corm_value_t));
        if (!params_copy) {
            corm_ctx_free(ctx, sql_dup);
            return CORM_ERR_NOMEM;
        }
        for (int i = 0; i < sub->param_count; i++) {
            params_copy[i] = sub->params[i];
            if (!corm_param_deep_copy(&params_copy[i])) {
                for (int j = 0; j <= i; j++) {
                    corm_param_free(&params_copy[j]);
                }
                corm_ctx_free(ctx, params_copy);
                corm_ctx_free(ctx, sql_dup);
                return CORM_ERR_NOMEM;
            }
        }
    }
    *out_sql = sql_dup;
    *out_params = params_copy;
    *out_count = sub->param_count;
    return CORM_OK;
}

static corm_query_t*
cte_with_impl(corm_query_t* q, const char* cte_name, const corm_query_t* sub, bool recursive);

corm_query_t*
corm_query_with(corm_query_t* q, const char* cte_name, const corm_query_t* sub)
{
    return cte_with_impl(q, cte_name, sub, false);
}

static corm_query_t*
cte_with_impl(corm_query_t* q, const char* cte_name, const corm_query_t* sub, bool recursive)
{
    if (!q) {
        return NULL;
    }
    if (!cte_name || !corm_is_simple_identifier(cte_name) || !sub) {
        cte_set_err(q, CORM_ERR_TYPE);
        return q;
    }
    if (q->cte_count >= 32) {
        cte_set_err(q, CORM_ERR_BOUNDS);
        return q;
    }
    if (q->cte_count >= q->cte_cap) {
        int   next_cap = q->cte_cap == 0 ? 4 : q->cte_cap * 2;
        void* np = corm_ctx_realloc(q->db, q->ctes, (size_t)next_cap * sizeof(*q->ctes));
        if (!np) {
            cte_set_err(q, CORM_ERR_NOMEM);
            return q;
        }
        q->ctes = (corm_cte_entry_t*)np;
        q->cte_cap = next_cap;
    }
    corm_backend_type_t bt = q->db && q->db->backend ? q->db->backend->type : CORM_BACKEND_SQLITE;
    char*               sql = NULL;
    corm_value_t*       params = NULL;
    int                 pcount = 0;
    corm_err_t          err = snapshot_subquery(sub, bt, q->db, &sql, &params, &pcount);
    if (err != CORM_OK) {
        cte_set_err(q, err);
        return q;
    }
    char* name_dup = corm_ctx_strdup(q->db, cte_name);
    if (!name_dup) {
        corm_ctx_free(q->db, sql);
        for (int i = 0; i < pcount; i++) {
            corm_param_free(&params[i]);
        }
        corm_ctx_free(q->db, params);
        cte_set_err(q, CORM_ERR_NOMEM);
        return q;
    }
    q->ctes[q->cte_count].name = name_dup;
    q->ctes[q->cte_count].sql = sql;
    q->ctes[q->cte_count].params = params;
    q->ctes[q->cte_count].param_count = pcount;
    q->ctes[q->cte_count].recursive = recursive;
    q->cte_count++;
    q->subquery_count++;
    return q;
}

corm_query_t*
corm_query_with_recursive(corm_query_t* q, const char* cte_name, const corm_query_t* sub)
{
    return cte_with_impl(q, cte_name, sub, true);
}
