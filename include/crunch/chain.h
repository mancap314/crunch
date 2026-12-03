#ifndef CRUNCH_CHAIN_H
#define CRUNCH_CHAIN_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CR_CHAIN_MAGIC 0x43524348u /* 'CRCH' */
#define CR_CHAIN_MAX_TYPES 16u

typedef enum CrChainTypeId {
    CR_CHAIN_TYPE_DF = 1
} CrChainTypeId;

/*
 * Intrusive header embedded as the first member of every chainable object.
 * Implements google/iso-c-chaining semantics:
 *   - refs == 0: intermediate temporary auto-freed by downstream links
 *   - refs >  0: retained via ->save(), freed via cr_chain_release()
 *   - _Thread_local intrusive doubly-linked stack for O(1) bind/self/pop
 */
typedef struct CrChainHeader {
    uint32_t magic;
    uint32_t type_id;
    int32_t refs;
    uint8_t on_stack;
    struct CrChainHeader *prev_self;
    struct CrChainHeader *next_self;
    void (*destroy)(struct CrChainHeader *self);
} CrChainHeader;

void cr_chain_init(CrChainHeader *hdr, uint32_t type_id,
                   void (*destroy)(CrChainHeader *self));

/* Pushes or moves obj to the top of the calling thread's self stack. */
void *cr_chain_bind(void *obj, uint32_t type_id);

/* Returns the current top of the calling thread's self stack for type_id. */
void *cr_chain_self(uint32_t type_id);

/* Pops the top element off the calling thread's self stack for type_id. */
void *cr_chain_pop(uint32_t type_id);

/* Unlinks a specific object from the calling thread's self stack if present. */
void cr_chain_unlink(void *obj);

/* Consumes obj if it is an unowned temporary (refs == 0). */
void cr_chain_consume_temp(void *obj);

/* Increments refcount so obj survives chain consumption (->save()). */
void *cr_chain_retain(void *obj);

/* Decrements refcount and destroys obj if refs reaches 0. */
void cr_chain_release(void *obj);

#if defined(__GNUC__) || defined(__clang__)
#define CR_SCOPED(cleanup_fn) __attribute__((cleanup(cleanup_fn)))
#else
#define CR_SCOPED(cleanup_fn)
#endif

#ifdef __cplusplus
}
#endif

#endif /* CRUNCH_CHAIN_H */
