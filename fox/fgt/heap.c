#include "heap.h"
#include <stdlib.h>
#include <string.h>

#define SPAN_DATA_BYTES (64u * 1024u)
#define LARGE_THRESHOLD (16u * 1024u)

typedef struct FreeNode {
    struct FreeNode *next;
} FreeNode;

typedef struct LargeNode {
    struct LargeNode *next;
    struct LargeNode *prev;
} LargeNode;

struct Span {
    Span *next;
    uint32_t slot_size;
    size_t capacity;
    size_t bump;
    FreeNode *free_list;
    uint8_t *data;
};

static size_t size_class_idx_from_slot(uint32_t slot) {
    size_t idx = (slot >> 4);
    return (idx < SIZE_CLASS_COUNT) ? idx : (SIZE_CLASS_COUNT - 1);
}

static uint32_t align_up_u32(uint32_t v, uint32_t a) {
    return (v + (a - 1u)) & ~(a - 1u);
}

static uint32_t size_class_for(uint32_t size) {
    uint32_t aligned = align_up_u32(size, (uint32_t)sizeof(void *));
    if (aligned < 16u)
        return 16u;
    uint32_t cls = 16u;
    while (cls < aligned && cls < LARGE_THRESHOLD)
        cls <<= 1;
    return cls;
}

static Span *span_new(uint32_t slot_size) {
    Span *s = (Span *)calloc(1, sizeof(Span));
    if (!s)
        return NULL;
    s->slot_size = slot_size;
    s->capacity = SPAN_DATA_BYTES;
    s->data = (uint8_t *)calloc(1, s->capacity);
    if (!s->data) {
        free(s);
        return NULL;
    }
    return s;
}

void heap_init(Heap *heap, const TypeDesc *types, uint16_t type_count) {
    memset(heap, 0, sizeof(*heap));
    heap->types = types;
    heap->type_count = type_count;
}

static const uint8_t *span_align_key(const uint8_t *p) {
    return (const uint8_t *)((uintptr_t)p & ~(uintptr_t)(SPAN_DATA_BYTES - 1u));
}

static size_t span_ptr_hash(const uint8_t *p) {
    uintptr_t x = (uintptr_t)p >> 6; // bit shift for page alignment (64 KB)
    x ^= x >> 16;
    x *= 0x7feb352dU;
    x ^= x >> 15;
    x ^= x >> 13;
    return (size_t)x;
}

static bool span_tab_insert_slot(SpanEntry *tab, size_t cap, size_t *count,
                                 const uint8_t *key, Span *span) {
    size_t mask = cap - 1;
    size_t idx = span_ptr_hash(key) & mask;

    for (size_t step = 0; step < cap; step++) {
        SpanEntry *entry = &tab[idx];
        if (!entry->base) {
            entry->base = key;
            entry->span = span;
            (*count)++;
            return true;
        }
        if (entry->base == key) {
            entry->span = span;
            return true;
        }
        idx = (idx + 1) & mask;
    }
    return false;
}

static bool span_tab_grow(Heap *heap, size_t min_cap) {
    size_t new_cap = heap->span_cap ? heap->span_cap : 256;
    while (new_cap < min_cap) {
        if (new_cap > (SIZE_MAX >> 1))
            return false;
        new_cap <<= 1;
    }

    SpanEntry *tab = (SpanEntry *)calloc(new_cap, sizeof(SpanEntry));
    if (!tab)
        return false;

    size_t new_count = 0;
    for (size_t i = 0; i < heap->span_cap; i++) {
        const SpanEntry *old = &heap->span_tab[i];
        if (old->base && old->span) {
            if (!span_tab_insert_slot(tab, new_cap, &new_count, old->base,
                                      old->span)) {
                free(tab);
                return false;
            }
        }
    }

    free(heap->span_tab);
    heap->span_tab = tab;
    heap->span_cap = new_cap;
    heap->span_count = new_count;
    return true;
}

static bool span_tab_insert(Heap *heap, const uint8_t *base, Span *span) {
    if (!heap || !base || !span)
        return false;

    const uint8_t *key = span_align_key(base);

    /* الحفاظ على معامل تحميل <= 70% لتقليل التصادمات في الفحص المفتوح */
    if (heap->span_cap == 0 ||
        (heap->span_count + 1) * 10 > heap->span_cap * 7) {
        size_t target = heap->span_cap ? heap->span_cap * 2 : 256;
        if (!span_tab_grow(heap, target))
            return false;
    }

    return span_tab_insert_slot(heap->span_tab, heap->span_cap,
                                &heap->span_count, key, span);
}

static Span *span_tab_find_containing(const Heap *heap, const uint8_t *p) {
    if (!heap || !p || !heap->span_tab || heap->span_cap == 0)
        return NULL;

    const uint8_t *key = span_align_key(p);
    size_t mask = heap->span_cap - 1;
    size_t idx = span_ptr_hash(key) & mask;

    for (size_t step = 0; step < heap->span_cap; step++) {
        const SpanEntry *entry = &heap->span_tab[idx];
        if (!entry->base)
            return NULL;

        if (entry->base == key && entry->span) {
            Span *s = entry->span;
            const uint8_t *start = s->data + sizeof(Header);
            const uint8_t *end = s->data + s->capacity;
            if (p >= start && p < end)
                return s;
            return NULL;
        }

        idx = (idx + 1) & mask;
    }

    return NULL;
}

size_t large_total_bytes(void *payload) {
    LargeNode *l = ((LargeNode *)payload) - 1;
    Header *hdr = ((Header *)l) - 1;
    return sizeof(Header) + sizeof(LargeNode) + (size_t)hdr->size;
}

static void *alloc_large(Heap *heap, uint16_t type_id, uint32_t size,
                         uint16_t flags) {
    size_t total = sizeof(Header) + sizeof(LargeNode) + (size_t)size;
    Header *hdr = (Header *)calloc(1, total);
    if (!hdr)
        return NULL;

    hdr->size = size;
    hdr->flags = (uint16_t)(flags | FLAG_LARGE);
    hdr->type_id = type_id;

    LargeNode *node = (LargeNode *)(hdr + 1);
    node->prev = NULL;
    node->next = (LargeNode *)heap->large_head;
    if (heap->large_head)
        ((LargeNode *)heap->large_head)->prev = node;
    heap->large_head = node;

    return (void *)(node + 1);
}

void *heap_alloc(Heap *heap, uint16_t type_id, uint32_t size, uint16_t flags) {
    if (size >= LARGE_THRESHOLD) {
        return alloc_large(heap, type_id, size, flags);
    }

    uint32_t slot = size_class_for(size);
    size_t stride = sizeof(Header) + slot;

    size_t sc = size_class_idx_from_slot(slot);

    Span *span = heap->size_cache[sc];
    if (span && (span->slot_size != slot ||
                 (!span->free_list && span->bump + stride > span->capacity))) {
        span = NULL;
    }

    if (!span) {
        Span *cur = heap->spans;
        while (cur &&
               (cur->slot_size != slot ||
                (!cur->free_list && cur->bump + stride > cur->capacity))) {
            cur = cur->next;
        }
        span = cur;
    }

    if (!span) {
        span = span_new(slot);
        if (!span)
            return NULL;
        heap->alloc_span_new++; //
        span->next = heap->spans;
        heap->spans = span;

        const uint8_t *end = span->data + span->capacity;
        if (!heap->min_addr || span->data < heap->min_addr)
            heap->min_addr = span->data;
        if (!heap->max_addr || end > heap->max_addr)
            heap->max_addr = end;
        (void)span_tab_insert(heap, span->data, span);
    }

    heap->size_cache[sc] = span;
    Header *hdr = NULL;
    if (span->free_list) {
        FreeNode *node = span->free_list;
        span->free_list = node->next;
        hdr = ((Header *)node) - 1;
        heap->alloc_free++;
    } else {
        hdr = (Header *)(span->data + span->bump);
        span->bump += stride;
        heap->alloc_bump++;
    }

    hdr->size = size;
    hdr->flags = flags;
    hdr->type_id = type_id;
    return obj_payload(hdr);
}

bool heap_contains(const Heap *heap, const void *ptr) {
    const uint8_t *p = (const uint8_t *)ptr;
    if (!heap || !p)
        return false;

    if (heap->min_addr && heap->max_addr && p >= heap->min_addr &&
        p < heap->max_addr) {
        if (span_tab_find_containing(heap, p) != NULL)
            return true;

        // fallback: necessary as long as span_new is not aligned to
        // SPAN_DATA_BYTES
        for (const Span *s = heap->spans; s; s = s->next) {
            const uint8_t *start = s->data + sizeof(Header);
            const uint8_t *end = s->data + s->capacity;
            if (p >= start && p < end)
                return true;
        }
    }

    for (const LargeNode *l = (const LargeNode *)heap->large_head; l;
         l = l->next) {
        const Header *hdr = ((const Header *)l) - 1;
        const uint8_t *start = (const uint8_t *)(l + 1);
        const uint8_t *end = start + hdr->size;
        if (p >= start && p < end)
            return true;
    }

    return false;
}
const TypeDesc *heap_type(const Heap *heap, uint16_t type_id) {
    if (!heap->types || type_id >= heap->type_count)
        return NULL;
    return &heap->types[type_id];
}

Span *heap_first_span(Heap *heap) { return heap->spans; }
Span *span_next(Span *span) { return span ? span->next : NULL; }
void *span_base(Span *span) { return span->data; }
size_t span_capacity(Span *span) { return span->bump; }
uint32_t span_slot_size(Span *span) { return span->slot_size; }

void span_clear_free_list(Span *span) { span->free_list = NULL; }

void span_recycle_slot(Span *span, Header *hdr) {
    hdr->size = 0;
    hdr->flags = 0;
    FreeNode *node = (FreeNode *)obj_payload(hdr);
    node->next = span->free_list;
    span->free_list = node;
}

Header *large_header(void *payload) {
    LargeNode *l = ((LargeNode *)payload) - 1;
    return ((Header *)l) - 1;
}

void *heap_first_large(Heap *heap) {
    LargeNode *l = (LargeNode *)heap->large_head;
    return l ? (void *)(l + 1) : NULL;
}

void *large_next(void *payload) {
    LargeNode *l = ((LargeNode *)payload) - 1;
    return l->next ? (void *)(l->next + 1) : NULL;
}

void heap_free_large(Heap *heap, void *payload) {
    LargeNode *l = ((LargeNode *)payload) - 1;
    if (l->prev)
        l->prev->next = l->next;
    else
        heap->large_head = l->next;
    if (l->next)
        l->next->prev = l->prev;
    Header *hdr = ((Header *)l) - 1;
    free(hdr);
}

void heap_shutdown(Heap *heap) {
    Span *s = heap->spans;
    while (s) {
        Span *next = s->next;
        free(s->data);
        free(s);
        s = next;
    }

    LargeNode *l = (LargeNode *)heap->large_head;
    while (l) {
        LargeNode *next = l->next;
        Header *hdr = ((Header *)l) - 1;
        free(hdr);
        l = next;
    }

    free(heap->span_tab);
    memset(heap, 0, sizeof(*heap));
}
