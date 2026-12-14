/**
 * @file result.h
 * @brief Reference-counted query result sets, row iteration, and typed column accessors.
 */
#ifndef CORM_RESULT_H
#define CORM_RESULT_H

#include "corm/types.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Opaque query result set. Use corm_result_release() when done. */
struct corm_result;
typedef struct corm_result corm_result_t;

/** Allocate a new result container (SPI for backends).
 *  The returned result has an initial reference count of 1. The caller owns
 *  this reference and MUST call corm_result_release() exactly once when done.
 *  If the result is shared across threads, call corm_result_retain() for each
 *  additional owner; each retain must be matched by a corresponding release. */
CORM_API corm_result_t* corm_result_new(int column_count, int row_count);
/** Set a column descriptor on a result allocated via corm_result_new() (SPI). */
CORM_API corm_err_t corm_result_set_column(corm_result_t*    r,
                                           int               col,
                                           const char*       name,
                                           corm_field_type_t type);
/** Populate a cell in a result allocated via corm_result_new() (SPI).
 *  Deep-copies string and blob payloads; NULL val marks cell as SQL NULL. */
CORM_API corm_err_t corm_result_set_cell(corm_result_t*      r,
                                         int                 row,
                                         int                 col,
                                         const corm_value_t* val);
/** Increment reference count. Returns a new shared ownership reference that
 *  MUST be matched by a corresponding corm_result_release() call. Safe to call
 *  from multiple threads concurrently. */
CORM_API void corm_result_retain(corm_result_t* r);
/** Decrement reference count and free when it reaches zero. Safe to call from
 *  multiple threads concurrently. When refcount drops to 0, all owned memory
 *  (row data, column names, datetime cache, preloaded results) is freed. */
CORM_API void corm_result_release(corm_result_t* r);
/** Return number of rows in the result set. */
CORM_API int corm_result_row_count(const corm_result_t* r);
/** Return number of columns in the result set. */
CORM_API int corm_result_col_count(const corm_result_t* r);
/** Return the name of column `col` (0-indexed), or NULL on invalid index. */
CORM_API const char* corm_result_col_name(const corm_result_t* r, int col);
/** Return the 0-based index of the first column matching @p name,
 *  or -1 if @p r is NULL, @p name is NULL, or no column matches. */
CORM_API int corm_result_col_index(const corm_result_t* r, const char* name);
/** Return the field type of column `col` (0-indexed). */
CORM_API corm_field_type_t corm_result_col_type(const corm_result_t* r, int col);
/** Return a pointer to the value at (row, col). */
CORM_API corm_value_t* corm_result_value(corm_result_t* r, int row, int col);
/** Advance to the next row. Returns true if a row is available, false at end.
 */
CORM_API bool corm_result_next(corm_result_t* r);
/** Reset iterator to before the first row. */
CORM_API void corm_result_reset(corm_result_t* r);
/** Convenience: return integer value at (row, col). */
CORM_API int64_t corm_result_int(corm_result_t* r, int row, int col);
/** Convenience: return double value at (row, col). */
CORM_API double corm_result_double(corm_result_t* r, int row, int col);
/** Convenience: return string value at (row, col), or NULL if NULL.
 *  CORM_DATETIME cells are formatted as UTC ISO-8601 ("YYYY-MM-DDTHH:MM:SSZ")
 *  and owned by the result set (freed by corm_result_release()). */
CORM_API const char* corm_result_string(corm_result_t* r, int row, int col);
/** Return a newly allocated copy of the string value at (row, col).
 *  The caller owns the returned buffer and MUST release it with corm_free().
 *  Returns NULL when the cell is out of range, NULL, or not a string type. */
CORM_API char* corm_result_string_dup(corm_result_t* r, int row, int col);
/** Format a CORM_DATETIME cell at (row, col) as UTC ISO-8601 ("YYYY-MM-DDTHH:MM:SSZ")
 *  into caller-supplied buf (bufsz >= 24). Returns buf on success, NULL if NULL,
 *  wrong type, out-of-range timestamp, or buffer too small. */
CORM_API char*
corm_result_datetime_iso(corm_result_t* r, int row, int col, char* buf, size_t bufsz);
/** Convenience: return boolean value at (row, col). */
CORM_API bool corm_result_bool(corm_result_t* r, int row, int col);
/** Return true if the value at (row, col) is SQL NULL. */
CORM_API bool corm_result_is_null(corm_result_t* r, int row, int col);

/** Get JSON/JSONB string value from result column. Returns NULL if not JSON
 * type. The caller must NOT free the returned pointer; it belongs to the result
 * row. */
CORM_API const char* corm_result_json(corm_result_t* r, int row, int col);

/** Return the preloaded relation result for a given row, or NULL if no
 *  preloaded data exists or the row index is out of range. */
CORM_API corm_result_t* corm_result_preloaded(corm_result_t* r, int row);

/** Return the named preloaded relation result for a given row (e.g. "orders"),
 *  or NULL if the relation was not preloaded or row is out of range. */
CORM_API corm_result_t*
corm_result_preloaded_by_name(corm_result_t* r, int row, const char* rel_name);

#if defined(__GNUC__) || defined(__clang__)
/** RAII scope guard cleanup function for corm_result_t pointers. */
static inline void
corm_auto_result_cleanup(corm_result_t** rp)
{
    if (rp && *rp) {
        corm_result_release(*rp);
        *rp = NULL;
    }
}
/** Automatic RAII cleanup macro for result set pointers. */
#define CORM_AUTO_RESULT corm_result_t* __attribute__((cleanup(corm_auto_result_cleanup)))
#endif

#ifdef __cplusplus
}
#endif

#endif /* CORM_RESULT_H */
