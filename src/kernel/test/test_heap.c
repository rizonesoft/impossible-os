/* ============================================================================
 * test_heap.c -- Kernel heap (kmalloc/kfree) unit tests
 * ============================================================================ */

#ifdef KERNEL_TESTS

#include "kernel/test/test.h"
#include "kernel/config.h"
#include "kernel/mm/heap.h"
#include "kernel/mm/pmm.h"
#include "kernel/panic.h"
#include "kernel/sched/dpc.h"
#include "kernel/sched/irql.h"          /* KeRaiseIrql / KeLowerIrql for gate test */
#include "kernel/sched/task.h"          /* kthread_create / thread_join / scheduler_enable */
#include "kernel/sched/workqueue.h"     /* sys_wq / workqueue_enqueue for growth report test */
#include "kernel/smp.h"
#include "kernel/types.h"
#include "registry.h"

/* Test: basic kmalloc + kfree round-trip */
static void test_heap_alloc_free(void)
{
    void *p = kmalloc(128);
    TEST_ASSERT(p != NULL, "kmalloc(128) returns non-NULL");

    /* Write pattern to verify memory is usable */
    uint8_t *bytes = (uint8_t *)p;
    for (int i = 0; i < 128; i++) {
        bytes[i] = (uint8_t)(i & 0xFF);
    }
    TEST_ASSERT(bytes[0] == 0 && bytes[127] == 127, "allocated memory is writable");

    kfree(p);
}

/* Test: zero-byte allocation */
static void test_heap_zero_alloc(void)
{
    void *p = kmalloc(0);
    TEST_ASSERT(p == NULL, "kmalloc(0) returns NULL");
}

/* Test: multiple allocations don't overlap */
static void test_heap_no_overlap(void)
{
    void *a = kmalloc(64);
    void *b = kmalloc(64);
    TEST_ASSERT(a != NULL && b != NULL, "both allocations succeed");
    TEST_ASSERT(a != b, "two allocations return different pointers");

    /* Verify they don't overlap: write to both, check integrity */
    uint8_t *pa = (uint8_t *)a;
    uint8_t *pb = (uint8_t *)b;
    for (int i = 0; i < 64; i++) {
        pa[i] = 0xAA;
        pb[i] = 0x55;
    }
    TEST_ASSERT(pa[0] == 0xAA && pb[0] == 0x55, "allocations do not overlap");

    kfree(b);
    kfree(a);
}

/* Test: kmalloc fault injection -- next call returns NULL, subsequent OK.
 * Verifies the per-CPU countdown hook arms correctly, triggers exactly
 * once, auto-resets to 0, and bumps the global trigger counter. */
static void test_heap_fault_inject_next(void)
{
    uint64_t pre = kmalloc_fail_injections_triggered();

    kmalloc_fail_next();
    void *a = kmalloc(16);
    TEST_ASSERT(a == NULL, "armed kmalloc_fail_next makes the next kmalloc fail");

    void *b = kmalloc(16);
    TEST_ASSERT(b != NULL, "subsequent kmalloc succeeds (counter auto-cleared)");
    kfree(b);

    uint64_t post = kmalloc_fail_injections_triggered();
    TEST_ASSERT_EQ(post - pre, 1u,
                   "injection counter increments by exactly 1 per forced NULL");
}

/* Test: kmalloc_fail_countdown_set(N) fails the N-th call, not earlier. */
static void test_heap_fault_inject_countdown(void)
{
    uint64_t pre = kmalloc_fail_injections_triggered();

    kmalloc_fail_countdown_set(3);
    void *a = kmalloc(32);  /* decrements to 2 */
    void *b = kmalloc(32);  /* decrements to 1 */
    void *c = kmalloc(32);  /* decrements to 0 -- fails */
    void *d = kmalloc(32);  /* counter cleared -- succeeds */

    TEST_ASSERT(a != NULL, "countdown=3: call 1 succeeds");
    TEST_ASSERT(b != NULL, "countdown=3: call 2 succeeds");
    TEST_ASSERT(c == NULL, "countdown=3: call 3 fails");
    TEST_ASSERT(d != NULL, "countdown=3: call 4 succeeds (counter cleared)");

    if (a) kfree(a);
    if (b) kfree(b);
    if (d) kfree(d);

    uint64_t post = kmalloc_fail_injections_triggered();
    TEST_ASSERT_EQ(post - pre, 1u,
                   "countdown=3 triggers injection counter exactly once");
}

/* Test: kmalloc_fail_countdown_clear disarms a pending trap. */
static void test_heap_fault_inject_clear(void)
{
    uint64_t pre = kmalloc_fail_injections_triggered();

    kmalloc_fail_countdown_set(1);   /* arm */
    kmalloc_fail_countdown_clear();  /* disarm */

    void *a = kmalloc(16);
    TEST_ASSERT(a != NULL,
                "clear disarms a pending next-call-fails trap");
    kfree(a);

    uint64_t post = kmalloc_fail_injections_triggered();
    TEST_ASSERT_EQ(post - pre, 0u,
                   "cleared countdown does not touch the injection counter");
}

/* Test: heap state is unchanged on a forced NULL. */
static void test_heap_fault_inject_no_state_change(void)
{
    uint64_t used_before = heap_get_used();
    kmalloc_fail_next();
    void *a = kmalloc(64);
    uint64_t used_after = heap_get_used();
    TEST_ASSERT(a == NULL, "forced NULL on arm");
    TEST_ASSERT_EQ(used_after, used_before,
                   "forced NULL does not mutate heap used_bytes");
}

/* Test: fault-injection hook is thread-context-only. An armed countdown
 * must not be consumed by a kmalloc made at DISPATCH_LEVEL (simulating
 * an IRQ-context allocator on the same CPU). This closes the Codex
 * medium finding that IRQ-path allocations could otherwise steal the
 * injection from the thread-context test that armed it. */
static void test_heap_fault_inject_irql_gate(void)
{
    uint64_t pre = kmalloc_fail_injections_triggered();
    kmalloc_fail_next();

    KIRQL old;
    KeRaiseIrql(DISPATCH_LEVEL, &old);
    void *a = kmalloc(16);
    KeLowerIrql(old);
    TEST_ASSERT(a != NULL,
                "kmalloc at DISPATCH_LEVEL does NOT consume the pending injection");
    if (a) kfree(a);

    /* Back at PASSIVE_LEVEL, the injection should still be pending. */
    void *b = kmalloc(16);
    TEST_ASSERT(b == NULL,
                "injection pending after IRQ-context bypass -- thread context still fails");

    uint64_t post = kmalloc_fail_injections_triggered();
    TEST_ASSERT_EQ(post - pre, 1u,
                   "IRQ-context allocation did not increment injection counter");
}

/* task-filter: when kmalloc_fail_task_filter_set(pid) is armed,
 * only calls from the matching task fire the countdown. Calls from
 * foreign tasks skip the hook without consuming the countdown. */
static void test_heap_fault_inject_task_filter(void)
{
    uint64_t pre = kmalloc_fail_injections_triggered();

    /* Arm for foreign PID -- task_current()->pid is the runner thread,
     * so our kmalloc should SKIP the hook with countdown untouched. */
    kmalloc_fail_next();
    kmalloc_fail_task_filter_set(0xFFFFFFFFu);
    void *a = kmalloc(16);
    TEST_ASSERT(a != NULL,
                "task-filter skips non-matching task -- kmalloc succeeds");
    kfree(a);
    TEST_ASSERT_EQ(kmalloc_fail_injections_triggered(), pre,
                   "injection counter unchanged when task-filter does not match");

    /* Verify the countdown is STILL armed -- foreign-task filter path
     * must not consume the countdown. Clear the filter and expect the
     * next kmalloc to fire. */
    kmalloc_fail_task_filter_clear();
    void *b = kmalloc(16);
    TEST_ASSERT(b == NULL,
                "countdown still armed after task-filter skip -- fires now");
    uint64_t post = kmalloc_fail_injections_triggered();
    TEST_ASSERT_EQ(post - pre, 1u, "exactly one forced NULL after filter clear");
}

/* max-injections cap with auto-reload: arming max_injections_set(N)
 * and kmalloc_fail_next() ONCE causes the next N calls to return NULL;
 * subsequent calls succeed. Proves the hook auto-reloads the countdown
 * between fires while the cap has not been reached, then stops. */
static void test_heap_fault_inject_max_cap(void)
{
    uint64_t pre = kmalloc_fail_injections_triggered();

    kmalloc_fail_max_injections_set(3);
    kmalloc_fail_next();   /* single arm; auto-reload fires the rest */

    int null_hits = 0;
    for (int i = 0; i < 10; i++) {
        void *p = kmalloc(16);
        if (!p) {
            null_hits++;
        } else {
            kfree(p);
        }
    }
    TEST_ASSERT_EQ(null_hits, 3,
                   "max_injections=3 + single arm produces exactly 3 NULLs via auto-reload");
    TEST_ASSERT_EQ(kmalloc_fail_injections_triggered() - pre, 3u,
                   "injection counter advanced by exactly 3");
    TEST_ASSERT_EQ(kmalloc_fail_fired_counter(), 3u,
                   "per-CPU fired counter equals cap after auto-reload stops");

    kmalloc_fail_max_injections_clear();
}

/* Test: krealloc grows allocation */
static void test_heap_realloc(void)
{
    void *p = kmalloc(32);
    TEST_ASSERT(p != NULL, "initial kmalloc(32) for realloc test");

    uint8_t *bytes = (uint8_t *)p;
    for (int i = 0; i < 32; i++) {
        bytes[i] = (uint8_t)i;
    }

    void *p2 = krealloc(p, 128);
    TEST_ASSERT(p2 != NULL, "krealloc(p, 128) returns non-NULL");

    /* Original data should be preserved */
    bytes = (uint8_t *)p2;
    TEST_ASSERT(bytes[0] == 0 && bytes[31] == 31, "krealloc preserves original data");

    kfree(p2);
}

/* What callers asked for is counted to the byte, whatever the size of the block given. */
static void test_heap_counts_requested(void)
{
    const uint64_t before = heap_get_requested(), used = heap_get_used();
    void *a = kmalloc(1001), *b = kmalloc(77);

    TEST_ASSERT(a && b, "two buffers");
    TEST_ASSERT_EQ(heap_get_requested(), before + 1078u, "both sizes");
    TEST_ASSERT(heap_get_used() - used >= 1078u, "in blocks at least as large");
    a = krealloc(a, 301);
    TEST_ASSERT_EQ(heap_get_requested(), before + 378u, "one made smaller");
    a = krealloc(a, 305);
    TEST_ASSERT_EQ(heap_get_requested(), before + 382u, "a little larger in its block");
    a = krealloc(a, 2003);
    TEST_ASSERT_EQ(heap_get_requested(), before + 2080u, "and much larger");
    kfree(a);
    kfree(b);
    TEST_ASSERT_EQ(heap_get_requested(), before, "and neither once freed");
}

/* Test: kmalloc returns 16-byte-aligned user pointers (hardened header is
 * sized to a multiple of 16 so DMA / cast-to-struct callers can rely on it). */
static void test_heap_alignment(void)
{
    static const size_t sizes[] = { 1, 8, 15, 16, 17, 64, 100, 256, 4096 };
    for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        void *p = kmalloc(sizes[i]);
        TEST_ASSERT(p != NULL, "kmalloc returns non-NULL for alignment test");
        TEST_ASSERT_EQ((uint64_t)((uintptr_t)p & 15u), 0u,
                       "kmalloc pointer is 16-byte aligned");
        kfree(p);
    }
}

/* Test: init-on-alloc zeroes the user region (Linux INIT_ON_ALLOC parity). */
static void test_heap_init_on_alloc(void)
{
    uint8_t *p = (uint8_t *)kmalloc(96);
    TEST_ASSERT(p != NULL, "kmalloc(96) non-NULL");
    int all_zero = 1;
    for (int i = 0; i < 96; i++)
        if (p[i] != 0) { all_zero = 0; break; }
    TEST_ASSERT(all_zero, "kmalloc user region is zeroed on allocation");
    kfree(p);
}

/* Test: kmalloc_zeroed always returns a zeroed region. */
static void test_heap_zeroed_alloc(void)
{
    uint8_t *p = (uint8_t *)kmalloc_zeroed(200);
    TEST_ASSERT(p != NULL, "kmalloc_zeroed(200) non-NULL");
    TEST_ASSERT_EQ((uint64_t)((uintptr_t)p & 15u), 0u, "kmalloc_zeroed 16-aligned");
    int all_zero = 1;
    for (int i = 0; i < 200; i++)
        if (p[i] != 0) { all_zero = 0; break; }
    TEST_ASSERT(all_zero, "kmalloc_zeroed region is fully zeroed");
    kfree(p);
}

/* Test: tagged alloc + matched-tag free completes without a corruption
 * BugCheck (the mismatch path halts and so cannot be exercised here). */
/* Freed data must not linger in the pool. Reading the block after kfree would
 * race whichever CPU allocates next, so this reads from the allocator's own
 * observation point, where the block is scrubbed and not yet reusable. */
static const void *volatile s_scrub_watch;
static volatile uint32_t s_scrub_seen;
static volatile uint32_t s_scrub_nonzero;
static volatile uint64_t s_scrub_bytes;
static volatile int s_scrub_refree;

static void heap_test_note_scrub(const void *payload, size_t bytes)
{
    const volatile uint8_t *b = (const volatile uint8_t *)payload;
    uint32_t nonzero = 0;
    size_t i;

    if (payload != s_scrub_watch)
        return;
    for (i = 0; i < bytes; i++) {
        if (b[i] != 0) nonzero++;
    }
    s_scrub_nonzero = nonzero;
    s_scrub_bytes = bytes;
    s_scrub_seen++;
    /* A duplicate free landing inside the scrub window, on purpose. It must
     * neither scrub nor finish the free. Disarmed first so a regression counts
     * a second observation instead of recursing without end. */
    if (s_scrub_refree) {
        s_scrub_refree = 0;
        kfree((void *)payload);
    }
}

static void heap_scrub_arm(void *p, uint32_t bytes)
{
    volatile uint8_t *b = (volatile uint8_t *)p;
    uint32_t i;

    for (i = 0; i < bytes; i++) b[i] = 0xA5;
    s_scrub_seen = 0;
    s_scrub_nonzero = 0xFFFFFFFFu;
    s_scrub_bytes = 0;
    s_scrub_refree = 0;
    s_scrub_watch = p;
}

static void test_heap_zero_on_free(void)
{
    enum { SCRUB_BYTES = 3001, TAG = 0x42525453u };
    void *p;
    void *blocker;
    void *moved;

    heap_test_scrub_observer = heap_test_note_scrub;

    p = kmalloc(SCRUB_BYTES);
    TEST_ASSERT(p != 0, "the kfree scrub block allocates");
    if (p) {
        heap_scrub_arm(p, SCRUB_BYTES);
        kfree(p);
        TEST_ASSERT_EQ(s_scrub_seen, 1u, "kfree reaches the scrub once");
        TEST_ASSERT_EQ(s_scrub_bytes, (uint64_t)SCRUB_BYTES, "over the requested size");
        TEST_ASSERT_EQ(s_scrub_nonzero, 0u, "kfree scrubs every requested byte");
    }

    p = kmalloc_tagged(SCRUB_BYTES, TAG);
    TEST_ASSERT(p != 0, "the tagged scrub block allocates");
    if (p) {
        heap_scrub_arm(p, SCRUB_BYTES);
        kfree_tagged(p, TAG);
        TEST_ASSERT_EQ(s_scrub_seen, 1u, "kfree_tagged reaches the scrub once");
        TEST_ASSERT_EQ(s_scrub_nonzero, 0u, "kfree_tagged scrubs every requested byte");
    }

    /* A blocker of p's own size cannot land in a hole before p, since first fit
     * gave p the first hole that large. So what follows p is either the blocker
     * or a remainder too small for it, and growing fourfold has to move p. */
    p = kmalloc(SCRUB_BYTES);
    blocker = kmalloc(SCRUB_BYTES);
    TEST_ASSERT(p != 0 && blocker != 0, "the krealloc scrub blocks allocate");
    if (p && blocker) {
        heap_scrub_arm(p, SCRUB_BYTES);
        moved = krealloc(p, SCRUB_BYTES * 4u);
        TEST_ASSERT(moved != 0, "krealloc grows the block");
        TEST_ASSERT(moved != p, "krealloc had to move it");
        TEST_ASSERT_EQ(s_scrub_seen, 1u, "krealloc scrubs the copy it leaves behind");
        TEST_ASSERT_EQ(s_scrub_nonzero, 0u, "and scrubs every requested byte");
        kfree(moved);
    } else if (p) {
        kfree(p);
    }
    kfree(blocker);

    /* A shrink lowers req_size, so a later free would never reach the tail.
     * Verify pre-publication scrubbing via heap_test_scrub_observer (since the
     * split writes a free-block header into the returned tail past offset 32). */
    p = kmalloc(SCRUB_BYTES);
    TEST_ASSERT(p != 0, "the shrink scrub block allocates");
    if (p) {
        const volatile uint8_t *b = (const volatile uint8_t *)p;

        heap_scrub_arm(p, SCRUB_BYTES);
        s_scrub_watch = (const uint8_t *)p + 24;
        TEST_ASSERT(krealloc(p, 16) == p, "a shrink stays in place");
        TEST_ASSERT_EQ(s_scrub_seen, 1u, "a shrink scrubs the tail before publishing it");
        TEST_ASSERT_EQ(s_scrub_bytes, (size_t)(SCRUB_BYTES - 24),
                       "a shrink scrubs every discarded byte");
        TEST_ASSERT_EQ(s_scrub_nonzero, 0u, "a shrink leaves zero stale bytes in the tail");
        TEST_ASSERT_EQ(b[15], 0xA5, "and keeps the bytes it was asked to keep");
        kfree(p);
    }

    /* The duplicate free inside the scrub window: one scrub, one free. */
    p = kmalloc(SCRUB_BYTES);
    TEST_ASSERT(p != 0, "the duplicate-free block allocates");
    if (p) {
        void *again;

        heap_scrub_arm(p, SCRUB_BYTES);
        s_scrub_refree = 1;
        kfree(p);
        TEST_ASSERT_EQ(s_scrub_refree, 0, "the duplicate free ran inside the window");
        TEST_ASSERT_EQ(s_scrub_seen, 1u, "a duplicate free does not scrub");
        again = kmalloc(16);
        TEST_ASSERT(again != 0, "the heap survives a duplicate free");
        kfree(again);
    }

    heap_test_scrub_observer = 0;
    s_scrub_watch = 0;
}

static void test_heap_tagged_roundtrip(void)
{
    uint32_t tag = 0x54534554u; /* 'TEST' */
    uint8_t *p = (uint8_t *)kmalloc_tagged(48, tag);
    TEST_ASSERT(p != NULL, "kmalloc_tagged(48) non-NULL");
    for (int i = 0; i < 48; i++) p[i] = (uint8_t)i;
    kfree_tagged(p, tag);   /* matching tag -> clean free, no panic */
    /* Heap remains usable after the tagged free (proves it did not poison
     * or corrupt the free list). */
    void *p2 = kmalloc(32);
    TEST_ASSERT(p2 != NULL, "heap usable after matched kfree_tagged");
    kfree(p2);
}

/* Test: writing exactly req_size bytes then freeing does NOT trip the back
 * redzone (it sits immediately after the requested region, not within it). */
static void test_heap_redzone_exact_fit(void)
{
    uint8_t *p = (uint8_t *)kmalloc(100);
    TEST_ASSERT(p != NULL, "kmalloc(100) non-NULL");
    for (int i = 0; i < 100; i++) p[i] = 0xAB;   /* fill the whole request */
    kfree(p);   /* redzones intact -> no corruption BugCheck */
    /* Heap remains usable after the exact-fit free (no false-positive
     * redzone trip would have poisoned it). */
    void *p2 = kmalloc(100);
    TEST_ASSERT(p2 != NULL, "heap usable after exact-fit free");
    kfree(p2);
}

/* Test: on-demand dynamic growth into a new segment regardless of prior
 * free-list layout (and clean refusal when cap headroom is insufficient),
 * heap_owns across segments, and intact trailing canaries. */
static void test_heap_dynamic_growth_and_isolation(void)
{
    uint32_t segs_before  = heap_get_segment_count();
    uint64_t total_before = heap_get_total();
    uint64_t max_cap      = heap_get_max();
    uint64_t largest      = heap_test_largest_free_block();
    /* Requesting at least `largest` requires align16(req + REDZONE_BYTES) > largest,
     * which mathematically misses every existing free block on the first call. */
    size_t   req_sz   = (largest >= 32768ULL) ? (size_t)largest : 32768U;
    uint64_t need_seg = heap_test_growth_bytes_for(req_sz);
    uint8_t *p;

    /* Boundary check: 224 KiB payload must round to a single 256 KiB segment. */
    TEST_ASSERT_EQ(heap_test_growth_bytes_for(224U * 1024U), 256ULL * 1024ULL,
                   "224 KiB payload fits in exact 256 KiB segment quantum");

    if (total_before + need_seg > max_cap) {
        /* Under a constrained cap (e.g. 1 MiB), growth must refuse cleanly. */
        p = (uint8_t *)kmalloc(req_sz);
        TEST_ASSERT(p == NULL, "growth beyond constrained cap returns NULL");
        if (p)
            kfree(p);
        TEST_ASSERT_EQ(heap_get_segment_count(), segs_before,
                       "segment count unchanged under constrained cap");
        return;
    }

    p = (uint8_t *)kmalloc(req_sz);
    TEST_ASSERT(p != NULL, "growth-triggering allocation succeeded");
    if (!p)
        return;

    p[0]          = 0x41;
    p[req_sz - 1] = 0x82;
    TEST_ASSERT(heap_get_segment_count() > segs_before,
                "heap grew by adding at least one new segment");
    TEST_ASSERT(heap_get_total() > total_before,
                "total_heap_size increased after growth");
    TEST_ASSERT_EQ(heap_owns(p), 1, "heap_owns() returns 1 on newly grown segment");
    TEST_ASSERT_EQ(heap_test_verify_all_canaries(), 1,
                   "all segment canaries intact after growth");

    kfree(p);
    TEST_ASSERT_EQ(heap_test_verify_all_canaries(), 1,
                   "all segment canaries intact after multi-segment kfree");
}

/* Test: oversized single allocation (>= 256 KiB, e.g. IXFS 8 GiB bitmap),
 * tight 504 KiB-in-512 KiB rounding (strictly within prev_max and forcing a
 * fresh segment), forced cross-segment krealloc move with tag preservation and
 * zeroed extension, and intact original on cap failure. */
static void test_heap_oversized_alloc_and_krealloc(void)
{
    const size_t sz_504k = 504U * 1024U;
    const size_t sz1     = 262144U; /* 256 KiB payload */
    const uint32_t tag   = 0x48454150U; /* 'HEAP' */
    uint64_t prev_max;
    uint64_t total_before;
    uint32_t segs_before;
    uint64_t p_seg_sz;
    size_t   sz2;
    uint8_t *p504;
    uint8_t *p;
    uint8_t *p2;
    uint8_t *fail_grow;

    /* 1) Tight rounding check: pin any existing >= 504 KiB free blocks so
     * kmalloc(504 KiB) MUST grow, then cap headroom to exactly 512 KiB
     * (never exceeding prev_max) and assert exactly 1 segment (+512 KiB)
     * was added. */
    prev_max = heap_get_max();
    {
        void *pin[16];
        uint32_t npin = 0U;
        uint32_t i;

        while (npin < 16U && heap_test_largest_free_block() >= sz_504k) {
            void *f = kmalloc(sz_504k);
            if (!f)
                break;
            pin[npin++] = f;
        }

        total_before = heap_get_total();
        segs_before  = heap_get_segment_count();
        if (heap_test_largest_free_block() < sz_504k &&
            total_before + 512ULL * 1024ULL <= prev_max) {
            (void)heap_test_set_max(total_before + 512ULL * 1024ULL);
            p504 = (uint8_t *)kmalloc(sz_504k);
            (void)heap_test_set_max(prev_max);
            TEST_ASSERT(p504 != NULL,
                        "504 KiB allocation fits in 512 KiB growth quantum under tight cap");
            TEST_ASSERT_EQ(heap_get_segment_count(), segs_before + 1U,
                           "504 KiB tight-cap allocation added exactly 1 new segment");
            TEST_ASSERT_EQ(heap_get_total(), total_before + 512ULL * 1024ULL,
                           "504 KiB tight-cap allocation grew by exactly 512 KiB");
            TEST_ASSERT(heap_get_total() <= prev_max,
                        "tight-rounding growth remained within original cap");
            if (p504) {
                p504[0]           = 0x11;
                p504[sz_504k - 1] = 0x22;
                kfree(p504);
            }
        } else {
            TEST_SKIP("tight-rounding 504 KiB precondition unavailable under current cap");
        }

        for (i = 0U; i < npin; i++)
            kfree(pin[i]);
    }

    /* 2) Tagged 256 KiB allocation -> forced cross-segment krealloc to sz2 >=
     * owning segment's total raw size so neither in-place merge nor same-segment
     * relocation is mathematically possible regardless of free-list layout. */
    if (heap_test_largest_free_block() < sz1 &&
        heap_get_total() + heap_test_growth_bytes_for(sz1) > prev_max) {
        p = (uint8_t *)kmalloc_tagged(sz1, tag);
        TEST_ASSERT(p == NULL, "256 KiB allocation refuses cleanly under constrained cap");
        if (p)
            kfree_tagged(p, tag);
        return;
    }

    p = (uint8_t *)kmalloc_tagged(sz1, tag);
    TEST_ASSERT(p != NULL, "kmalloc_tagged(256 KiB) succeeds");
    if (!p)
        return;
    TEST_ASSERT_EQ(heap_owns(p), 1, "heap_owns() covers oversized segment");
    p[0]       = 0x5A;
    p[sz1 - 1] = 0xA5;

    p_seg_sz = heap_test_segment_size_of(p);
    sz2 = 524288U;
    if (p_seg_sz > (uint64_t)sz2)
        sz2 = (size_t)p_seg_sz;

    /* Capped krealloc failure must leave original allocation intact. Request
     * strictly more than the largest existing free block plus current payload
     * so neither in-place merge nor reuse of any existing segment can satisfy it. */
    {
        size_t fail_sz = (size_t)(heap_test_largest_free_block() + sz1 + 65536ULL);
        if (fail_sz < sz2)
            fail_sz = sz2;
        prev_max  = heap_test_set_max(heap_get_total());
        fail_grow = (uint8_t *)krealloc(p, fail_sz);
        (void)heap_test_set_max(prev_max);
        TEST_ASSERT(fail_grow == NULL, "capped krealloc fails cleanly");
        if (fail_grow != NULL) {
            kfree_tagged(fail_grow, tag);
            return;
        }
    }
    TEST_ASSERT(p[0] == 0x5A && p[sz1 - 1] == 0xA5,
                "failed krealloc left original payload intact");

    /* Uncapped krealloc forces move into a different segment when cap headroom
     * accommodates sz2 (otherwise verifies clean refusal). */
    if (heap_test_largest_free_block() < sz2 &&
        heap_get_total() + heap_test_growth_bytes_for(sz2) > prev_max) {
        p2 = (uint8_t *)krealloc(p, sz2);
        TEST_ASSERT(p2 == NULL, "relocation beyond constrained cap returns NULL");
        if (p2)
            kfree_tagged(p2, tag);
        else
            kfree_tagged(p, tag);
        return;
    }

    p2 = (uint8_t *)krealloc(p, sz2);
    TEST_ASSERT(p2 != NULL, "krealloc(256 KiB -> cross-segment) succeeds");
    if (!p2) {
        kfree_tagged(p, tag);
        return;
    }
    TEST_ASSERT(p2 != p, "krealloc moved allocation to a new address");
    TEST_ASSERT_EQ(heap_test_same_segment(p, p2), 0,
                   "krealloc moved across segments");
    TEST_ASSERT(p2[0] == 0x5A && p2[sz1 - 1] == 0xA5,
                "krealloc preserved payload bytes across segment move");
    TEST_ASSERT(p2[sz1] == 0x00 && p2[sz2 - 1] == 0x00,
                "krealloc zeroed newly extended tail");
    p2[sz2 - 1] = 0x3C;
    kfree_tagged(p2, tag); /* verifies pool tag preserved across segment move */
    TEST_ASSERT_EQ(heap_test_verify_all_canaries(), 1,
                   "segment canaries intact after cross-segment krealloc and tagged free");
}

/* Test: RDRAND-seeded segment canary detects tampering cleanly. */
static void test_heap_segment_canary_detection(void)
{
    TEST_ASSERT_EQ(heap_test_verify_all_canaries(), 1,
                   "all live segment canaries match expected secret");
    TEST_ASSERT_EQ(heap_test_check_corrupted_canary(), 1,
                   "tampered segment canary triggers HEAP_FAULT_SEGMENT_CANARY");
}

static uint8_t s_orig_reg_buf[REG_MAX_VALUE_SIZE];

/* The cap an absent or malformed HeapMaxMiB installs: the default, never
 * below what the heap already holds. */
static uint64_t s_default_cap(void)
{
    uint64_t cap = (uint64_t)HEAP_DEFAULT_MAX_MIB_VALUE * 1024ULL * 1024ULL;

    return heap_get_total() > cap ? heap_get_total() : cap;
}

static uint64_t s_cap_for_mib(uint32_t mib)
{
    uint64_t cap = (uint64_t)mib * 1024ULL * 1024ULL;

    return heap_get_total() > cap ? heap_get_total() : cap;
}

/* A LAST_SET watcher on SYSTEM\\Memory records the cap it sees and tries
 * an allocation that needs growth past the lowered cap. */
static uint64_t s_cap_seen_by_watcher;
static size_t   s_watch_grow_sz;
static int      s_watch_grow_got;
static void heap_cap_watch_cb(const char *key_path, uint32_t change_type,
                              const char *value_name, void *ctx)
{
    void *p;

    (void)key_path; (void)change_type; (void)value_name; (void)ctx;
    s_cap_seen_by_watcher = heap_get_max();
    if (!s_watch_grow_sz)
        return;
    p = kmalloc(s_watch_grow_sz);
    s_watch_grow_got = p != NULL;
    if (p)
        kfree(p);
}

/* The cap follows the HeapMaxMiB the tree holds, whichever mutation moved it,
 * and is enforced before a watcher hears of the change. */
static void test_heap_cap_follows_registry_binding(void)
{
    HKEY mem = (HKEY)0, alt = (HKEY)0;
    uint64_t id, prev_max = heap_get_max();
    uint32_t v24 = 24U, v20 = 20U;

    if (RegCreateKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\Memory", 0, (void *)0, 0,
                       KEY_ALL_ACCESS, (void *)0, &mem, (void *)0) != ERROR_SUCCESS) {
        TEST_SKIP("no HKLM\\SYSTEM\\Memory key");
        return;
    }
    TEST_ASSERT_EQ(RegSetValueEx(mem, "HeapMaxMiB", 0, REG_DWORD,
                                 (const uint8_t *)&v20, sizeof(v20)), ERROR_SUCCESS,
                   "Memory holds HeapMaxMiB=20");
    TEST_ASSERT_EQ(heap_get_max(), s_cap_for_mib(20U), "the cap is 20 MiB");

    /* A watcher hears of a lowered cap only once the heap enforces it: a high
     * cap that admits a growth, then a low one at the committed total. */
    {
        uint64_t mib = 1024ULL * 1024ULL;
        size_t sz = (size_t)(heap_test_largest_free_block() + 4096ULL);
        uint64_t grow = heap_test_growth_bytes_for(sz);
        /* Rounded down, so the effective low cap is the committed total
         * (floor) and any growth exceeds it. */
        uint32_t lo = (uint32_t)(heap_get_total() / mib);
        uint32_t hi = (uint32_t)((heap_get_total() + grow + mib - 1ULL) / mib) + 1U;
        uint32_t segs = heap_get_segment_count();

        if (lo == 0U)
            lo = 1U;
        if (hi > 256U || !grow || heap_get_total() + grow <= s_cap_for_mib(lo)) {
            TEST_SKIP("cap-lowering fixture: no growth fits under the 256 MiB clamp");
        } else {
            TEST_ASSERT_EQ(RegSetValueEx(mem, "HeapMaxMiB", 0, REG_DWORD,
                                         (const uint8_t *)&hi, sizeof(hi)), ERROR_SUCCESS,
                           "a cap that admits the growth");
            id = reg_notify_register(mem, REG_NOTIFY_CHANGE_LAST_SET, 0, heap_cap_watch_cb,
                                     (void *)0, 0);
            TEST_ASSERT(id != 0, "a LAST_SET watcher on Memory");
            s_cap_seen_by_watcher = 0;
            s_watch_grow_sz = sz;
            s_watch_grow_got = -1;
            TEST_ASSERT_EQ(RegSetValueEx(mem, "HeapMaxMiB", 0, REG_DWORD,
                                         (const uint8_t *)&lo, sizeof(lo)), ERROR_SUCCESS,
                           "the cap lowered to the committed total");
            s_watch_grow_sz = 0;
            if (id)
                RegUnregisterNotify(id);
            TEST_ASSERT_EQ(s_cap_seen_by_watcher, s_cap_for_mib(lo),
                           "the watcher saw the lowered cap already enforced");
            TEST_ASSERT_EQ(s_watch_grow_got, 0, "the watcher's growth past the lowered cap is refused");
            TEST_ASSERT_EQ(heap_get_segment_count(), segs, "no segment published past the cap");
        }
        TEST_ASSERT_EQ(RegSetValueEx(mem, "HeapMaxMiB", 0, REG_DWORD,
                                     (const uint8_t *)&v24, sizeof(v24)), ERROR_SUCCESS,
                       "HeapMaxMiB=24");
    }

    /* A sibling holding another cap renamed into place is the cap. */
    TEST_ASSERT_EQ(RegCreateKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\MemoryAlt", 0, (void *)0, 0,
                                  KEY_ALL_ACCESS, (void *)0, &alt, (void *)0), ERROR_SUCCESS,
                   "a sibling key");
    if (alt) {
        TEST_ASSERT_EQ(RegSetValueEx(alt, "HeapMaxMiB", 0, REG_DWORD,
                                     (const uint8_t *)&v20, sizeof(v20)), ERROR_SUCCESS,
                       "the sibling holds HeapMaxMiB=20");
        TEST_ASSERT_EQ(heap_get_max(), s_cap_for_mib(24U), "a sibling's value is not the cap");
        TEST_ASSERT_EQ(RegRenameKey(HKEY_LOCAL_MACHINE, "SYSTEM\\Memory", "MemorySaved"),
                       ERROR_SUCCESS, "Memory renamed away");
        TEST_ASSERT_EQ(heap_get_max(), s_default_cap(), "no Memory key: the default cap");
        TEST_ASSERT_EQ(RegRenameKey(HKEY_LOCAL_MACHINE, "SYSTEM\\MemoryAlt", "Memory"),
                       ERROR_SUCCESS, "the sibling renamed into Memory");
        TEST_ASSERT_EQ(heap_get_max(), s_cap_for_mib(20U), "the renamed-in value is the cap");
        TEST_ASSERT_EQ(RegRenameKey(HKEY_LOCAL_MACHINE, "SYSTEM\\Memory", "MemoryAlt"),
                       ERROR_SUCCESS, "the sibling renamed back");
        TEST_ASSERT_EQ(RegRenameKey(HKEY_LOCAL_MACHINE, "SYSTEM\\MemorySaved", "Memory"),
                       ERROR_SUCCESS, "Memory restored");
        TEST_ASSERT_EQ(heap_get_max(), s_cap_for_mib(24U), "the restored value is the cap");
        RegCloseKey(alt);
        (void)RegDeleteTree(HKEY_LOCAL_MACHINE, "SYSTEM\\MemoryAlt");
        (void)RegDeleteKey(HKEY_LOCAL_MACHINE, "SYSTEM\\MemoryAlt");
    }

    /* A zero value (clamped to the 1 MiB floor) does not outlive its key. */
    {
        uint32_t zero = 0U;

        TEST_ASSERT_EQ(RegSetValueEx(mem, "HeapMaxMiB", 0, REG_DWORD,
                                     (const uint8_t *)&zero, sizeof(zero)), ERROR_SUCCESS,
                       "HeapMaxMiB=0");
        TEST_ASSERT_EQ(heap_get_max(), s_cap_for_mib(1U), "a zero cap clamps to the floor");
        TEST_ASSERT_EQ(RegRenameKey(HKEY_LOCAL_MACHINE, "SYSTEM\\Memory", "MemorySaved"),
                       ERROR_SUCCESS, "Memory holding a zero renamed away");
        TEST_ASSERT_EQ(heap_get_max(), s_default_cap(), "after a zero, no Memory key: the default");
        TEST_ASSERT_EQ(RegRenameKey(HKEY_LOCAL_MACHINE, "SYSTEM\\MemorySaved", "Memory"),
                       ERROR_SUCCESS, "Memory restored");
    }

    /* Deleting the value is the default, not the last value seen. */
    TEST_ASSERT_EQ(RegDeleteValue(mem, "HeapMaxMiB"), ERROR_SUCCESS, "HeapMaxMiB deleted");
    TEST_ASSERT_EQ(heap_get_max(), s_default_cap(), "a deleted HeapMaxMiB: the default cap");

    /* A limit on the boot command line, and none saved: it stays until one is set. */
    registry_test_heap_policy_forget();
    heap_apply_max_mib_gen(128U, HEAP_MAX_GEN_BOOT);
    TEST_ASSERT(RegRenameKey(HKEY_LOCAL_MACHINE, "SYSTEM\\Recovery", "RecoveryAway") == ERROR_SUCCESS &&
                    RegRenameKey(HKEY_LOCAL_MACHINE, "SYSTEM\\RecoveryAway", "Recovery") == ERROR_SUCCESS,
                "another key renamed");
    TEST_ASSERT_EQ(heap_get_max(), 128ULL * 1024ULL * 1024ULL, "does not put the default cap in its place");
    /* One that says the same as the default: its going is a change all the same. */
    {
        uint32_t same = (uint32_t)(s_default_cap() / (1024ULL * 1024ULL));

        (void)RegSetDword(mem, "HeapMaxMiB", same);
        heap_apply_max_mib_gen(128U, HEAP_MAX_GEN_BOOT);
        TEST_ASSERT_EQ(heap_get_max(), 128ULL * 1024ULL * 1024ULL, "a boot limit over a saved one");
        TEST_ASSERT_EQ(RegDeleteValue(mem, "HeapMaxMiB"), ERROR_SUCCESS, "which is deleted");
        TEST_ASSERT_EQ(heap_get_max(), s_default_cap(), "is followed by the default");
    }
    {
        uint32_t back = (uint32_t)(prev_max / (1024ULL * 1024ULL));
        (void)RegSetValueEx(mem, "HeapMaxMiB", 0, REG_DWORD, (const uint8_t *)&back,
                            sizeof(back));
    }
    RegCloseKey(mem);
    (void)heap_test_set_max(prev_max);
}
static boot_args_t s_heap_boot_args;

/* Test: heap maximum cap blocks growth cleanly and live RegSetValueEx writes
 * to HKLM\SYSTEM\Memory\HeapMaxMiB automatically propagate to heap_get_max()
 * with proper clamping, type/size validation, and full REG_MAX_VALUE_SIZE
 * unfiltered snapshot/restore. */
static void test_heap_max_cap_and_registry(void)
{
    uint64_t cur_total = heap_get_total();
    uint64_t prev_max  = heap_test_set_max(cur_total);
    uint64_t taken0, ret0, taken1, ret1;
    void *blocked;
    HKEY hkey = (HKEY)0;
    uint32_t orig_len = (uint32_t)sizeof(s_orig_reg_buf);
    uint32_t orig_type = 0U;
    int had_orig = 0;
    long rc;
    long q_rc;
    uint32_t val;

    /* Request strictly larger than total_heap_size cannot fit and must NOT grow. */
    heap_test_candidate_pages(&taken0, &ret0);
    blocked = kmalloc((size_t)(cur_total + 4096ULL));
    heap_test_candidate_pages(&taken1, &ret1);
    TEST_ASSERT(blocked == NULL, "allocation exceeding heap max cap returns NULL");
    TEST_ASSERT_EQ(heap_get_total(), cur_total, "heap total unchanged when capped");
    TEST_ASSERT_EQ(taken1 - taken0, 0ULL, "a capped allocation takes no candidate frames");

    /* Restore cap before touching registry (registry may allocate). */
    (void)heap_test_set_max(prev_max);

    rc = RegCreateKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\Memory", 0, NULL, 0,
                        KEY_ALL_ACCESS, NULL, &hkey, NULL);
    TEST_ASSERT_EQ(rc, ERROR_SUCCESS, "RegCreateKeyEx(SYSTEM\\Memory) succeeds");
    if (rc != ERROR_SUCCESS) {
        (void)heap_test_set_max(prev_max);
        return;
    }

    /* Full REG_MAX_VALUE_SIZE unfiltered snapshot: abort before mutating on
     * any error other than ERROR_FILE_NOT_FOUND. */
    q_rc = RegQueryValueEx(hkey, "HeapMaxMiB", NULL, &orig_type,
                           s_orig_reg_buf, &orig_len);
    TEST_ASSERT(q_rc == ERROR_SUCCESS || q_rc == ERROR_FILE_NOT_FOUND,
                "unfiltered snapshot of HeapMaxMiB succeeded or absent");
    if (q_rc != ERROR_SUCCESS && q_rc != ERROR_FILE_NOT_FOUND) {
        RegCloseKey(hkey);
        (void)heap_test_set_max(prev_max);
        return;
    }
    had_orig = (q_rc == ERROR_SUCCESS) ? 1 : 0;

    /* 1) Live write via RegSetValueEx automatically propagates to heap_get_max()
     * WITHOUT a manual heap_apply_registry_config() call (floored at total_heap_size
     * when running on a heap already larger than 32 MiB). */
    {
        uint64_t expected_32m = 32ULL * 1024ULL * 1024ULL;
        val = 32U;
        TEST_ASSERT_EQ(RegSetValueEx(hkey, "HeapMaxMiB", 0, REG_DWORD,
                                     (const uint8_t *)&val, sizeof(val)),
                       ERROR_SUCCESS, "RegSetValueEx(HeapMaxMiB=32) succeeds");
        if (heap_get_total() > expected_32m)
            expected_32m = heap_get_total();
        TEST_ASSERT_EQ(heap_get_max(), expected_32m,
                       "live RegSetValueEx(HeapMaxMiB=32) updated heap_get_max()");

        /* 2) Wrong type (REG_SZ): ignored cleanly, keeping effective 32 MiB cap */
        {
            static const char bad_str[] = "64";
            TEST_ASSERT_EQ(RegSetValueEx(hkey, "HeapMaxMiB", 0, REG_SZ,
                                         (const uint8_t *)bad_str, (uint32_t)sizeof(bad_str)),
                           ERROR_SUCCESS, "RegSetValueEx(REG_SZ) succeeds");
            TEST_ASSERT_EQ(heap_get_max(), s_default_cap(),
                           "a REG_SZ HeapMaxMiB reads as absent: the default cap");
        }

        /* 3) Malformed size (2-byte REG_DWORD): ignored cleanly, keeping cap */
        {
            uint16_t bad_sz = 64U;
            TEST_ASSERT_EQ(RegSetValueEx(hkey, "HeapMaxMiB", 0, REG_DWORD,
                                         (const uint8_t *)&bad_sz, sizeof(bad_sz)),
                           ERROR_SUCCESS, "RegSetValueEx(2-byte REG_DWORD) succeeds");
            TEST_ASSERT_EQ(heap_get_max(), s_default_cap(),
                           "a malformed-size HeapMaxMiB reads as absent: the default cap");
        }
    }

    /* 4) Upper clamp: 999 MiB -> 256 MiB */
    val = 999U;
    TEST_ASSERT_EQ(RegSetValueEx(hkey, "HeapMaxMiB", 0, REG_DWORD,
                                 (const uint8_t *)&val, sizeof(val)),
                   ERROR_SUCCESS, "RegSetValueEx(HeapMaxMiB=999) succeeds");
    TEST_ASSERT_EQ(heap_get_max(), 256ULL * 1024ULL * 1024ULL,
                   "live RegSetValueEx(999 MiB) clamped to 256 MiB");

    /* A limit on the boot command line goes over a setting in force, for this boot;
     * a later change of the setting goes over it. */
    heap_apply_max_mib_gen(128U, HEAP_MAX_GEN_BOOT);
    TEST_ASSERT_EQ(heap_get_max(), 128ULL * 1024ULL * 1024ULL, "the boot command line's limit is in force");
    val = 200U;
    TEST_ASSERT_EQ(RegSetValueEx(hkey, "HeapMaxMiB", 0, REG_DWORD, (const uint8_t *)&val, sizeof(val)),
                   ERROR_SUCCESS, "until the setting");
    TEST_ASSERT_EQ(heap_get_max(), 200ULL * 1024ULL * 1024ULL, "is changed");

    /* 5) Lower clamp: 0 MiB -> max(1 MiB, total_heap_size) */
    val = 0U;
    TEST_ASSERT_EQ(RegSetValueEx(hkey, "HeapMaxMiB", 0, REG_DWORD,
                                 (const uint8_t *)&val, sizeof(val)),
                   ERROR_SUCCESS, "RegSetValueEx(HeapMaxMiB=0) succeeds");
    {
        uint64_t expected_min = 1ULL * 1024ULL * 1024ULL;
        if (heap_get_total() > expected_min)
            expected_min = heap_get_total();
        TEST_ASSERT_EQ(heap_get_max(), expected_min,
                       "live RegSetValueEx(0 MiB) clamped to floor");
    }

    /* 6) Reversed-order generation publication: newer generation (8 MiB) must
     * never be overwritten by a delayed stale generation (32 MiB). */
    {
        uint64_t saved_gen = heap_test_get_applied_gen();
        uint64_t expected_8m = 8ULL * 1024ULL * 1024ULL;
        if (heap_get_total() > expected_8m)
            expected_8m = heap_get_total();
        heap_apply_max_mib_gen(8U, saved_gen + 2ULL);
        TEST_ASSERT_EQ(heap_get_max(), expected_8m,
                       "newer generation (8 MiB) applied");
        heap_apply_max_mib_gen(32U, saved_gen + 1ULL);
        TEST_ASSERT_EQ(heap_get_max(), expected_8m,
                       "stale generation (32 MiB) ignored cleanly");
        heap_test_set_applied_gen(saved_gen);
    }

    /* 7) Boot-time cmdline persistence schema (`heap_max_mib=32` accepted and
     * out-of-range `heap_max_mib=999` rejected by boot_args_parse_cmdline). */
    {
        const boot_arg_value_t *bv;
        boot_args_status_t st = boot_args_parse_cmdline("heap_max_mib=32", &s_heap_boot_args);
        TEST_ASSERT_EQ(st, BOOT_ARGS_OK, "boot_args_parse_cmdline accepts heap_max_mib=32");
        bv = boot_args_get(&s_heap_boot_args, "heap_max_mib");
        TEST_ASSERT(bv != NULL && bv->ival == 32,
                    "boot_args_get returns parsed heap_max_mib=32");
        st = boot_args_parse_cmdline("heap_max_mib=999", &s_heap_boot_args);
        TEST_ASSERT(st != BOOT_ARGS_OK,
                    "boot_args_parse_cmdline rejects out-of-range heap_max_mib=999");
    }

    /* Restore exact original registry state and runtime cap. */
    if (had_orig) {
        TEST_ASSERT_EQ(RegSetValueEx(hkey, "HeapMaxMiB", 0, orig_type,
                                     s_orig_reg_buf, orig_len),
                       ERROR_SUCCESS, "restored original HeapMaxMiB value");
    } else {
        TEST_ASSERT_EQ(RegDeleteValue(hkey, "HeapMaxMiB"), ERROR_SUCCESS,
                       "deleted temporary HeapMaxMiB value");
    }
    RegCloseKey(hkey);
    (void)heap_test_set_max(prev_max);
}

/* Deterministic concurrent-grower race fixtures using static lifetime */
struct heap_race_ctx {
    int      hook_fired;
    int      drop_cap;
    size_t   winner_size;
    uint64_t cap_to_set;
    int      winner_ok;
};

static struct heap_race_ctx s_heap_race_ctx;

static void heap_race_hook_fn(void *arg)
{
    struct heap_race_ctx *ctx = (struct heap_race_ctx *)arg;
    ctx->hook_fired = 1;
    if (ctx->drop_cap) {
        (void)heap_test_set_max(ctx->cap_to_set);
    } else {
        /* Winner grows the heap by adding a segment large enough for the outer
         * request, then frees its block so the outer grower (already holding
         * its own candidate segment) reuses winner's segment and rolls back
         * its redundant candidate to PMM. */
        void *w = kmalloc(ctx->winner_size);
        if (w) {
            ctx->winner_ok = 1;
            kfree(w);
        }
    }
}

static void test_heap_concurrent_grow_race_and_rollback(void)
{
    uint64_t taken0, ret0, taken1, ret1;
    uint64_t ev_before;
    uint32_t segs_before;
    uint64_t total_before;
    uint64_t prev_max;
    size_t   force_miss_sz;
    void    *outer_ptr;
    struct task *cur_t = task_current();
    struct thread *cur_thr = thread_current();
    uint32_t cur_pid = cur_t ? cur_t->pid : 0U;
    uint32_t cur_tid = cur_thr ? cur_thr->id : 0U;
    uint32_t caller_refused;

    /* Case A: Cap-race rollback -- drop preliminary PMM probes; classify from
     * the real candidate attempt via caller-scoped refusal tracking and assert
     * heap_get_grow_events() stays unchanged on cap rejection. */
    total_before    = heap_get_total();
    segs_before     = heap_get_segment_count();
    ev_before       = heap_get_grow_events();
    force_miss_sz   = (size_t)(heap_test_largest_free_block() + 4096ULL);
    prev_max        = heap_test_set_max(total_before +
                                        heap_test_growth_bytes_for(force_miss_sz));
    if (heap_get_max() < total_before + heap_test_growth_bytes_for(force_miss_sz)) {
        (void)heap_test_set_max(prev_max);
        TEST_SKIP("cap-race fixture: no candidate fits under the 256 MiB clamp on this heap");
        return;
    }

    heap_test_caller_refusal_begin(cur_pid, cur_tid);
    heap_test_candidate_pages(&taken0, &ret0);
    s_heap_race_ctx.hook_fired  = 0;
    s_heap_race_ctx.drop_cap    = 1;
    s_heap_race_ctx.winner_size = 0;
    s_heap_race_ctx.cap_to_set  = total_before;
    s_heap_race_ctx.winner_ok   = 0;
    heap_test_set_grow_hook(heap_race_hook_fn, &s_heap_race_ctx);

    outer_ptr = kmalloc(force_miss_sz);
    heap_test_set_grow_hook((void (*)(void *))0, (void *)0);
    (void)heap_test_set_max(prev_max);
    heap_test_candidate_pages(&taken1, &ret1);
    caller_refused = heap_test_caller_refusal_end();

    if (caller_refused != 0U) {
        if (outer_ptr)
            kfree(outer_ptr);
        TEST_SKIP("cap-race fixture: the PMM refused the candidate run");
        return;
    }
    TEST_ASSERT_EQ(s_heap_race_ctx.hook_fired, 1,
                   "cap-race test actually allocated candidate and invoked hook");
    TEST_ASSERT(outer_ptr == NULL,
                "cap-race losing grower returns NULL after rechecking cap");
    TEST_ASSERT_EQ(heap_get_segment_count(), segs_before,
                   "cap-race losing grower published zero segments");
    TEST_ASSERT_EQ(heap_get_grow_events(), ev_before,
                   "cap-race rejection emitted zero growth events");
    TEST_ASSERT(taken1 - taken0 > 0ULL, "cap-race grower took a candidate");
    TEST_ASSERT_EQ(ret1 - ret0, taken1 - taken0,
                   "cap-race losing grower returned every candidate frame");
    TEST_ASSERT(heap_get_total() <= prev_max,
                "heap total remained within original cap after Case A");

    /* Case B: Simultaneous-grower reuse strictly within original prev_max --
     * winner publishes 1 segment (512 KiB); outer reuses it and rolls back its
     * redundant candidate; heap_get_grow_events() increments by exactly 1. */
    if (heap_get_total() + 512ULL * 1024ULL <= prev_max) {
        void *fillers[64];
        uint32_t nfill = 0U;
        uint32_t i;
        const size_t req_sz = 262144U; /* 256 KiB -> grows by 512 KiB */

        while (nfill < 64U && heap_test_largest_free_block() >= req_sz) {
            void *f = kmalloc(req_sz);
            if (!f)
                break;
            fillers[nfill++] = f;
        }

        if (heap_test_largest_free_block() >= req_sz)
            TEST_SKIP("simultaneous-grower fixture: free space exceeds what 64 fillers pin");
        else if (heap_test_largest_free_block() < req_sz &&
                 heap_get_total() + 512ULL * 1024ULL <= prev_max) {
            total_before    = heap_get_total();
            segs_before     = heap_get_segment_count();
            ev_before       = heap_get_grow_events();

            heap_test_caller_refusal_begin(cur_pid, cur_tid);
            heap_test_candidate_pages(&taken0, &ret0);
            s_heap_race_ctx.hook_fired  = 0;
            s_heap_race_ctx.drop_cap    = 0;
            s_heap_race_ctx.winner_size = req_sz;
            s_heap_race_ctx.cap_to_set  = 0;
            s_heap_race_ctx.winner_ok   = 0;
            heap_test_set_grow_hook(heap_race_hook_fn, &s_heap_race_ctx);

            outer_ptr = kmalloc(req_sz);
            heap_test_set_grow_hook((void (*)(void *))0, (void *)0);
            heap_test_candidate_pages(&taken1, &ret1);
            caller_refused = heap_test_caller_refusal_end();

            if (caller_refused != 0U) {
                TEST_SKIP("simultaneous-grower fixture: the PMM refused a candidate run");
                if (outer_ptr)
                    kfree(outer_ptr);
                outer_ptr = NULL;
                s_heap_race_ctx.hook_fired = -1;
            }
            if (s_heap_race_ctx.hook_fired >= 0) {
                TEST_ASSERT_EQ(s_heap_race_ctx.hook_fired, 1,
                               "concurrent-reuse test allocated candidate and invoked hook");
                TEST_ASSERT_EQ(s_heap_race_ctx.winner_ok, 1,
                               "concurrent winner published a segment");
                TEST_ASSERT(outer_ptr != NULL,
                            "outer grower succeeded by reusing winner's segment");
                TEST_ASSERT_EQ(heap_get_segment_count(), segs_before + 1U,
                               "simultaneous growers added exactly 1 segment, not 2");
                TEST_ASSERT_EQ(heap_get_grow_events(), ev_before + 1ULL,
                               "won race with redundant rollback emitted exactly 1 grow event");
                TEST_ASSERT(heap_get_total() <= prev_max,
                            "heap total stayed within original cap after Case B");
                {
                    uint64_t added_bytes = heap_get_total() - total_before;
                    uint64_t added_pages = added_bytes / 4096ULL;
                    TEST_ASSERT_EQ((taken1 - taken0) - (ret1 - ret0), added_pages,
                                   "only the published segment's frames stayed taken");
                }
                if (outer_ptr) {
                    TEST_ASSERT_EQ(heap_owns(outer_ptr), 1,
                                   "heap_owns() covers reused segment");
                    kfree(outer_ptr);
                }
            }
        }

        for (i = 0U; i < nfill; i++)
            kfree(fillers[i]);
    } else {
        TEST_SKIP("simultaneous-grower fixture: insufficient 512 KiB headroom");
    }

    TEST_ASSERT_EQ(heap_test_verify_all_canaries(), 1,
                   "all segment canaries intact after concurrent growth race");
}

/* Set if any async helper kthread or AP DPC fails to drain within its bounded
 * budget, so subsequent async heap fixtures abort rather than running with a
 * live background worker or unquiesced callback. */
static volatile uint32_t s_heap_worker_undrained = 0U;

/* Helper kthread for test_heap_pmm_run_refusal_matrix: triggers a real PMM
 * contiguous-run refusal on a distinct thread while the BSP's caller-scoped
 * refusal tracker is armed, proving an unrelated caller's refusal never
 * contaminates the tracked caller. */
struct heap_refusal_iso_ctx {
    size_t            grow_sz;
    volatile uint32_t cancel;
    volatile uint32_t done;
    volatile int      got_null;
};

static struct heap_refusal_iso_ctx s_ref_iso_ctx;

static void heap_refusal_iso_worker_fn(void *vctx)
{
    struct heap_refusal_iso_ctx *c = (struct heap_refusal_iso_ctx *)vctx;
    void *p;

    if (__atomic_load_n(&c->cancel, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&c->done, 1U, __ATOMIC_RELEASE);
        return;
    }
    pmm_alloc_fail_runs_set(task_current(), 64ULL);
    if (__atomic_load_n(&c->cancel, __ATOMIC_ACQUIRE)) {
        pmm_alloc_fail_runs_clear();
        __atomic_store_n(&c->done, 1U, __ATOMIC_RELEASE);
        return;
    }
    p = kmalloc(c->grow_sz);
    pmm_alloc_fail_runs_clear();
    c->got_null = (p == NULL) ? 1 : 0;
    if (p)
        kfree(p);
    __atomic_store_n(&c->done, 1U, __ATOMIC_RELEASE);
}

/* Wait with a bounded yield loop until thread `wtid` in task `t` has reached
 * THREAD_DEAD (published by thread_exit), then reap it via thread_join() which
 * hits its immediate THREAD_DEAD fast path with zero missed-wakeup hang risk.
 * Returns 1 if confirmed dead and joined, 0 on timeout. */
static int heap_test_reap_kthread_bounded(struct task *t, int wtid)
{
    uint32_t spins = 0U;
    if (!t || wtid < 0 || (uint32_t)wtid >= THREAD_MAX)
        return 0;
    while (spins++ < 500000U) {
        uint8_t st = __atomic_load_n(&t->threads[wtid].state, __ATOMIC_ACQUIRE);
        if (st == THREAD_DEAD || st == THREAD_FREE) {
            if (st == THREAD_DEAD)
                (void)thread_join((uint32_t)wtid);
            return 1;
        }
        thread_yield();
    }
    return 0;
}

/* Shared cancellation + reaping path for async heap test kthreads: waits for
 * THREAD_DEAD and joins; on expiry, signals cancellation while scheduling is
 * still enabled and retries once. If bounded recovery still cannot establish
 * quiescence, terminates the test run immediately via panic_screen() so no
 * subsequent suite ever executes with an unreaped stack or thread slot. */
static int heap_test_cancel_and_reap(struct task *t, int wtid,
                                     volatile uint32_t *cancel_flag)
{
    if (heap_test_reap_kthread_bounded(t, wtid))
        return 1;
    if (cancel_flag)
        __atomic_store_n(cancel_flag, 1U, __ATOMIC_RELEASE);
    if (heap_test_reap_kthread_bounded(t, wtid))
        return 1;
    __atomic_store_n(&s_heap_worker_undrained, 1U, __ATOMIC_RELEASE);
    scheduler_disable();
    panic_screen((struct interrupt_frame *)0, 0xDEAD1600ULL,
                 "heap test: async kthread failed to drain after cancellation",
                 __FILE__, __LINE__);
    return 0;
}

/* Independent deterministic PMM run-refusal matrix: exercises injected PMM
 * contiguous-run failures on BOTH kmalloc() growth and moving krealloc(), plus
 * real cross-thread caller-refusal isolation. */
static void test_heap_pmm_run_refusal_matrix(void)
{
    struct task *cur_t = task_current();
    struct thread *cur_thr = thread_current();
    uint32_t cur_pid = cur_t ? cur_t->pid : 0U;
    uint32_t cur_tid = cur_thr ? cur_thr->id : 0U;
    size_t grow_sz = (size_t)(heap_test_largest_free_block() + 4096ULL);
    uint64_t grow_bytes = heap_test_growth_bytes_for(grow_sz);
    uint64_t total_before = heap_get_total();
    uint64_t prev_max = heap_test_set_max(total_before + grow_bytes);
    uint32_t segs_before;
    uint64_t ev_before;
    uint32_t caller_refused;
    uint8_t *base_p;
    void *refused_p;
    void *refused_re;

    if (grow_bytes == 0ULL || heap_get_max() < total_before + grow_bytes) {
        (void)heap_test_set_max(prev_max);
        TEST_SKIP("PMM run-refusal matrix: candidate exceeds 256 MiB heap clamp");
        return;
    }

    base_p = (uint8_t *)kmalloc(128U);
    TEST_ASSERT(base_p != NULL, "base allocation for PMM run-refusal matrix succeeded");
    if (!base_p) {
        (void)heap_test_set_max(prev_max);
        return;
    }
    base_p[0]   = 0x77U;
    base_p[127] = 0x88U;

    /* 1) Both kmalloc growth and moving krealloc growth fail cleanly under
     * injected PMM run refusal and are recorded by the caller-scoped tracker. */
    segs_before = heap_get_segment_count();
    ev_before   = heap_get_grow_events();
    heap_test_caller_refusal_begin(cur_pid, cur_tid);
    pmm_alloc_fail_runs_set(cur_t, 64ULL);
    refused_p  = kmalloc(grow_sz);
    refused_re = krealloc(base_p, grow_sz);
    pmm_alloc_fail_runs_clear();
    caller_refused = heap_test_caller_refusal_end();

    TEST_ASSERT(refused_p == NULL,
                "injected PMM run refusal causes kmalloc growth to return NULL");
    TEST_ASSERT(refused_re == NULL,
                "injected PMM run refusal causes moving krealloc growth to return NULL");
    TEST_ASSERT_EQ(caller_refused, 2U,
                   "caller-scoped refusal hook recorded both kmalloc and krealloc refusals");
    TEST_ASSERT_EQ(heap_get_segment_count(), segs_before,
                   "injected PMM run refusals added zero segments");
    TEST_ASSERT_EQ(heap_get_grow_events(), ev_before,
                   "injected PMM run refusals emitted zero grow events");
    TEST_ASSERT(base_p[0] == 0x77U && base_p[127] == 0x88U,
                "moving krealloc failure under PMM refusal left original intact");

    if (__atomic_load_n(&s_heap_worker_undrained, __ATOMIC_ACQUIRE)) {
        TEST_ASSERT(0, "prior async heap worker failed to drain; aborting refusal matrix");
        return;
    }

    /* 2) Real concurrent/unrelated thread refusal isolation: arm caller-scoped
     * tracking for BSP (cur_pid, cur_tid), run a real kthread that triggers an
     * actual PMM refusal, and assert BSP's refusal count remains 0. */
    {
        int wtid;
        int reaped = 0;
        uint32_t bsp_refused;

        s_ref_iso_ctx.grow_sz  = grow_sz;
        s_ref_iso_ctx.cancel   = 0U;
        s_ref_iso_ctx.done     = 0U;
        s_ref_iso_ctx.got_null = 0;

        heap_test_caller_refusal_begin(cur_pid, cur_tid);
        scheduler_enable();
        wtid = kthread_create(heap_refusal_iso_worker_fn, &s_ref_iso_ctx, 0U);
        if (wtid >= 0)
            reaped = heap_test_cancel_and_reap(cur_t, wtid, &s_ref_iso_ctx.cancel);
        scheduler_disable();
        pmm_alloc_fail_runs_clear(); /* defensive clear if helper timed out mid-injection */
        bsp_refused = heap_test_caller_refusal_end();

        TEST_ASSERT(wtid >= 0, "spawned unrelated helper thread for refusal isolation");
        TEST_ASSERT_EQ(reaped, 1, "unrelated helper thread reached THREAD_DEAD and was reaped");
        TEST_ASSERT_EQ(__atomic_load_n(&s_ref_iso_ctx.done, __ATOMIC_ACQUIRE), 1U,
                       "unrelated helper thread completed its refused allocation");
        TEST_ASSERT_EQ(s_ref_iso_ctx.got_null, 1,
                       "unrelated helper thread observed injected PMM run refusal");
        TEST_ASSERT_EQ(bsp_refused, 0U,
                       "unrelated thread's PMM refusal did not contaminate BSP refusal scope");
    }

    kfree(base_p);
    (void)heap_test_set_max(prev_max);
    TEST_ASSERT_EQ(heap_test_verify_all_canaries(), 1,
                   "all segment canaries intact after PMM run-refusal matrix");
}

/* Test: the locked by-base segment index agrees with the published list after
 * growth, and caller-scoped refusal tracking ensures an unrelated PMM refusal
 * cannot mask a tested allocation's failure. */
static void test_heap_segment_index_and_grow_count(void)
{
    uint64_t ev0 = heap_get_grow_events();
    uint32_t segs0 = heap_get_segment_count();
    size_t   sz = (size_t)heap_test_largest_free_block() + 4096U;
    uint64_t cap = heap_get_max();
    struct task *cur_t = task_current();
    struct thread *cur_thr = thread_current();
    uint32_t cur_pid = cur_t ? cur_t->pid : 0U;
    uint32_t cur_tid = cur_thr ? cur_thr->id : 0U;
    void    *p = (void *)0;
    int      n;

    /* Verify caller-scoped refusal isolation: arming for a foreign (pid, tid)
     * ignores our own injected refusal, proving an unrelated task's refusal
     * cannot be attributed to this caller. */
    if (heap_get_total() + heap_test_growth_bytes_for(sz) <= cap) {
        uint32_t foreign_refused;
        void *probe;
        heap_test_caller_refusal_begin(cur_pid + 999U, cur_tid + 999U);
        pmm_alloc_fail_runs_set(cur_t, 64ULL);
        probe = kmalloc(sz);
        pmm_alloc_fail_runs_clear();
        foreign_refused = heap_test_caller_refusal_end();
        TEST_ASSERT(probe == NULL, "injected refusal failed probe allocation");
        TEST_ASSERT_EQ(foreign_refused, 0U,
                       "unrelated caller refusal does not trip foreign caller scope");
        if (probe)
            kfree(probe);
    }

    /* Grow only inside the configured cap: a segment cannot be returned, so
     * a test that raised the cap would leave the heap above its maximum. */
    if (heap_get_total() + heap_test_growth_bytes_for(sz) <= cap) {
        uint32_t my_refused;
        heap_test_caller_refusal_begin(cur_pid, cur_tid);
        p = kmalloc(sz);
        my_refused = heap_test_caller_refusal_end();
        if (!p && my_refused != 0U)
            TEST_SKIP("by-base index: the PMM refused the growth candidate");
        else
            TEST_ASSERT(p != NULL, "growth under the cap succeeds when the PMM supplies the run");
    } else {
        TEST_SKIP("by-base index: no headroom under the configured cap to grow");
    }
    TEST_ASSERT(heap_get_total() <= cap, "committed heap stays within the configured cap");
    if (p) {
        TEST_ASSERT_EQ(heap_get_segment_count(), segs0 + 1U, "the request grew one segment");
        TEST_ASSERT_EQ(heap_get_grow_events(), ev0 + 1ULL, "the growth was counted");
        TEST_ASSERT_EQ(heap_owns(p), 1, "the new block is owned");
    }
    n = heap_test_segment_index_check();
    if (n == -2) {
        TEST_SKIP("by-base index: the segment index table was not allocated");
    } else {
        TEST_ASSERT(n >= 1, "every segment resolves through the by-base index");
        TEST_ASSERT_EQ((uint32_t)n, heap_get_segment_count(), "the index covers every segment");
    }
    if (p)
        kfree(p);
}

/* Test: dynamic growth is refused above PASSIVE_LEVEL (ISR/DPC safety). */
static void test_heap_irql_no_grow(void)
{
    KIRQL old_irql = PASSIVE_LEVEL;
    uint32_t segs_before = heap_get_segment_count();
    uint64_t total_before = heap_get_total();
    void *p;

    KeRaiseIrql(DISPATCH_LEVEL, &old_irql);
    p = kmalloc((size_t)(total_before + 4096ULL));
    KeLowerIrql(old_irql);

    TEST_ASSERT(p == NULL, "DISPATCH_LEVEL kmalloc refuses dynamic growth");
    TEST_ASSERT_EQ(heap_get_segment_count(), segs_before,
                   "segment count unchanged at DISPATCH_LEVEL");
}

/* Test: simultaneous two-CPU kmalloc/kfree via remote AP wake IPI (DPC),
 * verifying distinct simultaneous live allocations, cross-CPU heap_owns()
 * visibility, intact segment canaries after concurrent frees, and deterministic
 * timeout recovery with bounded waits and deferred assertions/logging. */
#define HEAP_SMP_IPI_BATCH 16U
#define HEAP_SMP_DRAIN_CAP 100000000U
static volatile uint32_t s_heap_smp_ap_ready;
static volatile uint32_t s_heap_smp_go;
static volatile uint32_t s_heap_smp_ap_alloc_done;
static volatile uint32_t s_heap_smp_free_go;
static volatile uint32_t s_heap_smp_ap_done;
static volatile uint32_t s_heap_smp_ap_cpu;
static volatile uint32_t s_heap_smp_ap_owns_ok;
static volatile uint32_t s_heap_smp_go_timed_out;
static volatile uint32_t s_heap_smp_free_timed_out;
static volatile uint32_t s_heap_smp_aborted;
static volatile uint32_t s_heap_smp_spin_budget;
static void             *s_heap_smp_ap_ptrs[HEAP_SMP_IPI_BATCH];

static void heap_smp_ipi_dpc_fn(KDPC *dpc, void *ctx, void *arg1, void *arg2)
{
    uint32_t i;
    uint32_t spins = 0U;
    uint32_t owns_ok = 1U;
    uint32_t budget = __atomic_load_n(&s_heap_smp_spin_budget, __ATOMIC_ACQUIRE);

    (void)dpc;
    (void)ctx;
    (void)arg1;
    (void)arg2;

    if (budget == 0U)
        budget = 50000000U;

    s_heap_smp_ap_cpu = smp_this_cpu()->cpu_id;
    __atomic_store_n(&s_heap_smp_ap_ready, 1U, __ATOMIC_RELEASE);

    while (!__atomic_load_n(&s_heap_smp_go, __ATOMIC_ACQUIRE) &&
           spins++ < budget)
        __asm__ volatile("pause");
    if (!__atomic_load_n(&s_heap_smp_go, __ATOMIC_ACQUIRE)) {
        uint32_t drain = 0U;
        __atomic_store_n(&s_heap_smp_go_timed_out, 1U, __ATOMIC_RELEASE);
        while (!__atomic_load_n(&s_heap_smp_go, __ATOMIC_ACQUIRE) &&
               drain++ < HEAP_SMP_DRAIN_CAP)
            __asm__ volatile("pause");
        if (!__atomic_load_n(&s_heap_smp_go, __ATOMIC_ACQUIRE)) {
            /* Never allocate if start barrier never released. */
            __atomic_store_n(&s_heap_smp_aborted, 1U, __ATOMIC_RELEASE);
            __atomic_store_n(&s_heap_smp_ap_done, 1U, __ATOMIC_RELEASE);
            return;
        }
    }

    for (i = 0U; i < HEAP_SMP_IPI_BATCH; i++) {
        uint8_t *p = (uint8_t *)kmalloc(128U);
        s_heap_smp_ap_ptrs[i] = p;
        if (p) {
            p[0]   = (uint8_t)(0xA0U + i);
            p[127] = (uint8_t)(0x50U + i);
            if (!heap_owns(p))
                owns_ok = 0U;
        }
    }
    s_heap_smp_ap_owns_ok = owns_ok;
    __atomic_store_n(&s_heap_smp_ap_alloc_done, 1U, __ATOMIC_RELEASE);

    /* Retain allocations and pointer array until BSP explicitly releases
     * free_go. If the bounded drain expires while free_go is still clear,
     * NEVER free or mutate s_heap_smp_ap_ptrs (BSP still owns inspection). */
    spins = 0U;
    while (!__atomic_load_n(&s_heap_smp_free_go, __ATOMIC_ACQUIRE) &&
           spins++ < budget)
        __asm__ volatile("pause");
    if (!__atomic_load_n(&s_heap_smp_free_go, __ATOMIC_ACQUIRE)) {
        uint32_t drain = 0U;
        __atomic_store_n(&s_heap_smp_free_timed_out, 1U, __ATOMIC_RELEASE);
        while (!__atomic_load_n(&s_heap_smp_free_go, __ATOMIC_ACQUIRE) &&
               drain++ < HEAP_SMP_DRAIN_CAP)
            __asm__ volatile("pause");
        if (!__atomic_load_n(&s_heap_smp_free_go, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&s_heap_smp_aborted, 1U, __ATOMIC_RELEASE);
            __atomic_store_n(&s_heap_smp_ap_done, 1U, __ATOMIC_RELEASE);
            return;
        }
    }

    for (i = 0U; i < HEAP_SMP_IPI_BATCH; i++) {
        if (s_heap_smp_ap_ptrs[i]) {
            kfree(s_heap_smp_ap_ptrs[i]);
            s_heap_smp_ap_ptrs[i] = (void *)0;
        }
    }
    __atomic_store_n(&s_heap_smp_ap_done, 1U, __ATOMIC_RELEASE);
}

static void test_heap_smp_ipi_concurrent_alloc(void)
{
    static KDPC dpc;
    uint32_t me = smp_this_cpu()->cpu_id;
    uint32_t slot;
    uint32_t spins = 0U;
    uint32_t i, j;
    void *bsp_ptrs[HEAP_SMP_IPI_BATCH];
    uint32_t bsp_ok = 0U;
    uint32_t ap_ok = 0U;
    uint32_t cross_owns_ok = 1U;
    uint32_t distinct_ok = 1U;
    uint32_t queued_ok;
    uint32_t ap_ready;
    uint32_t ap_alloc_done = 0U;
    uint32_t ap_done_on_time = 0U;
    uint32_t ap_drained = 0U;
    uint64_t used_before_ipi;

    if (__atomic_load_n(&s_heap_worker_undrained, __ATOMIC_ACQUIRE)) {
        TEST_ASSERT(0, "prior async heap worker failed to drain; aborting AP IPI test");
        return;
    }

    for (slot = 1U; slot < MAX_CPUS; slot++) {
        if (slot != me && smp_cpu_is_online(slot))
            break;
    }
    if (slot == MAX_CPUS) {
        TEST_SKIP("no second online CPU for IPI concurrent kmalloc test");
        return;
    }

    used_before_ipi = heap_get_used();

    /* Phase 1: Normal concurrent 2-CPU IPI alloc/free. Log/assert NOTHING
     * until both barriers release and the AP callback has drained. */
    s_heap_smp_ap_ready       = 0U;
    s_heap_smp_go             = 0U;
    s_heap_smp_ap_alloc_done  = 0U;
    s_heap_smp_free_go        = 0U;
    s_heap_smp_ap_done        = 0U;
    s_heap_smp_ap_cpu         = 0xFFFFFFFFU;
    s_heap_smp_ap_owns_ok     = 0U;
    s_heap_smp_go_timed_out   = 0U;
    s_heap_smp_free_timed_out = 0U;
    s_heap_smp_aborted        = 0U;
    s_heap_smp_spin_budget    = 50000000U;
    for (i = 0U; i < HEAP_SMP_IPI_BATCH; i++) {
        s_heap_smp_ap_ptrs[i] = (void *)0;
        bsp_ptrs[i] = (void *)0;
    }

    KeInitializeDpc(&dpc, heap_smp_ipi_dpc_fn, (void *)0);
    KeSetTargetProcessorDpc(&dpc, (uint8_t)slot);
    queued_ok = (uint32_t)KeInsertQueueDpc(&dpc, (void *)0, (void *)0);

    if (queued_ok == 1U) {
        while (!__atomic_load_n(&s_heap_smp_ap_ready, __ATOMIC_ACQUIRE) &&
               spins++ < 50000000U)
            __asm__ volatile("pause");
    }
    ap_ready = __atomic_load_n(&s_heap_smp_ap_ready, __ATOMIC_ACQUIRE);

    if (!ap_ready) {
        uint32_t early_drained = 1U;
        if (queued_ok == 1U && !KeRemoveQueueDpc(&dpc)) {
            uint32_t drain = 0U;
            __atomic_store_n(&s_heap_smp_go, 1U, __ATOMIC_RELEASE);
            __atomic_store_n(&s_heap_smp_free_go, 1U, __ATOMIC_RELEASE);
            while (!__atomic_load_n(&s_heap_smp_ap_done, __ATOMIC_ACQUIRE) &&
                   drain++ < HEAP_SMP_DRAIN_CAP)
                __asm__ volatile("pause");
            early_drained = __atomic_load_n(&s_heap_smp_ap_done, __ATOMIC_ACQUIRE);
            if (early_drained && __atomic_load_n(&s_heap_smp_aborted, __ATOMIC_ACQUIRE)) {
                for (i = 0U; i < HEAP_SMP_IPI_BATCH; i++) {
                    if (s_heap_smp_ap_ptrs[i]) {
                        kfree(s_heap_smp_ap_ptrs[i]);
                        s_heap_smp_ap_ptrs[i] = (void *)0;
                    }
                }
            }
            if (!early_drained) {
                __atomic_store_n(&s_heap_worker_undrained, 1U, __ATOMIC_RELEASE);
                panic_screen((struct interrupt_frame *)0, 0xDEAD1601ULL,
                             "heap test: unremovable AP DPC failed to drain",
                             __FILE__, __LINE__);
            }
        }
        TEST_ASSERT_EQ(queued_ok, 1U, "queued remote AP DPC via wake IPI");
        TEST_ASSERT_EQ(ap_ready, 1U, "target AP entered IPI DPC callback");
        TEST_ASSERT_EQ(early_drained, 1U, "unremovable AP DPC drained cleanly");
        if (early_drained)
            TEST_ASSERT_EQ(heap_get_used(), used_before_ipi,
                           "heap used bytes returned to baseline after early AP DPC cleanup");
        return;
    }

    __atomic_store_n(&s_heap_smp_go, 1U, __ATOMIC_RELEASE);
    for (i = 0U; i < HEAP_SMP_IPI_BATCH; i++) {
        uint8_t *p = (uint8_t *)kmalloc(128U);
        bsp_ptrs[i] = p;
        if (p) {
            p[0]   = (uint8_t)(0x10U + i);
            p[127] = (uint8_t)(0x20U + i);
            bsp_ok++;
            if (!heap_owns(p))
                cross_owns_ok = 0U;
        }
    }

    spins = 0U;
    while (!__atomic_load_n(&s_heap_smp_ap_alloc_done, __ATOMIC_ACQUIRE) &&
           spins++ < 50000000U)
        __asm__ volatile("pause");
    ap_alloc_done = __atomic_load_n(&s_heap_smp_ap_alloc_done, __ATOMIC_ACQUIRE);

    if (ap_alloc_done) {
        for (i = 0U; i < HEAP_SMP_IPI_BATCH; i++) {
            if (s_heap_smp_ap_ptrs[i]) {
                ap_ok++;
                if (!heap_owns(s_heap_smp_ap_ptrs[i]))
                    cross_owns_ok = 0U;
                for (j = 0U; j < HEAP_SMP_IPI_BATCH; j++) {
                    if (bsp_ptrs[j] == s_heap_smp_ap_ptrs[i])
                        distinct_ok = 0U;
                }
            }
        }
    }

    __atomic_store_n(&s_heap_smp_free_go, 1U, __ATOMIC_RELEASE);
    for (i = 0U; i < HEAP_SMP_IPI_BATCH; i++) {
        if (bsp_ptrs[i])
            kfree(bsp_ptrs[i]);
    }

    spins = 0U;
    while (!__atomic_load_n(&s_heap_smp_ap_done, __ATOMIC_ACQUIRE) &&
           spins++ < 50000000U)
        __asm__ volatile("pause");
    ap_done_on_time = __atomic_load_n(&s_heap_smp_ap_done, __ATOMIC_ACQUIRE);
    if (!ap_done_on_time) {
        uint32_t drain = 0U;
        while (!__atomic_load_n(&s_heap_smp_ap_done, __ATOMIC_ACQUIRE) &&
               drain++ < HEAP_SMP_DRAIN_CAP)
            __asm__ volatile("pause");
    }
    ap_drained = __atomic_load_n(&s_heap_smp_ap_done, __ATOMIC_ACQUIRE);
    if (!ap_drained) {
        __atomic_store_n(&s_heap_worker_undrained, 1U, __ATOMIC_RELEASE);
        panic_screen((struct interrupt_frame *)0, 0xDEAD1602ULL,
                     "heap test: AP Phase 1 DPC failed to drain",
                     __FILE__, __LINE__);
    }
    /* Ownership transfer on AP abort: if AP aborted with live blocks retained,
     * BSP reclaims them after confirming AP finished (ap_drained == 1). */
    if (ap_drained && __atomic_load_n(&s_heap_smp_aborted, __ATOMIC_ACQUIRE)) {
        for (i = 0U; i < HEAP_SMP_IPI_BATCH; i++) {
            if (s_heap_smp_ap_ptrs[i]) {
                kfree(s_heap_smp_ap_ptrs[i]);
                s_heap_smp_ap_ptrs[i] = (void *)0;
            }
        }
    }

    TEST_ASSERT_EQ(queued_ok, 1U, "queued remote AP DPC via wake IPI");
    TEST_ASSERT_EQ(ap_ready, 1U, "target AP entered IPI DPC callback");
    TEST_ASSERT_EQ(ap_alloc_done, 1U, "AP completed allocations before BSP barrier expiry");
    TEST_ASSERT_EQ(s_heap_smp_ap_cpu, slot, "AP callback ran on target CPU");
    TEST_ASSERT_EQ(bsp_ok, HEAP_SMP_IPI_BATCH, "BSP allocated all 16 concurrent blocks");
    TEST_ASSERT_EQ(ap_ok, HEAP_SMP_IPI_BATCH, "AP allocated all 16 concurrent blocks");
    TEST_ASSERT_EQ(distinct_ok, 1U, "BSP and AP live allocations are pairwise distinct");
    TEST_ASSERT_EQ(s_heap_smp_ap_owns_ok, 1U, "AP heap_owns() saw all AP allocations");
    TEST_ASSERT_EQ(cross_owns_ok, 1U, "BSP heap_owns() saw all BSP and AP allocations");
    TEST_ASSERT_EQ(__atomic_load_n(&s_heap_smp_go_timed_out, __ATOMIC_ACQUIRE), 0U,
                   "AP start barrier did not time out");
    TEST_ASSERT_EQ(__atomic_load_n(&s_heap_smp_free_timed_out, __ATOMIC_ACQUIRE), 0U,
                   "AP free barrier did not time out");
    TEST_ASSERT_EQ(ap_done_on_time, 1U, "AP completed concurrent kfree within timeout");
    TEST_ASSERT_EQ(ap_drained, 1U, "AP callback drained cleanly");
    TEST_ASSERT_EQ(__atomic_load_n(&s_heap_smp_aborted, __ATOMIC_ACQUIRE), 0U,
                   "AP callback did not abort on barrier drain expiry");

    /* Phase 2: Deterministic timeout-recovery regression with reduced spin
     * budget: hold each BSP barrier until the AP records its timeout flag,
     * verify AP retained its live allocation pointers across free-barrier
     * timeout, then release and drain cleanly. */
    if (ap_drained && !__atomic_load_n(&s_heap_smp_aborted, __ATOMIC_ACQUIRE)) {
        uint32_t saw_go_to = 0U;
        uint32_t saw_free_to = 0U;
        uint32_t retained_ok = 1U;
        uint32_t drained2 = 0U;

        s_heap_smp_ap_ready       = 0U;
        s_heap_smp_go             = 0U;
        s_heap_smp_ap_alloc_done  = 0U;
        s_heap_smp_free_go        = 0U;
        s_heap_smp_ap_done        = 0U;
        s_heap_smp_go_timed_out   = 0U;
        s_heap_smp_free_timed_out = 0U;
        s_heap_smp_aborted        = 0U;
        s_heap_smp_spin_budget    = 256U; /* tiny deterministic spin budget */
        for (i = 0U; i < HEAP_SMP_IPI_BATCH; i++)
            s_heap_smp_ap_ptrs[i] = (void *)0;

        KeInitializeDpc(&dpc, heap_smp_ipi_dpc_fn, (void *)0);
        KeSetTargetProcessorDpc(&dpc, (uint8_t)slot);
        if (KeInsertQueueDpc(&dpc, (void *)0, (void *)0) == 1) {
            spins = 0U;
            while (!__atomic_load_n(&s_heap_smp_go_timed_out, __ATOMIC_ACQUIRE) &&
                   spins++ < 50000000U)
                __asm__ volatile("pause");
            saw_go_to = __atomic_load_n(&s_heap_smp_go_timed_out, __ATOMIC_ACQUIRE);

            __atomic_store_n(&s_heap_smp_go, 1U, __ATOMIC_RELEASE);
            spins = 0U;
            while (!__atomic_load_n(&s_heap_smp_free_timed_out, __ATOMIC_ACQUIRE) &&
                   spins++ < 50000000U)
                __asm__ volatile("pause");
            saw_free_to = __atomic_load_n(&s_heap_smp_free_timed_out, __ATOMIC_ACQUIRE);

            /* Verify AP retained all 16 live pointers while waiting for free_go. */
            if (__atomic_load_n(&s_heap_smp_ap_alloc_done, __ATOMIC_ACQUIRE)) {
                for (i = 0U; i < HEAP_SMP_IPI_BATCH; i++) {
                    uint8_t *p = (uint8_t *)s_heap_smp_ap_ptrs[i];
                    if (!p || !heap_owns(p) || p[0] != (uint8_t)(0xA0U + i))
                        retained_ok = 0U;
                }
            } else {
                retained_ok = 0U;
            }

            __atomic_store_n(&s_heap_smp_free_go, 1U, __ATOMIC_RELEASE);
            spins = 0U;
            while (!__atomic_load_n(&s_heap_smp_ap_done, __ATOMIC_ACQUIRE) &&
                   spins++ < HEAP_SMP_DRAIN_CAP)
                __asm__ volatile("pause");
            drained2 = __atomic_load_n(&s_heap_smp_ap_done, __ATOMIC_ACQUIRE);
            if (!drained2) {
                __atomic_store_n(&s_heap_worker_undrained, 1U, __ATOMIC_RELEASE);
                panic_screen((struct interrupt_frame *)0, 0xDEAD1603ULL,
                             "heap test: AP Phase 2 timeout-recovery DPC failed to drain",
                             __FILE__, __LINE__);
            }
            if (drained2 && __atomic_load_n(&s_heap_smp_aborted, __ATOMIC_ACQUIRE)) {
                for (i = 0U; i < HEAP_SMP_IPI_BATCH; i++) {
                    if (s_heap_smp_ap_ptrs[i]) {
                        kfree(s_heap_smp_ap_ptrs[i]);
                        s_heap_smp_ap_ptrs[i] = (void *)0;
                    }
                }
            }
        }

        TEST_ASSERT_EQ(saw_go_to, 1U,
                       "deterministic timeout regression observed AP start-barrier timeout");
        TEST_ASSERT_EQ(saw_free_to, 1U,
                       "deterministic timeout regression observed AP free-barrier timeout");
        TEST_ASSERT_EQ(retained_ok, 1U,
                       "AP retained intact allocations across free-barrier expiry until BSP release");
        TEST_ASSERT_EQ(drained2, 1U,
                       "AP drained cleanly after timeout-recovery release");
        TEST_ASSERT_EQ(__atomic_load_n(&s_heap_smp_aborted, __ATOMIC_ACQUIRE), 0U,
                       "Phase 2 AP callback completed without abort or leaked blocks");
        if (drained2)
            TEST_ASSERT_EQ(heap_get_used(), used_before_ipi,
                           "exact heap usage recovered after 2-CPU IPI concurrent alloc/free");
    } else if (ap_drained) {
        TEST_ASSERT_EQ(heap_get_used(), used_before_ipi,
                       "exact heap usage recovered after 2-CPU IPI Phase 1");
    }

    TEST_ASSERT_EQ(heap_test_verify_all_canaries(), 1,
                   "all segment canaries intact after 2-CPU IPI concurrent alloc/free");
}

/* Test: reverse-order teardown, two-sided neighbor coalescing (forward +
 * backward via 3-level bitmap), odd-sized krealloc tail zeroing, and
 * fragmented same-bin allocation under segregated free lists. */
static void test_heap_reverse_teardown_coalescing(void)
{
    static void *ptrs[256];
    uint64_t used_before = heap_get_used();
    uint32_t allocated = 0U;
    uint32_t i;

    for (i = 0U; i < 256U; i++) {
        ptrs[i] = kmalloc(128U);
        if (!ptrs[i])
            break;
        ((uint8_t *)ptrs[i])[0]   = (uint8_t)(i & 0xFFU);
        ((uint8_t *)ptrs[i])[127] = (uint8_t)((i ^ 0x5AU) & 0xFFU);
        allocated++;
    }
    TEST_ASSERT_EQ(allocated, 256U, "allocated 256 blocks for reverse teardown");

    /* Free even indices first, then odd indices so every odd free exercises
     * two-sided (predecessor + successor) coalescing across the 3-level bitmap. */
    for (i = 0U; i < allocated; i += 2U)
        kfree(ptrs[i]);
    for (i = allocated; i > 0U; i--) {
        if (((i - 1U) & 1U) != 0U)
            kfree(ptrs[i - 1U]);
    }

    /* Odd-sized krealloc (17 -> 64 bytes) verifies unaligned tail zeroing. */
    {
        uint8_t *odd = (uint8_t *)kmalloc(17U);
        uint8_t *grown;
        uint32_t ok = 1U;
        TEST_ASSERT(odd != NULL, "kmalloc(17) succeeded");
        if (odd) {
            for (i = 0U; i < 17U; i++)
                odd[i] = (uint8_t)(0xC0U + i);
            grown = (uint8_t *)krealloc(odd, 64U);
            TEST_ASSERT(grown != NULL, "krealloc(17 -> 64) succeeded");
            if (grown) {
                for (i = 0U; i < 17U; i++) {
                    if (grown[i] != (uint8_t)(0xC0U + i))
                        ok = 0U;
                }
                for (i = 17U; i < 64U; i++) {
                    if (grown[i] != 0U)
                        ok = 0U;
                }
                TEST_ASSERT_EQ(ok, 1U, "odd-sized krealloc preserved head and zeroed tail");
                kfree(grown);
            } else {
                kfree(odd);
            }
        }
    }

    /* Best-fit Treap regressions (capped, zero growth):
     * Reserve a 40 KiB contiguous arena FIRST (avoiding forced growth on a
     * constrained heap), then pin all remaining free blocks >= 3296 bytes so
     * zero competing Treap nodes of size 3312/3328/6656 exist, then release
     * the reserved arena and carve a1..s4 sequentially inside it. */
    {
        void *pins[64];
        uint32_t npins = 0U;
        void *arena = kmalloc(40960U);
        void *a1 = (void *)0, *s1 = (void *)0, *a2 = (void *)0, *s2 = (void *)0;
        void *a3 = (void *)0, *s3 = (void *)0, *b1 = (void *)0, *s4 = (void *)0;
        void *r1, *r2, *r3;
        uint64_t saved_max;
        uint32_t segs_before;
        uint32_t pi;
        int isolated = 0;

        if (!arena) {
            TEST_SKIP("Treap best-fit fixture: unable to reserve 40 KiB arena");
        } else {
            while (npins < 64U) {
                uint64_t lfb = heap_test_largest_free_block();
                void *p;
                if (lfb < 3296ULL)
                    break;
                p = kmalloc((size_t)(lfb > 16ULL ? lfb - 16ULL : 3296ULL));
                if (!p)
                    break;
                pins[npins++] = p;
            }
            if (heap_test_largest_free_block() >= 3296ULL) {
                kfree(arena);
                for (pi = 0U; pi < npins; pi++)
                    kfree(pins[pi]);
                TEST_SKIP("Treap best-fit fixture: >64 competing extents >= 3296 B");
                goto treap_done;
            }
            kfree(arena);
            a1 = kmalloc(3312U); /* need=3328 */
            s1 = kmalloc(3312U); /* Treap separator */
            a2 = kmalloc(3312U); /* need=3328 */
            s2 = kmalloc(3312U); /* Treap separator */
            a3 = kmalloc(3296U); /* need=3312 */
            s3 = kmalloc(3312U); /* Treap separator */
            b1 = kmalloc(6640U); /* need=6656 */
            s4 = kmalloc(3312U); /* Treap separator */

            TEST_ASSERT(a1 && s1 && a2 && s2 && a3 && s3 && b1 && s4,
                        "best-fit Treap fixture allocations succeeded");
            if (a1 && s1 && a2 && s2 && a3 && s3 && b1 && s4) {
                /* Strictly ordered inside the contiguous arena with 3328-byte
                 * live separators physically between every target extent. */
                isolated = ((uintptr_t)a1 < (uintptr_t)s1 &&
                            (uintptr_t)s1 < (uintptr_t)a2 &&
                            (uintptr_t)a2 < (uintptr_t)s2 &&
                            (uintptr_t)s2 < (uintptr_t)a3 &&
                            (uintptr_t)a3 < (uintptr_t)s3 &&
                            (uintptr_t)s3 < (uintptr_t)b1 &&
                            (uintptr_t)b1 < (uintptr_t)s4) ? 1 : 0;
                TEST_ASSERT_EQ(isolated, 1,
                               "Treap fixture extents are strictly ordered and isolated by separators");

                kfree(a1);
                kfree(a2);
                kfree(a3);
                kfree(b1);

                saved_max   = heap_test_set_max(heap_get_total());
                segs_before = heap_get_segment_count();
                r1 = kmalloc(3312U);
                r2 = kmalloc(3312U);
                r3 = kmalloc(6640U);
                (void)heap_test_set_max(saved_max);

                TEST_ASSERT(r1 != NULL && r2 != NULL,
                            "Treap best-fit found both 3328-byte extents across 3328/3328/3312 sequence");
                TEST_ASSERT((r1 == a1 && r2 == a2) || (r1 == a2 && r2 == a1),
                            "Treap best-fit recovered exact isolated 3328-byte pair {a1, a2}");
                TEST_ASSERT(r3 == b1,
                            "Treap best-fit recovered exact isolated 6656-byte address b1");
                TEST_ASSERT_EQ(heap_get_segment_count(), segs_before,
                               "best-fit Treap satisfied all 3 requests without growing");
                if (r1) kfree(r1);
                if (r2) kfree(r2);
                if (r3) kfree(r3);
            } else {
                if (a1) kfree(a1);
                if (a2) kfree(a2);
                if (a3) kfree(a3);
                if (b1) kfree(b1);
            }
            if (s1) kfree(s1);
            if (s2) kfree(s2);
            if (s3) kfree(s3);
            if (s4) kfree(s4);
            for (pi = 0U; pi < npins; pi++)
                kfree(pins[pi]);
        }
    }
treap_done:

    TEST_ASSERT_EQ(heap_get_used(), used_before,
                   "heap_get_used() recovered exactly after two-sided teardown");
    TEST_ASSERT(heap_test_largest_free_block() >= 256ULL * 128ULL,
                "two-sided teardown coalesced adjacent free blocks cleanly");
    TEST_ASSERT_EQ(heap_test_verify_all_canaries(), 1,
                   "all segment canaries intact after reverse teardown");
}

/* Scrub observer for krealloc shrink-before-publication proof. */
static const void *s_shrink_scrub_target;
static size_t      s_shrink_scrub_len;
static int         s_shrink_scrub_seen;
static int         s_shrink_scrub_all_zero;

static void heap_shrink_scrub_obs_fn(const void *payload, size_t bytes)
{
    if (payload == s_shrink_scrub_target && bytes == s_shrink_scrub_len) {
        const uint8_t *b = (const uint8_t *)payload;
        size_t i;
        s_shrink_scrub_seen = 1;
        s_shrink_scrub_all_zero = 1;
        for (i = 0U; i < bytes; i++) {
            if (b[i] != 0U) {
                s_shrink_scrub_all_zero = 0;
                break;
            }
        }
    }
}

/* Test: shrinking a large block with krealloc scrubs the discarded tail BEFORE
 * publication (verified via heap_test_scrub_observer independent of
 * HEAP_INIT_ON_ALLOC), accounts the exact aligned used_bytes delta, coalesces
 * with an adjacent free successor, and serves a capped allocation larger than
 * either half alone at the exact recovered tail address. */
static void test_heap_krealloc_shrink_and_reuse(void)
{
    const size_t arena_sz = 100U * 1024U;
    const size_t big_sz   = 65536U; /* need = (65536 + 8 + 15) & ~15 = 65552 */
    const size_t small_sz = 1024U;  /* need = (1024 + 8 + 15) & ~15 = 1040 */
    const size_t big_need   = (big_sz + 8U + 15U) & ~((size_t)15U);
    const size_t small_need = (small_sz + 8U + 15U) & ~((size_t)15U);
    const size_t succ_sz  = 32768U;
    const size_t reuse_sz = 80U * 1024U; /* > 63 KiB tail AND > 32 KiB succ */
    uint8_t *p;
    uint8_t *succ;
    uint8_t *p_shrunk;
    uint8_t *reused;
    uint64_t used_before_shrink;
    uint64_t used_after_shrink;
    uint64_t saved_max;
    uint32_t segs_before;
    int adjacent;
    size_t i;
    int prefix_ok = 1;

    /* Pin all existing >= 32 KiB free extents by consuming each largest free
     * block whole (1 pin per free extent, draining arbitrary heap sizes well
     * within 64 slots) so `succ` (32 KiB) MUST land in `p`'s freshly shrunk
     * 36 KiB tail and `reused` (80 KiB) MUST come from the coalesced tail. */
    {
        void *pin[64];
        uint32_t npin = 0U;
        uint32_t pi;

        while (npin < 64U) {
            uint64_t lfb = heap_test_largest_free_block();
            size_t take_sz;
            void *f;
            if (lfb < succ_sz)
                break;
            take_sz = (lfb > 64ULL) ? (size_t)(lfb - 16ULL) : succ_sz;
            f = kmalloc(take_sz);
            if (!f)
                break;
            pin[npin++] = f;
        }
        if (heap_test_largest_free_block() >= succ_sz) {
            for (pi = 0U; pi < npin; pi++)
                kfree(pin[pi]);
            TEST_SKIP("shrink-and-reuse fixture: free space exceeds 64 x 32 KiB pins");
            return;
        }

        p = (uint8_t *)kmalloc(arena_sz);
        if (!p) {
            for (pi = 0U; pi < npin; pi++)
                kfree(pin[pi]);
            TEST_SKIP("shrink-and-reuse fixture: unable to allocate 100 KiB arena");
            return;
        }
        p = (uint8_t *)krealloc(p, big_sz);
        TEST_ASSERT(p != NULL, "initial arena shrink to 64 KiB succeeded");
        if (!p) {
            for (pi = 0U; pi < npin; pi++)
                kfree(pin[pi]);
            return;
        }
        succ = (uint8_t *)kmalloc(succ_sz);
        TEST_ASSERT(succ != NULL, "allocated 32 KiB successor block from shrunk tail");
        if (!succ) {
            kfree(p);
            for (pi = 0U; pi < npin; pi++)
                kfree(pin[pi]);
            return;
        }
        adjacent = ((uintptr_t)succ == (uintptr_t)p + big_need + 48U) ? 1 : 0;
        TEST_ASSERT_EQ(adjacent, 1,
                       "successor block is physically adjacent to shrunk 64 KiB block");

        for (i = 0U; i < big_sz; i++)
            p[i] = (uint8_t)((i * 7U + 0x33U) & 0xFFU);

        kfree(succ);

        s_shrink_scrub_target   = (const void *)(p + small_sz + 8U);
        s_shrink_scrub_len      = big_sz - small_sz - 8U;
        s_shrink_scrub_seen     = 0;
        s_shrink_scrub_all_zero = 0;
        heap_test_scrub_observer = heap_shrink_scrub_obs_fn;

        used_before_shrink = heap_get_used();
        saved_max   = heap_test_set_max(heap_get_total());
        segs_before = heap_get_segment_count();

        p_shrunk = (uint8_t *)krealloc(p, small_sz);
        heap_test_scrub_observer = (void (*)(const void *, size_t))0;

        TEST_ASSERT(p_shrunk == p, "shrinking krealloc stayed in place");
        used_after_shrink = heap_get_used();
        TEST_ASSERT_EQ(used_before_shrink - used_after_shrink,
                       (uint64_t)(big_need - small_need),
                       "shrinking krealloc reduced used_bytes by exact aligned size delta");
        TEST_ASSERT_EQ(s_shrink_scrub_seen, 1,
                       "krealloc shrink invoked scrub observer before publishing tail");
        TEST_ASSERT_EQ(s_shrink_scrub_all_zero, 1,
                       "krealloc shrink scrubbed every discarded tail byte to zero before publish");

        if (p_shrunk) {
            for (i = 0U; i < small_sz; i++) {
                if (p_shrunk[i] != (uint8_t)((i * 7U + 0x33U) & 0xFFU)) {
                    prefix_ok = 0;
                    break;
                }
            }
            TEST_ASSERT_EQ(prefix_ok, 1, "shrunk block preserved retained 1 KiB prefix");
        }

        reused = (uint8_t *)kmalloc(reuse_sz);
        (void)heap_test_set_max(saved_max);
        TEST_ASSERT(reused != NULL,
                    "80 KiB allocation reused coalesced shrink tail + successor under cap");
        TEST_ASSERT_EQ(heap_get_segment_count(), segs_before,
                       "shrink-and-reuse added zero segments");
        TEST_ASSERT_EQ((uintptr_t)reused, (uintptr_t)p + small_need + 48U,
                       "80 KiB reuse unconditionally recovered exact coalesced tail address");
        if (reused)
            kfree(reused);
        if (p_shrunk)
            kfree(p_shrunk);
        for (pi = 0U; pi < npin; pi++)
            kfree(pin[pi]);
    }
    TEST_ASSERT_EQ(heap_test_verify_all_canaries(), 1,
                   "segment canaries intact after krealloc shrink-and-reuse");
}

/* Test: off-path heap growth reporting with controlled workqueue -- verifies
 * pre-sys_wq deferred flush, concurrent growth during callback execution,
 * monotonic non-reordered milestones, and non-corruption of unrelated queued
 * work items on the same workqueue. */
struct heap_grow_report_test_ctx {
    volatile uint32_t calls;
    volatile uint64_t last_events;
    volatile uint64_t last_bytes;
    volatile uint32_t last_segs;
    volatile int      ordered_ok;
    volatile int      inject_mid_cb;
    volatile uint32_t unrelated_ran;
};

static struct heap_grow_report_test_ctx s_grow_rep_ctx;

static void heap_grow_report_test_sink(uint64_t events, uint64_t total_bytes,
                                       uint32_t segs, void *vctx)
{
    struct heap_grow_report_test_ctx *c = (struct heap_grow_report_test_ctx *)vctx;
    if (events < c->last_events)
        c->ordered_ok = 0;
    c->last_events = events;
    c->last_bytes  = total_bytes;
    c->last_segs   = segs;
    __atomic_add_fetch(&c->calls, 1U, __ATOMIC_RELEASE);

    /* Post another growth milestone while the callback is executing to verify
     * the single-item ownership loop picks it up without double-enqueuing or
     * dropping it. */
    if (__atomic_exchange_n(&c->inject_mid_cb, 0, __ATOMIC_ACQ_REL) == 1) {
        heap_test_growth_report_post_synthetic(1ULL, total_bytes + 262144ULL, segs + 1U);
        heap_test_growth_report_flush(); /* concurrent flush while armed must not double-enqueue */
    }
}

static void heap_grow_report_unrelated_cb(void *vctx)
{
    struct heap_grow_report_test_ctx *c = (struct heap_grow_report_test_ctx *)vctx;
    __atomic_add_fetch(&c->unrelated_ran, 1U, __ATOMIC_RELEASE);
}

static void test_heap_deferred_growth_report(void)
{
    uint32_t spins;

    if (__atomic_load_n(&s_heap_worker_undrained, __ATOMIC_ACQUIRE)) {
        TEST_ASSERT(0, "prior async heap worker failed to drain; aborting growth-report test");
        return;
    }

    if (!sys_wq) {
        TEST_SKIP("sys_wq unavailable for controlled growth-report test");
        return;
    }

    s_grow_rep_ctx.calls         = 0U;
    s_grow_rep_ctx.last_events   = 0ULL;
    s_grow_rep_ctx.last_bytes    = 0ULL;
    s_grow_rep_ctx.last_segs     = 0U;
    s_grow_rep_ctx.ordered_ok    = 1;
    s_grow_rep_ctx.inject_mid_cb = 1;
    s_grow_rep_ctx.unrelated_ran = 0U;

    /* 1) Simulate pre-sys_wq growth on the isolated test reporter while wq is
     * NULL, then attach sys_wq and flush via heap_test_growth_report_flush()
     * alongside unrelated work on sys_wq. Production reporter is untouched. */
    heap_test_growth_report_attach((workqueue_t *)0, heap_grow_report_test_sink, &s_grow_rep_ctx);
    heap_test_growth_report_post_synthetic(1ULL, 1024ULL * 1024ULL, 4U);
    TEST_ASSERT_EQ(heap_test_growth_report_is_armed(), 0,
                   "pre-sys_wq growth stays unarmed until workqueue attaches");

    heap_test_growth_report_attach(sys_wq, heap_grow_report_test_sink, &s_grow_rep_ctx);
    heap_test_growth_report_flush();
    TEST_ASSERT_EQ(workqueue_enqueue(sys_wq, heap_grow_report_unrelated_cb, &s_grow_rep_ctx), 1,
                   "unrelated work item enqueued cleanly alongside growth report");
    heap_test_growth_report_flush(); /* redundant flush while armed must not sever unrelated work */

    scheduler_enable();
    spins = 0U;
    while ((__atomic_load_n(&s_grow_rep_ctx.calls, __ATOMIC_ACQUIRE) < 2U ||
            __atomic_load_n(&s_grow_rep_ctx.unrelated_ran, __ATOMIC_ACQUIRE) < 1U ||
            heap_test_growth_report_is_armed()) &&
           spins++ < 50000000U) {
        __asm__ volatile("pause");
    }
    scheduler_disable();

    heap_test_growth_report_detach();

    TEST_ASSERT(__atomic_load_n(&s_grow_rep_ctx.calls, __ATOMIC_ACQUIRE) >= 2U,
                "growth report delivered both pre-sys_wq flushed and mid-callback milestones");
    TEST_ASSERT_EQ(s_grow_rep_ctx.ordered_ok, 1,
                   "growth report milestones delivered in monotonic order");
    TEST_ASSERT_EQ(s_grow_rep_ctx.last_bytes, 1280ULL * 1024ULL,
                   "growth report delivered final high-water total bytes");
    TEST_ASSERT_EQ(__atomic_load_n(&s_grow_rep_ctx.unrelated_ran, __ATOMIC_ACQUIRE), 1U,
                   "unrelated sys_wq item ran without being severed by growth report");
}

/* Test: two PASSIVE_LEVEL threads racing to publish competing heap segments
 * after both acquire 256 KiB candidate runs for 96 KiB requests (two live
 * 96 KiB allocations = 192 KiB fit inside one 256 KiB segment ~239 KiB arena),
 * constrained to 1-segment headroom. Verifies PASSIVE_LEVEL on both threads,
 * non-timed-out post-candidate rendezvous, reciprocal heap_owns() & payload
 * visibility, exactly 1 published segment, 1 grow event, exact PMM candidate
 * frame reconciliation, and bounded deadlock-free worker teardown. */
struct heap_two_pub_ctx {
    volatile uint32_t arrived;
    volatile uint32_t release;
    volatile uint32_t cancel;
    volatile uint32_t cleanup_state; /* 0=active, 1=bsp_timed_out, 2=worker_exited */
    volatile uint32_t rendezvous_timed_out;
    volatile uint32_t worker_irql_ok;
    volatile uint32_t bsp_ptr_ready;
    volatile uint32_t worker_recip_ok;
    volatile uint32_t worker_done;
    size_t            req_sz;
    void * volatile   bsp_ptr;
    void * volatile   worker_ptr;
};

static struct heap_two_pub_ctx s_two_pub_ctx;

static void heap_two_pub_rendezvous_hook(void *vctx)
{
    struct heap_two_pub_ctx *c = (struct heap_two_pub_ctx *)vctx;
    uint32_t spins = 0U;
    if (__atomic_add_fetch(&c->arrived, 1U, __ATOMIC_ACQ_REL) >= 2U)
        __atomic_store_n(&c->release, 1U, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&c->release, __ATOMIC_ACQUIRE) &&
           spins++ < 500000U)
        thread_yield();
    if (!__atomic_load_n(&c->release, __ATOMIC_ACQUIRE))
        __atomic_store_n(&c->rendezvous_timed_out, 1U, __ATOMIC_RELEASE);
}

static void heap_two_pub_worker_fn(void *vctx)
{
    struct heap_two_pub_ctx *c = (struct heap_two_pub_ctx *)vctx;
    struct task *t = task_current();
    struct thread *thr = thread_current();
    uint32_t spins = 0U;

    c->worker_irql_ok = (KeGetCurrentIrql() == PASSIVE_LEVEL) ? 1U : 0U;
    if (!__atomic_load_n(&c->cancel, __ATOMIC_ACQUIRE)) {
        heap_test_set_grow_hook_slot(1U, t ? t->pid : 0U, thr ? thr->id : 0U,
                                     heap_two_pub_rendezvous_hook, c);
        c->worker_ptr = kmalloc(c->req_sz);
        heap_test_set_grow_hook_slot(1U, 0U, 0U, (void (*)(void *))0, (void *)0);
        if (c->worker_ptr) {
            uint8_t *b = (uint8_t *)c->worker_ptr;
            b[0]              = 0xCCU;
            b[c->req_sz - 1U] = 0xDDU;
        }

        /* Wait for BSP to publish bsp_ptr so worker can perform reciprocal
         * heap_owns() and payload check while both allocations are live. */
        while (!__atomic_load_n(&c->bsp_ptr_ready, __ATOMIC_ACQUIRE) &&
               !__atomic_load_n(&c->cancel, __ATOMIC_ACQUIRE) &&
               spins++ < 500000U)
            thread_yield();
        if (!__atomic_load_n(&c->cancel, __ATOMIC_ACQUIRE) &&
            __atomic_load_n(&c->bsp_ptr_ready, __ATOMIC_ACQUIRE) &&
            c->bsp_ptr && c->worker_ptr) {
            const uint8_t *bp = (const uint8_t *)c->bsp_ptr;
            if (heap_owns(c->worker_ptr) && heap_owns(bp) &&
                bp[0] == 0xAAU && bp[c->req_sz - 1U] == 0xBBU)
                c->worker_recip_ok = 1U;
        }
    }

    /* Atomic cleanup ownership handoff: if BSP timed out first (prev == 1U),
     * worker reclaims both allocations cleanly before signalling worker_done. */
    if (__atomic_exchange_n(&c->cleanup_state, 2U, __ATOMIC_ACQ_REL) == 1U) {
        if (c->worker_ptr) {
            kfree(c->worker_ptr);
            c->worker_ptr = (void *)0;
        }
        if (c->bsp_ptr) {
            kfree(c->bsp_ptr);
            c->bsp_ptr = (void *)0;
        }
    }
    __atomic_store_n(&c->worker_done, 1U, __ATOMIC_RELEASE);
}

static void test_heap_two_passive_publishers_race(void)
{
    const size_t req_sz = 96U * 1024U; /* 96 KiB -> 256 KiB seg fits two live 96 KiB blocks */
    uint64_t seg_bytes  = heap_test_growth_bytes_for(req_sz);
    uint64_t overhead   = heap_test_segment_overhead(seg_bytes / 4096ULL);
    void *fillers[128];
    uint32_t nfill = 0U;
    uint32_t i;
    uint64_t prev_max = heap_get_max();
    uint64_t total_before;
    uint32_t segs_before;
    uint64_t ev_before;
    uint64_t taken0, ret0, taken1, ret1;
    void *bsp_ptr;
    struct task *cur_t = task_current();
    struct thread *cur_thr = thread_current();
    uint32_t bsp_irql_ok = (KeGetCurrentIrql() == PASSIVE_LEVEL) ? 1U : 0U;
    int wtid;

    if (__atomic_load_n(&s_heap_worker_undrained, __ATOMIC_ACQUIRE)) {
        TEST_ASSERT(0, "prior async heap worker failed to drain; aborting two-publisher race");
        return;
    }

    TEST_ASSERT(seg_bytes > overhead &&
                (seg_bytes - overhead) >= 2ULL * ((uint64_t)req_sz + 64ULL),
                "256 KiB growth quantum mathematically holds two live 96 KiB blocks");

    if (heap_get_total() + seg_bytes > prev_max) {
        TEST_SKIP("two-publisher fixture: insufficient cap headroom for 256 KiB segment");
        return;
    }

    while (nfill < 128U && heap_test_largest_free_block() >= req_sz) {
        void *f = kmalloc(req_sz);
        if (!f)
            break;
        fillers[nfill++] = f;
    }
    if (heap_test_largest_free_block() >= req_sz ||
        heap_get_total() + seg_bytes > prev_max) {
        for (i = 0U; i < nfill; i++)
            kfree(fillers[i]);
        TEST_SKIP("two-publisher fixture: unable to isolate existing free blocks under cap");
        return;
    }

    s_two_pub_ctx.arrived              = 0U;
    s_two_pub_ctx.release              = 0U;
    s_two_pub_ctx.cancel               = 0U;
    s_two_pub_ctx.cleanup_state        = 0U;
    s_two_pub_ctx.rendezvous_timed_out = 0U;
    s_two_pub_ctx.worker_irql_ok       = 0U;
    s_two_pub_ctx.bsp_ptr_ready        = 0U;
    s_two_pub_ctx.worker_recip_ok      = 0U;
    s_two_pub_ctx.worker_done          = 0U;
    s_two_pub_ctx.req_sz               = req_sz;
    s_two_pub_ctx.bsp_ptr              = (void *)0;
    s_two_pub_ctx.worker_ptr           = (void *)0;

    total_before = heap_get_total();
    segs_before  = heap_get_segment_count();
    ev_before    = heap_get_grow_events();
    /* Constrain headroom to exactly 1 candidate segment so a second publish
     * cannot slip past the cap. */
    (void)heap_test_set_max(total_before + seg_bytes);
    heap_test_candidate_pages(&taken0, &ret0);

    heap_test_set_grow_hook_slot(0U, cur_t ? cur_t->pid : 0U,
                                 cur_thr ? cur_thr->id : 0U,
                                 heap_two_pub_rendezvous_hook, &s_two_pub_ctx);

    scheduler_enable();
    wtid = kthread_create(heap_two_pub_worker_fn, &s_two_pub_ctx, 0U);
    if (wtid < 0) {
        scheduler_disable();
        heap_test_set_grow_hook_slot(0U, 0U, 0U, (void (*)(void *))0, (void *)0);
        (void)heap_test_set_max(prev_max);
        for (i = 0U; i < nfill; i++)
            kfree(fillers[i]);
        TEST_SKIP("two-publisher fixture: kthread_create failed");
        return;
    }

    bsp_ptr = kmalloc(req_sz);
    heap_test_set_grow_hook_slot(0U, 0U, 0U, (void (*)(void *))0, (void *)0);
    if (bsp_ptr) {
        uint8_t *bp = (uint8_t *)bsp_ptr;
        bp[0]              = 0xAAU;
        bp[req_sz - 1U]    = 0xBBU;
    }
    s_two_pub_ctx.bsp_ptr = bsp_ptr;
    __atomic_store_n(&s_two_pub_ctx.bsp_ptr_ready, 1U, __ATOMIC_RELEASE);
    /* Release worker if rendezvous did not already open, then wait until the
     * worker thread actually reaches THREAD_DEAD before calling thread_join
     * (zero missed-wakeup hang risk). Never free pointers if worker failed to
     * quiesce cleanly. */
    __atomic_store_n(&s_two_pub_ctx.release, 1U, __ATOMIC_RELEASE);
    {
        int worker_reaped = heap_test_cancel_and_reap(cur_t, wtid, &s_two_pub_ctx.cancel);
        scheduler_disable();

        (void)heap_test_set_max(prev_max);
        heap_test_candidate_pages(&taken1, &ret1);

        TEST_ASSERT_EQ(worker_reaped, 1,
                       "competing publisher worker reached THREAD_DEAD and was reaped");
    }

    TEST_ASSERT_EQ(bsp_irql_ok, 1U, "BSP publisher ran at PASSIVE_LEVEL");
    TEST_ASSERT_EQ(s_two_pub_ctx.worker_irql_ok, 1U,
                   "competing publisher worker ran at PASSIVE_LEVEL");
    TEST_ASSERT_EQ(__atomic_load_n(&s_two_pub_ctx.worker_done, __ATOMIC_ACQUIRE), 1U,
                   "competing publisher worker exited within bounded wait");
    TEST_ASSERT_EQ(__atomic_load_n(&s_two_pub_ctx.rendezvous_timed_out, __ATOMIC_ACQUIRE), 0U,
                   "post-candidate rendezvous completed without timeout");
    TEST_ASSERT_EQ(__atomic_load_n(&s_two_pub_ctx.arrived, __ATOMIC_ACQUIRE), 2U,
                   "both PASSIVE_LEVEL publishers acquired candidates and hit rendezvous");
    TEST_ASSERT(bsp_ptr != NULL && s_two_pub_ctx.worker_ptr != NULL,
                "both competing publishers obtained live 96 KiB allocations");
    TEST_ASSERT(bsp_ptr != s_two_pub_ctx.worker_ptr,
                "both live allocations are distinct");
    TEST_ASSERT_EQ(s_two_pub_ctx.worker_recip_ok, 1U,
                   "worker verified reciprocal heap_owns() and intact BSP payload");
    if (bsp_ptr && s_two_pub_ctx.worker_ptr) {
        uint8_t *wb = (uint8_t *)s_two_pub_ctx.worker_ptr;
        TEST_ASSERT_EQ(heap_owns(bsp_ptr), 1, "BSP heap_owns() covers BSP allocation");
        TEST_ASSERT_EQ(heap_owns(wb), 1, "BSP heap_owns() covers worker allocation");
        TEST_ASSERT(wb[0] == 0xCCU && wb[req_sz - 1U] == 0xDDU,
                    "worker payload remained intact alongside BSP live allocation");
    }
    TEST_ASSERT_EQ(heap_get_segment_count(), segs_before + 1U,
                   "two competing PASSIVE_LEVEL publishers published exactly 1 segment");
    TEST_ASSERT_EQ(heap_get_grow_events(), ev_before + 1ULL,
                   "two competing PASSIVE_LEVEL publishers emitted exactly 1 grow event");
    {
        uint64_t added_pages = (heap_get_total() - total_before) / 4096ULL;
        TEST_ASSERT_EQ((taken1 - taken0) - (ret1 - ret0), added_pages,
                       "losing publisher rolled back every candidate frame to PMM");
    }

    if (bsp_ptr)
        kfree(bsp_ptr);
    if (s_two_pub_ctx.worker_ptr)
        kfree(s_two_pub_ctx.worker_ptr);
    for (i = 0U; i < nfill; i++)
        kfree(fillers[i]);

    TEST_ASSERT_EQ(heap_test_verify_all_canaries(), 1,
                   "all segment canaries intact after two-publisher PASSIVE_LEVEL race");
}

/* Registration */
void test_register_heap(void)
{
    test_suite_register_cat("Heap: 16-byte alignment", test_heap_alignment, TEST_CAT_MM);
    test_suite_register_cat("Heap: requested bytes are counted", test_heap_counts_requested, TEST_CAT_MM);
    test_suite_register_cat("Heap: zero-on-free scrubs the payload",
                            test_heap_zero_on_free, TEST_CAT_MM);
    test_suite_register_cat("Heap: init-on-alloc zeroing", test_heap_init_on_alloc, TEST_CAT_MM);
    test_suite_register_cat("Heap: kmalloc_zeroed", test_heap_zeroed_alloc, TEST_CAT_MM);
    test_suite_register_cat("Heap: tagged alloc/free round-trip", test_heap_tagged_roundtrip, TEST_CAT_MM);
    test_suite_register_cat("Heap: redzone exact-fit no false positive", test_heap_redzone_exact_fit, TEST_CAT_MM);
    test_suite_register_cat("Heap: alloc+free", test_heap_alloc_free, TEST_CAT_MM);
    test_suite_register_cat("Heap: zero alloc", test_heap_zero_alloc, TEST_CAT_MM);
    test_suite_register_cat("Heap: no overlap", test_heap_no_overlap, TEST_CAT_MM);
    test_suite_register_cat("Heap: realloc", test_heap_realloc, TEST_CAT_MM);
    test_suite_register_cat("Heap: dynamic 256 KiB segment growth & isolation",
                            test_heap_dynamic_growth_and_isolation, TEST_CAT_MM);
    test_suite_register_cat("Heap: oversized 256 KiB alloc & krealloc growth",
                            test_heap_oversized_alloc_and_krealloc, TEST_CAT_MM);
    test_suite_register_cat("Heap: RDRAND segment canary detection",
                            test_heap_segment_canary_detection, TEST_CAT_MM);
    test_suite_register_cat("Heap: the cap follows the registry binding",
                            test_heap_cap_follows_registry_binding, TEST_CAT_MM);
    test_suite_register_cat("Heap: max cap enforcement & HeapMaxMiB registry",
                            test_heap_max_cap_and_registry, TEST_CAT_MM);
    test_suite_register_cat("Heap: concurrent growth race & PMM rollback",
                            test_heap_concurrent_grow_race_and_rollback, TEST_CAT_MM);
    test_suite_register_cat("Heap: PMM run-refusal matrix & caller isolation",
                            test_heap_pmm_run_refusal_matrix, TEST_CAT_MM);
    test_suite_register_cat("Heap: DISPATCH_LEVEL growth refusal",
                            test_heap_irql_no_grow, TEST_CAT_MM);
    test_suite_register_cat("Heap: by-base segment index and growth count",
                            test_heap_segment_index_and_grow_count, TEST_CAT_MM);
    test_suite_register_cat("Heap: 2-CPU IPI concurrent kmalloc/kfree",
                            test_heap_smp_ipi_concurrent_alloc, TEST_CAT_MM);
    test_suite_register_cat("Heap: reverse-order teardown & O(1) neighbor coalescing",
                            test_heap_reverse_teardown_coalescing, TEST_CAT_MM);
    test_suite_register_cat("Heap: krealloc shrink returns tail & capped reuse",
                            test_heap_krealloc_shrink_and_reuse, TEST_CAT_MM);
    test_suite_register_cat("Heap: off-path deferred growth reporting via sys_wq",
                            test_heap_deferred_growth_report, TEST_CAT_MM);
    test_suite_register_cat("Heap: two PASSIVE_LEVEL competing segment publishers race",
                            test_heap_two_passive_publishers_race, TEST_CAT_MM);
    test_suite_register_cat("Heap: fault-inject kmalloc_fail_next",
                            test_heap_fault_inject_next, TEST_CAT_MM);
    test_suite_register_cat("Heap: fault-inject countdown(N)",
                            test_heap_fault_inject_countdown, TEST_CAT_MM);
    test_suite_register_cat("Heap: fault-inject clear disarms",
                            test_heap_fault_inject_clear, TEST_CAT_MM);
    test_suite_register_cat("Heap: fault-inject no state change",
                            test_heap_fault_inject_no_state_change, TEST_CAT_MM);
    test_suite_register_cat("Heap: fault-inject IRQL gate (IRQ context bypass)",
                            test_heap_fault_inject_irql_gate, TEST_CAT_MM);
    test_suite_register_cat("Heap: fault-inject task-filter",
                            test_heap_fault_inject_task_filter, TEST_CAT_MM);
    test_suite_register_cat("Heap: fault-inject max-injections cap",
                            test_heap_fault_inject_max_cap, TEST_CAT_MM);
}

#endif /* KERNEL_TESTS */
