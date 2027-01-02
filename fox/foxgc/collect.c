#define _POSIX_C_SOURCE 199309L
#include "collect.h"
#include <string.h>
#include <time.h>

void mark_roots(Heap *heap, MarkStack *stack, const RootRange *ranges,
                size_t range_count);
void mark_drain(Heap *heap, MarkStack *stack, size_t *out_marked_bytes);

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

void collect(Heap *heap, MarkStack *stack, const RootRange *roots,
             size_t root_count, Stats *out_stats) {
    uint64_t t0 = now_us();
    Stats stats;
    memset(&stats, 0, sizeof(stats));

    stack->len = 0;
    mark_roots(heap, stack, roots, root_count);
    mark_drain(heap, stack, &stats.marked_bytes);

    sweep_regions(heap, &stats);
    sweep_large(heap, &stats);

    stats.pause_us = now_us() - t0;
    if (out_stats)
        *out_stats = stats;
}
