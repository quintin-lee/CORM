/* benchmark.c — CORM benchmark suite: raw SQLite vs CORM ORM */

#include "common.h"
#include <stdio.h>
#include <string.h>

/* Forward declarations */
bench_result_t bench_run_insert(int iterations);
bench_result_t bench_run_select(int iterations);
bench_result_t bench_run_update(int iterations);
bench_result_t bench_run_transaction(int iterations);
bench_result_t bench_run_pool(int iterations);

/* ── Summary table ── */

static void
print_summary(bench_result_t* results, int n)
{
    printf("\n");
    printf("================================================================================\n");
    printf("  CORM Benchmark Summary\n");
    printf("================================================================================\n\n");
    printf("  %-14s %12s %12s %10s %10s %12s %12s\n",
           "Benchmark",
           "Raw SQLite",
           "CORM",
           "Raw QPS",
           "CORM QPS",
           "Raw p99",
           "CORM p99");
    printf("  %-14s %12s %12s %10s %10s %12s %12s\n",
           "--------------",
           "------------",
           "------------",
           "----------",
           "----------",
           "------------",
           "------------");
    for (int i = 0; i < n; i++) {
        bench_result_t* r = &results[i];
        printf("  %-14s %10llu us %10llu us %8d %8d %10.1f µs %10.1f µs\n",
               r->name,
               (unsigned long long)r->raw_us,
               (unsigned long long)r->corm_us,
               r->raw_qps,
               r->corm_qps,
               r->raw_p99_us,
               r->corm_p99_us);
    }
    printf("\n");

    /* Overhead ratios */
    printf("  CORM Overhead vs Raw SQLite:\n");
    for (int i = 0; i < n; i++) {
        bench_result_t* r = &results[i];
        double          ratio = (double)r->corm_us / (r->raw_us ?: 1);
        printf("    %-14s %.2fx\n", r->name, ratio);
    }
    printf("\n");

    /* Reference data for other ORMs */
    printf("  Reference: Other ORMs (published benchmarks, approximate)\n");
    printf("  %-14s %12s %12s %10s\n", "Benchmark", "GORM (Go)", "SQLAlchemy", "Django ORM");
    printf(
        "  %-14s %12s %12s %10s\n", "--------------", "------------", "------------", "----------");
    printf("  %-14s %12s %12s %10s\n", "INSERT", "~1.5-3x", "~2-5x", "~3-8x");
    printf("  %-14s %12s %12s %10s\n", "SELECT", "~1.2-2x", "~1.5-4x", "~2-6x");
    printf("  %-14s %12s %12s %10s\n", "UPDATE", "~1.5-3x", "~2-5x", "~3-7x");
    printf("  %-14s %12s %12s %10s\n", "TXN", "~1.3-2x", "~1.5-3x", "~2-4x");
    printf("\n");
    printf("  Notes:\n");
    printf("  - GORM: Go ORM, uses prepared statements, connection pooling built-in\n");
    printf("  - SQLAlchemy: Python ORM, has session/identity map overhead\n");
    printf("  - Django ORM: Python ORM, heavy query construction overhead\n");
    printf("  - All reference numbers are approximate from community benchmarks\n");
    printf("  - CORM targets <2x overhead vs raw SQLite\n");
    printf("================================================================================\n");
}

int
main(int argc, char* argv[])
{
    (void)argc;
    (void)argv;

    corm_init();

    const int iterations = 10000;

    printf("CORM Benchmark Suite\n");
    printf("Iterations per benchmark: %d\n", iterations);
    printf("Database: SQLite in-memory\n\n");

    bench_result_t results[5];
    results[0] = bench_run_insert(iterations);
    results[1] = bench_run_select(iterations);
    results[2] = bench_run_update(iterations);
    results[3] = bench_run_transaction(iterations);
    results[4] = bench_run_pool(iterations);

    print_summary(results, 5);

    return 0;
}
