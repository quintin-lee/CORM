#include "corm/corm.h"
#include "corm/expr.h"
#include "internal/builder_internal.h"
#include "internal/corm_internal.h"

/* ── SQL builder: builds SQL strings from query state ── */

/* Append a dialect-quoted identifier. */
corm_err_t
corm__builder_qident(corm_strbuf_t* sql, corm_backend_type_t bt, const char* name)
{
    return corm_append_quoted_ident(sql, bt, name);
}

/* Total number of bound params contributed by all CTEs. */
static int
corm_query_cte_param_count(const corm_query_t* q)
{
    int n = 0;
    for (int i = 0; i < q->cte_count; i++) {
        n += q->ctes[i].param_count;
    }
    return n;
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

/* Render WHERE clause combining expr_where / string where and optional soft-delete
 * filter. Fails with CORM_ERR_TYPE if both expr_where and raw where are populated. */
static corm_err_t
build_where_clause(corm_query_t*       q,
                   corm_strbuf_t*      sql,
                   corm_backend_type_t bt,
                   const corm_field_t* sd,
                   int*                pi_inout)
{
    if (q->expr_where && q->where.len > 0) {
        return CORM_ERR_TYPE;
    }
    int pi = pi_inout ? *pi_inout : 0;
    if (q->expr_where) {
        SQL_TRY(corm_strbuf_append(sql, " WHERE "));
        if (sd) {
            SQL_TRY(corm_strbuf_append(sql, "("));
        }
        SQL_TRY(corm_expr_render(q->expr_where, sql, bt, &pi));
        if (sd) {
            SQL_TRY(corm_strbuf_append(sql, ") AND "));
            SQL_TRY(corm__builder_qident(sql, bt, sd->name));
            SQL_TRY(corm_strbuf_append(sql, " IS NULL"));
        }
        SQL_TRY(corm__builder_rebind_expr_where(q, bt));
    } else if (q->where.len > 0) {
        SQL_TRY(corm_strbuf_append(sql, " WHERE "));
        if (sd) {
            SQL_TRY(corm_strbuf_append(sql, "("));
        }
        SQL_TRY(corm__builder_append_with_placeholders(sql, bt, corm_strbuf_cstr(&q->where), &pi));
        if (sd) {
            SQL_TRY(corm_strbuf_append(sql, ") AND "));
            SQL_TRY(corm__builder_qident(sql, bt, sd->name));
            SQL_TRY(corm_strbuf_append(sql, " IS NULL"));
        }
    } else if (sd) {
        SQL_TRY(corm_strbuf_append(sql, " WHERE "));
        SQL_TRY(corm__builder_qident(sql, bt, sd->name));
        SQL_TRY(corm_strbuf_append(sql, " IS NULL"));
    }
    if (pi_inout) {
        *pi_inout = pi;
    }
    return CORM_OK;
}
static corm_err_t
append_lock_clause(corm_strbuf_t* sql, corm_backend_type_t bt, corm_lock_mode_t mode)
{
    if (mode == CORM_LOCK_NONE) {
        return CORM_OK;
    }
    if (bt == CORM_BACKEND_SQLITE || bt == CORM_BACKEND_MONGODB) {
        return CORM_ERR_UNSUPPORTED;
    }
    if (bt == CORM_BACKEND_ORACLE && (mode == CORM_LOCK_SHARE || mode == CORM_LOCK_SHARE_NOWAIT ||
                                      mode == CORM_LOCK_SHARE_SKIP_LOCKED)) {
        return CORM_ERR_UNSUPPORTED;
    }
    switch (mode) {
    case CORM_LOCK_UPDATE:
        return corm_strbuf_append(sql, " FOR UPDATE");
    case CORM_LOCK_UPDATE_NOWAIT:
        return corm_strbuf_append(sql, " FOR UPDATE NOWAIT");
    case CORM_LOCK_UPDATE_SKIP_LOCKED:
        return corm_strbuf_append(sql, " FOR UPDATE SKIP LOCKED");
    case CORM_LOCK_SHARE:
        return corm_strbuf_append(sql, " FOR SHARE");
    case CORM_LOCK_SHARE_NOWAIT:
        return corm_strbuf_append(sql, " FOR SHARE NOWAIT");
    case CORM_LOCK_SHARE_SKIP_LOCKED:
        return corm_strbuf_append(sql, " FOR SHARE SKIP LOCKED");
    default:
        return CORM_ERR_TYPE;
    }
}

/* ── SELECT SQL builder ── */

/* Render the WITH clause for CTEs — before SELECT, param_idx starting at 0. */
static corm_err_t
build_select_with_ctes(corm_query_t* q, corm_strbuf_t* sql, corm_backend_type_t bt)
{
    int cte_pi = 0;
    SQL_TRY(corm_strbuf_append(sql, "WITH "));
    bool need_recursive = false;
    for (int i = 0; i < q->cte_count; i++) {
        if (q->ctes[i].recursive) {
            need_recursive = true;
            break;
        }
    }
    if (need_recursive && bt != CORM_BACKEND_ORACLE) {
        SQL_TRY(corm_strbuf_append(sql, "RECURSIVE "));
    }
    for (int i = 0; i < q->cte_count; i++) {
        if (i > 0) {
            SQL_TRY(corm_strbuf_append(sql, ", "));
        }
        SQL_TRY(corm__builder_qident(sql, bt, q->ctes[i].name));
        SQL_TRY(corm_strbuf_append(sql, " AS ("));
        /* Re-render CTE SQL with this backend's placeholder style, renumbering params */
        corm_strbuf_t cte_sql;
        corm_strbuf_init(&cte_sql);
        corm_err_t cerr =
            corm__builder_append_renum_placeholders(&cte_sql, bt, q->ctes[i].sql, &cte_pi);
        if (cerr != CORM_OK) {
            corm_strbuf_free(&cte_sql);
            return cerr;
        }
        cerr = corm_strbuf_append(sql, corm_strbuf_cstr(&cte_sql));
        corm_strbuf_free(&cte_sql);
        if (cerr != CORM_OK) {
            return cerr;
        }
        SQL_TRY(corm_strbuf_append(sql, ")"));
    }
    SQL_TRY(corm_strbuf_append(sql, " "));
    return CORM_OK;
}

/* Append ORDER BY guard, LIMIT/OFFSET (per-dialect) and the locking clause. */
static corm_err_t
build_select_limit_offset(corm_query_t* q, corm_strbuf_t* sql, corm_backend_type_t bt)
{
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
    if (bt == CORM_BACKEND_ORACLE) {
        if (q->offset > 0) {
            SQL_TRY(corm_strbuf_appendf(sql, " OFFSET %d ROWS", q->offset));
        }
        if (q->limit > 0) {
            SQL_TRY(corm_strbuf_appendf(sql, " FETCH NEXT %d ROWS ONLY", q->limit));
        }
    } else if (q->limit > 0) {
        /* All other SQL backends: inline literal numbers — LIMIT/OFFSET are always
         * integers, no injection risk, avoids PG $N placeholder complexity */
        SQL_TRY(corm_strbuf_appendf(sql, " LIMIT %d", q->limit));
        if (q->offset > 0) {
            SQL_TRY(corm_strbuf_appendf(sql, " OFFSET %d", q->offset));
        }
    } else if (q->offset > 0) {
        if (bt == CORM_BACKEND_POSTGRES) {
            SQL_TRY(corm_strbuf_appendf(sql, " OFFSET %d", q->offset));
        } else if (bt == CORM_BACKEND_MYSQL) {
            SQL_TRY(corm_strbuf_appendf(sql, " LIMIT 18446744073709551615 OFFSET %d", q->offset));
        } else {
            SQL_TRY(corm_strbuf_appendf(sql, " LIMIT -1 OFFSET %d", q->offset));
        }
    }
    SQL_TRY(append_lock_clause(sql, bt, q->lock_mode));
    return CORM_OK;
}
static corm_err_t
build_select_sql(corm_query_t* q, corm_strbuf_t* sql, corm_backend_type_t bt)
{
    if (q->cte_count > 0 && bt != CORM_BACKEND_MONGODB) {
        SQL_TRY(build_select_with_ctes(q, sql, bt));
    }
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
    SQL_TRY(corm__builder_qident(sql, bt, corm_query_effective_table(q)));
    const corm_field_t* sd = find_soft_delete_field(q);
    int                 where_pi = q->cte_count > 0 ? corm_query_cte_param_count(q) : 0;
    if (q->joins.len > 0) {
        SQL_TRY(corm_strbuf_append(sql, " "));
        SQL_TRY(corm__builder_append_with_placeholders(
            sql, bt, corm_strbuf_cstr(&q->joins), &where_pi));
    }
    SQL_TRY(build_where_clause(q, sql, bt, sd, &where_pi));
    if (q->group.len > 0) {
        SQL_TRY(corm_strbuf_appendf(sql, " GROUP BY %s", corm_strbuf_cstr(&q->group)));
    }
    if (q->having.len > 0) {
        SQL_TRY(corm_strbuf_append(sql, " HAVING "));
        SQL_TRY(corm__builder_append_with_placeholders(
            sql, bt, corm_strbuf_cstr(&q->having), &where_pi));
    }
    SQL_TRY(build_select_limit_offset(q, sql, bt));
    return CORM_OK;
}

/* ── UPDATE SQL builder ── */

static corm_err_t
build_update_sql(corm_query_t* q, corm_strbuf_t* sql, corm_backend_type_t bt)
{
    SQL_TRY(corm_strbuf_append(sql, "UPDATE "));
    SQL_TRY(corm__builder_qident(sql, bt, corm_query_effective_table(q)));
    SQL_TRY(corm_strbuf_append(sql, " SET "));
    if (q->set_clause.len > 0) {
        SQL_TRY(
            corm__builder_append_with_placeholders(sql, bt, corm_strbuf_cstr(&q->set_clause), 0));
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
            SQL_TRY(corm__builder_qident(sql, bt, f->name));
            SQL_TRY(corm_strbuf_append(sql, " = "));
            corm_dialect_placeholder_str(bt, count, ph_buf, sizeof(ph_buf));
            SQL_TRY(corm_strbuf_append(sql, ph_buf));
            count++;
        }
    }
    const corm_field_t* sd = find_soft_delete_field(q);
    if (q->expr_where || q->where.len > 0 || sd) {
        int where_offset;
        if (q->set_clause.len > 0) {
            const char* s = corm_strbuf_cstr(&q->set_clause);
            int         n = 0;
            const char* p = s;
            while ((p = corm_find_next_placeholder(p, bt)) != NULL) {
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
        SQL_TRY(build_where_clause(q, sql, bt, sd, &where_offset));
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

/* ── DELETE SQL builder ── */

static corm_err_t
build_delete_sql(corm_query_t* q, corm_strbuf_t* sql, corm_backend_type_t bt)
{
    SQL_TRY(corm_strbuf_append(sql, "DELETE FROM "));
    SQL_TRY(corm__builder_qident(sql, bt, corm_query_effective_table(q)));
    int del_pi = 0;
    SQL_TRY(build_where_clause(q, sql, bt, NULL, &del_pi));
    if (q->returning.len > 0) {
        const char* ret = corm_strbuf_cstr(&q->returning);
        if (!corm_is_valid_returning_clause(ret)) {
            return CORM_ERR_TYPE;
        }
        SQL_TRY(corm_strbuf_appendf(sql, " RETURNING %s", ret));
    }
    return CORM_OK;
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
    if (q->lock_mode != CORM_LOCK_NONE && q->op != CORM_OP_SELECT) {
        return CORM_ERR_TYPE;
    }
    if (q->cte_count > 0 && q->op != CORM_OP_SELECT) {
        return CORM_ERR_UNSUPPORTED;
    }
    corm_err_t err;
    switch (q->op) {
    case CORM_OP_SELECT:
        err = build_select_sql(q, sql, bt);
        break;
    case CORM_OP_INSERT:
        err = corm__builder_build_insert_sql(q, sql, bt);
        break;
    case CORM_OP_UPDATE:
        err = build_update_sql(q, sql, bt);
        break;
    case CORM_OP_DELETE:
        err = build_delete_sql(q, sql, bt);
        break;
    default:
        err = CORM_ERR_GENERIC;
        break;
    }
    if (err == CORM_OK) {
        corm_strbuf_clear(&q->last_build_sql);
        corm_strbuf_append(&q->last_build_sql, corm_strbuf_cstr(sql));
    }
    return err;
}
