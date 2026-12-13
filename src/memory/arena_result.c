#include "memory/arena_result.h"
#include "internal/corm_internal.h"
#include <stdlib.h>
#include <string.h>

corm_arena_result_t*
corm_arena_result_new(int column_count, int row_count, size_t initial_arena_cap)
{
    if (column_count < 0 || row_count < 0) {
        return NULL;
    }
    if (column_count > 0 &&
        (size_t)row_count > SIZE_MAX / sizeof(corm_value_t) / (size_t)column_count) {
        return NULL;
    }
    corm_arena_result_t* ar = (corm_arena_result_t*)calloc(1, sizeof(corm_arena_result_t));
    if (!ar) {
        return NULL;
    }

    corm_arena_t* arena;
    if (corm_arena_create(initial_arena_cap, &arena) != 0) {
        free(ar);
        return NULL;
    }

    ar->arena = arena;
    corm_result_t* r = &ar->base;
    if (pthread_mutex_init(&r->refcount_lock, NULL) != 0) {
        corm_arena_destroy(arena);
        free(ar);
        return NULL;
    }
    r->column_count = column_count;
    r->row_count = row_count;
    r->current_row = -1;
    r->refcount = 1;
    r->is_arena_backed = true;
    r->preloaded = NULL;
    r->_data_block = NULL;

    /* column_names array */
    if (column_count > 0) {
        r->column_names = (char**)corm_arena_alloc(arena, (size_t)column_count * sizeof(char*));
        if (!r->column_names) {
            pthread_mutex_destroy(&r->refcount_lock);
            corm_arena_destroy(arena);
            free(ar);
            return NULL;
        }
        for (int i = 0; i < column_count; i++) {
            r->column_names[i] = NULL;
        }

        /* column_types array */
        r->column_types = (corm_field_type_t*)corm_arena_alloc(
            arena, (size_t)column_count * sizeof(corm_field_type_t));
        if (!r->column_types) {
            pthread_mutex_destroy(&r->refcount_lock);
            corm_arena_destroy(arena);
            free(ar);
            return NULL;
        }
    }

    if (row_count > 0 && column_count > 0) {
        /* rows pointer array */
        r->rows =
            (corm_value_t**)corm_arena_alloc(arena, (size_t)row_count * sizeof(corm_value_t*));
        if (!r->rows) {
            pthread_mutex_destroy(&r->refcount_lock);
            corm_arena_destroy(arena);
            free(ar);
            return NULL;
        }
        /* Single contiguous block for all row data */
        r->_data_block = (corm_value_t*)corm_arena_calloc(
            arena, (size_t)row_count * (size_t)column_count, sizeof(corm_value_t));
        if (!r->_data_block) {
            pthread_mutex_destroy(&r->refcount_lock);
            corm_arena_destroy(arena);
            free(ar);
            return NULL;
        }
        for (int i = 0; i < row_count; i++) {
            r->rows[i] = r->_data_block + (size_t)i * (size_t)column_count;
        }
    }

    return ar;
}

void
corm_arena_result_free(corm_arena_result_t* ar)
{
    if (!ar) {
        return;
    }
    corm_result_free_dt_cache(&ar->base);
    pthread_mutex_destroy(&ar->base.refcount_lock);
    corm_arena_destroy(ar->arena);
    free(ar);
}
