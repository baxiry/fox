#define _POSIX_C_SOURCE 199309L
#include "../collect.h"
#include "../heap.h"
#include "../mark.h"
#include "../sweep.h"
#include "../types.h"
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct Node {
    struct Node *next;
    struct Node *alt;
    uint64_t value;
} Node;

typedef struct MidNode {
    struct MidNode *next;
    void *child;
    uint64_t tag;
} MidNode;

typedef struct BigNode {
    void *links[4];
    uint64_t pad[28];
} BigNode;

enum { TYPE_NODE = 0, TYPE_MID = 1, TYPE_BIG = 2 };

static const uint32_t node_ptrs[] = {
    offsetof(Node, next),
    offsetof(Node, alt),
};

static const TypeDesc g_types[] = {
    {
        .name = "Node",
        .instance_size = sizeof(Node),
        .ptr_offsets = node_ptrs,
        .ptr_count = 2,
        .trace = NULL,
    },
};

static Node *alloc_node(Heap *heap, uint64_t val) {
    Node *n = (Node *)heap_alloc(heap, TYPE_NODE, sizeof(Node), 0);
    assert(n != NULL);
    n->next = NULL;
    n->alt = NULL;
    n->value = val;
    return n;
}

static void mid_trace(void *payload, void (*visit)(void *ctx, void *obj),
                      void *ctx) {
    MidNode *m = (MidNode *)payload;
    if (m->next)
        visit(ctx, m->next);
    if (m->child)
        visit(ctx, m->child);
}

static void big_trace(void *payload, void (*visit)(void *ctx, void *obj),
                      void *ctx) {
    BigNode *b = (BigNode *)payload;
    for (size_t i = 0; i < 4; i++) {
        if (b->links[i])
            visit(ctx, b->links[i]);
    }
}

/* 1. اختبار الدورات الحلقية (ثنائية وذاتية) */
static void test_cycles(void) {
    Heap heap;
    heap_init(&heap, g_types, 1);

    MarkStack stack;
    mark_stack_init(&stack, 8);

    Node *a = alloc_node(&heap, 1);
    Node *b = alloc_node(&heap, 2);
    Node *c = alloc_node(&heap, 3);
    a->next = b;
    b->next = a;
    a->alt = c;
    c->next = c;

    Node *d1 = alloc_node(&heap, 99);
    Node *d2 = alloc_node(&heap, 100);
    d1->next = d2;
    d2->next = d1;

    Node *root = a;
    RootRange roots[1] = {{.slots = (void **)&root, .count = 1}};
    Stats st = {0};
    collect(&heap, &stack, roots, 1, &st);

    assert(st.live_objects == 3);
    assert(st.freed_objects == 2);
    assert(a->value == 1 && b->value == 2 && c->value == 3);

    root = NULL;
    st = (Stats){0};
    collect(&heap, &stack, roots, 1, &st);

    assert(st.live_objects == 0);
    assert(st.freed_objects == 3);

    mark_stack_free(&stack);
    heap_shutdown(&heap);
    printf("[PASS] test_cycles\n");
}

/* 2. اختبار إجهاد MarkStack بسعة صغيرة ورسم متشابك */
static void test_markstack_stress(void) {
    Heap heap;
    heap_init(&heap, g_types, 1);

    MarkStack stack;
    mark_stack_init(&stack, 4);

    const size_t N = 2000;
    Node *prev = NULL;
    Node *first = NULL;
    for (size_t i = 0; i < N; i++) {
        Node *n = alloc_node(&heap, i + 1);
        if (!first)
            first = n;
        n->next = prev;
        n->alt = first;
        prev = n;
    }
    first->next = prev;

    for (size_t i = 0; i < 500; i++) {
        (void)alloc_node(&heap, 0xdeadULL);
    }

    Node *root = prev;
    RootRange roots[1] = {{.slots = (void **)&root, .count = 1}};
    Stats st = {0};
    collect(&heap, &stack, roots, 1, &st);

    assert(st.live_objects == N);
    assert(st.freed_objects == 500);

    Node *cur = root;
    for (size_t i = 0; i < N; i++) {
        assert(cur != NULL);
        assert(cur->value == N - i);
        cur = cur->next;
    }

    root = NULL;
    st = (Stats){0};
    collect(&heap, &stack, roots, 1, &st);
    assert(st.live_objects == 0);
    assert(st.freed_objects == N);

    mark_stack_free(&stack);
    heap_shutdown(&heap);
    printf("[PASS] test_markstack_stress (N=%zu)\n", N);
}

/* 3. اختبار الجذور الفارغة والمتغيرة وtrace المخصص */
static void test_roots_and_custom_trace(void) {
    const TypeDesc types[] = {
        {
            .name = "Node",
            .instance_size = sizeof(Node),
            .ptr_offsets = node_ptrs,
            .ptr_count = 2,
            .trace = NULL,
        },
        {
            .name = "MidNode",
            .instance_size = sizeof(MidNode),
            .ptr_offsets = NULL,
            .ptr_count = 0,
            .trace = mid_trace,
        },
        {
            .name = "BigNode",
            .instance_size = sizeof(BigNode),
            .ptr_offsets = NULL,
            .ptr_count = 0,
            .trace = big_trace,
        },
    };

    Heap heap;
    heap_init(&heap, types, 3);

    MarkStack stack;
    mark_stack_init(&stack, 16);

    /* جذور فارغة بالكامل */
    (void)alloc_node(&heap, 11);
    (void)alloc_node(&heap, 22);
    Stats st = {0};
    collect(&heap, &stack, NULL, 0, &st);
    assert(st.live_objects == 0);
    assert(st.freed_objects == 2);

    /* شبكة تعتمد على trace المخصص في MidNode وBigNode */
    Node *leaf = alloc_node(&heap, 77);
    MidNode *mid = (MidNode *)heap_alloc(&heap, TYPE_MID, sizeof(MidNode), 0);
    assert(mid != NULL);
    mid->next = NULL;
    mid->child = leaf;
    mid->tag = 0x101;

    BigNode *big = (BigNode *)heap_alloc(&heap, TYPE_BIG, sizeof(BigNode), 0);
    assert(big != NULL);
    memset(big->links, 0, sizeof(big->links));
    big->links[2] = mid;

    Node *dead_node = alloc_node(&heap, 0xdeadULL);
    (void)dead_node;

    /* جذور متغيرة: فتحة NULL + جذر حي قابل للتبديل */
    void *dyn_slots[2] = {NULL, big};
    RootRange dyn_roots[1] = {{.slots = dyn_slots, .count = 2}};
    st = (Stats){0};
    collect(&heap, &stack, dyn_roots, 1, &st);
    assert(st.live_objects == 3);
    assert(st.freed_objects == 1);
    assert(mid->tag == 0x101 && leaf->value == 77);

    /* استبدال الجذر المتغير بـ NULL */
    dyn_slots[1] = NULL;
    st = (Stats){0};
    collect(&heap, &stack, dyn_roots, 1, &st);
    assert(st.live_objects == 0);
    assert(st.freed_objects == 3);

    mark_stack_free(&stack);
    heap_shutdown(&heap);
    printf("[PASS] test_roots_and_custom_trace\n");
}
/* 4. اختبار إغلاق الكومة وإعادة تهيئتها وتطابق العدادات عبر دورات متتالية */
static void test_shutdown_reinit_and_cycles(void) {
    Heap heap;
    heap_init(&heap, g_types, 1);

    MarkStack stack;
    mark_stack_init(&stack, 16);

    /* جلسة أولى: تخصيص ثم جمع ثم إغلاق نظيف */
    Node *s1_root = alloc_node(&heap, 10);
    s1_root->next = alloc_node(&heap, 20);
    (void)alloc_node(&heap, 30);

    RootRange s1_roots[1] = {{.slots = (void **)&s1_root, .count = 1}};
    Stats st = {0};
    collect(&heap, &stack, s1_roots, 1, &st);
    assert(st.live_objects == 2);
    assert(st.freed_objects == 1);

    heap_shutdown(&heap);

    /* جلسة ثانية: إعادة تهيئة الكومة والتحقق من صفاء الحالة */
    heap_init(&heap, g_types, 1);

    Node *live_arr[12] = {NULL};
    for (size_t i = 0; i < 6; i++) {
        live_arr[i] = alloc_node(&heap, i + 1);
    }
    for (size_t i = 0; i < 4; i++) {
        (void)alloc_node(&heap, 0xeeULL);
    }

    RootRange roots[1] = {{.slots = (void **)live_arr, .count = 12}};

    /* دورة 1: 6 أحياء، 4 ميتة */
    st = (Stats){0};
    collect(&heap, &stack, roots, 1, &st);
    assert(st.live_objects == 6);
    assert(st.freed_objects == 4);

    /* دورة 2: إضافة 6 أحياء، إسقاط 3، وضخ 5 ميتة -> 9 أحياء، 3 ميتة */
    for (size_t i = 6; i < 12; i++) {
        live_arr[i] = alloc_node(&heap, i + 1);
    }
    live_arr[0] = NULL;
    live_arr[1] = NULL;
    live_arr[2] = NULL;
    for (size_t i = 0; i < 5; i++) {
        (void)alloc_node(&heap, 0xddULL);
    }

    st = (Stats){0};
    collect(&heap, &stack, roots, 1, &st);
    assert(st.live_objects == 9);
    assert(st.freed_objects == 8);

    /* دورة 3: تصفير جميع الجذور -> 0 أحياء، 9 محررة */
    memset(live_arr, 0, sizeof(live_arr));
    st = (Stats){0};
    collect(&heap, &stack, roots, 1, &st);
    assert(st.live_objects == 0);
    assert(st.freed_objects == 9);

    mark_stack_free(&stack);
    heap_shutdown(&heap);
    printf("[PASS] test_shutdown_reinit_and_cycles\n");
}
int main(void) {
    test_cycles();
    test_markstack_stress();
    test_roots_and_custom_trace();
    test_shutdown_reinit_and_cycles();
    return 0;
}
