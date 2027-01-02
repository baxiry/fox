#include "gt.h"
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

typedef struct Node {
    struct Node *next;
    int64_t value;
    int64_t tag;
} Node;

static const uint64_t NODE_PTR_MASK[1] = {0x1u};

static const GcTypeDesc TYPE_NODE = {.obj_size = (uint32_t)sizeof(Node),
                                     .slot_size = (uint32_t)sizeof(Node),
                                     .num_words = (uint32_t)(sizeof(Node) / 8u),
                                     .ptr_words = NODE_PTR_MASK};

static inline Node *make_node(int64_t value, int64_t tag, Node *next) {
    Node *n = (Node *)gc_alloc(sizeof(Node), &TYPE_NODE);
    if (n == NULL) {
        return NULL;
    }
    n->next = next;
    n->value = value;
    n->tag = tag;
    return n;
}

static Node *insert_front(Node *head, int64_t val, int64_t tag) {
    Node *n = make_node(val, tag, head);
    return (n != NULL) ? n : head;
}

static Node *insert_at(Node *head, int64_t index, int64_t val, int64_t tag) {
    if (head == NULL || index <= 0) {
        return insert_front(head, val, tag);
    }

    Node *cur = head;
    int64_t steps = index - 1;
    for (int64_t i = 0; i < steps && cur->next != NULL; i++) {
        cur = cur->next;
    }

    Node *n = make_node(val, tag, cur->next);
    if (n != NULL) {
        cur->next = n;
    }
    return head;
}

// Walk from head to tail: drop 1 node, keep 2, repeat across the full list
static void delete_one_keep_two(Node **head_ref, int64_t *removed_count,
                                int64_t *live_len) {
    if (head_ref == NULL || *head_ref == NULL) {
        return;
    }

    int64_t dropped = 0;
    int64_t cur_live = *live_len;

    // Drop the initial head node
    Node *head = *head_ref;
    Node *cur = head->next;
    *head_ref = cur;
    dropped++;
    if (cur_live > 0) {
        cur_live--;
    }

    Node *prev = NULL;
    while (cur != NULL) {
        // Keep up to 2 nodes
        if (cur != NULL) {
            prev = cur;
            cur = cur->next;
        }
        if (cur != NULL) {
            prev = cur;
            cur = cur->next;
        }

        // Drop 1 node if available
        if (cur != NULL) {
            Node *next_node = cur->next;
            if (prev != NULL) {
                prev->next = next_node;
            } else {
                *head_ref = next_node;
            }
            cur = next_node;
            dropped++;
            if (cur_live > 0) {
                cur_live--;
            }
        }
    }

    *removed_count += dropped;
    *live_len = cur_live;
}

int main(void) {
    int stack_anchor = 0;
    if (!gc_init(&stack_anchor, 64u * 1024u * 1024u)) {
        return 1;
    }

    const int64_t iterations = 600000;
    const int64_t max_live_len = 4096;

    Node *head = NULL;
    int64_t live_len = 0;
    int64_t removed_count = 0;

    for (int64_t i = 0; i < iterations; i++) {
        head = insert_front(head, i, 1 + (int64_t)(i & 0xff));
        live_len++;

        if ((i % 3) == 0 && live_len > 1) {
            int64_t mid = i % live_len;
            head = insert_at(head, mid, i * 10, 2 + (int64_t)((i >> 2) & 0xff));
            live_len++;
        }

        Node *temp = make_node(i ^ 0x55AA, 9, NULL);
        if (temp == NULL) {
            gc_shutdown();
            return 1;
        }

        if (live_len > max_live_len) {
            delete_one_keep_two(&head, &removed_count, &live_len);
        }
    }

    int64_t count = 0;
    int64_t sum = 0;
    for (Node *cur = head; cur != NULL; cur = cur->next) {
        count++;
        sum += cur->value + cur->tag;
    }

    printf("count=%lld removed=%lld sum=%lld\n", (long long)count,
           (long long)removed_count, (long long)sum);

    return 0;
}
