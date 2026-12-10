#ifndef CROM_STRBUF_H
#define CROM_STRBUF_H

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "corm/types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Dynamic string buffer */
typedef struct {
    char*  buf;
    size_t len; /* length of string (excluding NUL) */
    size_t cap; /* allocated capacity */
} corm_strbuf_t;

#define CORM_STRBUF_INIT {.buf = NULL, .len = 0, .cap = 0}

static inline corm_err_t
corm_strbuf_init(corm_strbuf_t* sb)
{
    if (!sb) {
        return CORM_ERR_NULL;
    }
    sb->buf = NULL;
    sb->len = 0;
    sb->cap = 0;
    return CORM_OK;
}

static inline corm_err_t
corm_strbuf_grow(corm_strbuf_t* sb, size_t extra)
{
    if (!sb) {
        return CORM_ERR_NULL;
    }
    if (extra > SIZE_MAX - 1 || sb->len > SIZE_MAX - 1 - extra) {
        return CORM_ERR_NOMEM;
    }
    size_t needed = sb->len + extra + 1;
    if (needed <= sb->cap) {
        return CORM_OK;
    }
    size_t new_cap = sb->cap ? sb->cap * 2 : 64;
    if (sb->cap > SIZE_MAX / 2) {
        new_cap = needed;
    }
    while (new_cap < needed) {
        if (new_cap > SIZE_MAX / 2) {
            new_cap = needed;
            break;
        }
        new_cap *= 2;
    }
    char* tmp;
    if (sb->buf) {
        tmp = (char*)corm_realloc(sb->buf, new_cap);
    } else {
        tmp = (char*)corm_malloc(new_cap);
    }
    if (!tmp) {
        return CORM_ERR_NOMEM;
    }
    sb->buf = tmp;
    sb->cap = new_cap;
    return CORM_OK;
}

static inline corm_err_t
corm_strbuf_append(corm_strbuf_t* sb, const char* s)
{
    if (!sb || !s) {
        return CORM_ERR_NULL;
    }
    size_t     slen = strlen(s);
    corm_err_t err = corm_strbuf_grow(sb, slen);
    if (err) {
        return err;
    }
    memcpy(sb->buf + sb->len, s, slen);
    sb->len += slen;
    sb->buf[sb->len] = '\0';
    return CORM_OK;
}

static inline corm_err_t
corm_strbuf_appendn(corm_strbuf_t* sb, const char* s, size_t n)
{
    if (!sb) {
        return CORM_ERR_NULL;
    }
    if (!s) {
        if (n > 0) {
            return CORM_ERR_NULL;
        }
        corm_err_t err = corm_strbuf_grow(sb, 0);
        if (err) {
            return err;
        }
        sb->buf[sb->len] = '\0';
        return CORM_OK;
    }
    corm_err_t err = corm_strbuf_grow(sb, n);
    if (err) {
        return err;
    }
    if (n > 0) {
        memcpy(sb->buf + sb->len, s, n);
        sb->len += n;
    }
    sb->buf[sb->len] = '\0';
    return CORM_OK;
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 2, 3)))
#endif
static inline corm_err_t
corm_strbuf_appendf(corm_strbuf_t* sb, const char* fmt, ...)
{
    if (!sb || !fmt) {
        return CORM_ERR_NULL;
    }
    va_list ap;
    va_start(ap, fmt);
    int needed = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (needed < 0) {
        return CORM_ERR_GENERIC;
    }

    corm_err_t err = corm_strbuf_grow(sb, (size_t)needed);
    if (err) {
        return err;
    }

    va_start(ap, fmt);
    int written = vsnprintf(sb->buf + sb->len, (size_t)needed + 1, fmt, ap);
    va_end(ap);
    if (written < 0) {
        sb->buf[sb->len] = '\0';
        return CORM_ERR_GENERIC;
    }
    sb->len += (size_t)needed;
    return CORM_OK;
}

static inline void
corm_strbuf_clear(corm_strbuf_t* sb)
{
    if (!sb) {
        return;
    }
    sb->len = 0;
    if (sb->buf) {
        sb->buf[0] = '\0';
    }
}

static inline void
corm_strbuf_free(corm_strbuf_t* sb)
{
    if (!sb) {
        return;
    }
    corm_free(sb->buf);
    sb->buf = NULL;
    sb->len = 0;
    sb->cap = 0;
}

static inline const char*
corm_strbuf_cstr(corm_strbuf_t* sb)
{
    if (!sb) {
        return "";
    }
    return sb->buf ? sb->buf : "";
}

#ifdef __cplusplus
}
#endif

#endif /* CROM_STRBUF_H */
