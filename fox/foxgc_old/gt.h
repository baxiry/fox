#ifndef GT_H
#define GT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t obj_size;
    uint32_t slot_size;
    uint32_t num_words;
    const uint64_t *ptr_words;
} GcTypeDesc;

bool gc_init(void *stack_anchor, size_t heap_size);
void *gc_alloc(size_t size, const GcTypeDesc *type);
void gc_collect(void *current_stack_bottom);
void gc_shutdown(void);

#endif
