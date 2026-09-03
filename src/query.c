#include "internal/corm_internal.h"
#include "corm/expr.h"
#include <stdlib.h>
#include <string.h>

/* ── Query builder ── */

static void
corm_param_deep_copy(corm_value_t* val)
{
    if (val->type == CORM_TEXT || val->type == CORM_STRING || val->type == CORM_JSON ||
        val->type == CORM_JSONB) {
        if (val->v.s) {
            val->v.s = corm_strdup(val->v.s);
        }
    } else if (val->type == CORM_BLOB) {
        if (val->v.blob.data && val->v.blob.len > 0) {
            void* copy = corm_malloc(val->v.blob.len);
            if (copy) {
                memcpy(copy, val->v.blob.data, val->v.blob.len);
                val->v.blob.data = copy;
            }
        }
    }
}

static void
corm_param_free(corm_value_t* val)
{
    if ((val->type == CORM_TEXT || val->type == CORM_STRING || val->type == CORM_JSON ||
         val->type == CORM_JSONB) &&
        val->v.s) {
        corm_free(val->v.s);
        val->v.s = NULL;
    }
    if (val->type == CORM_BLOB && val->v.blob.data) {
        corm_free(val->v.blob.data);
        val->v.blob.data = NULL;
    }
}

corm_query_t*
corm_query_new(corm_t* db, corm_model_t* model)
{
    corm_query_t* q = (corm_query_t*)corm_calloc(1, sizeof(corm_query_t));
    if (!q) {
        return NULL;
    }
    q->db = db;
    q->model = model;
    q->op = CORM_OP_SELECT;
    q->limit = 0;
    q->offset = 0;
    q->param_count = 0;
    q->param_cap = 0;
    q->params = NULL;
    q->expr_where = NULL;
    corm_strbuf_init(&q->select_cols);
    corm_strbuf_init(&q->where);
    corm_strbuf_init(&q->order);
    corm_strbuf_init(&q->group);
    corm_strbuf_init(&q->having);
    corm_strbuf_init(&q->joins);
    corm_strbuf_init(&q->set_clause);
    corm_strbuf_init(&q->conflict_cols);
    corm_strbuf_init(&q->conflict_action);
    corm_strbuf_init(&q->returning);
    return q;
}

void
corm_query_free(corm_query_t* q)
{
    if (!q) {
        return;
    }
    corm_strbuf_free(&q->select_cols);
    corm_strbuf_free(&q->where);
    corm_strbuf_free(&q->order);
    corm_strbuf_free(&q->group);
    corm_strbuf_free(&q->having);
    corm_strbuf_free(&q->joins);
    corm_strbuf_free(&q->set_clause);
    corm_strbuf_free(&q->conflict_cols);
    corm_strbuf_free(&q->conflict_action);
    corm_strbuf_free(&q->returning);
    corm_expr_free(q->expr_where);
    for (int i = 0; i < q->param_count; i++) {
        corm_param_free(&q->params[i]);
    }
    corm_free(q->params);
    corm_free(q);
}

void
corm_query_reset(corm_query_t* q)
{
    if (!q) {
        return;
    }
    q->op = CORM_OP_SELECT;
    q->limit = 0;
    q->offset = 0;
    q->distinct = false;
    q->preload_rel[0] = '\0';
    for (int i = 0; i < q->param_count; i++) {
        corm_param_free(&q->params[i]);
    }
    q->param_count = 0;
    corm_strbuf_clear(&q->select_cols);
    corm_strbuf_clear(&q->where);
    corm_strbuf_clear(&q->order);
    corm_strbuf_clear(&q->group);
    corm_strbuf_clear(&q->having);
    corm_strbuf_clear(&q->joins);
    corm_strbuf_clear(&q->set_clause);
    corm_strbuf_clear(&q->conflict_cols);
    corm_strbuf_clear(&q->conflict_action);
    corm_strbuf_clear(&q->returning);
    corm_expr_free(q->expr_where);
    q->expr_where = NULL;
}

corm_query_t*
corm_query_op(corm_query_t* q, corm_query_op_t op)
{
    q->op = op;
    return q;
}

corm_query_t*
corm_query_select(corm_query_t* q, const char* columns)
{
    corm_strbuf_clear(&q->select_cols);
    corm_strbuf_append(&q->select_cols, columns);
    return q;
}

corm_query_t*
corm_query_where(corm_query_t* q, const char* condition)
{
    if (q->where.len > 0) {
        corm_strbuf_append(&q->where, " AND ");
    }
    corm_strbuf_append(&q->where, condition);
    return q;
}

corm_query_t*
corm_query_or_where(corm_query_t* q, const char* condition)
{
    if (q->where.len > 0) {
        corm_strbuf_append(&q->where, " OR ");
    }
    corm_strbuf_append(&q->where, condition);
    return q;
}

corm_query_t*
corm_query_where_expr(corm_query_t* q, corm_expr_t* expr)
{
    if (!q || !expr) {
        return q;
    }
    corm_expr_free(q->expr_where);
    q->expr_where = expr;
    corm_strbuf_clear(&q->where);
    return q;
}

corm_query_t*
corm_query_or_where_expr(corm_query_t* q, corm_expr_t* expr)
{
    /* For OR with expressions, we combine with existing expr or start fresh */
    if (!q || !expr) {
        return q;
    }
    if (q->expr_where) {
        corm_expr_t* combined = corm_expr_or(q->expr_where, expr);
        /* corm_expr_or adopts both inputs (frees them on alloc failure),
         * so expr must NOT be freed here; it is owned by combined. */
        q->expr_where = combined;
    } else {
        q->expr_where = expr;
    }
    corm_strbuf_clear(&q->where);
    return q;
}

corm_query_t*
corm_query_where_null(corm_query_t* q, const char* field)
{
    if (!q || !field || !corm_is_valid_identifier(field)) {
        return q;
    }
    if (q->where.len > 0) {
        corm_strbuf_append(&q->where, " AND ");
    }
    corm_strbuf_append(&q->where, field);
    corm_strbuf_append(&q->where, " IS NULL");
    return q;
}

corm_query_t*
corm_query_where_not_null(corm_query_t* q, const char* field)
{
    if (!q || !field || !corm_is_valid_identifier(field)) {
        return q;
    }
    if (q->where.len > 0) {
        corm_strbuf_append(&q->where, " AND ");
    }
    corm_strbuf_append(&q->where, field);
    corm_strbuf_append(&q->where, " IS NOT NULL");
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
    if (!q || !field || !vals || count <= 0 || !corm_is_valid_identifier(field)) {
        return q;
    }
    if (q->where.len > 0) {
        corm_strbuf_append(&q->where, conj);
    }
    corm_strbuf_append(&q->where, field);
    corm_strbuf_append(&q->where, not_in ? " NOT IN (" : " IN (");

    corm_backend_type_t bt = q->db ? q->db->backend->type : CORM_BACKEND_SQLITE;
    for (int i = 0; i < count; i++) {
        if (i > 0) {
            corm_strbuf_append(&q->where, ", ");
        }
        char ph_buf[16];
        corm_dialect_placeholder_str(bt, q->param_count, ph_buf, sizeof(ph_buf));
        corm_strbuf_append(&q->where, ph_buf);
        corm_query_bind(q, vals[i]);
    }
    corm_strbuf_append(&q->where, ")");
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
    if (!q || !field || !corm_is_valid_identifier(field)) {
        return q;
    }
    if (q->where.len > 0) {
        corm_strbuf_append(&q->where, conj);
    }
    corm_strbuf_append(&q->where, field);
    corm_strbuf_append(&q->where, " BETWEEN ? AND ?");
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
    if (!q || !field || !corm_is_valid_identifier(field)) {
        return q;
    }
    if (q->where.len > 0) {
        corm_strbuf_append(&q->where, " OR ");
    }
    corm_strbuf_append(&q->where, field);
    corm_strbuf_append(&q->where, " IS NULL");
    return q;
}

corm_query_t*
corm_query_or_where_not_null(corm_query_t* q, const char* field)
{
    if (!q || !field || !corm_is_valid_identifier(field)) {
        return q;
    }
    if (q->where.len > 0) {
        corm_strbuf_append(&q->where, " OR ");
    }
    corm_strbuf_append(&q->where, field);
    corm_strbuf_append(&q->where, " IS NOT NULL");
    return q;
}

corm_query_t*
corm_query_distinct(corm_query_t* q)
{
    q->distinct = true;
    return q;
}

corm_query_t*
corm_query_unscoped(corm_query_t* q)
{
    q->unscoped = true;
    return q;
}

corm_query_t*
corm_query_join(corm_query_t* q, const char* join_clause)
{
    if (q->joins.len > 0) {
        corm_strbuf_append(&q->joins, " ");
    }
    corm_strbuf_append(&q->joins, join_clause);
    return q;
}

corm_query_t*
corm_query_order(corm_query_t* q, const char* order)
{
    if (q->order.len > 0) {
        corm_strbuf_append(&q->order, ", ");
    }
    corm_strbuf_append(&q->order, order);
    return q;
}

corm_query_t*
corm_query_group(corm_query_t* q, const char* group)
{
    if (q->group.len > 0) {
        corm_strbuf_append(&q->group, ", ");
    }
    corm_strbuf_append(&q->group, group);
    return q;
}

corm_query_t*
corm_query_having(corm_query_t* q, const char* condition)
{
    if (q->having.len > 0) {
        corm_strbuf_append(&q->having, " AND ");
    }
    corm_strbuf_append(&q->having, condition);
    return q;
}

corm_query_t*
corm_query_limit(corm_query_t* q, int limit)
{
    q->limit = limit;
    return q;
}

corm_query_t*
corm_query_offset(corm_query_t* q, int offset)
{
    q->offset = offset;
    return q;
}

corm_query_t*
corm_query_bind(corm_query_t* q, corm_value_t val)
{
    if (q->param_count >= q->param_cap) {
        int           new_cap = q->param_cap == 0 ? 8 : q->param_cap * 2;
        corm_value_t* new_params = corm_realloc(q->params, (size_t)new_cap * sizeof(corm_value_t));
        if (!new_params) {
            return q;
        }
        q->params = new_params;
        q->param_cap = new_cap;
    }
    corm_param_deep_copy(&val);
    q->params[q->param_count++] = val;
    return q;
}

corm_query_t*
corm_query_set(corm_query_t* q, const char* field, corm_value_t val)
{
    if (!q || !field || !corm_is_valid_identifier(field)) {
        return q;
    }
    if (q->set_clause.len > 0) {
        corm_strbuf_append(&q->set_clause, ", ");
    }
    corm_strbuf_append(&q->set_clause, field);
    corm_strbuf_append(&q->set_clause, " = ?");
    corm_query_bind(q, val);
    return q;
}

corm_query_t*
corm_query_set_raw(corm_query_t* q, const char* clause)
{
    if (!q) {
        return q;
    }
    corm_strbuf_clear(&q->set_clause);
    if (clause) {
        corm_strbuf_append(&q->set_clause, clause);
    }
    return q;
}

corm_query_t*
corm_query_set_expr(corm_query_t* q, const char* field, const char* expr)
{
    if (!q || !field || !corm_is_valid_identifier(field)) {
        return q;
    }
    if (q->set_clause.len > 0) {
        corm_strbuf_append(&q->set_clause, ", ");
    }
    corm_strbuf_append(&q->set_clause, field);
    corm_strbuf_append(&q->set_clause, " = ");
    corm_strbuf_append(&q->set_clause, expr);
    return q;
}

corm_query_t*
corm_query_preload(corm_query_t* q, const char* relation_name)
{
    if (!q || !relation_name) {
        return q;
    }
    snprintf(q->preload_rel, sizeof(q->preload_rel), "%s", relation_name);
    return q;
}

corm_query_t*
corm_query_on_conflict(corm_query_t* q, const char* constraint_cols, const char* action)
{
    if (!q) {
        return q;
    }
    corm_strbuf_clear(&q->conflict_cols);
    corm_strbuf_clear(&q->conflict_action);
    if (constraint_cols) {
        corm_strbuf_append(&q->conflict_cols, constraint_cols);
    }
    if (action) {
        corm_strbuf_append(&q->conflict_action, action);
    }
    return q;
}

corm_query_t*
corm_query_returning(corm_query_t* q, const char* columns)
{
    if (!q) {
        return q;
    }
    corm_strbuf_clear(&q->returning);
    if (columns) {
        corm_strbuf_append(&q->returning, columns);
    }
    return q;
}
