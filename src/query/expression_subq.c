/**
 * @file expression_subq.c
 * @brief Subquery / EXISTS expression node constructors (CORM_EXPR_SUBQUERY / CORM_EXPR_EXISTS).
 */
#include "corm/corm.h"
#include "corm/expr.h"
#include "internal/corm_internal.h"

/* ── Subquery expression constructors ── */

static corm_expr_t*
expr_make_subquery(const corm_query_t* sub, corm_expr_type_t type)
{
    if (!sub || !sub->db || !sub->model) {
        return NULL;
    }
    if (sub->build_err != CORM_OK) {
        return NULL;
    }
    corm_backend_type_t bt = sub->db->backend ? sub->db->backend->type : CORM_BACKEND_SQLITE;
    corm_strbuf_t       sql;
    corm_strbuf_init(&sql);
    corm_err_t err = corm_build_sql((corm_query_t*)sub, &sql, bt);
    if (err != CORM_OK) {
        corm_strbuf_free(&sql);
        return NULL;
    }
    corm_expr_t* e = corm__expr_alloc();
    if (!e) {
        corm_strbuf_free(&sql);
        return NULL;
    }
    e->type = type;
    e->data.subq.type = type;
    e->data.subq.recursive = false;
    e->data.subq.sql = corm_strdup(corm_strbuf_cstr(&sql));
    corm_strbuf_free(&sql);
    if (!e->data.subq.sql) {
        corm_free(e);
        return NULL;
    }
    int total_params = sub->param_count;
    for (int k = 0; k < sub->cte_count; k++) {
        total_params += sub->ctes[k].param_count;
    }
    e->data.subq.param_count = total_params;
    e->data.subq.params = NULL;
    if (total_params > 0) {
        e->data.subq.params =
            (corm_value_t*)corm_calloc((size_t)total_params, sizeof(corm_value_t));
        if (!e->data.subq.params) {
            corm_free((void*)e->data.subq.sql);
            corm_free(e);
            return NULL;
        }
        int pos = 0;
        for (int k = 0; k < sub->cte_count; k++) {
            for (int j = 0; j < sub->ctes[k].param_count; j++) {
                e->data.subq.params[pos] = sub->ctes[k].params[j];
                if (!corm__expr_value_deep_copy(&e->data.subq.params[pos],
                                                &sub->ctes[k].params[j])) {
                    e->data.subq.param_count = pos;
                    corm__expr_free_node(e);
                    return NULL;
                }
                pos++;
            }
        }
        for (int i = 0; i < sub->param_count; i++) {
            e->data.subq.params[pos] = sub->params[i];
            if (!corm__expr_value_deep_copy(&e->data.subq.params[pos], &sub->params[i])) {
                e->data.subq.param_count = pos;
                corm__expr_free_node(e);
                return NULL;
            }
            pos++;
        }
    }
    return e;
}

corm_expr_t*
corm_expr_subquery(const corm_query_t* sub)
{
    return expr_make_subquery(sub, CORM_EXPR_SUBQUERY);
}

corm_expr_t*
corm_expr_exists(const corm_query_t* sub)
{
    return expr_make_subquery(sub, CORM_EXPR_EXISTS);
}

corm_expr_t*
corm_expr_not_exists(const corm_query_t* sub)
{
    corm_expr_t* inner = expr_make_subquery(sub, CORM_EXPR_EXISTS);
    if (!inner) {
        return NULL;
    }
    corm_expr_t* e = corm__expr_alloc();
    if (!e) {
        corm__expr_free_node(inner);
        return NULL;
    }
    e->type = CORM_EXPR_NOT;
    e->data.unop.type = CORM_EXPR_NOT;
    e->data.unop.operand = inner;
    return e;
}

corm_expr_t*
corm_expr_in_subquery(corm_expr_t* col, corm_expr_t* subq)
{
    if (!col || !subq || subq->type != CORM_EXPR_SUBQUERY) {
        corm_expr_free(col);
        corm_expr_free(subq);
        return NULL;
    }
    corm_expr_t* e = corm__expr_alloc();
    if (!e) {
        corm_expr_free(col);
        corm_expr_free(subq);
        return NULL;
    }
    e->type = CORM_EXPR_BINOP;
    e->data.bin.type = CORM_EXPR_BINOP;
    e->data.bin.op = CORM_EXPR_OP_IN;
    e->data.bin.left = col;
    e->data.bin.right = subq;
    return e;
}
