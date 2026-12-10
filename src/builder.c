#include "corm_pub.h"
#include "corm/expr.h"
#include "internal/corm_internal.h"

/* ── SQL builder: builds SQL strings from query state ── */

/* Append a dialect-quoted identifier */
static corm_err_t
qident(corm_strbuf_t* sql, corm_backend_type_t bt, const char* name)
{
    return corm_append_quoted_ident(sql, bt, name);
}

#define SQL_TRY(expr)                                                                              \
    do {                                                                                           \
        corm_err_t _sb_err = (expr);                                                               \
        if (_sb_err != CORM_OK) {                                                                  \
            return _sb_err;                                                                        \
        }                                                                                          \
    } while (0)

/* Find the next unquoted, uncommented '?' placeholder in `text`, skipping over
 * SQL string literals ('' and MySQL backslash escapes), double-quoted
 * identifiers, and SQL line/block comments (-- ... and / * ... * /). */
static const char*
find_next_placeholder(const char* text, corm_backend_type_t bt)
{
    bool in_single = false;
    bool in_double = false;
    for (const char* p = text; *p; p++) {
        if (in_single) {
            if (bt == CORM_BACKEND_MYSQL && *p == '\\' && *(p + 1) != '\0') {
                p++;
                continue;
            }
            if (*p == '\'') {
                if (*(p + 1) == '\'') {
                    p++;
                    continue;
                }
                in_single = false;
            }
            continue;
        }
        if (in_double) {
            if (*p == '"') {
                if (*(p + 1) == '"') {
                    p++;
                    continue;
                }
                in_double = false;
            }
            continue;
        }
        if (*p == '-' && *(p + 1) == '-') {
            p += 2;
            while (*p && *p != '\n') {
                p++;
            }
            if (*p == '\0') {
                return NULL;
            }
            continue;
        }
        if (*p == '/' && *(p + 1) == '*') {
            p += 2;
            while (*p && !(*p == '*' && *(p + 1) == '/')) {
                p++;
            }
            if (*p == '\0') {
                return NULL;
            }
            p++;
            continue;
        }
        if (*p == '\'') {
            in_single = true;
        } else if (*p == '"') {
            in_double = true;
        } else if (*p == '?') {
            return p;
        }
    }
    return NULL;
}

/* Append `text` rewriting `?` to dialect-aware placeholders starting at
 * `start_index`. Returns CORM_OK or first strbuf error. */
static corm_err_t
append_with_placeholders(corm_strbuf_t*      sql,
                         corm_backend_type_t bt,
                         const char*         text,
                         int                 start_index)
{
    int  pi = start_index;
    char ph_buf[16];
    while (*text) {
        const char* qm = find_next_placeholder(text, bt);
        if (qm) {
            SQL_TRY(corm_strbuf_appendn(sql, text, (size_t)(qm - text)));
            corm_dialect_placeholder_str(bt, pi++, ph_buf, sizeof(ph_buf));
            SQL_TRY(corm_strbuf_append(sql, ph_buf));
            text = qm + 1;
        } else {
            SQL_TRY(corm_strbuf_append(sql, text));
            break;
        }
    }
    return CORM_OK;
}

/* Re-bind expression-tree WHERE tail params without disturbing earlier non-expr params. */
static corm_err_t
rebind_expr_where(corm_query_t* q)
{
    corm_query_drop_expr_params(q);
    int bound = corm_expr_bind_params(q->expr_where, q);
    if (bound < 0) {
        return CORM_ERR_NOMEM;
    }
    q->expr_bound_count = bound;
    return CORM_OK;
}

static const corm_field_t*
find_soft_delete_field(const corm_query_t* q)
{
    if (!q || !q->model || q->unscoped) {
        return NULL;
    }
    for (int i = 0; i < q->model->field_count; i++) {
        if (q->model->fields[i].flags & CORM_FLAG_SOFT_DELETE) {
            return &q->model->fields[i];
        }
    }
    return NULL;
}

corm_err_t
corm_build_sql(corm_query_t* q, corm_strbuf_t* sql, corm_backend_type_t bt)
{
    if (!q || !q->model || !sql) {
        return CORM_ERR_NULL;
    }
    if (q->build_err != CORM_OK) {
        return q->build_err;
    }
    switch (q->op) {
    case CORM_OP_SELECT: {
        SQL_TRY(corm_strbuf_append(sql, "SELECT "));
        if (q->distinct) {
            SQL_TRY(corm_strbuf_append(sql, "DISTINCT "));
        }
        if (q->select_cols.len > 0) {
            SQL_TRY(corm_strbuf_append(sql, corm_strbuf_cstr(&q->select_cols)));
        } else {
            SQL_TRY(corm_strbuf_append(sql, "*"));
        }
        SQL_TRY(corm_strbuf_append(sql, " FROM "));
        SQL_TRY(qident(sql, bt, q->model->table_name));
        if (q->joins.len > 0) {
            SQL_TRY(corm_strbuf_appendf(sql, " %s", corm_strbuf_cstr(&q->joins)));
        }
        const corm_field_t* sd = find_soft_delete_field(q);
        if (q->expr_where) {
            SQL_TRY(corm_strbuf_append(sql, " WHERE "));
            if (sd) {
                SQL_TRY(corm_strbuf_append(sql, "("));
            }
            int pi = 0;
            SQL_TRY(corm_expr_render(q->expr_where, sql, bt, &pi));
            if (sd) {
                SQL_TRY(corm_strbuf_append(sql, ") AND "));
                SQL_TRY(qident(sql, bt, sd->name));
                SQL_TRY(corm_strbuf_append(sql, " IS NULL"));
            }
            SQL_TRY(rebind_expr_where(q));
        } else if (q->where.len > 0) {
            SQL_TRY(corm_strbuf_append(sql, " WHERE "));
            if (sd) {
                SQL_TRY(corm_strbuf_append(sql, "("));
            }
            SQL_TRY(append_with_placeholders(sql, bt, corm_strbuf_cstr(&q->where), 0));
            if (sd) {
                SQL_TRY(corm_strbuf_append(sql, ") AND "));
                SQL_TRY(qident(sql, bt, sd->name));
                SQL_TRY(corm_strbuf_append(sql, " IS NULL"));
            }
        } else if (sd) {
            SQL_TRY(corm_strbuf_append(sql, " WHERE "));
            SQL_TRY(qident(sql, bt, sd->name));
            SQL_TRY(corm_strbuf_append(sql, " IS NULL"));
        }
        if (q->group.len > 0) {
            SQL_TRY(corm_strbuf_appendf(sql, " GROUP BY %s", corm_strbuf_cstr(&q->group)));
        }
        if (q->having.len > 0) {
            SQL_TRY(corm_strbuf_appendf(sql, " HAVING %s", corm_strbuf_cstr(&q->having)));
        }
        if (q->order.len > 0) {
            const char* ord = corm_strbuf_cstr(&q->order);
            if (!corm_is_valid_order_clause(ord)) {
                return CORM_ERR_TYPE;
            }
            SQL_TRY(corm_strbuf_appendf(sql, " ORDER BY %s", ord));
        }
        if (q->limit < 0 || q->offset < 0) {
            return CORM_ERR_BOUNDS;
        }
        if (q->limit > 0 || q->offset > 0) {
            /* All backends: inline literal numbers — LIMIT/OFFSET are always
       * integers, no injection risk, avoids PG $N placeholder complexity */
            SQL_TRY(corm_strbuf_appendf(sql, " LIMIT %d", q->limit));
            if (q->offset > 0) {
                SQL_TRY(corm_strbuf_appendf(sql, " OFFSET %d", q->offset));
            }
        }
        return CORM_OK;
    }
    case CORM_OP_INSERT: {
        SQL_TRY(corm_strbuf_append(sql, "INSERT INTO "));
        SQL_TRY(qident(sql, bt, q->model->table_name));
        SQL_TRY(corm_strbuf_append(sql, " ("));
        int count = 0;
        for (int i = 0; i < q->model->field_count; i++) {
            corm_field_t* f = &q->model->fields[i];
            if (f->flags & CORM_FLAG_AUTOINC) {
                continue;
            }
            if (count > 0) {
                SQL_TRY(corm_strbuf_append(sql, ", "));
            }
            SQL_TRY(qident(sql, bt, f->name));
            count++;
        }
        SQL_TRY(corm_strbuf_append(sql, ") VALUES ("));
        char ph_buf[16];
        for (int i = 0, j = 0; i < q->model->field_count; i++) {
            corm_field_t* f = &q->model->fields[i];
            if (f->flags & CORM_FLAG_AUTOINC) {
                continue;
            }
            if (j > 0) {
                SQL_TRY(corm_strbuf_append(sql, ", "));
            }
            corm_dialect_placeholder_str(bt, j, ph_buf, sizeof(ph_buf));
            SQL_TRY(corm_strbuf_append(sql, ph_buf));
            j++;
        }
        SQL_TRY(corm_strbuf_append(sql, ")"));

        /* ── Upsert / ON CONFLICT ── */
        if (q->conflict_cols.len > 0 && q->conflict_action.len > 0) {
            const char* cols = corm_strbuf_cstr(&q->conflict_cols);
            const char* action = corm_strbuf_cstr(&q->conflict_action);
            if (!corm_is_valid_conflict_cols(cols) || !corm_is_valid_conflict_action(action)) {
                return CORM_ERR_TYPE;
            }
            if (bt == CORM_BACKEND_MYSQL) {
                /* MySQL uses ON DUPLICATE KEY UPDATE (no conflict cols, no excluded.)
                 */
                SQL_TRY(corm_strbuf_append(sql, " ON DUPLICATE KEY UPDATE "));
                SQL_TRY(corm_strbuf_append(sql, action));
            } else {
                /* SQLite / PostgreSQL: ON CONFLICT(cols) action */
                SQL_TRY(corm_strbuf_append(sql, " ON CONFLICT("));
                SQL_TRY(corm_strbuf_append(sql, cols));
                SQL_TRY(corm_strbuf_append(sql, ") "));
                SQL_TRY(corm_strbuf_append(sql, action));
            }
        }

        /* RETURNING clause — user-specified takes priority over PG auto */
        if (q->returning.len > 0) {
            const char* ret = corm_strbuf_cstr(&q->returning);
            if (!corm_is_valid_returning_clause(ret)) {
                return CORM_ERR_TYPE;
            }
            SQL_TRY(corm_strbuf_appendf(sql, " RETURNING %s", ret));
        } else if (bt == CORM_BACKEND_POSTGRES) {
            /* Auto-add RETURNING pk so last_insert_id works */
            const corm_model_t* m = q->model;
            if (m->primary_key_count > 0) {
                SQL_TRY(corm_strbuf_append(sql, " RETURNING "));
                for (int i = 0; i < m->primary_key_count; i++) {
                    if (i > 0) {
                        SQL_TRY(corm_strbuf_append(sql, ", "));
                    }
                    SQL_TRY(qident(sql, bt, m->primary_keys[i]->name));
                }
            } else if (m->primary_key) {
                SQL_TRY(corm_strbuf_append(sql, " RETURNING "));
                SQL_TRY(qident(sql, bt, m->primary_key->name));
            }
        }
        return CORM_OK;
    }
    case CORM_OP_UPDATE: {
        SQL_TRY(corm_strbuf_append(sql, "UPDATE "));
        SQL_TRY(qident(sql, bt, q->model->table_name));
        SQL_TRY(corm_strbuf_append(sql, " SET "));
        if (q->set_clause.len > 0) {
            SQL_TRY(append_with_placeholders(sql, bt, corm_strbuf_cstr(&q->set_clause), 0));
        } else {
            /* SET all non-PK fields */
            int  count = 0;
            char ph_buf[16];
            for (int i = 0; i < q->model->field_count; i++) {
                corm_field_t* f = &q->model->fields[i];
                if (f->flags & CORM_FLAG_PRIMARY) {
                    continue;
                }
                if (count > 0) {
                    SQL_TRY(corm_strbuf_append(sql, ", "));
                }
                SQL_TRY(qident(sql, bt, f->name));
                SQL_TRY(corm_strbuf_append(sql, " = "));
                corm_dialect_placeholder_str(bt, count, ph_buf, sizeof(ph_buf));
                SQL_TRY(corm_strbuf_append(sql, ph_buf));
                count++;
            }
        }
        if (q->expr_where || q->where.len > 0) {
            int where_offset;
            if (q->set_clause.len > 0) {
                const char* s = corm_strbuf_cstr(&q->set_clause);
                int         n = 0;
                const char* p = s;
                while ((p = find_next_placeholder(p, bt)) != NULL) {
                    n++;
                    p++;
                }
                where_offset = n;
            } else {
                int n = 0;
                for (int i = 0; i < q->model->field_count; i++) {
                    if (!(q->model->fields[i].flags & CORM_FLAG_PRIMARY)) {
                        n++;
                    }
                }
                where_offset = n;
            }
            SQL_TRY(corm_strbuf_append(sql, " WHERE "));
            if (q->expr_where) {
                int pi = where_offset;
                SQL_TRY(corm_expr_render(q->expr_where, sql, bt, &pi));
                SQL_TRY(rebind_expr_where(q));
            } else {
                SQL_TRY(
                    append_with_placeholders(sql, bt, corm_strbuf_cstr(&q->where), where_offset));
            }
        }
        if (q->returning.len > 0) {
            const char* ret = corm_strbuf_cstr(&q->returning);
            if (!corm_is_valid_returning_clause(ret)) {
                return CORM_ERR_TYPE;
            }
            SQL_TRY(corm_strbuf_appendf(sql, " RETURNING %s", ret));
        }
        return CORM_OK;
    }
    case CORM_OP_DELETE: {
        SQL_TRY(corm_strbuf_append(sql, "DELETE FROM "));
        SQL_TRY(qident(sql, bt, q->model->table_name));
        if (q->expr_where) {
            SQL_TRY(corm_strbuf_append(sql, " WHERE "));
            int pi = 0;
            SQL_TRY(corm_expr_render(q->expr_where, sql, bt, &pi));
            SQL_TRY(rebind_expr_where(q));
        } else if (q->where.len > 0) {
            SQL_TRY(corm_strbuf_append(sql, " WHERE "));
            SQL_TRY(append_with_placeholders(sql, bt, corm_strbuf_cstr(&q->where), 0));
        }
        if (q->returning.len > 0) {
            const char* ret = corm_strbuf_cstr(&q->returning);
            if (!corm_is_valid_returning_clause(ret)) {
                return CORM_ERR_TYPE;
            }
            SQL_TRY(corm_strbuf_appendf(sql, " RETURNING %s", ret));
        }
        return CORM_OK;
    }
    }
    return CORM_ERR_GENERIC;
}
