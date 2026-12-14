/**
 * @file corm_dsn.c
 * @brief DSN scheme table and prefix parsing (scheme routing + body split).
 */
#include "corm/corm.h"
#include <ctype.h>
#include <string.h>

#include "internal/corm_internal.h"

/* Build a DSN scheme table entry; the length is derived from the literal so
 * the prefix and the number of bytes stripped can never drift apart. */
#define CORM_DSN_SCHEME(prefix, type, keep) {(prefix), sizeof(prefix) - 1, (type), (keep)}

/* One recognised DSN scheme. keep_scheme: hand the whole URI to the driver
 * (libmongoc parses it itself) instead of stripping the prefix. */
typedef struct {
    const char*         prefix; /* lowercase, including "://" */
    size_t              len;
    corm_backend_type_t type;
    bool                keep_scheme;
} corm_dsn_scheme_t;

static const corm_dsn_scheme_t k_dsn_schemes[] = {
    CORM_DSN_SCHEME("sqlite3://", CORM_BACKEND_SQLITE, false),
    CORM_DSN_SCHEME("sqlite://", CORM_BACKEND_SQLITE, false),
    CORM_DSN_SCHEME("mysql://", CORM_BACKEND_MYSQL, false),
    CORM_DSN_SCHEME("postgres://", CORM_BACKEND_POSTGRES, false),
    CORM_DSN_SCHEME("postgresql://", CORM_BACKEND_POSTGRES, false),
    CORM_DSN_SCHEME("mongodb://", CORM_BACKEND_MONGODB, true),
    CORM_DSN_SCHEME("mongodb+srv://", CORM_BACKEND_MONGODB, true),
    CORM_DSN_SCHEME("oracle://", CORM_BACKEND_ORACLE, false),
    CORM_DSN_SCHEME("oci://", CORM_BACKEND_ORACLE, false),
};

/* ASCII case-insensitive prefix test (RFC 3986: schemes are case-insensitive).
 * @p prefix must be lowercase. Stops safely at the end of @p s. */
static bool
corm_dsn_prefix_ieq(const char* s, const char* prefix, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        if (s[i] == '\0' || tolower((unsigned char)s[i]) != (unsigned char)prefix[i]) {
            return false;
        }
    }
    return true;
}

/* Find the table entry whose scheme prefixes @p dsn, or NULL. Entries that
 * keep the scheme for the driver must match exactly, because libmongoc only
 * accepts the lowercase spelling. */
static const corm_dsn_scheme_t*
corm_dsn_lookup_scheme(const char* dsn)
{
    for (size_t i = 0; i < sizeof(k_dsn_schemes) / sizeof(k_dsn_schemes[0]); i++) {
        const corm_dsn_scheme_t* e = &k_dsn_schemes[i];
        if (!corm_dsn_prefix_ieq(dsn, e->prefix, e->len)) {
            continue;
        }
        if (e->keep_scheme && strncmp(dsn, e->prefix, e->len) != 0) {
            continue;
        }
        return e;
    }
    return NULL;
}

/* Human-readable backend name used in open-time diagnostics. */
const char*
corm_backend_type_name(corm_backend_type_t type)
{
    switch (type) {
    case CORM_BACKEND_SQLITE:
        return "sqlite3";
    case CORM_BACKEND_MYSQL:
        return "mysql";
    case CORM_BACKEND_POSTGRES:
        return "postgres";
    case CORM_BACKEND_MONGODB:
        return "mongodb";
    case CORM_BACKEND_ORACLE:
        return "oracle";
    }
    return "unknown";
}

/* Length of a leading RFC 3986 scheme (ALPHA *(ALPHA / DIGIT / "+" / "-" /
 * ".")) that is immediately followed by "://"; 0 when @p s is not URI-like. */
static size_t
corm_dsn_scheme_span(const char* s)
{
    if (!isalpha((unsigned char)s[0])) {
        return 0;
    }
    size_t n = 1;
    while (isalnum((unsigned char)s[n]) || s[n] == '+' || s[n] == '-' || s[n] == '.') {
        n++;
    }
    return strncmp(s + n, "://", 3) == 0 ? n : 0;
}

/* Resolve a DSN that matched no table entry. Plain paths, ":memory:" and
 * SQLite "file:" URIs go to SQLite; any other "scheme://" is rejected rather
 * than silently opened as a local file. */
corm_err_t
corm_dsn_parse_fallback(const char* dsn, corm_backend_type_t* out_type, char* why, size_t why_sz)
{
    const char* p = dsn;
    while (isspace((unsigned char)*p)) {
        p++;
    }
    size_t span = corm_dsn_scheme_span(p);
    if (span > 0 && p != dsn) {
        snprintf(why, why_sz, "leading whitespace before the scheme");
        return CORM_ERR_DSN;
    }
    if (span > 0 && !(span == 4 && corm_dsn_prefix_ieq(p, "file", 4))) {
        int shown = span > 32 ? 32 : (int)span; /* scheme chars only: no credentials */
        for (size_t i = 0; i < sizeof(k_dsn_schemes) / sizeof(k_dsn_schemes[0]); i++) {
            if (corm_dsn_prefix_ieq(p, k_dsn_schemes[i].prefix, k_dsn_schemes[i].len)) {
                snprintf(why, why_sz, "scheme '%.*s' must be lowercase", shown, p);
                return CORM_ERR_DSN;
            }
        }
        snprintf(why, why_sz, "unsupported scheme '%.*s'", shown, p);
        return CORM_ERR_DSN;
    }
    *out_type = CORM_BACKEND_SQLITE;
    return CORM_OK;
}

/* Full DSN parser; on CORM_ERR_DSN writes a credential-free reason to @p why. */
corm_err_t
corm_dsn_parse_ex(
    const char* dsn, corm_backend_type_t* out_type, const char** out_body, char* why, size_t why_sz)
{
    if (dsn[0] == '\0') {
        snprintf(why, why_sz, "empty DSN");
        return CORM_ERR_DSN;
    }
    const corm_dsn_scheme_t* e = corm_dsn_lookup_scheme(dsn);
    if (!e) {
        corm_err_t err = corm_dsn_parse_fallback(dsn, out_type, why, why_sz);
        if (err == CORM_OK) {
            *out_body = dsn;
        }
        return err;
    }
    if (dsn[e->len] == '\0') {
        snprintf(why, why_sz, "nothing after '%s'", e->prefix);
        return CORM_ERR_DSN;
    }
    if (isspace((unsigned char)dsn[strlen(dsn) - 1])) {
        snprintf(why, why_sz, "trailing whitespace");
        return CORM_ERR_DSN;
    }
    *out_type = e->type;
    *out_body = e->keep_scheme ? dsn : dsn + e->len;
    return CORM_OK;
}

corm_err_t
corm_dsn_parse(const char* dsn, corm_backend_type_t* out_type, const char** out_body)
{
    if (!dsn || !out_type || !out_body) {
        return CORM_ERR_NULL;
    }
    char why[96];
    return corm_dsn_parse_ex(dsn, out_type, out_body, why, sizeof(why));
}
