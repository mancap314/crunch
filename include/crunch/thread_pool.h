#ifndef CRUNCH_THREAD_POOL_H
#define CRUNCH_THREAD_POOL_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct CrThreadPool CrThreadPool;

typedef void (*CrParallelRangeFn)(size_t start, size_t end, size_t worker_id,
                                  void *ctx);

/* Creates a thread pool with n_threads workers (0 = auto-detect cores). */
CrThreadPool *cr_pool_create(size_t n_threads);
void cr_pool_destroy(CrThreadPool *pool);

/* Returns the process-wide lazy-initialized thread pool. */
CrThreadPool *cr_pool_global(void);
size_t cr_pool_num_threads(const CrThreadPool *pool);

/*
 * Executes fn over [0, n_items) in dynamic work-stealing morsels of size
 * >= grain. The calling thread also participates to avoid idle waiting.
 */
void cr_pool_parallel_for(CrThreadPool *pool, size_t n_items, size_t grain,
                          CrParallelRangeFn fn, void *ctx);

#ifdef __cplusplus
}
#endif

#endif /* CRUNCH_THREAD_POOL_H */
