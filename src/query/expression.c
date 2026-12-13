/**
 * @file expression.c
 * @brief Iterative/bounded SQL expression tree AST builders, deep-copy, and dialect rendering.
 */
#include "corm/expr.h"
#include "internal/corm_internal.h"
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include <math.h>

/* ── Internal node allocation ── */

corm_expr_t*
corm__expr_alloc(void)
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

bool
corm__expr_value_deep_copy(corm_value_t* dst, const corm_value_t* src)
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
expr_free_subq(corm_expr_t* e)
{
    corm_free((void*)e->data.subq.sql);
    if (e->data.subq.params) {
        for (int i = 0; i < e->data.subq.param_count; i++) {
            expr_value_free(&e->data.subq.params[i]);
        }
        corm_free(e->data.subq.params);
    }
}

/* Free the per-type payload of a node. Children are pushed by the caller. */
static void
expr_free_payload(corm_expr_t* e)
{
    switch (e->type) {
    case CORM_EXPR_COLUMN:
        corm_free((void*)e->data.col.name);
        e->data.col.name = NULL;
        break;
    case CORM_EXPR_LITERAL:
        expr_value_free(&e->data.lit.value);
        break;
    case CORM_EXPR_LIST:
        if (e->data.list.items) {
            for (int i = 0; i < e->data.list.count; i++) {
                expr_value_free(&e->data.list.items[i]);
            }
            corm_free(e->data.list.items);
        }
        break;
    case CORM_EXPR_SUBQUERY:
    case CORM_EXPR_EXISTS:
        expr_free_subq(e);
        break;
    default:
        break;
    }
}

void
corm__expr_free_node(corm_expr_t* root)
{
    if (!root) {
        return;
    }
    size_t        cap = 64;
    size_t        sp = 0;
    corm_expr_t** stack = (corm_expr_t**)corm_malloc(cap * sizeof(corm_expr_t*));
    if (!stack) {
        corm_expr_t* small_buf[16];
        small_buf[0] = root;
        sp = 1;
        while (sp > 0) {
            corm_expr_t* e = small_buf[--sp];
            if (!e) {
                continue;
            }
            expr_free_payload(e);
            if (e->type == CORM_EXPR_BINOP || e->type == CORM_EXPR_UNOP ||
                e->type == CORM_EXPR_NOT) {
                corm_expr_t* c1 =
                    (e->type == CORM_EXPR_BINOP) ? e->data.bin.left : e->data.unop.operand;
                corm_expr_t* c2 = (e->type == CORM_EXPR_BINOP) ? e->data.bin.right : NULL;
                if (c1 && sp < 16) {
                    small_buf[sp++] = c1;
                } else if (c1) {
                    corm__expr_free_node(c1);
                }
                if (c2 && sp < 16) {
                    small_buf[sp++] = c2;
                } else if (c2) {
                    corm__expr_free_node(c2);
                }
            }
            corm_free(e);
        }
        return;
    }

    stack[sp++] = root;
    while (sp > 0) {
        corm_expr_t* e = stack[--sp];
        if (!e) {
            continue;
        }
        expr_free_payload(e);
        if (e->type == CORM_EXPR_BINOP || e->type == CORM_EXPR_UNOP || e->type == CORM_EXPR_NOT) {
            corm_expr_t* kids[2] = {(e->type == CORM_EXPR_BINOP) ? e->data.bin.left
                                                                 : e->data.unop.operand,
                                    (e->type == CORM_EXPR_BINOP) ? e->data.bin.right : NULL};
            for (int k = 0; k < 2; k++) {
                if (!kids[k]) {
                    continue;
                }
                if (sp >= cap) {
                    size_t        ncap = cap * 2;
                    corm_expr_t** ns =
                        (corm_expr_t**)corm_realloc(stack, ncap * sizeof(corm_expr_t*));
                    if (ns) {
                        stack = ns;
                        cap = ncap;
                        stack[sp++] = kids[k];
                    } else {
                        corm__expr_free_node(kids[k]);
                    }
                } else {
                    stack[sp++] = kids[k];
                }
            }
        }
        corm_free(e);
    }
    corm_free(stack);
}

/* ── Literals ── */

corm_expr_t*
corm_expr_column(const char* name)
{
    if (!name || !corm_is_valid_identifier(name)) {
        return NULL;
    }
    corm_expr_t* e = corm__expr_alloc();
    if (!e) {
        return NULL;
    }
    e->type = CORM_EXPR_COLUMN;
    e->data.col.type = CORM_EXPR_COLUMN;
    e->data.col.name = corm_strdup(name);
    if (!e->data.col.name) {
        corm_free(e);
        return NULL;
    }
    return e;
}

corm_expr_t*
corm_expr_int(int64_t value)
{
    corm_expr_t* e = corm__expr_alloc();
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
    corm_expr_t* e = corm__expr_alloc();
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
    corm_expr_t* e = corm__expr_alloc();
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
    corm_expr_t* e = corm__expr_alloc();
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
    corm_expr_t* e = corm__expr_alloc();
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
    corm_expr_t* e = corm__expr_alloc();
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
    if (!l || !r) {
        corm_expr_free(l);
        corm_expr_free(r);
        return NULL;
    }
    corm_expr_t* e = corm__expr_alloc();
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
    corm_expr_t* list = corm__expr_alloc();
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
            if (!corm__expr_value_deep_copy(&list->data.list.items[i], &vals[i])) {
                list->data.list.count = i;
                corm__expr_free_node(list);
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
    corm_expr_t* e = corm__expr_alloc();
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
    corm_expr_t* e = corm__expr_alloc();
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
static corm_err_t
expr_render_value(const corm_value_t* v, corm_strbuf_t* sql, corm_backend_type_t bt, int* param_idx)
{
    char ph_buf[16];
    if (v->is_null) {
        return corm_strbuf_append(sql, "NULL");
    }
    switch (v->type) {
    case CORM_INT64:
    case CORM_INT:
        return corm_strbuf_appendf(sql, "%" PRId64, v->v.i);
    case CORM_FLOAT:
    case CORM_DOUBLE:
        if (!isfinite(v->v.f)) {
            return CORM_ERR_TYPE;
        }
        return corm_strbuf_appendf(sql, "%.17g", v->v.f);
    case CORM_BOOL:
        if (bt == CORM_BACKEND_POSTGRES) {
            return corm_strbuf_append(sql, v->v.b ? "TRUE" : "FALSE");
        }
        return corm_strbuf_append(sql, v->v.b ? "1" : "0");
    case CORM_TEXT:
    case CORM_STRING:
    case CORM_JSON:
    case CORM_JSONB:
    case CORM_BLOB: {
        if (*param_idx < 0 || *param_idx >= INT_MAX) {
            return CORM_ERR_BOUNDS;
        }
        corm_dialect_placeholder_str(bt, *param_idx, ph_buf, sizeof(ph_buf));
        corm_err_t err = corm_strbuf_append(sql, ph_buf);
        if (err != CORM_OK) {
            return err;
        }
        (*param_idx)++;
        return CORM_OK;
    }
    case CORM_DATETIME:
        return corm_strbuf_appendf(sql, "%" PRId64, v->v.i);
    default:
        return corm_strbuf_append(sql, "NULL");
    }
}

/* Recursive visitor: render expr → sql strbuf with ?/$N placeholders */

/* Re-render a snapshotted subquery SQL string, converting its ? placeholders
 * to the target backend's placeholder style and advancing param_idx. */
static corm_err_t
append_subq_placeholders(corm_strbuf_t* sql, corm_backend_type_t bt, const char* text, int* pi)
{
    char ph_buf[16];
    while (*text) {
        size_t      ph_len = 0;
        const char* qm = corm_find_next_renum_placeholder(text, bt, &ph_len);
        if (qm) {
            corm_err_t err = corm_strbuf_appendn(sql, text, (size_t)(qm - text));
            if (err != CORM_OK) {
                return err;
            }
            corm_dialect_placeholder_str(bt, (*pi)++, ph_buf, sizeof(ph_buf));
            err = corm_strbuf_append(sql, ph_buf);
            if (err != CORM_OK) {
                return err;
            }
            text = qm + ph_len;
        } else {
            return corm_strbuf_append(sql, text);
        }
    }
    return CORM_OK;
}

static corm_err_t expr_render(
    const corm_expr_t* e, corm_strbuf_t* sql, corm_backend_type_t bt, int* param_idx, int depth);

static const char*
expr_binop_op_str(corm_expr_binop_t op)
{
    switch (op) {
    case CORM_EXPR_OP_EQ:
        return " = ";
    case CORM_EXPR_OP_NEQ:
        return " <> ";
    case CORM_EXPR_OP_GT:
        return " > ";
    case CORM_EXPR_OP_GE:
        return " >= ";
    case CORM_EXPR_OP_LT:
        return " < ";
    case CORM_EXPR_OP_LE:
        return " <= ";
    case CORM_EXPR_OP_AND:
        return " AND ";
    case CORM_EXPR_OP_OR:
        return " OR ";
    case CORM_EXPR_OP_LIKE:
        return " LIKE ";
    case CORM_EXPR_OP_IN:
        return " IN ";
    }
    return NULL;
}

static corm_err_t
expr_render_binop(
    const corm_expr_t* e, corm_strbuf_t* sql, corm_backend_type_t bt, int* param_idx, int depth)
{
    corm_err_t err;
    if (e->data.bin.op == CORM_EXPR_OP_IN && e->data.bin.right &&
        e->data.bin.right->type == CORM_EXPR_LIST && e->data.bin.right->data.list.count == 0) {
        return corm_strbuf_append(sql, "(1 = 0)");
    }
    if (e->data.bin.op == CORM_EXPR_OP_IN && e->data.bin.right &&
        e->data.bin.right->type == CORM_EXPR_SUBQUERY) {
        err = expr_render(e->data.bin.left, sql, bt, param_idx, depth + 1);
        if (err != CORM_OK) {
            return err;
        }
        err = corm_strbuf_append(sql, " IN ");
        if (err != CORM_OK) {
            return err;
        }
        return expr_render(e->data.bin.right, sql, bt, param_idx, depth + 1);
    }
    err = corm_strbuf_append(sql, "(");
    if (err != CORM_OK) {
        return err;
    }
    err = expr_render(e->data.bin.left, sql, bt, param_idx, depth + 1);
    if (err != CORM_OK) {
        return err;
    }
    const char* op_str = expr_binop_op_str(e->data.bin.op);
    if (!op_str) {
        return CORM_ERR_TYPE;
    }
    err = corm_strbuf_append(sql, op_str);
    if (err != CORM_OK) {
        return err;
    }
    err = expr_render(e->data.bin.right, sql, bt, param_idx, depth + 1);
    if (err != CORM_OK) {
        return err;
    }
    return corm_strbuf_append(sql, ")");
}

static corm_err_t
expr_render_list(const corm_expr_t* e, corm_strbuf_t* sql, corm_backend_type_t bt, int* param_idx)
{
    corm_err_t err = corm_strbuf_append(sql, "(");
    if (err != CORM_OK) {
        return err;
    }
    for (int i = 0; i < e->data.list.count; i++) {
        if (i > 0) {
            err = corm_strbuf_append(sql, ", ");
            if (err != CORM_OK) {
                return err;
            }
        }
        err = expr_render_value(&e->data.list.items[i], sql, bt, param_idx);
        if (err != CORM_OK) {
            return err;
        }
    }
    return corm_strbuf_append(sql, ")");
}

static corm_err_t
expr_render_not(
    const corm_expr_t* e, corm_strbuf_t* sql, corm_backend_type_t bt, int* param_idx, int depth)
{
    corm_err_t err = corm_strbuf_append(sql, "NOT (");
    if (err != CORM_OK) {
        return err;
    }
    err = expr_render(e->data.unop.operand, sql, bt, param_idx, depth + 1);
    if (err != CORM_OK) {
        return err;
    }
    return corm_strbuf_append(sql, ")");
}

static corm_err_t
expr_render_unop(
    const corm_expr_t* e, corm_strbuf_t* sql, corm_backend_type_t bt, int* param_idx, int depth)
{
    corm_err_t err = corm_strbuf_append(sql, "(");
    if (err != CORM_OK) {
        return err;
    }
    err = expr_render(e->data.unop.operand, sql, bt, param_idx, depth + 1);
    if (err != CORM_OK) {
        return err;
    }
    if (e->data.unop.op == CORM_EXPR_UNOP_IS_NULL) {
        return corm_strbuf_append(sql, ") IS NULL");
    }
    return corm_strbuf_append(sql, ") IS NOT NULL");
}

static corm_err_t
expr_render_subq(const corm_expr_t* e, corm_strbuf_t* sql, corm_backend_type_t bt, int* param_idx)
{
    corm_err_t err = corm_strbuf_append(sql, "(");
    if (err != CORM_OK) {
        return err;
    }
    /* Re-render snapshot SQL with this backend's placeholder style, renumbering params */
    err = append_subq_placeholders(sql, bt, e->data.subq.sql, param_idx);
    if (err != CORM_OK) {
        return err;
    }
    return corm_strbuf_append(sql, ")");
}

static corm_err_t
expr_render_exists(const corm_expr_t* e, corm_strbuf_t* sql, corm_backend_type_t bt, int* param_idx)
{
    corm_err_t err = corm_strbuf_append(sql, "EXISTS (");
    if (err != CORM_OK) {
        return err;
    }
    err = append_subq_placeholders(sql, bt, e->data.subq.sql, param_idx);
    if (err != CORM_OK) {
        return err;
    }
    return corm_strbuf_append(sql, ")");
}

static corm_err_t
expr_render(
    const corm_expr_t* e, corm_strbuf_t* sql, corm_backend_type_t bt, int* param_idx, int depth)
{
    if (!e || !sql || !param_idx) {
        return CORM_ERR_NULL;
    }
    if (depth > CORM_EXPR_MAX_DEPTH) {
        return CORM_ERR_BOUNDS;
    }
    switch (e->type) {
    case CORM_EXPR_COLUMN:
        return corm_append_qualified_ident(sql, bt, e->data.col.name);
    case CORM_EXPR_LITERAL:
        return expr_render_value(&e->data.lit.value, sql, bt, param_idx);
    case CORM_EXPR_LIST:
        return expr_render_list(e, sql, bt, param_idx);
    case CORM_EXPR_BINOP:
        return expr_render_binop(e, sql, bt, param_idx, depth);
    case CORM_EXPR_NOT:
        return expr_render_not(e, sql, bt, param_idx, depth);
    case CORM_EXPR_UNOP:
        return expr_render_unop(e, sql, bt, param_idx, depth);
    case CORM_EXPR_SUBQUERY:
        return expr_render_subq(e, sql, bt, param_idx);
    case CORM_EXPR_EXISTS:
        return expr_render_exists(e, sql, bt, param_idx);
    }
    return CORM_OK;
}

/* ── Public renderer: uses query's backend for dialect ── */

corm_err_t
corm_expr_render(const corm_expr_t*  expr,
                 corm_strbuf_t*      sql,
                 corm_backend_type_t bt,
                 int*                param_idx)
{
    return expr_render(expr, sql, bt, param_idx, 0);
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
    if (!corm__expr_value_deep_copy(&param, v)) {
        return -1;
    }
    if (q->param_count >= q->param_cap) {
        int           new_cap = q->param_cap == 0 ? 8 : q->param_cap * 2;
        corm_value_t* np = (corm_value_t*)corm_ctx_realloc(
            q->db, q->params, (size_t)new_cap * sizeof(corm_value_t));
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
expr_collect_params(const corm_expr_t* e, corm_query_t* q, int depth)
{
    if (!e || !q) {
        return 0;
    }
    if (depth > CORM_EXPR_MAX_DEPTH) {
        return -1;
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
        int lc = expr_collect_params(e->data.bin.left, q, depth + 1);
        if (lc < 0) {
            return -1;
        }
        int rc = expr_collect_params(e->data.bin.right, q, depth + 1);
        if (rc < 0) {
            return -1;
        }
        count = lc + rc;
        break;
    }
    case CORM_EXPR_UNOP:
    case CORM_EXPR_NOT:
        count = expr_collect_params(e->data.unop.operand, q, depth + 1);
        break;
    case CORM_EXPR_SUBQUERY:
    case CORM_EXPR_EXISTS:
        for (int i = 0; i < e->data.subq.param_count; i++) {
            const corm_value_t* v = &e->data.subq.params[i];
            corm_value_t        param;
            if (!corm__expr_value_deep_copy(&param, v)) {
                return -1;
            }
            if (q->param_count >= q->param_cap) {
                int           new_cap = q->param_cap == 0 ? 8 : q->param_cap * 2;
                corm_value_t* np = (corm_value_t*)corm_ctx_realloc(
                    q->db, q->params, (size_t)new_cap * sizeof(corm_value_t));
                if (!np) {
                    expr_value_free(&param);
                    return -1;
                }
                q->params = np;
                q->param_cap = new_cap;
            }
            q->params[q->param_count++] = param;
            count++;
        }
        break;
    }
    return count;
}

int
corm_expr_bind_params(corm_expr_t* expr, corm_query_t* q)
{
    return expr_collect_params(expr, q, 0);
}

/* ── Cleanup ── */

void
corm_expr_free(corm_expr_t* expr)
{
    corm__expr_free_node(expr);
}

/* ── Deep clone ── */

static corm_expr_t* expr_clone_depth(const corm_expr_t* src, int depth);

/* Per-variant deep-clone helpers. Each owns its failure cleanup and returns
 * false (with dst already released) on OOM or copy failure. */

static bool
expr_clone_col(corm_expr_t* dst, const corm_expr_t* src)
{
    dst->data.col.type = CORM_EXPR_COLUMN;
    dst->data.col.name = src->data.col.name ? corm_strdup(src->data.col.name) : NULL;
    if (src->data.col.name && !dst->data.col.name) {
        corm_free(dst);
        return false;
    }
    return true;
}

static bool
expr_clone_lit(corm_expr_t* dst, const corm_expr_t* src)
{
    dst->data.lit.type = src->data.lit.type;
    if (!corm__expr_value_deep_copy(&dst->data.lit.value, &src->data.lit.value)) {
        corm_free(dst);
        return false;
    }
    return true;
}

static bool
expr_clone_list(corm_expr_t* dst, const corm_expr_t* src)
{
    dst->data.list.type = CORM_EXPR_LIST;
    dst->data.list.count = src->data.list.count;
    dst->data.list.items = NULL;
    if (src->data.list.count > 0 && src->data.list.items) {
        dst->data.list.items =
            (corm_value_t*)corm_calloc((size_t)src->data.list.count, sizeof(corm_value_t));
        if (!dst->data.list.items) {
            corm_free(dst);
            return false;
        }
        for (int i = 0; i < src->data.list.count; i++) {
            if (!corm__expr_value_deep_copy(&dst->data.list.items[i], &src->data.list.items[i])) {
                dst->data.list.count = i;
                corm__expr_free_node(dst);
                return false;
            }
        }
    }
    return true;
}

static bool
expr_clone_binop(corm_expr_t* dst, const corm_expr_t* src, int depth)
{
    dst->data.bin.type = CORM_EXPR_BINOP;
    dst->data.bin.op = src->data.bin.op;
    dst->data.bin.left = NULL;
    dst->data.bin.right = NULL;
    if (src->data.bin.left) {
        dst->data.bin.left = expr_clone_depth(src->data.bin.left, depth + 1);
        if (!dst->data.bin.left) {
            corm_free(dst);
            return false;
        }
    }
    if (src->data.bin.right) {
        dst->data.bin.right = expr_clone_depth(src->data.bin.right, depth + 1);
        if (!dst->data.bin.right) {
            corm_expr_free(dst->data.bin.left);
            corm_free(dst);
            return false;
        }
    }
    return true;
}

static bool
expr_clone_unop(corm_expr_t* dst, const corm_expr_t* src, int depth)
{
    dst->data.unop.type = src->type;
    dst->data.unop.op = src->data.unop.op;
    dst->data.unop.operand = NULL;
    if (src->data.unop.operand) {
        dst->data.unop.operand = expr_clone_depth(src->data.unop.operand, depth + 1);
        if (!dst->data.unop.operand) {
            corm_free(dst);
            return false;
        }
    }
    return true;
}

static bool
expr_clone_subq(corm_expr_t* dst, const corm_expr_t* src)
{
    dst->data.subq.type = src->type;
    dst->data.subq.recursive = src->data.subq.recursive;
    dst->data.subq.sql = src->data.subq.sql ? corm_strdup(src->data.subq.sql) : NULL;
    if (src->data.subq.sql && !dst->data.subq.sql) {
        corm_free(dst);
        return false;
    }
    dst->data.subq.param_count = src->data.subq.param_count;
    dst->data.subq.params = NULL;
    if (src->data.subq.param_count > 0 && src->data.subq.params) {
        dst->data.subq.params =
            (corm_value_t*)corm_calloc((size_t)src->data.subq.param_count, sizeof(corm_value_t));
        if (!dst->data.subq.params) {
            corm_free((void*)dst->data.subq.sql);
            corm_free(dst);
            return false;
        }
        for (int i = 0; i < src->data.subq.param_count; i++) {
            if (!corm__expr_value_deep_copy(&dst->data.subq.params[i], &src->data.subq.params[i])) {
                dst->data.subq.param_count = i;
                corm__expr_free_node(dst);
                return false;
            }
        }
    }
    return true;
}

static corm_expr_t*
expr_clone_depth(const corm_expr_t* src, int depth)
{
    if (!src || depth > CORM_EXPR_MAX_DEPTH) {
        return NULL;
    }
    corm_expr_t* dst = corm__expr_alloc();
    if (!dst) {
        return NULL;
    }
    dst->type = src->type;
    switch (src->type) {
    case CORM_EXPR_COLUMN:
        if (!expr_clone_col(dst, src)) {
            return NULL;
        }
        break;
    case CORM_EXPR_LITERAL:
        if (!expr_clone_lit(dst, src)) {
            return NULL;
        }
        break;
    case CORM_EXPR_LIST:
        if (!expr_clone_list(dst, src)) {
            return NULL;
        }
        break;
    case CORM_EXPR_BINOP:
        if (!expr_clone_binop(dst, src, depth)) {
            return NULL;
        }
        break;
    case CORM_EXPR_UNOP:
    case CORM_EXPR_NOT:
        if (!expr_clone_unop(dst, src, depth)) {
            return NULL;
        }
        break;
    case CORM_EXPR_SUBQUERY:
    case CORM_EXPR_EXISTS:
        if (!expr_clone_subq(dst, src)) {
            return NULL;
        }
        break;
    default:
        /* Unknown variant: fail closed rather than ship a shallow copy. */
        corm_free(dst);
        return NULL;
    }
    return dst;
}

corm_expr_t*
corm_expr_clone(const corm_expr_t* src)
{
    return expr_clone_depth(src, 0);
}

static bool
expr_has_subquery_depth(const corm_expr_t* e, int depth)
{
    if (!e || depth > CORM_EXPR_MAX_DEPTH) {
        return false;
    }
    switch (e->type) {
    case CORM_EXPR_SUBQUERY:
    case CORM_EXPR_EXISTS:
        return true;
    case CORM_EXPR_BINOP:
        return expr_has_subquery_depth(e->data.bin.left, depth + 1) ||
               expr_has_subquery_depth(e->data.bin.right, depth + 1);
    case CORM_EXPR_NOT:
    case CORM_EXPR_UNOP:
        return expr_has_subquery_depth(e->data.unop.operand, depth + 1);
    default:
        return false;
    }
}

bool
corm_expr_has_subquery(const corm_expr_t* expr)
{
    return expr_has_subquery_depth(expr, 0);
}
