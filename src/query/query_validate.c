/**
 * @file query_validate.c
 * @brief Strict SQL query identifier, JOIN, GROUP BY, ORDER BY, and clause validation.
 */
#include "corm/corm.h"
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "internal/corm_internal.h"

/* ── Validation Helpers ── */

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
            if (*p == '\\') {
                return false; /* Reject backslash escapes (MySQL desync hazard) */
            }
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

/* Check if a keyword appears at a word boundary (case-insensitive). */
static bool
kw_at_boundary(const char* s, const char* kw)
{
    size_t kwlen = strlen(kw);
    size_t slen = strlen(s);
    if (slen < kwlen) {
        return false;
    }
    for (size_t i = 0; i <= slen - kwlen; i++) {
        if (corm_ascii_strncasecmp(s + i, kw, kwlen) != 0) {
            continue;
        }
        const char* p = s + i;
        bool        left_ok =
            (p == s || !((p[-1] >= 'a' && p[-1] <= 'z') || (p[-1] >= 'A' && p[-1] <= 'Z') ||
                         (p[-1] >= '0' && p[-1] <= '9') || p[-1] == '_'));
        const char* right = p + kwlen;
        bool        right_ok = (*right == '\0' ||
                         !((*right >= 'a' && *right <= 'z') || (*right >= 'A' && *right <= 'Z') ||
                           (*right >= '0' && *right <= '9') || *right == '_'));
        if (left_ok && right_ok) {
            return true;
        }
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

/* ── Clause Validators ── */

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

/* Identifiers may be quoted with double quotes or backticks (dialect-dependent
 * quoting, e.g. Oracle case-sensitive names); the quoted form must wrap a
 * valid identifier (optionally table-qualified when allow_qualified). */
static bool
query_is_valid_quoted_ident(const char* id, bool allow_qualified)
{
    if (!id || !*id) {
        return false;
    }
    /* Support "table"."col" or `table`.`col` when allow_qualified is true */
    if (allow_qualified && (id[0] == '"' || id[0] == '`')) {
        char        q = id[0];
        const char* sep = NULL;
        for (const char* p = id + 1; *p; p++) {
            if (*p == q && p[1] == '.' && p[2] == q) {
                sep = p;
                break;
            }
        }
        if (sep) {
            size_t tlen = (size_t)(sep - (id + 1));
            size_t clen = strlen(sep + 3);
            if (tlen == 0 || tlen >= 128 || clen < 2 || sep[3 + clen - 1] != q || clen - 1 >= 128) {
                return false;
            }
            char tbuf[128], cbuf[128];
            memcpy(tbuf, id + 1, tlen);
            tbuf[tlen] = '\0';
            memcpy(cbuf, sep + 3, clen - 1);
            cbuf[clen - 1] = '\0';
            return corm_is_simple_identifier(tbuf) && corm_is_simple_identifier(cbuf);
        }
    }
    size_t len = strlen(id);
    char   q = id[0];
    if ((q == '"' || q == '`') && len >= 2 && id[len - 1] == q) {
        char   inner[128];
        size_t inner_len = len - 2;
        if (inner_len == 0 || inner_len >= sizeof(inner)) {
            return false;
        }
        memcpy(inner, id + 1, inner_len);
        inner[inner_len] = '\0';
        return allow_qualified ? corm_is_valid_identifier(inner) : corm_is_simple_identifier(inner);
    }
    return allow_qualified ? corm_is_valid_identifier(id) : corm_is_simple_identifier(id);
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
        if (!query_is_valid_quoted_ident(id_buf, true)) {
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
        if (!query_is_valid_quoted_ident(lbuf, false)) {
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

/* Validate a raw JOIN clause. Allows JOIN keywords, identifiers, comments,
 * string literals, operators. Rejects semicolons and DDL/DML keywords. */
static bool
validate_clause_quoted(const char** pp)
{
    const char* p = *pp;
    char        quote = *p++;
    while (*p) {
        if (*p == '\\') {
            return false; /* Reject backslash escapes across dialects */
        }
        if (*p == quote) {
            if (p[1] == quote) {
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

static bool
validate_clause_tokens(const char* s, bool allow_ops)
{
    if (!s || !*s) {
        return false;
    }
    if (strchr(s, ';') != NULL || has_dangerous_keyword(s)) {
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
        if ((p[0] == '-' && p[1] == '-') || (p[0] == '/' && p[1] == '*') ||
            (p[0] == '*' && p[1] == '/') || *p == '#') {
            return false; /* Reject SQL comments */
        }
        if (*p == '\'' || *p == '"' || *p == '`') {
            if (!validate_clause_quoted(&p)) {
                return false;
            }
            continue;
        }
        if (*p >= '0' && *p <= '9') {
            while (*p >= '0' && *p <= '9') {
                p++;
            }
            if (*p == '.' && p[1] >= '0' && p[1] <= '9') {
                p++;
                while (*p >= '0' && *p <= '9') {
                    p++;
                }
            }
            continue;
        }
        if (*p == '?' || *p == '(' || *p == ')' || *p == ',' || *p == '.') {
            p++;
            continue;
        }
        if (allow_ops && (*p == '=' || *p == '<' || *p == '>' || *p == '!' || *p == '+' ||
                          *p == '-' || *p == '*' || *p == '/')) {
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
corm_is_valid_join_clause(const char* s)
{
    return validate_clause_tokens(s, true);
}

bool
corm_is_valid_group_clause(const char* s)
{
    return validate_clause_tokens(s, false);
}

bool
corm_is_valid_having_clause(const char* s)
{
    return validate_clause_tokens(s, true);
}

bool
corm_is_valid_set_expr(const char* s)
{
    return validate_clause_tokens(s, true);
}

bool
corm_is_valid_select_clause(const char* s)
{
    return validate_clause_tokens(s, true);
}
