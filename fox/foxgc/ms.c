#define _POSIX_C_SOURCE 199309L

#include "gt.h"
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define FGC_BLOCK_SIZE (1u * 1024u * 1024u)
#define FGC_DEFAULT_GOGC 100u
#define FGC_INITIAL_TRIGGER (4u * 1024u * 1024u)

enum { FGC_BYTE_UNMARKED = 0u, FGC_BYTE_MARKED = 1u };

typedef struct {
    uint8_t *memory;
    uint8_t *byte_map;
    size_t slot_size;
    size_t slot_count;
    size_t bump_idx;
    uint8_t in_use;
    uint8_t needs_scan;
    const GcTypeDesc *type;
} FgcBlock;

typedef struct {
    FgcBlock *blocks;
    size_t block_count;
    size_t block_cap;
    uintptr_t stack_top;

    // Go-like GOGC tuning state (percentage growth over live heap)
    uint64_t gogc;
    uint64_t live_bytes;
    uint64_t allocated_bytes;
    uint64_t gc_trigger_bytes;
    uint8_t in_collect;

    uint64_t cycle_epoch;
    uint64_t alloc_count;
    uint64_t null_allocs;
    uint64_t marked_count;
    uint64_t scanned_count;
    uint64_t scan_passes;
    uint64_t swept_live_count;
    uint64_t swept_dead_count;
    double gc_time_ms;
} FgcState;

static FgcState g_fgc;

static uint64_t fgc_compute_trigger(const FgcState *st) {
    uint64_t base = st->live_bytes;
    uint64_t growth = (base * st->gogc) / 100u;
    uint64_t target = base + growth;
    return (target < FGC_INITIAL_TRIGGER) ? FGC_INITIAL_TRIGGER : target;
}

static int fgc_add_block(FgcState *st, const GcTypeDesc *type) {
    if (type == NULL || type->slot_size == 0) {
        return -1;
    }
    size_t slot_count = FGC_BLOCK_SIZE / type->slot_size;
    if (slot_count == 0) {
        return -1;
    }

    if (st->block_count == st->block_cap) {
        size_t new_cap = (st->block_cap == 0) ? 16u : st->block_cap * 2u;
        FgcBlock *grown =
            (FgcBlock *)realloc(st->blocks, new_cap * sizeof(FgcBlock));
        if (grown == NULL) {
            return -1;
        }
        st->blocks = grown;
        st->block_cap = new_cap;
    }

    FgcBlock *blk = &st->blocks[st->block_count];
    memset(blk, 0, sizeof(*blk));

    if (posix_memalign((void **)&blk->memory, 64u, FGC_BLOCK_SIZE) != 0) {
        return -1;
    }
    memset(blk->memory, 0, FGC_BLOCK_SIZE);

    blk->byte_map = (uint8_t *)calloc(slot_count, sizeof(uint8_t));
    if (blk->byte_map == NULL) {
        free(blk->memory);
        blk->memory = NULL;
        return -1;
    }

    blk->slot_size = type->slot_size;
    blk->slot_count = slot_count;
    blk->bump_idx = 0;
    blk->in_use = 1;
    blk->needs_scan = 0;
    blk->type = type;

    int idx = (int)st->block_count;
    st->block_count++;
    return idx;
}

static void fgc_mark_address(FgcState *st, uintptr_t addr) {
    for (size_t b = 0; b < st->block_count; b++) {
        FgcBlock *blk = &st->blocks[b];
        if (!blk->in_use || blk->memory == NULL || blk->byte_map == NULL) {
            continue;
        }

        uintptr_t start = (uintptr_t)blk->memory;
        uintptr_t end = start + (blk->slot_count * blk->slot_size);
        if (addr < start || addr >= end) {
            continue;
        }

        uintptr_t offset = addr - start;
        if ((offset % blk->slot_size) != 0) {
            continue;
        }

        size_t slot_idx = (size_t)(offset / blk->slot_size);
        if (slot_idx >= blk->slot_count) {
            continue;
        }

        if (blk->byte_map[slot_idx] == FGC_BYTE_UNMARKED) {
            blk->byte_map[slot_idx] = FGC_BYTE_MARKED;
            blk->needs_scan = 1;
            st->marked_count++;
        }
        return;
    }
}

static void fgc_scan_slot(FgcState *st, const FgcBlock *blk, size_t slot_idx) {
    const GcTypeDesc *desc = blk->type;
    if (desc == NULL || desc->num_words == 0 || desc->ptr_words == NULL) {
        return;
    }

    const uintptr_t *words =
        (const uintptr_t *)(blk->memory + (slot_idx * blk->slot_size));
    size_t mask_words = (desc->num_words + 63u) / 64u;

    for (size_t mw = 0; mw < mask_words; mw++) {
        uint64_t mask = desc->ptr_words[mw];
        size_t base_word = mw * 64u;
        while (mask != 0) {
            unsigned bit = (unsigned)__builtin_ctzll(mask);
            size_t word_idx = base_word + (size_t)bit;
            if (word_idx < desc->num_words) {
                fgc_mark_address(st, words[word_idx]);
            }
            mask &= mask - 1u;
        }
    }
}

static void fgc_propagate_marks(FgcState *st) {
    // Repeat passes until a full pass adds no new marks
    for (;;) {
        bool any_new = false;
        st->scan_passes++;

        for (size_t b = 0; b < st->block_count; b++) {
            FgcBlock *blk = &st->blocks[b];
            if (!blk->in_use || !blk->needs_scan) {
                continue;
            }
            blk->needs_scan = 0;

            for (size_t i = 0; i < blk->slot_count; i++) {
                if (blk->byte_map[i] == FGC_BYTE_MARKED) {
                    uint64_t prev_marked = st->marked_count;
                    fgc_scan_slot(st, blk, i);
                    st->scanned_count++;
                    if (st->marked_count > prev_marked) {
                        any_new = true;
                    }
                }
            }
        }

        if (!any_new) {
            break;
        }
    }
}

static void fgc_sweep_byte_maps(FgcState *st) {
    uint64_t live_bytes_this_cycle = 0;

    for (size_t b = 0; b < st->block_count; b++) {
        FgcBlock *blk = &st->blocks[b];
        if (!blk->in_use || blk->byte_map == NULL) {
            continue;
        }

        for (size_t i = 0; i < blk->slot_count; i++) {
            if (blk->byte_map[i] == FGC_BYTE_MARKED) {
                // Clear mark byte for the next cycle while preserving live slot
                blk->byte_map[i] = FGC_BYTE_UNMARKED;
                st->swept_live_count++;
                live_bytes_this_cycle += (uint64_t)blk->slot_size;
            } else {
                st->swept_dead_count++;
            }
        }

        blk->bump_idx = 0;
    }

    st->live_bytes = live_bytes_this_cycle;
    st->allocated_bytes = st->live_bytes;
    st->gc_trigger_bytes = fgc_compute_trigger(st);
}

static void fgc_scan_range(FgcState *st, const uint8_t *lo, const uint8_t *hi) {
    if (lo == NULL || hi == NULL || hi <= lo) {
        return;
    }
    size_t step = sizeof(uintptr_t);
    for (const uint8_t *p = lo; (size_t)(hi - p) >= step; p += step) {
        uintptr_t val = 0;
        memcpy(&val, p, sizeof(val));
        fgc_mark_address(st, val);
    }
}

static double elapsed_ms(struct timespec a, struct timespec b) {
    double sec = (double)(b.tv_sec - a.tv_sec);
    double nsec = (double)(b.tv_nsec - a.tv_nsec) / 1e6;
    return sec * 1000.0 + nsec;
}

bool gc_init(void *stack_anchor, size_t heap_size) {
    (void)heap_size;
    memset(&g_fgc, 0, sizeof(g_fgc));
    g_fgc.stack_top = (uintptr_t)stack_anchor;
    g_fgc.gogc = FGC_DEFAULT_GOGC;
    g_fgc.gc_trigger_bytes = FGC_INITIAL_TRIGGER;
    return true;
}

void gc_collect(void *current_stack_bottom) {
    if (g_fgc.in_collect) {
        return;
    }
    g_fgc.in_collect = 1;

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    // Spill callee-saved registers onto the stack so live pointers are visible
    jmp_buf reg_env;
    (void)setjmp(reg_env);

    g_fgc.cycle_epoch++;

    const uint8_t *reg_start = (const uint8_t *)&reg_env;
    const uint8_t *reg_end = reg_start + sizeof(reg_env);
    fgc_scan_range(&g_fgc, reg_start, reg_end);

    uintptr_t a = g_fgc.stack_top;
    uintptr_t b = (uintptr_t)current_stack_bottom;
    uintptr_t lo = (a < b) ? a : b;
    uintptr_t hi = (a > b) ? a : b;

    fgc_scan_range(&g_fgc, (const uint8_t *)lo, (const uint8_t *)hi);
    fgc_propagate_marks(&g_fgc);
    fgc_sweep_byte_maps(&g_fgc);

    clock_gettime(CLOCK_MONOTONIC, &t1);
    g_fgc.gc_time_ms += elapsed_ms(t0, t1);
    g_fgc.in_collect = 0;
}

void *gc_alloc(size_t size, const GcTypeDesc *type) {
    (void)size;
    if (type == NULL || type->slot_size == 0) {
        g_fgc.null_allocs++;
        return NULL;
    }
    g_fgc.alloc_count++;
    g_fgc.allocated_bytes += (uint64_t)type->slot_size;

    if (!g_fgc.in_collect && g_fgc.allocated_bytes >= g_fgc.gc_trigger_bytes) {
        int sp_marker = 0;
        gc_collect(&sp_marker);
    }

    for (size_t b = 0; b < g_fgc.block_count; b++) {
        FgcBlock *blk = &g_fgc.blocks[b];
        if (!blk->in_use || blk->type != type) {
            continue;
        }
        while (blk->bump_idx < blk->slot_count) {
            size_t idx = blk->bump_idx++;
            if (blk->byte_map[idx] == FGC_BYTE_UNMARKED) {
                void *ptr = blk->memory + (idx * blk->slot_size);
                memset(ptr, 0, blk->slot_size);
                return ptr;
            }
        }
    }

    int new_idx = fgc_add_block(&g_fgc, type);
    if (new_idx < 0) {
        g_fgc.null_allocs++;
        return NULL;
    }

    FgcBlock *blk = &g_fgc.blocks[new_idx];
    size_t idx = blk->bump_idx++;
    void *ptr = blk->memory + (idx * blk->slot_size);
    memset(ptr, 0, blk->slot_size);
    return ptr;
}

void gc_shutdown(void) {
    fprintf(stderr,
            "[fgc-byte] allocs=%llu null_allocs=%llu epoch=%llu gogc=%llu "
            "live_kb=%llu trigger_kb=%llu marked=%llu scanned=%llu "
            "passes=%llu swept_live=%llu swept_dead=%llu blocks=%zu "
            "gc_ms=%.3f\n",
            (unsigned long long)g_fgc.alloc_count,
            (unsigned long long)g_fgc.null_allocs,
            (unsigned long long)g_fgc.cycle_epoch,
            (unsigned long long)g_fgc.gogc,
            (unsigned long long)(g_fgc.live_bytes / 1024u),
            (unsigned long long)(g_fgc.gc_trigger_bytes / 1024u),
            (unsigned long long)g_fgc.marked_count,
            (unsigned long long)g_fgc.scanned_count,
            (unsigned long long)g_fgc.scan_passes,
            (unsigned long long)g_fgc.swept_live_count,
            (unsigned long long)g_fgc.swept_dead_count, g_fgc.block_count,
            g_fgc.gc_time_ms);

    for (size_t b = 0; b < g_fgc.block_count; b++) {
        free(g_fgc.blocks[b].byte_map);
        free(g_fgc.blocks[b].memory);
    }
    free(g_fgc.blocks);
    memset(&g_fgc, 0, sizeof(g_fgc));
}
