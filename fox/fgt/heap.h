#ifndef HEAP_H
#define HEAP_H

#include "types.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifndef SIZE_CLASS_COUNT
#define SIZE_CLASS_COUNT 64
#endif

typedef struct Span Span;

typedef struct SpanEntry {
    const uint8_t *base;
    Span *span;
} SpanEntry;

typedef struct Heap {
    Span *spans;
    void *large_head;
    const TypeDesc *types;
    uint16_t type_count;
    Span *size_cache[SIZE_CLASS_COUNT];
    uint64_t alloc_bump;
    uint64_t alloc_free;
    uint64_t alloc_span_new;
    SpanEntry *span_tab;
    size_t span_cap;
    size_t span_count;
    const uint8_t *min_addr;
    const uint8_t *max_addr;
} Heap;

size_t large_total_bytes(void *payload);

void heap_init(Heap *heap, const TypeDesc *types, uint16_t type_count);
void heap_shutdown(Heap *heap);

void *heap_alloc(Heap *heap, uint16_t type_id, uint32_t size, uint16_t flags);

bool heap_contains(const Heap *heap, const void *ptr);
const TypeDesc *heap_type(const Heap *heap, uint16_t type_id);

Header *large_header(void *payload);

Span *heap_first_span(Heap *heap);
Span *span_next(Span *span);
void *span_base(Span *span);
size_t span_capacity(Span *span);
uint32_t span_slot_size(Span *span);
void span_recycle_slot(Span *span, Header *hdr);
void span_clear_free_list(Span *span);

void *heap_first_large(Heap *heap);
void *large_next(void *payload);
void heap_free_large(Heap *heap, void *payload);

#endif
