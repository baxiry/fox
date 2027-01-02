#ifndef SWEEP_H
#define SWEEP_H

#include <stddef.h>
#include <stdint.h>

typedef struct Heap Heap;

typedef struct Stats {
    uint64_t pause_us;
    size_t marked_bytes;
    size_t swept_bytes;
    size_t live_objects;
    size_t freed_objects;
} Stats;

void sweep_regions(Heap *heap, Stats *stats);
void sweep_large(Heap *heap, Stats *stats);

#endif
