/* test_pool_torture.c — connection pool concurrent stress test
 * Spawns N threads that repeatedly call corm_pool_acquire / corm_pool_release
 * on a shared pool, checking for errors and deadlocks.
 */

#include "corm/corm.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NUM_THREADS 32       /* number of concurrent workers */
#define OPS_PER_THREAD 10000 /* acquire/release ops per thread */
#define POOL_SIZE 5          /* max connections in pool */

typedef struct {
    int thread_id;
    int errors;
} thread_arg_t;

static corm_pool_t* shared_pool = NULL;

static void*
torturer(void* arg)
{
    thread_arg_t* t = (thread_arg_t*)arg;
    int           local_errors = 0;

    for (int i = 0; i < OPS_PER_THREAD; ++i) {
        if (shared_pool == NULL) {
            local_errors++;
            break;
        }
        corm_t*    db = NULL; /* acquired connection */
        corm_err_t err = corm_pool_acquire(shared_pool, &db);
        if (err != CORM_OK) {
            local_errors++;
            continue;
        }
        /* quickly release it back */
        corm_pool_release(shared_pool, db);
    }
    t->errors = local_errors;
    return NULL;
}

int
main(void)
{
    pthread_t     threads[NUM_THREADS];
    thread_arg_t  thread_args[NUM_THREADS];
    corm_config_t config = {
        .struct_size = sizeof(corm_config_t),
        .max_open_conns = POOL_SIZE,
        .max_idle_conns = POOL_SIZE,
        .conn_max_lifetime_ms = 0,
        .timeout_ms = 30000,
        .verbose_logging = false,
    };

    /* Create a single shared pool (using SQLite in-memory as backend) */
    corm_err_t err = corm_pool_create("sqlite3://:memory:", &config, &shared_pool);
    if (err != CORM_OK) {
        fprintf(stderr, "Failed to create pool: %s\n", corm_err_string(err));
        return 1;
    }
    printf("Created pool with max %d connections\n", POOL_SIZE);

    /* Spawn threads */
    for (int i = 0; i < NUM_THREADS; ++i) {
        thread_args[i].thread_id = i;
        thread_args[i].errors = 0;
        if (pthread_create(&threads[i], NULL, torturer, &thread_args[i]) != 0) {
            perror("pthread_create");
            corm_pool_destroy(shared_pool);
            return 1;
        }
    }

    /* Join all threads */
    for (int i = 0; i < NUM_THREADS; ++i) {
        pthread_join(threads[i], NULL);
    }

    /* Summarize */
    int total_errors = 0;
    for (int i = 0; i < NUM_THREADS; ++i) {
        total_errors += thread_args[i].errors;
        printf("Thread %d: %d errors\n", thread_args[i].thread_id, thread_args[i].errors);
    }

    corm_pool_destroy(shared_pool);

    if (total_errors == 0) {
        printf("PASS: All threads completed without errors (%d ops/thread x %d "
               "threads)\n",
               OPS_PER_THREAD,
               NUM_THREADS);
        return 0;
    } else {
        fprintf(stderr, "FAIL: Total errors=%d\n", total_errors);
        return 1;
    }
}
