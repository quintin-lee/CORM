/**
 * @file corm_error_internal.h
 * @brief Internal error recording, credential scrubbing (corm_secure_zero), and SQL sanitizer.
 */
#ifndef CORM_ERROR_INTERNAL_H
#define CORM_ERROR_INTERNAL_H

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

/** Set db->last_err with a formatted message and optional SQL.
 *  Stores the SQL pointer directly (caller must keep it valid).
 *  Also sets os_errno if err_code > 0. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 3, 4)))
#endif
static inline void
corm_set_error(corm_t* db, corm_err_t err_code, const char* fmt, ...)
{
    if (!db) {
        return;
    }
    db->last_err = err_code;
    db->os_errno = 0;
    db->last_error_sql = NULL;
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(NULL, 0, fmt, args);
    va_end(args);
    if (n < 0) {
        return;
    }
    size_t needed = (size_t)n + 1;
    char*  nb = (char*)corm_ctx_realloc(db, db->err_msg, needed);
    if (!nb) {
        corm_ctx_free(db, db->err_msg);
        db->err_msg = NULL;
        return;
    }
    db->err_msg = nb;
    va_start(args, fmt);
    vsnprintf(db->err_msg, needed, fmt, args);
    va_end(args);
}

/** Same as corm_set_error but stores a SQL string pointer. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 4, 5)))
#endif
static inline void
corm_set_error_sql(corm_t* db, corm_err_t err_code, const char* sql, const char* fmt, ...)
{
    if (!db) {
        return;
    }
    db->last_err = err_code;
    db->os_errno = 0;
    if (sql) {
        size_t len = strlen(sql) + 1;
        char*  ns = (char*)corm_ctx_realloc(db, db->err_sql, len);
        if (ns) {
            db->err_sql = ns;
            memcpy(db->err_sql, sql, len);
            db->last_error_sql = db->err_sql;
        } else {
            db->last_error_sql = NULL;
        }
    } else {
        db->last_error_sql = NULL;
    }
    va_list args;
    va_start(args, fmt);
    int m = vsnprintf(NULL, 0, fmt, args);
    va_end(args);
    if (m < 0) {
        return;
    }
    size_t needed = (size_t)m + 1;
    char*  nm = (char*)corm_ctx_realloc(db, db->err_msg, needed);
    if (!nm) {
        corm_ctx_free(db, db->err_msg);
        db->err_msg = NULL;
        return;
    }
    db->err_msg = nm;
    va_start(args, fmt);
    vsnprintf(db->err_msg, needed, fmt, args);
    va_end(args);
}

/** Set the OS errno on the last error. Call after corm_set_error_sql(). */
static inline void
corm_set_errno(corm_t* db, int err)
{
    if (!db) {
        return;
    }
    db->os_errno = err;
}

/** Set db->err_msg with truncation marker ("...") if the formatted message
 * overflows the buffer. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 2, 3)))
#endif
static inline void
corm_set_err_msg(corm_t* db, const char* fmt, ...)
{
    if (!db) {
        return;
    }
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(NULL, 0, fmt, args);
    va_end(args);
    if (n < 0) {
        return;
    }
    size_t needed = (size_t)n + 1;
    char*  nb = (char*)corm_ctx_realloc(db, db->err_msg, needed);
    if (!nb) {
        corm_ctx_free(db, db->err_msg);
        db->err_msg = NULL;
        return;
    }
    db->err_msg = nb;
    va_start(args, fmt);
    vsnprintf(db->err_msg, needed, fmt, args);
    va_end(args);
}

/** Copy a SQL string into db->err_sql with truncation marker if it overflows.
 */
static inline void
corm_set_err_sql(corm_t* db, const char* sql)
{
    if (!db || !sql) {
        return;
    }
    size_t len = strlen(sql) + 1;
    char*  ns = (char*)corm_ctx_realloc(db, db->err_sql, len);
    if (!ns) {
        return;
    }
    db->err_sql = ns;
    memcpy(db->err_sql, sql, len);
    db->last_error_sql = db->err_sql;
}

corm_err_t corm_map_sqlite_err(int extended_rc);
corm_err_t corm_map_mysql_err(unsigned int myerr);
corm_err_t corm_map_pg_sqlstate(const char* sqlstate);

#endif
