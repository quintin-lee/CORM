#include "internal/corm_internal.h"
#include "corm/expr.h"
#include <stdlib.h>
#include <string.h>

/* ── Query builder ── */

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
        corm_free(q->set_items[i].field);
        corm_param_free(&q->set_items[i].value);
    }
    q->set_count = 0;
}

static void
query_clear_order_items(corm_query_t* q)
{
    for (int i = 0; i < q->order_count; i++) {
        corm_free(q->order_items[i].field);
    }
    q->order_count = 0;
}

static void
query_clear_select_fields(corm_query_t* q)
{
    for (int i = 0; i < q->select_field_count; i++) {
        corm_free(q->select_fields[i]);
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
        corm_set_item_t* next =
            (corm_set_item_t*)corm_realloc(q->set_items, (size_t)new_cap * sizeof(corm_set_item_t));
        if (!next) {
            query_set_err(q, CORM_ERR_NOMEM);
            return;
        }
        q->set_items = next;
        q->set_cap = new_cap;
    }
    char* field_copy = corm_strdup(field);
    if (!field_copy) {
        query_set_err(q, CORM_ERR_NOMEM);
        return;
    }
    corm_value_t val_copy = val;
    if (!corm_param_deep_copy(&val_copy)) {
        corm_free(field_copy);
        query_set_err(q, CORM_ERR_NOMEM);
        return;
    }
    q->set_items[q->set_count].field = field_copy;
    q->set_items[q->set_count].value = val_copy;
    q->set_count++;
}

static bool
query_ci_eq(const char* s, size_t len, const char* kw)
{
    size_t kwlen = strlen(kw);
    if (len != kwlen) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char a = (unsigned char)s[i];
        unsigned char b = (unsigned char)kw[i];
        if (a >= 'A' && a <= 'Z') {
            a = (unsigned char)(a - 'A' + 'a');
        }
        if (b >= 'A' && b <= 'Z') {
            b = (unsigned char)(b - 'A' + 'a');
        }
        if (a != b) {
            return false;
        }
    }
    return true;
}

static bool
query_is_ws(char c)
{
    return c == ' ' || c == '\t';
}

static const char*
query_skip_ws(const char* p)
{
    while (*p && query_is_ws(*p)) {
        p++;
    }
    return p;
}

bool
corm_is_valid_returning_clause(const char* s)
{
    if (!s) {
        return false;
    }
    const char* p = query_skip_ws(s);
    const char* end = p + strlen(p);
    while (end > p && query_is_ws(end[-1])) {
        end--;
    }
    if (end == p) {
        return false;
    }
    if ((size_t)(end - p) == 1 && *p == '*') {
        return true;
    }

    int count = 0;
    while (p < end) {
        const char* comma = p;
        while (comma < end && *comma != ',') {
            comma++;
        }
        const char* tok_start = query_skip_ws(p);
        const char* tok_end = comma;
        while (tok_end > tok_start && query_is_ws(tok_end[-1])) {
            tok_end--;
        }
        size_t len = (size_t)(tok_end - tok_start);
        if (len == 0 || len >= 128) {
            return false;
        }
        char buf[128];
        memcpy(buf, tok_start, len);
        buf[len] = '\0';
        if (!corm_is_valid_identifier(buf)) {
            return false;
        }
        count++;
        if (comma == end) {
            break;
        }
        p = comma + 1;
        if (p == end) {
            return false; /* Trailing comma */
        }
    }
    return count > 0;
}

bool
corm_is_valid_order_clause(const char* s)
{
    if (!s) {
        return false;
    }
    const char* p = query_skip_ws(s);
    const char* end = p + strlen(p);
    while (end > p && query_is_ws(end[-1])) {
        end--;
    }
    if (end == p) {
        return false;
    }

    int count = 0;
    while (p < end) {
        const char* comma = p;
        while (comma < end && *comma != ',') {
            comma++;
        }
        const char* seg_start = query_skip_ws(p);
        const char* seg_end = comma;
        while (seg_end > seg_start && query_is_ws(seg_end[-1])) {
            seg_end--;
        }
        if (seg_end == seg_start) {
            return false;
        }
        const char* tok_end = seg_start;
        while (tok_end < seg_end && !query_is_ws(*tok_end)) {
            tok_end++;
        }
        size_t id_len = (size_t)(tok_end - seg_start);
        if (id_len == 0 || id_len >= 128) {
            return false;
        }
        char id_buf[128];
        memcpy(id_buf, seg_start, id_len);
        id_buf[id_len] = '\0';
        if (!corm_is_valid_identifier(id_buf)) {
            return false;
        }

        const char* cur = tok_end;
        while (cur < seg_end && query_is_ws(*cur)) {
            cur++;
        }
        if (cur < seg_end) {
            const char* w1_end = cur;
            while (w1_end < seg_end && !query_is_ws(*w1_end)) {
                w1_end++;
            }
            size_t w1_len = (size_t)(w1_end - cur);
            if (query_ci_eq(cur, w1_len, "asc") || query_ci_eq(cur, w1_len, "desc")) {
                cur = w1_end;
                while (cur < seg_end && query_is_ws(*cur)) {
                    cur++;
                }
            }
        }
        if (cur < seg_end) {
            const char* w2_end = cur;
            while (w2_end < seg_end && !query_is_ws(*w2_end)) {
                w2_end++;
            }
            if (!query_ci_eq(cur, (size_t)(w2_end - cur), "nulls")) {
                return false;
            }
            cur = w2_end;
            while (cur < seg_end && query_is_ws(*cur)) {
                cur++;
            }
            const char* w3_end = cur;
            while (w3_end < seg_end && !query_is_ws(*w3_end)) {
                w3_end++;
            }
            size_t w3_len = (size_t)(w3_end - cur);
            if (!query_ci_eq(cur, w3_len, "first") && !query_ci_eq(cur, w3_len, "last")) {
                return false;
            }
            cur = w3_end;
            while (cur < seg_end && query_is_ws(*cur)) {
                cur++;
            }
        }
        if (cur != seg_end) {
            return false;
        }

        count++;
        if (comma == end) {
            break;
        }
        p = comma + 1;
        if (p == end) {
            return false;
        }
    }
    return count > 0;
}

bool
corm_is_valid_conflict_cols(const char* s)
{
    if (!s) {
        return false;
    }
    const char* p = query_skip_ws(s);
    const char* end = p + strlen(p);
    while (end > p && query_is_ws(end[-1])) {
        end--;
    }
    if (end == p) {
        return false;
    }

    int count = 0;
    while (p < end) {
        const char* comma = p;
        while (comma < end && *comma != ',') {
            comma++;
        }
        const char* tok_start = query_skip_ws(p);
        const char* tok_end = comma;
        while (tok_end > tok_start && query_is_ws(tok_end[-1])) {
            tok_end--;
        }
        size_t len = (size_t)(tok_end - tok_start);
        if (len == 0 || len >= 128) {
            return false;
        }
        char buf[128];
        memcpy(buf, tok_start, len);
        buf[len] = '\0';
        if (!corm_is_simple_identifier(buf)) {
            return false;
        }
        count++;
        if (comma == end) {
            break;
        }
        p = comma + 1;
        if (p == end) {
            return false;
        }
    }
    return count > 0;
}

static bool
query_parse_conflict_rhs(const char** pp)
{
    const char* p = query_skip_ws(*pp);
    if (!*p) {
        return false;
    }

    if (*p == '?') {
        p++;
        *pp = p;
        return true;
    }

    if (*p == '\'') {
        p++;
        while (*p) {
            if (*p == '\'') {
                if (p[1] == '\'') {
                    p += 2;
                    continue;
                }
                p++;
                *pp = p;
                return true;
            }
            p++;
        }
        return false;
    }

    if ((*p >= '0' && *p <= '9') || ((*p == '+' || *p == '-') && p[1] >= '0' && p[1] <= '9')) {
        if (*p == '+' || *p == '-') {
            p++;
        }
        while (*p >= '0' && *p <= '9') {
            p++;
        }
        if (*p == '.') {
            p++;
            if (*p < '0' || *p > '9') {
                return false;
            }
            while (*p >= '0' && *p <= '9') {
                p++;
            }
        }
        *pp = p;
        return true;
    }

    /* Identifier / excluded.col / NULL / TRUE / FALSE / VALUES(col) */
    const char* tok = p;
    while ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') ||
           *p == '_' || *p == '.') {
        p++;
    }
    size_t tok_len = (size_t)(p - tok);
    if (tok_len == 0 || tok_len >= 128) {
        return false;
    }
    if (query_ci_eq(tok, tok_len, "values")) {
        const char* lp = query_skip_ws(p);
        if (*lp != '(') {
            return false;
        }
        const char* col_start = query_skip_ws(lp + 1);
        const char* col_end = col_start;
        while ((*col_end >= 'a' && *col_end <= 'z') || (*col_end >= 'A' && *col_end <= 'Z') ||
               (*col_end >= '0' && *col_end <= '9') || *col_end == '_') {
            col_end++;
        }
        size_t clen = (size_t)(col_end - col_start);
        if (clen == 0 || clen >= 128) {
            return false;
        }
        char cbuf[128];
        memcpy(cbuf, col_start, clen);
        cbuf[clen] = '\0';
        if (!corm_is_simple_identifier(cbuf)) {
            return false;
        }
        const char* rp = query_skip_ws(col_end);
        if (*rp != ')') {
            return false;
        }
        *pp = rp + 1;
        return true;
    }

    char ibuf[128];
    memcpy(ibuf, tok, tok_len);
    ibuf[tok_len] = '\0';
    if (!corm_is_valid_identifier(ibuf)) {
        return false;
    }
    *pp = p;
    return true;
}

bool
corm_is_valid_conflict_action(const char* s)
{
    if (!s) {
        return false;
    }
    const char* p = query_skip_ws(s);
    const char* end = p + strlen(p);
    while (end > p && query_is_ws(end[-1])) {
        end--;
    }
    if (end == p) {
        return false;
    }
    if (query_ci_eq(p, (size_t)(end - p), "do nothing")) {
        return true;
    }

    /* Optional "DO UPDATE SET " prefix */
    const char* cur = p;
    if ((size_t)(end - cur) >= 13) {
        const char* w1_end = cur;
        while (w1_end < end && !query_is_ws(*w1_end)) {
            w1_end++;
        }
        if (query_ci_eq(cur, (size_t)(w1_end - cur), "do")) {
            const char* w2 = query_skip_ws(w1_end);
            const char* w2_end = w2;
            while (w2_end < end && !query_is_ws(*w2_end)) {
                w2_end++;
            }
            const char* w3 = query_skip_ws(w2_end);
            const char* w3_end = w3;
            while (w3_end < end && !query_is_ws(*w3_end)) {
                w3_end++;
            }
            if (!query_ci_eq(w2, (size_t)(w2_end - w2), "update") ||
                !query_ci_eq(w3, (size_t)(w3_end - w3), "set") || w3_end >= end ||
                !query_is_ws(*w3_end)) {
                return false;
            }
            cur = query_skip_ws(w3_end);
        }
    }

    int count = 0;
    while (cur < end) {
        cur = query_skip_ws(cur);
        const char* lhs = cur;
        while (cur < end && !query_is_ws(*cur) && *cur != '=') {
            cur++;
        }
        size_t lhs_len = (size_t)(cur - lhs);
        if (lhs_len == 0 || lhs_len >= 128) {
            return false;
        }
        char lbuf[128];
        memcpy(lbuf, lhs, lhs_len);
        lbuf[lhs_len] = '\0';
        if (!corm_is_simple_identifier(lbuf)) {
            return false;
        }
        cur = query_skip_ws(cur);
        if (cur >= end || *cur != '=') {
            return false;
        }
        cur++;
        if (!query_parse_conflict_rhs(&cur)) {
            return false;
        }
        count++;
        cur = query_skip_ws(cur);
        if (cur == end) {
            break;
        }
        if (*cur != ',') {
            return false;
        }
        cur++;
        if (query_skip_ws(cur) >= end) {
            return false; /* Trailing comma */
        }
    }
    return count > 0;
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
            corm_order_item_t* next = (corm_order_item_t*)corm_realloc(
                q->order_items, (size_t)new_cap * sizeof(corm_order_item_t));
            if (!next) {
                return;
            }
            q->order_items = next;
            q->order_cap = new_cap;
        }
        char* copy = corm_strdup(id_buf);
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
            char** next = (char**)corm_realloc(q->select_fields, (size_t)new_cap * sizeof(char*));
            if (!next) {
                return;
            }
            q->select_fields = next;
            q->select_field_cap = new_cap;
        }
        char* copy = corm_strdup(id_buf);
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
    corm_free(q->set_items);
    q->set_items = NULL;
    q->set_cap = 0;

    query_clear_order_items(q);
    corm_free(q->order_items);
    q->order_items = NULL;
    q->order_cap = 0;

    query_clear_select_fields(q);
    corm_free(q->select_fields);
    q->select_fields = NULL;
    q->select_field_cap = 0;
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
    corm_free(q->params);
    corm_query_free_structured_fields(q);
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
    q->unscoped = false;
    q->no_cache = false;
    q->preload_rel[0] = '\0';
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
        corm_value_t* new_params = corm_realloc(q->params, (size_t)new_cap * sizeof(corm_value_t));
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
    query_clear_set_items(q);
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
    if (!q) {
        return NULL;
    }
    if (!relation_name) {
        query_set_err(q, CORM_ERR_NULL);
        return q;
    }
    snprintf(q->preload_rel, sizeof(q->preload_rel), "%s", relation_name);
    return q;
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

/* ── SQL fragment validation for raw-clause APIs ── */

/* Check if a keyword appears at a word boundary (case-insensitive). */
static bool
kw_at_boundary(const char* s, const char* kw)
{
    size_t      kwlen = strlen(kw);
    const char* p = s;
    while ((p = strstr(p, kw)) != NULL) {
        bool left_ok =
            (p == s || !((p[-1] >= 'a' && p[-1] <= 'z') || (p[-1] >= 'A' && p[-1] <= 'Z') ||
                         (p[-1] >= '0' && p[-1] <= '9') || p[-1] == '_'));
        const char* right = p + kwlen;
        bool        right_ok = (*right == '\0' ||
                         !((*right >= 'a' && *right <= 'z') || (*right >= 'A' && *right <= 'Z') ||
                           (*right >= '0' && *right <= '9') || *right == '_'));
        if (left_ok && right_ok) {
            return true;
        }
        p += kwlen;
    }
    return false;
}

/* Reject DDL/DML keywords that could be used for injection. */
static bool
has_dangerous_keyword(const char* s)
{
    const char* dangerous[] = {"SELECT",
                               "INSERT",
                               "UPDATE",
                               "DELETE",
                               "DROP",
                               "ALTER",
                               "CREATE",
                               "EXEC",
                               "EXECUTE",
                               "UNION",
                               "INTO",
                               "FROM",
                               NULL};
    for (int i = 0; dangerous[i] != NULL; i++) {
        if (kw_at_boundary(s, dangerous[i])) {
            return true;
        }
    }
    return false;
}

/* Validate a raw JOIN clause. Allows JOIN keywords, identifiers, comments,
 * string literals, operators. Rejects semicolons and DDL/DML keywords. */
bool
corm_is_valid_join_clause(const char* s)
{
    if (!s || !*s) {
        return false;
    }
    if (strchr(s, ';') != NULL) {
        return false;
    }
    if (has_dangerous_keyword(s)) {
        return false;
    }

    const char* p = s;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') {
            p++;
        }
        if (!*p) {
            break;
        }
        /* Comments: dash-dash, slash-star, hash (MySQL) */
        if (p[0] == '-' && p[1] == '-') {
            while (*p && *p != '\n') {
                p++;
            }
            continue;
        }
        if (p[0] == '/' && p[1] == '*') {
            p += 2;
            while (*p && !(p[0] == '*' && p[1] == '/')) {
                p++;
            }
            if (*p) {
                p += 2;
            }
            continue;
        }
        if (*p == '#') {
            while (*p && *p != '\n') {
                p++;
            }
            continue;
        }
        if (*p == '\'' || *p == '"' || *p == '`') {
            char quote = *p++;
            while (*p && *p != quote) {
                if (*p == '\\' && p[1]) {
                    p += 2;
                } else {
                    p++;
                }
            }
            if (*p != quote) {
                return false;
            }
            p++;
            continue;
        }
        if (*p == '?') {
            p++;
            continue;
        }
        if (*p == '(' || *p == ')' || *p == ',' || *p == '.' || *p == '=' || *p == '<' ||
            *p == '>' || *p == '!' || *p == '+' || *p == '-' || *p == '*' || *p == '/') {
            p++;
            continue;
        }
        if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || *p == '_') {
            const char* start = p;
            while ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
                   (*p >= '0' && *p <= '9') || *p == '_') {
                p++;
            }
            size_t len = (size_t)(p - start);
            if (len >= 128) {
                return false;
            }
            char buf[128];
            memcpy(buf, start, len);
            buf[len] = '\0';
            if (!corm_is_simple_identifier(buf)) {
                return false;
            }
            continue;
        }
        return false;
    }
    return true;
}

bool
corm_is_valid_group_clause(const char* s)
{
    if (!s || !*s) {
        return false;
    }
    if (strchr(s, ';') != NULL) {
        return false;
    }
    if (has_dangerous_keyword(s)) {
        return false;
    }

    const char* p = s;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') {
            p++;
        }
        if (!*p) {
            break;
        }
        if (p[0] == '-' && p[1] == '-') {
            while (*p && *p != '\n') {
                p++;
            }
            continue;
        }
        if (p[0] == '/' && p[1] == '*') {
            p += 2;
            while (*p && !(p[0] == '*' && p[1] == '/')) {
                p++;
            }
            if (*p) {
                p += 2;
            }
            continue;
        }
        if (*p == '#') {
            while (*p && *p != '\n') {
                p++;
            }
            continue;
        }
        if (*p == '\'' || *p == '"' || *p == '`') {
            char quote = *p++;
            while (*p && *p != quote) {
                if (*p == '\\' && p[1]) {
                    p += 2;
                } else {
                    p++;
                }
            }
            if (*p != quote) {
                return false;
            }
            p++;
            continue;
        }
        if (*p == '(' || *p == ')' || *p == ',' || *p == '.' || *p == '?') {
            p++;
            continue;
        }
        if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || *p == '_') {
            const char* start = p;
            while ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
                   (*p >= '0' && *p <= '9') || *p == '_') {
                p++;
            }
            size_t len = (size_t)(p - start);
            if (len == 0 || len >= 128) {
                return false;
            }
            char buf[128];
            memcpy(buf, start, len);
            buf[len] = '\0';
            if (!corm_is_simple_identifier(buf)) {
                return false;
            }
            continue;
        }
        return false;
    }
    return true;
}

bool
corm_is_valid_having_clause(const char* s)
{
    if (!s || !*s) {
        return false;
    }
    if (strchr(s, ';') != NULL) {
        return false;
    }
    if (has_dangerous_keyword(s)) {
        return false;
    }

    const char* p = s;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') {
            p++;
        }
        if (!*p) {
            break;
        }
        if (p[0] == '-' && p[1] == '-') {
            while (*p && *p != '\n') {
                p++;
            }
            continue;
        }
        if (p[0] == '/' && p[1] == '*') {
            p += 2;
            while (*p && !(p[0] == '*' && p[1] == '/')) {
                p++;
            }
            if (*p) {
                p += 2;
            }
            continue;
        }
        if (*p == '#') {
            while (*p && *p != '\n') {
                p++;
            }
            continue;
        }
        if (*p == '\'' || *p == '"' || *p == '`') {
            char quote = *p++;
            while (*p && *p != quote) {
                if (*p == '\\' && p[1]) {
                    p += 2;
                } else {
                    p++;
                }
            }
            if (*p != quote) {
                return false;
            }
            p++;
            continue;
        }
        if (*p == '?' || *p == '(' || *p == ')' || *p == ',' || *p == '.' || *p == '=' ||
            *p == '<' || *p == '>' || *p == '!' || *p == '+' || *p == '-' || *p == '*' ||
            *p == '/') {
            p++;
            continue;
        }
        if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || *p == '_') {
            const char* start = p;
            while ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
                   (*p >= '0' && *p <= '9') || *p == '_') {
                p++;
            }
            size_t len = (size_t)(p - start);
            if (len == 0 || len >= 128) {
                return false;
            }
            char buf[128];
            memcpy(buf, start, len);
            buf[len] = '\0';
            if (!corm_is_simple_identifier(buf)) {
                return false;
            }
            continue;
        }
        return false;
    }
    return true;
}

bool
corm_is_valid_set_expr(const char* s)
{
    if (!s || !*s) {
        return false;
    }
    if (strchr(s, ';') != NULL) {
        return false;
    }
    if (has_dangerous_keyword(s)) {
        return false;
    }

    const char* p = s;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') {
            p++;
        }
        if (!*p) {
            break;
        }
        if (p[0] == '-' && p[1] == '-') {
            while (*p && *p != '\n') {
                p++;
            }
            continue;
        }
        if (p[0] == '/' && p[1] == '*') {
            p += 2;
            while (*p && !(p[0] == '*' && p[1] == '/')) {
                p++;
            }
            if (*p) {
                p += 2;
            }
            continue;
        }
        if (*p == '#') {
            while (*p && *p != '\n') {
                p++;
            }
            continue;
        }
        if (*p == '\'' || *p == '"' || *p == '`') {
            char quote = *p++;
            while (*p && *p != quote) {
                if (*p == '\\' && p[1]) {
                    p += 2;
                } else {
                    p++;
                }
            }
            if (*p != quote) {
                return false;
            }
            p++;
            continue;
        }
        if (*p == '?' || *p == '(' || *p == ')' || *p == ',' || *p == '.' || *p == '=' ||
            *p == '<' || *p == '>' || *p == '!' || *p == '+' || *p == '-' || *p == '*' ||
            *p == '/') {
            p++;
            continue;
        }
        if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || *p == '_') {
            const char* start = p;
            while ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
                   (*p >= '0' && *p <= '9') || *p == '_') {
                p++;
            }
            size_t len = (size_t)(p - start);
            if (len == 0 || len >= 128) {
                return false;
            }
            char buf[128];
            memcpy(buf, start, len);
            buf[len] = '\0';
            if (!corm_is_simple_identifier(buf)) {
                return false;
            }
            continue;
        }
        return false;
    }
    return true;
}
