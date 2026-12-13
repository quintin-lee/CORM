/**
 * @file result.h
 * @brief Reference-counted query result sets, row iteration, and typed column accessors.
 */
#ifndef CORM_RESULT_H
#define CORM_RESULT_H

#ifdef __cplusplus
extern "C" {
#endif

#include "types.h"
#include <pthread.h>

struct corm;
struct corm_dt_str_node;
struct corm_dt_cache;

/** Number of hash buckets for the datetime string cache. */
#define CORM_DT_CACHE_BUCKETS 32

/** Named per-row preloaded relation slot (used for multi-relation & nested preload). */
typedef struct corm_preloaded_slot {
    char*                name; /**< Relation name (owned) */
    struct corm_result** rows; /**< Array of length parent->row_count (owned) */
} corm_preloaded_slot_t;

/** Query result set. Use corm_result_release() when done. */
struct corm_result {
    int                    column_count;    /**< Number of columns */
    char**                 column_names;    /**< Array of column name strings (owned) */
    corm_field_type_t*     column_types;    /**< Array of column type enums */
    corm_value_t**         rows;            /**< 2D array: rows[row][col] */
    int                    row_count;       /**< Number of rows in the result set */
    int                    current_row;     /**< Iterator position for corm_result_next() */
    int                    refcount;        /**< Shared-ownership reference count */
    pthread_mutex_t        refcount_lock;   /**< Protects refcount for async/thread-safe usage */
    struct corm_result**   preloaded;       /**< Alias to slot 0 rows (NULL if unused) */
    corm_preloaded_slot_t* preloaded_slots; /**< Named preloaded relation slots */
    int                    preloaded_slot_count; /**< Number of named preloaded slots */
    corm_value_t*          _data_block; /**< Single block allocation for all row data (internal) */
    bool                   is_arena_backed; /**< Owned by corm_arena_result_t; skip heap frees */
    struct corm_dt_cache*
                 _dt_cache;  /**< Internal formatted CORM_DATETIME string cache (hash buckets) */
    struct corm* _alloc_ctx; /**< Allocator context (NULL = global allocator; internal) */
};
typedef struct corm_result corm_result_t;

/** Allocate a new result container (internal). Use backends to populate.
 *  The returned result has an initial reference count of 1. The caller owns
 *  this reference and MUST call corm_result_release() exactly once when done.
 *  If the result is shared across threads, call corm_result_retain() for each
 *  additional owner; each retain must be matched by a corresponding release. */
extern corm_result_t* corm_result_new(int column_count, int row_count);
/** Increment reference count. Returns a new shared ownership reference that
 *  MUST be matched by a corresponding corm_result_release() call. Safe to call
 *  from multiple threads concurrently. */
extern void corm_result_retain(corm_result_t* r);
/** Decrement reference count and free when it reaches zero. Safe to call from
 *  multiple threads concurrently. When refcount drops to 0, all owned memory
 *  (row data, column names, datetime cache, preloaded results) is freed. */
extern void corm_result_release(corm_result_t* r);
/** Return number of rows in the result set. */
extern int corm_result_row_count(corm_result_t* r);
/** Return number of columns in the result set. */
extern int corm_result_col_count(corm_result_t* r);
/** Return the name of column `col` (0-indexed), or NULL on invalid index. */
extern const char* corm_result_col_name(corm_result_t* r, int col);
/** Return the field type of column `col` (0-indexed). */
extern corm_field_type_t corm_result_col_type(corm_result_t* r, int col);
/** Return a pointer to the value at (row, col). */
extern corm_value_t* corm_result_value(corm_result_t* r, int row, int col);
/** Advance to the next row. Returns true if a row is available, false at end.
 */
extern bool corm_result_next(corm_result_t* r);
/** Reset iterator to before the first row. */
extern void corm_result_reset(corm_result_t* r);
/** Convenience: return integer value at (row, col). */
extern int64_t corm_result_int(corm_result_t* r, int row, int col);
/** Convenience: return double value at (row, col). */
extern double corm_result_double(corm_result_t* r, int row, int col);
/** Convenience: return string value at (row, col), or NULL if NULL.
 *  CORM_DATETIME cells are formatted as UTC ISO-8601 ("YYYY-MM-DDTHH:MM:SSZ")
 *  and owned by the result set (freed by corm_result_release()). */
extern const char* corm_result_string(corm_result_t* r, int row, int col);
/** Return a newly allocated copy of the string value at (row, col).
 *  The caller owns the returned buffer and MUST release it with corm_free().
 *  Returns NULL when the cell is out of range, NULL, or not a string type. */
extern char* corm_result_string_dup(corm_result_t* r, int row, int col);
/** Format a CORM_DATETIME cell at (row, col) as UTC ISO-8601 ("YYYY-MM-DDTHH:MM:SSZ")
 *  into caller-supplied buf (bufsz >= 24). Returns buf on success, NULL if NULL,
 *  wrong type, out-of-range timestamp, or buffer too small. */
extern char* corm_result_datetime_iso(corm_result_t* r, int row, int col, char* buf, size_t bufsz);
/** Convenience: return boolean value at (row, col). */
extern bool corm_result_bool(corm_result_t* r, int row, int col);
/** Return true if the value at (row, col) is SQL NULL. */
extern bool corm_result_is_null(corm_result_t* r, int row, int col);

/** Get JSON/JSONB string value from result column. Returns NULL if not JSON
 * type. The caller must NOT free the returned pointer; it belongs to the result
 * row. */
extern const char* corm_result_json(corm_result_t* r, int row, int col);

/** Return the preloaded relation result for a given row, or NULL if no
 *  preloaded data exists or the row index is out of range. */
extern corm_result_t* corm_result_preloaded(corm_result_t* r, int row);

/** Return the named preloaded relation result for a given row (e.g. "orders"),
 *  or NULL if the relation was not preloaded or row is out of range. */
extern corm_result_t*
corm_result_preloaded_by_name(corm_result_t* r, int row, const char* rel_name);

/** RAII scope guard cleanup function for corm_result_t pointers. */
static inline void
corm_auto_result_cleanup(corm_result_t** rp)
{
    if (rp && *rp) {
        corm_result_release(*rp);
        *rp = NULL;
    }
}

#if defined(__GNUC__) || defined(__clang__)
/** Automatic RAII cleanup macro for result set pointers. */
#define CORM_AUTO_RESULT corm_result_t* __attribute__((cleanup(corm_auto_result_cleanup)))
#endif

#ifdef __cplusplus
}
#endif

#endif /* CORM_RESULT_H */
