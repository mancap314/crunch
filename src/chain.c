#include "crunch/chain.h"

#include <assert.h>
#include <stddef.h>

static _Thread_local CrChainHeader *g_self_stacks[CR_CHAIN_MAX_TYPES];

static void stack_unlink(uint32_t type_id, CrChainHeader *hdr) {
    if (!hdr->on_stack) return;
    CrChainHeader *prev = hdr->prev_self;
    CrChainHeader *next = hdr->next_self;
    if (prev) prev->next_self = next;
    if (next) next->prev_self = prev;
    if (g_self_stacks[type_id] == hdr) {
        g_self_stacks[type_id] = prev;
    }
    hdr->prev_self = NULL;
    hdr->next_self = NULL;
    hdr->on_stack = 0;
}

static void stack_push_top(uint32_t type_id, CrChainHeader *hdr) {
    if (g_self_stacks[type_id] == hdr) return;
    if (hdr->on_stack) {
        stack_unlink(type_id, hdr);
    }
    CrChainHeader *top = g_self_stacks[type_id];
    hdr->prev_self = top;
    hdr->next_self = NULL;
    if (top) {
        top->next_self = hdr;
    }
    g_self_stacks[type_id] = hdr;
    hdr->on_stack = 1;
}

void cr_chain_init(CrChainHeader *hdr, uint32_t type_id,
                   void (*destroy)(CrChainHeader *self)) {
    assert(hdr != NULL);
    assert(type_id > 0 && type_id < CR_CHAIN_MAX_TYPES);
    hdr->magic = CR_CHAIN_MAGIC;
    hdr->type_id = type_id;
    hdr->refs = 0;
    hdr->on_stack = 0;
    hdr->prev_self = NULL;
    hdr->next_self = NULL;
    hdr->destroy = destroy;
    stack_push_top(type_id, hdr);
}

void *cr_chain_bind(void *obj, uint32_t type_id) {
    if (!obj) return NULL;
    CrChainHeader *hdr = (CrChainHeader *)obj;
    assert(hdr->magic == CR_CHAIN_MAGIC);
    assert(hdr->type_id == type_id);
    stack_push_top(type_id, hdr);
    return obj;
}

void *cr_chain_self(uint32_t type_id) {
    assert(type_id > 0 && type_id < CR_CHAIN_MAX_TYPES);
    CrChainHeader *top = g_self_stacks[type_id];
    assert(top != NULL && top->magic == CR_CHAIN_MAGIC);
    return top;
}

void *cr_chain_pop(uint32_t type_id) {
    assert(type_id > 0 && type_id < CR_CHAIN_MAX_TYPES);
    CrChainHeader *top = g_self_stacks[type_id];
    if (!top) return NULL;
    assert(top->magic == CR_CHAIN_MAGIC);
    stack_unlink(type_id, top);
    return top;
}

void cr_chain_unlink(void *obj) {
    if (!obj) return;
    CrChainHeader *hdr = (CrChainHeader *)obj;
    assert(hdr->magic == CR_CHAIN_MAGIC);
    stack_unlink(hdr->type_id, hdr);
}

void cr_chain_consume_temp(void *obj) {
    if (!obj) return;
    CrChainHeader *hdr = (CrChainHeader *)obj;
    assert(hdr->magic == CR_CHAIN_MAGIC);
    if (hdr->refs == 0) {
        stack_unlink(hdr->type_id, hdr);
        if (hdr->destroy) {
            hdr->destroy(hdr);
        }
    }
}

void *cr_chain_retain(void *obj) {
    if (!obj) return NULL;
    CrChainHeader *hdr = (CrChainHeader *)obj;
    assert(hdr->magic == CR_CHAIN_MAGIC);
    hdr->refs++;
    stack_push_top(hdr->type_id, hdr);
    return obj;
}

void cr_chain_release(void *obj) {
    if (!obj) return;
    CrChainHeader *hdr = (CrChainHeader *)obj;
    assert(hdr->magic == CR_CHAIN_MAGIC);
    if (hdr->refs > 0) {
        hdr->refs--;
    }
    if (hdr->refs == 0) {
        stack_unlink(hdr->type_id, hdr);
        if (hdr->destroy) {
            hdr->destroy(hdr);
        }
    }
}
