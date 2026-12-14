/**
 * @file config.h
 * @brief Connection configuration, SQL logger callback signature, and pool tuning defaults.
 */
#ifndef CORM_CONFIG_H
#define CORM_CONFIG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "corm/types.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Log severity levels for corm_set_logger(). */
typedef enum {
    CORM_LOG_DEBUG, /**< Detailed debug information */
    CORM_LOG_INFO,  /**< General informational messages */
    CORM_LOG_WARN,  /**< Warning conditions */
    CORM_LOG_ERROR  /**< Error conditions */
} corm_log_level_t;

/** Callback for logging SQL queries.
 *
 * @param level     Severity of the log message
 * @param sql       The SQL query string being executed
 * @param elapsed_us  Execution time in microseconds
 * @param user_data  Opaque pointer passed via corm_set_logger()
 */
typedef void (*corm_logger_fn)(corm_log_level_t level,
                               const char*      sql,
                               uint64_t         elapsed_us,
                               void*            user_data);

/** Tri-state values for corm_config_t.sqlite_single_writer. */
#define CORM_SQLITE_SINGLE_WRITER_DEFAULT 0 /**< Default: ON for writable file-based SQLite pools */
#define CORM_SQLITE_SINGLE_WRITER_ON 1      /**< Enforce max_open=1 / max_idle=1 on file SQLite */
#define CORM_SQLITE_SINGLE_WRITER_OFF                                                              \
    (-1) /**< Opt out: honor caller max_open/max_idle on file SQLite */

/** Connection pool configuration for corm_open_with_config() / corm_pool_create(). */
typedef struct {
    size_t struct_size;          /**< sizeof(corm_config_t) for ABI compatibility */
    int    max_open_conns;       /**< Maximum simultaneous connections (0 = unlimited) */
    int    max_idle_conns;       /**< Maximum idle connections in pool (default: 2;
                                    0 = unlimited) */
    int    conn_max_lifetime_ms; /**< Max lifetime of a connection in ms (0 =
                                forever) */
    int    idle_timeout_ms;      /**< Max idle time before connection is reclaimed (0 =
                             forever) */
    int    timeout_ms;           /**< Pool acquire timeout in ms (default: 30000) */
    bool   verbose_logging;      /**< Log all SQL queries when true */
    int    stmt_cache_size;      /**< Prepared statement cache size (0 = default 64,
                                * > 0 = explicit capacity, < 0 = disable cache
                                * to use unnamed / uncached execution for
                                * stateless proxies like older PgBouncer) */
    bool   sanitize_errors;      /**< Redact string literals in error SQL messages
                                * when true (prevents leaking sensitive data via
                                * corm_get_error()) */
    int    max_query_complexity; /**< Max query complexity (0 = default 64).
                                * Limits WHERE expression depth, JOIN count,
                                * subquery nesting to prevent DoS. */
    bool   rewrite_placeholders; /**< Automatically rewrite '?' placeholders (outside
                                * quotes/comments) to dialect-native ($1.. / :1..)
                                * in corm_raw_params() / corm_exec_params() when true */
    int    sqlite_single_writer; /**< File-based SQLite single-writer pool mode:
                                * >= 0 (DEFAULT=0 / ON=1): clamp writable file-based
                                * SQLite pools to max_open_conns=1, max_idle_conns=1
                                * so concurrent writers serialize fairly on the pool
                                * FIFO instead of hitting SQLITE_BUSY starvation.
                                * Read-only SQLite URIs (mode=ro / immutable=1) and
                                * shared-cache in-memory URIs are NOT clamped.
                                * < 0 (CORM_SQLITE_SINGLE_WRITER_OFF): opt out on
                                * file-based SQLite (isolated :memory: is still clamped). */
    bool   raw_datetime_as_text; /**< Preserve SQLite DATETIME/TIMESTAMP TEXT cells as
                                * raw CORM_TEXT strings (without ISO-to-epoch coercion)
                                * and preserve per-cell SQLite dynamic runtime types
                                * across mixed-type rows. Default false. */
} corm_config_t;

/** Default config: max_open=100, max_idle=2, lifetime=0, idle_timeout=0,
 * timeout=30000ms, verbose=false, sanitize_errors=false,
 * max_query_complexity=64, rewrite_placeholders=false,
 * sqlite_single_writer=CORM_SQLITE_SINGLE_WRITER_ON,
 * raw_datetime_as_text=false */
#define CORM_DEFAULT_CONFIG                                                                        \
    {sizeof(corm_config_t),                                                                        \
     100,                                                                                          \
     2,                                                                                            \
     0,                                                                                            \
     0,                                                                                            \
     30000,                                                                                        \
     false,                                                                                        \
     0,                                                                                            \
     false,                                                                                        \
     64,                                                                                           \
     false,                                                                                        \
     CORM_SQLITE_SINGLE_WRITER_ON,                                                                 \
     false}

/** Initialize a corm_config_t to CORM_DEFAULT_CONFIG with struct_size populated. */
CORM_API void corm_config_init(corm_config_t* cfg);

#ifdef __cplusplus
}
#endif

#endif /* CORM_CONFIG_H */
