#include "types.h"
#include <stdlib.h>

typedef struct VisitCtx {
    Heap *heap;
    MarkStack *stack;
} VisitCtx;

static bool stack_push(MarkStack *s, void *payload) {
    if (s->len == s->cap) {
        size_t next_cap = s->cap ? s->cap * 2 : 1024;
        void **next = (void **)realloc(s->items, next_cap * sizeof(void *));
        if (!next)
            return false;
        s->items = next;
        s->cap = next_cap;
    }
    s->items[s->len++] = payload;
    return true;
}

static void visit(void *raw_ctx, void *ptr) {
    VisitCtx *ctx = (VisitCtx *)raw_ctx;
    if (!ptr)
        return;
    if (((uintptr_t)ptr & (sizeof(void *) - 1u)) != 0)
        return;
    if (!heap_contains(ctx->heap, ptr))
        return;

    Header *hdr = obj_header(ptr);
    if (is_marked(hdr))
        return;

    hdr->flags |= FLAG_MARKED;
    (void)stack_push(ctx->stack, ptr);
}

void mark_stack_init(MarkStack *s, size_t initial_cap) {
    s->len = 0;
    s->cap = 0;
    s->items = NULL;
    if (initial_cap > 0) {
        s->items = (void **)malloc(initial_cap * sizeof(void *));
        if (s->items)
            s->cap = initial_cap;
    }
}

void mark_stack_free(MarkStack *s) {
    free(s->items);
    s->items = NULL;
    s->len = s->cap = 0;
}

void mark_roots(Heap *heap, MarkStack *stack, const RootRange *ranges,
                size_t range_count) {
    VisitCtx ctx = {.heap = heap, .stack = stack};
    for (size_t r = 0; r < range_count; r++) {
        for (size_t i = 0; i < ranges[r].count; i++) {
            visit(&ctx, ranges[r].slots[i]);
        }
    }
}

void mark_drain(Heap *heap, MarkStack *stack, size_t *out_marked_bytes) {
    VisitCtx ctx = {.heap = heap, .stack = stack};
    size_t marked_bytes = 0;

    while (stack->len > 0) {
        void *payload = stack->items[--stack->len];
        Header *hdr = obj_header(payload);
        marked_bytes += hdr->size + sizeof(Header);

        const TypeDesc *desc = heap_type(heap, hdr->type_id);
        if (!desc)
            continue;

        if (desc->trace) {
            desc->trace(payload, visit, &ctx);
            continue;
        }

        const uint8_t *base = (const uint8_t *)payload;
        for (uint32_t i = 0; i < desc->ptr_count; i++) {
            void *child = *(void *const *)(base + desc->ptr_offsets[i]);
            visit(&ctx, child);
        }
    }

    if (out_marked_bytes)
        *out_marked_bytes = marked_bytes;
}
