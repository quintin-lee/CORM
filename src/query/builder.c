#include "corm/corm.h"
#include "corm/expr.h"
#include "internal/corm_internal.h"

/* ── SQL builder: builds SQL strings from query state ── */

/* Scan state shared by the corm_find_next_placeholder step helpers. */
typedef struct {
    bool in_single;
    bool single_backslash;
    bool in_double;
    bool in_backtick;
    bool in_bracket;
} ph_scan_state_t;

#define SQL_TRY(expr)                                                                              \
    do {                                                                                           \
        corm_err_t _sb_err = (expr);                                                               \
        if (_sb_err != CORM_OK) {                                                                  \
            return _sb_err;                                                                        \
        }                                                                                          \
    } while (0)

/* Append a dialect-quoted identifier */
static corm_err_t
qident(corm_strbuf_t* sql, corm_backend_type_t bt, const char* name)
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
static bool
is_ident_char_or_digit(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}
static bool
is_ident_start_char(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

/* Match a PostgreSQL dollar-quote opening tag ($tag$ or $$) at p.
 * Returns total tag length including both '$' delimiters, or 0 if not a tag. */
static size_t
pg_dollar_tag_len(const char* p)
{
    if (*p != '$') {
        return 0;
    }
    const char* t = p + 1;
    if (*t == '$') {
        return 2;
    }
    if (!is_ident_start_char(*t)) {
        return 0;
    }
    t++;
    while (is_ident_char_or_digit(*t)) {
        t++;
    }
    if (*t != '$') {
        return 0;
    }
    return (size_t)(t - p + 1);
}
static const char*
skip_block_comment(const char* p, corm_backend_type_t bt)
{
    p += 2;
    if (bt == CORM_BACKEND_POSTGRES) {
        int depth = 1;
        while (*p && depth > 0) {
            if (*p == '/' && *(p + 1) == '*') {
                depth++;
                p += 2;
            } else if (*p == '*' && *(p + 1) == '/') {
                depth--;
                p += 2;
            } else {
                p++;
            }
        }
        return (depth > 0) ? NULL : (p - 1);
    }
    while (*p && !(*p == '*' && *(p + 1) == '/')) {
        p++;
    }
    return (*p == '\0') ? NULL : (p + 1);
}
static const char*
skip_dollar_quote(const char* p, bool* handled)
{
    size_t tlen = pg_dollar_tag_len(p);
    if (tlen == 0) {
        *handled = false;
        return p;
    }
    *handled = true;
    const char* cur = p + tlen;
    while (*cur) {
        if (*cur == '$' && strncmp(cur, p, tlen) == 0) {
            return cur + tlen - 1;
        }
        cur++;
    }
    return NULL;
}

/* Find the next unquoted, uncommented '?' placeholder in `text`, skipping
 * dialect-specific string literals, quoted identifiers, dollar-quotes, and
 * line/block comments (including PostgreSQL nested comments and E'...'). */

/* Step helpers return 0 = not handled by this step, 1 = handled (the scan
 * loop continues from the advanced position), or -1 = no placeholder can
 * exist in the remaining text. A handled step stores the next scan
 * position in *pp; the loop's own increment advances past it. */

static int
ph_step_string_states(ph_scan_state_t* st, const char** pp, corm_backend_type_t bt)
{
    const char* p = *pp;
    if (st->in_single) {
        if (st->single_backslash && *p == '\\' && *(p + 1) != '\0') {
            p++;
        } else if (*p == '\'') {
            if (*(p + 1) == '\'') {
                p++;
            } else {
                st->in_single = false;
                st->single_backslash = false;
            }
        }
        *pp = p;
        return 1;
    }
    if (st->in_double) {
        if (bt == CORM_BACKEND_MYSQL && *p == '\\' && *(p + 1) != '\0') {
            p++;
        } else if (*p == '"') {
            if (*(p + 1) == '"') {
                p++;
            } else {
                st->in_double = false;
            }
        }
        *pp = p;
        return 1;
    }
    if (st->in_backtick) {
        if (*p == '`') {
            if (*(p + 1) == '`') {
                p++;
            } else {
                st->in_backtick = false;
            }
        }
        *pp = p;
        return 1;
    }
    if (st->in_bracket) {
        if (*p == ']') {
            st->in_bracket = false;
        }
        *pp = p;
        return 1;
    }
    return 0;
}
static int
ph_step_line_comment(ph_scan_state_t* st, const char** pp, corm_backend_type_t bt)
{
    (void)st;
    const char* p = *pp;
    if (!((*p == '-' && *(p + 1) == '-') || (bt == CORM_BACKEND_MYSQL && *p == '#'))) {
        return 0;
    }
    p += (*p == '#') ? 1 : 2;
    while (*p && *p != '\n') {
        p++;
    }
    if (*p == '\0') {
        return -1;
    }
    *pp = p;
    return 1;
}
static int
ph_step_block_comment(ph_scan_state_t* st, const char** pp, corm_backend_type_t bt)
{
    (void)st;
    const char* p = *pp;
    if (!(*p == '/' && *(p + 1) == '*')) {
        return 0;
    }
    p = skip_block_comment(p, bt);
    if (!p) {
        return -1;
    }
    *pp = p;
    return 1;
}
static int
ph_step_pg_literal(ph_scan_state_t* st, const char** pp, corm_backend_type_t bt, const char* text)
{
    const char* p = *pp;
    if (bt == CORM_BACKEND_POSTGRES && (*p == 'E' || *p == 'e') && *(p + 1) == '\'' &&
        (p == text || !is_ident_char_or_digit(p[-1]))) {
        st->in_single = true;
        st->single_backslash = true;
        p++; /* step onto opening quote; loop advances past it */
        *pp = p;
        return 1;
    }
    if (bt == CORM_BACKEND_POSTGRES && *p == '$') {
        bool handled = false;
        p = skip_dollar_quote(p, &handled);
        if (handled) {
            if (!p) {
                return -1;
            }
            *pp = p;
            return 1;
        }
    }
    return 0;
}
static int
ph_step_plain_char(ph_scan_state_t* st, const char** pp, corm_backend_type_t bt)
{
    const char* p = *pp;
    if (*p == '\'') {
        st->in_single = true;
        st->single_backslash = (bt == CORM_BACKEND_MYSQL);
    } else if (*p == '"') {
        st->in_double = true;
    } else if (*p == '`' && (bt == CORM_BACKEND_MYSQL || bt == CORM_BACKEND_SQLITE)) {
        st->in_backtick = true;
    } else if (*p == '[' && bt == CORM_BACKEND_SQLITE) {
        st->in_bracket = true;
    } else if (*p == '?') {
        return 1;
    }
    return 0;
}
static const char*
find_next_placeholder_impl(const char*         text,
                           corm_backend_type_t bt,
                           bool                renum_dialect,
                           size_t*             out_len)
{
    if (out_len) {
        *out_len = 0;
    }
    if (!text) {
        return NULL;
    }
    ph_scan_state_t st = {false, false, false, false, false};

    for (const char* p = text; *p; p++) {
        int rc = ph_step_string_states(&st, &p, bt);
        if (rc == 1) {
            continue;
        }
        rc = ph_step_line_comment(&st, &p, bt);
        if (rc == -1) {
            return NULL;
        }
        if (rc == 1) {
            continue;
        }
        rc = ph_step_block_comment(&st, &p, bt);
        if (rc == -1) {
            return NULL;
        }
        if (rc == 1) {
            continue;
        }
        rc = ph_step_pg_literal(&st, &p, bt, text);
        if (rc == -1) {
            return NULL;
        }
        if (rc == 1) {
            continue;
        }
        if (renum_dialect && bt == CORM_BACKEND_POSTGRES && *p == '$' && p[1] >= '1' &&
            p[1] <= '9' && (p == text || !is_ident_char_or_digit(p[-1]))) {
            const char* d = p + 1;
            while (*d >= '0' && *d <= '9') {
                d++;
            }
            if (!is_ident_char_or_digit(*d) && *d != '$') {
                if (out_len) {
                    *out_len = (size_t)(d - p);
                }
                return p;
            }
        }
        if (renum_dialect && bt == CORM_BACKEND_ORACLE && *p == ':' && p[1] >= '1' && p[1] <= '9' &&
            (p == text || (!is_ident_char_or_digit(p[-1]) && p[-1] != ':'))) {
            const char* d = p + 1;
            while (*d >= '0' && *d <= '9') {
                d++;
            }
            if (!is_ident_char_or_digit(*d) && *d != ':') {
                if (out_len) {
                    *out_len = (size_t)(d - p);
                }
                return p;
            }
        }
        if (ph_step_plain_char(&st, &p, bt) == 1) {
            if (out_len) {
                *out_len = 1;
            }
            return p;
        }
    }
    return NULL;
}

const char*
corm_find_next_placeholder(const char* text, corm_backend_type_t bt)
{
    return find_next_placeholder_impl(text, bt, false, NULL);
}

const char*
corm_find_next_renum_placeholder(const char* text, corm_backend_type_t bt, size_t* out_len)
{
    return find_next_placeholder_impl(text, bt, true, out_len);
}
static corm_err_t
append_renum_placeholders(corm_strbuf_t*      sql,
                          corm_backend_type_t bt,
                          const char*         text,
                          int*                pi_inout)
{
    int  pi = pi_inout ? *pi_inout : 0;
    char ph_buf[16];
    while (*text) {
        size_t      ph_len = 0;
        const char* qm = corm_find_next_renum_placeholder(text, bt, &ph_len);
        if (qm) {
            SQL_TRY(corm_strbuf_appendn(sql, text, (size_t)(qm - text)));
            corm_dialect_placeholder_str(bt, pi++, ph_buf, sizeof(ph_buf));
            SQL_TRY(corm_strbuf_append(sql, ph_buf));
            text = qm + ph_len;
        } else {
            SQL_TRY(corm_strbuf_append(sql, text));
            break;
        }
    }
    if (pi_inout) {
        *pi_inout = pi;
    }
    return CORM_OK;
}

/* Append `text` rewriting `?` to dialect-aware placeholders starting at
 * `*pi_inout` (advancing it for each rewritten placeholder). */
static corm_err_t
append_with_placeholders(corm_strbuf_t*      sql,
                         corm_backend_type_t bt,
                         const char*         text,
                         int*                pi_inout)
{
    int  pi = pi_inout ? *pi_inout : 0;
    char ph_buf[16];
    while (*text) {
        const char* qm = corm_find_next_placeholder(text, bt);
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
    if (pi_inout) {
        *pi_inout = pi;
    }
    return CORM_OK;
}

/* Re-bind expression-tree WHERE params, placing them ahead of tail HAVING params. */
static corm_err_t
rebind_expr_where(corm_query_t* q, corm_backend_type_t bt)
{
    corm_query_drop_expr_params(q);
    int pre_count = q->param_count;
    int bound = corm_expr_bind_params(q->expr_where, q);
    if (bound < 0) {
        return CORM_ERR_NOMEM;
    }
    q->expr_bound_count = bound;
    if (bound > 0 && q->op == CORM_OP_SELECT && q->having.len > 0 && q->having.buf) {
        int         having_ph = 0;
        const char* hp = q->having.buf;
        while ((hp = corm_find_next_placeholder(hp, bt)) != NULL) {
            having_ph++;
            hp++;
        }
        if (having_ph > 0 && pre_count >= having_ph) {
            corm_value_t* tmp = (corm_value_t*)corm_malloc((size_t)bound * sizeof(corm_value_t));
            if (!tmp) {
                corm_query_drop_expr_params(q);
                return CORM_ERR_NOMEM;
            }
            int insert_at = pre_count - having_ph;
            memcpy(tmp, &q->params[pre_count], (size_t)bound * sizeof(corm_value_t));
            memmove(&q->params[insert_at + bound],
                    &q->params[insert_at],
                    (size_t)having_ph * sizeof(corm_value_t));
            memcpy(&q->params[insert_at], tmp, (size_t)bound * sizeof(corm_value_t));
            corm_free(tmp);
        }
    }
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
            SQL_TRY(qident(sql, bt, sd->name));
            SQL_TRY(corm_strbuf_append(sql, " IS NULL"));
        }
        SQL_TRY(rebind_expr_where(q, bt));
    } else if (q->where.len > 0) {
        SQL_TRY(corm_strbuf_append(sql, " WHERE "));
        if (sd) {
            SQL_TRY(corm_strbuf_append(sql, "("));
        }
        SQL_TRY(append_with_placeholders(sql, bt, corm_strbuf_cstr(&q->where), &pi));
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
        SQL_TRY(qident(sql, bt, q->ctes[i].name));
        SQL_TRY(corm_strbuf_append(sql, " AS ("));
        /* Re-render CTE SQL with this backend's placeholder style, renumbering params */
        corm_strbuf_t cte_sql;
        corm_strbuf_init(&cte_sql);
        corm_err_t cerr = append_renum_placeholders(&cte_sql, bt, q->ctes[i].sql, &cte_pi);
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
    SQL_TRY(qident(sql, bt, corm_query_effective_table(q)));
    const corm_field_t* sd = find_soft_delete_field(q);
    int                 where_pi = q->cte_count > 0 ? corm_query_cte_param_count(q) : 0;
    if (q->joins.len > 0) {
        SQL_TRY(corm_strbuf_append(sql, " "));
        SQL_TRY(append_with_placeholders(sql, bt, corm_strbuf_cstr(&q->joins), &where_pi));
    }
    SQL_TRY(build_where_clause(q, sql, bt, sd, &where_pi));
    if (q->group.len > 0) {
        SQL_TRY(corm_strbuf_appendf(sql, " GROUP BY %s", corm_strbuf_cstr(&q->group)));
    }
    if (q->having.len > 0) {
        SQL_TRY(corm_strbuf_append(sql, " HAVING "));
        SQL_TRY(append_with_placeholders(sql, bt, corm_strbuf_cstr(&q->having), &where_pi));
    }
    SQL_TRY(build_select_limit_offset(q, sql, bt));
    return CORM_OK;
}

/* ── Oracle MERGE INTO builder for upsert ── */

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
        SQL_TRY(qident(sql, CORM_BACKEND_ORACLE, col_buf));
        SQL_TRY(corm_strbuf_append(sql, " = src."));
        SQL_TRY(qident(sql, CORM_BACKEND_ORACLE, col_buf));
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
    while (is_ident_char_or_digit(*col_end)) {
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
        SQL_TRY(qident(rewritten, bt, col_buf));
        SQL_TRY(corm_strbuf_append(rewritten, ")"));
    } else {
        SQL_TRY(corm_strbuf_append(rewritten, "src."));
        SQL_TRY(qident(rewritten, bt, col_buf));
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
        if (expect_lhs && is_ident_start_char(*p)) {
            const char* start = p;
            while (is_ident_char_or_digit(*p)) {
                p++;
            }
            size_t len = (size_t)(p - start);
            if (len >= 128) {
                return CORM_ERR_BOUNDS;
            }
            char buf[128];
            memcpy(buf, start, len);
            buf[len] = '\0';
            err = qident(rewritten, bt, buf);
            expect_lhs = false;
            continue;
        }
        expect_lhs = false;
        if ((p == set_expr || !is_ident_char_or_digit(p[-1])) &&
            corm_ascii_strncasecmp(p, "excluded.", 9) == 0 && is_ident_start_char(p[9])) {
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
        err = append_with_placeholders(
            sql, CORM_BACKEND_ORACLE, corm_strbuf_cstr(&rewritten), val_pi);
    }
    corm_strbuf_free(&rewritten);
    return err;
}
static corm_err_t
build_oracle_merge_sql(corm_query_t* q, corm_strbuf_t* sql, const char* cols, const char* action)
{
    SQL_TRY(corm_strbuf_append(sql, "MERGE INTO "));
    SQL_TRY(qident(sql, CORM_BACKEND_ORACLE, corm_query_effective_table(q)));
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
        SQL_TRY(qident(sql, CORM_BACKEND_ORACLE, f->name));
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
        SQL_TRY(qident(sql, CORM_BACKEND_ORACLE, f->name));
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
        SQL_TRY(qident(sql, CORM_BACKEND_ORACLE, f->name));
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
    SQL_TRY(qident(sql, bt, corm_query_effective_table(q)));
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
        SQL_TRY(qident(sql, CORM_BACKEND_MYSQL, first_col));
        SQL_TRY(corm_strbuf_append(sql, " = "));
        return qident(sql, CORM_BACKEND_MYSQL, first_col);
    }
    const char* upd_rhs = skip_do_update_set_prefix(action);
    if (upd_rhs) {
        corm_strbuf_t rewritten;
        corm_strbuf_init(&rewritten);
        corm_err_t err = rewrite_excluded_clause(&rewritten, CORM_BACKEND_MYSQL, upd_rhs, true);
        if (err == CORM_OK) {
            err = append_with_placeholders(
                sql, CORM_BACKEND_MYSQL, corm_strbuf_cstr(&rewritten), val_pi);
        }
        corm_strbuf_free(&rewritten);
        return err;
    }
    return append_with_placeholders(sql, CORM_BACKEND_MYSQL, action, val_pi);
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
        SQL_TRY(append_with_placeholders(sql, bt, action, val_pi));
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
                SQL_TRY(qident(sql, bt, m->primary_keys[i]->name));
            }
        } else if (m->primary_key) {
            SQL_TRY(corm_strbuf_append(sql, " RETURNING "));
            SQL_TRY(qident(sql, bt, m->primary_key->name));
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
            SQL_TRY(qident(sql, bt, pk->name));
            SQL_TRY(corm_strbuf_appendf(sql, " INTO %s", out_ph));
        }
    }
    return CORM_OK;
}
static corm_err_t
build_insert_sql(corm_query_t* q, corm_strbuf_t* sql, corm_backend_type_t bt)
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

/* ── UPDATE SQL builder ── */

static corm_err_t
build_update_sql(corm_query_t* q, corm_strbuf_t* sql, corm_backend_type_t bt)
{
    SQL_TRY(corm_strbuf_append(sql, "UPDATE "));
    SQL_TRY(qident(sql, bt, corm_query_effective_table(q)));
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
    SQL_TRY(qident(sql, bt, corm_query_effective_table(q)));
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
        err = build_insert_sql(q, sql, bt);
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
