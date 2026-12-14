#ifndef CORM_TYPES_H
#define CORM_TYPES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @file types.h
 * Fundamental type definitions for the CORM library.
 * Defines error codes, backend identifiers, field types, and the
 * runtime value type used to pass data between the library and
 * user code.
 */

/** Version numbers following SemVer 2.0.0. */
#define CORM_VERSION_MAJOR 1
#define CORM_VERSION_MINOR 0
#define CORM_VERSION_PATCH 2
#define CORM_VERSION_STRING "1.0.2"

/** ABI version number. Increment when struct layouts or vtable signatures
 * change in a way that breaks binary compatibility. */
#define CORM_ABI_VERSION 4

/** Symbol export / visibility macro for shared-library builds. */
#ifndef CORM_API
#if defined(_WIN32) || defined(__CYGWIN__)
#ifdef CORM_BUILDING_LIB
#define CORM_API __declspec(dllexport)
#else
#define CORM_API __declspec(dllimport)
#endif
#elif defined(__GNUC__) || defined(__clang__)
#define CORM_API __attribute__((visibility("default")))
#else
#define CORM_API
#endif
#endif

/* ── Error codes ──
 *
 * Format: 0xXYZZ
 *   XY = category  ZZ = specific condition
 *   Zero value = success (CORM_OK)
 *   Positive = error; application should check err != CORM_OK
 *
 * Categories:
 *   0x00 = generic / success
 *   0x01 = memory
 *   0x02 = connection
 *   0x03 = query / execution
 *   0x04 = schema / model
 *   0x05 = type / value
 *   0x06 = transaction
 *   0x07 = pool / resource
 *   0x08 = backend driver
 */
typedef enum {
    /* Success */
    CORM_OK = 0x0000, /**< Success */

    /* Memory (0x01xx) */
    CORM_ERR_NOMEM = 0x0100, /**< Memory allocation failure */

    /* Connection (0x02xx) */
    CORM_ERR_CONN = 0x0200,   /**< Connection failed */
    CORM_ERR_AUTH = 0x0201,   /**< Authentication failed */
    CORM_ERR_RESET = 0x0202,  /**< Connection reset */
    CORM_ERR_CLOSED = 0x0203, /**< Connection already closed */
    CORM_ERR_DSN = 0x0204,    /**< Malformed DSN or unsupported scheme */

    /* Query / execution (0x03xx) */
    CORM_ERR_QUERY = 0x0300,      /**< Generic query execution error */
    CORM_ERR_DUP = 0x0301,        /**< Duplicate key / unique constraint */
    CORM_ERR_NOTNULL = 0x0302,    /**< NOT NULL constraint violation */
    CORM_ERR_CONSTRAINT = 0x0303, /**< Generic constraint violation */
    CORM_ERR_TIMEOUT = 0x0304,    /**< Query execution timeout */

    /* Schema / model (0x04xx) */
    CORM_ERR_NOTFOUND = 0x0400,    /**< Table / record not found */
    CORM_ERR_MISMATCH = 0x0401,    /**< Schema/model mismatch */
    CORM_ERR_BACKEND = 0x0402,     /**< Backend unavailable or unsupported */
    CORM_ERR_NOBACKEND = 0x0403,   /**< Backend driver not compiled in */
    CORM_ERR_UNSUPPORTED = 0x0404, /**< Operation unsupported by backend */

    /* Type / value (0x05xx) */
    CORM_ERR_TYPE = 0x0500,   /**< Type mismatch */
    CORM_ERR_NULL = 0x0501,   /**< NULL argument where prohibited */
    CORM_ERR_BOUNDS = 0x0502, /**< Index or array out of bounds */

    /* Transaction (0x06xx) */
    CORM_ERR_NESTED = 0x0600,  /**< Nested transaction not allowed */
    CORM_ERR_TX = 0x0601,      /**< Transaction error */
    CORM_ERR_ABORTED = 0x0602, /**< Operation aborted (e.g. async future cancelled) */

    /* Pool / resource (0x07xx) */
    CORM_ERR_POOL = 0x0700,     /**< Pool error */
    CORM_ERR_LOCK = 0x0701,     /**< Lock acquisition failed */
    CORM_ERR_BUSY = 0x0702,     /**< Resource busy: tx/async/close interleaving refused */
    CORM_ERR_CONFLICT = 0x0703, /**< Optimistic lock version conflict */

    /* Backend driver (0x08xx) */
    CORM_ERR_DRIVER = 0x0800, /**< Driver registration/initialization error */

    /* Generic fallback */
    CORM_ERR_GENERIC = 0xFF00, /**< Unspecified / catch-all error */
} corm_err_t;

/** Supported database backends. */
typedef enum {
    CORM_BACKEND_SQLITE,   /**< SQLite3 */
    CORM_BACKEND_MYSQL,    /**< MySQL / MariaDB */
    CORM_BACKEND_POSTGRES, /**< PostgreSQL */
    CORM_BACKEND_MONGODB,  /**< MongoDB (document store) */
    CORM_BACKEND_ORACLE    /**< Oracle Database (via ODPI-C) */
} corm_backend_type_t;

/** Field data types used in model definitions and result sets. */
typedef enum {
    CORM_INT,      /**< 32-bit integer (stored as int in struct) */
    CORM_INT64,    /**< 64-bit integer */
    CORM_FLOAT,    /**< 32-bit float */
    CORM_DOUBLE,   /**< 64-bit double */
    CORM_STRING,   /**< Fixed-size char array (embedded in struct) */
    CORM_TEXT,     /**< Variable-length char pointer (char * in struct) */
    CORM_BLOB,     /**< Binary large object (inline buffer in struct) */
    CORM_BOOL,     /**< Boolean (stored as bool) */
    CORM_DATETIME, /**< Datetime (stored as int64_t Unix epoch seconds) */
    CORM_JSON,     /**< JSON string (stored as char *, same as TEXT) */
    CORM_JSONB     /**< JSONB binary format (PostgreSQL/MySQL support) */
} corm_field_type_t;

/** Transaction isolation levels for corm_set_isolation(). */
typedef enum {
    CORM_ISOLATION_READ_UNCOMMITTED = 0, /**< Lowest isolation (dirty reads allowed) */
    CORM_ISOLATION_READ_COMMITTED,       /**< Default for PostgreSQL */
    CORM_ISOLATION_REPEATABLE_READ,      /**< Default for MySQL/SQLite */
    CORM_ISOLATION_SERIALIZABLE          /**< Highest isolation */
} corm_isolation_level_t;

/** Runtime value used to pass data between the library and user code.
 *  The active member is determined by `type`. For CORM_STRING, `v.s` points
 *  into the struct buffer (borrowed). For CORM_TEXT, `v.s` is a char pointer
 *  from the struct (ownership unspecified). For CORM_BLOB, `v.blob` contains
 *  a pointer and length. */
typedef struct {
    corm_field_type_t type;    /**< discriminator */
    bool              is_null; /**< true if the value is SQL NULL */
    union {
        int64_t i;             /**< used by CORM_INT, CORM_INT64 */
        double  f;             /**< used by CORM_FLOAT, CORM_DOUBLE */
        char*   s;             /**< used by CORM_STRING, CORM_TEXT */
        struct {
            void*  data;
            size_t len;
        } blob; /**< used by CORM_BLOB */
        bool b; /**< used by CORM_BOOL */
    } v;
} corm_value_t;

/** Custom memory allocator hooks. Set to NULL to restore system defaults. */
typedef void* (*corm_malloc_fn)(size_t size);
typedef void* (*corm_realloc_fn)(void* ptr, size_t size);
typedef void (*corm_free_fn)(void* ptr);
typedef char* (*corm_strdup_fn)(const char* s);

/** Internal allocator wrappers routing through custom hooks (see corm_set_allocator). */
CORM_API void* corm_malloc(size_t size);
CORM_API void* corm_realloc(void* ptr, size_t size);
CORM_API void  corm_free(void* ptr);
CORM_API char* corm_strdup(const char* s);
/** Zero-initialized array allocation wrapper (overflow-checked, routes through corm_malloc). */
CORM_API void* corm_calloc(size_t num, size_t size);

/** Convert ISO-8601 datetime string to Unix epoch seconds (int64_t).
 *  Accepts "YYYY-MM-DDTHH:MM:SSZ" or "YYYY-MM-DD HH:MM:SS".
 *  On parse failure, returns 0 and sets *err to CORM_ERR_TYPE (if err != NULL).
 */
CORM_API int64_t corm_datetime_from_iso(const char* s, corm_err_t* err);
/** Format Unix epoch seconds as ISO-8601 string "YYYY-MM-DDTHH:MM:SSZ".
 *  Returns buf on success, NULL if bufsz < 24. */
CORM_API char* corm_datetime_to_iso(int64_t ts, char* buf, size_t bufsz);

/* ── Error structure ── */

/**
 * Rich error information — mirrors PostgreSQL's PGresult-style error struct.
 * All pointer fields are owned by the library; do NOT free them.
 *
 *   code       — error code (CORM_ERR_*); zero means no error
 *   message    — human-readable description (may be NULL)
 *   sql        — the SQL statement that caused the error (may be NULL)
 *   backend    — backend name that reported the error (may be NULL)
 *   os_errno   — underlying OS errno (0 if not applicable)
 */
typedef struct corm_error {
    corm_err_t  code;
    const char* message;
    const char* sql;
    const char* backend;
    int         os_errno;
    uint64_t    _reserved[2];
} corm_error_t;

#ifdef __cplusplus
}
#endif

#endif /* CORM_TYPES_H */
