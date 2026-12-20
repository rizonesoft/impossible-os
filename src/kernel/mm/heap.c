/* ============================================================================
 * heap.c -- Kernel Heap Allocator
 *
 * First-fit free-list allocator with coalescing of adjacent free blocks.
 *
 * The heap uses contiguous physical frames from the PMM, accessed via
 * the direct map.
 * This avoids conflicts with the 2 MiB huge pages in the page tables.
 *
 * Each block has a 48-byte combined header carrying the allocator fields
 * (size, next, is_free) plus hardening fields (cookie, req_size, pool tag,
 * front/back redzones). Free blocks are linked in memory order; on kfree()
 * adjacent free blocks are coalesced. kfree/krealloc validate the header
 * (O(1) block-start bitmap membership, cookie, redzones) and raise
 * BUGCHECK_IOS_HEAP_CORRUPTION on a wild free / smash / over-underflow.
 * ============================================================================ */

#include "kernel/mm/heap.h"
#include "kernel/config.h"
#include "kernel/mm/pmm.h"
#include "kernel/mm/vmm.h"
#include "kernel/klog.h"
#include "kernel/bugcheck.h"        /* KeBugCheckEx on heap-corruption detection */
#include "kernel/sched/spinlock.h"  /* irqsave heap lock for SMP-safe alloc/free */
#include "kernel/sched/irql.h"      /* KeGetCurrentIrql -- PASSIVE_LEVEL growth gate */
#include "kernel/sched/workqueue.h" /* caller-owned sys_wq item for deferred growth log */
#include "registry.h"               /* RegGetValue for HKLM\SYSTEM\Memory\HeapMaxMiB */
#ifdef KERNEL_TESTS
#include "kernel/smp.h"             /* smp_this_cpu() for per-CPU countdown */
#include "kernel/sched/task.h"      /* task_current() for task-filter gate */
#endif

/* Heap size and segment constants */
#define HEAP_PAGE_SIZE         4096ULL
#define HEAP_SEG_DEFAULT_PAGES 64ULL                   /* 256 KiB initial + growth quantum */
#define HEAP_DEFAULT_MAX_MIB   ((uint64_t)HEAP_DEFAULT_MAX_MIB_VALUE) /* default cap, heap.h */
#define HEAP_MIN_MAX_MIB       1ULL                    /* minimum configurable cap */
#define HEAP_MAX_MAX_MIB       256ULL                  /* maximum configurable cap */
#define HEAP_MIB_BYTES         (1024ULL * 1024ULL)
#define HEAP_SEG_CANARY_RESERVE 16ULL                  /* 16-aligned tail slot holding 8B canary */

/* Block header -- sits before every allocation.
 *
 * One combined header carries BOTH the allocator control fields
 * (size/next/is_free, used by split/coalesce/kfree/krealloc) AND the
 * hardening fields (cookie/req_size/redzone_front). The hardening fields
 * are only meaningful while a block is allocated; free blocks need only
 * the allocator metadata, so split/coalesce do not touch them.
 *
 * The layout is exactly 48 bytes (a multiple of 16) so that the returned
 * user pointer (block + HEADER_SIZE) inherits the page-aligned heap base's
 * 16-byte alignment for every block (split preserves it: HEADER_SIZE and
 * all request sizes are 16-aligned). `redzone_front` is the LAST field so
 * it sits immediately before the user data and catches header underflow. */
struct block_header {
    uint64_t size;             /* data area size (NOT incl header); allocator-critical */
    struct block_header *next; /* next block in memory order; allocator-critical */
    uint64_t cookie;           /* HEAP_COOKIE_SECRET ^ (uintptr_t)header; 0 while free */
    uint64_t req_size;         /* caller-requested size; locates back redzone + wipe len */
    uint32_t tag;              /* pool tag (kmalloc_tagged); 0 = untagged */
    uint8_t  is_free;          /* 1 = free, 0 = allocated */
    uint8_t  scrubbing;        /* 1 = one free owns this block and is scrubbing it */
    uint8_t  _pad[2];          /* explicit pad to keep redzone_front 8-aligned */
    uint64_t redzone_front;    /* HEAP_REDZONE_FRONT; last field -> precedes user data */
};

#define HEADER_SIZE  sizeof(struct block_header)

_Static_assert(sizeof(struct block_header) == 48,
    "heap block_header must be 48 bytes (combined allocator + hardening header)");
_Static_assert(sizeof(struct block_header) % 16 == 0,
    "heap header size must be a multiple of 16 so kmalloc returns 16-aligned pointers");
_Static_assert(__builtin_offsetof(struct block_header, redzone_front) == 40,
    "redzone_front must be the trailing header field, immediately before user data");
_Static_assert(__builtin_offsetof(struct block_header, size) == 0,
    "allocator-critical: size must stay at offset 0 (block_split/coalesce assume it)");
_Static_assert(__builtin_offsetof(struct block_header, next) == 8,
    "allocator-critical: next must stay at offset 8 (free-list walk assumes it)");

/* Hardening sentinels. The cookie XORs a fixed secret with the block
 * address so a corrupted/forged/wild header is caught on kfree; the two
 * redzones bracket the user region to catch underflow (front) and overflow
 * (back). Fixed-magic secret is used because the heap is live in boot
 * Phase 0, before the CSPRNG (Phase 1) can supply per-boot entropy. */
#define HEAP_COOKIE_SECRET     0xDEADBEEFC0FFEE01ULL
#define HEAP_REDZONE_FRONT     0xFEFEFEFEFEFEFEFEULL  /* underflow sentinel */
#define HEAP_REDZONE_BACK      0xBDBDBDBDBDBDBDBDULL  /* overflow sentinel */
#define HEAP_REDZONE_BACK_SIZE 8u                     /* bytes after user data */
/* Sanity cap rejected before any size + overhead arithmetic, so the
 * (req + HEADER_SIZE + redzone) computation can never wrap a size_t. Far
 * above any real kernel allocation, far below SIZE_MAX. */
#define KMALLOC_MAX            (256u * 1024u * 1024u)

/* Zero every user region on allocation (Linux CONFIG_INIT_ON_ALLOC parity).
 * Compile-time knob: define to 0 to disable on perf-critical builds. */
#ifndef HEAP_INIT_ON_ALLOC
#define HEAP_INIT_ON_ALLOC 1
#endif

/* Scrub freed user data before returning a block to the pool, so freed
 * secrets do not linger.
 *
 * On by default since 2026-11-07. Two things held it off: a filesystem
 * use-after-free, fixed 2026-09-03, and the kernel image ceiling, which ended
 * 2026-11-07. The scrub runs with s_heap_lock dropped, because a request can be
 * as large as KMALLOC_MAX and a framebuffer-sized surface is a real one: see
 * heap_free_scrubbed().
 *
 * The bug it used to surface, kept because the scrub is what made it
 * DETERMINISTIC rather than a rare misread: both branches of `ixfs_finddir`
 * held a `struct ixfs_dir_entry *` aliasing into a freed block and read
 * `d_inode` through it AFTER the free. With the scrub on, that read is
 * reliably 0, and a lookup for inode 0 then resolved to a retired vnode-cache
 * slot, so cmd.exe loaded as an empty file. Fixed in
 * `src/kernel/fs/ixfs/ixfs_ops.c` (read the inode number before the free) and
 * `src/kernel/fs/ixfs/ixfs_inode.c` (reject inode 0 and out-of-range inodes).
 *
 * The earlier version of this comment blamed "a vnode/inode carrying i_size
 * read after free". That was wrong twice over: no vnode or inode struct is
 * ever freed on that path, and the field read through the dangling pointer
 * was `d_inode`, not `i_size`. Recorded rather than quietly deleted, because
 * the misdescription is a large part of why the bug survived -- it sent
 * readers to the vnode cache lifetime instead of a local scratch buffer. */
#ifndef HEAP_ZERO_ON_FREE
#define HEAP_ZERO_ON_FREE 1
#endif

/* Minimum usable block size (avoid tiny fragments) */
#define MIN_BLOCK_SIZE       16
#define HEAP_BITMAP_GRANULE  MIN_BLOCK_SIZE   /* block starts are 16-aligned */

/* Dynamic heap segment header -- embedded at offset 0 of each segment's HHDM
 * backing run, followed immediately by the segment's own block-start shadow
 * bitmap, then the 16-byte-aligned block arena, and a trailing 8-byte
 * RDRAND-seeded canary word.
 *
 * Segments form an append-only singly-linked list (published with
 * __ATOMIC_RELEASE, walked lock-free with __ATOMIC_ACQUIRE in heap_owns()).
 * Each segment owns its own block_header list (first_block) whose tail has
 * next == NULL so coalescing and krealloc in-place merges never cross
 * non-contiguous segment boundaries. */
struct heap_segment {
    uintptr_t            base;        /* HHDM start of usable block arena (16-aligned) */
    uint64_t             size;        /* usable block arena bytes (16-aligned) */
    uintptr_t            raw_phys;    /* physical base from pmm_alloc_contiguous */
    uint64_t             raw_pages;   /* physical pages owned (excluding initial guard) */
    uint64_t            *bitmap;      /* L0 per-segment block-start bitmap (1 bit / 16 B) */
    uint64_t            *bm_l1;       /* L1 summary bitmap (1 bit / 64 L0 bits = 1 KiB) */
    uint64_t            *bm_l2;       /* L2 summary bitmap (1 bit / 64 L1 bits = 64 KiB) */
    uint64_t             bm_l3;       /* L3 summary word (1 bit / L2 word = 4 MiB, covers 256 MiB) */
    uint64_t             bitmap_bits; /* usable_size / HEAP_BITMAP_GRANULE */
    uint64_t            *canary_ptr;  /* trailing 8-byte segment canary address */
    uint64_t             canary_val;  /* RDRAND-seeded expected canary value */
    struct block_header *first_block; /* head of this segment's block list */
    struct heap_segment *next;        /* append-only next segment pointer */
    uint32_t             seg_idx;     /* O(1) index into s_seg_table */
    uint32_t             _pad;
};

/* O(1) segment index table sized for the full supported 256 MiB / 256 KiB =
 * 1024 minimum-sized segments, allocated from PMM in heap_init() (zero BSS). */
#define HEAP_SEG_TABLE_MAX ((uint32_t)((HEAP_MAX_MAX_MIB * HEAP_MIB_BYTES) / \
                                       (HEAP_SEG_DEFAULT_PAGES * HEAP_PAGE_SIZE)))
static struct heap_segment **s_seg_table;
/* Segments ordered by base address, for the O(log n) lookup free and realloc
 * do under s_heap_lock. Written only under the lock; lock-free readers
 * (heap_owns) walk the published list instead. Segments are never removed. */
static struct heap_segment **s_seg_by_base;
static uint32_t             s_seg_by_base_n;
static int                  s_seg_by_base_partial;  /* a segment missed the index */
static struct heap_segment *s_seg_head;
static struct heap_segment *s_seg_tail;
static uint32_t             s_seg_count;
static uint64_t             s_heap_grow_events;  /* segments added since boot */
static uint64_t             total_heap_size;
static uint64_t             used_bytes;
static uint64_t             requested_bytes;    /* what callers asked for, of used_bytes */
static uint64_t             s_heap_max_bytes = HEAP_DEFAULT_MAX_MIB * HEAP_MIB_BYTES;
static uint64_t             s_seg_canary_secret;

/* Hybrid O(1) exact small bins + O(log N) best-fit randomized Treap (protected
 * by s_heap_lock):
 * - Small free blocks (16..496 B, 16-byte aligned): 31 exact 16-byte bins
 *   (s_small_bins[0..30], s_small_mask) -> loop-free O(1) exact best-fit.
 * - Large free blocks (>= 512 B): intrusive randomized Treap (s_large_root)
 *   keyed by (size, addr) with deterministic address-hash priority -> exact
 *   best-fit in O(log N) with zero false OOMs after arbitrary removals and
 *   zero premature splitting of larger extents.
 * While a block is free (is_free==1, cookie==0), req_size/redzone_front/tag
 * store left(next)/right(prev)/seg_idx so struct block_header stays 48 bytes
 * and freed payloads remain zeroed. */
#define HEAP_SMALL_BINS     31U   /* bins 0..30 => sizes 16..496 bytes */
#define HEAP_SMALL_MAX_SIZE 496ULL
static struct block_header *s_small_bins[HEAP_SMALL_BINS];
static uint32_t             s_small_mask;
static struct block_header *s_large_root;
static uint64_t             s_free_bytes_total;

static inline struct block_header *heap_free_next(const struct block_header *b)
{
    return (struct block_header *)(uintptr_t)b->req_size;
}

static inline struct block_header *heap_free_prev(const struct block_header *b)
{
    return (struct block_header *)(uintptr_t)b->redzone_front;
}

static inline void heap_set_free_next(struct block_header *b,
                                      struct block_header *nxt)
{
    b->req_size = (uint64_t)(uintptr_t)nxt;
}

static inline void heap_set_free_prev(struct block_header *b,
                                      struct block_header *prv)
{
    b->redzone_front = (uint64_t)(uintptr_t)prv;
}

static inline uint64_t heap_treap_prio(const struct block_header *b)
{
    uint64_t x = ((uint64_t)(uintptr_t)b) ^ s_seg_canary_secret;
    x ^= x >> 33;
    x *= 0xFF51AFD7ED558CCDULL;
    x ^= x >> 33;
    return x;
}

static inline int heap_treap_lt(const struct block_header *a,
                                const struct block_header *b)
{
    return (a->size < b->size) ||
           (a->size == b->size && (uintptr_t)a < (uintptr_t)b);
}

static inline void heap_treap_set_child(struct block_header *parent,
                                        int is_right,
                                        struct block_header *child)
{
    if (!parent)
        s_large_root = child;
    else if (is_right)
        heap_set_free_prev(parent, child);
    else
        heap_set_free_next(parent, child);
}

/* Top-down iterative Treap insert (zero recursion, O(log N)).
 * Left child lives in req_size (free_next); right child in redzone_front (free_prev). */
static void heap_treap_insert(struct block_header *node)
{
    struct block_header *parent = (struct block_header *)0;
    struct block_header *cur = s_large_root;
    int is_right = 0;
    uint64_t nprio = heap_treap_prio(node);
    struct block_header *L = (struct block_header *)0;
    struct block_header *R = (struct block_header *)0;
    struct block_header *l_tail = (struct block_header *)0;
    struct block_header *r_tail = (struct block_header *)0;

    while (cur && heap_treap_prio(cur) >= nprio) {
        parent = cur;
        if (heap_treap_lt(node, cur)) {
            is_right = 0;
            cur = heap_free_next(cur);
        } else {
            is_right = 1;
            cur = heap_free_prev(cur);
        }
    }

    /* Split subtree rooted at `cur` into L (< node) and R (> node). */
    while (cur) {
        if (heap_treap_lt(cur, node)) {
            struct block_header *nxt = heap_free_prev(cur);
            if (!l_tail)
                L = cur;
            else
                heap_set_free_prev(l_tail, cur);
            l_tail = cur;
            cur = nxt;
        } else {
            struct block_header *nxt = heap_free_next(cur);
            if (!r_tail)
                R = cur;
            else
                heap_set_free_next(r_tail, cur);
            r_tail = cur;
            cur = nxt;
        }
    }
    if (l_tail)
        heap_set_free_prev(l_tail, (struct block_header *)0);
    if (r_tail)
        heap_set_free_next(r_tail, (struct block_header *)0);

    heap_set_free_next(node, L);
    heap_set_free_prev(node, R);
    heap_treap_set_child(parent, is_right, node);
}

/* Top-down iterative Treap remove (zero recursion, O(log N)). */
static void heap_treap_remove(struct block_header *node)
{
    struct block_header *parent = (struct block_header *)0;
    struct block_header *cur = s_large_root;
    struct block_header *L;
    struct block_header *R;
    int is_right = 0;

    while (cur && cur != node) {
        parent = cur;
        if (heap_treap_lt(node, cur)) {
            is_right = 0;
            cur = heap_free_next(cur);
        } else {
            is_right = 1;
            cur = heap_free_prev(cur);
        }
    }
    if (!cur)
        return;

    L = heap_free_next(node);
    R = heap_free_prev(node);
    while (L && R) {
        if (heap_treap_prio(L) >= heap_treap_prio(R)) {
            heap_treap_set_child(parent, is_right, L);
            parent   = L;
            is_right = 1;
            L        = heap_free_prev(L);
        } else {
            heap_treap_set_child(parent, is_right, R);
            parent   = R;
            is_right = 0;
            R        = heap_free_next(R);
        }
    }
    heap_treap_set_child(parent, is_right, L ? L : R);
    heap_set_free_next(node, (struct block_header *)0);
    heap_set_free_prev(node, (struct block_header *)0);
}

/* Exact best-fit search AND removal in the large Treap in a single walk
 * (zero recursion, O(log N)). Keeps the parent link during descent so no
 * second root-to-node walk is needed to unlink `best`. */
static struct block_header *heap_treap_take_best_fit(size_t need)
{
    struct block_header *cur = s_large_root;
    struct block_header *parent = (struct block_header *)0;
    int is_right = 0;
    struct block_header *best = (struct block_header *)0;
    struct block_header *best_parent = (struct block_header *)0;
    int best_is_right = 0;
    struct block_header *L;
    struct block_header *R;

    while (cur) {
        if (cur->size >= need) {
            best          = cur;
            best_parent   = parent;
            best_is_right = is_right;
            parent        = cur;
            is_right      = 0;
            cur           = heap_free_next(cur);
        } else {
            parent        = cur;
            is_right      = 1;
            cur           = heap_free_prev(cur);
        }
    }
    if (!best)
        return (struct block_header *)0;

    if (!best->is_free || best->cookie != 0 || best->size < need)
        return (struct block_header *)0;

    L = heap_free_next(best);
    R = heap_free_prev(best);
    while (L && R) {
        if (heap_treap_prio(L) >= heap_treap_prio(R)) {
            heap_treap_set_child(best_parent, best_is_right, L);
            best_parent   = L;
            best_is_right = 1;
            L             = heap_free_prev(L);
        } else {
            heap_treap_set_child(best_parent, best_is_right, R);
            best_parent   = R;
            best_is_right = 0;
            R             = heap_free_next(R);
        }
    }
    heap_treap_set_child(best_parent, best_is_right, L ? L : R);
    heap_set_free_next(best, (struct block_header *)0);
    heap_set_free_prev(best, (struct block_header *)0);
    s_free_bytes_total -= best->size;
    return best;
}

static void heap_freelist_insert(const struct heap_segment *seg,
                                 struct block_header *b)
{
    b->tag = seg->seg_idx;
    s_free_bytes_total += b->size;

    if (b->size <= HEAP_SMALL_MAX_SIZE) {
        uint32_t bin = (b->size <= 16ULL) ? 0U : (uint32_t)((b->size - 1ULL) >> 4);
        struct block_header *head = s_small_bins[bin];
        heap_set_free_prev(b, (struct block_header *)0);
        heap_set_free_next(b, head);
        if (head)
            heap_set_free_prev(head, b);
        s_small_bins[bin] = b;
        s_small_mask |= (1U << bin);
    } else {
        heap_treap_insert(b);
    }
}

static void heap_freelist_remove(struct block_header *b)
{
    s_free_bytes_total -= b->size;

    if (b->size <= HEAP_SMALL_MAX_SIZE) {
        uint32_t bin = (b->size <= 16ULL) ? 0U : (uint32_t)((b->size - 1ULL) >> 4);
        struct block_header *prv = heap_free_prev(b);
        struct block_header *nxt = heap_free_next(b);
        if (prv)
            heap_set_free_next(prv, nxt);
        else
            s_small_bins[bin] = nxt;
        if (nxt)
            heap_set_free_prev(nxt, prv);
        if (!s_small_bins[bin])
            s_small_mask &= ~(1U << bin);
        heap_set_free_prev(b, (struct block_header *)0);
        heap_set_free_next(b, (struct block_header *)0);
    } else {
        heap_treap_remove(b);
    }
}

static inline uint64_t heap_bm_index(const struct heap_segment *seg,
                                     const struct block_header *b)
{
    return ((uintptr_t)b - seg->base) / HEAP_BITMAP_GRANULE;
}
static inline void heap_bm_set(struct heap_segment *seg,
                               const struct block_header *b)
{
    uint64_t i = heap_bm_index(seg, b);
    if (i < seg->bitmap_bits) {
        uint64_t w0 = i >> 6;
        uint64_t w1 = w0 >> 6;
        uint64_t w2 = w1 >> 6;
        seg->bitmap[w0] |= (1ULL << (i & 63ULL));
        seg->bm_l1[w1]  |= (1ULL << (w0 & 63ULL));
        seg->bm_l2[w2]  |= (1ULL << (w1 & 63ULL));
        if (w2 < 64ULL)
            seg->bm_l3  |= (1ULL << w2);
    }
}
static inline void heap_bm_clear(struct heap_segment *seg,
                                 const struct block_header *b)
{
    uint64_t i = heap_bm_index(seg, b);
    if (i < seg->bitmap_bits) {
        uint64_t w0 = i >> 6;
        seg->bitmap[w0] &= ~(1ULL << (i & 63ULL));
        if (seg->bitmap[w0] == 0ULL) {
            uint64_t w1 = w0 >> 6;
            seg->bm_l1[w1] &= ~(1ULL << (w0 & 63ULL));
            if (seg->bm_l1[w1] == 0ULL) {
                uint64_t w2 = w1 >> 6;
                seg->bm_l2[w2] &= ~(1ULL << (w1 & 63ULL));
                if (seg->bm_l2[w2] == 0ULL && w2 < 64ULL)
                    seg->bm_l3 &= ~(1ULL << w2);
            }
        }
    }
}
static inline int heap_bm_test(const struct heap_segment *seg,
                               const struct block_header *b)
{
    uint64_t i = heap_bm_index(seg, b);
    if (i >= seg->bitmap_bits)
        return 0;
    return (int)((seg->bitmap[i >> 6] >> (i & 63)) & 1u);
}

/* Lock-free segment lookup: segments are append-only and never freed once
 * published with __ATOMIC_RELEASE on s_seg_head / seg->next. */
static struct heap_segment *heap_find_segment(const void *ptr)
{
    uintptr_t addr = (uintptr_t)ptr;
    struct heap_segment *seg = __atomic_load_n(&s_seg_head, __ATOMIC_ACQUIRE);

    while (seg) {
        if (addr >= seg->base && addr < seg->base + seg->size)
            return seg;
        seg = __atomic_load_n(&seg->next, __ATOMIC_ACQUIRE);
    }
    return (struct heap_segment *)0;
}

/* Record a newly published segment in the by-base index. Caller holds
 * s_heap_lock. Growth is rare and the index holds at most HEAP_SEG_TABLE_MAX
 * entries, so the shift is bounded. */
static void heap_seg_index_insert_locked(struct heap_segment *seg)
{
    uint32_t lo = 0U, hi = s_seg_by_base_n, i;

    if (!s_seg_by_base || s_seg_by_base_n >= HEAP_SEG_TABLE_MAX) {
        s_seg_by_base_partial = 1;
        return;
    }
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2U;
        if (s_seg_by_base[mid]->base < seg->base)
            lo = mid + 1U;
        else
            hi = mid;
    }
    for (i = s_seg_by_base_n; i > lo; i--)
        s_seg_by_base[i] = s_seg_by_base[i - 1U];
    s_seg_by_base[lo] = seg;
    s_seg_by_base_n++;
}

/* Segment lookup for callers holding s_heap_lock: binary search of the
 * by-base index, or the published list when the index is incomplete. */
static struct heap_segment *heap_find_segment_locked(const void *ptr)
{
    uintptr_t addr = (uintptr_t)ptr;
    uint32_t lo = 0U, hi = s_seg_by_base_n;
    struct heap_segment *seg;

    if (s_seg_by_base_partial || !s_seg_by_base)
        return heap_find_segment(ptr);
    while (lo < hi) {                     /* first segment with base > addr */
        uint32_t mid = lo + (hi - lo) / 2U;
        if (s_seg_by_base[mid]->base <= addr)
            lo = mid + 1U;
        else
            hi = mid;
    }
    if (lo == 0U)
        return (struct heap_segment *)0;
    seg = s_seg_by_base[lo - 1U];
    return (addr < seg->base + seg->size) ? seg : (struct heap_segment *)0;
}

/* Seed per-boot segment canary secret using RDRAND when available (CPUID.1.ECX
 * bit 30), mixed with RDTSC and physical base entropy so non-RDRAND guests
 * still get a non-zero high-entropy secret. */
static uint64_t heap_seed_canary_secret(uintptr_t entropy)
{
    uint32_t eax = 1u, ebx = 0u, ecx = 0u, edx = 0u;
    uint32_t lo = 0u, hi = 0u;
    uint64_t val = 0ULL;

    __asm__ volatile ("cpuid"
                      : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx));
    if (ecx & (1u << 30)) {
        int tries;
        for (tries = 0; tries < 10; tries++) {
            unsigned char ok = 0;
            uint64_t r = 0ULL;
            __asm__ volatile ("rdrand %0; setc %1"
                              : "=r"(r), "=qm"(ok) :: "cc");
            if (ok && r != 0ULL) {
                val = r;
                break;
            }
        }
    }
    __asm__ volatile ("rdtsc" : "=a"(lo), "=d"(hi));
    val ^= (((uint64_t)hi << 32) | (uint64_t)lo) ^ ((uint64_t)entropy * 0x9E3779B97F4A7C15ULL);
    /* SplitMix64 avalanche */
    val ^= val >> 30;
    val *= 0xBF58476D1CE4E5B9ULL;
    val ^= val >> 27;
    val *= 0x94D049BB133111EBULL;
    val ^= val >> 31;
    if (val == 0ULL)
        val = 0x517CC1B727220A95ULL;
    return val;
}

/* Compute overhead bytes (segment header + 3-level bitmap + trailing canary
 * slot) for a segment of `raw_pages` 4 KiB pages. */
static uint64_t heap_segment_overhead_bytes(uint64_t raw_pages)
{
    uint64_t raw_bytes   = raw_pages * HEAP_PAGE_SIZE;
    uint64_t hdr_aligned = (sizeof(struct heap_segment) + 15ULL) & ~15ULL;
    uint64_t bm_bits_max = raw_bytes / HEAP_BITMAP_GRANULE;
    uint64_t bm_words    = (bm_bits_max + 63ULL) / 64ULL;
    uint64_t bm_l1_words = (bm_words + 63ULL) / 64ULL;
    uint64_t bm_l2_words = (bm_l1_words + 63ULL) / 64ULL;
    uint64_t bm_bytes    = ((bm_words * sizeof(uint64_t)) + 15ULL) & ~15ULL;
    uint64_t bm_l1_bytes = ((bm_l1_words * sizeof(uint64_t)) + 15ULL) & ~15ULL;
    uint64_t bm_l2_bytes = ((bm_l2_words * sizeof(uint64_t)) + 15ULL) & ~15ULL;
    return hdr_aligned + bm_bytes + bm_l1_bytes + bm_l2_bytes + HEAP_SEG_CANARY_RESERVE;
}

/* Compute raw page count (rounded up to 256 KiB = 64-page increments) needed
 * to hold a single block of `need` data bytes (plus HEADER_SIZE and segment
 * metadata/bitmap/canary). */
static uint64_t heap_pages_for_need(size_t need)
{
    uint64_t min_usable = (uint64_t)need + HEADER_SIZE;
    uint64_t raw_pages = (min_usable + HEAP_PAGE_SIZE - 1ULL) / HEAP_PAGE_SIZE;
    uint64_t pages = ((raw_pages + HEAP_SEG_DEFAULT_PAGES - 1ULL) /
                      HEAP_SEG_DEFAULT_PAGES) * HEAP_SEG_DEFAULT_PAGES;

    if (pages < HEAP_SEG_DEFAULT_PAGES)
        pages = HEAP_SEG_DEFAULT_PAGES;

    while (pages * HEAP_PAGE_SIZE <= heap_segment_overhead_bytes(pages) ||
           pages * HEAP_PAGE_SIZE - heap_segment_overhead_bytes(pages) < min_usable) {
        pages += HEAP_SEG_DEFAULT_PAGES;
    }
    return pages;
}

/* SMP serialization: kmalloc/kfree/krealloc walk and mutate the shared
 * free list + used_bytes. The lock is irqsave because kmalloc is reachable
 * from interrupt context (e.g. the RTL8139 RX ISR). */
static spinlock_t s_heap_lock = SPINLOCK_INIT;

/* Set (under s_heap_lock) the instant a corrupt/forged/wild block is
 * detected, BEFORE the lock is released for the noreturn BugCheck. Once
 * set, kmalloc/kfree/krealloc refuse to walk or mutate the known-corrupt
 * list, so no other CPU (or a same-CPU interrupt after irqrestore) can
 * touch the heap in the window before the panic owner quiesces the system.
 * volatile + lock-published so the next lock acquirer observes it. */
static volatile int s_heap_poisoned;

/* Corruption classes, reported out of the lock so the BugCheck fires after
 * the lock is released (KeBugCheckEx is noreturn and must not deadlock on
 * the heap lock if the crashdump path ever allocates). */
enum heap_fault_class {
    HEAP_FAULT_NONE = 0,
    HEAP_FAULT_WILD,           /* ptr not owned by the heap */
    HEAP_FAULT_MISALIGNED,     /* ptr not 16-aligned (not a kmalloc result) */
    HEAP_FAULT_COOKIE,         /* header cookie mismatch (forged/smashed header) */
    HEAP_FAULT_REDZONE_FRONT,  /* underflow into header */
    HEAP_FAULT_REDZONE_BACK,   /* overflow past user data */
    HEAP_FAULT_TAG,            /* kfree_tagged pool-tag mismatch */
    HEAP_FAULT_SEGMENT_CANARY, /* trailing RDRAND-seeded segment canary smashed */
};

struct heap_fault {
    enum heap_fault_class cls;
    uint64_t ptr;   /* offending user pointer */
    uint64_t got;   /* observed sentinel/cookie */
    uint64_t want;  /* expected sentinel/cookie */
};

/* Non-elidable scalar zeroizer for the FREE-scrub path: stores one 64-bit word
 * at a time with volatile byte edges so the compiler cannot elide secret wipes
 * and never emits SIMD/XMM instructions (safe from any context). */
static void __attribute__((unused)) heap_secure_zero(void *p, uint64_t n)
{
    volatile uint8_t *b = (volatile uint8_t *)p;
    while (n > 0ULL && ((uintptr_t)b & 7ULL) != 0ULL) {
        *b++ = 0U;
        n--;
    }
    {
        volatile uint64_t *w = (volatile uint64_t *)b;
        while (n >= 8ULL) {
            *w++ = 0ULL;
            n -= 8ULL;
        }
        b = (volatile uint8_t *)w;
    }
    while (n > 0ULL) {
        *b++ = 0U;
        n--;
    }
}

/* Word-wide scalar zeroizer for init-on-alloc / kmalloc_zeroed. The zero is
 * observable (the region is returned to the caller), so it need NOT be the
 * non-elidable form -- but it must stay SCALAR (no SIMD): kmalloc is
 * reachable from ISR context where the FPU/XMM state is not saved, so a
 * vector memset would corrupt user SIMD state. */
static void heap_fast_zero(void *p, uint64_t n)
{
    uint8_t *b = (uint8_t *)p;
    while (n > 0 && ((uintptr_t)b & 7u) != 0) { *b++ = 0; n--; }
    while (n >= 8) { *(uint64_t *)b = 0; b += 8; n -= 8; }
    while (n--) *b++ = 0;
}

/* Cookie for a given header address. */
static inline uint64_t heap_cookie_for(const struct block_header *h)
{
    return HEAP_COOKIE_SECRET ^ (uint64_t)(uintptr_t)h;
}

/* The back redzone sits at user + req_size, which is 8-aligned only when the
 * request is; every access goes through a byte copy so an odd request size is
 * defined behaviour, not an unaligned uint64_t dereference. */
static inline uint8_t *heap_redzone_back_at(struct block_header *block)
{
    return (uint8_t *)block + HEADER_SIZE + block->req_size;
}

static inline uint64_t heap_redzone_back_get(struct block_header *block)
{
    uint64_t v;

    __builtin_memcpy(&v, heap_redzone_back_at(block), sizeof(v));
    return v;
}

static inline void heap_redzone_back_set(struct block_header *block)
{
    uint64_t v = HEAP_REDZONE_BACK;

    __builtin_memcpy(heap_redzone_back_at(block), &v, sizeof(v));
}

/* Classify a user pointer handed back to kfree/krealloc (lock held).
 * Returns 0 = clean (allocated, all sentinels intact; *out is the header),
 *         1 = block is already free (double-free / use-after-free),
 *        -1 = corruption (f filled, *out unset).
 * Ordered so that range + alignment + header-bounds are checked with NO
 * dereference of the candidate header, so a wild/non-heap pointer never
 * faults before classification. */
/* Validate a pointer already resolved to its owning segment `seg` (lock held).
 * Reused by heap_classify() and post-scrub re-validation in heap_free_scrubbed()
 * so kfree never walks the segment list twice. */
static int heap_classify_in_seg(struct heap_segment *seg, void *ptr,
                                struct block_header **out, struct heap_fault *f)
{
    struct block_header *block;
    uint64_t got_canary;

    /* Check the owning segment's trailing RDRAND-seeded canary word. */
    got_canary = *(volatile uint64_t *)seg->canary_ptr;
    if (got_canary != seg->canary_val) {
        f->cls  = HEAP_FAULT_SEGMENT_CANARY;
        f->ptr  = (uint64_t)(uintptr_t)ptr;
        f->got  = got_canary;
        f->want = seg->canary_val;
        return -1;
    }
    /* Every kmalloc result is 16-aligned; anything else is not ours. */
    if (((uintptr_t)ptr & 15u) != 0) {
        f->cls = HEAP_FAULT_MISALIGNED;
        f->ptr = (uint64_t)(uintptr_t)ptr;
        return -1;
    }
    /* The header sits HEADER_SIZE below the user pointer; reject pointers
     * so close to the segment base that the header would precede it. */
    if ((uintptr_t)ptr < seg->base + HEADER_SIZE) {
        f->cls = HEAP_FAULT_WILD;
        f->ptr = (uint64_t)(uintptr_t)ptr;
        return -1;
    }

    block = (struct block_header *)((uint8_t *)ptr - HEADER_SIZE);

    /* Exact-membership proof in O(1): the per-segment block-start bitmap has
     * a bit set iff a real header starts at this offset. */
    if (!heap_bm_test(seg, block)) {
        f->cls = HEAP_FAULT_WILD;
        f->ptr = (uint64_t)(uintptr_t)ptr;
        return -1;
    }

    /* is_free is self-validated against the cookie. Every genuinely free
     * block carries cookie == 0 (cleared on free + on split); an allocated
     * block carries a nonzero cookie. */
    if (block->is_free) {
        if (block->cookie == 0)
            return 1;   /* genuine double-free / use-after-free (silent) */
        f->cls = HEAP_FAULT_COOKIE;   /* is_free set on an allocated block */
        f->ptr = (uint64_t)(uintptr_t)ptr;
        f->got = block->cookie;
        f->want = 0;
        return -1;
    }

    if (block->cookie != heap_cookie_for(block)) {
        f->cls = HEAP_FAULT_COOKIE;
        f->ptr = (uint64_t)(uintptr_t)ptr;
        f->got = block->cookie;
        f->want = heap_cookie_for(block);
        return -1;
    }
    if (block->req_size > block->size ||
        block->size - block->req_size < HEAP_REDZONE_BACK_SIZE) {
        f->cls = HEAP_FAULT_REDZONE_BACK;
        f->ptr = (uint64_t)(uintptr_t)ptr;
        f->got = block->req_size;
        f->want = block->size;
        return -1;
    }
    if (block->redzone_front != HEAP_REDZONE_FRONT) {
        f->cls = HEAP_FAULT_REDZONE_FRONT;
        f->ptr = (uint64_t)(uintptr_t)ptr;
        f->got = block->redzone_front;
        f->want = HEAP_REDZONE_FRONT;
        return -1;
    }
    if (heap_redzone_back_get(block) != HEAP_REDZONE_BACK) {
        f->cls = HEAP_FAULT_REDZONE_BACK;
        f->ptr = (uint64_t)(uintptr_t)ptr;
        f->got = heap_redzone_back_get(block);
        f->want = HEAP_REDZONE_BACK;
        return -1;
    }

    if (block->scrubbing)
        return 1;

    *out = block;
    return 0;
}

static int heap_classify(void *ptr, struct heap_segment **out_seg,
                         struct block_header **out, struct heap_fault *f)
{
    struct heap_segment *seg;
    int r;

    /* Not part of any heap segment (e.g. a PMM pointer or a wild value). */
    seg = heap_find_segment_locked(ptr);
    if (!seg) {
        f->cls = HEAP_FAULT_WILD;
        f->ptr = (uint64_t)(uintptr_t)ptr;
        return -1;
    }
    r = heap_classify_in_seg(seg, ptr, out, f);
    if (r == 0 && out_seg)
        *out_seg = seg;
    return r;
}

/* --- Internal: split a block if it's large enough ---
 * Inserts any newly split trailing free block into the segregated free bins. */
static void block_split(struct heap_segment *seg,
                        struct block_header *block, size_t size)
{
    if (block->size >= size + HEADER_SIZE + MIN_BLOCK_SIZE) {
        struct block_header *new_block;
        new_block = (struct block_header *)((uint8_t *)block + HEADER_SIZE + size);
        new_block->size = block->size - size - HEADER_SIZE;
        new_block->is_free = 1;
        new_block->scrubbing = 0;
        new_block->cookie = 0;   /* free blocks carry cookie == 0 (free marker) */
        new_block->next = block->next;
        heap_bm_set(seg, new_block);   /* a new block header starts here */
        heap_freelist_insert(seg, new_block);

        block->size = size;
        block->next = new_block;
    }
}

/* Locate the immediate physical predecessor of `block` within `seg` in bounded
 * O(1) via the 3-level hierarchical bitmap (L0 -> L1 -> L2), independent of
 * the preceding allocation's size. Returns NULL for the first block in `seg`. */
static struct block_header *heap_find_prev_block(const struct heap_segment *seg,
                                                 const struct block_header *block)
{
    uint64_t idx = heap_bm_index(seg, block);
    uint64_t pos;
    uint64_t w0_idx;
    uint32_t b0;
    uint64_t w0;
    uint64_t prev_idx;

    if (idx == 0ULL)
        return (struct block_header *)0;

    pos    = idx - 1ULL;
    w0_idx = pos >> 6;
    b0     = (uint32_t)(pos & 63ULL);
    w0     = seg->bitmap[w0_idx] & (~0ULL >> (63U - b0));

    if (w0 == 0ULL) {
        uint64_t pos1, w1_idx, w1;
        uint32_t b1;
        if (w0_idx == 0ULL)
            return (struct block_header *)0;
        pos1   = w0_idx - 1ULL;
        w1_idx = pos1 >> 6;
        b1     = (uint32_t)(pos1 & 63ULL);
        w1     = seg->bm_l1[w1_idx] & (~0ULL >> (63U - b1));

        if (w1 == 0ULL) {
            uint64_t pos2, w2_idx, w2;
            uint32_t b2;
            if (w1_idx == 0ULL)
                return (struct block_header *)0;
            pos2   = w1_idx - 1ULL;
            w2_idx = pos2 >> 6;
            b2     = (uint32_t)(pos2 & 63ULL);
            w2     = seg->bm_l2[w2_idx] & (~0ULL >> (63U - b2));
            if (w2 == 0ULL) {
                uint64_t w3;
                if (w2_idx == 0ULL)
                    return (struct block_header *)0;
                /* L3 summary word covers all 64 L2 words (256 MiB) in O(1). */
                w3 = seg->bm_l3 & (~0ULL >> (63U - (uint32_t)((w2_idx - 1ULL) & 63ULL)));
                if (w3 == 0ULL)
                    return (struct block_header *)0;
                w2_idx = (uint64_t)(63U - (uint32_t)__builtin_clzll(w3));
                w2     = seg->bm_l2[w2_idx];
                if (w2 == 0ULL)
                    return (struct block_header *)0;
            }
            w1_idx = (w2_idx << 6) | (uint64_t)(63U - (uint32_t)__builtin_clzll(w2));
            w1     = seg->bm_l1[w1_idx];
            if (w1 == 0ULL)
                return (struct block_header *)0;
        }
        w0_idx = (w1_idx << 6) | (uint64_t)(63U - (uint32_t)__builtin_clzll(w1));
        w0     = seg->bitmap[w0_idx];
        if (w0 == 0ULL)
            return (struct block_header *)0;
    }

    prev_idx = (w0_idx << 6) | (uint64_t)(63U - (uint32_t)__builtin_clzll(w0));
    {
        struct block_header *prv =
            (struct block_header *)(seg->base + prev_idx * HEAP_BITMAP_GRANULE);
        return (prv->next == block) ? prv : (struct block_header *)0;
    }
}

/* --- Internal: O(1) neighbor-only coalescing within ONE segment (lock held) ---
 * Checks only the immediate physical successor (`block->next`) and immediate
 * physical predecessor (from the 3-level bitmap), never scanning the segment.
 * Enforces the free-cookie invariant on any free neighbor and inserts the
 * final merged block into the segregated free bins. */
static void coalesce_block_neighbors(struct heap_segment *seg,
                                     struct block_header *block,
                                     struct heap_fault *f)
{
    struct block_header *nxt = block->next;
    struct block_header *prv;

    if (nxt && nxt->is_free) {
        if (nxt->cookie != 0) {
            f->cls  = HEAP_FAULT_COOKIE;
            f->ptr  = (uint64_t)(uintptr_t)((uint8_t *)nxt + HEADER_SIZE);
            f->got  = nxt->cookie;
            f->want = 0;
            s_heap_poisoned = 1;
            return;
        }
        heap_freelist_remove(nxt);
        heap_bm_clear(seg, nxt);
        block->size += HEADER_SIZE + nxt->size;
        block->next  = nxt->next;
    }

    prv = heap_find_prev_block(seg, block);
    if (prv && prv->is_free) {
        if (prv->cookie != 0) {
            f->cls  = HEAP_FAULT_COOKIE;
            f->ptr  = (uint64_t)(uintptr_t)((uint8_t *)prv + HEADER_SIZE);
            f->got  = prv->cookie;
            f->want = 0;
            s_heap_poisoned = 1;
            return;
        }
        heap_freelist_remove(prv);
        heap_bm_clear(seg, block);
        prv->size += HEADER_SIZE + block->size;
        prv->next  = block->next;
        block      = prv;
    }

    heap_freelist_insert(seg, block);
}

/* Initialize a newly allocated contiguous run as a self-contained heap_segment.
 * Runs OUTSIDE s_heap_lock: zeroes only metadata + 3-level bitmap + initial
 * header (kmalloc zeroes caller payload outside s_heap_lock). Returns NULL if
 * the physical range cannot be mapped in HHDM or is too small. */
static struct heap_segment *heap_init_segment(uintptr_t raw_phys, uint64_t raw_pages)
{
    uint64_t raw_bytes   = raw_pages * HEAP_PAGE_SIZE;
    uint64_t hdr_aligned = (sizeof(struct heap_segment) + 15ULL) & ~15ULL;
    uint64_t bm_bits_max = raw_bytes / HEAP_BITMAP_GRANULE;
    uint64_t bm_words    = (bm_bits_max + 63ULL) / 64ULL;
    uint64_t bm_l1_words = (bm_words + 63ULL) / 64ULL;
    uint64_t bm_l2_words = (bm_l1_words + 63ULL) / 64ULL;
    uint64_t bm_bytes    = ((bm_words * sizeof(uint64_t)) + 15ULL) & ~15ULL;
    uint64_t bm_l1_bytes = ((bm_l1_words * sizeof(uint64_t)) + 15ULL) & ~15ULL;
    uint64_t bm_l2_bytes = ((bm_l2_words * sizeof(uint64_t)) + 15ULL) & ~15ULL;
    uint64_t arena_off   = hdr_aligned + bm_bytes + bm_l1_bytes + bm_l2_bytes;
    uint64_t canary_off;
    uint64_t usable_size;
    uint8_t *virt;
    struct heap_segment *seg;
    struct block_header *first;

    if (raw_phys == 0 || raw_pages == 0)
        return (struct heap_segment *)0;
    if (raw_bytes <= arena_off + HEAP_SEG_CANARY_RESERVE + HEADER_SIZE + MIN_BLOCK_SIZE)
        return (struct heap_segment *)0;

    virt = (uint8_t *)mm_phys_to_hhdm(raw_phys);
    if (!virt)
        return (struct heap_segment *)0;

    canary_off  = raw_bytes - HEAP_SEG_CANARY_RESERVE;
    usable_size = (canary_off - arena_off) & ~15ULL;

    /* Zero segment header + 3-level per-segment bitmap + initial block header. */
    heap_fast_zero(virt, arena_off + HEADER_SIZE);

    seg              = (struct heap_segment *)virt;
    seg->base        = (uintptr_t)(virt + arena_off);
    seg->size        = usable_size;
    seg->raw_phys    = raw_phys;
    seg->raw_pages   = raw_pages;
    seg->bitmap      = (uint64_t *)(virt + hdr_aligned);
    seg->bm_l1       = (uint64_t *)(virt + hdr_aligned + bm_bytes);
    seg->bm_l2       = (uint64_t *)(virt + hdr_aligned + bm_bytes + bm_l1_bytes);
    seg->bitmap_bits = usable_size / HEAP_BITMAP_GRANULE;
    seg->canary_ptr  = (uint64_t *)(virt + canary_off);
    seg->canary_val  = s_seg_canary_secret ^ (uint64_t)seg->base;
    seg->next        = (struct heap_segment *)0;
    seg->seg_idx     = HEAP_SEG_TABLE_MAX;

    first            = (struct block_header *)seg->base;
    first->size      = usable_size - HEADER_SIZE;
    first->is_free   = 1;
    first->scrubbing = 0;
    first->cookie    = 0;
    first->next      = (struct block_header *)0;
    seg->first_block = first;

    heap_bm_set(seg, first);
    *(volatile uint64_t *)seg->canary_ptr = seg->canary_val;
    return seg;
}

boot_result_t heap_init(void)
{
    uintptr_t heap_base;
    uint64_t pages = HEAP_SEG_DEFAULT_PAGES;
    size_t i;
    int primary_ok;   /* the +1 guard frame is owned ONLY on this path */
    struct heap_segment *seg;

    s_seg_head         = (struct heap_segment *)0;
    s_seg_tail         = (struct heap_segment *)0;
    s_seg_count        = 0;
    total_heap_size    = 0;
    used_bytes         = 0;
    requested_bytes    = 0;
    s_small_mask       = 0U;
    s_large_root       = (struct block_header *)0;
    s_free_bytes_total = 0ULL;
    for (i = 0; i < HEAP_SMALL_BINS; i++)
        s_small_bins[i] = (struct block_header *)0;
    {
        /* Two tables in one run: by index, then by base address. */
        uint64_t tbl_bytes = 2ULL * (uint64_t)HEAP_SEG_TABLE_MAX * sizeof(struct heap_segment *);
        uint64_t tbl_pages = (tbl_bytes + HEAP_PAGE_SIZE - 1ULL) / HEAP_PAGE_SIZE;
        uintptr_t tbl_phys = pmm_alloc_contiguous(tbl_pages);
        if (tbl_phys) {
            s_seg_table = (struct heap_segment **)mm_phys_to_hhdm(tbl_phys);
            if (s_seg_table) {
                heap_fast_zero(s_seg_table, tbl_pages * HEAP_PAGE_SIZE);
                s_seg_by_base = s_seg_table + HEAP_SEG_TABLE_MAX;
            }
        } else {
            s_seg_table   = (struct heap_segment **)0;
            s_seg_by_base = (struct heap_segment **)0;
        }
        s_seg_by_base_n       = 0U;
        s_seg_by_base_partial = 0;
    }
    {
        const kernel_config_t *kcfg = kernel_config_get();
        uint64_t boot_mib = HEAP_DEFAULT_MAX_MIB;
        if (kcfg && kcfg->heap_max_mib != 0U) {
            boot_mib = (uint64_t)kcfg->heap_max_mib;
            if (boot_mib < HEAP_MIN_MAX_MIB)
                boot_mib = HEAP_MIN_MAX_MIB;
            if (boot_mib > HEAP_MAX_MAX_MIB)
                boot_mib = HEAP_MAX_MAX_MIB;
        }
        s_heap_max_bytes = boot_mib * HEAP_MIB_BYTES;
    }

    /* Allocate the initial 256 KiB segment (plus its single initial guard
     * frame) as ONE contiguous run. The shared guard table budgets one
     * heap-end guard (task.c:3144); dynamic growth segments carry their
     * trailing RDRAND-seeded canary without consuming extra guard slots. */
    heap_base = pmm_alloc_contiguous(pages + 1ULL);
    if (heap_base != 0) {
        i = (size_t)pages;
        primary_ok = 1;
    } else {
        primary_ok = 0;
        heap_base = pmm_alloc_contiguous(pages);
        if (heap_base != 0) {
            i = (size_t)pages;
        } else {
            klog(LOG_WARN, "mm",
                 "Heap: no contiguous %u KiB run -- falling back to partial heap",
                 (uint64_t)(pages * HEAP_PAGE_SIZE / 1024ULL));
            heap_base = pmm_alloc_frame();
            if (heap_base == 0) {
                klog(LOG_ERROR, "mm", "Heap: out of physical memory");
                return BOOT_FATAL;
            }
            for (i = 1; i < (size_t)pages; i++) {
                uintptr_t frame = pmm_alloc_frame();
                if (frame == 0) {
                    klog(LOG_ERROR, "mm",
                         "Heap: out of physical memory at page %u", (uint64_t)i);
                    break;
                }
                if (frame != heap_base + i * HEAP_PAGE_SIZE) {
                    pmm_free_frame(frame);
                    break;
                }
            }
        }
    }

    s_seg_canary_secret = heap_seed_canary_secret(heap_base);
    seg = heap_init_segment(heap_base, (uint64_t)i);
    if (!seg) {
        pmm_free_contiguous(heap_base, (uint64_t)i + (primary_ok ? 1ULL : 0ULL));
        klog(LOG_ERROR, "mm", "Heap: failed to initialize initial segment");
        return BOOT_FATAL;
    }

    s_seg_tail      = seg;
    seg->seg_idx    = 0U;
    if (s_seg_table)
        s_seg_table[0] = seg;
    heap_seg_index_insert_locked(seg);
    s_seg_count     = 1U;
    total_heap_size = (uint64_t)i * HEAP_PAGE_SIZE;
    heap_freelist_insert(seg, seg->first_block);
    __atomic_store_n(&s_seg_head, seg, __ATOMIC_RELEASE);

    /* Install guard page immediately after the initial segment. Ownership of
     * the guard frame is tracked by primary_ok. */
    {
        uintptr_t heap_end = heap_base + total_heap_size;
        uintptr_t guard;

        if (primary_ok) {
            guard = heap_end;
        } else {
            guard = pmm_alloc_frame();
            if (guard != heap_end) {
                if (guard) pmm_free_frame(guard);
                guard = 0;
            }
        }
        if (guard == heap_end) {
            if (vmm_install_stack_guard((uintptr_t)mm_phys_to_hhdm(guard), guard,
                                        "GUARD: kernel heap overflow") != VMM_GUARD_OK) {
                klog(LOG_WARN, "mm",
                     "Kernel heap: %u KiB at %p (guard install failed -- frame retained as padding)",
                     (uint64_t)(total_heap_size / 1024ULL), heap_base);
            } else {
                klog(LOG_INFO, "mm", "Kernel heap: %u KiB at %p (guard at %p, max %u MiB)",
                     (uint64_t)(total_heap_size / 1024ULL), heap_base, guard,
                     (uint64_t)(s_heap_max_bytes / HEAP_MIB_BYTES));
            }
        } else {
            klog(LOG_INFO, "mm", "Kernel heap: %u KiB at %p (no guard -- non-contiguous, max %u MiB)",
                 (uint64_t)(total_heap_size / 1024ULL), heap_base,
                 (uint64_t)(s_heap_max_bytes / HEAP_MIB_BYTES));
        }
    }

    return BOOT_OK;
}

#ifdef KERNEL_TESTS
/* Aggregate count across all CPUs of kmalloc calls that were forced to
 * return NULL by the fault-injection hook. Updated with __atomic ops so
 * tests on either CPU read a coherent value. */
static uint64_t s_kmalloc_fault_injections;

void kmalloc_fail_countdown_set(uint32_t n)
{
    /* smp_this_cpu() returns this CPU's per-CPU block; the counter is
     * per-CPU by construction so concurrent tests on different CPUs
     * never step on each other. */
    smp_this_cpu()->kmalloc_fail_countdown = n;
}

void kmalloc_fail_countdown_clear(void)
{
    smp_this_cpu()->kmalloc_fail_countdown = 0;
}

void kmalloc_fail_next(void)
{
    smp_this_cpu()->kmalloc_fail_countdown = 1;
}

uint64_t kmalloc_fail_injections_triggered(void)
{
    return __atomic_load_n(&s_kmalloc_fault_injections, __ATOMIC_RELAXED);
}

/* task-filter: when non-zero, countdown only decrements for the
 * task whose pid matches. Resets fired_counter so a new filter starts
 * with a clean cap budget. */
void kmalloc_fail_task_filter_set(uint32_t task_pid)
{
    struct per_cpu_data *pc = smp_this_cpu();
    pc->kmalloc_fail_task_pid    = task_pid;
    pc->kmalloc_fail_fired_counter = 0;
}

void kmalloc_fail_task_filter_clear(void)
{
    smp_this_cpu()->kmalloc_fail_task_pid = 0;
}

/* max-injections cap: once fired_counter reaches this value, the
 * hook stops firing even when the countdown is armed. 0 disables the
 * cap (classic single-shot countdown). _set also zeros the fired
 * counter so the cap is relative to the arm-point. */
void kmalloc_fail_max_injections_set(uint32_t max)
{
    struct per_cpu_data *pc = smp_this_cpu();
    pc->kmalloc_fail_max_injections = max;
    pc->kmalloc_fail_fired_counter  = 0;
}

void kmalloc_fail_max_injections_clear(void)
{
    struct per_cpu_data *pc = smp_this_cpu();
    pc->kmalloc_fail_max_injections = 0;
    pc->kmalloc_fail_fired_counter  = 0;
}

uint32_t kmalloc_fail_fired_counter(void)
{
    return smp_this_cpu()->kmalloc_fail_fired_counter;
}
#endif /* KERNEL_TESTS */

/* Core allocator -- assumes s_heap_lock is held. `req` is the caller's
 * exact requested size (already validated <= KMALLOC_MAX); `tag` is the
 * pool tag (0 = untagged). Reserves req user bytes + an 8-byte back
 * redzone, stamps cookie + both redzones, and (when init-on-alloc is on)
 * zeroes the user region. Returns the 16-aligned user pointer, or NULL on
 * OOM / poisoned heap. */
/* Claim a known fitting free block (already removed from s_free_bins or freshly
 * initialized on a new segment), split any remainder into s_free_bins, stamp
 * hardening metadata, and return the 16-aligned user pointer. Caller holds
 * s_heap_lock. */
static void *heap_claim_block_locked(struct heap_segment *seg,
                                     struct block_header *curr,
                                     size_t req, size_t need, uint32_t tag)
{
    uint8_t *user;

    block_split(seg, curr, need);
    curr->is_free       = 0;
    curr->scrubbing     = 0;
    curr->req_size      = req;
    curr->tag           = tag;
    curr->cookie        = heap_cookie_for(curr);
    curr->redzone_front = HEAP_REDZONE_FRONT;
    user = (uint8_t *)curr + HEADER_SIZE;
    heap_redzone_back_set(curr);
    used_bytes += curr->size;
    requested_bytes += req;
    return (void *)user;
}

/* Core allocator -- assumes s_heap_lock is held.
 * 1) Small requests (<= 496 B): exact 16-byte bin lookup in O(1) via s_small_mask.
 * 2) Large requests (>= 512 B) or when no small bin fits: exact best-fit in
 *    O(log N) via the intrusive randomized Treap (s_large_root). */
static void *kmalloc_locked(size_t req, uint32_t tag)
{
    struct block_header *curr = (struct block_header *)0;
    struct heap_segment *seg;
    size_t need;

    if (s_heap_poisoned)
        return (void *)0;

    /* Data area must hold req user bytes + the back redzone. Rounded to 16
     * so the next split block stays 16-aligned. req <= KMALLOC_MAX so this
     * cannot wrap. */
    need = (req + HEAP_REDZONE_BACK_SIZE + 15) & ~((size_t)15);

    {
        int from_treap = 0;

        if (need <= HEAP_SMALL_MAX_SIZE) {
            uint32_t min_bin = (need <= 16U) ? 0U : (uint32_t)((need - 1U) >> 4);
            uint32_t avail   = s_small_mask & (~0U << min_bin);
            if (avail != 0U) {
                uint32_t hit = (uint32_t)__builtin_ctz(avail);
                curr = s_small_bins[hit];
            }
        }

        if (!curr) {
            curr = heap_treap_take_best_fit(need);
            if (curr)
                from_treap = 1;
        }

        if (!curr || !curr->is_free || curr->cookie != 0 || curr->size < need)
            return (void *)0;

        {
            uint32_t sidx = curr->tag;
            if (!from_treap)
                heap_freelist_remove(curr);
            seg = (s_seg_table && sidx < HEAP_SEG_TABLE_MAX)
                      ? s_seg_table[sidx]
                      : heap_find_segment_locked((uint8_t *)curr + HEADER_SIZE);
        }
    }
    if (!seg) {
        s_heap_poisoned = 1;
        return (void *)0;
    }
    return heap_claim_block_locked(seg, curr, req, need, tag);
}

/* Attempt to allocate, growing the heap by a request-sized 256 KiB-aligned
 * segment outside s_heap_lock when existing segments cannot satisfy `req`.
 * Never grows above PASSIVE_LEVEL (ISR/DPC callers must not invoke PMM
 * contiguous allocation or segment setup). Concurrent growers race cleanly:
 * after re-acquiring s_heap_lock, we retry kmalloc_locked() first so if
 * another CPU already grew the heap, the losing candidate is freed back to
 * PMM with zero leaked frames and no VMM guard teardown hazard. */
/* Off-path heap growth reporting: single-item ownership protocol encapsulated
 * in struct heap_growth_reporter so production reporting and controlled-worker
 * unit tests each own their own work_item_t and milestone counters without
 * ever interfering or double-enqueuing an in-flight node.
 *
 * Ownership invariant (protected by s_heap_lock):
 *   rep->armed == 0 => heap owns rep->item; publisher/flush may transition
 *                      0 -> 1 under s_heap_lock and enqueue AFTER unlocking.
 *   rep->armed == 1 => workqueue/callback owns rep->item; publishers only
 *                      advance pending high-water fields under s_heap_lock
 *                      and NEVER enqueue. Callback loops until
 *                      pending_events == delivered_events before clearing armed. */
typedef void (*heap_grow_report_sink_t)(uint64_t events, uint64_t total_bytes,
                                        uint32_t segs, void *ctx);

struct heap_growth_reporter {
    work_item_t             item;
    workqueue_t            *wq;
    int                     armed;
    uint64_t                pending_events;
    uint64_t                pending_bytes;
    uint32_t                pending_segs;
    uint64_t                delivered_events;
    heap_grow_report_sink_t sink;
    void                   *sink_ctx;
};

static struct heap_growth_reporter s_prod_grow_rep;
#ifdef KERNEL_TESTS
static struct heap_growth_reporter s_test_grow_rep;
#endif

static void heap_growth_reporter_wq_fn(void *arg)
{
    struct heap_growth_reporter *rep = (struct heap_growth_reporter *)arg;
    if (!rep)
        return;

    for (;;) {
        uint64_t irq_flags;
        uint64_t ev;
        uint64_t bytes;
        uint32_t segs;
        heap_grow_report_sink_t sink;
        void *sink_ctx;

        spin_lock_irqsave(&s_heap_lock, &irq_flags);
        if (rep->pending_events <= rep->delivered_events) {
            rep->armed = 0;
            spin_unlock_irqrestore(&s_heap_lock, irq_flags);
            return;
        }
        ev       = rep->pending_events;
        bytes    = rep->pending_bytes;
        segs     = rep->pending_segs;
        rep->delivered_events = ev;
        sink     = rep->sink;
        sink_ctx = rep->sink_ctx;
        spin_unlock_irqrestore(&s_heap_lock, irq_flags);

        if (sink) {
            sink(ev, bytes, segs, sink_ctx);
            continue;
        }
        klog(LOG_INFO, "mm",
             "Kernel heap: grew to %u KiB (%u segments, %u growth events)",
             (uint64_t)(bytes / 1024ULL), (uint64_t)segs, ev);
    }
}

static void heap_growth_reporter_submit_unlocked(struct heap_growth_reporter *rep,
                                                 workqueue_t *wq)
{
    if (!rep || !wq)
        return;
    if (!workqueue_enqueue_item(wq, &rep->item,
                                heap_growth_reporter_wq_fn, rep)) {
        uint64_t irq_flags;
        spin_lock_irqsave(&s_heap_lock, &irq_flags);
        rep->armed = 0;
        spin_unlock_irqrestore(&s_heap_lock, irq_flags);
    }
}

static void heap_growth_reporter_flush(struct heap_growth_reporter *rep,
                                       int bind_sys_wq)
{
    uint64_t irq_flags;
    workqueue_t *wq = (workqueue_t *)0;
    workqueue_t *live_sys_wq = bind_sys_wq
                               ? __atomic_load_n(&sys_wq, __ATOMIC_ACQUIRE)
                               : (workqueue_t *)0;

    spin_lock_irqsave(&s_heap_lock, &irq_flags);
    if (bind_sys_wq && !rep->wq && live_sys_wq)
        rep->wq = live_sys_wq;
    if (rep->wq && !rep->armed && rep->pending_events > rep->delivered_events) {
        rep->armed = 1;
        wq = rep->wq;
    }
    spin_unlock_irqrestore(&s_heap_lock, irq_flags);

    heap_growth_reporter_submit_unlocked(rep, wq);
}

void heap_flush_growth_report(void)
{
    heap_growth_reporter_flush(&s_prod_grow_rep, 1);
}

#ifdef KERNEL_TESTS
#define HEAP_TEST_GROW_HOOK_SLOTS 2U
struct heap_test_grow_hook_slot {
    void     (*fn)(void *ctx);
    void      *ctx;
    int        armed;
    uint32_t   pid;
    uint32_t   tid;
    int        match_tid;
};
static struct heap_test_grow_hook_slot s_test_grow_hooks[HEAP_TEST_GROW_HOOK_SLOTS];
static uint32_t   s_test_candidate_refused;   /* PMM refused a growth candidate */
static uint64_t   s_test_candidate_taken;     /* pages candidates took from the PMM */
static uint64_t   s_test_candidate_returned;  /* pages rollback gave back */
static int        s_test_caller_ref_active;
static uint32_t   s_test_caller_ref_pid;
static uint32_t   s_test_caller_ref_tid;
static uint32_t   s_test_caller_ref_count;

void heap_test_set_grow_hook(void (*fn)(void *ctx), void *ctx)
{
    uint64_t irq_flags;
    struct task *t = task_current();
    struct thread *thr = thread_current();
    spin_lock_irqsave(&s_heap_lock, &irq_flags);
    s_test_grow_hooks[0].fn        = fn;
    s_test_grow_hooks[0].ctx       = ctx;
    s_test_grow_hooks[0].armed     = fn ? 1 : 0;
    s_test_grow_hooks[0].pid       = t ? t->pid : 0U;
    s_test_grow_hooks[0].tid       = thr ? thr->id : 0U;
    s_test_grow_hooks[0].match_tid = 1;
    spin_unlock_irqrestore(&s_heap_lock, irq_flags);
}

void heap_test_set_grow_hook_slot(uint32_t slot, uint32_t pid, uint32_t tid,
                                  void (*fn)(void *ctx), void *ctx)
{
    uint64_t irq_flags;
    if (slot >= HEAP_TEST_GROW_HOOK_SLOTS)
        return;
    spin_lock_irqsave(&s_heap_lock, &irq_flags);
    s_test_grow_hooks[slot].fn        = fn;
    s_test_grow_hooks[slot].ctx       = ctx;
    s_test_grow_hooks[slot].armed     = fn ? 1 : 0;
    s_test_grow_hooks[slot].pid       = pid;
    s_test_grow_hooks[slot].tid       = tid;
    s_test_grow_hooks[slot].match_tid = 1;
    spin_unlock_irqrestore(&s_heap_lock, irq_flags);
}

void heap_test_caller_refusal_begin(uint32_t pid, uint32_t tid)
{
    uint64_t irq_flags;
    spin_lock_irqsave(&s_heap_lock, &irq_flags);
    s_test_caller_ref_pid    = pid;
    s_test_caller_ref_tid    = tid;
    s_test_caller_ref_count  = 0U;
    s_test_caller_ref_active = 1;
    spin_unlock_irqrestore(&s_heap_lock, irq_flags);
}

uint32_t heap_test_caller_refusal_end(void)
{
    uint64_t irq_flags;
    uint32_t count;
    spin_lock_irqsave(&s_heap_lock, &irq_flags);
    count = s_test_caller_ref_count;
    s_test_caller_ref_active = 0;
    s_test_caller_ref_count  = 0U;
    spin_unlock_irqrestore(&s_heap_lock, irq_flags);
    return count;
}

void heap_test_growth_report_attach(struct workqueue *wq,
                                    heap_test_grow_report_sink_t sink,
                                    void *ctx)
{
    uint64_t irq_flags;
    spin_lock_irqsave(&s_heap_lock, &irq_flags);
    if (!s_test_grow_rep.armed) {
        s_test_grow_rep.wq       = wq;
        s_test_grow_rep.sink     = sink;
        s_test_grow_rep.sink_ctx = ctx;
        if (!wq) {
            s_test_grow_rep.pending_events   = 0ULL;
            s_test_grow_rep.delivered_events = 0ULL;
            s_test_grow_rep.pending_bytes    = 0ULL;
            s_test_grow_rep.pending_segs     = 0U;
        }
    }
    spin_unlock_irqrestore(&s_heap_lock, irq_flags);
}

void heap_test_growth_report_detach(void)
{
    uint64_t irq_flags;
    spin_lock_irqsave(&s_heap_lock, &irq_flags);
    if (!s_test_grow_rep.armed) {
        s_test_grow_rep.wq               = (workqueue_t *)0;
        s_test_grow_rep.sink             = (heap_grow_report_sink_t)0;
        s_test_grow_rep.sink_ctx         = (void *)0;
        s_test_grow_rep.pending_events   = 0ULL;
        s_test_grow_rep.delivered_events = 0ULL;
    }
    spin_unlock_irqrestore(&s_heap_lock, irq_flags);
}

void heap_test_growth_report_post_synthetic(uint64_t delta_events,
                                            uint64_t total_bytes,
                                            uint32_t segs)
{
    uint64_t irq_flags;
    workqueue_t *wq = (workqueue_t *)0;

    spin_lock_irqsave(&s_heap_lock, &irq_flags);
    s_test_grow_rep.pending_events += delta_events;
    s_test_grow_rep.pending_bytes   = total_bytes;
    s_test_grow_rep.pending_segs    = segs;
    if (s_test_grow_rep.wq && !s_test_grow_rep.armed &&
        s_test_grow_rep.pending_events > s_test_grow_rep.delivered_events) {
        s_test_grow_rep.armed = 1;
        wq = s_test_grow_rep.wq;
    }
    spin_unlock_irqrestore(&s_heap_lock, irq_flags);

    heap_growth_reporter_submit_unlocked(&s_test_grow_rep, wq);
}

void heap_test_growth_report_flush(void)
{
    heap_growth_reporter_flush(&s_test_grow_rep, 0);
}

int heap_test_growth_report_is_armed(void)
{
    uint64_t irq_flags;
    int armed;
    spin_lock_irqsave(&s_heap_lock, &irq_flags);
    armed = s_test_grow_rep.armed;
    spin_unlock_irqrestore(&s_heap_lock, irq_flags);
    return armed;
}
#endif

/* A candidate segment that is not published goes back to the PMM whole. */
static void heap_candidate_rollback(uintptr_t phys, uint64_t pages)
{
    uint64_t released = pmm_free_contiguous(phys, pages);
#ifdef KERNEL_TESTS
    /* What the PMM actually released, so a short release shows up. */
    __atomic_add_fetch(&s_test_candidate_returned, released, __ATOMIC_RELAXED);
#else
    (void)released;
#endif
}

static void *kmalloc_with_grow(size_t req, uint32_t tag)
{
    void *result;
    uint64_t irq_flags;
    KIRQL entry_irql;
    size_t need = (req + HEAP_REDZONE_BACK_SIZE + 15) & ~((size_t)15);
    uint64_t grow_pages;
    uint64_t grow_bytes;
    uintptr_t new_phys;
    struct heap_segment *new_seg;

    /* Capture caller IRQL BEFORE spin_lock_irqsave() raises it to DISPATCH_LEVEL. */
    entry_irql = KeGetCurrentIrql();

    spin_lock_irqsave(&s_heap_lock, &irq_flags);
    result = kmalloc_locked(req, tag);
    if (result || s_heap_poisoned) {
        spin_unlock_irqrestore(&s_heap_lock, irq_flags);
        return result;
    }

    /* Refuse dynamic growth above PASSIVE_LEVEL (e.g. RTL8139 RX ISR). */
    if (entry_irql != PASSIVE_LEVEL) {
        spin_unlock_irqrestore(&s_heap_lock, irq_flags);
        return (void *)0;
    }

    grow_pages = heap_pages_for_need(need);
    grow_bytes = grow_pages * HEAP_PAGE_SIZE;
    if (grow_bytes > s_heap_max_bytes ||
        total_heap_size > s_heap_max_bytes - grow_bytes) {
        spin_unlock_irqrestore(&s_heap_lock, irq_flags);
        return (void *)0;
    }
    spin_unlock_irqrestore(&s_heap_lock, irq_flags);

    /* Allocate and initialize the candidate segment OUTSIDE s_heap_lock.
     * Dynamic segments do not install VMM guard pages (preserving the shared
     * guard table for kernel stacks and ensuring clean PMM rollback on race);
     * each segment carries a trailing RDRAND-seeded canary checked on kfree. */
    new_phys = pmm_alloc_contiguous(grow_pages);
#ifdef KERNEL_TESTS
    if (new_phys)
        __atomic_add_fetch(&s_test_candidate_taken, grow_pages, __ATOMIC_RELAXED);
#endif
    if (!new_phys) {
#ifdef KERNEL_TESTS
        __atomic_add_fetch(&s_test_candidate_refused, 1U, __ATOMIC_RELAXED);
        {
            struct task *t = task_current();
            struct thread *thr = thread_current();
            uint32_t cur_pid = t ? t->pid : 0U;
            uint32_t cur_tid = thr ? thr->id : 0U;
            spin_lock_irqsave(&s_heap_lock, &irq_flags);
            if (s_test_caller_ref_active &&
                s_test_caller_ref_pid == cur_pid &&
                s_test_caller_ref_tid == cur_tid) {
                s_test_caller_ref_count++;
            }
            spin_unlock_irqrestore(&s_heap_lock, irq_flags);
        }
#endif
        return (void *)0;
    }

    new_seg = heap_init_segment(new_phys, grow_pages);
    if (!new_seg) {
        heap_candidate_rollback(new_phys, grow_pages);
        return (void *)0;
    }

#ifdef KERNEL_TESTS
    {
        void (*hook)(void *ctx) = (void (*)(void *))0;
        void *hook_ctx = (void *)0;
        struct task *t = task_current();
        struct thread *thr = thread_current();
        uint32_t cur_pid = t ? t->pid : 0U;
        uint32_t cur_tid = thr ? thr->id : 0U;
        uint32_t s;

        spin_lock_irqsave(&s_heap_lock, &irq_flags);
        for (s = 0U; s < HEAP_TEST_GROW_HOOK_SLOTS; s++) {
            if (s_test_grow_hooks[s].armed && s_test_grow_hooks[s].fn &&
                s_test_grow_hooks[s].pid == cur_pid &&
                (!s_test_grow_hooks[s].match_tid ||
                 s_test_grow_hooks[s].tid == cur_tid)) {
                hook                        = s_test_grow_hooks[s].fn;
                hook_ctx                    = s_test_grow_hooks[s].ctx;
                s_test_grow_hooks[s].fn     = (void (*)(void *))0;
                s_test_grow_hooks[s].ctx    = (void *)0;
                s_test_grow_hooks[s].armed  = 0;
                s_test_grow_hooks[s].pid    = 0U;
                s_test_grow_hooks[s].tid    = 0U;
                break;
            }
        }
        spin_unlock_irqrestore(&s_heap_lock, irq_flags);
        if (hook)
            hook(hook_ctx);
    }
#endif

    spin_lock_irqsave(&s_heap_lock, &irq_flags);
    if (s_heap_poisoned) {
        spin_unlock_irqrestore(&s_heap_lock, irq_flags);
        heap_candidate_rollback(new_phys, grow_pages);
        return (void *)0;
    }

    /* Retry first: if another CPU grew the heap while we were outside the
     * lock, reuse its segment and return our redundant candidate to PMM. */
    result = kmalloc_locked(req, tag);
    if (result) {
        spin_unlock_irqrestore(&s_heap_lock, irq_flags);
        heap_candidate_rollback(new_phys, grow_pages);
        return result;
    }

    if (grow_bytes > s_heap_max_bytes ||
        total_heap_size > s_heap_max_bytes - grow_bytes) {
        spin_unlock_irqrestore(&s_heap_lock, irq_flags);
        heap_candidate_rollback(new_phys, grow_pages);
        return (void *)0;
    }

    if (s_seg_table && s_seg_count < HEAP_SEG_TABLE_MAX) {
        new_seg->seg_idx         = s_seg_count;
        s_seg_table[s_seg_count] = new_seg;
    } else {
        new_seg->seg_idx         = HEAP_SEG_TABLE_MAX;
    }
    if (s_seg_tail) {
        __atomic_store_n(&s_seg_tail->next, new_seg, __ATOMIC_RELEASE);
        s_seg_tail = new_seg;
    } else {
        s_seg_tail = new_seg;
        __atomic_store_n(&s_seg_head, new_seg, __ATOMIC_RELEASE);
    }
    heap_seg_index_insert_locked(new_seg);
    s_seg_count++;
    total_heap_size += grow_bytes;
    {
        uint64_t ev = __atomic_add_fetch(&s_heap_grow_events, 1ULL, __ATOMIC_RELAXED);
        workqueue_t *report_wq = (workqueue_t *)0;
        workqueue_t *live_sys_wq = __atomic_load_n(&sys_wq, __ATOMIC_ACQUIRE);

        /* Record growth high-water mark under s_heap_lock on the dedicated
         * production reporter and arm its caller-owned sys_wq item if idle. */
        s_prod_grow_rep.pending_events = ev;
        s_prod_grow_rep.pending_bytes  = total_heap_size;
        s_prod_grow_rep.pending_segs   = s_seg_count;
        if (!s_prod_grow_rep.wq && live_sys_wq)
            s_prod_grow_rep.wq = live_sys_wq;
        if (s_prod_grow_rep.wq && !s_prod_grow_rep.armed) {
            s_prod_grow_rep.armed = 1;
            report_wq = s_prod_grow_rep.wq;
        }

        /* Claim directly from new_seg->first_block without re-searching old segments. */
        result = heap_claim_block_locked(new_seg, new_seg->first_block, req, need, tag);
        spin_unlock_irqrestore(&s_heap_lock, irq_flags);

        heap_growth_reporter_submit_unlocked(&s_prod_grow_rep, report_wq);
    }

    return result;
}

#ifdef KERNEL_TESTS
/* Shared fault-injection decision for every allocator entry point. Returns
 * non-zero when this call should be forced to fail. Kept in ONE place so
 * kmalloc() and kmalloc_zeroed() cannot drift apart -- a caller of the
 * zeroing allocator must be just as testable on its failure path as a caller
 * of the plain one.
 *
 * Thread-context gate: the hook only consumes the countdown when we are at
 * PASSIVE_LEVEL. IRQ / DPC / spinlock-holding callers on the same CPU (e.g.
 * the RTL8139 RX ISR calling kmalloc for a work packet) would otherwise steal
 * the pending injection from the thread-context test that armed it -- turning
 * the test nondeterministic and giving false confidence. Tests that want to
 * inject into IRQ-context allocations need a different harness scoped to that
 * context; this hook is thread-context only.
 *
 * Three gates, applied in order (each skips the fire without touching the
 * countdown so subsequent qualifying calls can still fire):
 *   1. Task filter: kmalloc_fail_task_pid != 0 requires
 *      task_current()->pid match.
 *   2. Max-injections cap: if fired_counter has reached the cap,
 *      don't fire (even with countdown armed). Cap of 0 = no cap.
 *   3. Countdown check: --countdown == 0 triggers the fire. */
static int heap_fault_injection_fires(void)
{
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return 0;

    /* Site mode first, and it returns WITHOUT touching the per-CPU
     * countdown: a named-site arm is a complete program, not a modifier on
     * the ordinal one. Arming a site clears the same allocator's ordinal
     * state (see sys_fault_inject_dispatch), so a fired site can never fall
     * through to a stale countdown and fail an unrelated branch. */
    if (fault_site_claim(FI_ALLOC_KMALLOC)) {
        __atomic_fetch_add(&s_kmalloc_fault_injections, 1ull,
                           __ATOMIC_RELAXED);
        return 1;
    }

    struct per_cpu_data *pc = smp_this_cpu();
    if (!pc || !pc->kmalloc_fail_countdown)
        return 0;

    if (pc->kmalloc_fail_task_pid != 0) {
        struct task *t = task_current();
        if (!t || t->pid != pc->kmalloc_fail_task_pid)
            return 0;
    }

    if (pc->kmalloc_fail_max_injections != 0 &&
        pc->kmalloc_fail_fired_counter >= pc->kmalloc_fail_max_injections) {
        return 0;
    }

    if (--pc->kmalloc_fail_countdown != 0)
        return 0;

    __atomic_fetch_add(&s_kmalloc_fault_injections, 1ull, __ATOMIC_RELAXED);
    pc->kmalloc_fail_fired_counter++;
    /* auto-reload: with a max-injections cap set and not yet reached, re-arm
     * countdown=1 so the next qualifying call fires too. Delivers the 'fail N
     * of the next M calls' multi-fire semantic from one arm. */
    if (pc->kmalloc_fail_max_injections != 0 &&
        pc->kmalloc_fail_fired_counter < pc->kmalloc_fail_max_injections) {
        pc->kmalloc_fail_countdown = 1;
    }
    return 1;
}
#endif

static uint64_t s_kmalloc_failures;

static void *heap_count_failure(void)
{
    __atomic_fetch_add(&s_kmalloc_failures, 1u, __ATOMIC_RELAXED);
    return (void *)0;
}

uint64_t heap_get_failures(void)
{
    return __atomic_load_n(&s_kmalloc_failures, __ATOMIC_RELAXED);
}

void *kmalloc(size_t size)
{
    void *result;

    if (size == 0)
        return (void *)0;

#ifdef KERNEL_TESTS
    if (heap_fault_injection_fires())
        return heap_count_failure();
#endif

    /* Overflow guard: reject absurd sizes before any size + overhead
     * arithmetic so the kmalloc_locked rounding cannot wrap a size_t. */
    if (size > KMALLOC_MAX)
        return (void *)0;

    result = kmalloc_with_grow(size, 0);
    if (!result)
        return heap_count_failure();
#if HEAP_INIT_ON_ALLOC
    /* Zero the now-privately-owned region OUTSIDE the lock so the
     * IRQ-disabled critical section is not held across an O(size) loop. */
    if (result)
        heap_fast_zero(result, size);
#endif
    return result;
}

/* Like kmalloc but always zeroes the user region, independent of the
 * HEAP_INIT_ON_ALLOC build knob (for security-sensitive allocations such
 * as token / security-descriptor structs). */
void *kmalloc_zeroed(size_t size)
{
    void *result;

#ifdef KERNEL_TESTS
    if (heap_fault_injection_fires())
        return heap_count_failure();
#endif

    if (size == 0 || size > KMALLOC_MAX)
        return (void *)0;

    result = kmalloc_with_grow(size, 0);
    if (!result)
        return heap_count_failure();
    if (result)   /* zero outside the lock (block is privately owned) */
        heap_fast_zero(result, size);
    return result;
}

/* Tagged allocation: stamps a 4-byte ASCII pool tag into the header so
 * kfree_tagged can verify matched alloc/free pools (catches mixed-pool
 * use-after-free). Plain kfree ignores the tag. */
void *kmalloc_tagged(size_t size, uint32_t tag)
{
    void *result;

    if (size == 0 || size > KMALLOC_MAX)
        return (void *)0;

    result = kmalloc_with_grow(size, tag);
    if (!result)
        return heap_count_failure();
#if HEAP_INIT_ON_ALLOC
    if (result)   /* zero outside the lock (block is privately owned) */
        heap_fast_zero(result, size);
#endif
    return result;
}

/* Decide whether a block may be freed (lock held). Returns 1 with *out_seg
 * and *out set. Sets fault->cls on corruption (the caller raises the BugCheck
 * after releasing the lock); a double-free returns 0 silently. */
static int heap_free_validate(void *ptr, uint32_t want_tag, int check_tag,
                              struct heap_segment **out_seg,
                              struct block_header **out,
                              struct heap_fault *fault)
{
    struct heap_segment *seg = (void *)0;
    struct block_header *block = (void *)0;
    int r;

    if (s_heap_poisoned)
        return 0;   /* heap already known-corrupt; refuse to mutate */

    r = heap_classify(ptr, &seg, &block, fault);
    if (r == 1)
        return 0;   /* double-free protection (silent, as before) */
    if (r != 0) {
        /* Only a clean classification (0) names the segment and block;
         * any other result is corruption. */
        s_heap_poisoned = 1;   /* published under the lock */
        return 0;
    }

    if (check_tag && block->tag != want_tag) {
        fault->cls = HEAP_FAULT_TAG;
        fault->ptr = (uint64_t)(uintptr_t)ptr;
        fault->got = block->tag;
        fault->want = want_tag;
        s_heap_poisoned = 1;
        return 0;
    }

    if (out_seg)
        *out_seg = seg;
    *out = block;
    return 1;
}

/* Return a validated block to its owning segment's pool. Caller holds s_heap_lock. */
static void heap_free_publish(struct heap_segment *seg,
                              struct block_header *block,
                              struct heap_fault *fault)
{
    block->cookie  = 0;
    block->is_free = 1;
    used_bytes -= block->size;
    requested_bytes -= block->req_size;
    /* O(1) neighbor-only coalescing strictly within `seg`; inserts merged block
     * into s_free_bins and flags any corrupt neighbor for post-unlock BugCheck. */
    coalesce_block_neighbors(seg, block, fault);
}

#ifdef KERNEL_TESTS
void (*heap_test_scrub_observer)(const void *payload, size_t bytes);
#endif

static void heap_free_scrubbed(void *ptr, uint32_t want_tag, int check_tag,
                               struct heap_fault *fault)
{
    struct heap_segment *seg = (void *)0;
    struct block_header *block = (void *)0;
    uint64_t irq_flags;
    uint64_t bytes;

    spin_lock_irqsave(&s_heap_lock, &irq_flags);
    if (!heap_free_validate(ptr, want_tag, check_tag, &seg, &block, fault)) {
        spin_unlock_irqrestore(&s_heap_lock, irq_flags);
        return;
    }
    block->scrubbing = 1;
    bytes = block->req_size;
    spin_unlock_irqrestore(&s_heap_lock, irq_flags);

#if HEAP_ZERO_ON_FREE
    heap_secure_zero(ptr, bytes);
#endif
#ifdef KERNEL_TESTS
    if (heap_test_scrub_observer)
        heap_test_scrub_observer(ptr, bytes);
#endif
    (void)bytes;

    spin_lock_irqsave(&s_heap_lock, &irq_flags);
    block->scrubbing = 0;
    if (!s_heap_poisoned) {
        int r = heap_classify_in_seg(seg, ptr, &block, fault);
        if (r == 0)
            heap_free_publish(seg, block, fault);
        else if (r < 0)
            s_heap_poisoned = 1;
    }
    spin_unlock_irqrestore(&s_heap_lock, irq_flags);
}

/* Raise the heap-corruption BugCheck for a detected fault. Called only
 * AFTER s_heap_lock is released (KeBugCheckEx is noreturn; s_heap_poisoned
 * already blocks any concurrent mutation of the corrupt heap). */
static void heap_corruption_panic(const struct heap_fault *f)
{
    KeBugCheckEx(BUGCHECK_IOS_HEAP_CORRUPTION,
                 f->ptr, f->got, f->want, (uint64_t)f->cls);
}

void kfree(void *ptr)
{
    struct heap_fault fault = { HEAP_FAULT_NONE, 0, 0, 0 };

    if (!ptr)
        return;

    heap_free_scrubbed(ptr, 0, 0, &fault);

    if (fault.cls != HEAP_FAULT_NONE)
        heap_corruption_panic(&fault);
}

/* Tag-checked free: verifies the block was allocated with the matching
 * pool tag (catches mixed-pool / wrong-type free). */
void kfree_tagged(void *ptr, uint32_t tag)
{
    struct heap_fault fault = { HEAP_FAULT_NONE, 0, 0, 0 };

    if (!ptr)
        return;

    heap_free_scrubbed(ptr, tag, 1, &fault);

    if (fault.cls != HEAP_FAULT_NONE)
        heap_corruption_panic(&fault);
}

void *krealloc(void *ptr, size_t new_size)
{
    struct heap_segment *seg = (void *)0;
    struct block_header *block = (void *)0;
    struct heap_fault fault = { HEAP_FAULT_NONE, 0, 0, 0 };
    void *new_ptr;
    void *ret;
    size_t copy_size;
    size_t need;
    uint32_t saved_tag;
    uint64_t irq_flags;
    int r;

    if (!ptr)
        return kmalloc(new_size);

    if (new_size == 0) {
        kfree(ptr);
        return (void *)0;
    }

    if (new_size > KMALLOC_MAX)
        return (void *)0;

    /* Data-area requirement for the new size, including the back redzone. */
    need = (new_size + HEAP_REDZONE_BACK_SIZE + 15) & ~((size_t)15);

    spin_lock_irqsave(&s_heap_lock, &irq_flags);

    if (s_heap_poisoned) {
        spin_unlock_irqrestore(&s_heap_lock, irq_flags);
        return (void *)0;
    }

    /* A realloc of a corrupt or already-freed block is a use-after-free
     * bug -- classify and BugCheck rather than trust block->size/next. */
    r = heap_classify(ptr, &seg, &block, &fault);
    if (r != 0) {
        if (r == 1) {                       /* freed block -> UAF */
            fault.cls = HEAP_FAULT_COOKIE;
            fault.ptr = (uint64_t)(uintptr_t)ptr;
        }
        s_heap_poisoned = 1;
        spin_unlock_irqrestore(&s_heap_lock, irq_flags);
        heap_corruption_panic(&fault);
        return (void *)0;                   /* unreachable */
    }

    /* Already large enough: shrink-and-split when the discarded tail can form
     * a real free block, scrubbing the tail while exclusively owned BEFORE
     * publishing it into the free index (exact used_bytes accounting and
     * single insertion after successor coalescing). */
    if (block->size >= need) {
        size_t old_req = block->req_size;

        if (block->size >= need + HEADER_SIZE + MIN_BLOCK_SIZE) {
            /* Keep the original extent exclusively owned across unlocked scrub. */
            spin_unlock_irqrestore(&s_heap_lock, irq_flags);
#if HEAP_ZERO_ON_FREE
            if (old_req > new_size + HEAP_REDZONE_BACK_SIZE) {
                uint8_t *scrub_ptr = (uint8_t *)ptr + new_size + HEAP_REDZONE_BACK_SIZE;
                size_t   scrub_len = old_req - new_size - HEAP_REDZONE_BACK_SIZE;
                heap_secure_zero(scrub_ptr, scrub_len);
#ifdef KERNEL_TESTS
                if (heap_test_scrub_observer)
                    heap_test_scrub_observer(scrub_ptr, scrub_len);
#endif
            }
#endif
#if HEAP_INIT_ON_ALLOC
            if (new_size > old_req)
                heap_fast_zero((uint8_t *)ptr + old_req, new_size - old_req);
#endif
            spin_lock_irqsave(&s_heap_lock, &irq_flags);
            if (s_heap_poisoned) {
                spin_unlock_irqrestore(&s_heap_lock, irq_flags);
                return ptr;
            }
            r = heap_classify_in_seg(seg, ptr, &block, &fault);
            if (r != 0) {
                if (r == 1) {
                    fault.cls = HEAP_FAULT_COOKIE;
                    fault.ptr = (uint64_t)(uintptr_t)ptr;
                }
                s_heap_poisoned = 1;
                spin_unlock_irqrestore(&s_heap_lock, irq_flags);
                heap_corruption_panic(&fault);
                return (void *)0;
            }
            requested_bytes = requested_bytes - old_req + new_size;
            block->req_size = new_size;
            heap_redzone_back_set(block);
            if (old_req >= new_size + HEAP_REDZONE_BACK_SIZE) {
                uint64_t zero = 0ULL;
                __builtin_memcpy((uint8_t *)ptr + old_req, &zero, sizeof(zero));
            }
            if (block->size >= need + HEADER_SIZE + MIN_BLOCK_SIZE) {
                uint64_t old_size = block->size;
                struct block_header *tail =
                    (struct block_header *)((uint8_t *)block + HEADER_SIZE + need);
                struct block_header *nxt = block->next;

                tail->size      = old_size - need - HEADER_SIZE;
                tail->is_free   = 1;
                tail->scrubbing = 0;
                tail->cookie    = 0;
                tail->next      = nxt;

                block->size = need;
                block->next = tail;
                used_bytes -= (old_size - need);
                heap_bm_set(seg, tail);

                /* Coalesce unpublished tail with free successor if present,
                 * then insert into the free index exactly once. */
                if (nxt && nxt->is_free) {
                    if (nxt->cookie != 0) {
                        fault.cls  = HEAP_FAULT_COOKIE;
                        fault.ptr  = (uint64_t)(uintptr_t)((uint8_t *)nxt + HEADER_SIZE);
                        fault.got  = nxt->cookie;
                        fault.want = 0;
                        s_heap_poisoned = 1;
                        spin_unlock_irqrestore(&s_heap_lock, irq_flags);
                        heap_corruption_panic(&fault);
                        return (void *)0;
                    }
                    heap_freelist_remove(nxt);
                    heap_bm_clear(seg, nxt);
                    tail->size += HEADER_SIZE + nxt->size;
                    tail->next  = nxt->next;
                }
                heap_freelist_insert(seg, tail);
            }
            spin_unlock_irqrestore(&s_heap_lock, irq_flags);
            return ptr;
        }

        requested_bytes = requested_bytes - old_req + new_size;
        block->req_size = new_size;
        heap_redzone_back_set(block);
        spin_unlock_irqrestore(&s_heap_lock, irq_flags);
#if HEAP_ZERO_ON_FREE
        if (old_req > new_size + HEAP_REDZONE_BACK_SIZE)
            heap_secure_zero((uint8_t *)ptr + new_size + HEAP_REDZONE_BACK_SIZE,
                             old_req - new_size - HEAP_REDZONE_BACK_SIZE);
#endif
#if HEAP_INIT_ON_ALLOC
        if (new_size > old_req)
            heap_fast_zero((uint8_t *)ptr + old_req, new_size - old_req);
#endif
        return ptr;
    }

    /* Try to grow in place by merging with the next free block within `seg`. */
    if (block->next && block->next->is_free) {
        if (block->next->cookie != 0) {
            fault.cls  = HEAP_FAULT_COOKIE;
            fault.ptr  = (uint64_t)(uintptr_t)((uint8_t *)block->next + HEADER_SIZE);
            fault.got  = block->next->cookie;
            fault.want = 0;
            s_heap_poisoned = 1;
            spin_unlock_irqrestore(&s_heap_lock, irq_flags);
            heap_corruption_panic(&fault);
            return (void *)0;   /* unreachable */
        }
        uint64_t combined = block->size + HEADER_SIZE + block->next->size;
        if (combined >= need) {
            size_t old_req = block->req_size;
            heap_freelist_remove(block->next);
            heap_bm_clear(seg, block->next);   /* absorbed block header disappears */
            used_bytes -= block->size;
            block->size = combined;
            block->next = block->next->next;
            block_split(seg, block, need);
            used_bytes += block->size;
            requested_bytes = requested_bytes - old_req + new_size;
            block->req_size = new_size;
            heap_redzone_back_set(block);
            spin_unlock_irqrestore(&s_heap_lock, irq_flags);
#if HEAP_INIT_ON_ALLOC
            if (new_size > old_req)
                heap_fast_zero((uint8_t *)ptr + old_req, new_size - old_req);
#endif
            return ptr;
        }
    }

    /* Out-of-place move: snapshot tag and copy_size, drop s_heap_lock, and
     * allocate via kmalloc_with_grow() so krealloc can grow the heap on
     * demand if existing segments are full (old block stays caller-owned). */
    saved_tag = block->tag;
    copy_size = block->req_size < new_size ? block->req_size : new_size;
    spin_unlock_irqrestore(&s_heap_lock, irq_flags);

    new_ptr = kmalloc_with_grow(new_size, saved_tag);
    if (!new_ptr)
        return (void *)0;   /* old block left intact */

    {
        uint8_t *src = (uint8_t *)ptr;
        uint8_t *dst = (uint8_t *)new_ptr;
        size_t i;
        for (i = 0; i < copy_size; i++)
            dst[i] = src[i];
    }
#if HEAP_INIT_ON_ALLOC
    if (new_size > copy_size)
        heap_fast_zero((uint8_t *)new_ptr + copy_size, new_size - copy_size);
#endif

    heap_free_scrubbed(ptr, 0, 0, &fault);
    if (fault.cls != HEAP_FAULT_NONE)
        heap_corruption_panic(&fault);

    ret = new_ptr;
    return ret;
}

uint64_t heap_get_total(void)
{
    uint64_t total;
    uint64_t irq_flags;

    spin_lock_irqsave(&s_heap_lock, &irq_flags);
    total = total_heap_size;
    spin_unlock_irqrestore(&s_heap_lock, irq_flags);
    return total;
}

uint64_t heap_get_max(void)
{
    uint64_t max_b;
    uint64_t irq_flags;

    spin_lock_irqsave(&s_heap_lock, &irq_flags);
    max_b = s_heap_max_bytes;
    spin_unlock_irqrestore(&s_heap_lock, irq_flags);
    return max_b;
}

uint64_t heap_get_grow_events(void)
{
    return __atomic_load_n(&s_heap_grow_events, __ATOMIC_RELAXED);
}

uint32_t heap_get_segment_count(void)
{
    uint32_t cnt;
    uint64_t irq_flags;

    spin_lock_irqsave(&s_heap_lock, &irq_flags);
    cnt = s_seg_count;
    spin_unlock_irqrestore(&s_heap_lock, irq_flags);
    return cnt;
}

/* Lock-free ISR-safe ownership check across all published heap segments. */
int heap_owns(const void *ptr)
{
    return heap_find_segment(ptr) != (struct heap_segment *)0 ? 1 : 0;
}

uint64_t heap_get_used(void)
{
    uint64_t used;
    uint64_t irq_flags;

    spin_lock_irqsave(&s_heap_lock, &irq_flags);
    used = used_bytes;
    spin_unlock_irqrestore(&s_heap_lock, irq_flags);
    return used;
}

/* The bytes callers asked for and have not freed. A block can be up to 48 bytes larger
 * than its request, by which free block it came from, so only this says whether code
 * gave back all that it took. */
uint64_t heap_get_requested(void)
{
    uint64_t requested;
    uint64_t irq_flags;

    spin_lock_irqsave(&s_heap_lock, &irq_flags);
    requested = requested_bytes;
    spin_unlock_irqrestore(&s_heap_lock, irq_flags);
    return requested;
}

uint64_t heap_get_free(void)
{
    uint64_t free_bytes;
    uint64_t irq_flags;

    spin_lock_irqsave(&s_heap_lock, &irq_flags);
    free_bytes = s_heap_poisoned ? 0ULL : s_free_bytes_total;
    spin_unlock_irqrestore(&s_heap_lock, irq_flags);

    return free_bytes;
}

static uint64_t s_heap_max_applied_gen = 0ULL;

uint64_t heap_set_max_mib_gen(uint32_t mib, uint64_t gen)
{
    uint64_t desired_bytes;
    uint64_t irq_flags;
    int applied = 0;

    if (mib < (uint32_t)HEAP_MIN_MAX_MIB)
        mib = (uint32_t)HEAP_MIN_MAX_MIB;
    if (mib > (uint32_t)HEAP_MAX_MAX_MIB)
        mib = (uint32_t)HEAP_MAX_MAX_MIB;
    desired_bytes = (uint64_t)mib * HEAP_MIB_BYTES;

    spin_lock_irqsave(&s_heap_lock, &irq_flags);
    if ((gen == 0ULL && s_heap_max_applied_gen == 0ULL) ||
        gen > s_heap_max_applied_gen) {
        if (desired_bytes < total_heap_size)
            desired_bytes = total_heap_size;
        s_heap_max_bytes = desired_bytes;
        if (gen != HEAP_MAX_GEN_BOOT && gen > s_heap_max_applied_gen)
            s_heap_max_applied_gen = gen;
        applied = 1;
    }
    spin_unlock_irqrestore(&s_heap_lock, irq_flags);
    return applied ? desired_bytes : 0ULL;
}

void heap_apply_max_mib_gen(uint32_t mib, uint64_t gen)
{
    uint64_t bytes = heap_set_max_mib_gen(mib, gen);

    if (bytes)
        klog(LOG_INFO, "mm", "Kernel heap: max cap set to %u MiB",
             (uint64_t)(bytes / HEAP_MIB_BYTES));
}

void heap_apply_registry_config(void)
{
    const kernel_config_t *kcfg = kernel_config_get();
    uint32_t reg_mib = 0U;
    uint32_t size = sizeof(reg_mib);
    uint32_t type = 0U;
    long rc;

    /* A limit on the boot command line holds for this boot, and the setting stays. */
    if (kcfg && kcfg->heap_max_mib != 0U) {
        uint32_t boot_mib = kcfg->heap_max_mib;

        if (boot_mib < (uint32_t)HEAP_MIN_MAX_MIB)
            boot_mib = (uint32_t)HEAP_MIN_MAX_MIB;
        if (boot_mib > (uint32_t)HEAP_MAX_MAX_MIB)
            boot_mib = (uint32_t)HEAP_MAX_MAX_MIB;
        heap_apply_max_mib_gen(boot_mib, HEAP_MAX_GEN_BOOT);
        return;
    }

    rc = RegGetValue(HKEY_LOCAL_MACHINE, "SYSTEM\\Memory", "HeapMaxMiB",
                     RRF_RT_REG_DWORD, &type, &reg_mib, &size);
    if (rc == ERROR_SUCCESS && size == sizeof(reg_mib))
        heap_apply_max_mib_gen(reg_mib, 0ULL);
}

#ifdef KERNEL_TESTS
uint64_t heap_test_set_max(uint64_t new_max_bytes)
{
    uint64_t prev;
    uint64_t irq_flags;

    spin_lock_irqsave(&s_heap_lock, &irq_flags);
    prev = s_heap_max_bytes;
    if (new_max_bytes > HEAP_MAX_MAX_MIB * HEAP_MIB_BYTES)
        new_max_bytes = HEAP_MAX_MAX_MIB * HEAP_MIB_BYTES;
    s_heap_max_bytes = new_max_bytes;
    spin_unlock_irqrestore(&s_heap_lock, irq_flags);
    return prev;
}

int heap_test_verify_all_canaries(void)
{
    struct heap_segment *seg;
    uint64_t irq_flags;
    int ok = 1;

    spin_lock_irqsave(&s_heap_lock, &irq_flags);
    for (seg = s_seg_head; seg; seg = seg->next) {
        if (!seg->canary_ptr ||
            *(volatile uint64_t *)seg->canary_ptr != seg->canary_val) {
            ok = 0;
            break;
        }
    }
    spin_unlock_irqrestore(&s_heap_lock, irq_flags);
    return ok;
}

/* Every published segment resolves to itself through the locked lookup at
 * its first and last byte, and one byte below its base does not. Returns the
 * number of segments checked, or -1 on the first mismatch. */
int heap_test_segment_index_check(void)
{
    uint64_t irq_flags;
    struct heap_segment *seg;
    uint32_t i;
    int n = 0;

    spin_lock_irqsave(&s_heap_lock, &irq_flags);
    if (!s_seg_by_base || s_seg_by_base_partial) {
        spin_unlock_irqrestore(&s_heap_lock, irq_flags);
        return -2;                       /* no complete index on this heap */
    }
    if (s_seg_by_base_n != s_seg_count) {
        spin_unlock_irqrestore(&s_heap_lock, irq_flags);
        return -1;                       /* a published segment missed the index */
    }
    /* One pass over the sorted index: each entry resolves to itself at its
     * first and last byte, and one byte below its base resolves to the
     * previous entry only when they touch. */
    for (i = 0U; i < s_seg_by_base_n && n >= 0; i++) {
        struct heap_segment *cur = s_seg_by_base[i];
        struct heap_segment *prev = i ? s_seg_by_base[i - 1U] : (struct heap_segment *)0;
        struct heap_segment *below = (prev && prev->base + prev->size == cur->base)
                                     ? prev : (struct heap_segment *)0;

        if ((prev && prev->base + prev->size > cur->base) ||
            heap_find_segment_locked((const void *)cur->base) != cur ||
            heap_find_segment_locked((const void *)(cur->base + cur->size - 1U)) != cur ||
            heap_find_segment_locked((const void *)(cur->base - 1U)) != below)
            n = -1;
        else
            n++;
    }
    /* Every published segment is found by the binary lookup. */
    for (seg = s_seg_head; seg && n >= 0; seg = seg->next)
        if (heap_find_segment_locked((const void *)seg->base) != seg)
            n = -1;
    spin_unlock_irqrestore(&s_heap_lock, irq_flags);
    return n;
}

int heap_test_same_segment(const void *a, const void *b)
{
    struct heap_segment *sa = heap_find_segment(a);
    struct heap_segment *sb = heap_find_segment(b);
    return (sa != (struct heap_segment *)0 && sa == sb) ? 1 : 0;
}

uint64_t heap_test_segment_size_of(const void *ptr)
{
    struct heap_segment *seg = heap_find_segment(ptr);
    return seg ? seg->size : 0ULL;
}

uint64_t heap_test_get_applied_gen(void)
{
    uint64_t gen;
    uint64_t irq_flags;

    spin_lock_irqsave(&s_heap_lock, &irq_flags);
    gen = s_heap_max_applied_gen;
    spin_unlock_irqrestore(&s_heap_lock, irq_flags);
    return gen;
}

void heap_test_set_applied_gen(uint64_t gen)
{
    uint64_t irq_flags;

    spin_lock_irqsave(&s_heap_lock, &irq_flags);
    s_heap_max_applied_gen = gen;
    spin_unlock_irqrestore(&s_heap_lock, irq_flags);
}

int heap_test_check_corrupted_canary(void)
{
    void *p = kmalloc(64);
    struct heap_segment *seg = (void *)0;
    struct block_header *blk = (void *)0;
    struct heap_fault fault = { HEAP_FAULT_NONE, 0, 0, 0 };
    uint64_t irq_flags;
    uint64_t saved;
    int r;

    if (!p)
        return 0;

    spin_lock_irqsave(&s_heap_lock, &irq_flags);
    seg = heap_find_segment_locked(p);
    if (!seg || !seg->canary_ptr) {
        spin_unlock_irqrestore(&s_heap_lock, irq_flags);
        kfree(p);
        return 0;
    }
    saved = *(volatile uint64_t *)seg->canary_ptr;
    *(volatile uint64_t *)seg->canary_ptr = saved ^ 0xA5A5A5A5A5A5A5A5ULL;
    r = heap_classify(p, (struct heap_segment **)0, &blk, &fault);
    *(volatile uint64_t *)seg->canary_ptr = saved;
    spin_unlock_irqrestore(&s_heap_lock, irq_flags);

    kfree(p);
    return (r == -1 && fault.cls == HEAP_FAULT_SEGMENT_CANARY) ? 1 : 0;
}

uint64_t heap_test_segment_overhead(uint64_t raw_pages)
{
    return heap_segment_overhead_bytes(raw_pages);
}

uint64_t heap_test_growth_bytes_for(size_t payload_sz)
{
    size_t need;
    if (payload_sz == 0 || payload_sz > KMALLOC_MAX)
        return 0ULL;
    need = (payload_sz + HEAP_REDZONE_BACK_SIZE + 15) & ~((size_t)15);
    return heap_pages_for_need(need) * HEAP_PAGE_SIZE;
}

void heap_test_candidate_pages(uint64_t *taken, uint64_t *returned)
{
    *taken    = __atomic_load_n(&s_test_candidate_taken, __ATOMIC_RELAXED);
    *returned = __atomic_load_n(&s_test_candidate_returned, __ATOMIC_RELAXED);
}

uint32_t heap_test_candidate_refusals(void)
{
    return __atomic_load_n(&s_test_candidate_refused, __ATOMIC_RELAXED);
}

uint64_t heap_test_largest_free_block(void)
{
    uint64_t largest = 0ULL;
    uint64_t irq_flags;

    spin_lock_irqsave(&s_heap_lock, &irq_flags);
    if (s_large_root) {
        struct block_header *cur = s_large_root;
        while (heap_free_prev(cur))
            cur = heap_free_prev(cur);
        largest = cur->size;
    } else if (s_small_mask != 0U) {
        uint32_t top = 31U - (uint32_t)__builtin_clz(s_small_mask);
        if (s_small_bins[top])
            largest = s_small_bins[top]->size;
    }
    spin_unlock_irqrestore(&s_heap_lock, irq_flags);
    return largest;
}
#endif /* KERNEL_TESTS */
