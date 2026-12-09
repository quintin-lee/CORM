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
expr_free_node(corm_expr_t* e)
{
    if (!e) {
        return;
    }
    switch (e->type) {
    case CORM_EXPR_COLUMN:
        break; /* name is a static string literal passed by caller */
    case CORM_EXPR_LITERAL:
        if (e->data.lit.value.type == CORM_TEXT || e->data.lit.value.type == CORM_STRING ||
            e->data.lit.value.type == CORM_JSON || e->data.lit.value.type == CORM_JSONB) {
            corm_free(e->data.lit.value.v.s);
        } else if (e->data.lit.value.type == CORM_BLOB && e->data.lit.value.v.blob.data) {
            corm_free(e->data.lit.value.v.blob.data);
        }
        break;
    case CORM_EXPR_BINOP:
        corm_expr_free(e->data.bin.left);
        corm_expr_free(e->data.bin.right);
        break;
    case CORM_EXPR_UNOP:
    case CORM_EXPR_NOT:
        corm_expr_free(e->data.unop.operand);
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

/* Recursive visitor: render expr → sql strbuf with ?/$N placeholders */
static corm_err_t
expr_render(const corm_expr_t* e, corm_strbuf_t* sql, corm_backend_type_t bt, int* param_idx)
{
    if (!e || !sql || !param_idx) {
        return CORM_ERR_NULL;
    }

    char ph_buf[16];

    switch (e->type) {
    case CORM_EXPR_COLUMN: {
        const char* q = corm_dialect_quote(bt, e->data.col.name);
        corm_strbuf_append(sql, q);
        corm_strbuf_append(sql, e->data.col.name);
        corm_strbuf_append(sql, q);
        break;
    }
    case CORM_EXPR_LITERAL: {
        const corm_value_t* v = &e->data.lit.value;
        if (v->is_null) {
            corm_strbuf_append(sql, "NULL");
        } else {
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
            case CORM_JSONB: {
                corm_dialect_placeholder_str(bt, *param_idx, ph_buf, sizeof(ph_buf));
                corm_strbuf_append(sql, ph_buf);
                (*param_idx)++;
                break;
            }
            case CORM_BLOB: {
                corm_dialect_placeholder_str(bt, *param_idx, ph_buf, sizeof(ph_buf));
                corm_strbuf_append(sql, ph_buf);
                (*param_idx)++;
                break;
            }
            case CORM_DATETIME:
                corm_strbuf_appendf(sql, "%" PRId64, v->v.i);
                break;
            default:
                corm_strbuf_append(sql, "NULL");
                break;
            }
        }
        break;
    }
    case CORM_EXPR_BINOP: {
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
expr_collect_params(const corm_expr_t* e, corm_query_t* q)
{
    if (!e || !q) {
        return 0;
    }

    int count = 0;

    switch (e->type) {
    case CORM_EXPR_COLUMN:
        break;
    case CORM_EXPR_LITERAL: {
        const corm_value_t* v = &e->data.lit.value;
        if (!v->is_null) {
            /* Only bind params for types rendered as placeholders.
             * INT/INT64/FLOAT/DOUBLE/BOOL/DATETIME are inlined directly. */
            bool needs_param =
                (v->type == CORM_TEXT || v->type == CORM_STRING || v->type == CORM_JSON ||
                 v->type == CORM_JSONB || v->type == CORM_BLOB);
            if (!needs_param) {
                break;
            }
            corm_value_t param;
            param.type = v->type;
            param.is_null = false;
            param.v = v->v;
            /* Deep-copy text/blob into query param storage */
            if (v->type == CORM_TEXT || v->type == CORM_STRING || v->type == CORM_JSON ||
                v->type == CORM_JSONB) {
                if (v->v.s) {
                    param.v.s = corm_strdup(v->v.s);
                    if (!param.v.s) {
                        return -1;
                    }
                }
            } else if (v->type == CORM_BLOB && v->v.blob.data) {
                void* copy = corm_malloc(v->v.blob.len);
                if (!copy) {
                    return -1;
                }
                memcpy(copy, v->v.blob.data, v->v.blob.len);
                param.v.blob.data = copy;
                param.v.blob.len = v->v.blob.len;
            }
            /* Append to query params */
            if (q->param_count >= q->param_cap) {
                int           new_cap = q->param_cap == 0 ? 8 : q->param_cap * 2;
                corm_value_t* np =
                    (corm_value_t*)corm_realloc(q->params, (size_t)new_cap * sizeof(corm_value_t));
                if (!np) {
                    if (param.type == CORM_BLOB) {
                        corm_free(param.v.blob.data);
                    } else {
                        corm_free(param.v.s);
                    }
                    return -1;
                }
                q->params = np;
                q->param_cap = new_cap;
            }
            q->params[q->param_count++] = param;
            count = 1;
        } else {
            count = 0; /* NULL literal — no param */
        }
        break;
    }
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
        dst->data.lit.value = src->data.lit.value;
        if ((src->data.lit.value.type == CORM_TEXT || src->data.lit.value.type == CORM_STRING ||
             src->data.lit.value.type == CORM_JSON || src->data.lit.value.type == CORM_JSONB) &&
            src->data.lit.value.v.s) {
            dst->data.lit.value.v.s = corm_strdup(src->data.lit.value.v.s);
            if (!dst->data.lit.value.v.s) {
                corm_free(dst);
                return NULL;
            }
        } else if (src->data.lit.value.type == CORM_BLOB && src->data.lit.value.v.blob.data) {
            dst->data.lit.value.v.blob.data = (uint8_t*)corm_malloc(src->data.lit.value.v.blob.len);
            if (!dst->data.lit.value.v.blob.data) {
                corm_free(dst);
                return NULL;
            }
            memcpy(dst->data.lit.value.v.blob.data,
                   src->data.lit.value.v.blob.data,
                   src->data.lit.value.v.blob.len);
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
