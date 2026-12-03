#ifndef CRUNCH_CORE_H
#define CRUNCH_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CR_CACHE_LINE 64u
#define CR_SIMD_ALIGN 64u

#if defined(__GNUC__) || defined(__clang__)
#define CR_LIKELY(x) __builtin_expect(!!(x), 1)
#define CR_UNLIKELY(x) __builtin_expect(!!(x), 0)
#define CR_INLINE static inline __attribute__((always_inline))
#else
#define CR_LIKELY(x) (x)
#define CR_UNLIKELY(x) (x)
#define CR_INLINE static inline
#endif

typedef enum CrStatus {
    CR_OK = 0,
    CR_ERR_OOM = 1,
    CR_ERR_INVALID_ARG = 2,
    CR_ERR_NOT_FOUND = 3,
    CR_ERR_TYPE_MISMATCH = 4,
    CR_ERR_IO = 5,
    CR_ERR_INTERNAL = 6
} CrStatus;

typedef struct CrError {
    CrStatus code;
    char message[256];
} CrError;

void cr_error_clear(CrError *err);
void cr_error_set(CrError *err, CrStatus code, const char *fmt, ...);

typedef struct CrCpuFeatures {
    bool sse42;
    bool avx2;
    bool fma;
    bool avx512f;
    bool neon;
} CrCpuFeatures;

/* Detects and caches CPU SIMD capabilities (thread-safe). */
CrCpuFeatures cr_cpu_features(void);

/* 64-byte aligned allocation suitable for AVX2/AVX-512/NEON buffers. */
void *cr_aligned_alloc(size_t alignment, size_t size);
void *cr_aligned_calloc(size_t alignment, size_t count, size_t elem_size);
void cr_aligned_free(void *ptr);

/* Bump-pointer arena allocator for metadata, AST nodes, and string heaps. */
typedef struct CrArenaBlock {
    struct CrArenaBlock *next;
    size_t capacity;
    size_t used;
    uint8_t data[];
} CrArenaBlock;

typedef struct CrArena {
    CrArenaBlock *head;
    size_t default_block_size;
} CrArena;

void cr_arena_init(CrArena *arena, size_t default_block_size);
void *cr_arena_alloc(CrArena *arena, size_t size, size_t align);
char *cr_arena_strdup(CrArena *arena, const char *str, size_t len);
void cr_arena_reset(CrArena *arena);
void cr_arena_splice(CrArena *dst, CrArena *src);
void cr_arena_destroy(CrArena *arena);

#ifdef __cplusplus
}
#endif

#endif /* CRUNCH_CORE_H */
