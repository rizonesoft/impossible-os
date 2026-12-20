/* ============================================================================
 * pmm.c -- Physical Memory Manager (Bitmap Allocator)
 *
 * Uses a bitmap where each bit represents a 4 KiB physical frame.
 *   0 = free, 1 = used/reserved
 *
 * The bitmap is placed in free RAM chosen from the memory map (pmm_bitmap_place).
 *
 * Initialization:
 *   1. Find the highest usable address from the UEFI memory map
 *   2. Place the bitmap (total_frames / 8 bytes) in conventional memory
 *   3. Mark ALL frames as used (safe default)
 *   4. Walk the UEFI memory map and mark usable regions as free
 *   5. Re-reserve: first 1 MiB, kernel image, bitmap itself
 * ============================================================================ */

#include "kernel/mm/pmm.h"
#include "kernel/mm/pressure.h"
#include "kernel/mm/memmap.h"           /* HHDM extent check + phys->virt alias */
#include "kernel/mm/user_range.h"
#include "kernel/mm/boot_reserved.h"
#include "kernel/mm/boot_stack.h"        /* boot_stack_get/overlaps: stack vs image + bitmap */
#include "kernel/mm/kimage.h"            /* the image's physical extent */
#include "kernel/boot_info.h"
#include "boot/free_span.h"
#include "kernel/boot_halt.h"
#include "kernel/klog.h"
#include "kernel/sched/spinlock.h"     /* local_irq_save/restore for the PMM lock */
#ifdef KERNEL_TESTS
#include "kernel/smp.h"                 /* smp_this_cpu() for per-CPU countdown */
#include "kernel/sched/irql.h"          /* KeGetCurrentIrql for thread-context gate */
#include "kernel/sched/task.h" /* task_current() for task-filter gate */
#include "kernel/sched/dpc.h"  /* dpc_routine_running() for the test record */
#endif
/* Linker symbols */

static uint64_t bitmap_size;     /* bytes in the bitmap */

/* The allocator's whole state (fields documented in pmm.h): the bitmap, its frame count, the used count,
 * the lowest-free hint, the release generation and the lock. Production has
 * one (s_pmm); a test builds its own over a fixture bitmap, so the production
 * scanner runs on frames no other CPU can touch (pmm_test_space_*). */
#define PMM_RUN_TREE_LEAVES 4096u
static struct pmm_run_node s_pmm_run_tree[2u * PMM_RUN_TREE_LEAVES];
#ifdef KERNEL_TESTS
static struct pmm_run_node s_pmm_test_run_tree[2u * PMM_RUN_TREE_LEAVES];
#endif
static struct pmm_space s_pmm;

static uint64_t pmm_lock(struct pmm_space *sp)
{
    uint64_t flags = local_irq_save();
    while (__atomic_exchange_n(&sp->lock, 1u, __ATOMIC_ACQUIRE) != 0u) {
        while (__atomic_load_n(&sp->lock, __ATOMIC_RELAXED) != 0u)
            __builtin_ia32_pause();
    }
    return flags;
}

static void pmm_unlock(struct pmm_space *sp, uint64_t flags)
{
    __atomic_store_n(&sp->lock, 0u, __ATOMIC_RELEASE);
    local_irq_restore(flags);
}

/* used_frames is written only under the lock but read without it (the panic
 * path and the statistics getters must never wait for it), so every write is
 * an atomic store and every unlocked read an atomic load. */
static inline void used_add(struct pmm_space *sp, uint64_t n)
{
    __atomic_store_n(&sp->used, __atomic_load_n(&sp->used, __ATOMIC_RELAXED) + n,
                     __ATOMIC_RELAXED);
}

static inline void used_sub(struct pmm_space *sp, uint64_t n)
{
    __atomic_store_n(&sp->used, __atomic_load_n(&sp->used, __ATOMIC_RELAXED) - n,
                     __ATOMIC_RELAXED);
}

/* --- Bitmap helpers --- */

static inline void bitmap_set(struct pmm_space *sp, uint64_t frame)
{
    sp->bitmap[frame / 8] |= (uint8_t)(1 << (frame % 8));
}

static inline void bitmap_clear(struct pmm_space *sp, uint64_t frame)
{
    sp->bitmap[frame / 8] &= (uint8_t)~(1 << (frame % 8));
    sp->gen++;
}

#ifdef KERNEL_TESTS
/* Highest exclusive frame bound any bitmap read reached while a test scan
 * observes its own reads. Set and cleared by that scan under the PMM lock
 * (never across an unlock), so no other CPU's read is recorded. */
#define PMM_OBS_READ(end_frame) \
    do { if (sp->read_obs && (end_frame) > *sp->read_obs) *sp->read_obs = (end_frame); } while (0)
#else
#define PMM_OBS_READ(end_frame) ((void)0)
#endif

static inline uint8_t bitmap_test(struct pmm_space *sp, uint64_t frame)
{
    PMM_OBS_READ(frame + 1u);
    return sp->bitmap[frame / 8] & (uint8_t)(1 << (frame % 8));
}

/* Frames of the bitmap one contiguous scan reads per lock hold. Word skips
 * make that at most PMM_SCAN_CHUNK_FRAMES / 64 word reads plus one step per
 * free fragment, so interrupts on the scanning CPU and other allocators wait
 * for one bounded chunk, not a whole fragmented 4 GiB search. */
#define PMM_SCAN_CHUNK_FRAMES 32768u
/* Times a failed contiguous search starts over when frames were released
 * during it (each restart is a full, chunked search). */
#define PMM_SCAN_RESTARTS 2u

/* The 64 frame bits of word `w` (frame 64*w is bit 0). The bitmap base is
 * page-aligned and x86 is little-endian, so word bit k is frame 64*w + k. */
static inline uint64_t bitmap_word(struct pmm_space *sp, uint64_t w)
{
    uint64_t v;
    PMM_OBS_READ(w * 64u + 64u);
    __builtin_memcpy(&v, sp->bitmap + w * 8u, sizeof(v));
    return v;
}

/* First free frame in [from, limit), or limit. Whole words of used frames
 * are skipped 64 at a time. Caller holds the lock; limit <= total_frames. */
static uint64_t find_free_from(struct pmm_space *sp, uint64_t from, uint64_t limit)
{
    uint64_t f = from;

    while (f < limit) {
        if ((f & 63u) == 0 && limit - f >= 64u) {
            uint64_t w = bitmap_word(sp, f / 64u);
            if (w == ~0ull) {
                f += 64u;
                continue;
            }
            return f + (uint64_t)__builtin_ctzll(~w);
        }
        if (!bitmap_test(sp, f))
            return f;
        f++;
    }
    return limit;
}

/* First used frame in [from, limit), or limit. Caller holds the lock. */
static uint64_t find_used_from(struct pmm_space *sp, uint64_t from, uint64_t limit)
{
    uint64_t f = from;

    while (f < limit) {
        if ((f & 63u) == 0 && limit - f >= 64u) {
            uint64_t w = bitmap_word(sp, f / 64u);
            if (w == 0) {
                f += 64u;
                continue;
            }
            return f + (uint64_t)__builtin_ctzll(w);
        }
        if (bitmap_test(sp, f))
            return f;
        f++;
    }
    return limit;
}

/* Last used frame in [from, limit), or limit when none. Scans down, a whole
 * word at a time where 64 frames fit. Caller holds the lock. */
static uint64_t find_used_last(struct pmm_space *sp, uint64_t from, uint64_t limit)
{
    uint64_t f = limit;

    while (f > from) {
        if ((f & 63u) == 0 && f - from >= 64u) {
            uint64_t w = bitmap_word(sp, f / 64u - 1u);
            if (w == 0) {
                f -= 64u;
                continue;
            }
            return f - 64u + 63u - (uint64_t)__builtin_clzll(w);
        }
        f--;
        if (bitmap_test(sp, f))
            return f;
    }
    return limit;
}

/* --- Coherent hierarchical run-availability segment tree ---
 * 256 leaves cover [0, sp->total) in 64-frame-aligned chunks (at most 4096
 * frames = 64 uint64_t words per leaf up to 4 GiB). Every mutation updates
 * affected leaves and bubbles up in O(log C) under sp->lock. A coherent query
 * over any [run_start, end) visits at most 16 canonical nodes + <= 3 leaves
 * (<= 192 words total), proving exact availability or exhaustion in one
 * bounded IRQ-off hold with zero provisional ownership and zero whole-memory
 * scans. */
static inline struct pmm_run_node pmm_run_merge(struct pmm_run_node a,
                                                struct pmm_run_node b)
{
    struct pmm_run_node out;
    uint32_t cross;
    uint32_t m;

    out.len = a.len + b.len;
    out.lead = (a.lead == a.len) ? (a.len + b.lead) : a.lead;
    out.trail = (b.trail == b.len) ? (b.len + a.trail) : b.trail;
    cross = a.trail + b.lead;
    m = a.max_run > b.max_run ? a.max_run : b.max_run;
    out.max_run = cross > m ? cross : m;
    out.lazy_used = 0u;
    out._pad[0] = out._pad[1] = out._pad[2] = 0u;
    return out;
}

static inline void pmm_run_mark_node_lazy_used(struct pmm_run_node *n)
{
    n->lead = 0u;
    n->max_run = 0u;
    n->trail = 0u;
    n->lazy_used = 1u;
}

static void pmm_run_fill_leaf_used_bitmap(struct pmm_space *sp, uint32_t leaf_idx,
                                          uint32_t *steps)
{
    uint64_t L = sp->run_leaf_frames;
    uint64_t lo = (uint64_t)leaf_idx * L;
    uint64_t hi;
    uint64_t f;

    if (lo >= sp->total)
        return;
    hi = (lo + L < sp->total) ? (lo + L) : sp->total;
    f = lo;
    while (f < hi) {
        if ((f & 63u) == 0u && hi - f >= 64u) {
            uint64_t all = ~0ull;
            __builtin_memcpy(sp->bitmap + f / 8u, &all, sizeof(all));
            f += 64u;
            if (steps)
                (*steps)++;
        } else if ((f & 7u) == 0u && hi - f >= 8u) {
            sp->bitmap[f / 8u] = 0xFFu;
            f += 8u;
            if (steps)
                (*steps)++;
        } else {
            sp->bitmap[f / 8u] |= (uint8_t)(1u << (f % 8u));
            f++;
            if (steps)
                (*steps)++;
        }
    }
}

/* Push down any deferred lazy_used flags along the ancestor path from root
 * down to leaf `leaf_idx` (stopping at the leaf itself without touching
 * sp->bitmap). Guarantees no descendant of a lazy_used ancestor can be read
 * with stale child summaries during a clipped range query or sub-claim. */
static void pmm_run_push_ancestors(struct pmm_space *sp, uint32_t leaf_idx,
                                   uint32_t *steps)
{
    uint32_t N;
    uint32_t path[16];
    uint32_t depth = 0u;
    uint32_t u;

    if (!sp->run_tree || leaf_idx >= sp->run_leaves)
        return;
    N = sp->run_leaves;
    u = (N + leaf_idx) >> 1;
    while (u >= 1u) {
        path[depth++] = u;
        u >>= 1;
    }
    while (depth > 0u) {
        uint32_t cur = path[--depth];
        if (steps)
            (*steps)++;
        if (sp->run_tree[cur].lazy_used) {
            sp->run_tree[cur].lazy_used = 0u;
            pmm_run_mark_node_lazy_used(&sp->run_tree[cur * 2u]);
            pmm_run_mark_node_lazy_used(&sp->run_tree[cur * 2u + 1u]);
        }
    }
}

/* Materialize any deferred lazy_used mark on `leaf_idx` into sp->bitmap in
 * bounded O(log C + leaf_words) time before a direct bitmap read/write.
 * Caller holds sp->lock. */
static void pmm_run_materialize_leaf(struct pmm_space *sp, uint32_t leaf_idx,
                                     uint32_t *steps)
{
    if (!sp->run_tree || leaf_idx >= sp->run_leaves)
        return;
    pmm_run_push_ancestors(sp, leaf_idx, steps);
    if (sp->run_tree[sp->run_leaves + leaf_idx].lazy_used) {
        sp->run_tree[sp->run_leaves + leaf_idx].lazy_used = 0u;
        pmm_run_fill_leaf_used_bitmap(sp, leaf_idx, steps);
    }
}

static void pmm_run_materialize_range(struct pmm_space *sp, uint64_t start,
                                      uint64_t end)
{
    uint64_t L;
    uint32_t first_leaf, last_leaf, k;

    if (!sp->run_tree || start >= end || start >= sp->total)
        return;
    if (end > sp->total)
        end = sp->total;
    L = sp->run_leaf_frames;
    first_leaf = (uint32_t)(start / L);
    last_leaf = (uint32_t)((end - 1ull) / L);
    if (last_leaf >= sp->run_leaves)
        last_leaf = sp->run_leaves - 1u;
    for (k = first_leaf; k <= last_leaf; k++)
        pmm_run_materialize_leaf(sp, k, (uint32_t *)0);
}

static inline uint64_t pmm_run_word_raw(const struct pmm_space *sp, uint64_t w)
{
    uint64_t v;
    __builtin_memcpy(&v, sp->bitmap + w * 8u, sizeof(v));
    return v;
}

/* Compute the longest contiguous run of 0-bits (free frames) inside a 64-bit
 * bitmap word in O(1) constant time via SWAR prefix-AND doubling (zero
 * data-dependent loops even on alternating 0xAAAAAAAAAAAAAAAA patterns). */
static inline uint32_t pmm_u64_max_zero_run(uint64_t w)
{
    uint64_t z = ~w;
    uint64_t r1, r2, r4, r8, r16, r32, cur;
    uint32_t best, step;

    if (z == 0ull)
        return 0u;
    if (z == ~0ull)
        return 64u;
    if ((z & (z >> 1)) == 0ull)
        return 1u;

    r1  = z;
    r2  = r1  & (r1  >> 1);
    r4  = r2  & (r2  >> 2);
    r8  = r4  & (r4  >> 4);
    r16 = r8  & (r8  >> 8);
    r32 = r16 & (r16 >> 16);

    if (r32)      { cur = r32; best = 32u; }
    else if (r16) { cur = r16; best = 16u; }
    else if (r8)  { cur = r8;  best = 8u;  }
    else if (r4)  { cur = r4;  best = 4u;  }
    else          { cur = r2;  best = 2u;  }

    for (step = best >> 1; step >= 1u; step >>= 1) {
        uint64_t next;
        if (step == 16u)      next = cur & (r16 >> best);
        else if (step == 8u)  next = cur & (r8  >> best);
        else if (step == 4u)  next = cur & (r4  >> best);
        else if (step == 2u)  next = cur & (r2  >> best);
        else                  next = cur & (r1  >> best);
        if (next) {
            cur = next;
            best += step;
        }
    }
    return best;
}

static void pmm_run_recompute_leaf(struct pmm_space *sp, uint32_t leaf_idx,
                                   uint32_t *steps)
{
    uint64_t L = sp->run_leaf_frames;
    uint64_t lo = (uint64_t)leaf_idx * L;
    uint64_t hi;
    uint64_t f;
    uint32_t len;
    uint32_t lead = 0u, max_run = 0u, cur = 0u;
    int in_lead = 1;
    struct pmm_run_node *dst = &sp->run_tree[sp->run_leaves + leaf_idx];

    if (lo >= sp->total) {
        dst->lead = 0u;
        dst->max_run = 0u;
        dst->trail = 0u;
        dst->len = 0u;
        return;
    }
    hi = (lo + L < sp->total) ? (lo + L) : sp->total;
    len = (uint32_t)(hi - lo);

    f = lo;
    while (f < hi) {
        if ((f & 63u) == 0u && hi - f >= 64u) {
            uint64_t w = pmm_run_word_raw(sp, f >> 6);
            if (steps)
                (*steps)++;
            if (w == 0ull) {
                cur += 64u;
                if (in_lead)
                    lead += 64u;
                f += 64u;
                continue;
            }
            if (w == ~0ull) {
                if (cur > max_run)
                    max_run = cur;
                cur = 0u;
                in_lead = 0;
                f += 64u;
                continue;
            }
            /* Mixed 64-bit word: O(1) constant-time SWAR summary (zero bit loops). */
            {
                uint32_t w_lead  = (uint32_t)__builtin_ctzll(w);
                uint32_t w_trail = (uint32_t)__builtin_clzll(w);
                uint32_t w_max   = pmm_u64_max_zero_run(w);
                cur += w_lead;
                if (in_lead)
                    lead += w_lead;
                if (cur > max_run)
                    max_run = cur;
                if (w_max > max_run)
                    max_run = w_max;
                cur = w_trail;
                in_lead = 0;
            }
            f += 64u;
        } else {
            if (steps)
                (*steps)++;
            if ((sp->bitmap[f / 8u] & (uint8_t)(1u << (f % 8u))) == 0u) {
                cur++;
                if (in_lead)
                    lead++;
            } else {
                if (cur > max_run)
                    max_run = cur;
                cur = 0u;
                in_lead = 0;
            }
            f++;
        }
    }
    if (cur > max_run)
        max_run = cur;

    dst->lead = lead;
    dst->max_run = max_run;
    dst->trail = cur;
    dst->len = len;
    dst->lazy_used = 0u;
    dst->_pad[0] = dst->_pad[1] = dst->_pad[2] = 0u;
}

static void pmm_run_tree_init(struct pmm_space *sp, struct pmm_run_node *buf,
                              uint32_t leaves)
{
    uint64_t lf;
    uint32_t i;

    if (!buf || leaves == 0u || (leaves & (leaves - 1u)) != 0u || sp->total == 0u) {
        sp->run_tree = (struct pmm_run_node *)0;
        sp->run_leaves = 0u;
        sp->run_leaf_frames = 0u;
        return;
    }

    lf = (sp->total + (uint64_t)leaves - 1ull) / (uint64_t)leaves;
    lf = (lf + 63ull) & ~63ull;
    if (lf < 64ull)
        lf = 64ull;

    sp->run_tree = buf;
    sp->run_leaves = leaves;
    sp->run_leaf_frames = lf;
    sp->last_hold_steps = 0u;

    for (i = 0u; i < leaves; i++)
        pmm_run_recompute_leaf(sp, i, (uint32_t *)0);
    for (i = leaves - 1u; i >= 1u; i--)
        sp->run_tree[i] = pmm_run_merge(sp->run_tree[i * 2u],
                                        sp->run_tree[i * 2u + 1u]);
    sp->run_tree[0].lead = 0u;
    sp->run_tree[0].max_run = 0u;
    sp->run_tree[0].trail = 0u;
    sp->run_tree[0].len = 0u;
    sp->run_tree[0].lazy_used = 0u;
}

static void pmm_run_bubble_up(struct pmm_space *sp, uint32_t leaf_idx,
                              uint32_t *steps)
{
    uint32_t p = (sp->run_leaves + leaf_idx) >> 1;
    while (p >= 1u) {
        sp->run_tree[p] = pmm_run_merge(sp->run_tree[p * 2u],
                                        sp->run_tree[p * 2u + 1u]);
        if (steps)
            (*steps)++;
        p >>= 1;
    }
}

static void pmm_run_set_bits_raw(struct pmm_space *sp, uint64_t start,
                                 uint64_t end, uint32_t *steps)
{
    uint64_t f = start;
    while (f < end) {
        if ((f & 63u) == 0u && end - f >= 64u) {
            uint64_t all = ~0ull;
            __builtin_memcpy(sp->bitmap + f / 8u, &all, sizeof(all));
            f += 64u;
            if (steps)
                (*steps)++;
        } else if ((f & 7u) == 0u && end - f >= 8u) {
            sp->bitmap[f / 8u] = 0xFFu;
            f += 8u;
            if (steps)
                (*steps)++;
        } else {
            bitmap_set(sp, f++);
            if (steps)
                (*steps)++;
        }
    }
}

/* Atomically claim [start, start + count) in bounded O(log C + leaf_words)
 * work regardless of run length: partial edge leaves materialize + write
 * bitmap bits; full interior leaves are claimed via <= 16 canonical lazy_used
 * tree nodes with zero provisional ownership. */
static void pmm_run_claim_bounded(struct pmm_space *sp, uint64_t start,
                                  uint64_t count, uint32_t *steps)
{
    uint64_t end = start + count;
    uint64_t L = sp->run_leaf_frames;
    uint32_t N = sp->run_leaves;
    uint32_t first_leaf, last_leaf;

    if (!sp->run_tree || count == 0ull) {
        pmm_run_set_bits_raw(sp, start, end, steps);
        used_add(sp, count);
        return;
    }

    first_leaf = (uint32_t)(start / L);
    last_leaf  = (uint32_t)((end - 1ull) / L);

    if (first_leaf == last_leaf) {
        uint64_t klo = (uint64_t)first_leaf * L;
        uint64_t khi = (klo + L < sp->total) ? (klo + L) : sp->total;
        if (start == klo && end == khi) {
            pmm_run_materialize_leaf(sp, first_leaf, steps);
            pmm_run_mark_node_lazy_used(&sp->run_tree[N + first_leaf]);
            if (steps)
                (*steps)++;
        } else {
            pmm_run_materialize_leaf(sp, first_leaf, steps);
            pmm_run_set_bits_raw(sp, start, end, steps);
            pmm_run_recompute_leaf(sp, first_leaf, steps);
        }
        pmm_run_bubble_up(sp, first_leaf, steps);
        used_add(sp, count);
        return;
    }

    /* Left partial leaf (if unaligned). */
    if (start % L != 0ull) {
        uint64_t next_edge = ((uint64_t)first_leaf + 1ull) * L;
        pmm_run_materialize_leaf(sp, first_leaf, steps);
        pmm_run_set_bits_raw(sp, start, next_edge, steps);
        pmm_run_recompute_leaf(sp, first_leaf, steps);
        pmm_run_bubble_up(sp, first_leaf, steps);
        first_leaf++;
    }

    /* Right partial leaf (if clipped below leaf end). */
    {
        uint64_t rlo = (uint64_t)last_leaf * L;
        uint64_t rhi = (rlo + L < sp->total) ? (rlo + L) : sp->total;
        if (end < rhi) {
            pmm_run_materialize_leaf(sp, last_leaf, steps);
            pmm_run_set_bits_raw(sp, rlo, end, steps);
            pmm_run_recompute_leaf(sp, last_leaf, steps);
            pmm_run_bubble_up(sp, last_leaf, steps);
            last_leaf--;
        }
    }

    /* Full interior leaves [first_leaf, last_leaf]: push ancestors at both
     * range boundaries first, mark <= 16 canonical nodes lazy_used in O(log C),
     * and rebuild the two boundary ancestor paths bottom-up once (<= 16 merges). */
    if (first_leaf <= last_leaf) {
        uint32_t li = N + first_leaf;
        uint32_t ri = N + last_leaf;
        uint32_t pl, pr;

        pmm_run_push_ancestors(sp, first_leaf, steps);
        pmm_run_push_ancestors(sp, last_leaf, steps);

        while (li <= ri) {
            if (li & 1u) {
                pmm_run_mark_node_lazy_used(&sp->run_tree[li]);
                li++;
                if (steps)
                    (*steps)++;
            }
            if ((ri & 1u) == 0u) {
                pmm_run_mark_node_lazy_used(&sp->run_tree[ri]);
                ri--;
                if (steps)
                    (*steps)++;
            }
            li >>= 1;
            ri >>= 1;
        }
        pl = (N + first_leaf) >> 1;
        pr = (N + last_leaf) >> 1;
        while (pl >= 1u) {
            if (!sp->run_tree[pl].lazy_used) {
                sp->run_tree[pl] = pmm_run_merge(sp->run_tree[pl * 2u],
                                                 sp->run_tree[pl * 2u + 1u]);
                if (steps)
                    (*steps)++;
            }
            if (pr != pl && !sp->run_tree[pr].lazy_used) {
                sp->run_tree[pr] = pmm_run_merge(sp->run_tree[pr * 2u],
                                                 sp->run_tree[pr * 2u + 1u]);
                if (steps)
                    (*steps)++;
            }
            pl >>= 1;
            pr >>= 1;
        }
    }

    used_add(sp, count);
}

static void pmm_run_update_range(struct pmm_space *sp, uint64_t start,
                                 uint64_t end, int all_used_hint)
{
    uint64_t L;
    uint32_t first_leaf, last_leaf, k, p_lo, p_hi;

    if (!sp->run_tree || start >= end || start >= sp->total)
        return;
    if (end > sp->total)
        end = sp->total;

    L = sp->run_leaf_frames;
    first_leaf = (uint32_t)(start / L);
    last_leaf = (uint32_t)((end - 1ull) / L);
    if (last_leaf >= sp->run_leaves)
        last_leaf = sp->run_leaves - 1u;

    for (k = first_leaf; k <= last_leaf; k++) {
        uint64_t klo = (uint64_t)k * L;
        uint64_t khi = (klo + L < sp->total) ? (klo + L) : sp->total;
        if (all_used_hint && start <= klo && end >= khi) {
            struct pmm_run_node *n = &sp->run_tree[sp->run_leaves + k];
            n->lead = 0u;
            n->max_run = 0u;
            n->trail = 0u;
            n->len = (uint32_t)(khi - klo);
        } else {
            pmm_run_recompute_leaf(sp, k, (uint32_t *)0);
        }
    }

    p_lo = (sp->run_leaves + first_leaf) >> 1;
    p_hi = (sp->run_leaves + last_leaf) >> 1;
    while (p_lo >= 1u) {
        for (k = p_lo; k <= p_hi; k++)
            sp->run_tree[k] = pmm_run_merge(sp->run_tree[k * 2u],
                                            sp->run_tree[k * 2u + 1u]);
        p_lo >>= 1;
        p_hi >>= 1;
    }
}

static inline uint64_t pmm_run_node_start(const struct pmm_space *sp, uint32_t u)
{
    uint32_t shift = (uint32_t)__builtin_clz(u) - (uint32_t)__builtin_clz(sp->run_leaves);
    uint32_t leaf = (u << shift) - sp->run_leaves;
    return (uint64_t)leaf * sp->run_leaf_frames;
}

/* Scan a single partial or target leaf [lo, hi) with incoming free suffix
 * `carry` (consecutive free frames immediately preceding `lo`), always
 * stepping a 64-bit word at a time (1 step per word even for unaligned
 * boundaries). Returns the lowest starting frame of a run >= count, or
 * `end_sent` if none, updating *io_carry to the trailing free count at `hi`. */
static uint64_t pmm_run_scan_leaf_range(struct pmm_space *sp, uint64_t lo,
                                        uint64_t hi, uint64_t count,
                                        uint64_t *io_carry, uint64_t end_sent,
                                        uint32_t *steps)
{
    uint64_t f = lo;
    uint64_t carry = *io_carry;

    while (f < hi) {
        uint64_t w_idx = f >> 6;
        uint32_t bit   = (uint32_t)(f & 63u);
        uint32_t end_b = (hi - (w_idx << 6) < 64ull) ? (uint32_t)(hi - (w_idx << 6)) : 64u;
        uint64_t w     = pmm_run_word_raw(sp, w_idx);
        (*steps)++;

        if (bit == 0u && end_b == 64u) {
            if (w == 0ull) {
                if (carry + 64ull >= count)
                    return f - carry;
                carry += 64ull;
                f += 64ull;
                continue;
            }
            if (w == ~0ull) {
                carry = 0ull;
                f += 64ull;
                continue;
            }
            /* Mixed full 64-bit word: O(1) SWAR check skips bit-by-bit loop
             * whenever neither the carry-prefix nor any interior run fits. */
            {
                uint32_t w_lead  = (uint32_t)__builtin_ctzll(w);
                uint32_t w_trail = (uint32_t)__builtin_clzll(w);
                if (carry + (uint64_t)w_lead >= count)
                    return f - carry;
                if ((uint64_t)pmm_u64_max_zero_run(w) < count) {
                    carry = (uint64_t)w_trail;
                    f += 64ull;
                    continue;
                }
            }
        }

        while (bit < end_b) {
            uint64_t rem = w >> bit;
            uint32_t avail = end_b - bit;
            if ((rem & 1ull) == 0ull) {
                uint32_t run = rem ? (uint32_t)__builtin_ctzll(rem) : avail;
                if (run > avail)
                    run = avail;
                if (carry + (uint64_t)run >= count)
                    return ((w_idx << 6) + (uint64_t)bit) - carry;
                carry += (uint64_t)run;
                bit += run;
            } else {
                uint64_t inv = ~rem;
                uint32_t run = inv ? (uint32_t)__builtin_ctzll(inv) : avail;
                if (run > avail)
                    run = avail;
                carry = 0ull;
                bit += run;
            }
        }
        f = (w_idx << 6) + (uint64_t)end_b;
    }
    *io_carry = carry;
    return end_sent;
}

/* Coherent O(log C + leaf_words) exact search for the lowest run of `count`
 * free frames inside [run_start, end). Caller holds sp->lock. Returns the
 * starting frame, or `end` if no such run exists anywhere in [run_start, end). */
static uint64_t pmm_run_find_in_tree(struct pmm_space *sp, uint64_t run_start,
                                     uint64_t end, uint64_t count)
{
    uint64_t L = sp->run_leaf_frames;
    uint32_t N = sp->run_leaves;
    uint32_t first_leaf, last_leaf;
    uint64_t carry = 0ull;
    uint32_t steps = 0u;
    int has_right_partial = 0;
    uint32_t right_leaf = 0u;
    uint64_t ans;

    if (run_start >= end || count == 0ull || count > end - run_start)
        return end;

    first_leaf = (uint32_t)(run_start / L);
    last_leaf = (uint32_t)((end - 1ull) / L);

    if (first_leaf == last_leaf) {
        pmm_run_push_ancestors(sp, first_leaf, &steps);
        if ((uint64_t)sp->run_tree[N + first_leaf].max_run < count) {
            sp->last_hold_steps = steps;
            return end;
        }
        ans = pmm_run_scan_leaf_range(sp, run_start, end, count, &carry, end, &steps);
        sp->last_hold_steps = steps;
        return ans;
    }

    /* 1) Optional left partial leaf. */
    if (run_start % L != 0ull) {
        uint64_t next_edge = ((uint64_t)first_leaf + 1ull) * L;
        pmm_run_push_ancestors(sp, first_leaf, &steps);
        if (sp->run_tree[N + first_leaf].max_run == 0u) {
            carry = 0ull;
        } else {
            ans = pmm_run_scan_leaf_range(sp, run_start, next_edge, count, &carry, end, &steps);
            if (ans < end) {
                sp->last_hold_steps = steps;
                return ans;
            }
        }
        first_leaf++;
    }

    /* 2) Defer optional right partial leaf (clipped below leaf end). */
    if (end < ((uint64_t)last_leaf + 1ull) * L && end < sp->total) {
        has_right_partial = 1;
        right_leaf = last_leaf;
        last_leaf--;
    }

    /* 3) Full interior leaves [first_leaf, last_leaf] via <= 16 canonical nodes.
     * Push down any lazy_used flags along both boundary ancestor paths first so
     * no canonical descendant can ever read a stale child summary. */
    if (first_leaf <= last_leaf) {
        uint16_t lnodes[16];
        uint16_t rnodes[16];
        uint32_t nl = 0u, nr = 0u;
        uint32_t li = N + first_leaf;
        uint32_t ri = N + last_leaf;
        uint32_t idx;

        pmm_run_push_ancestors(sp, first_leaf, &steps);
        pmm_run_push_ancestors(sp, last_leaf, &steps);

        while (li <= ri) {
            if (li & 1u)
                lnodes[nl++] = (uint16_t)li++;
            if ((ri & 1u) == 0u)
                rnodes[nr++] = (uint16_t)ri--;
            li >>= 1;
            ri >>= 1;
        }

        for (idx = 0u; idx < nl + nr; idx++) {
            uint32_t u = (idx < nl) ? (uint32_t)lnodes[idx]
                                    : (uint32_t)rnodes[nr - 1u - (idx - nl)];
            const struct pmm_run_node *nd = &sp->run_tree[u];
            steps++;

            /* Cross-boundary run starting in `carry` before node `u`. */
            if (carry + (uint64_t)nd->lead >= count) {
                sp->last_hold_steps = steps;
                return pmm_run_node_start(sp, u) - carry;
            }

            /* Internal run wholly inside node `u`: descend to leftmost match. */
            if ((uint64_t)nd->max_run >= count) {
                while (u < N) {
                    uint32_t lc = u * 2u;
                    uint32_t rc = u * 2u + 1u;
                    steps++;
                    if ((uint64_t)sp->run_tree[lc].max_run >= count) {
                        u = lc;
                    } else if ((uint64_t)sp->run_tree[lc].trail +
                               (uint64_t)sp->run_tree[rc].lead >= count) {
                        sp->last_hold_steps = steps;
                        return pmm_run_node_start(sp, rc) -
                               (uint64_t)sp->run_tree[lc].trail;
                    } else {
                        u = rc;
                    }
                }
                {
                    uint64_t leaf_lo = pmm_run_node_start(sp, u);
                    uint64_t leaf_hi = leaf_lo + (uint64_t)sp->run_tree[u].len;
                    uint64_t zcarry = 0ull;
                    ans = pmm_run_scan_leaf_range(sp, leaf_lo, leaf_hi, count,
                                                  &zcarry, end, &steps);
                    sp->last_hold_steps = steps;
                    return ans;
                }
            }

            carry = (nd->trail == nd->len) ? (carry + (uint64_t)nd->len)
                                           : (uint64_t)nd->trail;
        }
    }

    /* 4) Optional right partial leaf. */
    if (has_right_partial) {
        uint64_t rlo = (uint64_t)right_leaf * L;
        pmm_run_push_ancestors(sp, right_leaf, &steps);
        if (sp->run_tree[N + right_leaf].max_run > 0u) {
            ans = pmm_run_scan_leaf_range(sp, rlo, end, count, &carry, end, &steps);
            sp->last_hold_steps = steps;
            return ans;
        }
    }

    sp->last_hold_steps = steps;
    return end;
}

/* Mark [start, start + count) used; every frame in it is free. */
static void set_run(struct pmm_space *sp, uint64_t start, uint64_t count)
{
    uint32_t claim_steps = 0u;
    pmm_run_claim_bounded(sp, start, count, &claim_steps);
    sp->last_hold_steps += claim_steps;
}

/* The answer pmm_frame_is_free() gives, for a caller holding the lock. */
static inline int frame_is_free_locked(struct pmm_space *sp, uint64_t frame)
{
    if (sp->run_tree && sp->run_leaf_frames > 0u)
        pmm_run_materialize_leaf(sp, (uint32_t)(frame / sp->run_leaf_frames), (uint32_t *)0);
    return bitmap_test(sp, frame) ? 0 : 1;
}

/* Whether the allocator could hand `frame` out: inside the space and clear in
 * the bitmap. A frame at or past `total` lies outside every scan, so it is
 * never allocatable; a boot stack the capped memory map left above the last
 * usable run is safe there, not a reason to halt. */
static inline int frame_allocatable_locked(struct pmm_space *sp, uint64_t frame)
{
    return frame < sp->total && frame_is_free_locked(sp, frame);
}

/* Mark a range of frames as used */
void pmm_mark_region_used(uintptr_t base, uint64_t length)
{
    struct pmm_space *sp = &s_pmm;
    uint64_t frame_start = base / PMM_FRAME_SIZE;
    uint64_t frame_end = (base + length + PMM_FRAME_SIZE - 1) / PMM_FRAME_SIZE;
    uint64_t f;

    uint64_t flags;

    if (frame_end > sp->total)
        frame_end = sp->total;

    flags = pmm_lock(sp);
    pmm_run_materialize_range(sp, frame_start, frame_end);
    for (f = frame_start; f < frame_end; f++) {
        if (!bitmap_test(sp, f)) {
            bitmap_set(sp, f);
            used_add(sp, 1);
        }
    }
    pmm_run_update_range(sp, frame_start, frame_end, 1);
    pmm_unlock(sp, flags);
}

/* Mark a range of frames as free */
static void pmm_mark_region_free(uintptr_t base, uint64_t length)
{
    struct pmm_space *sp = &s_pmm;
    uint64_t frame_start = base / PMM_FRAME_SIZE;
    uint64_t frame_end = (base + length) / PMM_FRAME_SIZE;
    uint64_t f;

    uint64_t flags;

    if (frame_end > sp->total)
        frame_end = sp->total;

    flags = pmm_lock(sp);
    pmm_run_materialize_range(sp, frame_start, frame_end);
    for (f = frame_start; f < frame_end; f++) {
        if (bitmap_test(sp, f)) {
            bitmap_clear(sp, f);
            used_sub(sp, 1);
        }
    }
    if (frame_start < sp->hint)
        sp->hint = frame_start;
    pmm_run_update_range(sp, frame_start, frame_end, 0);
    pmm_unlock(sp, flags);
}

int pmm_map_ordered(const struct boot_mmap_entry *map, uint32_t count)
{
    uint64_t end = 0;

    for (uint32_t i = 0; i < count; i++) {
        if (map[i].length == 0)
            continue;
        if (map[i].base_addr < end)
            return 0;
        end = map[i].base_addr + map[i].length;
    }
    return 1;
}

uint64_t pmm_bitmap_place(const struct boot_mmap_entry *map, uint32_t count,
                          uint64_t bytes, const struct boot_span *keep, uint32_t nkeep)
{
    uint64_t best = 0;
    struct boot_span run = { 0, 0 };        /* adjacent free entries are one run */

    for (uint32_t i = 0; i < count; i++) {
        if (map[i].uefi_memory_type != UEFI_MMAP_CONVENTIONAL)
            continue;
        struct boot_span entry = { map[i].base_addr, map[i].length };
        if (!boot_span_join(&run, entry))
            run = entry;
        struct boot_span room = run;
        uint64_t at;
        if (room.base >= PMM_PHYS_ADDR_CAP)
            continue;
        if (room.bytes > PMM_PHYS_ADDR_CAP - room.base)
            room.bytes = PMM_PHYS_ADDR_CAP - room.base;
        at = boot_span_pick(room, bytes, keep, nkeep);
        if (at > best)
            best = at;
    }
    return best;
}

/* The conventional run that holds or follows entry *next, clipped to the cap; *next is
 * then the first entry after it. 0 when there is none. */
static int pmm_conventional_run(const struct boot_mmap_entry *map, uint32_t entries,
                                uint32_t *next, struct boot_span *run)
{
    run->bytes = 0;
    for (; *next < entries; (*next)++) {
        const struct boot_mmap_entry *e = &map[*next];
        struct boot_span entry = { e->base_addr, e->length };
        if (e->uefi_memory_type != UEFI_MMAP_CONVENTIONAL || e->length == 0 ||
            e->base_addr >= PMM_PHYS_ADDR_CAP)
            continue;
        if (entry.bytes > PMM_PHYS_ADDR_CAP - entry.base)
            entry.bytes = PMM_PHYS_ADDR_CAP - entry.base;
        if (run->bytes == 0)
            *run = entry;
        else if (!boot_span_join(run, entry))
            break;
    }
    return run->bytes != 0;
}

uintptr_t pmm_alloc_firmware_free(const struct boot_mmap_entry *map, uint32_t entries, uint64_t count)
{
    struct boot_span run, best = { 0, 0 };
    uintptr_t at;
    uint32_t next = 0;

    while (pmm_conventional_run(map, entries, &next, &run)) {
        if (run.bytes > best.bytes)
            best = run;
    }
    at = pmm_alloc_contiguous_in(best.base + best.bytes / 4, best.base + best.bytes, count);
    for (next = 0; at == 0 && pmm_conventional_run(map, entries, &next, &run);)
        at = pmm_alloc_contiguous_in(run.base, run.base + run.bytes, count);
    return at;
}

uint32_t pmm_bitmap_keep(struct boot_span *keep)
{
    uint32_t n = 0;

    keep[n++] = (struct boot_span){ 0, 0x100000 };                    /* the low 1 MiB */
    keep[n++] = (struct boot_span){ kimage_phys_start(), kimage_phys_end() - kimage_phys_start() };
    keep[n++] = (struct boot_span){ USER_PT_WINDOW_BASE, USER_PT_WINDOW_SIZE };
    for (uint32_t i = 0; i < boot_reserved_count(); i++) {
        const struct boot_reserved_region *region = boot_reserved_get(i);
        keep[n++] = (struct boot_span){ region->phys_start, region->length };
    }
    return n;
}

#ifdef KERNEL_TESTS
int pmm_test_lock_acquirable(void)
{
    struct pmm_space *sp = &s_pmm;
    /* Another CPU holds the lock only for one bounded scan chunk; a lock this
     * CPU leaked is never released. So a bounded wait separates the two. */
    uint64_t flags = local_irq_save();
    uint64_t spins;

    for (spins = 0; spins < 100000000ull; spins++) {
        if (__atomic_exchange_n(&sp->lock, 1u, __ATOMIC_ACQUIRE) == 0u) {
            __atomic_store_n(&sp->lock, 0u, __ATOMIC_RELEASE);
            local_irq_restore(flags);
            return 1;
        }
        __builtin_ia32_pause();
    }
    local_irq_restore(flags);
    return 0;
}

int pmm_test_free_observe_retake(uintptr_t addr, int *seen_free)
{
    struct pmm_space *sp = &s_pmm;
    uint64_t frame = (uint64_t)addr / PMM_FRAME_SIZE;
    uint64_t flags;
    int owned;

    *seen_free = 0;
    if (frame >= sp->total)
        return 0;
    flags = pmm_lock(sp);
    if (sp->run_tree && sp->run_leaf_frames > 0u)
        pmm_run_materialize_leaf(sp, (uint32_t)(frame / sp->run_leaf_frames), (uint32_t *)0);
    owned = bitmap_test(sp, frame) ? 1 : 0;
    if (owned) {
        bitmap_clear(sp, frame);
        *seen_free = frame_is_free_locked(sp, frame);   /* pmm_frame_is_free's own read */
        bitmap_set(sp, frame);
    }
    pmm_unlock(sp, flags);
    return owned;
}

const void *pmm_test_bitmap(void)
{
    struct pmm_space *sp = &s_pmm;
    return sp->bitmap;
}
#endif

boot_result_t pmm_init(void)
{
    struct pmm_space *sp = &s_pmm;
    uint64_t highest_addr = 0;
    uint32_t i;
    uintptr_t kernel_start_phys;
    uintptr_t kernel_end_phys;
    uintptr_t bitmap_base;
    uintptr_t bitmap_end;

    /* Warn if bootloader truncated the memory map (S6) */
    if (g_boot_info.mmap_truncated)
        klog(LOG_WARN, "mm",
             "PMM: memory map truncated by bootloader (%u of %u+ entries)",
             (uint64_t)g_boot_info.mmap_count,
             (uint64_t)BOOT_MMAP_MAX_ENTRIES);

    /* Warn if bootloader found quirky descriptors (S12) */
    if (g_boot_info.mmap_quirks)
        klog(LOG_WARN, "mm",
             "PMM: memory map had quirky descriptors (stripped by bootloader)");

    /* Fail-closed consumer-side validation. The bootloader
     * normalizes and bounds the map, but PMM must not trust the
     * post-handoff contents: a corrupt same-version BOOTX64.EFI, a
     * memory clobber after Phase 0, or a future producer bug could
     * deliver mmap_count > BOOT_MMAP_MAX_ENTRIES (out-of-bounds
     * read) or a base+length pair that wraps past UINT64_MAX (bogus
     * highest_addr / free-region selection), or a free range laid over
     * a reserved one. Validate all three before consuming. */
    if (g_boot_info.mmap_count > BOOT_MMAP_MAX_ENTRIES) {
        klog(LOG_ERROR, "mm",
             "PMM: mmap_count %u exceeds BOOT_MMAP_MAX_ENTRIES %u "
             "(corrupt boot_info)",
             (uint64_t)g_boot_info.mmap_count,
             (uint64_t)BOOT_MMAP_MAX_ENTRIES);
        boot_halt("pmm_init: mmap_count exceeds cap");
    }
    for (i = 0; i < g_boot_info.mmap_count; i++) {
        uint64_t base = g_boot_info.mmap[i].base_addr;
        uint64_t length = g_boot_info.mmap[i].length;
        if (length == 0)
            continue;  /* zero-length entry is benign; just skipped */
        if (base + length < base) {
            klog(LOG_ERROR, "mm",
                 "PMM: mmap[%u] base=0x%lx length=0x%lx wraps past "
                 "UINT64_MAX (corrupt boot_info)",
                 (uint64_t)i,
                 base,
                 length);
            boot_halt("pmm_init: mmap entry wraps");
        }
    }
    if (!pmm_map_ordered((const struct boot_mmap_entry *)g_boot_info.mmap, g_boot_info.mmap_count))
        boot_halt("pmm_init: mmap entries overlap");

    /* Step 1: Find the highest usable physical address.
     *
     * Only consider memory types that represent actual RAM (conventional,
     * loader, boot-services).  MMIO and runtime-services regions can have
     * addresses well above physical RAM (e.g. 0xFED40000) -- including
     * them would make the bitmap cover the MMIO hole and pmm_alloc would
     * hand out non-existent pages.
     *
     * A WARM-UPDATE EXTENT DELIBERATELY DOES NOT RAISE THIS CEILING. The
     * decision is recorded here because the alternative looks free: adding
     * BOOT_MMAP_WARM_UPDATE to the scan would put a staged carveout above the
     * highest conventional region inside the bitmap, which is the only reason
     * such a region is not representable today.
     *
     * It is refused on two grounds. BOOT_MMAP_WARM_UPDATE is numerically 15
     * and so is EfiUnacceptedMemoryType (UEFI 2.9 onward, sect. 7.2.1), and
     * the loader stores the firmware type verbatim, so a scan keyed on 15
     * would also stretch the bitmap over memory a confidential-computing
     * platform requires the OS to ACCEPT before use -- native unaccepted RAM
     * silently reclassified as staged kernel state. And it is not needed:
     * every pmm_alloc_* path is bounded by total_frames, so a frame ABOVE the
     * ceiling can never be handed out either. Being outside the bitmap costs
     * such a region nothing but a reservation entry that marks nothing; what
     * it genuinely needs is to be ADDRESSABLE, which the direct map
     * decides. Reclassifying safely needs producer-side provenance the handoff
     * does not carry yet -- the warm-kernel-update runtime's outgoing-kernel
     * staging area owns it
     * (todo/03-memory-concurrency/TODO-11-warm-kernel-update-runtime.md).
     */
    for (i = 0; i < g_boot_info.mmap_count; i++) {
        uint32_t utype = g_boot_info.mmap[i].uefi_memory_type;
        if (utype == UEFI_MMAP_CONVENTIONAL ||
            utype == UEFI_MMAP_LOADER_CODE ||
            utype == UEFI_MMAP_LOADER_DATA ||
            utype == UEFI_MMAP_BOOT_SERVICES_CODE ||
            utype == UEFI_MMAP_BOOT_SERVICES_DATA) {
            uint64_t region_end;
            region_end = g_boot_info.mmap[i].base_addr +
                         g_boot_info.mmap[i].length;
            if (region_end > highest_addr)
                highest_addr = region_end;
        }
    }

    /* Cap at 4 GiB for now (what 32-bit DMA can reach) */
    if (highest_addr > PMM_PHYS_ADDR_CAP)
        highest_addr = PMM_PHYS_ADDR_CAP;

    /* Step 2: Calculate bitmap dimensions */
    sp->total = highest_addr / PMM_FRAME_SIZE;
    bitmap_size = (sp->total + 7) / 8;    /* round up to whole bytes */

    /* Memory nobody owns: conventional, and clear of every range that is kept. What
     * follows the kernel image may be firmware's (OVMF keeps ACPI NVS at 0x800000), so
     * the bitmap is not simply put there. The highest range, because low memory is what
     * pmm_alloc_* hands out first and what devices with short addresses need. */
    kernel_start_phys = (uintptr_t)kimage_phys_start();
    kernel_end_phys = (uintptr_t)kimage_phys_end();
    {
        enum boot_reserved_error br_err = BOOT_RESERVED_ERR_OK;
        if (boot_reserved_populate_from_info((const struct boot_info *)&g_boot_info, &br_err) != BOOT_OK) {
            klog(LOG_FATAL, "mm",
                 "PMM: boot_reserved populate failed (err=%u); "
                 "bootloader/kernel disagree on a retained region",
                 (uint64_t)br_err);
            return BOOT_FATAL;
        }
        struct boot_span keep[PMM_BITMAP_KEEP_MAX];
        uint64_t at = pmm_bitmap_place(
            (const struct boot_mmap_entry *)g_boot_info.mmap, g_boot_info.mmap_count,
            (bitmap_size + PMM_FRAME_SIZE - 1) & ~((uint64_t)PMM_FRAME_SIZE - 1),
            keep, pmm_bitmap_keep(keep));
        if (at == 0) {
            klog(LOG_FATAL, "mm", "PMM: no free RAM below 4 GiB holds the %lu byte bitmap",
                 bitmap_size);
            return BOOT_FATAL;
        }
        sp->bitmap = (uint8_t *)mm_phys_to_hhdm(at);
        if (sp->bitmap == (uint8_t *)0) {
            klog(LOG_FATAL, "mm", "PMM: the bitmap's 0x%lx is outside the direct map", at);
            return BOOT_FATAL;
        }
        bitmap_base = (uintptr_t)at;
    }
    bitmap_end = bitmap_base + bitmap_size;

    /* Page-align bitmap_end for cleanliness */
    bitmap_end = (bitmap_end + PMM_FRAME_SIZE - 1) & ~((uintptr_t)PMM_FRAME_SIZE - 1);
    klog(LOG_INFO, "mm", "PMM: frame bitmap at 0x%lx..0x%lx",
         (uint64_t)bitmap_base, (uint64_t)bitmap_end);

    /* BEFORE THE FIRST BITMAP WRITE: the loader-owned kernel boot stack
     * (TODO-10 sec32) must be disjoint from the kernel image and from the
     * bitmap extent computed just above. This CPU is standing on that run;
     * the Step 3 fill below writes 0xFF over [bitmap_base, bitmap_end), so
     * a run placed there would have its saved return state overwritten before
     * any later check could report it (an earlier form of this check sat
     * after the fill, which is exactly that failure). The reserved-table
     * payload predicate skips every kind but PAYLOAD, so nothing else compares
     * the run against these two ranges; boot_stack_validate already refuses
     * the low 1 MiB and the user PT window. boot_stack_init ran at
     * boot_hw.c:156, so the run is validated by now. */
    {
        const struct boot_stack_info *ks = boot_stack_get();
        if (ks != (const struct boot_stack_info *)0 && ks->valid) {
            if (boot_stack_overlaps(ks, (uint64_t)kernel_start_phys,
                                    (uint64_t)(kernel_end_phys - kernel_start_phys))) {
                klog(LOG_FATAL, "mm",
                     "PMM: kernel boot stack 0x%lx+0x%lx intersects the "
                     "kernel image [0x%lx, 0x%lx)",
                     ks->base, ks->size, (uint64_t)kernel_start_phys, (uint64_t)kernel_end_phys);
                return BOOT_FATAL;
            }
            if (boot_stack_overlaps(ks, (uint64_t)bitmap_base,
                                    (uint64_t)(bitmap_end - bitmap_base))) {
                klog(LOG_FATAL, "mm",
                     "PMM: kernel boot stack 0x%lx+0x%lx intersects the "
                     "PMM bitmap [0x%lx, 0x%lx)",
                     ks->base, ks->size, (uint64_t)bitmap_base,
                     (uint64_t)bitmap_end);
                return BOOT_FATAL;
            }
        }
    }

    /* Step 3: Mark ALL frames as used (safe default) */
    for (i = 0; i < bitmap_size; i++)
        sp->bitmap[i] = 0xFF;
    sp->used = sp->total;

    /* Step 4: Walk memory map and free usable regions using UEFI memory types.
     *
     * Free (usable by OS):
     *   - EfiConventionalMemory  (7) -- free RAM
     *   - EfiLoaderCode/Data     (1,2) -- bootloader memory, reclaimable after boot
     *   - EfiBootServicesCode/Data (3,4) -- reclaimable after ExitBootServices()
     *
     * Reserved (stays used):
     *   - EfiRuntimeServicesCode/Data (5,6) -- must preserve for runtime services
     *   - EfiACPIReclaimMemory   (9) -- ACPI tables (keep for now)
     *   - EfiACPIMemoryNVS      (10) -- ACPI firmware working memory
     *   - EfiMemoryMappedIO     (11) -- device MMIO
     *   - EfiMemoryMappedIOPort (12) -- device MMIO port space
     *   - EfiReservedMemoryType  (0) -- firmware reserved
     *   - EfiUnusableMemory      (8) -- bad RAM
     */
    for (i = 0; i < g_boot_info.mmap_count; i++) {
        uint32_t utype = g_boot_info.mmap[i].uefi_memory_type;
        if (utype == UEFI_MMAP_CONVENTIONAL ||
            utype == UEFI_MMAP_LOADER_CODE ||
            utype == UEFI_MMAP_LOADER_DATA ||
            utype == UEFI_MMAP_BOOT_SERVICES_CODE ||
            utype == UEFI_MMAP_BOOT_SERVICES_DATA) {
            pmm_mark_region_free(
                (uintptr_t)g_boot_info.mmap[i].base_addr,
                g_boot_info.mmap[i].length
            );
        }
        /* All other types stay marked as used (the safe default from Step 3) */
    }

    /* Step 5: Re-reserve critical regions */

    /* First 1 MiB: BIOS, IVT, BDA, VGA, legacy area */
    pmm_mark_region_used(0, 0x100000);

    /* Kernel image: its load address to its end (kimage.h) */
    pmm_mark_region_used(kernel_start_phys, kernel_end_phys - kernel_start_phys);

    /* Bitmap itself */
    pmm_mark_region_used(bitmap_base, bitmap_end - bitmap_base);

    /* User PT window (USER_PT_WINDOW_BASE .. USER_PT_WINDOW_END): the FULL
     * 2 MiB huge page containing the user ELF range, not just USER_ELF_SIZE.
     * The kernel root still maps it at its physical address, with a guard page
     * at the ELF range's end, so reserve the whole physical window so pmm_alloc_* never hands any of it out. */
    pmm_mark_region_used(USER_PT_WINDOW_BASE, USER_PT_WINDOW_SIZE);

    /* Runtime verify: confirm first and last frames of the window are
     * reserved. If these aren't set, pmm_alloc_contiguous could hand out
     * user-window memory. */
    {
        uint64_t first_frame = USER_PT_WINDOW_BASE / PMM_FRAME_SIZE;
        uint64_t last_frame  = (USER_PT_WINDOW_END - PMM_FRAME_SIZE) / PMM_FRAME_SIZE;
        if (!bitmap_test(sp, first_frame) || !bitmap_test(sp, last_frame)) {
            klog(LOG_FATAL, "PMM",
                 "User PT window 0x%x-0x%x not reserved in bitmap!",
                 (uint64_t)USER_PT_WINDOW_BASE, (uint64_t)USER_PT_WINDOW_END);
        }
    }

    /* bone authoritative pass that
     * captures every boot_info-derived retained region (struct boot_info,
     * USB DMA + scratchpad, TPM event log, framebuffer, UEFI runtime
     * memory, typed payloads with FLAG_RESERVED), detects overlap,
     * and applies to the PMM bitmap. Replaces the previous inline USB
     * DMA reservation block. */
    {
        /* boot_payload_validate ran before PMM init and cross-checked
         * payloads against boot_info/USB/TPM/FB/rt_mmap. It could not
         * see the PMM-internal reservations that depend on RAM size
         * (bitmap extent) or the user PT window. Check now before apply
         * so a bootloader-loaded payload that happens to land on the
         * bitmap or the user PT window fails boot with a clear
         * diagnostic, rather than silently getting clobbered by the
         * bitmap initializer or vanishing under a user CR3. The window
         * is the FULL 2 MiB PD entry (matches pmm_mark_region_used
         * above), not just USER_ELF_SIZE -- a payload at 0x900000 is
         * equally unsafe. */
        if (boot_reserved_check_payloads_disjoint(0ull, 0x100000ull,
                                                  "low_mem_1mb") != 0u ||
            boot_reserved_check_payloads_disjoint((uint64_t)kernel_start_phys,
                                                  (uint64_t)(kernel_end_phys - kernel_start_phys),
                                                  "kernel_image") != 0u ||
            boot_reserved_check_payloads_disjoint((uint64_t)bitmap_base,
                                                  (uint64_t)(bitmap_end - bitmap_base),
                                                  "pmm_bitmap") != 0u ||
            boot_reserved_check_payloads_disjoint((uint64_t)USER_PT_WINDOW_BASE,
                                                  (uint64_t)USER_PT_WINDOW_SIZE,
                                                  "user_pt_window") != 0u) {
            klog(LOG_FATAL, "mm",
                 "PMM: payload range collides with PMM-internal region");
            return BOOT_FATAL;
        }
        boot_reserved_apply();
        boot_reserved_log();
        /* Opt-in (boot.conf uki_digest=1): hashing a full-size signed
         * payload costs boot time on every boot for a log line, so only a
         * diagnostic or test boot pays it. */
        if (g_boot_info.config.uki_digest != 0u)
            boot_reserved_log_uki_digests();
    }

    /* ACCEPTANCE CHECK for the loader-owned kernel boot stack (TODO-10
     * sec32). Everything above is the mechanism; this is the PROOF, and it is
     * the point of the section: a boot that happens to survive is not
     * evidence that the allocator avoided the running stack, because the
     * placement that makes it survive is luck no emulator disturbs.
     *
     * Ask the bitmap directly whether the frames of the run are marked used.
     * It cannot pass by accident: step 4 above freed every LoaderCode/Data
     * region a moment ago, so the only thing that can have re-marked them is
     * the boot_reserved entry naming the run.
     *
     * EVERY frame of the published run is swept, not just the one holding the
     * current RSP. A single-frame probe proves the allocator is off the byte
     * this CPU happens to be standing on and says nothing about the other 63
     * frames of a 256 KiB run -- and the frames that matter most are the ones
     * further DOWN, which the stack has not reached yet and which vmm_init and
     * heap_init are about to allocate from. The RSP frame is checked
     * separately afterwards because it is the one claim that stays true even
     * if the published bounds are wrong: it is measured, not published. */
    {
        uint64_t rsp_now;
        const struct boot_stack_info *ks = boot_stack_get();
        __asm__ volatile ("movq %%rsp, %0" : "=r"(rsp_now));

        if (ks != (const struct boot_stack_info *)0 && ks->valid) {
            uint64_t f = ks->base / PMM_FRAME_SIZE;
            uint64_t f_end = (ks->base + ks->size) / PMM_FRAME_SIZE;
            for (; f < f_end; f++) {
                if (frame_allocatable_locked(sp, f)) {
                    klog(LOG_FATAL, "mm",
                         "PMM: kernel boot stack frame %lu (0x%lx) of run "
                         "0x%lx+0x%lx is ALLOCATABLE -- vmm_init and heap_init "
                         "would allocate the run this CPU is standing on",
                         f, f * (uint64_t)PMM_FRAME_SIZE, ks->base, ks->size);
                    return BOOT_FATAL;
                }
            }
            klog(LOG_INFO, "mm",
                 "PMM: kernel boot stack run 0x%lx+0x%lx is reserved "
                 "(%lu frames)",
                 ks->base, ks->size, f_end - (ks->base / PMM_FRAME_SIZE));
        }

        {
            /* The kernel runs on the direct-map alias of the run, so the
             * frames under RSP are its HHDM translation. A RSP outside the
             * direct map translates to 0, frame 0, which pmm_init reserved:
             * the stack-contains check in boot_stack_init refuses that case
             * long before here. */
            uint64_t rsp_phys = mm_hhdm_to_phys((const void *)(uintptr_t)rsp_now);
            uint64_t f_lo = (rsp_phys - 8u) / PMM_FRAME_SIZE;
            uint64_t f_hi = rsp_phys / PMM_FRAME_SIZE;
            if (frame_allocatable_locked(sp, f_lo) || frame_allocatable_locked(sp, f_hi)) {
                klog(LOG_FATAL, "mm",
                     "PMM: live kernel stack at 0x%lx is ALLOCATABLE (frames "
                     "%lu/%lu of %lu) -- vmm_init and heap_init would allocate "
                     "the memory this CPU is standing on",
                     rsp_now, f_lo, f_hi, (uint64_t)sp->total);
                return BOOT_FATAL;
            }
            klog(LOG_INFO, "mm",
                 "PMM: live kernel stack at 0x%lx is reserved (frame %lu)",
                 rsp_now, f_hi);
        }
    }

    /* Build coherent hierarchical run-availability tree once all boot
     * reservations are applied so contiguous allocations never scan all of
     * memory in one IRQ-off hold. */
    pmm_run_tree_init(sp, s_pmm_run_tree, PMM_RUN_TREE_LEAVES);

    /* Log UEFI memory map summary */
    klog(LOG_INFO, "UEFI", "Memory map: %u MB RAM, %u descriptors",
           (uint64_t)(sp->total * PMM_FRAME_SIZE / (1024 * 1024)),
           (uint64_t)g_boot_info.mmap_count);

    klog(LOG_INFO, "mm", "PMM: %u MiB total, %u MiB free (%u/%u frames)",
           (uint64_t)(sp->total * PMM_FRAME_SIZE / (1024 * 1024)),
           (uint64_t)((sp->total - sp->used) * PMM_FRAME_SIZE / (1024 * 1024)),
           sp->total - sp->used,
           sp->total);

    return (sp->total > 0 && sp->total > sp->used) ? BOOT_OK : BOOT_FATAL;
}

#ifdef KERNEL_TESTS
/* Aggregate count across all CPUs of pmm_alloc_* calls that were forced
 * to return 0 by the fault-injection hook. Updated with __atomic ops so
 * tests on either CPU read a coherent value. */
static uint64_t s_pmm_fault_injections;

/* Check the per-CPU pmm-fault gate. Returns 1 if the current call should
 * be forced to return 0 (and updates per-CPU bookkeeping), 0 otherwise.
 * Same gate set as the kmalloc hook:
 *   - IRQL must be PASSIVE_LEVEL.
 *   - Task filter: non-zero kmalloc_fail_task_pid restricts firings.
 *   - Max-injections cap: fired_counter < max (or max == 0).
 *   - Countdown: --countdown == 0 triggers fire.
 * On fire, increments s_pmm_fault_injections + fired_counter. */
static int pmm_fault_should_fire(void)
{
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return 0;

    /* Site mode first, without touching the per-CPU countdown -- see the
     * matching comment in heap.c's gate for why the two modes are disjoint
     * rather than layered. */
    if (fault_site_claim(FI_ALLOC_PMM)) {
        __atomic_fetch_add(&s_pmm_fault_injections, 1ull, __ATOMIC_RELAXED);
        return 1;
    }

    struct per_cpu_data *pc = smp_this_cpu();
    if (!pc || !pc->pmm_alloc_fail_countdown)
        return 0;

    if (pc->pmm_alloc_fail_task_pid != 0) {
        struct task *t = task_current();
        if (!t || t->pid != pc->pmm_alloc_fail_task_pid)
            return 0;
    }
    if (pc->pmm_alloc_fail_max_injections != 0 &&
        pc->pmm_alloc_fail_fired_counter >=
            pc->pmm_alloc_fail_max_injections) {
        return 0;
    }
    if (--pc->pmm_alloc_fail_countdown != 0)
        return 0;

    __atomic_fetch_add(&s_pmm_fault_injections, 1ull, __ATOMIC_RELAXED);
    pc->pmm_alloc_fail_fired_counter++;
    /* auto-reload for multi-fire: see the heap-side comment. */
    if (pc->pmm_alloc_fail_max_injections != 0 &&
        pc->pmm_alloc_fail_fired_counter <
            pc->pmm_alloc_fail_max_injections) {
        pc->pmm_alloc_fail_countdown = 1;
    }
    return 1;
}

/* Fragmented memory as one thread sees it: every run of at least
 * s_pmm_fail_runs_min frames that calling (task, tid) asks for fails, while
 * single frames and every other task's or thread's runs are served. */
static const struct task *s_pmm_fail_runs_task;
static uint32_t s_pmm_fail_runs_tid;
static uint64_t s_pmm_fail_runs_min;

static int pmm_run_fault(uint64_t count)
{
    const struct task *t = __atomic_load_n(&s_pmm_fail_runs_task, __ATOMIC_ACQUIRE);
    struct thread *thr;
    uint32_t cur_tid;

    if (!t || count < __atomic_load_n(&s_pmm_fail_runs_min, __ATOMIC_RELAXED) || task_current() != t)
        return 0;
    thr = thread_current();
    cur_tid = thr ? thr->id : 0u;
    if (cur_tid != __atomic_load_n(&s_pmm_fail_runs_tid, __ATOMIC_RELAXED))
        return 0;
    __atomic_fetch_add(&s_pmm_fault_injections, 1ull, __ATOMIC_RELAXED);
    return 1;
}

void pmm_alloc_fail_runs_set(const struct task *task, uint64_t min_frames)
{
    struct thread *thr = thread_current();
    __atomic_store_n(&s_pmm_fail_runs_min, min_frames, __ATOMIC_RELAXED);
    __atomic_store_n(&s_pmm_fail_runs_tid, thr ? thr->id : 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&s_pmm_fail_runs_task, task, __ATOMIC_RELEASE);
}
void pmm_alloc_fail_runs_clear(void)
{
    __atomic_store_n(&s_pmm_fail_runs_task, (const struct task *)0, __ATOMIC_RELEASE);
}

void pmm_alloc_fail_countdown_set(uint32_t n)
{
    smp_this_cpu()->pmm_alloc_fail_countdown = n;
}
void pmm_alloc_fail_countdown_clear(void)
{
    smp_this_cpu()->pmm_alloc_fail_countdown = 0;
}
void pmm_alloc_fail_next(void)
{
    smp_this_cpu()->pmm_alloc_fail_countdown = 1;
}
uint64_t pmm_alloc_fail_injections_triggered(void)
{
    return __atomic_load_n(&s_pmm_fault_injections, __ATOMIC_RELAXED);
}
void pmm_alloc_fail_task_filter_set(uint32_t task_pid)
{
    struct per_cpu_data *pc = smp_this_cpu();
    pc->pmm_alloc_fail_task_pid     = task_pid;
    pc->pmm_alloc_fail_fired_counter = 0;
}
void pmm_alloc_fail_task_filter_clear(void)
{
    smp_this_cpu()->pmm_alloc_fail_task_pid = 0;
}
void pmm_alloc_fail_max_injections_set(uint32_t max)
{
    struct per_cpu_data *pc = smp_this_cpu();
    pc->pmm_alloc_fail_max_injections = max;
    pc->pmm_alloc_fail_fired_counter  = 0;
}
void pmm_alloc_fail_max_injections_clear(void)
{
    struct per_cpu_data *pc = smp_this_cpu();
    pc->pmm_alloc_fail_max_injections = 0;
    pc->pmm_alloc_fail_fired_counter  = 0;
}
uint32_t pmm_alloc_fail_fired_counter(void)
{
    return smp_this_cpu()->pmm_alloc_fail_fired_counter;
}
#endif /* KERNEL_TESTS */

#ifdef KERNEL_TESTS
/* Frames one test task allocates and releases while it records, so a test
 * judges exactly the frames its own operation took and gave back. Only the
 * recording task on the recording CPU, in thread context, is counted: another
 * CPU's worker or an interrupt allocating meanwhile is not the operation
 * under test. Each release retires one outstanding allocation of that frame,
 * so allocate, free, allocate again leaves the second one outstanding.
 * Written under the PMM lock. */
#define PMM_TRACK_MAX 32u
static struct {
    const struct task *task;
    uint32_t cpu;
    uint32_t nalloc, nout;
    int overflow;
    uint64_t out[PMM_TRACK_MAX];
} s_track;

static void track_note(int is_free, uint64_t frame)
{
    const struct per_cpu_data *pc;
    uint32_t i;

    if (!s_track.task || task_current() != s_track.task)
        return;
    pc = smp_this_cpu();
    if (!pc || pc->cpu_id != s_track.cpu || KeGetCurrentIrql() > DISPATCH_LEVEL ||
        dpc_routine_running())
        return;
    if (is_free) {
        for (i = 0; i < s_track.nout; i++)
            if (s_track.out[i] == frame) {
                s_track.out[i] = s_track.out[--s_track.nout];
                break;
            }
        return;
    }
    s_track.nalloc++;
    if (s_track.nout < PMM_TRACK_MAX)
        s_track.out[s_track.nout++] = frame;
    else
        s_track.overflow = 1;
}

void pmm_test_track_begin(void)
{
    struct pmm_space *sp = &s_pmm;
    const struct per_cpu_data *pc = smp_this_cpu();
    uint64_t flags = pmm_lock(sp);

    s_track.nalloc = s_track.nout = 0;
    s_track.overflow = 0;
    s_track.cpu = pc ? pc->cpu_id : 0u;
    s_track.task = task_current();
    pmm_unlock(sp, flags);
}

void pmm_test_track_feed(int is_free, uint64_t frame)
{
    struct pmm_space *sp = &s_pmm;
    uint64_t flags = pmm_lock(sp);

    track_note(is_free, frame);
    pmm_unlock(sp, flags);
}

uint32_t pmm_test_track_outstanding(void)
{
    struct pmm_space *sp = &s_pmm;
    uint64_t flags = pmm_lock(sp);
    uint32_t n = s_track.nout;

    pmm_unlock(sp, flags);
    return n;
}

int pmm_test_track_end(uint32_t *nalloc_out)
{
    struct pmm_space *sp = &s_pmm;
    uint64_t flags = pmm_lock(sp);
    int balanced = !s_track.overflow && s_track.nout == 0u;

    s_track.task = (const struct task *)0;
    if (nalloc_out)
        *nalloc_out = s_track.nalloc;
    pmm_unlock(sp, flags);
    return balanced;
}
#define TRACK_NOTE(is_free, frame) track_note((is_free), (frame))
#else
#define TRACK_NOTE(is_free, frame) ((void)0)
#endif

uintptr_t pmm_alloc_frame(void)
{
    struct pmm_space *sp = &s_pmm;
    uint64_t f, flags;

#ifdef KERNEL_TESTS
    /* Test-only hook: forced-failure path leaves the bitmap unaltered,
     * so tests observe a real OOM shape on return. See
     * pmm_fault_should_fire() for the gate set. */
    if (pmm_fault_should_fire())
        return 0;
#endif

    /* At most PMM_SCAN_CHUNK_FRAMES are read per hold: on a miss the hint
     * moves past the chunk (every frame below it is used now), the lock is
     * released, and the search resumes from the hint, which a free made
     * meanwhile may have lowered. */
    flags = pmm_lock(sp);
    if (sp->run_tree) {
        /* O(log C) jump directly to the first leaf with a free frame without
         * materializing unrelated lazy_used leaves. */
        f = pmm_run_find_in_tree(sp, sp->hint, sp->total, 1ull);
        if (f >= sp->total) {
            sp->hint = sp->total;
            pmm_unlock(sp, flags);
            return 0;   /* out of memory */
        }
    } else {
        for (;;) {
            uint64_t from = sp->hint;
            uint64_t limit = sp->total - from > PMM_SCAN_CHUNK_FRAMES
                           ? from + PMM_SCAN_CHUNK_FRAMES : sp->total;

            f = find_free_from(sp, from, limit);
            if (f < limit)
                break;
            if (sp->hint == from)
                sp->hint = limit;
            if (limit >= sp->total) {
                pmm_unlock(sp, flags);
                return 0;   /* out of memory */
            }
            pmm_unlock(sp, flags);
            flags = pmm_lock(sp);
        }
    }
    bitmap_set(sp, f);
    used_add(sp, 1);
    sp->hint = f + 1u;
    pmm_run_update_range(sp, f, f + 1u, 1);
    TRACK_NOTE(0, f);
    pmm_unlock(sp, flags);
    return f * PMM_FRAME_SIZE;
}

/* Allocate N contiguous physical frames by scanning the bitmap for a run */
uintptr_t pmm_alloc_contiguous(uint64_t count)
{
    if (count == 0) return 0;
    /* count==1 delegates to pmm_alloc_frame, which runs its own
     * fault-inject check -- avoids double-decrementing the countdown
     * for a single-frame call routed through _contiguous. */
    if (count == 1) return pmm_alloc_frame();
    return pmm_alloc_contiguous_in(0, PMM_PHYS_ADDR_CAP, count);
}

/* The scan of pmm_alloc_contiguous_in with its per-hold chunk as a
 * parameter: production passes PMM_SCAN_CHUNK_FRAMES, a test passes a small
 * chunk for its own call only. `between` and `obs` are for tests: `between`
 * runs after each unlock with the candidate run being read (physical address,
 * ~0 when none) and how many of its frames were read; `obs` records the
 * scan's reads and failed rechecks. Production passes NULL for both. */
#ifndef KERNEL_TESTS
struct pmm_scan_obs {
    uint64_t reach;
    uint32_t recheck_fail;
    uint64_t lower_hint;
};
#endif
typedef void (*pmm_between_holds_fn)(void *ctx, uint64_t cand_phys, uint64_t seen);

#ifdef KERNEL_TESTS
#define SCAN_OBS_ON(obs)  (sp->read_obs = (obs) ? &(obs)->reach : (uint64_t *)0)
#define SCAN_OBS_OFF()    (sp->read_obs = (uint64_t *)0)
#else
#define SCAN_OBS_ON(obs)  ((void)(obs))
#define SCAN_OBS_OFF()    ((void)0)
#endif

static uintptr_t contiguous_scan(struct pmm_space *sp, uint64_t lo, uint64_t hi, uint64_t count, uint64_t chunk,
                                 pmm_between_holds_fn between, void *ctx,
                                 struct pmm_scan_obs *obs)
{
    uint64_t run_start = lo / PMM_FRAME_SIZE + (lo % PMM_FRAME_SIZE != 0);
    uint64_t end = hi / PMM_FRAME_SIZE < sp->total ? hi / PMM_FRAME_SIZE : sp->total;
    uint64_t f, cand, flags, hold_from, gen;
    uint32_t restarts = 0;

    if (count == 0) return 0;

#ifdef KERNEL_TESTS
    if (sp == &s_pmm && (pmm_fault_should_fire() || pmm_run_fault(count)))
        return 0;
#endif

    if (run_start >= end || count > end - run_start)
        return 0;   /* the interval cannot hold the run at all */

    /* Each lock hold scans at most PMM_SCAN_CHUNK_FRAMES of the interval,
     * jumping from free frame to the next used one a 64-bit word at a time,
     * and claims nothing provisionally. A run is taken only when it is seen
     * whole, in the hold that sees its end (Q88). Frames read in that hold
     * cannot have changed; the part read under earlier holds (below
     * hold_from) is checked again first, so a frame another CPU took while
     * the lock was released is never handed out twice, and a request that
     * fails has never held a frame some other allocation needed. */
    flags = pmm_lock(sp);
    sp->last_hold_steps = 0u;
    SCAN_OBS_ON(obs);
    /* A test can lower the hint in this same hold: it stays a valid lower
     * bound on the free frames, and no other allocator can move it between
     * the change and the read. */
    if (obs && obs->lower_hint < sp->hint)
        sp->hint = obs->lower_hint;
    if (count > sp->total - __atomic_load_n(&sp->used, __ATOMIC_RELAXED)) {
        SCAN_OBS_OFF();
        pmm_unlock(sp, flags);
        return 0;   /* not that many free frames anywhere */
    }
    gen = sp->gen;
    f = run_start > sp->hint ? run_start : sp->hint;

    /* Fast coherent hierarchical query when no chunked-scan test hooks are
     * active: finds an exact run or proves coherent exhaustion in O(log C +
     * leaf_words) within one bounded IRQ-off hold, with zero provisional
     * ownership and zero whole-memory scans. */
    if (sp->run_tree && !between && !obs) {
        cand = pmm_run_find_in_tree(sp, f, end, count);
        if (cand < end) {
            set_run(sp, cand, count);
            if (sp->hint >= cand && sp->hint < cand + count)
                sp->hint = cand + count;
            SCAN_OBS_OFF();
            pmm_unlock(sp, flags);
            return cand * PMM_FRAME_SIZE;
        }
        SCAN_OBS_OFF();
        pmm_unlock(sp, flags);
        return 0;
    }

    hold_from = f;
    cand = end;   /* no candidate run yet */
rescan:
    while (f < end) {
        uint64_t limit = (end - f > chunk) ? f + chunk : end;

        pmm_run_materialize_range(sp, f, limit);
        while (f < limit) {
            uint64_t stop, used;

            if (cand == end) {
                f = find_free_from(sp, f, limit);
                if (f >= limit)
                    break;
                cand = f;
            }
            if (end - cand < count) {
                f = end;   /* no run of `count` fits above here */
                break;
            }
            stop = cand + count < limit ? cand + count : limit;
            used = find_used_from(sp, f, stop);
            if (used < stop) {
                cand = end;
                f = used + 1u;
                continue;
            }
            f = stop;
            if (f != cand + count)
                continue;
            if (cand < hold_from) {
                /* Read in part under an earlier hold: find the LAST frame
                 * taken since. Every frame above it is now known free in
                 * this hold, so it stays the start of the next candidate
                 * and the search goes on from the run's old end instead of
                 * reading the run again (at most one recheck per hold). */
                uint64_t rend = hold_from < cand + count ? hold_from : cand + count;

                pmm_run_materialize_range(sp, cand, rend);
                used = find_used_last(sp, cand, rend);
                if (used < rend) {
                    if (obs)
                        obs->recheck_fail++;
                    cand = used + 1u;
                    hold_from = cand;
                    if (end - cand < count) {
                        f = end;
                        break;
                    }
                    continue;
                }
            }
            set_run(sp, cand, count);
            if (sp->hint >= cand && sp->hint < cand + count)
                sp->hint = cand + count;
            SCAN_OBS_OFF();
            pmm_unlock(sp, flags);
            return cand * PMM_FRAME_SIZE;
        }
        if (f >= end)
            break;
        SCAN_OBS_OFF();
        pmm_unlock(sp, flags);   /* let interrupts and other allocators in */
        if (between)
            between(ctx, cand != end ? cand * PMM_FRAME_SIZE : ~0ULL, cand != end ? f - cand : 0);
        flags = pmm_lock(sp);
        SCAN_OBS_ON(obs);
        hold_from = f;
    }
    /* Nothing found, but a frame was released while the lock was dropped:
     * it may have completed a run behind the cursor, which the search would
     * otherwise report as exhaustion. Search again from the hint, a bounded
     * number of times, each in fresh holds. The last search, if releases
     * still raced the others, runs in ONE hold over the whole interval, so
     * nothing moves during it and its "no run" is exact (Q88 addendum: a
     * bounded hold, one bitmap pass, reached only under release churn). */
    if (sp->gen != gen && restarts <= PMM_SCAN_RESTARTS) {
        restarts++;
        SCAN_OBS_OFF();
        pmm_unlock(sp, flags);
        flags = pmm_lock(sp);
        SCAN_OBS_ON(obs);
        gen = sp->gen;
        f = run_start > sp->hint ? run_start : sp->hint;
        hold_from = f;
        cand = end;
        if (restarts > PMM_SCAN_RESTARTS) {
            /* Coherent final check via hierarchical run tree: proves exact
             * availability or exhaustion in O(log C + leaf_words) without
             * ever scanning all of memory in one IRQ-off hold. */
            if (sp->run_tree) {
                cand = pmm_run_find_in_tree(sp, f, end, count);
                if (cand < end) {
                    set_run(sp, cand, count);
                    if (sp->hint >= cand && sp->hint < cand + count)
                        sp->hint = cand + count;
                    SCAN_OBS_OFF();
                    pmm_unlock(sp, flags);
                    return cand * PMM_FRAME_SIZE;
                }
                SCAN_OBS_OFF();
                pmm_unlock(sp, flags);
                return 0;
            }
            chunk = end;   /* fallback only if run_tree is absent */
        }
        goto rescan;
    }
    SCAN_OBS_OFF();
    pmm_unlock(sp, flags);

    return 0;   /* no contiguous block large enough */
}

uintptr_t pmm_alloc_contiguous_in(uint64_t lo, uint64_t hi, uint64_t count)
{
    struct pmm_space *sp = &s_pmm;
    return contiguous_scan(sp, lo, hi, count, PMM_SCAN_CHUNK_FRAMES, (pmm_between_holds_fn)0, NULL,
                           (struct pmm_scan_obs *)0);
}

#ifdef KERNEL_TESTS
uintptr_t pmm_test_contiguous_chunked(uint64_t count, uint64_t chunk,
                                      void (*between)(void *ctx, uint64_t cand_phys,
                                                      uint64_t seen),
                                      void *ctx, struct pmm_scan_obs *obs)
{
    struct pmm_space *sp = &s_pmm;
    if (obs) {
        obs->reach = 0;
        obs->recheck_fail = 0;
        obs->lower_hint = ~0ULL;
    }
    return contiguous_scan(sp, 0, ~0ULL, count, chunk ? chunk : 1u, between, ctx, obs);
}

#endif

/* Symmetric counterpart to pmm_alloc_contiguous(). Frees each frame in the run
 * individually: pmm_free_frame() releases exactly one frame, so a caller
 * rolling back an N-frame pool with a single call leaks N-1 frames. */
#define PMM_FREE_BATCH_FRAMES 512u   /* frames cleared per lock hold */

static uint64_t free_run(struct pmm_space *sp, uintptr_t base, uint64_t count)
{
    uint64_t first = base / PMM_FRAME_SIZE, f, stop, released = 0;

    if (count == 0 || first >= sp->total)
        return 0;
    stop = sp->total - first < count ? sp->total : first + count;
    /* Frames are cleared in bounded batches, one lock hold, used-count update
     * and hint update per batch; a frame not in use is skipped, as
     * pmm_free_frame skips it. */
    for (f = first; f < stop;) {
        uint64_t lim = stop - f > PMM_FREE_BATCH_FRAMES ? f + PMM_FREE_BATCH_FRAMES : stop;
        uint64_t n = 0, lowest = lim, flags = pmm_lock(sp);

        pmm_run_materialize_range(sp, f, lim);
        for (; f < lim; f++) {
            if (!bitmap_test(sp, f))
                continue;
            bitmap_clear(sp, f);
            if (f < lowest)
                lowest = f;
            n++;
            if (sp == &s_pmm)
                TRACK_NOTE(1, f);
        }
        if (n) {
            used_sub(sp, n);
            if (lowest < sp->hint)
                sp->hint = lowest;
            pmm_run_update_range(sp, lowest, lim, 0);
        }
        pmm_unlock(sp, flags);
        released += n;
    }
    return released;
}

uint64_t pmm_free_contiguous(uintptr_t base, uint64_t count)
{
    uint64_t released;

    if (!base)
        return 0;
    released = free_run(&s_pmm, base, count);
    if (released > 0)
        mm_pressure_notify_frames_freed(released);
    return released;
}

#ifdef KERNEL_TESTS
void pmm_test_space_init(struct pmm_space *sp, uint8_t *bm, uint64_t nframes)
{
    uint64_t f;

    sp->bitmap = bm;
    sp->total = nframes;
    sp->used = 0;
    sp->hint = nframes;
    sp->gen = 0;
    sp->lock = 0;
    sp->run_tree = (struct pmm_run_node *)0;
    sp->run_leaves = 0u;
    sp->run_leaf_frames = 0u;
    sp->last_hold_steps = 0u;
    sp->read_obs = (uint64_t *)0;
    for (f = 0; f < nframes; f++) {
        if (bm[f / 8] & (uint8_t)(1 << (f % 8)))
            sp->used++;
        else if (sp->hint == nframes)
            sp->hint = f;
    }
    pmm_run_tree_init(sp, s_pmm_test_run_tree, PMM_RUN_TREE_LEAVES);
}

uint32_t pmm_test_space_last_hold_steps(const struct pmm_space *sp)
{
    return sp ? sp->last_hold_steps : 0u;
}

uintptr_t pmm_test_space_scan(struct pmm_space *sp, uint64_t lo, uint64_t hi, uint64_t count,
                              uint64_t chunk,
                              void (*between)(void *ctx, uint64_t cand_phys, uint64_t seen),
                              void *ctx, struct pmm_scan_obs *obs)
{
    if (obs) {
        obs->reach = 0;
        obs->recheck_fail = 0;
    }
    return contiguous_scan(sp, lo, hi, count, chunk ? chunk : 1u, between, ctx, obs);
}

uintptr_t pmm_test_space_take(struct pmm_space *sp, uint64_t lo, uint64_t hi, uint64_t count)
{
    return contiguous_scan(sp, lo, hi, count, PMM_SCAN_CHUNK_FRAMES, (pmm_between_holds_fn)0,
                           NULL, (struct pmm_scan_obs *)0);
}

uint64_t pmm_test_space_free(struct pmm_space *sp, uintptr_t base, uint64_t count)
{
    return free_run(sp, base, count);
}

int pmm_test_space_frame_is_free(struct pmm_space *sp, uintptr_t addr)
{
    uint64_t frame = addr / PMM_FRAME_SIZE, flags;
    int is_free;

    flags = pmm_lock(sp);
    is_free = frame_allocatable_locked(sp, frame);
    pmm_unlock(sp, flags);
    return is_free;
}
#endif

/* The direct-map view of a run just taken from `sp`, or NULL with the WHOLE
 * run given back when `extent_ok` refuses the extent or the view cannot be
 * formed: never a single frame. */
static void *hhdm_view_or_release(struct pmm_space *sp, uintptr_t phys, uint64_t pages,
                                  int (*extent_ok)(uint64_t phys, uint64_t bytes))
{
    void *virt;

    if (!extent_ok((uint64_t)phys, pages * PMM_FRAME_SIZE)) {
        free_run(sp, phys, pages);
        return (void *)0;
    }
    virt = mm_phys_to_hhdm((uint64_t)phys);
    if (!virt)
        free_run(sp, phys, pages);
    return virt;
}

#ifdef KERNEL_TESTS
void *pmm_test_space_hhdm_view(struct pmm_space *sp, uintptr_t phys, uint64_t pages,
                               int (*extent_ok)(uint64_t phys, uint64_t bytes))
{
    return hhdm_view_or_release(sp, phys, pages, extent_ok);
}
#endif

/* Back a large kernel pool with contiguous frames reached through the HHDM.
 * Validates the WHOLE extent (mm_phys_extent_in_hhdm), not just the base: a
 * multi-frame run can start inside the direct-map window and end past its top,
 * which would leave the pool's tail aliasing nothing. On any failure after the
 * frames are taken, the full run is released -- never a single pmm_free_frame. */
void *pmm_alloc_pages_hhdm(uint64_t bytes, uintptr_t *out_phys,
                           uint64_t *out_pages)
{
    uint64_t pages;
    uintptr_t phys;
    void *virt;

    if (bytes == 0)
        return (void *)0;

    /* Round up to whole frames; reject a size whose rounding would wrap. */
    if (bytes > (uint64_t)-1 - (PMM_FRAME_SIZE - 1))
        return (void *)0;
    pages = (bytes + PMM_FRAME_SIZE - 1) / PMM_FRAME_SIZE;

    phys = pmm_alloc_contiguous(pages);
    if (!phys)
        return (void *)0;

    virt = hhdm_view_or_release(&s_pmm, phys, pages, mm_phys_extent_in_hhdm);
    if (!virt)
        return (void *)0;

    if (out_phys)  *out_phys  = phys;
    if (out_pages) *out_pages = pages;
    return virt;
}

static uint64_t s_run_failures;

void *pmm_alloc_run(uint64_t pages)
{
    void *run = pages > (uint64_t)-1 / PMM_FRAME_SIZE
        ? (void *)0 : pmm_alloc_pages_hhdm(pages * PMM_FRAME_SIZE, (uintptr_t *)0, (uint64_t *)0);

    if (!run)
        __atomic_fetch_add(&s_run_failures, 1u, __ATOMIC_RELAXED);
    return run;
}

uint64_t pmm_run_failures(void)
{
    return __atomic_load_n(&s_run_failures, __ATOMIC_RELAXED);
}

void pmm_free_run(const void *run, uint64_t pages)
{
    uint64_t phys = mm_hhdm_to_phys(run);

    if (phys)
        (void)pmm_free_contiguous(phys, pages);
}

int pmm_free_frame(uintptr_t addr)
{
    struct pmm_space *sp = &s_pmm;
    uint64_t frame = addr / PMM_FRAME_SIZE;
    uint64_t flags;
    int released = 0;

    if (frame >= sp->total)
        return 0;

    flags = pmm_lock(sp);
    if (sp->run_tree && sp->run_leaf_frames > 0u)
        pmm_run_materialize_leaf(sp, (uint32_t)(frame / sp->run_leaf_frames), (uint32_t *)0);
    if (bitmap_test(sp, frame)) {
        bitmap_clear(sp, frame);
        used_sub(sp, 1);
        released = 1;
        if (frame < sp->hint)
            sp->hint = frame;
        pmm_run_update_range(sp, frame, frame + 1u, 0);
        TRACK_NOTE(1, frame);
    }
    pmm_unlock(sp, flags);
    if (released)
        mm_pressure_notify_frames_freed(1ULL);
    return released;
}


int pmm_frame_is_free(uintptr_t addr)
{
    struct pmm_space *sp = &s_pmm;
    uint64_t frame = (uint64_t)addr / PMM_FRAME_SIZE;
    uint64_t flags;
    int is_free;

    if (frame >= sp->total)
        return 0;
    flags = pmm_lock(sp);
    is_free = frame_is_free_locked(sp, frame);
    pmm_unlock(sp, flags);
    return is_free;
}

uint64_t pmm_get_total_frames(void)
{
    struct pmm_space *sp = &s_pmm;
    return sp->total;
}

uint64_t pmm_get_used_frames(void)
{
    struct pmm_space *sp = &s_pmm;
    return __atomic_load_n(&sp->used, __ATOMIC_RELAXED);
}

uint64_t pmm_get_free_frames(void)
{
    struct pmm_space *sp = &s_pmm;
    return sp->total - __atomic_load_n(&sp->used, __ATOMIC_RELAXED);
}
