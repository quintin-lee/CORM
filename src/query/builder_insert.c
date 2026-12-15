#include "corm/corm.h"
#include "internal/corm_internal.h"
#include "internal/builder_internal.h"

/* ── SQL builder: INSERT / upsert / Oracle MERGE variants ── */

static corm_err_t
oracle_append_merge_on(corm_strbuf_t* sql, const char* cols)
{
    const char* p = cols;
    int         ci = 0;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == ',') {
            p++;
        }
        if (!*p) {
            break;
        }
        const char* start = p;
        while (*p && *p != ',' && *p != ' ' && *p != '\t') {
            p++;
        }
        size_t len = (size_t)(p - start);
        if (len == 0 || len >= 128) {
            return CORM_ERR_TYPE;
        }
        char col_buf[128];
        memcpy(col_buf, start, len);
        col_buf[len] = '\0';
        if (ci > 0) {
            SQL_TRY(corm_strbuf_append(sql, " AND "));
        }
        SQL_TRY(corm_strbuf_append(sql, "tgt."));
        SQL_TRY(corm__builder_qident(sql, CORM_BACKEND_ORACLE, col_buf));
        SQL_TRY(corm_strbuf_append(sql, " = src."));
        SQL_TRY(corm__builder_qident(sql, CORM_BACKEND_ORACLE, col_buf));
        ci++;
    }
    return ci > 0 ? CORM_OK : CORM_ERR_TYPE;
}
static const char*
skip_ws_ptr(const char* p)
{
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') {
        p++;
    }
    return p;
}
static bool
match_ci_word_ws(const char** pp, const char* word, size_t wlen, bool require_trail_ws)
{
    const char* p = skip_ws_ptr(*pp);
    if (corm_ascii_strncasecmp(p, word, wlen) != 0) {
        return false;
    }
    char next = p[wlen];
    if (next == ' ' || next == '\t' || next == '\n' || next == '\r') {
        *pp = skip_ws_ptr(p + wlen);
        return true;
    }
    if (!require_trail_ws && next == '\0') {
        *pp = p + wlen;
        return true;
    }
    return false;
}
static const char*
skip_do_update_set_prefix(const char* action)
{
    const char* p = action;
    if (!p || !match_ci_word_ws(&p, "do", 2, true) || !match_ci_word_ws(&p, "update", 6, true) ||
        !match_ci_word_ws(&p, "set", 3, true)) {
        return NULL;
    }
    return *p ? p : NULL;
}
static bool
is_do_nothing_action(const char* action)
{
    const char* p = action;
    return p && match_ci_word_ws(&p, "do", 2, true) && match_ci_word_ws(&p, "nothing", 7, false) &&
           *p == '\0';
}

/* Copy a single-quoted literal (handling '' escapes) verbatim; advance *pp past it. */
static corm_err_t
rewrite_copy_literal(corm_strbuf_t* rewritten, const char** pp)
{
    const char* p = *pp;
    const char* start = p++;
    while (*p) {
        if (*p == '\'') {
            if (p[1] == '\'') {
                p += 2;
                continue;
            }
            p++;
            break;
        }
        p++;
    }
    *pp = p;
    return corm_strbuf_appendn(rewritten, start, (size_t)(p - start));
}

/* Rewrite excluded.<col>/VALUES(<col>) to dialect source-alias form; advance *pp. */
static corm_err_t
rewrite_emit_excluded_ref(corm_strbuf_t* rewritten, corm_backend_type_t bt, const char** pp)
{
    const char* p = *pp;
    const char* col_start = p + 9; /* skip "excluded." */
    const char* col_end = col_start;
    while (corm__builder_is_ident_char_or_digit(*col_end)) {
        col_end++;
    }
    size_t clen = (size_t)(col_end - col_start);
    if (clen >= 128) {
        return CORM_ERR_BOUNDS;
    }
    char col_buf[128];
    memcpy(col_buf, col_start, clen);
    col_buf[clen] = '\0';
    *pp = col_end;
    if (bt == CORM_BACKEND_MYSQL) {
        SQL_TRY(corm_strbuf_append(rewritten, "VALUES("));
        SQL_TRY(corm__builder_qident(rewritten, bt, col_buf));
        SQL_TRY(corm_strbuf_append(rewritten, ")"));
    } else {
        SQL_TRY(corm_strbuf_append(rewritten, "src."));
        SQL_TRY(corm__builder_qident(rewritten, bt, col_buf));
    }
    return CORM_OK;
}
static corm_err_t
rewrite_excluded_clause(corm_strbuf_t*      rewritten,
                        corm_backend_type_t bt,
                        const char*         set_expr,
                        bool                quote_lhs)
{
    const char* p = set_expr;
    corm_err_t  err = CORM_OK;
    bool        expect_lhs = quote_lhs;
    int         paren_depth = 0;

    while (*p && err == CORM_OK) {
        if (*p == '\'') {
            err = rewrite_copy_literal(rewritten, &p);
            expect_lhs = false;
            continue;
        }
        if (expect_lhs && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) {
            err = corm_strbuf_appendn(rewritten, p++, 1);
            continue;
        }
        if (expect_lhs && *p == '"') {
            const char* start = p++;
            while (*p && *p != '"') {
                p++;
            }
            if (*p == '"') {
                p++;
            }
            err = corm_strbuf_appendn(rewritten, start, (size_t)(p - start));
            expect_lhs = false;
            continue;
        }
        if (expect_lhs && corm__builder_is_ident_start_char(*p)) {
            const char* start = p;
            while (corm__builder_is_ident_char_or_digit(*p)) {
                p++;
            }
            size_t len = (size_t)(p - start);
            if (len >= 128) {
                return CORM_ERR_BOUNDS;
            }
            char buf[128];
            memcpy(buf, start, len);
            buf[len] = '\0';
            err = corm__builder_qident(rewritten, bt, buf);
            expect_lhs = false;
            continue;
        }
        expect_lhs = false;
        if ((p == set_expr || !corm__builder_is_ident_char_or_digit(p[-1])) &&
            corm_ascii_strncasecmp(p, "excluded.", 9) == 0 &&
            corm__builder_is_ident_start_char(p[9])) {
            err = rewrite_emit_excluded_ref(rewritten, bt, &p);
            continue;
        }
        if (*p == '(') {
            paren_depth++;
        } else if (*p == ')' && paren_depth > 0) {
            paren_depth--;
        } else if (*p == ',' && paren_depth == 0 && quote_lhs) {
            expect_lhs = true;
        }
        err = corm_strbuf_appendn(rewritten, p++, 1);
    }
    return err;
}
static corm_err_t
oracle_append_merge_update(corm_strbuf_t* sql, const char* set_expr, int* val_pi)
{
    corm_strbuf_t rewritten;
    corm_strbuf_init(&rewritten);
    corm_err_t err = rewrite_excluded_clause(&rewritten, CORM_BACKEND_ORACLE, set_expr, true);
    if (err == CORM_OK) {
        err = corm_strbuf_append(sql, " WHEN MATCHED THEN UPDATE SET ");
    }
    if (err == CORM_OK) {
        err = corm__builder_append_with_placeholders(
            sql, CORM_BACKEND_ORACLE, corm_strbuf_cstr(&rewritten), val_pi);
    }
    corm_strbuf_free(&rewritten);
    return err;
}
static corm_err_t
build_oracle_merge_sql(corm_query_t* q, corm_strbuf_t* sql, const char* cols, const char* action)
{
    SQL_TRY(corm_strbuf_append(sql, "MERGE INTO "));
    SQL_TRY(corm__builder_qident(sql, CORM_BACKEND_ORACLE, corm_query_effective_table(q)));
    SQL_TRY(corm_strbuf_append(sql, " tgt USING (SELECT "));

    char ph_buf[16];
    int  val_pi = 0;
    for (int i = 0; i < q->model->field_count; i++) {
        corm_field_t* f = &q->model->fields[i];
        if (f->flags & CORM_FLAG_AUTOINC) {
            continue;
        }
        if (val_pi > 0) {
            SQL_TRY(corm_strbuf_append(sql, ", "));
        }
        corm_dialect_placeholder_str(CORM_BACKEND_ORACLE, val_pi++, ph_buf, sizeof(ph_buf));
        SQL_TRY(corm_strbuf_append(sql, ph_buf));
        SQL_TRY(corm_strbuf_append(sql, " AS "));
        SQL_TRY(corm__builder_qident(sql, CORM_BACKEND_ORACLE, f->name));
    }
    SQL_TRY(corm_strbuf_append(sql, " FROM DUAL) src ON ("));
    SQL_TRY(oracle_append_merge_on(sql, cols));
    SQL_TRY(corm_strbuf_append(sql, ")"));

    const char* upd_rhs = skip_do_update_set_prefix(action);
    if (upd_rhs) {
        SQL_TRY(oracle_append_merge_update(sql, upd_rhs, &val_pi));
    } else if (!is_do_nothing_action(action)) {
        return CORM_ERR_UNSUPPORTED;
    }

    SQL_TRY(corm_strbuf_append(sql, " WHEN NOT MATCHED THEN INSERT ("));
    int ci = 0;
    for (int i = 0; i < q->model->field_count; i++) {
        corm_field_t* f = &q->model->fields[i];
        if (f->flags & CORM_FLAG_AUTOINC) {
            continue;
        }
        if (ci > 0) {
            SQL_TRY(corm_strbuf_append(sql, ", "));
        }
        SQL_TRY(corm__builder_qident(sql, CORM_BACKEND_ORACLE, f->name));
        ci++;
    }
    SQL_TRY(corm_strbuf_append(sql, ") VALUES ("));
    ci = 0;
    for (int i = 0; i < q->model->field_count; i++) {
        corm_field_t* f = &q->model->fields[i];
        if (f->flags & CORM_FLAG_AUTOINC) {
            continue;
        }
        if (ci > 0) {
            SQL_TRY(corm_strbuf_append(sql, ", "));
        }
        SQL_TRY(corm_strbuf_append(sql, "src."));
        SQL_TRY(corm__builder_qident(sql, CORM_BACKEND_ORACLE, f->name));
        ci++;
    }
    SQL_TRY(corm_strbuf_append(sql, ")"));
    return CORM_OK;
}

/* ── INSERT SQL builder ── */

static corm_err_t
build_insert_cols_values(corm_query_t* q, corm_strbuf_t* sql, corm_backend_type_t bt, int* val_pi)
{
    SQL_TRY(corm_strbuf_append(sql, "INSERT INTO "));
    SQL_TRY(corm__builder_qident(sql, bt, corm_query_effective_table(q)));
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
        SQL_TRY(corm__builder_qident(sql, bt, f->name));
        count++;
    }
    SQL_TRY(corm_strbuf_append(sql, ") VALUES ("));
    char ph_buf[16];
    for (int i = 0; i < q->model->field_count; i++) {
        corm_field_t* f = &q->model->fields[i];
        if (f->flags & CORM_FLAG_AUTOINC) {
            continue;
        }
        if (*val_pi > 0) {
            SQL_TRY(corm_strbuf_append(sql, ", "));
        }
        corm_dialect_placeholder_str(bt, (*val_pi)++, ph_buf, sizeof(ph_buf));
        SQL_TRY(corm_strbuf_append(sql, ph_buf));
    }
    return corm_strbuf_append(sql, ")");
}
static corm_err_t
append_mysql_upsert(corm_strbuf_t* sql, const char* cols, const char* action, int* val_pi)
{
    SQL_TRY(corm_strbuf_append(sql, " ON DUPLICATE KEY UPDATE "));
    if (is_do_nothing_action(action)) {
        const char* p = cols;
        while (*p == ' ' || *p == '\t' || *p == '"' || *p == '`') {
            p++;
        }
        const char* s = p;
        while (*p && *p != ',' && *p != ' ' && *p != '\t' && *p != '"' && *p != '`') {
            p++;
        }
        size_t len = (size_t)(p - s);
        if (len == 0 || len >= 128) {
            return CORM_ERR_TYPE;
        }
        char first_col[128];
        memcpy(first_col, s, len);
        first_col[len] = '\0';
        SQL_TRY(corm__builder_qident(sql, CORM_BACKEND_MYSQL, first_col));
        SQL_TRY(corm_strbuf_append(sql, " = "));
        return corm__builder_qident(sql, CORM_BACKEND_MYSQL, first_col);
    }
    const char* upd_rhs = skip_do_update_set_prefix(action);
    if (upd_rhs) {
        corm_strbuf_t rewritten;
        corm_strbuf_init(&rewritten);
        corm_err_t err = rewrite_excluded_clause(&rewritten, CORM_BACKEND_MYSQL, upd_rhs, true);
        if (err == CORM_OK) {
            err = corm__builder_append_with_placeholders(
                sql, CORM_BACKEND_MYSQL, corm_strbuf_cstr(&rewritten), val_pi);
        }
        corm_strbuf_free(&rewritten);
        return err;
    }
    return corm__builder_append_with_placeholders(sql, CORM_BACKEND_MYSQL, action, val_pi);
}

/* ── Upsert / ON CONFLICT ── */
static corm_err_t
append_insert_upsert(corm_query_t* q, corm_strbuf_t* sql, corm_backend_type_t bt, int* val_pi)
{
    if (q->conflict_cols.len > 0 && q->conflict_action.len > 0) {
        const char* cols = corm_strbuf_cstr(&q->conflict_cols);
        const char* action = corm_strbuf_cstr(&q->conflict_action);
        if (!corm_is_valid_conflict_cols(cols) || !corm_is_valid_conflict_action(action)) {
            return CORM_ERR_TYPE;
        }
        if (bt == CORM_BACKEND_MYSQL) {
            return append_mysql_upsert(sql, cols, action, val_pi);
        }
        /* SQLite / PostgreSQL: ON CONFLICT(cols) action */
        SQL_TRY(corm_strbuf_append(sql, " ON CONFLICT("));
        SQL_TRY(corm_strbuf_append(sql, cols));
        SQL_TRY(corm_strbuf_append(sql, ") "));
        SQL_TRY(corm__builder_append_with_placeholders(sql, bt, action, val_pi));
    }
    return CORM_OK;
}

/* RETURNING clause — user-specified takes priority over PG/Oracle auto. */
static corm_err_t
append_insert_returning(corm_query_t* q, corm_strbuf_t* sql, corm_backend_type_t bt, int val_pi)
{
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
                SQL_TRY(corm__builder_qident(sql, bt, m->primary_keys[i]->name));
            }
        } else if (m->primary_key) {
            SQL_TRY(corm_strbuf_append(sql, " RETURNING "));
            SQL_TRY(corm__builder_qident(sql, bt, m->primary_key->name));
        }
    } else if (bt == CORM_BACKEND_ORACLE) {
        /* Auto-add RETURNING "pk" INTO :N for single integer primary keys so
         * oracle_exec can bind an OUT int64 variable and populate last_insert_id. */
        const corm_model_t* m = q->model;
        const corm_field_t* pk = NULL;
        if (m->primary_key_count == 1) {
            pk = m->primary_keys[0];
        } else if (m->primary_key_count == 0 && m->primary_key) {
            pk = m->primary_key;
        }
        if (pk && (pk->type == CORM_INT || pk->type == CORM_INT64)) {
            char out_ph[16];
            corm_dialect_placeholder_str(bt, val_pi, out_ph, sizeof(out_ph));
            SQL_TRY(corm_strbuf_append(sql, " RETURNING "));
            SQL_TRY(corm__builder_qident(sql, bt, pk->name));
            SQL_TRY(corm_strbuf_appendf(sql, " INTO %s", out_ph));
        }
    }
    return CORM_OK;
}
corm_err_t
corm__builder_build_insert_sql(corm_query_t* q, corm_strbuf_t* sql, corm_backend_type_t bt)
{
    if (bt == CORM_BACKEND_ORACLE && q->conflict_cols.len > 0 && q->conflict_action.len > 0) {
        const char* cols = corm_strbuf_cstr(&q->conflict_cols);
        const char* action = corm_strbuf_cstr(&q->conflict_action);
        if (!corm_is_valid_conflict_cols(cols) || !corm_is_valid_conflict_action(action)) {
            return CORM_ERR_TYPE;
        }
        return build_oracle_merge_sql(q, sql, cols, action);
    }

    int val_pi = 0;
    SQL_TRY(build_insert_cols_values(q, sql, bt, &val_pi));
    SQL_TRY(append_insert_upsert(q, sql, bt, &val_pi));
    SQL_TRY(append_insert_returning(q, sql, bt, val_pi));
    return CORM_OK;
}
