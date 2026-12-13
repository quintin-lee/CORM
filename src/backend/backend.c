/**
 * @file backend.c
 * @brief Thread-safe backend registry and lookup dispatch table.
 */
#include "internal/corm_internal.h"
#include "corm/corm.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

/* ── Backend registry (thread-safe) ── */

#define CORM_MAX_BACKENDS 8

static corm_backend_t* g_backends[CORM_MAX_BACKENDS];
static int             g_backend_count = 0;
static pthread_mutex_t g_backend_mutex = PTHREAD_MUTEX_INITIALIZER;

/* Register or replace a backend vtable under `g_backend_mutex` (max CORM_MAX_BACKENDS). */
corm_err_t
corm_register_backend(corm_backend_type_t type, corm_backend_t* backend)
{
    if (!backend) {
        return CORM_ERR_NULL;
    }
    if (backend->struct_size < offsetof(corm_backend_t, open)) {
        return CORM_ERR_MISMATCH;
    }
    if (backend->abi_version != 0 && backend->abi_version != CORM_ABI_VERSION) {
        return CORM_ERR_MISMATCH;
    }
    if (backend->type != type) {
        return CORM_ERR_TYPE;
    }
    pthread_mutex_lock(&g_backend_mutex);
    /* Check for duplicate first so replacement works even at capacity */
    for (int i = 0; i < g_backend_count; i++) {
        if (g_backends[i] && g_backends[i]->type == type) {
            g_backends[i] = backend; /* replace */
            pthread_mutex_unlock(&g_backend_mutex);
            return CORM_OK;
        }
    }
    if (g_backend_count >= CORM_MAX_BACKENDS) {
        pthread_mutex_unlock(&g_backend_mutex);
        return CORM_ERR_GENERIC;
    }
    g_backends[g_backend_count++] = backend;
    pthread_mutex_unlock(&g_backend_mutex);
    return CORM_OK;
}

/* Look up a registered backend vtable by type under `g_backend_mutex` (NULL if missing). */
corm_backend_t*
corm_get_backend(corm_backend_type_t type)
{
    pthread_mutex_lock(&g_backend_mutex);
    for (int i = 0; i < g_backend_count; i++) {
        if (g_backends[i] && g_backends[i]->type == type) {
            corm_backend_t* result = g_backends[i];
            pthread_mutex_unlock(&g_backend_mutex);
            return result;
        }
    }
    pthread_mutex_unlock(&g_backend_mutex);
    return NULL;
}

/* Free an array of `corm_column_info_t` descriptors returned by describe_table. */
void
corm_column_info_free(corm_column_info_t* cols, int count)
{
    if (!cols) {
        return;
    }
    for (int i = 0; i < count; i++) {
        corm_free(cols[i].name);
        corm_free(cols[i].type_name);
        corm_free(cols[i].default_value);
    }
    corm_free(cols);
}

/* Free an array of `corm_index_info_t` descriptors (including multi-column names). */
void
corm_index_info_free(corm_index_info_t* info, int count)
{
    if (!info) {
        return;
    }
    for (int i = 0; i < count; i++) {
        corm_free(info[i].name);
        corm_free(info[i].column);
        if (info[i].columns) {
            for (int j = 0; j < info[i].column_count; j++) {
                corm_free(info[i].columns[j]);
            }
            corm_free(info[i].columns);
        }
    }
    corm_free(info);
}

/* Append `col` to an index descriptor's ordered `columns` list (preserving `column` alias). */
corm_err_t
corm_index_info_add_column(corm_index_info_t* info, const char* col)
{
    if (!info) {
        return CORM_ERR_NULL;
    }
    if (!col || !col[0]) {
        return CORM_OK;
    }
    if (info->column_count < 0 || info->column_count >= INT_MAX) {
        return CORM_ERR_BOUNDS;
    }
    size_t next_cnt = (size_t)info->column_count + 1;
    if (next_cnt > SIZE_MAX / sizeof(char*)) {
        return CORM_ERR_BOUNDS;
    }
    char** cols = (char**)corm_realloc(info->columns, next_cnt * sizeof(char*));
    if (!cols) {
        return CORM_ERR_NOMEM;
    }
    info->columns = cols;

    char* dup = corm_strdup(col);
    if (!dup) {
        return CORM_ERR_NOMEM;
    }
    info->columns[info->column_count++] = dup;

    if (!info->column) {
        info->column = corm_strdup(col);
        if (!info->column) {
            return CORM_ERR_NOMEM;
        }
    }
    return CORM_OK;
}
