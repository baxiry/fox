#define _POSIX_C_SOURCE 199309L

#include "gt.h"
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define GC_BLOCK_BITS 16u
#define GC_BLOCK_SIZE (1u << GC_BLOCK_BITS)
#define GC_WORD_BITS 64u
#define GC_MAX_SLOTS (GC_BLOCK_SIZE / 8u)
#define GC_BITMAP_WORDS (GC_MAX_SLOTS / GC_WORD_BITS)

typedef enum { GC_POOL_FREE = 0, GC_POOL_SMALL, GC_POOL_LARGE } GcPoolKind;

typedef struct {
    uint8_t kind;
    uint8_t size_class;
    uint8_t in_worklist;
    uint8_t needs_zero;
    uint16_t slot_size;
    uint16_t slot_count;
    uint16_t bump_idx;

    uintptr_t base_addr;
    const GcTypeDesc *type;

    uint64_t seen[GC_BITMAP_WORDS];
    uint64_t scanned[GC_BITMAP_WORDS];
} GcBlockMeta;

typedef struct {
    uint32_t *block_ids;
    size_t count;
    size_t capacity;
} GcBlockQueue;

typedef struct {
    uint8_t *heap_base;
    size_t heap_size;
    size_t num_blocks;
    uintptr_t stack_top;

    GcBlockMeta *blocks;
    GcBlockQueue worklist;

    uint32_t *live_blocks;
    size_t live_block_count;

    uint32_t active_small_block;
    uint64_t alloc_count;
    uint64_t null_allocs;
    uint64_t gc_cycles;
    uint64_t marked_slots;
    uint64_t scanned_slots;
    uint64_t swept_free_blocks;
    uint64_t swept_live_blocks;
    double gc_time_ms;
} GcCtx;

static GcCtx g_gc;

static inline bool gc_bit_test(const uint64_t *bm, size_t idx) {
    return ((bm[idx / 64u] >> (idx & 63u)) & 1u) != 0;
}

static inline void gc_bit_set(uint64_t *bm, size_t idx) {
    bm[idx / 64u] |= (uint64_t)1u << (idx & 63u);
}

static bool gc_queue_push_block(GcBlockQueue *q, uint32_t block_idx) {
    if (q->count == q->capacity) {
        size_t new_cap = (q->capacity == 0) ? 256u : q->capacity * 2u;
        uint32_t *grown =
            (uint32_t *)realloc(q->block_ids, new_cap * sizeof(uint32_t));
        if (grown == NULL) {
            return false;
        }
        q->block_ids = grown;
        q->capacity = new_cap;
    }
    q->block_ids[q->count++] = block_idx;
    return true;
}

static void gc_mark_ptr(GcCtx *ctx, uintptr_t ptr_val) {
    uintptr_t heap_start = (uintptr_t)ctx->heap_base;
    uintptr_t heap_end = heap_start + ctx->heap_size;
    if (ptr_val < heap_start || ptr_val >= heap_end) {
        return;
    }

    size_t block_idx = (size_t)((ptr_val - heap_start) >> GC_BLOCK_BITS);
    if (block_idx >= ctx->num_blocks) {
        return;
    }

    GcBlockMeta *blk = &ctx->blocks[block_idx];
    if (blk->kind != GC_POOL_SMALL || blk->slot_size == 0 ||
        blk->type == NULL) {
        return;
    }

    uintptr_t offset = ptr_val - blk->base_addr;
    size_t slot_idx = (size_t)(offset / blk->slot_size);
    if (slot_idx >= blk->slot_count || gc_bit_test(blk->seen, slot_idx)) {
        return;
    }

    gc_bit_set(blk->seen, slot_idx);
    ctx->marked_slots++;

    if (!blk->in_worklist &&
        gc_queue_push_block(&ctx->worklist, (uint32_t)block_idx)) {
        blk->in_worklist = 1;
    }
}

static void gc_scan_slot_pointers(GcCtx *ctx, const GcBlockMeta *blk,
                                  size_t slot_idx) {
    const GcTypeDesc *desc = blk->type;
    if (desc == NULL || desc->num_words == 0 || desc->ptr_words == NULL) {
        return;
    }

    const uintptr_t *obj_words =
        (const uintptr_t *)(blk->base_addr + slot_idx * (size_t)blk->slot_size);
    size_t mask_words = (desc->num_words + 63u) / 64u;

    for (size_t mw = 0; mw < mask_words; mw++) {
        uint64_t mask = desc->ptr_words[mw];
        size_t base_word = mw * 64u;
        while (mask != 0) {
            unsigned bit = (unsigned)__builtin_ctzll(mask);
            size_t word_idx = base_word + (size_t)bit;
            if (word_idx < desc->num_words) {
                gc_mark_ptr(ctx, obj_words[word_idx]);
            }
            mask &= mask - 1u;
        }
    }
}

static void gc_scan_block(GcCtx *ctx, uint32_t block_idx) {
    if (block_idx >= ctx->num_blocks) {
        return;
    }

    GcBlockMeta *blk = &ctx->blocks[block_idx];
    blk->in_worklist = 0;
    if (blk->kind != GC_POOL_SMALL || blk->slot_count == 0) {
        return;
    }

    size_t num_bm_words = ((size_t)blk->slot_count + 63u) / 64u;
    if (num_bm_words > GC_BITMAP_WORDS) {
        num_bm_words = GC_BITMAP_WORDS;
    }

    // Iterate within the block until intra-block marks reach a fixed point
    for (;;) {
        bool progressed = false;
        for (size_t w = 0; w < num_bm_words; w++) {
            uint64_t pending = blk->seen[w] & ~blk->scanned[w];
            while (pending != 0) {
                unsigned bit = (unsigned)__builtin_ctzll(pending);
                size_t slot_idx = w * 64u + (size_t)bit;
                if (slot_idx < blk->slot_count) {
                    gc_bit_set(blk->scanned, slot_idx);
                    ctx->scanned_slots++;
                    gc_scan_slot_pointers(ctx, blk, slot_idx);
                    progressed = true;
                }
                pending &= pending - 1u;
            }
        }
        if (!progressed) {
            break;
        }
    }
}

static void gc_drain_worklist(GcCtx *ctx) {
    while (ctx->worklist.count > 0) {
        uint32_t block_idx = ctx->worklist.block_ids[--ctx->worklist.count];
        gc_scan_block(ctx, block_idx);
    }
}

static void gc_reset_marks(GcCtx *ctx) {
    ctx->worklist.count = 0;
    ctx->live_block_count = 0;
    for (size_t b = 0; b < ctx->num_blocks; b++) {
        GcBlockMeta *blk = &ctx->blocks[b];
        blk->in_worklist = 0;
        memset(blk->seen, 0, sizeof(blk->seen));
        memset(blk->scanned, 0, sizeof(blk->scanned));
    }
}

static uint32_t gc_acquire_typed_block(GcCtx *ctx, const GcTypeDesc *type) {
    for (size_t b = 0; b < ctx->num_blocks; b++) {
        GcBlockMeta *blk = &ctx->blocks[b];
        if (blk->kind == GC_POOL_SMALL && blk->type == type &&
            blk->bump_idx < blk->slot_count) {
            blk->in_worklist = 0;
            return (uint32_t)b;
        }
    }

    for (size_t b = 0; b < ctx->num_blocks; b++) {
        GcBlockMeta *blk = &ctx->blocks[b];
        if (blk->kind == GC_POOL_FREE) {
            blk->kind = GC_POOL_SMALL;
            blk->size_class = 1;
            blk->in_worklist = 0;
            blk->needs_zero = 0;
            blk->slot_size = (uint16_t)type->slot_size;
            blk->slot_count = (uint16_t)(GC_BLOCK_SIZE / type->slot_size);
            blk->bump_idx = 0;
            blk->base_addr = (uintptr_t)ctx->heap_base + b * GC_BLOCK_SIZE;
            blk->type = type;
            memset((void *)blk->base_addr, 0, GC_BLOCK_SIZE);
            return (uint32_t)b;
        }
    }

    return UINT32_MAX;
}

static bool gc_block_has_free_slot(const GcBlockMeta *blk, uint16_t slot_idx) {
    if (blk->needs_zero) {
        return !gc_bit_test(blk->seen, slot_idx);
    }
    return slot_idx >= blk->bump_idx;
}

static void gc_sweep_blocks(GcCtx *ctx) {
    ctx->live_block_count = 0;
    for (size_t b = 0; b < ctx->num_blocks; b++) {
        GcBlockMeta *blk = &ctx->blocks[b];
        if (blk->kind != GC_POOL_SMALL) {
            continue;
        }

        size_t num_bm_words = ((size_t)blk->slot_count + 63u) / 64u;
        bool any_live = false;
        for (size_t w = 0; w < num_bm_words; w++) {
            if (blk->seen[w] != 0) {
                any_live = true;
                break;
            }
        }

        if (!any_live) {
            ctx->swept_free_blocks++;
            blk->kind = GC_POOL_FREE;
            blk->type = NULL;
            blk->slot_size = 0;
            blk->slot_count = 0;
            blk->bump_idx = 0;
            blk->in_worklist = 0;
            blk->needs_zero = 0;
        } else {
            ctx->swept_live_blocks++;
            blk->needs_zero = 1;
            blk->bump_idx = 0;
            blk->in_worklist = 0;
            ctx->live_blocks[ctx->live_block_count++] = (uint32_t)b;
        }
    }
}

static bool gc_grow_heap(GcCtx *ctx, size_t min_additional_bytes) {
    size_t doubled = ctx->heap_size * 2u;
    size_t needed = ctx->heap_size + min_additional_bytes + GC_BLOCK_SIZE;
    size_t new_heap_size = (doubled > needed) ? doubled : needed;
    new_heap_size =
        ((new_heap_size + GC_BLOCK_SIZE - 1u) / GC_BLOCK_SIZE) * GC_BLOCK_SIZE;

    size_t old_num_blocks = ctx->num_blocks;
    size_t new_num_blocks = new_heap_size / GC_BLOCK_SIZE;

    uint8_t *new_heap = NULL;
    if (posix_memalign((void **)&new_heap, GC_BLOCK_SIZE, new_heap_size) != 0) {
        return false;
    }

    memcpy(new_heap, ctx->heap_base, ctx->heap_size);
    memset(new_heap + ctx->heap_size, 0, new_heap_size - ctx->heap_size);

    GcBlockMeta *new_blocks = (GcBlockMeta *)realloc(
        ctx->blocks, new_num_blocks * sizeof(GcBlockMeta));
    if (new_blocks == NULL) {
        free(new_heap);
        return false;
    }

    uint32_t *new_live = (uint32_t *)realloc(ctx->live_blocks,
                                             new_num_blocks * sizeof(uint32_t));
    if (new_live == NULL) {
        ctx->blocks = new_blocks;
        free(new_heap);
        return false;
    }

    ctx->blocks = new_blocks;
    ctx->live_blocks = new_live;
    free(ctx->heap_base);
    ctx->heap_base = new_heap;
    ctx->heap_size = new_heap_size;
    ctx->num_blocks = new_num_blocks;

    for (size_t b = 0; b < old_num_blocks; b++) {
        ctx->blocks[b].base_addr =
            (uintptr_t)ctx->heap_base + b * GC_BLOCK_SIZE;
    }
    memset(&ctx->blocks[old_num_blocks], 0,
           (new_num_blocks - old_num_blocks) * sizeof(GcBlockMeta));

    return true;
}

static void gc_scan_bytes_as_ptrs(GcCtx *ctx, const uint8_t *start,
                                  const uint8_t *end) {
    if (start == NULL || end == NULL || end <= start) {
        return;
    }

    // Step by pointer alignment while reading safely via memcpy
    size_t step = sizeof(uintptr_t);
    for (const uint8_t *p = start; (size_t)(end - p) >= step; p += step) {
        uintptr_t word = 0;
        memcpy(&word, p, sizeof(word));
        gc_mark_ptr(ctx, word);
    }
}

static double elapsed_ms(struct timespec a, struct timespec b) {
    double sec = (double)(b.tv_sec - a.tv_sec);
    double nsec = (double)(b.tv_nsec - a.tv_nsec) / 1e6;
    return sec * 1000.0 + nsec;
}

bool gc_init(void *stack_anchor, size_t heap_size) {
    memset(&g_gc, 0, sizeof(g_gc));
    size_t aligned_heap =
        (heap_size < GC_BLOCK_SIZE)
            ? GC_BLOCK_SIZE
            : ((heap_size + GC_BLOCK_SIZE - 1u) / GC_BLOCK_SIZE) *
                  GC_BLOCK_SIZE;

    g_gc.heap_size = aligned_heap;
    g_gc.num_blocks = aligned_heap / GC_BLOCK_SIZE;
    g_gc.stack_top = (uintptr_t)stack_anchor;
    g_gc.active_small_block = UINT32_MAX;

    if (posix_memalign((void **)&g_gc.heap_base, GC_BLOCK_SIZE, aligned_heap) !=
        0) {
        return false;
    }
    memset(g_gc.heap_base, 0, aligned_heap);

    g_gc.blocks = (GcBlockMeta *)calloc(g_gc.num_blocks, sizeof(GcBlockMeta));
    if (g_gc.blocks == NULL) {
        free(g_gc.heap_base);
        return false;
    }

    g_gc.live_blocks = (uint32_t *)calloc(g_gc.num_blocks, sizeof(uint32_t));
    if (g_gc.live_blocks == NULL) {
        free(g_gc.blocks);
        free(g_gc.heap_base);
        return false;
    }
    return true;
}

void gc_collect(void *current_stack_bottom) {
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    // Spill callee-saved registers into jmp_buf so live pointers in registers
    // are scanned
    jmp_buf reg_env;
    (void)setjmp(reg_env);

    g_gc.gc_cycles++;
    gc_reset_marks(&g_gc);

    const uint8_t *reg_start = (const uint8_t *)&reg_env;
    const uint8_t *reg_end = reg_start + sizeof(reg_env);
    gc_scan_bytes_as_ptrs(&g_gc, reg_start, reg_end);

    uintptr_t a = g_gc.stack_top;
    uintptr_t b = (uintptr_t)current_stack_bottom;
    uintptr_t lo = (a < b) ? a : b;
    uintptr_t hi = (a > b) ? a : b;

    gc_scan_bytes_as_ptrs(&g_gc, (const uint8_t *)lo, (const uint8_t *)hi);

    gc_drain_worklist(&g_gc);
    gc_sweep_blocks(&g_gc);
    g_gc.active_small_block = UINT32_MAX;

    clock_gettime(CLOCK_MONOTONIC, &t1);
    g_gc.gc_time_ms += elapsed_ms(t0, t1);
}

void *gc_alloc(size_t size, const GcTypeDesc *type) {
    (void)size;
    if (type == NULL || type->slot_size == 0) {
        g_gc.null_allocs++;
        return NULL;
    }
    g_gc.alloc_count++;

    for (int attempt = 0; attempt < 3; attempt++) {
        if (g_gc.active_small_block == UINT32_MAX) {
            g_gc.active_small_block = gc_acquire_typed_block(&g_gc, type);
        }

        if (g_gc.active_small_block != UINT32_MAX) {
            GcBlockMeta *blk = &g_gc.blocks[g_gc.active_small_block];
            if (!blk->needs_zero) {
                if (blk->bump_idx < blk->slot_count) {
                    uint16_t idx = blk->bump_idx++;
                    return (void *)(blk->base_addr +
                                    (size_t)idx * (size_t)blk->slot_size);
                }
            } else {
                while (blk->bump_idx < blk->slot_count) {
                    uint16_t idx = blk->bump_idx++;
                    if (gc_block_has_free_slot(blk, idx)) {
                        void *slot_ptr =
                            (void *)(blk->base_addr +
                                     (size_t)idx * (size_t)blk->slot_size);
                        memset(slot_ptr, 0, blk->slot_size);
                        return slot_ptr;
                    }
                }
            }
            g_gc.active_small_block = UINT32_MAX;
        }

        if (attempt == 0) {
            int sp_marker = 0;
            gc_collect(&sp_marker);
        } else if (attempt == 1) {
            if (!gc_grow_heap(&g_gc, (size_t)type->slot_size)) {
                g_gc.null_allocs++;
                return NULL;
            }
        }
    }

    g_gc.null_allocs++;
    return NULL;
}

void gc_shutdown(void) {
    fprintf(stderr,
            "[diag] allocs=%llu null_allocs=%llu cycles=%llu marked=%llu "
            "scanned=%llu swept_free=%llu swept_live=%llu heap_kb=%zu "
            "gc_ms=%.3f\n",
            (unsigned long long)g_gc.alloc_count,
            (unsigned long long)g_gc.null_allocs,
            (unsigned long long)g_gc.gc_cycles,
            (unsigned long long)g_gc.marked_slots,
            (unsigned long long)g_gc.scanned_slots,
            (unsigned long long)g_gc.swept_free_blocks,
            (unsigned long long)g_gc.swept_live_blocks, g_gc.heap_size / 1024u,
            g_gc.gc_time_ms);

    free(g_gc.worklist.block_ids);
    free(g_gc.live_blocks);
    free(g_gc.blocks);
    free(g_gc.heap_base);
    memset(&g_gc, 0, sizeof(g_gc));
}
