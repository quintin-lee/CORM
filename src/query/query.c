/**
 * @file query.c
 * @brief Fluent query builder state management, clause chaining, and clone/free lifecycle.
 */
#include "internal/corm_internal.h"
#include "corm/expr.h"
#include <stdlib.h>
#include <string.h>

/* ── Query builder ── */

corm_query_t*
corm_query_new(corm_t* db, corm_model_t* model)
{
    corm_query_t* q = (corm_query_t*)corm_ctx_calloc(db, 1, sizeof(corm_query_t));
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
    q->build_err = CORM_OK;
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
    corm_strbuf_init(&q->last_build_sql);
    corm_strbuf_init(&q->last_exec_sql);
    return q;
}

static void
query_clear_set_items(corm_query_t* q)
{
    for (int i = 0; i < q->set_count; i++) {
        corm_ctx_free(q->db, q->set_items[i].field);
        corm_param_free(&q->set_items[i].value);
    }
    q->set_count = 0;
    q->set_raw_expr = false;
}

static void
query_clear_order_items(corm_query_t* q)
{
    for (int i = 0; i < q->order_count; i++) {
        corm_ctx_free(q->db, q->order_items[i].field);
    }
    q->order_count = 0;
}

static void
query_clear_select_fields(corm_query_t* q)
{
    for (int i = 0; i < q->select_field_count; i++) {
        corm_ctx_free(q->db, q->select_fields[i]);
    }
    q->select_field_count = 0;
}

static inline void
query_set_err(corm_query_t* q, corm_err_t err)
{
    if (q && q->build_err == CORM_OK && err != CORM_OK) {
        q->build_err = err;
    }
}

static inline bool
query_append_str(corm_query_t* q, corm_strbuf_t* sb, const char* s)
{
    corm_err_t err = corm_strbuf_append(sb, s);
    if (err != CORM_OK) {
        query_set_err(q, err);
        return false;
    }
    return true;
}

static void
query_append_set_item(corm_query_t* q, const char* field, corm_value_t val)
{
    if (q->set_count >= q->set_cap) {
        int              new_cap = q->set_cap == 0 ? 8 : q->set_cap * 2;
        corm_set_item_t* next = (corm_set_item_t*)corm_ctx_realloc(
            q->db, q->set_items, (size_t)new_cap * sizeof(corm_set_item_t));
        if (!next) {
            query_set_err(q, CORM_ERR_NOMEM);
            return;
        }
        q->set_items = next;
        q->set_cap = new_cap;
    }
    char* field_copy = corm_ctx_strdup(q->db, field);
    if (!field_copy) {
        query_set_err(q, CORM_ERR_NOMEM);
        return;
    }
    corm_value_t val_copy = val;
    if (!corm_param_deep_copy(&val_copy)) {
        corm_ctx_free(q->db, field_copy);
        query_set_err(q, CORM_ERR_NOMEM);
        return;
    }
    q->set_items[q->set_count].field = field_copy;
    q->set_items[q->set_count].value = val_copy;
    q->set_count++;
}

static void
query_parse_order_clause(corm_query_t* q, const char* order)
{
    if (!order || !*order) {
        return;
    }
    const char* p = order;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == ',') {
            p++;
        }
        if (!*p) {
            break;
        }
        const char* seg_start = p;
        while (*p && *p != ',') {
            p++;
        }
        const char* seg_end = p;
        while (seg_end > seg_start && (seg_end[-1] == ' ' || seg_end[-1] == '\t')) {
            seg_end--;
        }
        const char* id_end = seg_start;
        while (id_end < seg_end && *id_end != ' ' && *id_end != '\t') {
            id_end++;
        }
        size_t id_len = (size_t)(id_end - seg_start);
        if (id_len == 0 || id_len >= 128) {
            continue;
        }
        char id_buf[128];
        memcpy(id_buf, seg_start, id_len);
        id_buf[id_len] = '\0';
        if (!corm_is_valid_identifier(id_buf)) {
            continue;
        }
        bool        is_desc = false;
        const char* dir = id_end;
        while (dir < seg_end && (*dir == ' ' || *dir == '\t')) {
            dir++;
        }
        if (dir < seg_end) {
            size_t dir_len = (size_t)(seg_end - dir);
            if (dir_len == 4 && (dir[0] == 'D' || dir[0] == 'd') &&
                (dir[1] == 'E' || dir[1] == 'e') && (dir[2] == 'S' || dir[2] == 's') &&
                (dir[3] == 'C' || dir[3] == 'c')) {
                is_desc = true;
            }
        }
        if (q->order_count >= q->order_cap) {
            int                new_cap = q->order_cap == 0 ? 4 : q->order_cap * 2;
            corm_order_item_t* next = (corm_order_item_t*)corm_ctx_realloc(
                q->db, q->order_items, (size_t)new_cap * sizeof(corm_order_item_t));
            if (!next) {
                return;
            }
            q->order_items = next;
            q->order_cap = new_cap;
        }
        char* copy = corm_ctx_strdup(q->db, id_buf);
        if (!copy) {
            return;
        }
        q->order_items[q->order_count].field = copy;
        q->order_items[q->order_count].desc = is_desc;
        q->order_count++;
    }
}

static void
query_parse_select_fields(corm_query_t* q, const char* columns)
{
    query_clear_select_fields(q);
    if (!columns || !*columns || strcmp(columns, "*") == 0) {
        return;
    }
    const char* p = columns;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == ',') {
            p++;
        }
        if (!*p) {
            break;
        }
        const char* start = p;
        while (*p && *p != ',') {
            p++;
        }
        const char* end = p;
        while (end > start && (end[-1] == ' ' || end[-1] == '\t')) {
            end--;
        }
        size_t len = (size_t)(end - start);
        if (len == 0 || len >= 128) {
            query_clear_select_fields(q);
            return;
        }
        char id_buf[128];
        memcpy(id_buf, start, len);
        id_buf[len] = '\0';
        if (!corm_is_valid_identifier(id_buf)) {
            query_clear_select_fields(q);
            return;
        }
        if (q->select_field_count >= q->select_field_cap) {
            int    new_cap = q->select_field_cap == 0 ? 8 : q->select_field_cap * 2;
            char** next =
                (char**)corm_ctx_realloc(q->db, q->select_fields, (size_t)new_cap * sizeof(char*));
            if (!next) {
                return;
            }
            q->select_fields = next;
            q->select_field_cap = new_cap;
        }
        char* copy = corm_ctx_strdup(q->db, id_buf);
        if (!copy) {
            return;
        }
        q->select_fields[q->select_field_count++] = copy;
    }
}

void
corm_query_free_structured_fields(corm_query_t* q)
{
    if (!q) {
        return;
    }
    query_clear_set_items(q);
    corm_ctx_free(q->db, q->set_items);
    q->set_items = NULL;
    q->set_cap = 0;

    query_clear_order_items(q);
    corm_ctx_free(q->db, q->order_items);
    q->order_items = NULL;
    q->order_cap = 0;

    query_clear_select_fields(q);
    corm_ctx_free(q->db, q->select_fields);
    q->select_fields = NULL;
    q->select_field_cap = 0;

    for (int i = 0; i < q->preload_count; i++) {
        corm_ctx_free(q->db, q->preloads[i].path);
    }
    corm_ctx_free(q->db, q->preloads);
    q->preloads = NULL;
    q->preload_count = 0;
    q->preload_cap = 0;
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
    corm_strbuf_free(&q->last_build_sql);
    corm_strbuf_free(&q->last_exec_sql);
    corm_expr_free(q->expr_where);
    for (int i = 0; i < q->param_count; i++) {
        corm_param_free(&q->params[i]);
    }
    corm_ctx_free(q->db, q->params);
    for (int i = 0; i < q->cte_count; i++) {
        corm_ctx_free(q->db, q->ctes[i].name);
        corm_ctx_free(q->db, q->ctes[i].sql);
        for (int j = 0; j < q->ctes[i].param_count; j++) {
            corm_param_free(&q->ctes[i].params[j]);
        }
        corm_ctx_free(q->db, q->ctes[i].params);
    }
    corm_ctx_free(q->db, q->ctes);
    corm_query_free_structured_fields(q);
    corm_ctx_free(q->db, q);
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
    q->unscoped = false;
    q->no_cache = false;
    q->lock_mode = CORM_LOCK_NONE;
    q->table_override[0] = '\0';
    for (int i = 0; i < q->preload_count; i++) {
        corm_ctx_free(q->db, q->preloads[i].path);
    }
    q->preload_count = 0;
    for (int i = 0; i < q->param_count; i++) {
        corm_param_free(&q->params[i]);
    }
    q->param_count = 0;
    query_clear_set_items(q);
    query_clear_order_items(q);
    query_clear_select_fields(q);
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
    corm_strbuf_clear(&q->last_build_sql);
    corm_strbuf_clear(&q->last_exec_sql);
    corm_expr_free(q->expr_where);
    q->expr_where = NULL;
    q->expr_bound_count = 0;
    q->build_err = CORM_OK;
    q->query_depth = 0;
    q->join_count = 0;
    q->subquery_count = 0;

    for (int i = 0; i < q->cte_count; i++) {
        corm_ctx_free(q->db, q->ctes[i].name);
        corm_ctx_free(q->db, q->ctes[i].sql);
        for (int j = 0; j < q->ctes[i].param_count; j++) {
            corm_param_free(&q->ctes[i].params[j]);
        }
        corm_ctx_free(q->db, q->ctes[i].params);
    }
    q->cte_count = 0;
}

corm_query_t*
corm_query_op(corm_query_t* q, corm_query_op_t op)
{
    if (!q) {
        return NULL;
    }
    q->op = op;
    return q;
}

corm_query_t*
corm_query_select(corm_query_t* q, const char* columns)
{
    if (!q) {
        return NULL;
    }
    if (!columns) {
        query_set_err(q, CORM_ERR_NULL);
        return q;
    }
    /* SELECT column lists reach raw SQL text; reject anything that is not a
     * column list (extra clauses, comments, semicolons, injected DDL). */
    if (!corm_is_valid_select_clause(columns)) {
        query_set_err(q, CORM_ERR_TYPE);
        return q;
    }
    corm_strbuf_clear(&q->select_cols);
    query_append_str(q, &q->select_cols, columns);
    query_parse_select_fields(q, columns);
    return q;
}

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

corm_query_t*
corm_query_distinct(corm_query_t* q)
{
    if (!q) {
        return NULL;
    }
    q->distinct = true;
    return q;
}

corm_query_t*
corm_query_unscoped(corm_query_t* q)
{
    if (!q) {
        return NULL;
    }
    q->unscoped = true;
    return q;
}

corm_query_t*
corm_query_no_cache(corm_query_t* q)
{
    if (!q) {
        return NULL;
    }
    q->no_cache = true;
    return q;
}

corm_query_t*
corm_query_table(corm_query_t* q, const char* table_name)
{
    if (!q) {
        return NULL;
    }
    if (!table_name || !table_name[0]) {
        query_set_err(q, CORM_ERR_NULL);
        return q;
    }
    size_t len = strlen(table_name);
    if (len >= sizeof(q->table_override) || !corm_is_simple_identifier(table_name)) {
        query_set_err(q, CORM_ERR_TYPE);
        return q;
    }
    memcpy(q->table_override, table_name, len + 1);
    return q;
}

corm_query_t*
corm_query_scope(corm_query_t* q, corm_scope_fn fn, void* ctx)
{
    if (!q) {
        return NULL;
    }
    if (!fn) {
        query_set_err(q, CORM_ERR_NULL);
        return q;
    }
    corm_query_t* res = fn(q, ctx);
    return res ? res : q;
}

corm_query_t*
corm_query_lock(corm_query_t* q, corm_lock_mode_t mode)
{
    if (!q) {
        return NULL;
    }
    if (mode < CORM_LOCK_NONE || mode > CORM_LOCK_SHARE_SKIP_LOCKED) {
        query_set_err(q, CORM_ERR_TYPE);
        return q;
    }
    q->lock_mode = mode;
    return q;
}

corm_query_t*
corm_query_join(corm_query_t* q, const char* join_clause)
{
    if (!q) {
        return NULL;
    }
    if (!join_clause) {
        query_set_err(q, CORM_ERR_NULL);
        return q;
    }
    if (!corm_is_valid_join_clause(join_clause)) {
        query_set_err(q, CORM_ERR_TYPE);
        return q;
    }
    int max_join = q->db->config.max_query_complexity > 0 ? q->db->config.max_query_complexity : 64;
    if (q->join_count >= max_join) {
        query_set_err(q, CORM_ERR_BOUNDS);
        return q;
    }
    q->join_count++;
    if (q->joins.len > 0 && !query_append_str(q, &q->joins, " ")) {
        return q;
    }
    query_append_str(q, &q->joins, join_clause);
    return q;
}

corm_query_t*
corm_query_order(corm_query_t* q, const char* order)
{
    if (!q) {
        return NULL;
    }
    if (!order) {
        query_set_err(q, CORM_ERR_NULL);
        return q;
    }
    if (!corm_is_valid_order_clause(order)) {
        query_set_err(q, CORM_ERR_TYPE);
        return q;
    }
    if (q->order.len > 0 && !query_append_str(q, &q->order, ", ")) {
        return q;
    }
    if (!query_append_str(q, &q->order, order)) {
        return q;
    }
    query_parse_order_clause(q, order);
    return q;
}

corm_query_t*
corm_query_group(corm_query_t* q, const char* group)
{
    if (!q) {
        return NULL;
    }
    if (!group) {
        query_set_err(q, CORM_ERR_NULL);
        return q;
    }
    if (!corm_is_valid_group_clause(group)) {
        query_set_err(q, CORM_ERR_TYPE);
        return q;
    }
    if (q->group.len > 0 && !query_append_str(q, &q->group, ", ")) {
        return q;
    }
    query_append_str(q, &q->group, group);
    return q;
}

corm_query_t*
corm_query_having(corm_query_t* q, const char* condition)
{
    if (!q) {
        return NULL;
    }
    if (!condition) {
        query_set_err(q, CORM_ERR_NULL);
        return q;
    }
    if (!corm_is_valid_having_clause(condition)) {
        query_set_err(q, CORM_ERR_TYPE);
        return q;
    }
    if (q->having.len > 0 && !query_append_str(q, &q->having, " AND ")) {
        return q;
    }
    query_append_str(q, &q->having, condition);
    return q;
}

corm_query_t*
corm_query_limit(corm_query_t* q, int limit)
{
    if (!q) {
        return NULL;
    }
    if (limit < 0) {
        query_set_err(q, CORM_ERR_BOUNDS);
        return q;
    }
    q->limit = limit;
    return q;
}

corm_query_t*
corm_query_offset(corm_query_t* q, int offset)
{
    if (!q) {
        return NULL;
    }
    if (offset < 0) {
        query_set_err(q, CORM_ERR_BOUNDS);
        return q;
    }
    q->offset = offset;
    return q;
}

corm_query_t*
corm_query_bind(corm_query_t* q, corm_value_t val)
{
    if (!q) {
        return NULL;
    }
    if (q->param_count >= q->param_cap) {
        int           new_cap = q->param_cap == 0 ? 8 : q->param_cap * 2;
        corm_value_t* new_params =
            corm_ctx_realloc(q->db, q->params, (size_t)new_cap * sizeof(corm_value_t));
        if (!new_params) {
            query_set_err(q, CORM_ERR_NOMEM);
            return q;
        }
        q->params = new_params;
        q->param_cap = new_cap;
    }
    if (!corm_param_deep_copy(&val)) {
        query_set_err(q, CORM_ERR_NOMEM);
        return q;
    }
    q->params[q->param_count++] = val;
    return q;
}

corm_query_t*
corm_query_set(corm_query_t* q, const char* field, corm_value_t val)
{
    if (!q) {
        return NULL;
    }
    if (q->set_raw_expr) {
        /* Raw expr SET terms carry no structured metadata for non-SQL backends
         * (e.g. MongoDB $set documents); mixing them with structured set()
         * would silently drop the raw term. Fail closed instead. */
        query_set_err(q, CORM_ERR_UNSUPPORTED);
        return q;
    }
    if (!field) {
        query_set_err(q, CORM_ERR_NULL);
        return q;
    }
    if (!corm_is_valid_identifier(field)) {
        query_set_err(q, CORM_ERR_TYPE);
        return q;
    }
    if (q->set_clause.len > 0 && !query_append_str(q, &q->set_clause, ", ")) {
        return q;
    }
    if (!query_append_str(q, &q->set_clause, field)) {
        return q;
    }
    if (!query_append_str(q, &q->set_clause, " = ?")) {
        return q;
    }
    corm_query_bind(q, val);
    query_append_set_item(q, field, val);
    return q;
}

corm_query_t*
corm_query_set_raw(corm_query_t* q, const char* clause)
{
    if (!q) {
        return q;
    }
    corm_strbuf_clear(&q->set_clause);
    query_clear_set_items(q);
    if (clause) {
        corm_strbuf_append(&q->set_clause, clause);
    }
    return q;
}

corm_query_t*
corm_query_set_expr(corm_query_t* q, const char* field, const char* expr)
{
    if (!q) {
        return NULL;
    }
    if (!field || !expr) {
        query_set_err(q, CORM_ERR_NULL);
        return q;
    }
    if (!corm_is_valid_identifier(field)) {
        query_set_err(q, CORM_ERR_TYPE);
        return q;
    }
    if (!corm_is_valid_set_expr(expr)) {
        query_set_err(q, CORM_ERR_TYPE);
        return q;
    }
    if (q->set_count > 0) {
        /* Previously this cleared set_items while set_clause kept growing, so
         * the MongoDB $set document (built only from set_items) silently lost
         * every earlier structured set(). Fail closed instead. */
        query_set_err(q, CORM_ERR_UNSUPPORTED);
        return q;
    }
    q->set_raw_expr = true;
    if (q->set_clause.len > 0 && !query_append_str(q, &q->set_clause, ", ")) {
        return q;
    }
    if (!query_append_str(q, &q->set_clause, field) ||
        !query_append_str(q, &q->set_clause, " = ") || !query_append_str(q, &q->set_clause, expr)) {
        return q;
    }
    return q;
}

corm_query_t*
corm_query_preload(corm_query_t* q, const char* relation_name)
{
    return corm_query_preload_scoped(q, relation_name, NULL, NULL);
}

corm_query_t*
corm_query_on_conflict(corm_query_t* q, const char* constraint_cols, const char* action)
{
    if (!q) {
        return NULL;
    }
    if (constraint_cols && (!corm_is_valid_conflict_cols(constraint_cols) ||
                            (action && !corm_is_valid_conflict_action(action)))) {
        query_set_err(q, CORM_ERR_TYPE);
        return q;
    }
    corm_strbuf_clear(&q->conflict_cols);
    corm_strbuf_clear(&q->conflict_action);
    if (constraint_cols) {
        if (!query_append_str(q, &q->conflict_cols, constraint_cols)) {
            return q;
        }
    }
    if (action) {
        if (!query_append_str(q, &q->conflict_action, action)) {
            corm_strbuf_clear(&q->conflict_cols);
            return q;
        }
    }
    return q;
}

corm_query_t*
corm_query_returning(corm_query_t* q, const char* columns)
{
    if (!q) {
        return NULL;
    }
    if (columns && !corm_is_valid_returning_clause(columns)) {
        query_set_err(q, CORM_ERR_TYPE);
        return q;
    }
    corm_strbuf_clear(&q->returning);
    if (columns) {
        if (!query_append_str(q, &q->returning, columns)) {
            return q;
        }
    }
    return q;
}

const char*
corm_query_effective_table(const corm_query_t* q)
{
    if (!q) {
        return NULL;
    }
    if (q->table_override[0] != '\0') {
        return q->table_override;
    }
    return q->model ? q->model->table_name : NULL;
}

corm_err_t
corm_query_error(const corm_query_t* q)
{
    return q ? q->build_err : CORM_ERR_NULL;
}

int
corm_query_param_count(const corm_query_t* q)
{
    return q ? q->param_count : 0;
}
