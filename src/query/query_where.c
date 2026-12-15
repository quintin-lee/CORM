/**
 * @file query.c
 * @brief Fluent query builder state management, clause chaining, and clone/free lifecycle.
 */
#include "internal/corm_internal.h"
#include "corm/expr.h"
#include <stdlib.h>
#include <string.h>

/* ── WHERE family: condition/expr/null/in/between chaining ── */

corm_query_t*
corm_query_where(corm_query_t* q, const char* condition)
{
    if (!q) {
        return NULL;
    }
    if (!condition) {
        query_set_err(q, CORM_ERR_NULL);
        return q;
    }
    if (q->where.len > 0 && !query_append_str(q, &q->where, " AND ")) {
        return q;
    }
    query_append_str(q, &q->where, condition);
    return q;
}

corm_query_t*
corm_query_where_params(corm_query_t*       q,
                        const char*         condition,
                        const corm_value_t* params,
                        int                 count)
{
    if (!q) {
        return NULL;
    }
    if (!condition) {
        query_set_err(q, CORM_ERR_NULL);
        return q;
    }
    if (count < 0 || (count > 0 && !params)) {
        query_set_err(q, CORM_ERR_BOUNDS);
        return q;
    }
    if (q->where.len > 0 && !query_append_str(q, &q->where, " AND ")) {
        return q;
    }
    if (!query_append_str(q, &q->where, condition)) {
        return q;
    }
    for (int i = 0; i < count; i++) {
        corm_query_bind(q, params[i]);
        if (q->build_err != CORM_OK) {
            return q;
        }
    }
    return q;
}

corm_query_t*
corm_query_or_where(corm_query_t* q, const char* condition)
{
    if (!q) {
        return NULL;
    }
    if (!condition) {
        query_set_err(q, CORM_ERR_NULL);
        return q;
    }
    if (q->where.len > 0 && !query_append_str(q, &q->where, " OR ")) {
        return q;
    }
    query_append_str(q, &q->where, condition);
    return q;
}

/* Recursively compute the maximum nesting depth of an expression tree.
 * Returns 1 for a leaf node, 1 + max(child depths) for internal nodes. */
static int
expr_depth(const corm_expr_t* e)
{
    if (!e) {
        return 0;
    }
    int d = 1;
    switch (e->type) {
    case CORM_EXPR_BINOP:
        d = 1 + (expr_depth(e->data.bin.left) > expr_depth(e->data.bin.right)
                     ? expr_depth(e->data.bin.left)
                     : expr_depth(e->data.bin.right));
        break;
    case CORM_EXPR_UNOP:
    case CORM_EXPR_NOT:
        d = 1 + expr_depth(e->data.unop.operand);
        break;
    default:
        /* Leaf: COLUMN, LITERAL, PARAM, etc. */
        break;
    }
    return d;
}

corm_query_t*
corm_query_where_expr(corm_query_t* q, corm_expr_t* expr)
{
    if (!q) {
        corm_expr_free(expr);
        return NULL;
    }
    if (!expr) {
        query_set_err(q, CORM_ERR_NULL);
        return q;
    }
    int max_depth =
        q->db->config.max_query_complexity > 0 ? q->db->config.max_query_complexity : 64;
    if (expr_depth(expr) > max_depth) {
        corm_expr_free(expr);
        query_set_err(q, CORM_ERR_BOUNDS);
        return q;
    }
    q->query_depth = expr_depth(expr);
    corm_query_drop_expr_params(q);
    corm_expr_free(q->expr_where);
    q->expr_where = expr;
    corm_strbuf_clear(&q->where);
    return q;
}

corm_query_t*
corm_query_or_where_expr(corm_query_t* q, corm_expr_t* expr)
{
    /* For OR with expressions, we combine with existing expr or start fresh */
    if (!q) {
        corm_expr_free(expr);
        return NULL;
    }
    if (!expr) {
        query_set_err(q, CORM_ERR_NULL);
        return q;
    }
    int max_depth =
        q->db->config.max_query_complexity > 0 ? q->db->config.max_query_complexity : 64;
    int new_depth =
        q->expr_where
            ? (1 + (expr_depth(q->expr_where) > expr_depth(expr) ? expr_depth(q->expr_where)
                                                                 : expr_depth(expr)))
            : expr_depth(expr);
    if (new_depth > max_depth) {
        corm_expr_free(expr);
        query_set_err(q, CORM_ERR_BOUNDS);
        return q;
    }
    corm_query_drop_expr_params(q);
    if (q->expr_where) {
        corm_expr_t* combined = corm_expr_or(q->expr_where, expr);
        /* corm_expr_or adopts both inputs (frees them on alloc failure),
         * so expr must NOT be freed here; it is owned by combined. */
        q->expr_where = combined;
        if (!combined) {
            query_set_err(q, CORM_ERR_NOMEM);
            return q;
        }
    } else {
        q->expr_where = expr;
    }
    corm_strbuf_clear(&q->where);
    return q;
}

corm_query_t*
corm_query_where_null(corm_query_t* q, const char* field)
{
    if (!q) {
        return NULL;
    }
    if (!field) {
        query_set_err(q, CORM_ERR_NULL);
        return q;
    }
    if (!corm_is_valid_identifier(field)) {
        query_set_err(q, CORM_ERR_TYPE);
        return q;
    }
    if (q->where.len > 0 && !query_append_str(q, &q->where, " AND ")) {
        return q;
    }
    if (!query_append_str(q, &q->where, field)) {
        return q;
    }
    query_append_str(q, &q->where, " IS NULL");
    return q;
}

corm_query_t*
corm_query_where_not_null(corm_query_t* q, const char* field)
{
    if (!q) {
        return NULL;
    }
    if (!field) {
        query_set_err(q, CORM_ERR_NULL);
        return q;
    }
    if (!corm_is_valid_identifier(field)) {
        query_set_err(q, CORM_ERR_TYPE);
        return q;
    }
    if (q->where.len > 0 && !query_append_str(q, &q->where, " AND ")) {
        return q;
    }
    if (!query_append_str(q, &q->where, field)) {
        return q;
    }
    query_append_str(q, &q->where, " IS NOT NULL");
    return q;
}

static corm_query_t*
where_in_with_conj(corm_query_t* q,
                   const char*   conj,
                   const char*   field,
                   corm_value_t* vals,
                   int           count,
                   bool          not_in)
{
    if (!q) {
        return NULL;
    }
    if (!field) {
        query_set_err(q, CORM_ERR_NULL);
        return q;
    }
    if (!corm_is_valid_identifier(field)) {
        query_set_err(q, CORM_ERR_TYPE);
        return q;
    }
    if (count < 0) {
        query_set_err(q, CORM_ERR_BOUNDS);
        return q;
    }
    if (count == 0) {
        /* Empty IN () must match 0 rows fail-closed instead of dropping WHERE;
         * empty NOT IN () is a safe tautological no-op (never widens OR). */
        if (!not_in) {
            if (q->where.len > 0 && !query_append_str(q, &q->where, conj)) {
                return q;
            }
            query_append_str(q, &q->where, "(1 = 0)");
        }
        return q;
    }
    if (!vals) {
        query_set_err(q, CORM_ERR_NULL);
        return q;
    }
    if (q->where.len > 0 && !query_append_str(q, &q->where, conj)) {
        return q;
    }
    if (!query_append_str(q, &q->where, field)) {
        return q;
    }
    if (!query_append_str(q, &q->where, not_in ? " NOT IN (" : " IN (")) {
        return q;
    }

    for (int i = 0; i < count; i++) {
        if (i > 0 && !query_append_str(q, &q->where, ", ")) {
            return q;
        }
        if (!query_append_str(q, &q->where, "?")) {
            return q;
        }
        corm_query_bind(q, vals[i]);
    }
    query_append_str(q, &q->where, ")");
    return q;
}

corm_query_t*
corm_query_where_in(corm_query_t* q, const char* field, corm_value_t* vals, int count)
{
    return where_in_with_conj(q, " AND ", field, vals, count, false);
}

corm_query_t*
corm_query_or_where_in(corm_query_t* q, const char* field, corm_value_t* vals, int count)
{
    return where_in_with_conj(q, " OR ", field, vals, count, false);
}

corm_query_t*
corm_query_where_not_in(corm_query_t* q, const char* field, corm_value_t* vals, int count)
{
    return where_in_with_conj(q, " AND ", field, vals, count, true);
}

corm_query_t*
corm_query_or_where_not_in(corm_query_t* q, const char* field, corm_value_t* vals, int count)
{
    return where_in_with_conj(q, " OR ", field, vals, count, true);
}

static corm_query_t*
where_between_with_conj(corm_query_t* q,
                        const char*   conj,
                        const char*   field,
                        corm_value_t  min_val,
                        corm_value_t  max_val)
{
    if (!q) {
        return NULL;
    }
    if (!field) {
        query_set_err(q, CORM_ERR_NULL);
        return q;
    }
    if (!corm_is_valid_identifier(field)) {
        query_set_err(q, CORM_ERR_TYPE);
        return q;
    }
    if (q->where.len > 0 && !query_append_str(q, &q->where, conj)) {
        return q;
    }
    if (!query_append_str(q, &q->where, field)) {
        return q;
    }
    if (!query_append_str(q, &q->where, " BETWEEN ? AND ?")) {
        return q;
    }
    corm_query_bind(q, min_val);
    corm_query_bind(q, max_val);
    return q;
}

corm_query_t*
corm_query_where_between(corm_query_t* q,
                         const char*   field,
                         corm_value_t  min_val,
                         corm_value_t  max_val)
{
    return where_between_with_conj(q, " AND ", field, min_val, max_val);
}

corm_query_t*
corm_query_or_where_between(corm_query_t* q,
                            const char*   field,
                            corm_value_t  min_val,
                            corm_value_t  max_val)
{
    return where_between_with_conj(q, " OR ", field, min_val, max_val);
}

corm_query_t*
corm_query_or_where_null(corm_query_t* q, const char* field)
{
    if (!q) {
        return NULL;
    }
    if (!field) {
        query_set_err(q, CORM_ERR_NULL);
        return q;
    }
    if (!corm_is_valid_identifier(field)) {
        query_set_err(q, CORM_ERR_TYPE);
        return q;
    }
    if (q->where.len > 0 && !query_append_str(q, &q->where, " OR ")) {
        return q;
    }
    if (!query_append_str(q, &q->where, field)) {
        return q;
    }
    query_append_str(q, &q->where, " IS NULL");
    return q;
}

corm_query_t*
corm_query_or_where_not_null(corm_query_t* q, const char* field)
{
    if (!q) {
        return NULL;
    }
    if (!field) {
        query_set_err(q, CORM_ERR_NULL);
        return q;
    }
    if (!corm_is_valid_identifier(field)) {
        query_set_err(q, CORM_ERR_TYPE);
        return q;
    }
    if (q->where.len > 0 && !query_append_str(q, &q->where, " OR ")) {
        return q;
    }
    if (!query_append_str(q, &q->where, field)) {
        return q;
    }
    query_append_str(q, &q->where, " IS NOT NULL");
    return q;
}
