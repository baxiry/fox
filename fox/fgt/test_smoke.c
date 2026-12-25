#include "collect.h"
#include "heap.h"
#include "mark.h"
#include "sweep.h"
#include "types.h"
#include <stdint.h>
#include <stdio.h>

typedef struct Node {
    struct Node *next;
    uint64_t value;
} Node;

enum { TYPE_NODE = 0, TYPE_BLOB = 1 };

static const uint32_t node_ptrs[] = {offsetof(Node, next)};

static const TypeDesc g_types[] = {[TYPE_NODE] = {.name = "Node",
                                                  .instance_size = sizeof(Node),
                                                  .ptr_offsets = node_ptrs,
                                                  .ptr_count = 1,
                                                  .trace = NULL},
                                   [TYPE_BLOB] = {.name = "Blob",
                                                  .instance_size = 0,
                                                  .ptr_offsets = NULL,
                                                  .ptr_count = 0,
                                                  .trace = NULL}};

int main(void) {
    Heap heap;
    heap_init(&heap, g_types, 2);

    MarkStack stack;
    mark_stack_init(&stack, 256);

    /* 1. سلسلة حية مرتبطة بالجذر */
    Node *head = NULL;
    for (uint64_t i = 0; i < 16; i++) {
        Node *n = (Node *)heap_alloc(&heap, TYPE_NODE, sizeof(Node), 0);
        n->value = i;
        n->next = head;
        head = n;
    }

    /* 2. عقد ميتة خارج الجذور */
    for (int i = 0; i < 100; i++) {
        Node *dead = (Node *)heap_alloc(&heap, TYPE_NODE, sizeof(Node), 0);
        dead->value = 999999ULL;
        dead->next = NULL;
    }

    /* 3. كائن كبير ميت لاختبار sweep_large */
    (void)heap_alloc(&heap, TYPE_BLOB, 32u * 1024u, 0);

    RootRange roots[1] = {{.slots = (void **)&head, .count = 1}};

    Stats s1 = {0};
    collect(&heap, &stack, roots, 1, &s1);
    printf(
        "collect #1: pause=%llu us marked=%zu swept=%zu live=%zu freed=%zu\n",
        (unsigned long long)s1.pause_us, s1.marked_bytes, s1.swept_bytes,
        s1.live_objects, s1.freed_objects);

    /* تحقق من سلامة السلسلة الحية بعد الجمع */
    size_t count = 0;
    uint64_t expected = 15;
    for (Node *cur = head; cur; cur = cur->next) {
        if (cur->value != expected) {
            fprintf(stderr, "corrupt live node: got %llu expected %llu\n",
                    (unsigned long long)cur->value,
                    (unsigned long long)expected);
            return 1;
        }
        expected--;
        count++;
    }
    if (count != 16) {
        fprintf(stderr, "unexpected live count: %zu\n", count);
        return 1;
    }

    /* 4. تخصيص جديد بعد التنظيف ثم دورة ثانية */
    Node *extra = (Node *)heap_alloc(&heap, TYPE_NODE, sizeof(Node), 0);
    extra->value = 777;
    extra->next = NULL;

    void *root_slots[2] = {head, extra};
    RootRange roots2[1] = {{.slots = root_slots, .count = 2}};

    Stats s2 = {0};
    collect(&heap, &stack, roots2, 1, &s2);
    printf(
        "collect #2: pause=%llu us marked=%zu swept=%zu live=%zu freed=%zu\n",
        (unsigned long long)s2.pause_us, s2.marked_bytes, s2.swept_bytes,
        s2.live_objects, s2.freed_objects);

    mark_stack_free(&stack);
    heap_shutdown(&heap);
    puts("OK");
    return 0;
}
