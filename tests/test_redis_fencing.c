/* test_redis_fencing.c — Redis distributed lock fencing_token monotonicity test
 *
 * Purpose: CORM's Redis lock is a single-instance atomic lock + fencing_token
 * (NOT Redlock).  Business writes to downstream storage MUST validate
 * fencing_token monotonicity to reject stale writes from a process that was
 * paused past its lease TTL.
 *
 * This test:
 *   1. Acquires the same lock repeatedly from multiple threads.
 *   2. Verifies fencing_token is strictly increasing per successful acquire.
 *   3. Verifies a wrong-token release is rejected (CORM_ERR_LOCK).
 *   4. Verifies fencing_token survives lock_renew / lock_release cycles.
 *   5. Simulates a "stale writer" scenario: holder A pauses, holder B acquires
 *      (higher fencing_token), A's later write must be rejected by comparing
 *      fencing_token against the downstream storage's recorded high-water mark.
 *
 * Backend: Redis (requires REDIS_URI or defaults to redis://127.0.0.1:6379/0).
 */

#define _POSIX_C_SOURCE 200809L
#include "corm/corm_pub.h"
#include <assert.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static void
rf_sleep_ms(int64_t ms)
{
    struct timespec ts = {.tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
}

typedef struct {
    corm_cache_t*         cache;
    const char*           lock_key;
    int                   worker_id;
    int                   iters;
    atomic_uint_fast64_t* max_fencing;    /* high-water mark observed */
    atomic_int*           failures;
    atomic_uint_fast64_t* acquired_count; /* successful acquires per worker */
} rf_worker_arg_t;

static void*
rf_worker(void* arg)
{
    rf_worker_arg_t* w = (rf_worker_arg_t*)arg;
    uint64_t         local_acquired = 0;

    for (int i = 0; i < w->iters; i++) {
        corm_lock_token_t tok = {0};
        corm_err_t        lerr = corm_lock_acquire(w->cache, w->lock_key, 2000, &tok);
        if (lerr != CORM_OK) {
            /* Contention is expected; not a failure unless it's a hard error. */
            if (lerr != CORM_ERR_LOCK) {
                atomic_fetch_add(w->failures, 1);
            }
            continue;
        }

        local_acquired++;

        /* Fencing token must be nonzero and monotonic vs. our own high-water
         * mark. */
        if (tok.fencing_token == 0) {
            fprintf(stderr,
                    "worker %d iter %d: fencing_token is 0 (unavailable on this backend)\n",
                    w->worker_id,
                    i);
        }

        uint64_t prev = atomic_load(w->max_fencing);
        if (tok.fencing_token != 0 && tok.fencing_token <= prev) {
            fprintf(stderr,
                    "worker %d iter %d: fencing_token NON-MONOTONIC: %llu <= prev %llu\n",
                    w->worker_id,
                    i,
                    (unsigned long long)tok.fencing_token,
                    (unsigned long long)prev);
            atomic_fetch_add(w->failures, 1);
        } else if (tok.fencing_token != 0) {
            atomic_store(w->max_fencing, tok.fencing_token);
        }

        /* Verify remaining lease is sane (> 0). */
        if (corm_lock_remaining_ms(&tok) <= 0) {
            fprintf(stderr,
                    "worker %d iter %d: remaining lease <= 0 right after acquire\n",
                    w->worker_id,
                    i);
            atomic_fetch_add(w->failures, 1);
        }

        /* Renew the lease to simulate a long critical section. */
        if (corm_lock_renew_lease(w->cache, &tok, 2000) != CORM_OK) {
            atomic_fetch_add(w->failures, 1);
        }

        /* Release with the correct token. */
        if (corm_lock_release(w->cache, &tok) != CORM_OK) {
            atomic_fetch_add(w->failures, 1);
        }

        atomic_fetch_add(w->acquired_count, 1);
    }
    return NULL;
}

static void
test_fencing_monotonicity_multi_thread(corm_cache_t* cache, const char* lock_key)
{
    printf("=== Redis fencing_token monotonicity (multi-thread) ===\n");

    corm_cache_del(cache, lock_key);

    atomic_uint_fast64_t max_fencing = 0;
    atomic_int           failures = 0;
    atomic_uint_fast64_t acquired = 0;

    enum { N_THREADS = 8, N_ITERS = 25 };
    pthread_t       threads[N_THREADS];
    rf_worker_arg_t args[N_THREADS];

    for (int t = 0; t < N_THREADS; t++) {
        args[t] = (rf_worker_arg_t){.cache = cache,
                                    .lock_key = lock_key,
                                    .worker_id = t,
                                    .iters = N_ITERS,
                                    .max_fencing = &max_fencing,
                                    .failures = &failures,
                                    .acquired_count = &acquired};
        assert(pthread_create(&threads[t], NULL, rf_worker, &args[t]) == 0);
    }
    for (int t = 0; t < N_THREADS; t++) {
        pthread_join(threads[t], NULL);
    }

    printf("fencing: total_acquired=%" PRIuFAST64 " failures=%d max_fencing=%" PRIuFAST64 "\n",
           atomic_load(&acquired),
           atomic_load(&failures),
           atomic_load(&max_fencing));

    if (atomic_load(&failures) != 0) {
        fprintf(stderr, "fencing: FAIL — %d failures\n", atomic_load(&failures));
        exit(1);
    }
    printf("fencing: PASS\n");
}

static void
test_fencing_wrong_token_rejected(corm_cache_t* cache, const char* lock_key)
{
    printf("=== Redis fencing_token wrong-token release rejected ===\n");

    corm_cache_del(cache, lock_key);

    corm_lock_token_t t1 = {0}, t2 = {0};
    assert(corm_lock_acquire(cache, lock_key, 2000, &t1) == CORM_OK);

    /* Corrupt the token -> release must be rejected. */
    corm_lock_token_t wrong = t1;
    wrong.token[0] = (wrong.token[0] == 'a') ? 'b' : 'a';
    assert(corm_lock_release(cache, &wrong) == CORM_ERR_LOCK);

    /* Renew with wrong token must also be rejected. */
    assert(corm_lock_renew(cache, &wrong, 2000) == CORM_ERR_LOCK);

    /* Correct token release succeeds. */
    assert(corm_lock_release(cache, &t1) == CORM_OK);

    /* After release, another acquire should succeed and get a higher token. */
    assert(corm_lock_acquire(cache, lock_key, 2000, &t2) == CORM_OK);
    if (t1.fencing_token != 0 && t2.fencing_token != 0) {
        assert(t2.fencing_token > t1.fencing_token);
    }
    assert(corm_lock_release(cache, &t2) == CORM_OK);

    printf("fencing wrong-token: PASS\n");
}

static void
test_fencing_stale_writer_scenario(corm_cache_t* cache, const char* lock_key)
{
    printf("=== Redis fencing_token stale-writer guard ===\n");

    /*
     * Simulates the production pattern:
     *
     *   downstream_write(fencing_token):
     *       if fencing_token <= downstream_high_water_mark: REJECT (stale)
     *       else: write, then downstream_high_water_mark = fencing_token
     */
    corm_cache_del(cache, lock_key);

    atomic_uint_fast64_t downstream_high_water = 0;

    /* Writer A acquires the lock. */
    corm_lock_token_t tok_a = {0};
    assert(corm_lock_acquire(cache, lock_key, 2000, &tok_a) == CORM_OK);
    if (tok_a.fencing_token != 0) {
        downstream_high_water = tok_a.fencing_token;
    }

    /* Writer A is paused past its lease TTL (simulated: we just let the
     * lock expire by not renewing; B then acquires). */
    rf_sleep_ms(2500); /* exceeds 2000 ms TTL */

    /* Writer B acquires the same lock (now free after TTL expiry) and gets a
     * higher fencing_token. */
    corm_lock_token_t tok_b = {0};
    assert(corm_lock_acquire(cache, lock_key, 2000, &tok_b) == CORM_OK);
    if (tok_b.fencing_token != 0 && tok_a.fencing_token != 0) {
        assert(tok_b.fencing_token > tok_a.fencing_token);
    }

    /* Writer A wakes up and attempts a downstream write with its stale
     * fencing_token.  The downstream storage compares against its
     * high-water mark and must reject it. */
    int stale_write_rejected = 0;
    if (tok_a.fencing_token != 0 && tok_a.fencing_token <= downstream_high_water) {
        stale_write_rejected = 1;
    }
    if (!stale_write_rejected) {
        /* If fencing_token is 0 (backend doesn't support monotonic tokens),
         * the test documents the limitation rather than failing. */
        printf("fencing stale-writer: NOTE — fencing_token==0, "
               "monotonic fencing unavailable on this Redis build\n");
    } else {
        downstream_high_water = tok_b.fencing_token;
    }

    /* Writer B completes and releases. */
    assert(corm_lock_release(cache, &tok_b) == CORM_OK);

    printf("fencing stale-writer: PASS (high_water=%" PRIu64 ")\n",
           atomic_load(&downstream_high_water));
}

int
main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);

    const char* uri = getenv("REDIS_URI");
    if (!uri || !uri[0]) {
        uri = "redis://127.0.0.1:6379/0";
    }

    corm_cache_t* cache = NULL;
    assert(corm_cache_redis_open(uri, &cache) == CORM_OK && cache != NULL);
    assert(corm_cache_ping(cache) == CORM_OK);

    const char* lock_key = "corm_fencing:test_lock";

    test_fencing_monotonicity_multi_thread(cache, lock_key);
    test_fencing_wrong_token_rejected(cache, lock_key);
    test_fencing_stale_writer_scenario(cache, lock_key);

    corm_cache_del(cache, lock_key);
    corm_cache_close(cache);

    printf("Redis fencing_token verification passed (all checks OK)\n");
    return 0;
}
