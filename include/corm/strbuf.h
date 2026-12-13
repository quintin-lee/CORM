/**
 * @file strbuf.h
 * @brief Overflow-checked dynamically growing NUL-terminated string buffer.
 */
#ifndef CORM_STRBUF_H
#define CORM_STRBUF_H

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

/** Dynamic NUL-terminated string buffer backed by CORM's allocator hooks. */
typedef struct {
    char*  buf; /**< Heap buffer (NULL until first append or grow). */
    size_t len; /**< Byte length of string, excluding trailing NUL. */
    size_t cap; /**< Total allocated capacity in bytes. */
} corm_strbuf_t;

/** Static initializer for an empty stack-allocated corm_strbuf_t. */
#define CORM_STRBUF_INIT {.buf = NULL, .len = 0, .cap = 0}

/**
 * Initialize a string buffer to the empty state without allocating memory.
 *
 * @param sb Buffer to initialize (must not be NULL).
 * @return CORM_OK on success, CORM_ERR_NULL if sb is NULL.
 */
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

/**
 * Ensure capacity for at least `extra` additional bytes plus the trailing NUL.
 *
 * @param sb    Target buffer (must not be NULL).
 * @param extra Minimum number of additional bytes required.
 * @return CORM_OK on success, CORM_ERR_NULL if sb is NULL, or CORM_ERR_NOMEM on overflow/OOM.
 */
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

/**
 * Append a NUL-terminated C string to the buffer.
 *
 * @param sb Target buffer (must not be NULL).
 * @param s  String to append (must not be NULL).
 * @return CORM_OK on success, or an error code on NULL/OOM.
 */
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

/**
 * Append exactly `n` bytes from `s` and keep the buffer NUL-terminated.
 * Passing `s == NULL` with `n == 0` ensures an initialized NUL terminator only.
 *
 * @param sb Target buffer (must not be NULL).
 * @param s  Source bytes (may be NULL only when n == 0).
 * @param n  Number of bytes to copy from s.
 * @return CORM_OK on success, CORM_ERR_NULL on invalid NULL args, or CORM_ERR_NOMEM on OOM.
 */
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

/**
 * Format and append printf-style output to the buffer.
 *
 * @param sb  Target buffer (must not be NULL).
 * @param fmt printf format string (must not be NULL).
 * @return CORM_OK on success, CORM_ERR_NULL/CORM_ERR_GENERIC/CORM_ERR_NOMEM on failure.
 */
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

/**
 * Reset buffer length to zero while retaining the heap allocation for reuse.
 *
 * @param sb Target buffer (no-op if NULL).
 */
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

/**
 * Free any heap storage owned by `sb` and reset all fields to zero.
 *
 * @param sb Target buffer (no-op if NULL).
 */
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

/**
 * Return a non-NULL NUL-terminated view of the buffer's current contents.
 *
 * @param sb Source buffer (returns "" if NULL or unallocated).
 * @return Borrowed pointer valid until the next mutating call on sb.
 */
static inline const char*
corm_strbuf_cstr(const corm_strbuf_t* sb)
{
    if (!sb) {
        return "";
    }
    return sb->buf ? sb->buf : "";
}

#ifdef __cplusplus
}
#endif

#endif /* CORM_STRBUF_H */
