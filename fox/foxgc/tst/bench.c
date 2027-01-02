#define _POSIX_C_SOURCE 199309L
#include "../collect.h"
#include "../heap.h"
#include "../mark.h"
#include "../sweep.h"
#include "../types.h"
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

typedef struct Node {
    struct Node *next;
    uint64_t value;
} Node;

typedef struct MidNode {
    struct MidNode *next;
    uint64_t pad[7]; /* ~64 بايت */
} MidNode;

typedef struct BigNode {
    struct BigNode *next;
    uint64_t pad[31]; /* ~256 بايت */
} BigNode;

enum { TYPE_NODE = 0, TYPE_MID = 1, TYPE_BIG = 2 };

static const uint32_t node_ptrs[] = {offsetof(Node, next)};
static const uint32_t mid_ptrs[] = {offsetof(MidNode, next)};
static const uint32_t big_ptrs[] = {offsetof(BigNode, next)};

static const TypeDesc g_types[] = {
    {
        .name = "Node",
        .instance_size = sizeof(Node),
        .ptr_offsets = node_ptrs,
        .ptr_count = 1,
        .trace = NULL,
    },
    {
        .name = "MidNode",
        .instance_size = sizeof(MidNode),
        .ptr_offsets = mid_ptrs,
        .ptr_count = 1,
        .trace = NULL,
    },
    {
        .name = "BigNode",
        .instance_size = sizeof(BigNode),
        .ptr_offsets = big_ptrs,
        .ptr_count = 1,
        .trace = NULL,
    },
};
static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

static Node *alloc_chain(Heap *heap, size_t count, Node *tail, uint64_t seed) {
    Node *cur = tail;
    for (size_t i = 0; i < count; i++) {
        Node *n = (Node *)heap_alloc(heap, TYPE_NODE, sizeof(Node), 0);
        if (!n)
            return cur;
        n->value = seed + i;
        n->next = cur;
        cur = n;
    }
    return cur;
}

static void alloc_dead(Heap *heap, size_t count) {
    for (size_t i = 0; i < count; i++) {
        Node *d = (Node *)heap_alloc(heap, TYPE_NODE, sizeof(Node), 0);
        if (!d)
            return;
        d->value = 0xdeadULL;
        d->next = NULL;
    }
}

static void alloc_mixed_dead(Heap *heap, size_t count) {
    for (size_t i = 0; i < count; i++) {
        uint16_t tid = (uint16_t)(i % 3);
        if (tid == TYPE_NODE) {
            Node *p = (Node *)heap_alloc(heap, TYPE_NODE, sizeof(Node), 0);
            if (!p)
                abort();
            p->next = NULL;
            p->value = 0xdeadULL;
        } else if (tid == TYPE_MID) {
            MidNode *p =
                (MidNode *)heap_alloc(heap, TYPE_MID, sizeof(MidNode), 0);
            if (!p)
                abort();
            p->next = NULL;
            p->pad[0] = 0xdeadULL;
        } else {
            BigNode *p =
                (BigNode *)heap_alloc(heap, TYPE_BIG, sizeof(BigNode), 0);
            if (!p)
                abort();
            p->next = NULL;
            p->pad[0] = 0xdeadULL;
        }
    }
}

static void run_cycle(const char *label, Heap *heap, MarkStack *stack,
                      Node **head, uint64_t live_us, uint64_t dead_us,
                      uint64_t *sum_alloc_us, uint64_t *sum_pause_us) {
    RootRange roots[1] = {{.slots = (void **)head, .count = 1}};
    Stats st = {0};
    collect(heap, stack, roots, 1, &st);

    size_t total = st.marked_bytes + st.swept_bytes;
    double live_ratio = total ? (double)st.marked_bytes / (double)total : 0.0;
    uint64_t alloc_us = live_us + dead_us;

    *sum_alloc_us += alloc_us;
    *sum_pause_us += st.pause_us;

    printf("%-10s alloc=%7llu us (live=%6llu dead=%6llu)  pause=%7llu us  "
           "bump=%6llu free=%6llu spans=%4llu  live_ratio=%.3f  live=%7zu  "
           "freed=%7zu\n",
           label, (unsigned long long)alloc_us, (unsigned long long)live_us,
           (unsigned long long)dead_us, (unsigned long long)st.pause_us,
           (unsigned long long)heap->alloc_bump,
           (unsigned long long)heap->alloc_free,
           (unsigned long long)heap->alloc_span_new, live_ratio,
           st.live_objects, st.freed_objects);

    heap->alloc_bump = 0;
    heap->alloc_free = 0;
    heap->alloc_span_new = 0;
}

int main(void) {
    Heap heap;
    heap_init(&heap, g_types, 3);

    MarkStack stack;
    mark_stack_init(&stack, 4096);

    Node *head = NULL;
    uint64_t sum_alloc_us = 0;
    uint64_t sum_pause_us = 0;
    uint64_t t0, live_us, dead_us;

    /* الدورة 1: 100k حية + 400k ميتة */
    t0 = now_us();
    head = alloc_chain(&heap, 100000, head, 1);
    live_us = now_us() - t0;
    t0 = now_us();
    alloc_dead(&heap, 400000);
    dead_us = now_us() - t0;
    run_cycle("cycle_1", &heap, &stack, &head, live_us, dead_us, &sum_alloc_us,
              &sum_pause_us);

    /* الدورة 2: إضافة 300k حية + 100k ميتة */
    t0 = now_us();
    head = alloc_chain(&heap, 300000, head, 200000);
    live_us = now_us() - t0;
    t0 = now_us();
    alloc_dead(&heap, 100000);
    dead_us = now_us() - t0;
    run_cycle("cycle_2", &heap, &stack, &head, live_us, dead_us, &sum_alloc_us,
              &sum_pause_us);

    /* الدورة 3: قطع نصف السلسلة + 300k ميتة */
    t0 = now_us();
    Node *mid = head;
    for (size_t i = 0; i < 200000 && mid; i++)
        mid = mid->next;
    if (mid)
        mid->next = NULL;
    live_us = now_us() - t0;
    t0 = now_us();
    alloc_dead(&heap, 300000);
    dead_us = now_us() - t0;
    run_cycle("cycle_3", &heap, &stack, &head, live_us, dead_us, &sum_alloc_us,
              &sum_pause_us);

    /* الدورة 4: تعدد الأحجام (16B / 64B / 256B) — 300k كائن ميت مختلط */
    t0 = now_us();
    alloc_mixed_dead(&heap, 300000);
    dead_us = now_us() - t0;
    live_us = 0;
    run_cycle("cycle_4", &heap, &stack, &head, live_us, dead_us, &sum_alloc_us,
              &sum_pause_us);

    printf("TOTAL      alloc=%7llu us  pause=%7llu us\n",
           (unsigned long long)sum_alloc_us, (unsigned long long)sum_pause_us);

    mark_stack_free(&stack);
    heap_shutdown(&heap);
    return 0;
}
