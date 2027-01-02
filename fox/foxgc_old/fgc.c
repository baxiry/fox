// TODO(multi-cycle / real-world workloads): Re-test resetting block cursors
// to block start after a GC cycle once we test random insertions/deletions
// across multiple cycles. In narrow/structured benchmarks, keeping the
// cursor advancing avoids wasted slot_skips on nearly-full blocks, whereas
// real graphs/lists with scattered deaths behind the cursor may reclaim
// more holes before allocating new blocks or triggering another GC.

#include "fgc.h"
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

typedef struct GcTypeDesc {
    size_t slot_size;
    size_t num_words;
    const uint64_t *ptr_words;
} GcTypeDesc;

static uint64_t stat_alloc_calls = 0;
static uint64_t stat_slot_skips = 0;
static uint64_t stat_block_switches = 0;
static uint64_t stat_gc_cycles = 0;
static uint64_t stat_traced_objects = 0;

// 0: already zeroed; 1: needs zeroing before reuse
static uint8_t g_block_needs_zero[NUM_BLOCKS];
static uint32_t g_block_free_slots[NUM_BLOCKS];
static uint32_t g_block_live_slots[NUM_BLOCKS];
static uint8_t g_block_scanned_once[NUM_BLOCKS];

static const size_t k_class_sizes[NUM_CLASSES] = {32,  64,   128,  256,
                                                  512, 1024, 2048, 4096};

uint64_t global_current_cycle = 1;
void *fgc_heap_base = NULL;
uintptr_t global_stack_top = 0;
FgcClass fgc_classes[NUM_CLASSES];
uint8_t block_map[NUM_BLOCKS];

uint32_t g_max_allowed_blocks = 10;
uint32_t g_active_blocks_allocated = 1;

bool g_block_contains_live_data[NUM_BLOCKS];

void gc_trigger_collection(void *current_stack_bottom);

static inline uint16_t active_cycle16(void) {
    uint16_t c = (uint16_t)global_current_cycle;
    return (c == 0) ? 1u : c;
}

static void advance_cycle(void) {
    global_current_cycle++;
    if ((uint16_t)global_current_cycle == 0) {
        global_current_cycle++;
    }
}

static void init_block_slot_counters(size_t block_idx, size_t obj_size) {
    g_block_free_slots[block_idx] =
        (obj_size > 0) ? (uint32_t)(BLOCK_SIZE / obj_size) : 0;
    g_block_live_slots[block_idx] = 0;
    g_block_scanned_once[block_idx] = 0;
}

static inline void mark_slot_live(FoxHeader *hdr, size_t block_idx,
                                  uint16_t active_cycle) {
    if (hdr->cycle != active_cycle) {
        hdr->cycle = active_cycle;
        g_block_contains_live_data[block_idx] = true;
        g_block_live_slots[block_idx]++;
        stat_traced_objects++;
    }
}

static void refresh_retained_block_free_slots(void) {
    for (size_t b = 0; b < NUM_BLOCKS; b++) {
        uint8_t p_type = block_map[b];
        if (p_type == POOL_FREE || p_type == POOL_LARGE) {
            g_block_free_slots[b] = 0;
            g_block_live_slots[b] = 0;
            g_block_scanned_once[b] = 0;
            continue;
        }

        size_t step = k_class_sizes[p_type - 1];
        uint32_t total_slots = (uint32_t)(BLOCK_SIZE / step);
        if (!g_block_contains_live_data[b]) {
            g_block_free_slots[b] = 0;
        } else {
            uint32_t live = g_block_live_slots[b];
            g_block_free_slots[b] =
                (live < total_slots) ? (total_slots - live) : 0;
        }
        g_block_live_slots[b] = 0;
    }
}

static void print_stats(void) {
    fprintf(stderr,
            "\n[gc stats] mode=exact cap=%u active=%u | allocs=%llu | "
            "slot_skips=%llu (%.2f/alloc) | block_switches=%llu | "
            "gc_cycles=%llu | traced_objs=%llu\n",
            (unsigned)g_max_allowed_blocks, (unsigned)g_active_blocks_allocated,
            (unsigned long long)stat_alloc_calls,
            (unsigned long long)stat_slot_skips,
            stat_alloc_calls
                ? (double)stat_slot_skips / (double)stat_alloc_calls
                : 0.0,
            (unsigned long long)stat_block_switches,
            (unsigned long long)stat_gc_cycles,
            (unsigned long long)stat_traced_objects);
}

static void prepare_block_for_use(size_t block_idx, uintptr_t block_addr,
                                  bool from_pool_free) {
    if (from_pool_free || g_block_needs_zero[block_idx] == 1) {
        memset((void *)block_addr, 0, BLOCK_SIZE);
        g_block_needs_zero[block_idx] = 0;
        g_block_scanned_once[block_idx] = 0;
        if (from_pool_free && block_map[block_idx] != POOL_FREE &&
            block_map[block_idx] != POOL_LARGE) {
            size_t step = k_class_sizes[block_map[block_idx] - 1];
            g_block_free_slots[block_idx] = (uint32_t)(BLOCK_SIZE / step);
        }
    }
}

static size_t large_alloc_bytes(size_t start_block) {
    size_t blocks = 0;
    while ((start_block + blocks) < NUM_BLOCKS &&
           block_map[start_block + blocks] == POOL_LARGE) {
        blocks++;
    }
    return blocks * BLOCK_SIZE;
}

static uintptr_t resolve_object_base(uintptr_t ptr, uintptr_t heap_start,
                                     size_t block_idx, uint8_t p_type) {
    if (p_type == POOL_LARGE) {
        size_t start_block = block_idx;
        while (start_block > 0 && block_map[start_block - 1] == POOL_LARGE) {
            start_block--;
        }
        return heap_start + (start_block << BLOCK_SIZE_BITS);
    }

    size_t step = k_class_sizes[p_type - 1];
    uintptr_t pool_start = heap_start + (block_idx << BLOCK_SIZE_BITS);
    return pool_start + ((ptr - pool_start) / step) * step;
}

static void trace_object_slots(uintptr_t start_obj_address) {
    uintptr_t heap_start = (uintptr_t)fgc_heap_base;
    uintptr_t heap_end = heap_start + HEAP_SIZE;
    uint16_t active_cycle = active_cycle16();

    size_t stack_cap = 4096;
    size_t stack_len = 0;
    uintptr_t local_stack[4096];
    uintptr_t *mark_stack = local_stack;

    mark_stack[stack_len++] = start_obj_address;

    while (stack_len > 0) {
        uintptr_t obj_addr = mark_stack[--stack_len];
        if (obj_addr < heap_start || obj_addr + sizeof(FoxHeader) > heap_end) {
            continue;
        }

        size_t blk_idx = (obj_addr - heap_start) >> BLOCK_SIZE_BITS;
        uint8_t p_type = block_map[blk_idx];
        if (p_type == POOL_FREE) {
            continue;
        }

        FoxHeader hdr;
        memcpy(&hdr, (const void *)obj_addr, sizeof(hdr));
        if (hdr.ptr_count == 0) {
            continue;
        }

        size_t span_bytes = BLOCK_SIZE;
        if (p_type == POOL_LARGE) {
            size_t large_start = blk_idx;
            while (large_start > 0 &&
                   block_map[large_start - 1] == POOL_LARGE) {
                large_start--;
            }
            uintptr_t large_base =
                heap_start + (large_start << BLOCK_SIZE_BITS);
            size_t total_span = large_alloc_bytes(large_start);
            if (obj_addr >= large_base && obj_addr < large_base + total_span) {
                span_bytes = (size_t)((large_base + total_span) - obj_addr);
            }
        } else {
            span_bytes = k_class_sizes[p_type - 1];
        }

        size_t max_words_in_span =
            (span_bytes > sizeof(FoxHeader))
                ? ((span_bytes - sizeof(FoxHeader)) / sizeof(uintptr_t))
                : 0;
        size_t trace_words = (hdr.ptr_count < max_words_in_span)
                                 ? (size_t)hdr.ptr_count
                                 : max_words_in_span;
        const uint8_t *ptr_bytes =
            (const uint8_t *)(obj_addr + sizeof(FoxHeader));

        for (size_t i = 0; i < trace_words; i++) {
            uintptr_t child_ptr = 0;
            memcpy(&child_ptr, ptr_bytes + i * sizeof(uintptr_t),
                   sizeof(child_ptr));
            if (child_ptr < heap_start || child_ptr >= heap_end) {
                continue;
            }

            size_t child_blk = (child_ptr - heap_start) >> BLOCK_SIZE_BITS;
            uint8_t child_type = block_map[child_blk];
            if (child_type == POOL_FREE) {
                continue;
            }

            uintptr_t child_base = resolve_object_base(child_ptr, heap_start,
                                                       child_blk, child_type);
            FoxHeader *child_hdr = (FoxHeader *)child_base;
            if (child_hdr->cycle == active_cycle) {
                continue;
            }

            if (child_type == POOL_LARGE) {
                child_hdr->cycle = active_cycle;
                stat_traced_objects++;
                size_t scan_idx = (child_base - heap_start) >> BLOCK_SIZE_BITS;
                while (scan_idx < NUM_BLOCKS &&
                       block_map[scan_idx] == POOL_LARGE) {
                    g_block_contains_live_data[scan_idx] = true;
                    scan_idx++;
                }
            } else {
                mark_slot_live(child_hdr, child_blk, active_cycle);
            }

            if (child_hdr->ptr_count > 0) {
                if (stack_len == stack_cap) {
                    size_t new_cap = stack_cap * 2;
                    uintptr_t *grown =
                        (mark_stack == local_stack)
                            ? (uintptr_t *)malloc(new_cap * sizeof(uintptr_t))
                            : (uintptr_t *)realloc(mark_stack,
                                                   new_cap * sizeof(uintptr_t));
                    if (grown == NULL) {
                        continue;
                    }
                    if (mark_stack == local_stack) {
                        memcpy(grown, local_stack,
                               stack_len * sizeof(uintptr_t));
                    }
                    mark_stack = grown;
                    stack_cap = new_cap;
                }
                mark_stack[stack_len++] = child_base;
            }
        }
    }

    if (mark_stack != local_stack) {
        free(mark_stack);
    }
}

static void *alloc_large_impl(size_t size, uint16_t type_tag,
                              uint16_t ptr_count, bool already_collected) {
    size_t total_size = size + sizeof(FoxHeader);
    size_t needed_blocks = (total_size + BLOCK_SIZE - 1) >> BLOCK_SIZE_BITS;
    if (needed_blocks == 0 || needed_blocks > NUM_BLOCKS) {
        return NULL;
    }

    uintptr_t heap_start = (uintptr_t)fgc_heap_base;
    size_t run = 0;
    size_t start_block = 0;

    for (size_t i = 0; i < NUM_BLOCKS; i++) {
        if (block_map[i] == POOL_FREE) {
            if (run == 0) {
                start_block = i;
            }
            if (++run == needed_blocks) {
                break;
            }
        } else {
            run = 0;
        }
    }

    if (run < needed_blocks) {
        if (already_collected) {
            return NULL;
        }
        volatile uintptr_t sp_anchor = 0;
        gc_trigger_collection((void *)&sp_anchor);
        return alloc_large_impl(size, type_tag, ptr_count, true);
    }

    for (size_t i = start_block; i < start_block + needed_blocks; i++) {
        uintptr_t b_addr = heap_start + (i << BLOCK_SIZE_BITS);
        prepare_block_for_use(i, b_addr, true);
        block_map[i] = POOL_LARGE;
        g_block_free_slots[i] = 0;
    }

    g_active_blocks_allocated += (uint32_t)needed_blocks;

    uintptr_t alloc_addr = heap_start + (start_block << BLOCK_SIZE_BITS);
    FoxHeader *hdr = (FoxHeader *)alloc_addr;
    hdr->cycle = active_cycle16();
    hdr->type_tag = type_tag;
    hdr->ptr_count = ptr_count;
    hdr->error_flag = 0;
    hdr->reserved = 0;
    return (void *)(alloc_addr + sizeof(FoxHeader));
}

void *alloc_large(size_t size, uint16_t type_tag, uint16_t ptr_count) {
    return alloc_large_impl(size, type_tag, ptr_count, false);
}

void *alloc(uint8_t class_idx, uint16_t type_tag, uint16_t ptr_count) {
    static bool alternate_trigger_next = true;

    stat_alloc_calls++;
    if (class_idx >= NUM_CLASSES) {
        return NULL;
    }

    FgcClass *c = &fgc_classes[class_idx];
    size_t step = c->obj_size;
    if (step <= sizeof(FoxHeader)) {
        return NULL;
    }
    if (step > BLOCK_SIZE) {
        return alloc_large(step - sizeof(FoxHeader), type_tag, ptr_count);
    }

    uintptr_t heap_start = (uintptr_t)fgc_heap_base;
    uint8_t target_pool = (uint8_t)(class_idx + 1);
    uint16_t active_cycle = active_cycle16();
    size_t payload_size = step - sizeof(FoxHeader);
    bool tried_trigger_this_call = false;
    bool tried_new_block_this_call = false;

    for (;;) {
        size_t blk_idx = (c->start - heap_start) >> BLOCK_SIZE_BITS;
        uintptr_t cursor = c->cursor;
        uintptr_t end = c->end;

        if (cursor < c->start) {
            cursor = c->start;
        }

        if (cursor + step <= end) {
            uint8_t dirty = g_block_needs_zero[blk_idx];
            prepare_block_for_use(blk_idx, c->start, false);

            while (cursor + step <= end) {
                FoxHeader *hdr = (FoxHeader *)cursor;
                uintptr_t slot_addr = cursor;
                cursor += step;
                stat_slot_skips++;

                if (hdr->cycle != active_cycle) {
                    hdr->cycle = active_cycle;
                    hdr->type_tag = type_tag;
                    hdr->ptr_count = ptr_count;
                    hdr->error_flag = 0;
                    hdr->reserved = 0;

                    if (g_block_free_slots[blk_idx] > 0) {
                        g_block_free_slots[blk_idx]--;
                    }

                    void *user_ptr = (void *)(slot_addr + sizeof(FoxHeader));
                    if (dirty == 1) {
                        memset(user_ptr, 0, payload_size);
                    }
                    c->cursor = cursor;
                    return user_ptr;
                }
            }

            c->cursor = cursor;
        }

        g_block_scanned_once[blk_idx] = 1;
        g_block_needs_zero[blk_idx] = 1;

        bool switched = false;
        for (size_t offset = 1; offset < NUM_BLOCKS; offset++) {
            size_t b = (blk_idx + offset) % NUM_BLOCKS;
            uintptr_t b_addr = heap_start + (b << BLOCK_SIZE_BITS);
            uintptr_t b_end = b_addr + BLOCK_SIZE;
            if (block_map[b] == target_pool && g_block_scanned_once[b] == 0 &&
                b_addr + step <= b_end) {
                prepare_block_for_use(b, b_addr, false);
                c->start = b_addr;
                c->cursor = b_addr;
                c->end = b_end;
                switched = true;
                stat_block_switches++;
                break;
            }
        }
        if (switched) {
            continue;
        }

        // All blocks of this class are exhausted: alternate between
        // trigger_collection and new block
        bool do_trigger = alternate_trigger_next;
        if (tried_trigger_this_call && !tried_new_block_this_call) {
            do_trigger = false;
        } else if (tried_new_block_this_call && !tried_trigger_this_call) {
            do_trigger = true;
        } else if (tried_trigger_this_call && tried_new_block_this_call) {
            return NULL;
        }

        if (do_trigger) {
            alternate_trigger_next = false;
            tried_trigger_this_call = true;
            volatile uintptr_t sp_anchor = 0;
            trigger_collection((void *)&sp_anchor);
            continue;
        }

        alternate_trigger_next = true;
        tried_new_block_this_call = true;

        bool added_block = false;
        for (size_t b = 0; b < NUM_BLOCKS; b++) {
            if (block_map[b] == POOL_FREE) {
                uintptr_t b_addr = heap_start + (b << BLOCK_SIZE_BITS);
                prepare_block_for_use(b, b_addr, true);
                block_map[b] = target_pool;
                init_block_slot_counters(b, step);

                c->start = b_addr;
                c->cursor = b_addr;
                c->end = b_addr + BLOCK_SIZE;

                g_active_blocks_allocated++;
                added_block = true;
                stat_block_switches++;
                break;
            }
        }

        if (!added_block) {
            if (tried_trigger_this_call) {
                return NULL;
            }
            tried_trigger_this_call = true;
            volatile uintptr_t sp_anchor = 0;
            trigger_collection((void *)&sp_anchor);
        }
    }
}
void init(void *main_stack_top) {
    global_stack_top = (uintptr_t)main_stack_top;
    fgc_heap_base = mmap(NULL, HEAP_SIZE, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (fgc_heap_base == MAP_FAILED) {
        perror("[gc] Fatal: Failed to map memory layout");
        return;
    }

    memset(block_map, POOL_FREE, sizeof(block_map));
    memset(g_block_contains_live_data, 0, sizeof(g_block_contains_live_data));
    memset(g_block_needs_zero, 0, sizeof(g_block_needs_zero));
    memset(g_block_free_slots, 0, sizeof(g_block_free_slots));
    memset(g_block_live_slots, 0, sizeof(g_block_live_slots));
    memset(g_block_scanned_once, 0, sizeof(g_block_scanned_once));

    g_max_allowed_blocks = 10;
    g_active_blocks_allocated = 1;

    uintptr_t base_addr = (uintptr_t)fgc_heap_base;
    block_map[0] = POOL_32_BYTE;
    init_block_slot_counters(0, k_class_sizes[0]);

    for (int i = 0; i < NUM_CLASSES; i++) {
        fgc_classes[i].start = base_addr;
        fgc_classes[i].cursor = base_addr;
        fgc_classes[i].end = base_addr + BLOCK_SIZE;
        fgc_classes[i].obj_size = k_class_sizes[i];
    }

    atexit(print_stats);
}

bool gc_init(void *stack_anchor, size_t heap_size) {
    (void)heap_size;
    init(stack_anchor);
    return fgc_heap_base != NULL && fgc_heap_base != MAP_FAILED;
}

void *gc_alloc(size_t size, const GcTypeDesc *type) {
    (void)size;
    uint8_t class_idx = 0;
    uint16_t type_tag = 1;
    uint16_t ptr_count = 0;

    if (type != NULL) {
        size_t need = type->slot_size + sizeof(FoxHeader);
        for (uint8_t i = 0; i < NUM_CLASSES; i++) {
            if (k_class_sizes[i] >= need) {
                class_idx = i;
                break;
            }
        }
        if (type->num_words > 0 && type->ptr_words != NULL) {
            size_t mask_words = (type->num_words + 63u) / 64u;
            for (size_t mw = 0; mw < mask_words; mw++) {
                ptr_count +=
                    (uint16_t)__builtin_popcountll(type->ptr_words[mw]);
            }
        }
    }

    return alloc(class_idx, type_tag, ptr_count);
}

void collect(void *current_stack_bottom) {
    advance_cycle();
    stat_gc_cycles++;

    uint16_t active_cycle = active_cycle16();
    jmp_buf regs;
    (void)setjmp(regs);

    uintptr_t stack_top = global_stack_top;
    uintptr_t stack_bottom = (uintptr_t)current_stack_bottom;
    if (stack_bottom > stack_top) {
        uintptr_t tmp = stack_top;
        stack_top = stack_bottom;
        stack_bottom = tmp;
    }

    uintptr_t heap_start = (uintptr_t)fgc_heap_base;
    uintptr_t heap_end = heap_start + HEAP_SIZE;

    for (uintptr_t addr = stack_bottom; addr + sizeof(uintptr_t) <= stack_top;
         addr += sizeof(uintptr_t)) {
        uintptr_t val = 0;
        memcpy(&val, (const void *)addr, sizeof(val));
        if (val < heap_start || val >= heap_end) {
            continue;
        }

        size_t blk_idx = (val - heap_start) >> BLOCK_SIZE_BITS;
        uint8_t p_type = block_map[blk_idx];
        if (p_type == POOL_FREE) {
            continue;
        }

        uintptr_t base_addr =
            resolve_object_base(val, heap_start, blk_idx, p_type);
        FoxHeader *hdr = (FoxHeader *)base_addr;
        if (hdr->cycle == active_cycle) {
            continue;
        }

        if (p_type == POOL_LARGE) {
            hdr->cycle = active_cycle;
            stat_traced_objects++;
            size_t scan_idx = (base_addr - heap_start) >> BLOCK_SIZE_BITS;
            while (scan_idx < NUM_BLOCKS && block_map[scan_idx] == POOL_LARGE) {
                g_block_contains_live_data[scan_idx] = true;
                scan_idx++;
            }
        } else {
            mark_slot_live(hdr, blk_idx, active_cycle);
        }

        if (hdr->ptr_count > 0) {
            trace_object_slots(base_addr);
        }
    }

    uint32_t retained = 0;
    for (size_t b = 0; b < NUM_BLOCKS; b++) {
        if (block_map[b] == POOL_FREE) {
            continue;
        }
        if (!g_block_contains_live_data[b]) {
            block_map[b] = POOL_FREE;
            g_block_free_slots[b] = 0;
            g_block_live_slots[b] = 0;
            g_block_scanned_once[b] = 0;
        } else {
            retained++;
        }
    }

    if (retained >= g_max_allowed_blocks) {
        uint32_t grown = g_max_allowed_blocks * 2;
        g_max_allowed_blocks =
            (grown > NUM_BLOCKS) ? (uint32_t)NUM_BLOCKS : grown;
    }

    g_active_blocks_allocated = retained;
    refresh_retained_block_free_slots();
    memset(g_block_contains_live_data, 0, sizeof(g_block_contains_live_data));

    for (int i = 0; i < NUM_CLASSES; i++) {
        size_t cur_blk = (fgc_classes[i].start - heap_start) >> BLOCK_SIZE_BITS;
        if (block_map[cur_blk] == POOL_FREE) {
            uintptr_t home_addr =
                heap_start + ((uintptr_t)i << BLOCK_SIZE_BITS);
            fgc_classes[i].start = home_addr;
            fgc_classes[i].cursor = home_addr;
            fgc_classes[i].end = home_addr + BLOCK_SIZE;
        }
    }
}

void trigger_collection(void *current_stack_bottom) {
    collect(current_stack_bottom);
}

void gc_collect(void *current_stack_bottom) { collect(current_stack_bottom); }

void gc_trigger_collection(void *current_stack_bottom) {
    trigger_collection(current_stack_bottom);
}

void gc_shutdown(void) {
    if (fgc_heap_base != NULL && fgc_heap_base != MAP_FAILED) {
        munmap(fgc_heap_base, HEAP_SIZE);
        fgc_heap_base = NULL;
    }
}
