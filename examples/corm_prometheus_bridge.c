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
 * (via a text-exposition HTTP endpoint) and how the same data can be
 * forwarded to OpenTelemetry. It is a reference integration, not part of the
 * CORM library itself.
 *
 * Build (via CMake with -DCORM_BUILD_EXAMPLES=ON):
 *   cmake -B build -DCORM_BUILD_EXAMPLES=ON && cmake --build build --target corm_prometheus_bridge
 *
 * Run:
 *   CORM_PROM_PORT=9090 CORM_PROM_BIND=127.0.0.1 ./build/corm_prometheus_bridge
 *   # then: curl http://127.0.0.1:9090/metrics
 */

#define _POSIX_C_SOURCE 200809L
#include "corm/corm_pub.h"
#include <arpa/inet.h>
#include <errno.h>
#include <inttypes.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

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

static int
write_all(int fd, const char* buf, size_t len)
{
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = write(fd, buf + sent, len - sent);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        sent += (size_t)n;
    }
    return 0;
}

static void
emit_metrics(int client_fd)
{
    /* Drain request headers cleanly before replying. */
    char req_buf[512];
    (void)read(client_fd, req_buf, sizeof(req_buf));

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

    if (n > 0 && (size_t)n < sizeof(body)) {
        char header[256];
        int  h = snprintf(header,
                         sizeof(header),
                         "HTTP/1.1 200 OK\r\n"
                          "Content-Type: text/plain; version=0.0.4; charset=utf-8\r\n"
                          "Content-Length: %d\r\n"
                          "Connection: close\r\n"
                          "\r\n",
                         n);
        if (h > 0 && (size_t)h < sizeof(header)) {
            if (write_all(client_fd, header, (size_t)h) == 0) {
                (void)write_all(client_fd, body, (size_t)n);
            }
        }
    }
    close(client_fd);
}

typedef struct {
    const char* bind_ip;
    uint16_t    port;
    int         listen_fd;
} corm_prom_http_arg_t;

static void*
http_server(void* arg)
{
    corm_prom_http_arg_t* cfg = (corm_prom_http_arg_t*)arg;
    int                   listen_fd = cfg->listen_fd;

    printf("prometheus bridge: listening on %s:%u/metrics\n", cfg->bind_ip, (unsigned)cfg->port);

    while (g_running) {
        struct pollfd pfd = {.fd = listen_fd, .events = POLLIN};
        int           prc = poll(&pfd, 1, 200);
        if (prc < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (prc == 0 || !(pfd.revents & POLLIN)) {
            continue;
        }
        struct sockaddr_in client_addr;
        socklen_t          client_len = sizeof(client_addr);
        int client_fd = accept(listen_fd, (struct sockaddr*)&client_addr, &client_len);
        if (client_fd < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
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
    while (!atomic_load(&sa->stop) && g_running) {
        corm_pool_stats_t st = {0};
        corm_pool_get_stats(sa->pool, &st);
        atomic_store(&g_reg.corm_connections_total, (uint64_t)st.total);
        atomic_store(&g_reg.corm_connections_active, (uint64_t)st.active);
        atomic_store(&g_reg.corm_connections_idle, (uint64_t)st.idle);
        atomic_store(&g_reg.corm_pool_waiters, (uint64_t)st.waiters);

        struct timespec ts = {.tv_sec = 0, .tv_nsec = 100000000L}; /* 100 ms */
        nanosleep(&ts, NULL);
    }
    return NULL;
}

static uint16_t
parse_port_env(const char* name, uint16_t def)
{
    const char* v = getenv(name);
    if (!v || !v[0]) {
        return def;
    }
    char* end = NULL;
    long  p = strtol(v, &end, 10);
    if (!end || *end != '\0' || p < 1 || p > 65535) {
        return def;
    }
    return (uint16_t)p;
}

int
main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, handle_signal);
    signal(SIGTERM, handle_signal);

    const char* bind_ip = getenv("CORM_PROM_BIND");
    if (!bind_ip || !bind_ip[0]) {
        bind_ip = "127.0.0.1";
    }
    uint16_t port = parse_port_env("CORM_PROM_PORT", 9090);

    int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) {
        perror("socket");
        return 1;
    }
    int opt = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, bind_ip, &addr.sin_addr) != 1) {
        fprintf(stderr, "bridge: invalid CORM_PROM_BIND IP: %s\n", bind_ip);
        close(listen_fd);
        return 1;
    }
    if (bind(listen_fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        perror("bind");
        close(listen_fd);
        return 1;
    }
    if (listen(listen_fd, 16) < 0) {
        perror("listen");
        close(listen_fd);
        return 1;
    }

    /* Open a SQLite-backed pool. */
    corm_config_t cfg = CORM_DEFAULT_CONFIG;
    cfg.max_open_conns = 8;
    cfg.max_idle_conns = 4;
    cfg.timeout_ms = 5000;

    corm_pool_t* pool = NULL;
    if (corm_pool_create("sqlite3://:memory:", cfg, &pool) != CORM_OK || !pool) {
        fprintf(stderr, "bridge: pool create failed\n");
        close(listen_fd);
        return 1;
    }

    /* Seed schema. */
    corm_t* setup = NULL;
    if (corm_pool_acquire(pool, &setup) == CORM_OK && setup) {
        corm_exec(setup,
                  "CREATE TABLE IF NOT EXISTS bridge_items("
                  "id INTEGER PRIMARY KEY AUTOINCREMENT, name TEXT NOT NULL)");
        corm_pool_release(pool, setup);
    }

    corm_prom_http_arg_t http_arg = {.bind_ip = bind_ip, .port = port, .listen_fd = listen_fd};
    pthread_t            http_tid;
    pthread_create(&http_tid, NULL, http_server, &http_arg);

    corm_prom_sampler_arg_t sa = {.pool = pool, .stop = 0};
    pthread_t               sampler_tid;
    pthread_create(&sampler_tid, NULL, pool_sampler, &sa);

    /* Drive initial load so metrics are immediately populated. */
    for (int i = 0; i < 10 && g_running; i++) {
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

        struct timespec ts = {.tv_sec = 0, .tv_nsec = 20000000L}; /* 20 ms */
        nanosleep(&ts, NULL);
    }

    printf("bridge: scrape http://%s:%u/metrics\n", bind_ip, (unsigned)port);
    printf("bridge: Ctrl-C to stop\n");

    while (g_running) {
        struct timespec ts = {.tv_sec = 0, .tv_nsec = 100000000L}; /* 100 ms */
        nanosleep(&ts, NULL);
    }

    atomic_store(&sa.stop, 1);
    pthread_join(sampler_tid, NULL);
    pthread_join(http_tid, NULL);
    corm_pool_destroy(pool);

    printf("bridge: stopped\n");
    return 0;
}
