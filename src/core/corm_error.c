/**
 * @file corm_error.c
 * @brief Structured error capture/retrieval, SQL context tracking, and corm_sanitize_sql().
 */
#include "corm/corm_pub.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "internal/corm_internal.h"

/* Per-thread error-string copy storage, keyed by pthread so that memory is
 * freed automatically when a thread exits (prevents ASan/UBSan/TSan leak
 * reports on thread-local allocations that outlive the thread). */
typedef struct {
    char* msg;
    char* sql;
    char* open_msg; /* reason for the last failed corm_open* on this thread */
} corm_error_tls_t;

static pthread_key_t              corm_error_tls_key;
static pthread_once_t             corm_error_tls_key_once = PTHREAD_ONCE_INIT;
static bool                       corm_error_tls_key_ok = false;
static _Thread_local corm_error_t corm_error_storage;

/* ── Error Formatting & Sanitization Helpers ── */

static const char*
err_code_name(corm_err_t err)
{
    switch (err) {
    case CORM_OK:
        return "OK";
    case CORM_ERR_GENERIC:
        return "Generic error";
    case CORM_ERR_NOMEM:
        return "Out of memory";
    case CORM_ERR_CONN:
        return "Connection failed";
    case CORM_ERR_AUTH:
        return "Authentication failed";
    case CORM_ERR_RESET:
        return "Connection reset";
    case CORM_ERR_CLOSED:
        return "Connection already closed";
    case CORM_ERR_DSN:
        return "Invalid DSN";
    case CORM_ERR_QUERY:
        return "Query execution error";
    case CORM_ERR_DUP:
        return "Duplicate key";
    case CORM_ERR_NOTNULL:
        return "NOT NULL constraint";
    case CORM_ERR_CONSTRAINT:
        return "Constraint violation";
    case CORM_ERR_TIMEOUT:
        return "Timeout";
    case CORM_ERR_NOTFOUND:
        return "Not found";
    case CORM_ERR_MISMATCH:
        return "Schema mismatch";
    case CORM_ERR_BACKEND:
        return "Backend unavailable";
    case CORM_ERR_NOBACKEND:
        return "Backend not compiled in";
    case CORM_ERR_UNSUPPORTED:
        return "Operation unsupported by backend";
    case CORM_ERR_TYPE:
        return "Type mismatch";
    case CORM_ERR_NULL:
        return "Null argument";
    case CORM_ERR_BOUNDS:
        return "Out of bounds";
    case CORM_ERR_NESTED:
        return "Nested transaction";
    case CORM_ERR_TX:
        return "Transaction error";
    case CORM_ERR_POOL:
        return "Pool error";
    case CORM_ERR_LOCK:
        return "Lock failed";
    case CORM_ERR_BUSY:
        return "Resource busy";
    case CORM_ERR_CONFLICT:
        return "Optimistic lock conflict";
    case CORM_ERR_DRIVER:
        return "Driver error";
    case CORM_ERR_ABORTED:
        return "Operation aborted";
    default:
        return "Unknown error";
    }
}

/* Step helpers for corm_sanitize_sql. Each returns 0 = not handled by this
 * step, 1 = handled (loop continues from the advanced position), 2 = handled
 * and the loop must stop, or -1 = append failure (goto oom). A handled step
 * stores the next scan position in *pp. */

static int
corm_sql_step_line_comment(const char** pp, corm_strbuf_t* sb)
{
    const char* p = *pp;
    if (p[0] != '-' || p[1] != '-') {
        return 0;
    }
    /* Line comment: copy until newline */
    const char* start = p;
    while (*p && *p != '\n') {
        p++;
    }
    if (corm_strbuf_appendn(sb, start, (size_t)(p - start)) != CORM_OK) {
        return -1;
    }
    *pp = p;
    return 1;
}

static int
corm_sql_step_block_comment(const char** pp, corm_strbuf_t* sb)
{
    const char* p = *pp;
    if (p[0] != '/' || p[1] != '*') {
        return 0;
    }
    /* Block comment: copy until close */
    const char* start = p;
    p += 2;
    while (*p && !(p[0] == '*' && p[1] == '/')) {
        p++;
    }
    if (*p) {
        p += 2;
    }
    if (corm_strbuf_appendn(sb, start, (size_t)(p - start)) != CORM_OK) {
        return -1;
    }
    *pp = p;
    return 1;
}

static int
corm_sql_step_hash_comment(const char** pp, corm_strbuf_t* sb)
{
    const char* p = *pp;
    if (*p != '#') {
        return 0;
    }
    /* Hash comment (MySQL): copy until newline */
    const char* start = p;
    while (*p && *p != '\n') {
        p++;
    }
    if (corm_strbuf_appendn(sb, start, (size_t)(p - start)) != CORM_OK) {
        return -1;
    }
    *pp = p;
    return 1;
}

static int
corm_sql_step_string_literal(const char** pp, corm_strbuf_t* sb)
{
    const char* p = *pp;
    if (*p != '\'' && *p != '"' && *p != '`') {
        return 0;
    }
    /* String literal: replace with [REDACTED] */
    char quote = *p++;
    if (corm_strbuf_append(sb, "[REDACTED]") != CORM_OK) {
        return -1;
    }
    while (*p) {
        if (*p == quote) {
            if (p[1] == quote) {
                p += 2;
                continue;
            }
            p++;
            break;
        }
        if (*p == '\\' && p[1]) {
            p += 2;
        } else {
            p++;
        }
    }
    *pp = p;
    return 1;
}

static int
corm_sql_step_dollar_quote(const char** pp, corm_strbuf_t* sb)
{
    const char* p = *pp;
    if (*p != '$') {
        return 0;
    }
    /* Dollar-quoted string (PostgreSQL): $tag$ ... $tag$ */
    const char* tag_start = p;
    p++;
    while (*p && ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
                  (*p >= '0' && *p <= '9') || *p == '_')) {
        p++;
    }
    if (*p != '$') {
        /* Not a dollar quote (e.g. $1, $2 placeholder), copy scanned span */
        if (corm_strbuf_appendn(sb, tag_start, (size_t)(p - tag_start)) != CORM_OK) {
            return -1;
        }
        *pp = p;
        return 1;
    }
    /* Found opening tag, find closing tag */
    size_t      tag_len = (size_t)(p - tag_start);
    const char* close = p + 1;
    while (*close) {
        if (close[0] == '$' && strncmp(close, tag_start, tag_len) == 0 && close[tag_len] == '$') {
            /* Replace entire dollar-quoted block */
            if (corm_strbuf_append(sb, "[REDACTED]") != CORM_OK) {
                return -1;
            }
            p = close + tag_len + 1;
            break;
        }
        close++;
    }
    if (!*close) {
        /* Unterminated dollar-quote: redact rather than leaking trailing content */
        if (corm_strbuf_append(sb, "[REDACTED]") != CORM_OK) {
            return -1;
        }
        *pp = p;
        return 2;
    }
    *pp = p;
    return 1;
}

static int
corm_sql_step_plain_char(const char** pp, corm_strbuf_t* sb)
{
    const char* p = *pp;
    if (corm_strbuf_appendn(sb, p, 1) != CORM_OK) {
        return -1;
    }
    *pp = p + 1;
    return 0;
}

/* Redact string literals in SQL to prevent leaking sensitive data through
 * error messages. Replaces single-quoted, double-quoted, backtick-quoted,
 * and dollar-quoted (PostgreSQL) string contents with [REDACTED].
 * Returns a newly allocated buffer (caller must corm_free) or NULL on OOM. */
static char*
corm_sanitize_sql(const char* sql)
{
    if (!sql) {
        return NULL;
    }

    corm_strbuf_t sb;
    corm_strbuf_init(&sb);

    const char* p = sql;
    while (*p) {
        int rc = corm_sql_step_line_comment(&p, &sb);
        if (rc == 0) {
            rc = corm_sql_step_block_comment(&p, &sb);
        }
        if (rc == 0) {
            rc = corm_sql_step_hash_comment(&p, &sb);
        }
        if (rc == 0) {
            rc = corm_sql_step_string_literal(&p, &sb);
        }
        if (rc == 0) {
            rc = corm_sql_step_dollar_quote(&p, &sb);
        }
        if (rc == -1) {
            goto oom;
        }
        if (rc == 2) {
            break;
        }
        if (rc == 1) {
            continue;
        }
        if (corm_sql_step_plain_char(&p, &sb) != 0) {
            goto oom;
        }
    }

    char* out = corm_strdup(corm_strbuf_cstr(&sb));
    corm_strbuf_free(&sb);
    return out;

oom:
    corm_strbuf_free(&sb);
    return NULL;
}

static void
corm_error_tls_destroy(void* ptr)
{
    if (!ptr) {
        return;
    }
    corm_error_tls_t* tls = (corm_error_tls_t*)ptr;
    corm_free(tls->msg);
    corm_free(tls->sql);
    corm_free(tls->open_msg);
    corm_free(tls);
}

/* Referenced only by address via pthread_once — keep. */
static void
corm_error_tls_key_init(void)
{
    corm_error_tls_key_ok = (pthread_key_create(&corm_error_tls_key, corm_error_tls_destroy) == 0);
}

/* Return this thread's error scratch block, allocating it on first use. */
static corm_error_tls_t*
corm_error_tls_get(void)
{
    pthread_once(&corm_error_tls_key_once, corm_error_tls_key_init);
    if (!corm_error_tls_key_ok) {
        return NULL;
    }
    corm_error_tls_t* tls = (corm_error_tls_t*)pthread_getspecific(corm_error_tls_key);
    if (!tls) {
        tls = (corm_error_tls_t*)corm_calloc(1, sizeof(corm_error_tls_t));
        if (!tls) {
            return NULL;
        }
        if (pthread_setspecific(corm_error_tls_key, tls) != 0) {
            corm_free(tls);
            return NULL;
        }
    }
    return tls;
}

/* ── Public Error API ── */

void
corm_error_set_open_msg(const char* msg)
{
    corm_error_tls_t* tls = corm_error_tls_get();
    if (!tls) {
        return;
    }
    corm_free(tls->open_msg);
    tls->open_msg = msg ? corm_strdup(msg) : NULL;
}

const char*
corm_open_error(void)
{
    corm_error_tls_t* tls = corm_error_tls_get();
    return tls ? tls->open_msg : NULL;
}

const corm_error_t*
corm_get_error(const corm_t* db)
{
    if (!db) {
        return NULL;
    }

    corm_error_tls_t* tls = corm_error_tls_get();
    if (!tls) {
        return NULL;
    }

    /* Free previous TLS copies to avoid leaking across calls */
    corm_free(tls->msg);
    corm_free(tls->sql);
    tls->msg = NULL;
    tls->sql = NULL;

    corm_error_t* e = &corm_error_storage;
    pthread_mutex_lock((pthread_mutex_t*)&db->backend_lock);
    e->code = db->last_err;
    e->message = NULL;
    e->sql = NULL;
    if (db->err_msg) {
        size_t len = strlen(db->err_msg) + 1;
        tls->msg = (char*)corm_malloc(len);
        if (tls->msg) {
            memcpy(tls->msg, db->err_msg, len);
            e->message = tls->msg;
        }
    }
    if (db->last_error_sql) {
        if (db->config.sanitize_errors) {
            char* redacted = corm_sanitize_sql(db->last_error_sql);
            if (redacted) {
                size_t len = strlen(redacted) + 1;
                tls->sql = (char*)corm_malloc(len);
                if (tls->sql) {
                    memcpy(tls->sql, redacted, len);
                    e->sql = tls->sql;
                }
                corm_free(redacted);
            }
        } else {
            size_t len = strlen(db->last_error_sql) + 1;
            tls->sql = (char*)corm_malloc(len);
            if (tls->sql) {
                memcpy(tls->sql, db->last_error_sql, len);
                e->sql = tls->sql;
            }
        }
    }
    e->backend = db->backend ? db->backend->name : NULL;
    e->os_errno = db->os_errno;
    pthread_mutex_unlock((pthread_mutex_t*)&db->backend_lock);
    return e;
}

corm_err_t
corm_last_error(corm_t* db, char* buf, size_t bufsz)
{
    if (!db || !buf) {
        return CORM_ERR_NULL;
    }
    if (bufsz == 0) {
        return CORM_ERR_BOUNDS;
    }
    const corm_error_t* e = corm_get_error(db);
    if (!e) {
        snprintf(buf, bufsz, "NULL database handle");
        return CORM_ERR_NULL;
    }
    const char* sql_str = e->sql ? e->sql : "none";
    const char* msg = e->message ? e->message : "no details";
    if (e->os_errno) {
        snprintf(buf,
                 bufsz,
                 "%s: %s (errno: %d, SQL: %s)",
                 err_code_name(e->code),
                 msg,
                 e->os_errno,
                 sql_str);
    } else {
        snprintf(buf, bufsz, "%s: %s (SQL: %s)", err_code_name(e->code), msg, sql_str);
    }
    return e->code;
}

const char*
corm_err_string(corm_err_t err)
{
    return err_code_name(err);
}
