#include "corm/expr.h"
#include "internal/corm_internal.h"
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>

/* ── Internal node allocation ── */

static corm_expr_t*
expr_alloc(void)
{
    return (corm_expr_t*)corm_calloc(1, sizeof(corm_expr_t));
}

static void
expr_value_free(corm_value_t* v)
{
    if (!v || v->is_null) {
        return;
    }
    if ((v->type == CORM_TEXT || v->type == CORM_STRING || v->type == CORM_JSON ||
         v->type == CORM_JSONB) &&
        v->v.s) {
        corm_free(v->v.s);
        v->v.s = NULL;
    } else if (v->type == CORM_BLOB && v->v.blob.data) {
        corm_free(v->v.blob.data);
        v->v.blob.data = NULL;
    }
}

static bool
expr_value_deep_copy(corm_value_t* dst, const corm_value_t* src)
{
    *dst = *src;
    if (src->is_null) {
        return true;
    }
    if ((src->type == CORM_TEXT || src->type == CORM_STRING || src->type == CORM_JSON ||
         src->type == CORM_JSONB) &&
        src->v.s) {
        dst->v.s = corm_strdup(src->v.s);
        return dst->v.s != NULL;
    }
    if (src->type == CORM_BLOB) {
        if (src->v.blob.data && src->v.blob.len > 0) {
            void* copy = corm_malloc(src->v.blob.len);
            if (!copy) {
                dst->v.blob.data = NULL;
                return false;
            }
            memcpy(copy, src->v.blob.data, src->v.blob.len);
            dst->v.blob.data = copy;
        } else {
            dst->v.blob.data = NULL;
            dst->v.blob.len = 0;
        }
    }
    return true;
}

static void
expr_free_node(corm_expr_t* e)
{
    if (!e) {
        return;
    }
    switch (e->type) {
    case CORM_EXPR_COLUMN:
        break; /* name is a static string literal passed by caller */
    case CORM_EXPR_LITERAL:
        expr_value_free(&e->data.lit.value);
        break;
    case CORM_EXPR_BINOP:
        corm_expr_free(e->data.bin.left);
        corm_expr_free(e->data.bin.right);
        break;
    case CORM_EXPR_UNOP:
    case CORM_EXPR_NOT:
        corm_expr_free(e->data.unop.operand);
        break;
    case CORM_EXPR_LIST:
        if (e->data.list.items) {
            for (int i = 0; i < e->data.list.count; i++) {
                expr_value_free(&e->data.list.items[i]);
            }
            corm_free(e->data.list.items);
        }
        break;
    }
    corm_free(e);
}

/* ── Literals ── */

corm_expr_t*
corm_expr_column(const char* name)
{
    if (!name || !corm_is_valid_identifier(name)) {
        return NULL;
    }
    corm_expr_t* e = expr_alloc();
    if (!e) {
        return NULL;
    }
    e->type = CORM_EXPR_COLUMN;
    e->data.col.type = CORM_EXPR_COLUMN;
    e->data.col.name = name;
    return e;
}

corm_expr_t*
corm_expr_int(int64_t value)
{
    corm_expr_t* e = expr_alloc();
    if (!e) {
        return NULL;
    }
    e->type = CORM_EXPR_LITERAL;
    e->data.lit.type = CORM_EXPR_LITERAL;
    e->data.lit.value.type = CORM_INT64;
    e->data.lit.value.is_null = false;
    e->data.lit.value.v.i = value;
    return e;
}

corm_expr_t*
corm_expr_double(double value)
{
    corm_expr_t* e = expr_alloc();
    if (!e) {
        return NULL;
    }
    e->type = CORM_EXPR_LITERAL;
    e->data.lit.type = CORM_EXPR_LITERAL;
    e->data.lit.value.type = CORM_DOUBLE;
    e->data.lit.value.is_null = false;
    e->data.lit.value.v.f = value;
    return e;
}

corm_expr_t*
corm_expr_text(const char* value)
{
    if (!value) {
        return corm_expr_null();
    }
    corm_expr_t* e = expr_alloc();
    if (!e) {
        return NULL;
    }
    e->type = CORM_EXPR_LITERAL;
    e->data.lit.type = CORM_EXPR_LITERAL;
    e->data.lit.value.type = CORM_TEXT;
    e->data.lit.value.is_null = false;
    size_t len = strlen(value) + 1;
    char*  copy = (char*)corm_malloc(len);
    if (!copy) {
        corm_free(e);
        return NULL;
    }
    memcpy(copy, value, len);
    e->data.lit.value.v.s = copy;
    return e;
}

corm_expr_t*
corm_expr_blob(const void* data, size_t len)
{
    corm_expr_t* e = expr_alloc();
    if (!e) {
        return NULL;
    }
    e->type = CORM_EXPR_LITERAL;
    e->data.lit.type = CORM_EXPR_LITERAL;
    e->data.lit.value.type = CORM_BLOB;
    e->data.lit.value.is_null = false;
    if (len > 0 && data) {
        void* copy = corm_malloc(len);
        if (!copy) {
            corm_free(e);
            return NULL;
        }
        memcpy(copy, data, len);
        e->data.lit.value.v.blob.data = copy;
        e->data.lit.value.v.blob.len = len;
    } else {
        e->data.lit.value.v.blob.data = NULL;
        e->data.lit.value.v.blob.len = 0;
    }
    return e;
}

corm_expr_t*
corm_expr_bool(bool value)
{
    corm_expr_t* e = expr_alloc();
    if (!e) {
        return NULL;
    }
    e->type = CORM_EXPR_LITERAL;
    e->data.lit.type = CORM_EXPR_LITERAL;
    e->data.lit.value.type = CORM_BOOL;
    e->data.lit.value.is_null = false;
    e->data.lit.value.v.b = value;
    return e;
}

corm_expr_t*
corm_expr_null(void)
{
    corm_expr_t* e = expr_alloc();
    if (!e) {
        return NULL;
    }
    e->type = CORM_EXPR_LITERAL;
    e->data.lit.type = CORM_EXPR_LITERAL;
    e->data.lit.value.type = CORM_INT; /* dummy type — is_null flags it */
    e->data.lit.value.is_null = true;
    return e;
}

/* ── Comparisons ── */

static corm_expr_t*
binop(corm_expr_binop_t op, corm_expr_t* l, corm_expr_t* r)
{
    corm_expr_t* e = expr_alloc();
    if (!e) {
        corm_expr_free(l);
        corm_expr_free(r);
        return NULL;
    }
    e->type = CORM_EXPR_BINOP;
    e->data.bin.type = CORM_EXPR_BINOP;
    e->data.bin.op = op;
    e->data.bin.left = l;
    e->data.bin.right = r;
    return e;
}

corm_expr_t*
corm_expr_eq(corm_expr_t* l, corm_expr_t* r)
{
    return binop(CORM_EXPR_OP_EQ, l, r);
}
corm_expr_t*
corm_expr_ne(corm_expr_t* l, corm_expr_t* r)
{
    return binop(CORM_EXPR_OP_NEQ, l, r);
}
corm_expr_t*
corm_expr_gt(corm_expr_t* l, corm_expr_t* r)
{
    return binop(CORM_EXPR_OP_GT, l, r);
}
corm_expr_t*
corm_expr_ge(corm_expr_t* l, corm_expr_t* r)
{
    return binop(CORM_EXPR_OP_GE, l, r);
}
corm_expr_t*
corm_expr_lt(corm_expr_t* l, corm_expr_t* r)
{
    return binop(CORM_EXPR_OP_LT, l, r);
}
corm_expr_t*
corm_expr_le(corm_expr_t* l, corm_expr_t* r)
{
    return binop(CORM_EXPR_OP_LE, l, r);
}
corm_expr_t*
corm_expr_like(corm_expr_t* l, corm_expr_t* r)
{
    return binop(CORM_EXPR_OP_LIKE, l, r);
}

corm_expr_t*
corm_expr_in(corm_expr_t* col, const corm_value_t* vals, int count)
{
    if (!col || count < 0 || (count > 0 && !vals)) {
        corm_expr_free(col);
        return NULL;
    }
    corm_expr_t* list = expr_alloc();
    if (!list) {
        corm_expr_free(col);
        return NULL;
    }
    list->type = CORM_EXPR_LIST;
    list->data.list.type = CORM_EXPR_LIST;
    list->data.list.count = count;
    if (count > 0) {
        list->data.list.items = (corm_value_t*)corm_calloc((size_t)count, sizeof(corm_value_t));
        if (!list->data.list.items) {
            corm_free(list);
            corm_expr_free(col);
            return NULL;
        }
        for (int i = 0; i < count; i++) {
            if (!expr_value_deep_copy(&list->data.list.items[i], &vals[i])) {
                list->data.list.count = i;
                expr_free_node(list);
                corm_expr_free(col);
                return NULL;
            }
        }
    }
    return binop(CORM_EXPR_OP_IN, col, list);
}

/* ── Logical ── */

corm_expr_t*
corm_expr_and(corm_expr_t* l, corm_expr_t* r)
{
    return binop(CORM_EXPR_OP_AND, l, r);
}
corm_expr_t*
corm_expr_or(corm_expr_t* l, corm_expr_t* r)
{
    return binop(CORM_EXPR_OP_OR, l, r);
}

corm_expr_t*
corm_expr_not(corm_expr_t* op)
{
    corm_expr_t* e = expr_alloc();
    if (!e) {
        corm_expr_free(op);
        return NULL;
    }
    e->type = CORM_EXPR_NOT;
    e->data.unop.type = CORM_EXPR_NOT;
    e->data.unop.op = CORM_EXPR_UNOP_IS_NULL;
    e->data.unop.operand = op;
    return e;
}

/* ── Null tests ── */

static corm_expr_t*
unop(corm_expr_unop_t op, corm_expr_t* operand)
{
    corm_expr_t* e = expr_alloc();
    if (!e) {
        corm_expr_free(operand);
        return NULL;
    }
    e->type = CORM_EXPR_UNOP;
    e->data.unop.type = CORM_EXPR_UNOP;
    e->data.unop.op = op;
    e->data.unop.operand = operand;
    return e;
}

corm_expr_t*
corm_expr_is_null(corm_expr_t* operand)
{
    return unop(CORM_EXPR_UNOP_IS_NULL, operand);
}

corm_expr_t*
corm_expr_is_not_null(corm_expr_t* operand)
{
    return unop(CORM_EXPR_UNOP_IS_NOT_NULL, operand);
}

/* ── SQL generation ── */

/* Render a single corm_value_t (either inlined or ?/$N placeholder). */
static void
expr_render_value(const corm_value_t* v, corm_strbuf_t* sql, corm_backend_type_t bt, int* param_idx)
{
    char ph_buf[16];
    if (v->is_null) {
        corm_strbuf_append(sql, "NULL");
        return;
    }
    switch (v->type) {
    case CORM_INT64:
    case CORM_INT:
        corm_strbuf_appendf(sql, "%" PRId64, v->v.i);
        break;
    case CORM_FLOAT:
        corm_strbuf_appendf(sql, "%g", (double)v->v.f);
        break;
    case CORM_DOUBLE:
        corm_strbuf_appendf(sql, "%g", v->v.f);
        break;
    case CORM_BOOL:
        if (bt == CORM_BACKEND_POSTGRES) {
            corm_strbuf_append(sql, v->v.b ? "TRUE" : "FALSE");
        } else {
            corm_strbuf_append(sql, v->v.b ? "1" : "0");
        }
        break;
    case CORM_TEXT:
    case CORM_STRING:
    case CORM_JSON:
    case CORM_JSONB:
    case CORM_BLOB:
        corm_dialect_placeholder_str(bt, *param_idx, ph_buf, sizeof(ph_buf));
        corm_strbuf_append(sql, ph_buf);
        (*param_idx)++;
        break;
    case CORM_DATETIME:
        corm_strbuf_appendf(sql, "%" PRId64, v->v.i);
        break;
    default:
        corm_strbuf_append(sql, "NULL");
        break;
    }
}

/* Recursive visitor: render expr → sql strbuf with ?/$N placeholders */
static corm_err_t
expr_render(const corm_expr_t* e, corm_strbuf_t* sql, corm_backend_type_t bt, int* param_idx)
{
    if (!e || !sql || !param_idx) {
        return CORM_ERR_NULL;
    }

    switch (e->type) {
    case CORM_EXPR_COLUMN: {
        const char* q = corm_dialect_quote(bt, e->data.col.name);
        corm_strbuf_append(sql, q);
        corm_strbuf_append(sql, e->data.col.name);
        corm_strbuf_append(sql, q);
        break;
    }
    case CORM_EXPR_LITERAL:
        expr_render_value(&e->data.lit.value, sql, bt, param_idx);
        break;
    case CORM_EXPR_LIST:
        corm_strbuf_append(sql, "(");
        for (int i = 0; i < e->data.list.count; i++) {
            if (i > 0) {
                corm_strbuf_append(sql, ", ");
            }
            expr_render_value(&e->data.list.items[i], sql, bt, param_idx);
        }
        corm_strbuf_append(sql, ")");
        break;
    case CORM_EXPR_BINOP: {
        if (e->data.bin.op == CORM_EXPR_OP_IN && e->data.bin.right &&
            e->data.bin.right->type == CORM_EXPR_LIST && e->data.bin.right->data.list.count == 0) {
            corm_strbuf_append(sql, "(1 = 0)");
            break;
        }
        corm_strbuf_append(sql, "(");
        corm_err_t err = expr_render(e->data.bin.left, sql, bt, param_idx);
        if (err) {
            return err;
        }
        switch (e->data.bin.op) {
        case CORM_EXPR_OP_EQ:
            corm_strbuf_append(sql, " = ");
            break;
        case CORM_EXPR_OP_NEQ:
            corm_strbuf_append(sql, " <> ");
            break;
        case CORM_EXPR_OP_GT:
            corm_strbuf_append(sql, " > ");
            break;
        case CORM_EXPR_OP_GE:
            corm_strbuf_append(sql, " >= ");
            break;
        case CORM_EXPR_OP_LT:
            corm_strbuf_append(sql, " < ");
            break;
        case CORM_EXPR_OP_LE:
            corm_strbuf_append(sql, " <= ");
            break;
        case CORM_EXPR_OP_AND:
            corm_strbuf_append(sql, " AND ");
            break;
        case CORM_EXPR_OP_OR:
            corm_strbuf_append(sql, " OR ");
            break;
        case CORM_EXPR_OP_LIKE:
            corm_strbuf_append(sql, " LIKE ");
            break;
        case CORM_EXPR_OP_IN:
            corm_strbuf_append(sql, " IN ");
            break;
        }
        err = expr_render(e->data.bin.right, sql, bt, param_idx);
        if (err) {
            return err;
        }
        corm_strbuf_append(sql, ")");
        break;
    }
    case CORM_EXPR_NOT: {
        corm_strbuf_append(sql, "NOT (");
        corm_err_t err = expr_render(e->data.unop.operand, sql, bt, param_idx);
        if (err) {
            return err;
        }
        corm_strbuf_append(sql, ")");
        break;
    }
    case CORM_EXPR_UNOP: {
        corm_err_t err;
        switch (e->data.unop.op) {
        case CORM_EXPR_UNOP_IS_NULL:
            corm_strbuf_append(sql, "(");
            err = expr_render(e->data.unop.operand, sql, bt, param_idx);
            if (err) {
                return err;
            }
            corm_strbuf_append(sql, ") IS NULL");
            break;
        case CORM_EXPR_UNOP_IS_NOT_NULL:
            corm_strbuf_append(sql, "(");
            err = expr_render(e->data.unop.operand, sql, bt, param_idx);
            if (err) {
                return err;
            }
            corm_strbuf_append(sql, ") IS NOT NULL");
            break;
        }
        break;
    }
    }
    return CORM_OK;
}

corm_err_t
corm_expr_to_sql(const corm_expr_t* expr, corm_strbuf_t* sql)
{
    if (!expr || !sql) {
        return CORM_ERR_NULL;
    }
    /* We need the backend type — it comes from the query at call time, not here.
   * Callers must use corm_expr_render_to_query() instead, which passes bt.
   * For direct sql output without a query, use a default (SQLite-style). */
    (void)expr;
    (void)sql;
    return CORM_ERR_NULL;
}

/* ── Public renderer: uses query's backend for dialect ── */

corm_err_t
corm_expr_render(const corm_expr_t*  expr,
                 corm_strbuf_t*      sql,
                 corm_backend_type_t bt,
                 int*                param_idx)
{
    return expr_render(expr, sql, bt, param_idx);
}

/* ── Parameter binding ── */

static int
expr_collect_value(const corm_value_t* v, corm_query_t* q)
{
    if (!v || v->is_null) {
        return 0;
    }
    /* Only bind params for types rendered as placeholders.
     * INT/INT64/FLOAT/DOUBLE/BOOL/DATETIME are inlined directly. */
    bool needs_param = (v->type == CORM_TEXT || v->type == CORM_STRING || v->type == CORM_JSON ||
                        v->type == CORM_JSONB || v->type == CORM_BLOB);
    if (!needs_param) {
        return 0;
    }
    corm_value_t param;
    if (!expr_value_deep_copy(&param, v)) {
        return -1;
    }
    if (q->param_count >= q->param_cap) {
        int           new_cap = q->param_cap == 0 ? 8 : q->param_cap * 2;
        corm_value_t* np =
            (corm_value_t*)corm_realloc(q->params, (size_t)new_cap * sizeof(corm_value_t));
        if (!np) {
            expr_value_free(&param);
            return -1;
        }
        q->params = np;
        q->param_cap = new_cap;
    }
    q->params[q->param_count++] = param;
    return 1;
}

static int
expr_collect_params(const corm_expr_t* e, corm_query_t* q)
{
    if (!e || !q) {
        return 0;
    }

    int count = 0;

    switch (e->type) {
    case CORM_EXPR_COLUMN:
        break;
    case CORM_EXPR_LITERAL:
        count = expr_collect_value(&e->data.lit.value, q);
        break;
    case CORM_EXPR_LIST:
        for (int i = 0; i < e->data.list.count; i++) {
            int c = expr_collect_value(&e->data.list.items[i], q);
            if (c < 0) {
                return -1;
            }
            count += c;
        }
        break;
    case CORM_EXPR_BINOP: {
        int lc = expr_collect_params(e->data.bin.left, q);
        if (lc < 0) {
            return -1;
        }
        int rc = expr_collect_params(e->data.bin.right, q);
        if (rc < 0) {
            return -1;
        }
        count = lc + rc;
        break;
    }
    case CORM_EXPR_UNOP:
    case CORM_EXPR_NOT:
        count = expr_collect_params(e->data.unop.operand, q);
        break;
    }
    return count;
}

int
corm_expr_bind_params(corm_expr_t* expr, corm_query_t* q)
{
    return expr_collect_params(expr, q);
}

/* ── Cleanup ── */

void
corm_expr_free(corm_expr_t* expr)
{
    expr_free_node(expr);
}

/* ── Deep clone ── */

corm_expr_t*
corm_expr_clone(const corm_expr_t* src)
{
    if (!src) {
        return NULL;
    }
    corm_expr_t* dst = expr_alloc();
    if (!dst) {
        return NULL;
    }
    dst->type = src->type;
    switch (src->type) {
    case CORM_EXPR_COLUMN:
        /* name is a caller-owned static literal, shared like free_node shares it */
        dst->data.col = src->data.col;
        break;
    case CORM_EXPR_LITERAL:
        dst->data.lit.type = src->data.lit.type;
        if (!expr_value_deep_copy(&dst->data.lit.value, &src->data.lit.value)) {
            corm_free(dst);
            return NULL;
        }
        break;
    case CORM_EXPR_LIST:
        dst->data.list.type = CORM_EXPR_LIST;
        dst->data.list.count = src->data.list.count;
        dst->data.list.items = NULL;
        if (src->data.list.count > 0 && src->data.list.items) {
            dst->data.list.items =
                (corm_value_t*)corm_calloc((size_t)src->data.list.count, sizeof(corm_value_t));
            if (!dst->data.list.items) {
                corm_free(dst);
                return NULL;
            }
            for (int i = 0; i < src->data.list.count; i++) {
                if (!expr_value_deep_copy(&dst->data.list.items[i], &src->data.list.items[i])) {
                    dst->data.list.count = i;
                    expr_free_node(dst);
                    return NULL;
                }
            }
        }
        break;
    case CORM_EXPR_BINOP:
        dst->data.bin.type = CORM_EXPR_BINOP;
        dst->data.bin.op = src->data.bin.op;
        dst->data.bin.left = NULL;
        dst->data.bin.right = NULL;
        if (src->data.bin.left) {
            dst->data.bin.left = corm_expr_clone(src->data.bin.left);
            if (!dst->data.bin.left) {
                corm_free(dst);
                return NULL;
            }
        }
        if (src->data.bin.right) {
            dst->data.bin.right = corm_expr_clone(src->data.bin.right);
            if (!dst->data.bin.right) {
                corm_expr_free(dst->data.bin.left);
                corm_free(dst);
                return NULL;
            }
        }
        break;
    case CORM_EXPR_UNOP:
    case CORM_EXPR_NOT:
        dst->data.unop.type = src->type;
        dst->data.unop.op = src->data.unop.op;
        dst->data.unop.operand = NULL;
        if (src->data.unop.operand) {
            dst->data.unop.operand = corm_expr_clone(src->data.unop.operand);
            if (!dst->data.unop.operand) {
                corm_free(dst);
                return NULL;
            }
        }
        break;
    default:
        /* Unknown variant: fail closed rather than ship a shallow copy. */
        corm_free(dst);
        return NULL;
    }
    return dst;
}
