#include "pool.h"
#include "corm_internal.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Retry sleep with random jitter (50% of base_ns) to avoid thundering herd */
static void
corm_retry_sleep(long base_ns)
{
    long            jitter = (long)(((double)rand() / RAND_MAX) * (base_ns / 2));
    struct timespec ts = {.tv_sec = 0, .tv_nsec = base_ns + jitter};
    nanosleep(&ts, NULL);
}

corm_err_t
corm_pool_create(const char* dsn, corm_config_t config, corm_pool_t** out_pool)
{
    if (!dsn || !out_pool) {
        return CORM_ERR_NULL;
    }
    corm_pool_t* pool = calloc(1, sizeof(corm_pool_t));
    if (!pool) {
        return CORM_ERR_NOMEM;
    }

    snprintf(pool->dsn, sizeof(pool->dsn), "%s", dsn);
    pool->config = config;
    pthread_mutex_init(&pool->lock, NULL);
    pthread_cond_init(&pool->cond, NULL);

    *out_pool = pool;
    return CORM_OK;
}

corm_err_t
corm_pool_acquire(corm_pool_t* pool, corm_t** out_db)
{
    if (!pool || !out_db) {
        return CORM_ERR_NULL;
    }

retry_acquire:
    pthread_mutex_lock(&pool->lock);

    while (!pool->idle_head && pool->config.max_open_conns > 0 &&
           pool->current_open >= pool->config.max_open_conns) {
        if (pool->config.timeout_ms > 0) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_sec += pool->config.timeout_ms / 1000;
            ts.tv_nsec += (pool->config.timeout_ms % 1000) * 1000000;
            if (ts.tv_nsec >= 1000000000) {
                ts.tv_sec += 1;
                ts.tv_nsec -= 1000000000;
            }
            int rc = pthread_cond_timedwait(&pool->cond, &pool->lock, &ts);
            if (rc == ETIMEDOUT && !pool->idle_head) {
                pthread_mutex_unlock(&pool->lock);
                return CORM_ERR_TIMEOUT;
            }
            if (rc != 0 && rc != ETIMEDOUT && !pool->idle_head) {
                pthread_mutex_unlock(&pool->lock);
                return CORM_ERR_GENERIC;
            }
        } else {
            pthread_cond_wait(&pool->cond, &pool->lock);
        }
    }

    if (pool->idle_head) {
        corm_pool_node_t* node = pool->idle_head;
        pool->idle_head = node->next;
        pool->idle_count--;
        corm_t* db = node->db;
        int64_t last_used_at = node->last_used_at_ms;
        free(node);

        pthread_mutex_unlock(&pool->lock);

        /* Check conn_max_lifetime_ms and idle_timeout_ms before reusing */
        bool    stale = false;
        int64_t now_ms = 0;
        if (pool->config.conn_max_lifetime_ms > 0 || pool->config.idle_timeout_ms > 0) {
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            now_ms = (int64_t)ts.tv_sec * 1000 + (int64_t)ts.tv_nsec / 1000000;
        }
        if (pool->config.conn_max_lifetime_ms > 0 &&
            now_ms - db->created_at_ms >= pool->config.conn_max_lifetime_ms) {
            stale = true;
        }
        if (!stale && pool->config.idle_timeout_ms > 0 &&
            now_ms - last_used_at >= pool->config.idle_timeout_ms) {
            stale = true;
        }

        if (stale) {
            corm_close(db);
            pthread_mutex_lock(&pool->lock);
            pool->current_open--;
            pthread_cond_signal(&pool->cond);
            pthread_mutex_unlock(&pool->lock);
            goto retry_acquire;
        }

        if (corm_ping(db) == CORM_OK) {
            db->owning_pool = pool;
            *out_db = db;
            return CORM_OK;
        }

        /* Ping failed: close connection and reduce current_open */
        corm_close(db);
        pthread_mutex_lock(&pool->lock);
        pool->current_open--;
        pthread_cond_signal(&pool->cond);
        pthread_mutex_unlock(&pool->lock);
        goto retry_acquire;
    }

    /* No idle connection: reserve slot and unlock before opening */
    pool->current_open++;
    pthread_mutex_unlock(&pool->lock);

    corm_t*    db = NULL;
    corm_err_t err = CORM_ERR_GENERIC;
    int        retried = 0;
    do {
        err = corm_open_with_config(pool->dsn, pool->config, &db);
        if (err == CORM_OK) {
            break;
        }
        corm_retry_sleep(50000000);
    } while (++retried < 3);

    if (err == CORM_OK) {
        db->owning_pool = pool;
        *out_db = db;
        return CORM_OK;
    }

    /* Creation failed: rollback reserved slot */
    pthread_mutex_lock(&pool->lock);
    pool->current_open--;
    pthread_cond_signal(&pool->cond);
    pthread_mutex_unlock(&pool->lock);
    return err;
}

corm_err_t
corm_pool_release(corm_pool_t* pool, corm_t* db)
{
    if (!pool || !db) {
        return CORM_ERR_NULL;
    }

    /* Clear the owning_pool reference if this db belongs to this pool */
    if (db->owning_pool == pool) {
        db->owning_pool = NULL;
    }

    pthread_mutex_lock(&pool->lock);

    int64_t           now_ms = 0;
    corm_pool_node_t* stale_list = NULL;

    while (pool->idle_head) {
        if (now_ms == 0) {
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            now_ms = (int64_t)ts.tv_sec * 1000 + (int64_t)ts.tv_nsec / 1000000;
        }
        corm_pool_node_t* head = pool->idle_head;
        bool              stale = false;
        if (pool->config.conn_max_lifetime_ms > 0 &&
            now_ms - head->created_at_ms >= pool->config.conn_max_lifetime_ms) {
            stale = true;
        }
        if (!stale && pool->config.idle_timeout_ms > 0 &&
            now_ms - head->last_used_at_ms >= pool->config.idle_timeout_ms) {
            stale = true;
        }
        if (!stale) {
            break;
        }

        pool->idle_head = head->next;
        pool->idle_count--;
        pool->current_open--;
        head->next = stale_list;
        stale_list = head;
    }

    /* Enforce max_idle_conns: close excess connections instead of enqueueing */
    if (pool->config.max_idle_conns > 0 && pool->idle_count >= pool->config.max_idle_conns) {
        pool->current_open--;
        pthread_cond_signal(&pool->cond);
        pthread_mutex_unlock(&pool->lock);
        corm_close(db);
        corm_pool_node_t* s = stale_list;
        while (s) {
            corm_pool_node_t* nxt = s->next;
            corm_close(s->db);
            free(s);
            s = nxt;
        }
        return CORM_OK;
    }

    corm_pool_node_t* node = malloc(sizeof(corm_pool_node_t));
    if (!node) {
        pool->current_open--;
        pthread_cond_signal(&pool->cond);
        pthread_mutex_unlock(&pool->lock);
        corm_close(db);
        corm_pool_node_t* s = stale_list;
        while (s) {
            corm_pool_node_t* nxt = s->next;
            corm_close(s->db);
            free(s);
            s = nxt;
        }
        return CORM_ERR_NOMEM;
    }

    if (now_ms == 0) {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        now_ms = (int64_t)ts.tv_sec * 1000 + (int64_t)ts.tv_nsec / 1000000;
    }

    corm_pool_node_t* s = stale_list;
    while (s) {
        corm_pool_node_t* nxt = s->next;
        corm_close(s->db);
        free(s);
        s = nxt;
    }

    node->db = db;
    node->created_at_ms = db->created_at_ms;
    node->last_used_at_ms = now_ms;
    node->next = pool->idle_head;
    pool->idle_head = node;
    pool->idle_count++;

    pthread_cond_signal(&pool->cond);
    pthread_mutex_unlock(&pool->lock);
    return CORM_OK;
}

void
corm_pool_destroy(corm_pool_t* pool)
{
    if (!pool) {
        return;
    }
    pthread_mutex_lock(&pool->lock);
    corm_pool_node_t* curr = pool->idle_head;
    while (curr) {
        corm_pool_node_t* next = curr->next;
        corm_close(curr->db);
        free(curr);
        curr = next;
    }
    pthread_mutex_unlock(&pool->lock);
    pthread_mutex_destroy(&pool->lock);
    pthread_cond_destroy(&pool->cond);
    free(pool);
}
