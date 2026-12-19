/*
 * Copyright (C) 2026 kitty-cpu contributors
 *
 * Distributed under terms of the GPL3 license.
 */

#include "cpu_renderer.h"
#include <errno.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <unistd.h>

#define MAX_CPU_WORKERS 16

typedef struct WorkerArg {
    unsigned id;
} WorkerArg;

static struct {
    bool initialized;
    bool shutdown;
    unsigned num_workers; // excludes main thread (main thread participates as worker 0)
    pthread_t threads[MAX_CPU_WORKERS];
    WorkerArg args[MAX_CPU_WORKERS];
    sem_t start_sems[MAX_CPU_WORKERS];
    sem_t done_sem;

    // Current job parameters
    CpuRowWorkFn fn;
    void *ctx;
    unsigned total_rows;
    unsigned active_helpers;
    atomic_uint next_row;
} pool;

static void
sem_wait_nointr(sem_t *s) {
    while (sem_wait(s) == -1 && errno == EINTR) {}
}

static void
execute_stolen_rows(unsigned worker_id) {
    const unsigned total = pool.total_rows;
    CpuRowWorkFn fn = pool.fn;
    void *ctx = pool.ctx;
    // Steal in small batches (2 rows) to minimize atomic contention while balancing irregular rows
    for (;;) {
        unsigned r = atomic_fetch_add_explicit(&pool.next_row, 2u, memory_order_relaxed);
        if (r >= total) break;
        unsigned end = r + 2u;
        if (end > total) end = total;
        fn(r, end, worker_id, ctx);
    }
}

static void *
worker_main(void *arg) {
    WorkerArg *wa = (WorkerArg *)arg;
    const unsigned idx = wa->id; // 1..num_workers
    for (;;) {
        sem_wait_nointr(&pool.start_sems[idx - 1]);
        if (pool.shutdown) break;
        execute_stolen_rows(idx);
        sem_post(&pool.done_sem);
    }
    return NULL;
}

void
cpu_workers_init(int configured_threads) {
    if (pool.initialized) return;
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    if (ncpu < 1) ncpu = 1;

    int total_threads = configured_threads;
    if (total_threads < 0) {
        // auto: use available cores capped at 8 (diminishing returns on terminal row counts)
        total_threads = (int)(ncpu > 8 ? 8 : ncpu);
    }
    if (total_threads <= 1) {
        pool.num_workers = 0;
        pool.initialized = true;
        return;
    }
    unsigned helpers = (unsigned)(total_threads - 1);
    if (helpers > MAX_CPU_WORKERS) helpers = MAX_CPU_WORKERS;

    if (sem_init(&pool.done_sem, 0, 0) != 0) {
        pool.num_workers = 0;
        pool.initialized = true;
        return;
    }

    pool.shutdown = false;
    pool.num_workers = 0;
    for (unsigned i = 0; i < helpers; i++) {
        if (sem_init(&pool.start_sems[i], 0, 0) != 0) break;
        pool.args[i].id = i + 1;
        if (pthread_create(&pool.threads[i], NULL, worker_main, &pool.args[i]) != 0) {
            sem_destroy(&pool.start_sems[i]);
            break;
        }
        pool.num_workers++;
    }
    pool.initialized = true;
}

void
cpu_workers_shutdown(void) {
    if (!pool.initialized) return;
    if (pool.num_workers > 0) {
        pool.shutdown = true;
        for (unsigned i = 0; i < pool.num_workers; i++) {
            sem_post(&pool.start_sems[i]);
        }
        for (unsigned i = 0; i < pool.num_workers; i++) {
            pthread_join(pool.threads[i], NULL);
            sem_destroy(&pool.start_sems[i]);
        }
        sem_destroy(&pool.done_sem);
    }
    pool.num_workers = 0;
    pool.initialized = false;
}

unsigned
cpu_workers_count(void) {
    return pool.num_workers + 1u;
}

void
cpu_workers_run_rows(unsigned num_rows, CpuRowWorkFn fn, void *ctx) {
    if (num_rows == 0) return;
    // Fast inline path for tiny updates (typing, cursor blink, 1-2 line scroll):
    // avoids futex/semaphore wakeup overhead altogether (beating foot's unconditional wake!)
    if (!pool.initialized || pool.num_workers == 0 || num_rows <= 2u) {
        fn(0, num_rows, 0, ctx);
        return;
    }
    unsigned helpers = pool.num_workers;
    if (num_rows < helpers + 1u) helpers = num_rows - 1u;

    pool.fn = fn;
    pool.ctx = ctx;
    pool.total_rows = num_rows;
    pool.active_helpers = helpers;
    atomic_store_explicit(&pool.next_row, 0u, memory_order_release);

    for (unsigned i = 0; i < helpers; i++) {
        sem_post(&pool.start_sems[i]);
    }
    // Main thread participates as worker 0
    execute_stolen_rows(0);
    for (unsigned i = 0; i < helpers; i++) {
        sem_wait_nointr(&pool.done_sem);
    }
}
