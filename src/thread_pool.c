#define _POSIX_C_SOURCE 200809L
#include "crunch/thread_pool.h"
#include "crunch/core.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdlib.h>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

typedef struct CrParallelJob {
    CrParallelRangeFn fn;
    void *ctx;
    size_t n_items;
    size_t grain;
    atomic_size_t cursor;
    atomic_size_t active_workers;
    bool in_list;
    struct CrParallelJob *prev;
    struct CrParallelJob *next;
    bool done;
    pthread_mutex_t done_mu;
    pthread_cond_t done_cv;
} CrParallelJob;

typedef struct CrWorkerArg {
    CrThreadPool *pool;
    size_t worker_id;
} CrWorkerArg;

struct CrThreadPool {
    pthread_t *threads;
    CrWorkerArg *worker_args;
    size_t n_workers;

    pthread_mutex_t mu;
    pthread_cond_t work_cv;
    bool shutdown;

    CrParallelJob *head;
    CrParallelJob *tail;
};

static void list_push_back(CrThreadPool *pool, CrParallelJob *job) {
    job->prev = pool->tail;
    job->next = NULL;
    if (pool->tail) {
        pool->tail->next = job;
    } else {
        pool->head = job;
    }
    pool->tail = job;
    job->in_list = true;
}

static void list_unlink(CrThreadPool *pool, CrParallelJob *job) {
    if (!job->in_list) return;
    if (job->prev) {
        job->prev->next = job->next;
    } else {
        pool->head = job->next;
    }
    if (job->next) {
        job->next->prev = job->prev;
    } else {
        pool->tail = job->prev;
    }
    job->prev = NULL;
    job->next = NULL;
    job->in_list = false;
}

static void run_job_chunks(CrParallelJob *job, size_t worker_id) {
    for (;;) {
        size_t start = atomic_fetch_add_explicit(&job->cursor, job->grain,
                                                 memory_order_relaxed);
        if (start >= job->n_items) break;
        size_t end = start + job->grain;
        if (end > job->n_items) end = job->n_items;
        job->fn(start, end, worker_id, job->ctx);
    }
}

static CrParallelJob *pick_available_job(CrThreadPool *pool) {
    for (CrParallelJob *j = pool->head; j != NULL; j = j->next) {
        size_t cur = atomic_load_explicit(&j->cursor, memory_order_relaxed);
        if (cur < j->n_items) {
            return j;
        }
    }
    return NULL;
}

static void *worker_main(void *arg) {
    CrWorkerArg *wa = (CrWorkerArg *)arg;
    CrThreadPool *pool = wa->pool;
    size_t wid = wa->worker_id;

    for (;;) {
        pthread_mutex_lock(&pool->mu);
        CrParallelJob *job = pick_available_job(pool);
        while (!job && !pool->shutdown) {
            pthread_cond_wait(&pool->work_cv, &pool->mu);
            job = pick_available_job(pool);
        }
        if (pool->shutdown && !job) {
            pthread_mutex_unlock(&pool->mu);
            break;
        }
        atomic_fetch_add_explicit(&job->active_workers, 1u,
                                  memory_order_acq_rel);
        pthread_mutex_unlock(&pool->mu);

        run_job_chunks(job, wid);

        if (atomic_fetch_sub_explicit(&job->active_workers, 1u,
                                      memory_order_acq_rel) == 1u) {
            pthread_mutex_lock(&job->done_mu);
            job->done = true;
            pthread_cond_signal(&job->done_cv);
            pthread_mutex_unlock(&job->done_mu);
        }
    }
    return NULL;
}

static size_t detect_num_cores(void) {
#ifdef _WIN32
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    long n = (long)si.dwNumberOfProcessors;
#else
    long n = sysconf(_SC_NPROCESSORS_ONLN);
#endif
    if (n <= 1) return 1u;
    if (n > 64) return 64u;
    return (size_t)n;
}

CrThreadPool *cr_pool_create(size_t n_threads) {
    if (n_threads == 0) {
        n_threads = detect_num_cores();
    }
    CrThreadPool *pool = (CrThreadPool *)calloc(1, sizeof(CrThreadPool));
    if (!pool) return NULL;

    pool->n_workers = n_threads > 1u ? (n_threads - 1u) : 0u;
    pthread_mutex_init(&pool->mu, NULL);
    pthread_cond_init(&pool->work_cv, NULL);

    if (pool->n_workers > 0) {
        pool->threads =
            (pthread_t *)calloc(pool->n_workers, sizeof(pthread_t));
        pool->worker_args =
            (CrWorkerArg *)calloc(pool->n_workers, sizeof(CrWorkerArg));
        if (!pool->threads || !pool->worker_args) {
            free(pool->threads);
            free(pool->worker_args);
            pthread_cond_destroy(&pool->work_cv);
            pthread_mutex_destroy(&pool->mu);
            free(pool);
            return NULL;
        }
        for (size_t i = 0; i < pool->n_workers; i++) {
            pool->worker_args[i].pool = pool;
            pool->worker_args[i].worker_id = i + 1u;
            pthread_create(&pool->threads[i], NULL, worker_main,
                           &pool->worker_args[i]);
        }
    }
    return pool;
}

void cr_pool_destroy(CrThreadPool *pool) {
    if (!pool) return;
    pthread_mutex_lock(&pool->mu);
    pool->shutdown = true;
    pthread_cond_broadcast(&pool->work_cv);
    pthread_mutex_unlock(&pool->mu);

    for (size_t i = 0; i < pool->n_workers; i++) {
        pthread_join(pool->threads[i], NULL);
    }
    free(pool->threads);
    free(pool->worker_args);
    pthread_cond_destroy(&pool->work_cv);
    pthread_mutex_destroy(&pool->mu);
    free(pool);
}

static pthread_once_t g_pool_once = PTHREAD_ONCE_INIT;
static CrThreadPool *g_global_pool = NULL;

static void destroy_global_pool(void) {
    cr_pool_destroy(g_global_pool);
    g_global_pool = NULL;
}

static void init_global_pool(void) {
    g_global_pool = cr_pool_create(0);
    atexit(destroy_global_pool);
}

CrThreadPool *cr_pool_global(void) {
    pthread_once(&g_pool_once, init_global_pool);
    return g_global_pool;
}

size_t cr_pool_num_threads(const CrThreadPool *pool) {
    if (!pool) return 1u;
    return pool->n_workers + 1u;
}

void cr_pool_parallel_for(CrThreadPool *pool, size_t n_items, size_t grain,
                          CrParallelRangeFn fn, void *ctx) {
    if (!fn || n_items == 0) return;
    if (grain == 0) grain = 1024u;

    if (!pool || pool->n_workers == 0 || n_items <= grain) {
        fn(0, n_items, 0, ctx);
        return;
    }

    CrParallelJob job;
    job.fn = fn;
    job.ctx = ctx;
    job.n_items = n_items;
    job.grain = grain;
    atomic_init(&job.cursor, 0u);
    atomic_init(&job.active_workers, 1u);
    job.in_list = false;
    job.prev = NULL;
    job.next = NULL;
    job.done = false;
    pthread_mutex_init(&job.done_mu, NULL);
    pthread_cond_init(&job.done_cv, NULL);

    pthread_mutex_lock(&pool->mu);
    list_push_back(pool, &job);
    pthread_cond_broadcast(&pool->work_cv);
    pthread_mutex_unlock(&pool->mu);

    run_job_chunks(&job, 0);

    pthread_mutex_lock(&pool->mu);
    list_unlink(pool, &job);
    pthread_mutex_unlock(&pool->mu);

    if (atomic_fetch_sub_explicit(&job.active_workers, 1u,
                                  memory_order_acq_rel) > 1u) {
        pthread_mutex_lock(&job.done_mu);
        while (!job.done) {
            pthread_cond_wait(&job.done_cv, &job.done_mu);
        }
        pthread_mutex_unlock(&job.done_mu);
    }

    pthread_cond_destroy(&job.done_cv);
    pthread_mutex_destroy(&job.done_mu);
}
