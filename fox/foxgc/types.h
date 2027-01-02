#ifndef TYPES_H
#define TYPES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { FLAG_MARKED = 1u << 0, FLAG_PINNED = 1u << 1, FLAG_LARGE = 1u << 2 };

typedef struct Header {
    uint32_t size;
    uint16_t flags;
    uint16_t type_id;
} Header;

typedef struct TypeDesc {
    const char *name;
    uint32_t instance_size;
    const uint32_t *ptr_offsets;
    uint32_t ptr_count;
    void (*trace)(void *payload, void (*visit)(void *ctx, void *obj),
                  void *ctx);
} TypeDesc;

typedef struct MarkStack {
    void **items;
    size_t len;
    size_t cap;
} MarkStack;

typedef struct RootRange {
    void **slots;
    size_t count;
} RootRange;

typedef struct Heap Heap;

bool heap_contains(const Heap *heap, const void *ptr);
const TypeDesc *heap_type(const Heap *heap, uint16_t type_id);

static inline Header *obj_header(void *payload) {
    return ((Header *)payload) - 1;
}

static inline void *obj_payload(Header *hdr) { return (void *)(hdr + 1); }

static inline bool is_marked(const Header *hdr) {
    return (hdr->flags & FLAG_MARKED) != 0;
}

#endif
