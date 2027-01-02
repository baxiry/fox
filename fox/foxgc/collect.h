#ifndef COLLECT_H
#define COLLECT_H

#include "heap.h"
#include "sweep.h"
#include "types.h"
#include <stddef.h>

void collect(Heap *heap, MarkStack *stack, const RootRange *roots,
             size_t root_count, Stats *out_stats);

#endif
