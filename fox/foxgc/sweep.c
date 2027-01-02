#include "heap.h"
#include "sweep.h"
#include "types.h"

/* دوال داخلية يوفّرها heap.c للتحرك على الشرائح والكائنات الكبيرة */
typedef struct Span Span;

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

void sweep_regions(Heap *heap, Stats *stats) {
    size_t swept_bytes = 0;
    size_t freed_objects = 0;
    size_t live_objects = 0;

    for (Span *span = heap_first_span(heap); span; span = span_next(span)) {
        uint32_t slot_size = span_slot_size(span);
        size_t cap = span_capacity(span);
        uint8_t *cur = (uint8_t *)span_base(span);
        uint8_t *end = cur + cap;

        span_clear_free_list(span);

        while (cur + sizeof(Header) + slot_size <= end) {
            Header *hdr = (Header *)cur;

            /* فتحة غير مخصصة أو مبدوءة بـ 0 */
            if (hdr->size == 0) {
                cur += sizeof(Header) + slot_size;
                continue;
            }

            if (is_marked(hdr)) {
                hdr->flags &= (uint16_t)~FLAG_MARKED;
                live_objects++;
            } else if (!(hdr->flags & FLAG_PINNED)) {
                size_t total = sizeof(Header) + hdr->size;
                swept_bytes += total;
                freed_objects++;
                span_recycle_slot(span, hdr);
            }

            cur += sizeof(Header) + slot_size;
        }
    }

    if (stats) {
        stats->swept_bytes += swept_bytes;
        stats->freed_objects += freed_objects;
        stats->live_objects += live_objects;
    }
}

void sweep_large(Heap *heap, Stats *stats) {
    size_t swept_bytes = 0;
    size_t freed_objects = 0;
    size_t live_objects = 0;

    void *payload = heap_first_large(heap);
    while (payload) {
        void *next = large_next(payload);
        Header *hdr = large_header(payload);

        if (is_marked(hdr)) {
            hdr->flags &= (uint16_t)~FLAG_MARKED;
            live_objects++;
        } else if (!(hdr->flags & FLAG_PINNED)) {
            swept_bytes += large_total_bytes(payload);
            freed_objects++;
            heap_free_large(heap, payload);
        }

        payload = next;
    }
    if (stats) {
        stats->swept_bytes += swept_bytes;
        stats->freed_objects += freed_objects;
        stats->live_objects += live_objects;
    }
}
