#include "../internal/corm_internal.h"
#include "corm/corm_pub.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

/* ── Backend registry (thread-safe) ── */

#define CORM_MAX_BACKENDS 8

static corm_backend_t* g_backends[CORM_MAX_BACKENDS];
static int             g_backend_count = 0;
static pthread_mutex_t g_backend_mutex = PTHREAD_MUTEX_INITIALIZER;

corm_err_t
corm_register_backend(corm_backend_type_t type, corm_backend_t* backend)
{
    if (!backend) {
        return CORM_ERR_NULL;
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

void
corm_index_info_free(corm_index_info_t* info, int count)
{
    if (!info) {
        return;
    }
    for (int i = 0; i < count; i++) {
        corm_free(info[i].name);
        corm_free(info[i].column);
    }
    corm_free(info);
}
