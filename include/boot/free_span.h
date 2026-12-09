/* free_span.h -- where a buffer fits inside one free range without touching
 * the ranges that must stay clear.
 *
 * Shared by the loader (the kernel file's buffer) and the kernel's unit tests
 * (test_uefi_boot.c). Header-only because the two link separately, and it uses
 * no UEFI or kernel type because it compiles under both.
 */
#ifndef BOOT_FREE_SPAN_H
#define BOOT_FREE_SPAN_H

#define FREE_SPAN_PAGE 4096ULL

struct boot_span {
    unsigned long long base;
    unsigned long long bytes;
};

/* The end of a range, or the last address when it would wrap. */
static inline unsigned long long
boot_span_end(unsigned long long base, unsigned long long bytes)
{
    return bytes > ~0ULL - base ? ~0ULL : base + bytes;
}

/* The range of `pages` pages from `base`; 0 bytes when its end does not fit in 64 bits,
 * which no memory does: such a descriptor is wrong, and nothing is free because of it. */
static inline struct boot_span
boot_span_pages(unsigned long long base, unsigned long long pages)
{
    struct boot_span span = { base, pages > (~0ULL - base) / FREE_SPAN_PAGE ? 0 : pages * FREE_SPAN_PAGE };

    return span;
}

/* The highest page-aligned start of `bytes` inside `room` that overlaps none
 * of the `n` ranges in `keep`; 0 when there is none. */
static inline unsigned long long
boot_span_pick(struct boot_span room, unsigned long long bytes,
               const struct boot_span *keep, unsigned n)
{
    unsigned long long end = boot_span_end(room.base, room.bytes);
    unsigned i = 0;

    if (bytes == 0 || end < bytes)
        return 0;
    unsigned long long at = (end - bytes) & ~(FREE_SPAN_PAGE - 1);
    while (i < n) {
        if (keep[i].bytes == 0 || at >= boot_span_end(keep[i].base, keep[i].bytes) ||
            at + bytes <= keep[i].base) {
            i++;
            continue;
        }
        if (keep[i].base < bytes)
            return 0;
        at = (keep[i].base - bytes) & ~(FREE_SPAN_PAGE - 1);
        i = 0;                          /* lower now: judge every range again */
    }
    return at < room.base ? 0 : at;
}

/* Extend `run` by `next` when that leaves no gap and ends further up; answers whether it did. */
static inline int
boot_span_join(struct boot_span *run, struct boot_span next)
{
    unsigned long long end = boot_span_end(run->base, run->bytes);

    if (next.base > end || next.bytes > ~0ULL - next.base || next.base + next.bytes <= end)
        return 0;
    run->bytes = next.base + next.bytes - run->base;
    return 1;
}

/* Whether `span` lies wholly inside [lo, hi). */
static inline int
boot_span_within(struct boot_span span, unsigned long long lo, unsigned long long hi)
{
    return span.base >= lo && span.bytes <= hi && span.base <= hi - span.bytes;
}

/* Whether `next` begins on a later page than `prev` ends on. */
static inline int
boot_span_follows(struct boot_span prev, struct boot_span next)
{
    return (next.base & ~(FREE_SPAN_PAGE - 1)) >= boot_span_end(prev.base, prev.bytes);
}

/* Whether `next` begins on the very page after the one `prev` ends on: no page
 * between them, so nothing outside the two lies inside their combined run. */
static inline int
boot_span_adjoins(struct boot_span prev, struct boot_span next)
{
    unsigned long long end = boot_span_end(prev.base, prev.bytes);

    if (end > ~0ULL - (FREE_SPAN_PAGE - 1))
        return 0;
    return next.base == ((end + FREE_SPAN_PAGE - 1) & ~(unsigned long long)(FREE_SPAN_PAGE - 1));
}

static inline int
boot_span_holds(struct boot_span span, unsigned long long at)
{
    return at >= span.base && at - span.base < span.bytes;
}

/* Takes `pages` from `base`, all or none; answers whether it did. */
typedef int (*boot_span_take)(void *ctx, unsigned long long base, unsigned long long pages);

/* Take all of [base, base + pages): whole, or on a refusal by halves, since firmware
 * refuses a range that crosses two of its free ones. 0 at the first page that cannot
 * be had. */
static inline int
boot_span_claim(unsigned long long base, unsigned long long pages, boot_span_take take, void *ctx)
{
    unsigned long long half = pages / 2;

    if (take(ctx, base, pages))
        return 1;
    return half != 0 && boot_span_claim(base, half, take, ctx) &&
           boot_span_claim(base + half * FREE_SPAN_PAGE, pages - half, take, ctx);
}

/* Gives back `pages` pages from `base`, all or none; answers whether it did. */
typedef int (*boot_span_drop)(void *ctx, unsigned long long base, unsigned long long pages);

/* Give back [base, base + pages) that boot_span_claim_whole took: whole, or by
 * the same halves it was taken in, since firmware may refuse to free a range
 * that was taken in pieces. */
static inline void
boot_span_release(unsigned long long base, unsigned long long pages, boot_span_drop drop, void *ctx)
{
    unsigned long long half = pages / 2;

    if (pages == 0 || drop(ctx, base, pages) || half == 0)
        return;
    boot_span_release(base, half, drop, ctx);
    boot_span_release(base + half * FREE_SPAN_PAGE, pages - half, drop, ctx);
}

/* boot_span_claim, all or none: at a refusal every page already taken is given
 * back, so a failed claim leaves the range as it found it. */
static inline int
boot_span_claim_whole(unsigned long long base, unsigned long long pages, boot_span_take take,
                      boot_span_drop drop, void *ctx)
{
    unsigned long long half = pages / 2;

    if (take(ctx, base, pages))
        return 1;
    if (half == 0 || !boot_span_claim_whole(base, half, take, drop, ctx))
        return 0;
    if (boot_span_claim_whole(base + half * FREE_SPAN_PAGE, pages - half, take, drop, ctx))
        return 1;
    boot_span_release(base, half, drop, ctx);
    return 0;
}

/* Gives back `pages` pages from `base` that an earlier take returned. */
typedef void (*boot_span_give)(void *ctx, unsigned long long base, unsigned long long pages);

/* Take `pages` pages from `base` one page at a time, so a free interval the
 * firmware lists as several descriptors is still taken. 1 when every page is
 * taken. At the first refusal every page already taken is given back, last
 * first, nothing past the refused page is asked for, and its address is
 * stored in *refused_at; 0. */
static inline int
boot_span_claim_each(unsigned long long base, unsigned long long pages, boot_span_take take,
                     boot_span_give give, void *ctx, unsigned long long *refused_at)
{
    unsigned long long taken;

    for (taken = 0; taken < pages; taken++) {
        if (!take(ctx, base + taken * FREE_SPAN_PAGE, 1)) {
            *refused_at = base + taken * FREE_SPAN_PAGE;
            while (taken > 0) {
                taken--;
                give(ctx, base + taken * FREE_SPAN_PAGE, 1);
            }
            return 0;
        }
    }
    return 1;
}

/* Rewrites spans[0..n) in place as the free runs they form: empty and
 * wrapping spans dropped, sorted by base, and adjacent spans joined (the
 * firmware may list one free interval as several descriptors, unsorted).
 * Returns the number of runs. Insertion sort then one merge pass: O(n^2) at
 * worst on an unsorted map, linear on the sorted one firmware usually
 * returns, and each run is evaluated once by the caller. */
static inline unsigned
boot_span_coalesce(struct boot_span *spans, unsigned n)
{
    unsigned i, m = 0, out;

    for (i = 0; i < n; i++) {
        struct boot_span s = spans[i];
        unsigned k;

        if (s.bytes == 0 || s.bytes > ~0ULL - s.base)
            continue;
        for (k = m; k > 0 && spans[k - 1].base > s.base; k--)
            spans[k] = spans[k - 1];
        spans[k] = s;
        m++;
    }
    if (m == 0)
        return 0;
    for (out = 0, i = 1; i < m; i++) {
        if (spans[out].base + spans[out].bytes == spans[i].base)
            spans[out].bytes += spans[i].bytes;
        else
            spans[++out] = spans[i];
    }
    return out + 1;
}

/* Where 32-bit DMA, the loader's identity map and the low allocator end. */
#define BOOT_SPAN_4G   0x100000000ULL

/* The part of `room` inside [lo, hi); 0 bytes when they do not meet. */
static inline struct boot_span
boot_span_clip(struct boot_span room, unsigned long long lo, unsigned long long hi)
{
    unsigned long long b = room.base > lo ? room.base : lo;
    unsigned long long e = boot_span_end(room.base, room.bytes);
    struct boot_span out = { b, 0 };

    if (e > hi)
        e = hi;
    if (e > b)
        out.bytes = e - b;
    return out;
}

#endif /* BOOT_FREE_SPAN_H */
