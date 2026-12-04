#define _DEFAULT_SOURCE
#include "crunch/core.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <malloc.h>
static inline void *cr_os_aligned_alloc(size_t alignment, size_t size) {
    return _aligned_malloc(size, alignment);
}
static inline void cr_os_aligned_free(void *ptr) {
    _aligned_free(ptr);
}
#else
static inline void *cr_os_aligned_alloc(size_t alignment, size_t size) {
    return aligned_alloc(alignment, size);
}
static inline void cr_os_aligned_free(void *ptr) {
    free(ptr);
}
#endif

#if defined(__linux__) && !defined(__SANITIZE_ADDRESS__)
#include <sys/mman.h>
#endif

#if defined(__x86_64__) || defined(_M_X64)
#include <cpuid.h>
#endif

void cr_error_clear(CrError *err) {
    if (!err) return;
    err->code = CR_OK;
    err->message[0] = '\0';
}

void cr_error_set(CrError *err, CrStatus code, const char *fmt, ...) {
    if (!err) return;
    err->code = code;
    if (!fmt) {
        err->message[0] = '\0';
        return;
    }
    va_list args;
    va_start(args, fmt);
    vsnprintf(err->message, sizeof(err->message), fmt, args);
    va_end(args);
}

static size_t round_up_pow2(size_t val, size_t align) {
    return (val + align - 1u) & ~(align - 1u);
}

CrCpuFeatures cr_cpu_features(void) {
    CrCpuFeatures feat;
    memset(&feat, 0, sizeof(feat));

#if defined(__x86_64__) || defined(_M_X64)
    unsigned int eax = 0, ebx = 0, ecx = 0, edx = 0;
    if (__get_cpuid(1, &eax, &ebx, &ecx, &edx)) {
        feat.sse42 = (ecx & bit_SSE4_2) != 0;
        feat.fma = (ecx & bit_FMA) != 0;
        bool has_osxsave = (ecx & bit_OSXSAVE) != 0;
        bool has_avx = (ecx & bit_AVX) != 0;
        if (has_osxsave && has_avx) {
            unsigned int xcr0_lo = 0, xcr0_hi = 0;
            __asm__ volatile("xgetbv" : "=a"(xcr0_lo), "=d"(xcr0_hi) : "c"(0));
            bool ymm_ok = (xcr0_lo & 0x6u) == 0x6u;
            bool zmm_ok = (xcr0_lo & 0xE6u) == 0xE6u;
            if (__get_cpuid_count(7, 0, &eax, &ebx, &ecx, &edx)) {
                feat.avx2 = ymm_ok && ((ebx & bit_AVX2) != 0);
                feat.avx512f = zmm_ok && ((ebx & bit_AVX512F) != 0);
            }
        }
    }
#elif defined(__aarch64__)
    feat.neon = true;
#endif
    return feat;
}

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define CR_USE_LARGE_CACHE 0
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define CR_USE_LARGE_CACHE 0
#else
#define CR_USE_LARGE_CACHE 1
#endif
#else
#define CR_USE_LARGE_CACHE 1
#endif

#if CR_USE_LARGE_CACHE
#define CR_LARGE_MIN_BYTES (1u << 20)
#define CR_LARGE_CACHE_MAX_BYTES (512ULL << 20)
#define CR_LARGE_FREE_SLOTS 32u
#define CR_LARGE_LIVE_SLOTS 1024u /* power of 2 */

typedef struct CrLargeSlot {
    void *ptr;
    size_t size;
    size_t align;
} CrLargeSlot;

static pthread_mutex_t g_lcache_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t g_lcache_once = PTHREAD_ONCE_INIT;
static CrLargeSlot g_lcache_free[CR_LARGE_FREE_SLOTS];
static size_t g_lcache_free_n = 0;
static size_t g_lcache_free_bytes = 0;
static CrLargeSlot g_lcache_live[CR_LARGE_LIVE_SLOTS];
static size_t g_lcache_live_n = 0;

static void lcache_atexit(void) {
    pthread_mutex_lock(&g_lcache_mu);
    for (size_t i = 0; i < g_lcache_free_n; i++) {
        cr_os_aligned_free(g_lcache_free[i].ptr);
    }
    g_lcache_free_n = 0;
    g_lcache_free_bytes = 0;
    pthread_mutex_unlock(&g_lcache_mu);
}

static void lcache_init_atexit(void) { atexit(lcache_atexit); }

static inline size_t ptr_hash(const void *p) {
    uintptr_t v = (uintptr_t)p >> 6;
    v ^= v >> 17;
    v *= 0xBF58476D1CE4E5B9ULL;
    v ^= v >> 31;
    return (size_t)(v & (CR_LARGE_LIVE_SLOTS - 1u));
}

static void lcache_live_insert(void *ptr, size_t size, size_t align) {
    if (g_lcache_live_n * 2u >= CR_LARGE_LIVE_SLOTS) return;
    size_t idx = ptr_hash(ptr);
    while (g_lcache_live[idx].ptr != NULL) {
        idx = (idx + 1u) & (CR_LARGE_LIVE_SLOTS - 1u);
    }
    g_lcache_live[idx].ptr = ptr;
    g_lcache_live[idx].size = size;
    g_lcache_live[idx].align = align;
    g_lcache_live_n++;
}

static bool lcache_live_remove(void *ptr, size_t *out_size, size_t *out_align) {
    if (g_lcache_live_n == 0) return false;
    size_t idx = ptr_hash(ptr);
    for (size_t probe = 0; probe < CR_LARGE_LIVE_SLOTS; probe++) {
        void *cur = g_lcache_live[idx].ptr;
        if (cur == NULL) return false;
        if (cur == ptr) {
            *out_size = g_lcache_live[idx].size;
            *out_align = g_lcache_live[idx].align;
            /* Robin/backward-shift deletion to preserve open-addressing chains */
            size_t hole = idx;
            size_t nxt = (hole + 1u) & (CR_LARGE_LIVE_SLOTS - 1u);
            while (g_lcache_live[nxt].ptr != NULL) {
                size_t home = ptr_hash(g_lcache_live[nxt].ptr);
                bool wraps = (hole < nxt)
                                 ? (home <= hole || home > nxt)
                                 : (home <= hole && home > nxt);
                if (wraps) {
                    g_lcache_live[hole] = g_lcache_live[nxt];
                    hole = nxt;
                }
                nxt = (nxt + 1u) & (CR_LARGE_LIVE_SLOTS - 1u);
            }
            g_lcache_live[hole].ptr = NULL;
            g_lcache_live_n--;
            return true;
        }
        idx = (idx + 1u) & (CR_LARGE_LIVE_SLOTS - 1u);
    }
    return false;
}
#endif

void *cr_aligned_alloc(size_t alignment, size_t size) {
    if (alignment < sizeof(void *)) alignment = sizeof(void *);
    if (size == 0) size = alignment;
    size_t padded = round_up_pow2(size, alignment);
#if CR_USE_LARGE_CACHE
    if (padded >= CR_LARGE_MIN_BYTES && padded <= CR_LARGE_CACHE_MAX_BYTES) {
        pthread_once(&g_lcache_once, lcache_init_atexit);
        pthread_mutex_lock(&g_lcache_mu);
        size_t best_idx = (size_t)-1;
        size_t best_sz = SIZE_MAX;
        for (size_t i = 0; i < g_lcache_free_n; i++) {
            size_t csz = g_lcache_free[i].size;
            if (csz >= padded && csz <= padded * 2u &&
                g_lcache_free[i].align >= alignment && csz < best_sz) {
                best_sz = csz;
                best_idx = i;
                if (csz == padded) break;
            }
        }
        if (best_idx != (size_t)-1) {
            CrLargeSlot slot = g_lcache_free[best_idx];
            g_lcache_free[best_idx] = g_lcache_free[--g_lcache_free_n];
            g_lcache_free_bytes -= slot.size;
            lcache_live_insert(slot.ptr, slot.size, slot.align);
            pthread_mutex_unlock(&g_lcache_mu);
            return slot.ptr;
        }
        pthread_mutex_unlock(&g_lcache_mu);
        void *p = cr_os_aligned_alloc(alignment, padded);
        if (p) {
            pthread_mutex_lock(&g_lcache_mu);
            lcache_live_insert(p, padded, alignment);
            pthread_mutex_unlock(&g_lcache_mu);
        }
        return p;
    }
#endif
    return cr_os_aligned_alloc(alignment, padded);
}

void *cr_aligned_calloc(size_t alignment, size_t count, size_t elem_size) {
    if (count != 0 && elem_size > SIZE_MAX / count) {
        return NULL;
    }
    size_t total = count * elem_size;
    void *ptr = cr_aligned_alloc(alignment, total);
    if (ptr && total > 0) {
        memset(ptr, 0, total);
    }
    return ptr;
}

void cr_aligned_free(void *ptr) {
    if (!ptr) return;
#if CR_USE_LARGE_CACHE
    pthread_mutex_lock(&g_lcache_mu);
    size_t sz = 0, al = 0;
    if (lcache_live_remove(ptr, &sz, &al)) {
        if (g_lcache_free_n < CR_LARGE_FREE_SLOTS &&
            g_lcache_free_bytes + sz <= CR_LARGE_CACHE_MAX_BYTES) {
            g_lcache_free[g_lcache_free_n++] =
                (CrLargeSlot){.ptr = ptr, .size = sz, .align = al};
            g_lcache_free_bytes += sz;
            pthread_mutex_unlock(&g_lcache_mu);
            return;
        }
        pthread_mutex_unlock(&g_lcache_mu);
        cr_os_aligned_free(ptr);
        return;
    }
    pthread_mutex_unlock(&g_lcache_mu);
#endif
    cr_os_aligned_free(ptr);
}

void cr_arena_init(CrArena *arena, size_t default_block_size) {
    arena->head = NULL;
    arena->default_block_size = default_block_size ? default_block_size : 4096u;
}

static CrArenaBlock *arena_new_block(size_t cap) {
    size_t total = sizeof(CrArenaBlock) + cap;
    CrArenaBlock *blk = (CrArenaBlock *)cr_aligned_alloc(CR_SIMD_ALIGN, total);
    if (!blk) return NULL;
    blk->next = NULL;
    blk->capacity = cap;
    blk->used = 0;
    return blk;
}

void *cr_arena_alloc(CrArena *arena, size_t size, size_t align) {
    if (align < 8u) align = 8u;
    if (size == 0) size = 1u;

    CrArenaBlock *blk = arena->head;
    if (blk) {
        uintptr_t base = (uintptr_t)(blk->data + blk->used);
        uintptr_t aligned = (base + align - 1u) & ~(uintptr_t)(align - 1u);
        size_t offset = (size_t)(aligned - (uintptr_t)blk->data);
        if (offset + size <= blk->capacity) {
            blk->used = offset + size;
            return (void *)aligned;
        }
    }

    size_t needed = size + align;
    size_t cap = arena->default_block_size;
    while (cap < needed) {
        cap *= 2u;
    }
    CrArenaBlock *next_blk = arena_new_block(cap);
    if (!next_blk) return NULL;
    next_blk->next = arena->head;
    arena->head = next_blk;

    uintptr_t base = (uintptr_t)next_blk->data;
    uintptr_t aligned = (base + align - 1u) & ~(uintptr_t)(align - 1u);
    size_t offset = (size_t)(aligned - base);
    next_blk->used = offset + size;
    return (void *)aligned;
}

char *cr_arena_strdup(CrArena *arena, const char *str, size_t len) {
    char *dst = (char *)cr_arena_alloc(arena, len + 1u, 1u);
    if (!dst) return NULL;
    if (len > 0) memcpy(dst, str, len);
    dst[len] = '\0';
    return dst;
}

void cr_arena_reset(CrArena *arena) {
    if (!arena || !arena->head) return;
    CrArenaBlock *keep = arena->head;
    CrArenaBlock *cur = keep->next;
    while (cur) {
        CrArenaBlock *nxt = cur->next;
        cr_aligned_free(cur);
        cur = nxt;
    }
    keep->next = NULL;
    keep->used = 0;
}

void cr_arena_splice(CrArena *dst, CrArena *src) {
    if (!dst || !src || !src->head) return;
    CrArenaBlock *tail = src->head;
    while (tail->next) {
        tail = tail->next;
    }
    tail->next = dst->head;
    dst->head = src->head;
    src->head = NULL;
}

void cr_arena_destroy(CrArena *arena) {
    if (!arena) return;
    CrArenaBlock *cur = arena->head;
    while (cur) {
        CrArenaBlock *nxt = cur->next;
        cr_aligned_free(cur);
        cur = nxt;
    }
    arena->head = NULL;
}
