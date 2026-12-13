/**
 * @file corm_result_internal.h
 * @brief Internal definition of struct corm_result and preloaded relation slots.
 */
#ifndef CORM_RESULT_INTERNAL_H
#define CORM_RESULT_INTERNAL_H

#include "corm/result.h"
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

/** Internal layout of query result set (opaque to public API callers). */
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
    corm_value_t*          _data_block;          /**< Single block allocation for all row data */
    bool                   is_arena_backed; /**< Owned by corm_arena_result_t; skip heap frees */
    struct corm_dt_cache*  _dt_cache;       /**< Formatted CORM_DATETIME string cache */
};

#endif                                      /* CORM_RESULT_INTERNAL_H */
