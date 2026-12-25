#ifndef MARK_H
#define MARK_H

#include "types.h"
#include <stddef.h>

void mark_stack_init(MarkStack *s, size_t initial_cap);
void mark_stack_free(MarkStack *s);
void mark_roots(Heap *heap, MarkStack *stack, const RootRange *ranges,
                size_t range_count);
void mark_drain(Heap *heap, MarkStack *stack, size_t *out_marked_bytes);

#endif
