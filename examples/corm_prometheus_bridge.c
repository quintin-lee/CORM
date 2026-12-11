/* corm_prometheus_bridge.c — Prometheus / OpenTelemetry metrics bridge example
 *
 * Purpose: CORM does not ship a built-in Prometheus/OpenTelemetry exporter.
 * Observability is provided through two extension points:
 *
 *   * corm_set_logger(db, corm_logger_fn, user_data)  — per-connection SQL
 *     latency / error logging callback.
 *   * corm_pool_get_stats(pool, &stats)               — lock-free pool
 *     snapshot (total / idle / active / waiters).
 *
 * This example shows how a host service can bridge those into Prometheus
 * (via a simple text-exposition HTTP endpoint) and how the same data can be
 * forwarded to OpenTelemetry.  It is a reference integration, not part of the
 * CORM library itself.
 *
 * Build (standalone, example only):
 *   gcc -I include -I src corm_prometheus_bridge.c src/corm.c -lsqlite3 -lpthread -o corm_prometheus_bridge
 *
 * Run:
 *   ./corm_prometheus_bridge
 *   # then: curl http://127.0.0.1:9090/metrics
 */

#define _POSIX_C_SOURCE 200809L
#include "corm/corm_pub.h"
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <errno.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

/* ── Prometheus text-exposition metrics (in-process registry) ──────────── */

typedef struct {
    atomic_uint_fast64_t corm_connections_total;
    atomic_uint_fast64_t corm_connections_active;
    atomic_uint_fast64_t corm_connections_idle;
    atomic_uint_fast64_t corm_pool_waiters;
    atomic_uint_fast64_t corm_sql_queries_total;
    atomic_uint_fast64_t corm_sql_errors_total;
    atomic_uint_fast64_t corm_sql_duration_us_sum;
    atomic_uint_fast64_t corm_sql_duration_us_count;
} corm_prom_registry_t;

static corm_prom_registry_t g_reg;

/* Per-connection logger callback — bridges corm_set_logger into Prometheus
 * counters (query count, error count, latency sum). */
static void
corm_prom_logger(corm_log_level_t level, const char* sql, uint64_t elapsed_us, void* user_data)
{
    (void)sql;
    (void)user_data;
    atomic_fetch_add(&g_reg.corm_sql_queries_total, 1);
    atomic_fetch_add(&g_reg.corm_sql_duration_us_sum, elapsed_us);
    atomic_fetch_add(&g_reg.corm_sql_duration_us_count, 1);
    if (level == CORM_LOG_ERROR) {
        atomic_fetch_add(&g_reg.corm_sql_errors_total, 1);
    }
}

/* ── Tiny HTTP server for /metrics (Prometheus scrape endpoint) ────────── */

static volatile sig_atomic_t g_running = 1;

static void
handle_signal(int sig)
{
    (void)sig;
    g_running = 0;
}

static void
emit_metrics(int client_fd)
{
    uint64_t total = atomic_load(&g_reg.corm_connections_total);
    uint64_t active = atomic_load(&g_reg.corm_connections_active);
    uint64_t idle = atomic_load(&g_reg.corm_connections_idle);
    uint64_t waiters = atomic_load(&g_reg.corm_pool_waiters);
    uint64_t queries = atomic_load(&g_reg.corm_sql_queries_total);
    uint64_t errors = atomic_load(&g_reg.corm_sql_errors_total);
    uint64_t dur_sum = atomic_load(&g_reg.corm_sql_duration_us_sum);
    uint64_t dur_cnt = atomic_load(&g_reg.corm_sql_duration_us_count);
    double   avg_us = dur_cnt ? (double)dur_sum / (double)dur_cnt : 0.0;

    char body[2048];
    int  n = snprintf(body,
                      sizeof(body),
                      "# HELP corm_connections_total Total pooled connections opened\n"
                      "# TYPE corm_connections_total counter\n"
                      "corm_connections_total %" PRIu64 "\n"
                      "# HELP corm_connections_active Connections currently checked out\n"
                      "# TYPE corm_connections_active gauge\n"
                      "corm_connections_active %" PRIu64 "\n"
                      "# HELP corm_connections_idle Idle connections in pool\n"
                      "# TYPE corm_connections_idle gauge\n"
                      "corm_connections_idle %" PRIu64 "\n"
                      "# HELP corm_pool_waiters Threads blocked waiting for a connection\n"
                      "# TYPE corm_pool_waiters gauge\n"
                      "corm_pool_waiters %" PRIu64 "\n"
                      "# HELP corm_sql_queries_total Total SQL queries executed\n"
                      "# TYPE corm_sql_queries_total counter\n"
                      "corm_sql_queries_total %" PRIu64 "\n"
                      "# HELP corm_sql_errors_total Total SQL errors logged\n"
                      "# TYPE corm_sql_errors_total counter\n"
                      "corm_sql_errors_total %" PRIu64 "\n"
                      "# HELP corm_sql_duration_us_sum Cumulative SQL execution duration (us)\n"
                      "# TYPE corm_sql_duration_us_sum counter\n"
                      "corm_sql_duration_us_sum %" PRIu64 "\n"
                      "# HELP corm_sql_duration_us_avg_us Average SQL execution duration (us)\n"
                      "# TYPE corm_sql_duration_us_avg_us gauge\n"
                      "corm_sql_duration_us_avg_us %.2f\n",
                      total,
                      active,
                      idle,
                      waiters,
                      queries,
                      errors,
                      dur_sum,
                      avg_us);

    char header[256];
    int  h = snprintf(header,
                      sizeof(header),
                      "HTTP/1.1 200 OK\r\n"
                      "Content-Type: text/plain; version=0.0.4; charset=utf-8\r\n"
                      "Content-Length: %d\r\n"
                      "Connection: close\r\n"
                      "\r\n",
                      n);

    write(client_fd, header, h);
    write(client_fd, body, n);
    close(client_fd);
}

static void*
http_server(void* arg)
{
    (void)arg;
    /* Minimal HTTP listener on port 9090.  For brevity this example uses a
     * blocking accept loop; production services should integrate with their
     * existing HTTP framework (libmicrohttpd, civetweb, nginx sidecar, etc.). */
    int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) {
        perror("socket");
        return NULL;
    }
    int opt = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(9090);

    if (bind(listen_fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        perror("bind");
        close(listen_fd);
        return NULL;
    }
    if (listen(listen_fd, 16) < 0) {
        perror("listen");
        close(listen_fd);
        return NULL;
    }

    printf("prometheus bridge: listening on :9090/metrics\n");

    while (g_running) {
        struct sockaddr_in client_addr;
        socklen_t          client_len = sizeof(client_addr);
        int client_fd = accept(listen_fd, (struct sockaddr*)&client_addr, &client_len);
        if (client_fd < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        emit_metrics(client_fd);
    }

    close(listen_fd);
    return NULL;
}

/* ── Pool stats sampler thread ────────────────────────────────────────── */

typedef struct {
    corm_pool_t* pool;
    atomic_int   stop;
} corm_prom_sampler_arg_t;

static void*
pool_sampler(void* arg)
{
    corm_prom_sampler_arg_t* sa = (corm_prom_sampler_arg_t*)arg;
    while (!atomic_load(&sa->stop)) {
        corm_pool_stats_t st = {0};
        corm_pool_get_stats(sa->pool, &st);
        atomic_store(&g_reg.corm_connections_total, (uint64_t)st.total);
        atomic_store(&g_reg.corm_connections_active, (uint64_t)st.active);
        atomic_store(&g_reg.corm_connections_idle, (uint64_t)st.idle);
        atomic_store(&g_reg.corm_pool_waiters, (uint64_t)st.waiters);

        struct timespec ts = {.tv_sec = 0, .tv_nsec = 500000000L}; /* 500 ms */
        nanosleep(&ts, NULL);
    }
    return NULL;
}

int
main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    signal(SIGINT, handle_signal);
    signal(SIGTERM, handle_signal);

    /* Open a SQLite-backed pool. */
    corm_config_t cfg = CORM_DEFAULT_CONFIG;
    cfg.max_open_conns = 8;
    cfg.max_idle_conns = 4;
    cfg.timeout_ms = 5000;

    corm_pool_t* pool = NULL;
    if (corm_pool_create("sqlite3://:memory:", cfg, &pool) != CORM_OK || !pool) {
        fprintf(stderr, "bridge: pool create failed\n");
        return 1;
    }

    /* Seed schema. */
    corm_t* setup = NULL;
    corm_pool_acquire(pool, &setup);
    corm_exec(setup,
              "CREATE TABLE IF NOT EXISTS bridge_items("
              "id INTEGER PRIMARY KEY AUTOINCREMENT, name TEXT NOT NULL)");
    corm_pool_release(pool, setup);

    /* Start Prometheus HTTP endpoint. */
    pthread_t http_tid;
    pthread_create(&http_tid, NULL, http_server, NULL);

    /* Start pool stats sampler (feeds Prometheus gauges). */
    corm_prom_sampler_arg_t sa = {.pool = pool, .stop = 0};
    pthread_t               sampler_tid;
    pthread_create(&sampler_tid, NULL, pool_sampler, &sa);

    /* Drive some load so metrics are non-zero. */
    for (int i = 0; i < 20; i++) {
        corm_t* db = NULL;
        if (corm_pool_acquire(pool, &db) != CORM_OK || !db) {
            continue;
        }
        corm_set_logger(db, corm_prom_logger, NULL);

        corm_exec(db, "INSERT INTO bridge_items(name) VALUES ('bridge')");
        corm_result_t* res = NULL;
        corm_raw(db, "SELECT COUNT(*) FROM bridge_items", &res);
        corm_result_release(res);

        corm_set_logger(db, NULL, NULL);
        corm_pool_release(pool, db);

        struct timespec ts = {.tv_sec = 0, .tv_nsec = 50000000L}; /* 50 ms */
        nanosleep(&ts, NULL);
    }

    printf("bridge: scrape http://127.0.0.1:9090/metrics\n");
    printf("bridge: Ctrl-C to stop\n");

    /* Run until signalled. */
    while (g_running) {
        struct timespec ts = {.tv_sec = 1, .tv_nsec = 0};
        nanosleep(&ts, NULL);
    }

    atomic_store(&sa.stop, 1);
    pthread_join(sampler_tid, NULL);
    pthread_join(http_tid, NULL);
    corm_pool_destroy(pool);

    printf("bridge: stopped\n");
    return 0;
}
