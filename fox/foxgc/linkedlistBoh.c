#include <gc/gc.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef struct Node {
    int64_t val;
    struct Node *next;
} Node;

static inline uint64_t next_rand(uint64_t *state) {
    uint64_t x = *state;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    *state = x;
    return x * 0x2545F4914F6CDD1DULL;
}

static Node *alloc_node(int64_t val, Node *next) {
    Node *n = (Node *)GC_MALLOC(sizeof(Node));
    if (!n) {
        fprintf(stderr, "GC_MALLOC failed\n");
        exit(1);
    }
    n->val = val;
    n->next = next;
    return n;
}

int main(void) {
    GC_INIT();

    const uint64_t total_ops = 1399999ULL;
    uint64_t rng = 0x9E3779B97F4A7C15ULL;

    Node *head = NULL;
    uint64_t count = 0;
    uint64_t removed = 0;

    for (uint64_t i = 0; i < total_ops; i++) {
        uint64_t r = next_rand(&rng);
        if (head == NULL || (r % 100ULL) < 57ULL) {
            head = alloc_node((int64_t)(r & 0x7FFFFFFFULL), head);
            count++;
        } else {
            Node *cur = head;
            Node *prev = NULL;
            size_t steps = (size_t)((r >> 8) & 15ULL);
            for (size_t s = 0; s < steps && cur && cur->next; s++) {
                prev = cur;
                cur = cur->next;
            }
            if (cur) {
                if (prev) {
                    prev->next = cur->next;
                } else {
                    head = cur->next;
                }
                count--;
                removed++;
            }
        }
    }

    uint64_t sum = 0;
    uint64_t actual_count = 0;
    for (Node *cur = head; cur != NULL; cur = cur->next) {
        sum += (uint64_t)cur->val;
        actual_count++;
    }

    printf("count=%llu removed=%llu sum=%llu\n",
           (unsigned long long)actual_count, (unsigned long long)removed,
           (unsigned long long)sum);
    (void)count;

    return 0;
}
