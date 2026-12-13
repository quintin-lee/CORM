/* test_soak.c — multi-backend continuous soak test for CORM
 *
 * Purpose: Validates long-term stability (RSS, FD count, DB connection count,
 * and clean connection release) across SQLite3, MySQL, PostgreSQL, MongoDB,
 * and Oracle.
 *
 * Environment knobs:
 *   CORM_SOAK_DSN            — Target DSN (default: temp WAL SQLite DB)
 *   CORM_SOAK_DURATION_SEC   — Wall-clock duration in seconds (default: 3)
 *   CORM_SOAK_WORKERS        — Concurrent worker threads (default: 4)
 *   CORM_SOAK_OPS            — Max ops/worker; 0 = run continuously until
 *                              duration elapses (default: 50 when DSN unset,
 *                              0 when CORM_SOAK_DSN is set)
 *   CORM_SOAK_MAX_FD_GROWTH       — Max allowed FD delta from warmup (default: 16)
 *   CORM_SOAK_MAX_DB_CONN_GROWTH  — Max allowed DB connection delta while pool is live
 *                                   (default: max_open_conns + 2)
 *   CORM_SOAK_MAX_RSS_DELTA_KB    — Max allowed RSS growth (KB) vs. the 2-second
 *                                   warmup baseline; 0 disables the check
 *                                   (default: 0)
 */

#ifndef __APPLE__
#define _POSIX_C_SOURCE 200809L
#endif
#include "corm/corm.h"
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

typedef struct {
    int64_t id;
    char    code[48];
    int     worker;
    int64_t seq;
    char    val[64];
} soak_item_t;

static corm_field_t soak_item_fields[] = {
    CORM_FIELD(soak_item_t, id, CORM_INT64, CORM_FLAG_PRIMARY | CORM_FLAG_AUTOINC, NULL),
    CORM_FIELD(soak_item_t, code, CORM_STRING, CORM_FLAG_NOT_NULL | CORM_FLAG_UNIQUE, NULL),
    CORM_FIELD(soak_item_t, worker, CORM_INT, CORM_FLAG_INDEX, NULL),
    CORM_FIELD(soak_item_t, seq, CORM_INT64, CORM_FLAG_INDEX, NULL),
    CORM_FIELD(soak_item_t, val, CORM_STRING, CORM_FLAG_NOT_NULL, NULL),
};

static corm_model_t soak_item_model = {
    .table_name = "corm_soak_items",
    .struct_size = sizeof(soak_item_t),
    .fields = soak_item_fields,
    .field_count = 5,
    .primary_key = &soak_item_fields[0],
};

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

/* ── Backend helpers ──────────────────────────────────────────────────── */

typedef enum {
    SOAK_SQLITE = 0,
    SOAK_MYSQL,
    SOAK_POSTGRES,
    SOAK_MONGODB,
    SOAK_ORACLE,
} soak_backend_kind_t;

static soak_backend_kind_t
detect_backend(const char* dsn)
{
    if (strncmp(dsn, "mysql://", 8) == 0) {
        return SOAK_MYSQL;
    }
    if (strncmp(dsn, "postgres://", 11) == 0 || strncmp(dsn, "postgresql://", 13) == 0) {
        return SOAK_POSTGRES;
    }
    if (strncmp(dsn, "mongodb://", 10) == 0 || strncmp(dsn, "mongodb+srv://", 14) == 0) {
        return SOAK_MONGODB;
    }
    if (strncmp(dsn, "oracle://", 9) == 0 || strncmp(dsn, "oci://", 6) == 0) {
        return SOAK_ORACLE;
    }
    return SOAK_SQLITE;
}

static int64_t
env_i64(const char* name, int64_t def)
{
    const char* v = getenv(name);
    if (!v || !v[0]) {
        return def;
    }
    return strtoll(v, NULL, 10);
}

static void
soak_sleep_ms(int64_t ms)
{
    struct timespec ts = {.tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
}

static int
supports_db_conn_query(soak_backend_kind_t kind)
{
    return kind == SOAK_MYSQL || kind == SOAK_POSTGRES || kind == SOAK_ORACLE;
}

static int64_t
query_db_connections_on_conn(corm_t* db, soak_backend_kind_t kind)
{
    if (!db || !supports_db_conn_query(kind)) {
        return -1;
    }
    corm_result_t* res = NULL;
    const char*    sql = NULL;
    if (kind == SOAK_MYSQL) {
        sql = "SHOW STATUS LIKE 'Threads_connected'";
    } else if (kind == SOAK_POSTGRES) {
        sql = "SELECT count(*) FROM pg_stat_activity "
              "WHERE datname = current_database() AND backend_type = 'client backend'";
    } else {
        sql = "SELECT COUNT(*) FROM v$session "
              "WHERE username = USER AND status <> 'KILLED'";
    }
    int64_t conns = -1;
    if (corm_raw(db, sql, &res) == CORM_OK && res && corm_result_row_count(res) > 0) {
        if (kind == SOAK_MYSQL && corm_result_col_count(res) >= 2) {
            const char* val = corm_result_string(res, 0, 1);
            if (val) {
                conns = strtoll(val, NULL, 10);
            }
        } else {
            conns = corm_result_int(res, 0, 0);
        }
    }
    corm_result_release(res);
    return conns;
}

static int64_t
query_db_connections(corm_pool_t* pool, soak_backend_kind_t kind)
{
    if (!supports_db_conn_query(kind)) {
        return -1;
    }
    corm_t* db = NULL;
    if (corm_pool_acquire(pool, &db) != CORM_OK || !db) {
        return -1;
    }
    int64_t conns = query_db_connections_on_conn(db, kind);
    corm_pool_release(pool, db);
    return conns;
}

static int64_t
query_db_connections_direct(const char* dsn, soak_backend_kind_t kind)
{
    if (!dsn || !supports_db_conn_query(kind)) {
        return -1;
    }
    corm_t* db = NULL;
    if (corm_open(dsn, &db) != CORM_OK || !db) {
        return -1;
    }
    int64_t conns = query_db_connections_on_conn(db, kind);
    corm_close(db);
    return conns;
}

typedef struct {
    corm_pool_t*          pool;
    soak_backend_kind_t   kind;
    bool                  use_txn;
    int                   worker_id;
    int64_t               max_ops; /* 0 = run until *stop_flag */
    atomic_int*           stop_flag;
    atomic_int*           failures;
    atomic_uint_fast64_t* total_ops;
} soak_worker_arg_t;

static bool
soak_run_one_op(soak_worker_arg_t* w, corm_t* db, int64_t seq)
{
    if (w->use_txn && corm_begin(db) != CORM_OK) {
        return false;
    }

    soak_item_t rec = {.worker = w->worker_id, .seq = seq};
    snprintf(rec.code, sizeof(rec.code), "W%d-%" PRId64, w->worker_id, seq);
    snprintf(rec.val, sizeof(rec.val), "soak-%d-%" PRId64, w->worker_id, seq);

    int64_t id = 0;
    if (corm_create_one(db, &soak_item_model, &rec, &id) != CORM_OK || id <= 0) {
        if (w->use_txn) {
            corm_rollback(db);
        }
        return false;
    }

    corm_query_t* q = corm_query_new(db, &soak_item_model);
    if (!q) {
        if (w->use_txn) {
            corm_rollback(db);
        }
        return false;
    }
    corm_query_where_expr(q, corm_expr_eq(corm_expr_column("code"), corm_expr_text(rec.code)));
    corm_query_limit(q, 1);
    corm_result_t* res = NULL;
    corm_err_t     ferr = corm_find(q, &res);
    bool           found = (ferr == CORM_OK && res && corm_result_row_count(res) == 1);
    corm_result_release(res);
    corm_query_free(q);
    if (!found) {
        if (w->use_txn) {
            corm_rollback(db);
        }
        return false;
    }

    if (w->use_txn && corm_commit(db) != CORM_OK) {
        corm_rollback(db);
        return false;
    }

    /* Keep table size bounded over multi-hour soak runs. */
    if (seq > 0 && seq % 200 == 0) {
        corm_query_t* dq = corm_query_new(db, &soak_item_model);
        if (dq) {
            corm_query_where_expr(
                dq,
                corm_expr_and(corm_expr_eq(corm_expr_column("worker"), corm_expr_int(w->worker_id)),
                              corm_expr_lt(corm_expr_column("seq"), corm_expr_int(seq - 100))));
            int deleted = 0;
            (void)corm_delete(dq, &deleted);
            corm_query_free(dq);
        }
    }
    return true;
}

static void*
soak_worker(void* arg)
{
    soak_worker_arg_t* w = (soak_worker_arg_t*)arg;
    for (int64_t i = 0; (w->max_ops <= 0 || i < w->max_ops) && !atomic_load(w->stop_flag); i++) {
        corm_t* db = NULL;
        if (corm_pool_acquire(w->pool, &db) != CORM_OK || !db) {
            const char* why = corm_open_error();
            if (atomic_load(w->failures) == 0) {
                fprintf(stderr,
                        "soak worker %d: acquire failed%s%s\n",
                        w->worker_id,
                        why ? ": " : "",
                        why ? why : "");
            }
            atomic_fetch_add(w->failures, 1);
            continue;
        }
        if (!soak_run_one_op(w, db, i)) {
            fprintf(stderr,
                    "soak worker %d op %" PRId64 " failed: %s\n",
                    w->worker_id,
                    i,
                    corm_get_error(db)->message);
            atomic_fetch_add(w->failures, 1);
        }
        if (corm_pool_release(w->pool, db) != CORM_OK) {
            atomic_fetch_add(w->failures, 1);
        }
        atomic_fetch_add(w->total_ops, 1);
    }
    return NULL;
}

static int
setup_soak_table(corm_pool_t* pool, const char* dsn)
{
    corm_t* setup = NULL;
    if (corm_pool_acquire(pool, &setup) != CORM_OK || !setup) {
        const char* why = corm_open_error();
        fprintf(stderr,
                "soak: failed to acquire setup connection%s%s\n",
                why ? ": " : "",
                why ? why : "");
        return 0;
    }
    /* Clean leftover state first, then auto-migrate schema/indexes. */
    corm_model_t* models[1] = {&soak_item_model};
    if (corm_auto_migrate(setup, models, 1) != CORM_OK) {
        fprintf(
            stderr, "soak: auto_migrate failed for %s: %s\n", dsn, corm_get_error(setup)->message);
        corm_pool_release(pool, setup);
        return 0;
    }
    corm_query_t* dq = corm_query_new(setup, &soak_item_model);
    if (dq) {
        corm_query_unscoped(dq);
        int deleted = 0;
        (void)corm_delete(dq, &deleted);
        corm_query_free(dq);
    }
    corm_pool_release(pool, setup);
    return 1;
}

int
main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    corm_init();

    const char* env_dsn = getenv("CORM_SOAK_DSN");
    char        default_sqlite_path[128] = {0};
    char        default_dsn[160] = {0};
    bool        remove_tmp_db = false;
    const char* dsn = NULL;

    if (env_dsn && env_dsn[0]) {
        dsn = env_dsn;
    } else {
        snprintf(default_sqlite_path,
                 sizeof(default_sqlite_path),
                 "/tmp/corm_soak_%ld.db",
                 (long)getpid());
        snprintf(default_dsn, sizeof(default_dsn), "sqlite3://%s", default_sqlite_path);
        dsn = default_dsn;
        remove_tmp_db = true;
    }

    const soak_backend_kind_t kind = detect_backend(dsn);
    const int64_t             duration_sec = env_i64("CORM_SOAK_DURATION_SEC", 3);
    int                       n_workers = (int)env_i64("CORM_SOAK_WORKERS", 4);
    if (n_workers < 1) {
        n_workers = 1;
    } else if (n_workers > 64) {
        n_workers = 64;
    }
    const int64_t default_ops = (env_dsn && env_dsn[0]) ? 0 : 50;
    const int64_t ops_per_worker = env_i64("CORM_SOAK_OPS", default_ops);
    const int64_t max_fd_growth = env_i64("CORM_SOAK_MAX_FD_GROWTH", 16);
    const int64_t max_rss_delta_kb = env_i64("CORM_SOAK_MAX_RSS_DELTA_KB", 0);

    printf("=== CORM Soak Test ===\n");
    printf("backend=%d duration=%" PRId64 "s workers=%d ops/worker=%" PRId64 "\n",
           (int)kind,
           duration_sec,
           n_workers,
           ops_per_worker);
    printf("soak: limits fd_growth=%" PRId64 " rss_delta_kb=%" PRId64 "\n",
           max_fd_growth,
           max_rss_delta_kb);

    corm_config_t cfg = CORM_DEFAULT_CONFIG;
    /* SQLite permits only one active writer at a time. Keeping a single pooled
     * connection serializes the concurrent write workers fairly via the pool's
     * condition queue instead of starving them in sqlite3_busy_timeout() polling. */
    cfg.max_open_conns = (kind == SOAK_SQLITE) ? 1 : 8;
    cfg.max_idle_conns = (kind == SOAK_SQLITE) ? 1 : 4;
    cfg.timeout_ms = 10000;

    corm_pool_t* pool = NULL;
    if (corm_pool_create(dsn, &cfg, &pool) != CORM_OK || !pool) {
        fprintf(stderr, "soak: pool create failed\n");
        return 1;
    }

    if (!setup_soak_table(pool, dsn)) {
        corm_pool_destroy(pool);
        return 1;
    }

    int64_t initial_db_conns = query_db_connections(pool, kind);

    atomic_int           stop_flag = 0;
    atomic_int           failures = 0;
    atomic_uint_fast64_t total_ops = 0;

    pthread_t         threads[64];
    soak_worker_arg_t args[64];

    for (int t = 0; t < n_workers; t++) {
        args[t] = (soak_worker_arg_t){
            .pool = pool,
            .kind = kind,
            .use_txn = (kind != SOAK_MONGODB),
            .worker_id = t,
            .max_ops = ops_per_worker,
            .stop_flag = &stop_flag,
            .failures = &failures,
            .total_ops = &total_ops,
        };
        if (pthread_create(&threads[t], NULL, soak_worker, &args[t]) != 0) {
            perror("pthread_create");
            atomic_store(&stop_flag, 1);
            for (int j = 0; j < t; j++) {
                pthread_join(threads[j], NULL);
            }
            corm_pool_destroy(pool);
            return 1;
        }
    }

    int64_t start_wall = (int64_t)time(NULL);
    int64_t end_wall = start_wall + duration_sec;
    int64_t warmup_rss_kb = -1;
    int64_t warmup_fd = -1;
    int64_t max_rss_kb = 0;
    int64_t max_fd = 0;
    int64_t samples = 0;

    /* Warmup window: first 5 samples (~2s). The RSS baseline is the *peak* RSS
     * seen in that window so a spike during pool warm-up is not misread as a
     * later leak. max_rss_kb tracks the global peak for the progress log. */
    const int64_t warmup_samples = 5;
    int64_t       warmup_rss_max = 0;

    while ((int64_t)time(NULL) < end_wall) {
        int64_t rss = proc_rss_kb();
        int64_t fd = proc_fd_count();
        if (samples == 1) {
            warmup_fd = fd;
        }
        if (samples < warmup_samples && rss > warmup_rss_max) {
            warmup_rss_max = rss;
        }
        if (samples == warmup_samples) {
            /* Baseline: peak RSS observed during the warmup window only. */
            warmup_rss_kb = warmup_rss_max;
        }
        if (rss > max_rss_kb) {
            max_rss_kb = rss;
        }
        if (fd > max_fd) {
            max_fd = fd;
        }
        samples++;
        if (samples % 120 == 0) {
            corm_pool_stats_t cur = {0};
            corm_pool_get_stats(pool, &cur);
            printf("soak: progress elapsed=%" PRId64 "s ops=%" PRIuFAST64
                   " failures=%d rss_kb=%" PRId64 " fd=%" PRId64
                   " pool_total=%d idle=%d active=%d\n",
                   (int64_t)time(NULL) - start_wall,
                   atomic_load(&total_ops),
                   atomic_load(&failures),
                   rss,
                   fd,
                   cur.total,
                   cur.idle,
                   cur.active);
        }
        soak_sleep_ms(500);
    }

    atomic_store(&stop_flag, 1);
    for (int t = 0; t < n_workers; t++) {
        pthread_join(threads[t], NULL);
    }

    int64_t           end_rss_kb = proc_rss_kb();
    int64_t           end_fd = proc_fd_count();
    int64_t           final_db_conns = query_db_connections(pool, kind);
    corm_pool_stats_t st = {0};
    corm_pool_get_stats(pool, &st);

    if (warmup_rss_kb < 0) {
        warmup_rss_kb = end_rss_kb;
    }
    if (warmup_fd < 0) {
        warmup_fd = end_fd;
    }
    int64_t rss_delta_kb = (warmup_rss_kb > 0 && end_rss_kb > 0) ? (end_rss_kb - warmup_rss_kb) : 0;
    int64_t fd_delta = (warmup_fd >= 0 && end_fd >= 0) ? (end_fd - warmup_fd) : 0;

    printf("soak: total_ops=%" PRIuFAST64 " failures=%d\n",
           atomic_load(&total_ops),
           atomic_load(&failures));
    printf("soak: pool total=%d idle=%d active=%d waiters=%d\n",
           st.total,
           st.idle,
           st.active,
           st.waiters);
    printf("soak: rss_delta_kb=%" PRId64 " max_rss_kb=%" PRId64 " fd_delta=%" PRId64
           " max_fd=%" PRId64 " samples=%" PRId64 "\n",
           rss_delta_kb,
           max_rss_kb,
           fd_delta,
           max_fd,
           samples);
    if (initial_db_conns >= 0 || final_db_conns >= 0) {
        printf("soak: db_connections initial=%" PRId64 " final=%" PRId64 "\n",
               initial_db_conns,
               final_db_conns);
    }

    int ok = 1;
    if (atomic_load(&failures) != 0 || atomic_load(&total_ops) == 0) {
        fprintf(stderr,
                "soak: FAIL — total_ops=%" PRIuFAST64 " failures=%d\n",
                atomic_load(&total_ops),
                atomic_load(&failures));
        ok = 0;
    }
    if (st.active != 0 || st.waiters != 0 || st.total > cfg.max_open_conns ||
        st.idle > cfg.max_idle_conns) {
        fprintf(stderr,
                "soak: FAIL — pool bounds violated (total=%d/%d idle=%d/%d active=%d waiters=%d)\n",
                st.total,
                cfg.max_open_conns,
                st.idle,
                cfg.max_idle_conns,
                st.active,
                st.waiters);
        ok = 0;
    }
    if (end_rss_kb < 0 || end_fd < 0 || fd_delta > max_fd_growth) {
        fprintf(stderr,
                "soak: FAIL — rss=%" PRId64 " fd=%" PRId64 " fd_delta=%" PRId64 " (limit=%" PRId64
                ")\n",
                end_rss_kb,
                end_fd,
                fd_delta,
                max_fd_growth);
        ok = 0;
    }
    if (max_rss_delta_kb > 0 && rss_delta_kb > max_rss_delta_kb) {
        fprintf(stderr,
                "soak: FAIL — rss grew %" PRId64 " kB over warmup baseline %" PRId64
                " (limit=%" PRId64 " kB)\n",
                rss_delta_kb,
                warmup_rss_kb,
                max_rss_delta_kb);
        ok = 0;
    }
    const int64_t max_db_conn_growth =
        env_i64("CORM_SOAK_MAX_DB_CONN_GROWTH", (int64_t)cfg.max_open_conns + 2);
    if (initial_db_conns >= 0 && final_db_conns >= 0) {
        int64_t db_conn_delta = final_db_conns - initial_db_conns;
        if (db_conn_delta > max_db_conn_growth) {
            fprintf(stderr,
                    "soak: FAIL — db_connections grew by %" PRId64 " (initial=%" PRId64
                    " final=%" PRId64 " limit=%" PRId64 ")\n",
                    db_conn_delta,
                    initial_db_conns,
                    final_db_conns,
                    max_db_conn_growth);
            ok = 0;
        }
    }

    /* Drop table on external servers to keep instances tidy. Oracle has no
     * "DROP TABLE IF EXISTS" before 23ai, so use a PL/SQL block that ignores
     * ORA-00942 (table does not exist). */
    if (kind != SOAK_SQLITE && kind != SOAK_MONGODB) {
        corm_t* clean = NULL;
        if (corm_pool_acquire(pool, &clean) == CORM_OK && clean) {
            if (kind == SOAK_ORACLE) {
                (void)corm_exec(clean,
                                "BEGIN EXECUTE IMMEDIATE 'DROP TABLE corm_soak_items'; "
                                "EXCEPTION WHEN OTHERS THEN IF SQLCODE != -942 THEN RAISE; "
                                "END IF; END;");
            } else {
                (void)corm_exec(clean, "DROP TABLE IF EXISTS corm_soak_items");
            }
            corm_pool_release(pool, clean);
        }
    }

    corm_pool_destroy(pool);

    if (supports_db_conn_query(kind)) {
        soak_sleep_ms(200);
        int64_t post_destroy_db_conns = query_db_connections_direct(dsn, kind);
        printf("soak: db_connections post_destroy=%" PRId64 "\n", post_destroy_db_conns);
        if (initial_db_conns >= 0 && post_destroy_db_conns >= 0 &&
            (post_destroy_db_conns - initial_db_conns) > 2) {
            fprintf(stderr,
                    "soak: FAIL — db_connections not released after pool destroy "
                    "(initial=%" PRId64 " post_destroy=%" PRId64 ")\n",
                    initial_db_conns,
                    post_destroy_db_conns);
            ok = 0;
        }
    }

    if (remove_tmp_db) {
        char wal_path[160];
        char shm_path[160];
        snprintf(wal_path, sizeof(wal_path), "%s-wal", default_sqlite_path);
        snprintf(shm_path, sizeof(shm_path), "%s-shm", default_sqlite_path);
        unlink(default_sqlite_path);
        unlink(wal_path);
        unlink(shm_path);
    }

    if (ok) {
        printf("soak: PASS\n");
        return 0;
    }
    printf("soak: FAIL\n");
    return 1;
}
