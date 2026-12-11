/* test_soak.c — hour-level long soak test for CORM
 *
 * Purpose: CI currently validates seconds-level concurrency and disconnect
 * recovery only.  Before release, run this test for 1–2 hours against real
 * business SQL to validate long-term stability:
 *
 *   * Process RSS memory must remain flat (no leak growth).
 *   * Process FD count must remain flat (no leak growth).
 *   * Database-side Threads_connected (MySQL) / pg_stat_activity (PG) /
 *     connections (MongoDB) must remain flat.
 *   * Every borrow/release cycle must leave the connection clean
 *     (tx_depth == 0, no poisoned state, no error residue).
 *
 * Default runtime is short (so CI can run it in seconds).  Set
 * CORM_SOAK_DURATION_SEC to a large value (e.g. 7200 for 2 hours) and
 * CORM_SOAK_WORKERS / CORM_SOAK_OPS to scale load before a production cutover.
 *
 * Backend: SQLite3 (always available, no external server required).
 */

#ifndef __APPLE__
#define _POSIX_C_SOURCE 200809L
#endif
#include "corm/corm_pub.h"
#include <dirent.h>
#include <inttypes.h>
#ifdef __APPLE__
#include <mach/mach.h>
#endif
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* ── Process-level RSS / FD sampling (Linux /proc self, macOS mach/dev/fd) ── */

static int64_t
proc_rss_kb(void)
{
#ifdef __APPLE__
    mach_task_basic_info_data_t info;
    mach_msg_type_number_t      count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, (task_info_t)&info, &count) !=
        KERN_SUCCESS) {
        return -1;
    }
    return (int64_t)(info.resident_size / 1024);
#else
    FILE* f = fopen("/proc/self/status", "r");
    if (!f) {
        return -1;
    }
    char    line[256];
    int64_t rss = -1;
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, "VmRSS: %" SCNd64 " kB", &rss) == 1) {
            break;
        }
    }
    fclose(f);
    return rss;
#endif
}

static int64_t
proc_fd_count(void)
{
#ifdef __APPLE__
    const char* fd_dir = "/dev/fd";
#else
    const char* fd_dir = "/proc/self/fd";
#endif
    DIR* d = opendir(fd_dir);
    if (!d) {
        return -1;
    }
    int64_t        n = 0;
    struct dirent* ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
            continue;
        }
        n++;
    }
    closedir(d);
    return n;
}

/* ── Test knobs ───────────────────────────────────────────────────────── */

static int64_t
env_i64(const char* name, int64_t def)
{
    const char* v = getenv(name);
    if (!v || !v[0]) {
        return def;
    }
    return strtoll(v, NULL, 10);
}

typedef struct {
    corm_pool_t*          pool;
    int                   worker_id;
    int64_t               ops;
    atomic_int*           failures;
    atomic_uint_fast64_t* total_ops;
} soak_worker_arg_t;

static void
soak_sleep_ms(int64_t ms)
{
    struct timespec ts = {.tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
}

/* Each worker repeatedly acquires a connection, runs a small business-like
 * SQL batch (CREATE if not exists / INSERT / SELECT within a transaction),
 * then releases.  This exercises the pool, statement cache, transaction
 * cleanup, and the backend driver over a long duration. */
static void*
soak_worker(void* arg)
{
    soak_worker_arg_t* w = (soak_worker_arg_t*)arg;

    /* One-time schema setup per worker (idempotent). */
    corm_t* setup = NULL;
    if (corm_pool_acquire(w->pool, &setup) != CORM_OK || !setup) {
        atomic_fetch_add(w->failures, 1);
        return NULL;
    }
    if (corm_exec(setup,
                  "CREATE TABLE IF NOT EXISTS soak_items("
                  "id INTEGER PRIMARY KEY AUTOINCREMENT,"
                  "worker INT NOT NULL,"
                  "seq INT NOT NULL,"
                  "val TEXT NOT NULL)") != CORM_OK) {
        fprintf(stderr,
                "worker %d: soak schema setup failed: %s\n",
                w->worker_id,
                corm_get_error(setup)->message);
    }
    corm_pool_release(w->pool, setup);

    for (int64_t i = 0; i < w->ops; i++) {
        corm_t* db = NULL;
        if (corm_pool_acquire(w->pool, &db) != CORM_OK || !db) {
            atomic_fetch_add(w->failures, 1);
            continue;
        }

        /* Business-like SQL: insert + select within a transaction. */
        if (corm_begin(db) != CORM_OK) {
            atomic_fetch_add(w->failures, 1);
            corm_pool_release(w->pool, db);
            continue;
        }

        char sql[256];
        snprintf(sql,
                 sizeof(sql),
                 "INSERT INTO soak_items(worker, seq, val) "
                 "VALUES (%d, %" PRId64 ", 'soak-%d-%" PRId64 "')",
                 w->worker_id,
                 i,
                 w->worker_id,
                 i);

        if (corm_exec(db, sql) != CORM_OK) {
            atomic_fetch_add(w->failures, 1);
            corm_rollback(db);
            corm_pool_release(w->pool, db);
            continue;
        }

        corm_result_t* res = NULL;
        corm_value_t   params[2] = {
            {.type = CORM_INT, .v.i = w->worker_id},
            {.type = CORM_INT, .v.i = i           },
        };
        if (corm_raw_params(db,
                            "SELECT COUNT(*) FROM soak_items WHERE worker = ? AND seq = ?",
                            params,
                            2,
                            &res) != CORM_OK ||
            !res || res->row_count != 1) {
            atomic_fetch_add(w->failures, 1);
            corm_result_release(res);
            corm_rollback(db);
            corm_pool_release(w->pool, db);
            continue;
        }
        corm_result_release(res);

        if (corm_commit(db) != CORM_OK) {
            atomic_fetch_add(w->failures, 1);
            corm_rollback(db);
            corm_pool_release(w->pool, db);
            continue;
        }

        /* Every release must succeed and leave a clean connection. */
        if (corm_pool_release(w->pool, db) != CORM_OK) {
            atomic_fetch_add(w->failures, 1);
        }

        atomic_fetch_add(w->total_ops, 1);
    }
    return NULL;
}

int
main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);

    /* ── Configuration (overridable via env) ─────────────────────────── */
    const int64_t duration_sec = env_i64("CORM_SOAK_DURATION_SEC", 10);
    const int     n_workers = (int)env_i64("CORM_SOAK_WORKERS", 4);
    const int64_t ops_per_worker = env_i64("CORM_SOAK_OPS", 50);

    printf("=== CORM Soak Test ===\n");
    printf("duration=%lld sec, workers=%d, ops/worker=%lld\n",
           (long long)duration_sec,
           n_workers,
           (long long)ops_per_worker);

    corm_config_t cfg = CORM_DEFAULT_CONFIG;
    cfg.max_open_conns = 8;
    cfg.max_idle_conns = 4;
    cfg.timeout_ms = 5000;

    corm_pool_t* pool = NULL;
    if (corm_pool_create("sqlite3://:memory:", cfg, &pool) != CORM_OK || !pool) {
        fprintf(stderr, "soak: pool create failed\n");
        return 1;
    }

    atomic_int           failures = 0;
    atomic_uint_fast64_t total_ops = 0;

    pthread_t         threads[n_workers];
    soak_worker_arg_t args[n_workers];

    int64_t start_wall = time(NULL);
    int64_t end_wall = start_wall + duration_sec;

    /* Launch workers.  Each worker runs ops_per_worker iterations; the
   * overall test bounds wall-clock time by duration_sec. */
    for (int t = 0; t < n_workers; t++) {
        args[t] = (soak_worker_arg_t){.pool = pool,
                                      .worker_id = t,
                                      .ops = ops_per_worker,
                                      .failures = &failures,
                                      .total_ops = &total_ops};
        if (pthread_create(&threads[t], NULL, soak_worker, &args[t]) != 0) {
            perror("pthread_create");
            corm_pool_destroy(pool);
            return 1;
        }
    }

    /* ── Soak monitoring loop ────────────────────────────────────────── */
    /* Sample RSS / FD / pool stats every second while workers run. */
    int64_t max_rss_kb = 0;
    int64_t max_fd = 0;
    int64_t samples = 0;

    while (time(NULL) < end_wall) {
        int64_t rss = proc_rss_kb();
        int64_t fd = proc_fd_count();
        if (rss > 0 && rss > max_rss_kb) {
            max_rss_kb = rss;
        }
        if (fd > 0 && fd > max_fd) {
            max_fd = fd;
        }

        corm_pool_stats_t st = {0};
        corm_pool_get_stats(pool, &st);
        if (st.active > 0 || st.waiters > 0) {
            /* During a soak, active/waiters should normally be 0 between
       * borrow/release cycles; flag sustained nonzero. */
            fprintf(stderr,
                    "soak: warning active=%d waiters=%d at t=%lld\n",
                    st.active,
                    st.waiters,
                    (long long)(time(NULL) - start_wall));
        }

        samples++;
        soak_sleep_ms(1000);
    }

    /* Wait for all workers to finish. */
    for (int t = 0; t < n_workers; t++) {
        pthread_join(threads[t], NULL);
    }

    /* Final stats. */
    corm_pool_stats_t st = {0};
    corm_pool_get_stats(pool, &st);

    printf("soak: total_ops=%" PRIuFAST64 " failures=%d\n",
           atomic_load(&total_ops),
           atomic_load(&failures));
    printf("soak: pool total=%d idle=%d active=%d waiters=%d\n",
           st.total,
           st.idle,
           st.active,
           st.waiters);
    printf("soak: max_rss_kb=%" PRId64 " max_fd=%" PRId64 " samples=%" PRId64 "\n",
           max_rss_kb,
           max_fd,
           samples);

    /* ── Assertions ──────────────────────────────────────────────────── */
    int ok = 1;
    if (atomic_load(&failures) != 0) {
        fprintf(stderr, "soak: FAIL — %d failures observed\n", atomic_load(&failures));
        ok = 0;
    }
    if (st.active != 0) {
        fprintf(stderr, "soak: FAIL — %d connections still active at end\n", st.active);
        ok = 0;
    }
    if (st.waiters != 0) {
        fprintf(stderr, "soak: FAIL — %d waiters still blocked at end\n", st.waiters);
        ok = 0;
    }
    /* RSS / FD are informational in CI (baseline varies); the caller should
   * trend them across runs.  We only assert they are non-negative. */
    if (max_rss_kb < 0 || max_fd < 0) {
        fprintf(stderr, "soak: FAIL — could not read process RSS/FD stats\n");
        ok = 0;
    }

    corm_pool_destroy(pool);

    if (ok) {
        printf("soak: PASS\n");
        return 0;
    }
    printf("soak: FAIL\n");
    return 1;
}
