#include "corm/corm.h"
#include "corm/expr.h"
#include "internal/builder_internal.h"
#include "internal/corm_internal.h"

/* ── Placeholder scanning: finds ?/$N/:name slots in SQL text ── */

/* Scan state shared by the corm_find_next_placeholder step helpers. */
typedef struct {
    bool in_single;
    bool single_backslash;
    bool in_double;
    bool in_backtick;
    bool in_bracket;
} ph_scan_state_t;

/* True if c is an identifier body character [A-Za-z0-9_]. */
bool
corm__builder_is_ident_char_or_digit(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}
bool
corm__builder_is_ident_start_char(char c)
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
    if (!corm__builder_is_ident_start_char(*t)) {
        return 0;
    }
    t++;
    while (corm__builder_is_ident_char_or_digit(*t)) {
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
        (p == text || !corm__builder_is_ident_char_or_digit(p[-1]))) {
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
            p[1] <= '9' && (p == text || !corm__builder_is_ident_char_or_digit(p[-1]))) {
            const char* d = p + 1;
            while (*d >= '0' && *d <= '9') {
                d++;
            }
            if (!corm__builder_is_ident_char_or_digit(*d) && *d != '$') {
                if (out_len) {
                    *out_len = (size_t)(d - p);
                }
                return p;
            }
        }
        if (renum_dialect && bt == CORM_BACKEND_ORACLE && *p == ':' && p[1] >= '1' && p[1] <= '9' &&
            (p == text || (!corm__builder_is_ident_char_or_digit(p[-1]) && p[-1] != ':'))) {
            const char* d = p + 1;
            while (*d >= '0' && *d <= '9') {
                d++;
            }
            if (!corm__builder_is_ident_char_or_digit(*d) && *d != ':') {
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
corm_err_t
corm__builder_append_renum_placeholders(corm_strbuf_t*      sql,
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
corm_err_t
corm__builder_append_with_placeholders(corm_strbuf_t*      sql,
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
corm_err_t
corm__builder_rebind_expr_where(corm_query_t* q, corm_backend_type_t bt)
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
