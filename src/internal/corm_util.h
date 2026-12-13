/**
 * @file corm_util.h
 * @brief Internal inline utilities: monotonic timers, integer/URI parsers, and identifier checks.
 */
#ifndef CORM_UTIL_H
#define CORM_UTIL_H

#include "corm/corm_pub.h"

#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static inline uint64_t
corm_elapsed_us_monot(struct timespec start, struct timespec end)
{
    int64_t sec_diff = (int64_t)end.tv_sec - (int64_t)start.tv_sec;
    int64_t nsec_diff = (int64_t)end.tv_nsec - (int64_t)start.tv_nsec;
    if (sec_diff < 0) {
        return 0;
    }
    if (sec_diff > (INT64_MAX - 1000000) / 1000000) {
        return (uint64_t)INT64_MAX;
    }
    int64_t total_us = sec_diff * 1000000 + nsec_diff / 1000;
    return total_us > 0 ? (uint64_t)total_us : 0;
}

static inline int64_t
corm_safe_double_to_i64(double f)
{
    if (!isfinite(f) || f < -0x1p63 || f >= 0x1p63) {
        return 0;
    }
    return (int64_t)f;
}

/* Bounded field copy for DSN parsing: copies exactly len bytes, always
 * NUL-terminates. Returns CORM_OK, or CORM_ERR_BOUNDS when len overflows. */
static inline corm_err_t
corm_copy_field(char* dst, size_t dstsz, const char* src, size_t len)
{
    if (len >= dstsz) {
        return CORM_ERR_BOUNDS;
    }
    memcpy(dst, src, len);
    dst[len] = '\0';
    return CORM_OK;
}

static inline corm_err_t
corm_parse_nonneg_int_strict(const char* s, size_t len, int min_val, int max_val, int* out_val)
{
    if (!s || len == 0 || !out_val || len > 10) {
        return len == 0 ? CORM_ERR_TYPE : CORM_ERR_BOUNDS;
    }
    char buf[12];
    for (size_t i = 0; i < len; i++) {
        if (s[i] < '0' || s[i] > '9') {
            return CORM_ERR_TYPE;
        }
        buf[i] = s[i];
    }
    buf[len] = '\0';
    errno = 0;
    char* endp = NULL;
    long  v = strtol(buf, &endp, 10);
    if (errno != 0 || endp != buf + len) {
        return CORM_ERR_BOUNDS;
    }
    if (v < (long)min_val || v > (long)max_val) {
        return CORM_ERR_BOUNDS;
    }
    *out_val = (int)v;
    return CORM_OK;
}

static inline corm_err_t
corm_split_host_port(const char* hp, size_t len, char* host_out, size_t host_sz, int* port_out)
{
    if (!hp || !host_out || !port_out || host_sz == 0) {
        return CORM_ERR_NULL;
    }
    if (len == 0) {
        return CORM_OK;
    }
    if (hp[0] == '[') {
        const char* close = (const char*)memchr(hp, ']', len);
        if (!close || close == hp + 1) {
            return CORM_ERR_TYPE;
        }
        size_t inner_len = (size_t)(close - (hp + 1));
        size_t tail_off = (size_t)(close - hp) + 1;
        if (tail_off < len) {
            if (hp[tail_off] != ':') {
                return CORM_ERR_TYPE;
            }
            corm_err_t perr = corm_parse_nonneg_int_strict(
                hp + tail_off + 1, len - tail_off - 1, 1, 65535, port_out);
            if (perr != CORM_OK) {
                return perr;
            }
        }
        return corm_copy_field(host_out, host_sz, hp + 1, inner_len);
    }

    const char* c1 = (const char*)memchr(hp, ':', len);
    if (c1) {
        /* Reject unbracketed IPv6 or extra colons */
        const char* rest = c1 + 1;
        size_t      rest_len = len - (size_t)(rest - hp);
        if (memchr(rest, ':', rest_len) != NULL) {
            return CORM_ERR_TYPE;
        }
        corm_err_t perr = corm_parse_nonneg_int_strict(rest, rest_len, 1, 65535, port_out);
        if (perr != CORM_OK) {
            return perr;
        }
        size_t hlen = (size_t)(c1 - hp);
        if (hlen > 0) {
            return corm_copy_field(host_out, host_sz, hp, hlen);
        }
        return CORM_OK;
    }

    return corm_copy_field(host_out, host_sz, hp, len);
}

/** Check if an identifier is a simple un-qualified name ([A-Za-z_][A-Za-z0-9_]*).
 *  Rejects '*', '.', '$', leading digits, and whitespace. */
static inline bool
corm_is_simple_identifier(const char* name)
{
    if (!name || !*name) {
        return false;
    }
    unsigned char first = (unsigned char)name[0];
    if (!((first >= 'a' && first <= 'z') || (first >= 'A' && first <= 'Z') || first == '_')) {
        return false;
    }
    for (const char* p = name + 1; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '_')) {
            return false;
        }
    }
    return true;
}

/** Check if a field or table identifier is a simple identifier or a single
 *  table.column qualified identifier. Forbids '*' and multi-dot paths. */
static inline bool
corm_is_valid_identifier(const char* name)
{
    if (!name || !*name) {
        return false;
    }
    const char* dot = strchr(name, '.');
    if (!dot) {
        return corm_is_simple_identifier(name);
    }
    /* Qualified: exactly one dot, non-empty simple ident on both sides */
    if (dot == name || !dot[1] || strchr(dot + 1, '.') != NULL) {
        return false;
    }
    size_t left_len = (size_t)(dot - name);
    if (left_len >= 128) {
        return false;
    }
    char left[128];
    memcpy(left, name, left_len);
    left[left_len] = '\0';
    return corm_is_simple_identifier(left) && corm_is_simple_identifier(dot + 1);
}

/** Append an identifier wrapped in dialect quotes, doubling any embedded quote
 *  characters so identifier names cannot break out of quoting. */
static inline corm_err_t
corm_append_quoted_ident(corm_strbuf_t* sql, corm_backend_type_t bt, const char* name)
{
    if (!sql || !name) {
        return CORM_ERR_NULL;
    }
    const char* q = corm_dialect_quote(bt, name);
    if (!q || !q[0]) {
        return corm_strbuf_append(sql, name);
    }
    char       qch = q[0];
    corm_err_t err = corm_strbuf_appendn(sql, &qch, 1);
    if (err != CORM_OK) {
        return err;
    }
    for (const char* p = name; *p; p++) {
        if (*p == qch) {
            err = corm_strbuf_appendn(sql, &qch, 1);
            if (err != CORM_OK) {
                return err;
            }
        }
        err = corm_strbuf_appendn(sql, p, 1);
        if (err != CORM_OK) {
            return err;
        }
    }
    return corm_strbuf_appendn(sql, &qch, 1);
}

/** Append an optionally table-qualified identifier (e.g. "users.id"), quoting
 *  each segment individually as "users"."id" / `users`.`id`. */
static inline corm_err_t
corm_append_qualified_ident(corm_strbuf_t* sql, corm_backend_type_t bt, const char* name)
{
    if (!sql || !name) {
        return CORM_ERR_NULL;
    }
    const char* dot = strchr(name, '.');
    if (dot && dot != name && dot[1] != '\0') {
        size_t     tbl_len = (size_t)(dot - name);
        char       tbl_buf[256];
        corm_err_t err;
        if (tbl_len < sizeof(tbl_buf)) {
            memcpy(tbl_buf, name, tbl_len);
            tbl_buf[tbl_len] = '\0';
            err = corm_append_quoted_ident(sql, bt, tbl_buf);
            if (err != CORM_OK) {
                return err;
            }
            err = corm_strbuf_appendn(sql, ".", 1);
            if (err != CORM_OK) {
                return err;
            }
            return corm_append_quoted_ident(sql, bt, dot + 1);
        }
    }
    return corm_append_quoted_ident(sql, bt, name);
}

/** Scrub sensitive memory (e.g. DSNs/passwords) using volatile writes so the
 *  compiler cannot optimize away the zeroing before stack/heap release. */
static inline void
corm_secure_zero(void* ptr, size_t len)
{
    if (!ptr || len == 0) {
        return;
    }
    volatile unsigned char* p = (volatile unsigned char*)ptr;
    while (len--) {
        *p++ = 0;
    }
}

/** Decode URI %XX escapes into dst (NUL-terminated). Rejects malformed '%',
 *  %00 NUL-byte smuggling (CORM_ERR_TYPE), and buffer overflow (CORM_ERR_BOUNDS). */
static inline int
corm_hex_digit_val(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return 10 + (c - 'a');
    }
    if (c >= 'A' && c <= 'F') {
        return 10 + (c - 'A');
    }
    return -1;
}

static inline corm_err_t
corm_uri_percent_decode(const char* src, size_t len, char* dst, size_t dstsz)
{
    if (!dst || dstsz == 0) {
        return CORM_ERR_BOUNDS;
    }
    if (!src && len > 0) {
        return CORM_ERR_NULL;
    }
    size_t j = 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char ch = (unsigned char)src[i];
        if (ch == '%') {
            if (i + 2 >= len) {
                dst[0] = '\0';
                return CORM_ERR_TYPE;
            }
            int hi = corm_hex_digit_val(src[i + 1]);
            int lo = corm_hex_digit_val(src[i + 2]);
            if (hi < 0 || lo < 0) {
                dst[0] = '\0';
                return CORM_ERR_TYPE;
            }
            unsigned char decoded = (unsigned char)((hi << 4) | lo);
            if (decoded == '\0') {
                dst[0] = '\0';
                return CORM_ERR_TYPE;
            }
            ch = decoded;
            i += 2;
        }
        if (j + 1 >= dstsz) {
            dst[0] = '\0';
            return CORM_ERR_BOUNDS;
        }
        dst[j++] = (char)ch;
    }
    dst[j] = '\0';
    return CORM_OK;
}

/** Return the earliest '/' or '?' delimiter (or NULL if neither exists), so
 *  authority '@' scanning stops before both path and query components. */
static inline char*
corm_find_authority_end(char* s)
{
    if (!s) {
        return NULL;
    }
    char* slash = strchr(s, '/');
    char* qmark = strchr(s, '?');
    if (slash && qmark) {
        return slash < qmark ? slash : qmark;
    }
    return slash ? slash : qmark;
}

/** Find the last '@' strictly before limit (or end of string if limit is NULL). */
static inline char*
corm_find_last_at_before(char* start, const char* limit)
{
    if (!start) {
        return NULL;
    }
    const char* end = limit ? limit : start + strlen(start);
    for (char* p = (char*)end; p > start;) {
        p--;
        if (*p == '@') {
            return p;
        }
    }
    return NULL;
}

/** ASCII-only tolower helper (C11, locale-independent). */
static inline unsigned char
corm_ascii_tolower(unsigned char c)
{
    return (c >= 'A' && c <= 'Z') ? (unsigned char)(c + ('a' - 'A')) : c;
}

/** Locale-independent case-insensitive string equality (C11, replaces strcasecmp). */
static inline int
corm_ascii_strcasecmp(const char* a, const char* b)
{
    if (!a || !b) {
        return (a == b) ? 0 : (a ? 1 : -1);
    }
    while (*a && *b) {
        unsigned char ca = corm_ascii_tolower((unsigned char)*a);
        unsigned char cb = corm_ascii_tolower((unsigned char)*b);
        if (ca != cb) {
            return (int)ca - (int)cb;
        }
        a++;
        b++;
    }
    return (int)corm_ascii_tolower((unsigned char)*a) - (int)corm_ascii_tolower((unsigned char)*b);
}

/** Locale-independent case-insensitive prefix comparison (C11, replaces strncasecmp). */
static inline int
corm_ascii_strncasecmp(const char* a, const char* b, size_t n)
{
    if (n == 0) {
        return 0;
    }
    if (!a || !b) {
        return (a == b) ? 0 : (a ? 1 : -1);
    }
    for (size_t i = 0; i < n; i++) {
        unsigned char ca = corm_ascii_tolower((unsigned char)a[i]);
        unsigned char cb = corm_ascii_tolower((unsigned char)b[i]);
        if (ca != cb || ca == '\0') {
            return (int)ca - (int)cb;
        }
    }
    return 0;
}

#endif
