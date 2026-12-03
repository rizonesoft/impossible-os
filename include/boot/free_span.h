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

static inline int
boot_span_holds(struct boot_span span, unsigned long long at)
{
    return at >= span.base && at - span.base < span.bytes;
}

/* Order free ranges by where they begin: firmware lists them in any order. */
static inline void
boot_span_sort(struct boot_span *rooms, unsigned n)
{
    for (unsigned i = 1; i < n; i++) {
        struct boot_span room = rooms[i];
        unsigned j = i;
        for (; j > 0 && rooms[j - 1].base > room.base; j--)
            rooms[j] = rooms[j - 1];
        rooms[j] = room;
    }
}

/* The whole run that begins with rooms[*next], which firmware may list as several
 * ranges; *next is then the first room after it. `rooms` is in order. */
static inline struct boot_span
boot_span_run(const struct boot_span *rooms, unsigned n, unsigned *next)
{
    struct boot_span run = rooms[(*next)++];

    for (; *next < n && rooms[*next].base <= boot_span_end(run.base, run.bytes); (*next)++)
        (void)boot_span_join(&run, rooms[*next]);
    return run;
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

/* Take all of `want` with one request for each of the `n` free rooms it crosses, so at
 * most `n`; 0 at the first that is refused, or that no room holds. */
static inline int
boot_span_claim_rooms(struct boot_span want, const struct boot_span *rooms, unsigned n,
                      boot_span_take take, void *ctx)
{
    unsigned long long at = want.base, left = want.bytes;

    while (left != 0) {
        unsigned long long got = 0;
        for (unsigned i = 0; i < n; i++) {
            if (boot_span_holds(rooms[i], at) && rooms[i].bytes - (at - rooms[i].base) > got)
                got = rooms[i].bytes - (at - rooms[i].base);
        }
        if (got > left)
            got = left;
        if (got < FREE_SPAN_PAGE || !take(ctx, at, got / FREE_SPAN_PAGE))
            return 0;
        at += got & ~(FREE_SPAN_PAGE - 1);
        left -= got & ~(FREE_SPAN_PAGE - 1);
    }
    return 1;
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

/* A span tagged free carries this bit in its (page-aligned) base. */
#define BOOT_SPAN_FREE 1ULL
#define BOOT_SPAN_4G   0x100000000ULL

/* The `n` spans hold every descriptor of a memory map, in any order and maybe
 * overlapping, the free ones tagged BOOT_SPAN_FREE. Rewrites spans[0..] as the
 * free rooms they leave, in order: the union of the free spans less every page
 * that a span not tagged free covers. The union comes first, so free spans
 * that overlap or touch yield each room once: there are at most n rooms, so
 * `cap` (how many spans the array holds) at 2n always fits them; ~0u when not. */
static inline unsigned
boot_span_free_rooms(struct boot_span *s, unsigned n, unsigned cap)
{
    unsigned nfree = 0, out = n;

    for (unsigned k = 0; k < n; k++) {
        if (s[k].base & BOOT_SPAN_FREE) {
            struct boot_span t = s[k];
            s[k] = s[nfree];
            t.base &= ~BOOT_SPAN_FREE;
            s[nfree++] = t;
        }
    }
    boot_span_sort(s, nfree);
    {
        unsigned u = 0;                 /* the union, in place: sorted, disjoint, not touching */

        for (unsigned k = 0; k < nfree; k++) {
            unsigned long long ue = u ? boot_span_end(s[u - 1].base, s[u - 1].bytes) : 0;

            if (u && s[k].base <= ue) {
                unsigned long long ke = boot_span_end(s[k].base, s[k].bytes);
                if (ke > ue)
                    s[u - 1].bytes = ke - s[u - 1].base;
            } else {
                s[u++] = s[k];
            }
        }
        for (unsigned k = nfree; k < n; k++)
            s[u + k - nfree] = s[k];
        n -= nfree - u;
        nfree = u;
        out = n;
    }
    boot_span_sort(s + nfree, n - nfree);
    for (unsigned f = 0, first = nfree; f < nfree; f++) {
        unsigned long long lo = s[f].base, end = boot_span_end(s[f].base, s[f].bytes);

        /* The unions are sorted: a busy span ending before this one ends
         * before every later one too. */
        while (first < n && boot_span_end(s[first].base, s[first].bytes) <= lo)
            first++;
        for (unsigned b = first; b < n && lo < end; b++) {
            unsigned long long be = boot_span_end(s[b].base, s[b].bytes);

            if (s[b].base >= end)
                break;
            if (be <= lo)
                continue;
            if (s[b].base > lo) {
                if (out >= cap)
                    return ~0u;
                s[out].base = lo;
                s[out++].bytes = s[b].base - lo;
            }
            lo = be;
        }
        if (lo < end) {
            if (out >= cap)
                return ~0u;
            s[out].base = lo;
            s[out++].bytes = end - lo;
        }
    }
    for (unsigned k = n; k < out; k++)
        s[k - n] = s[k];
    boot_span_sort(s, out - n);
    return out - n;
}

/* Called with each span a choice offers, in order; 1 takes it. */
typedef int (*boot_span_try)(void *ctx, struct boot_span want);

/* Where `bytes` goes clear of `keep` in the `n` rooms (in order, adjacent ones
 * one run): below 4 GiB first, where every storage controller can write, then
 * above it unless `low_only`; in each run the highest start. Every choice is
 * offered to `try_it` (none: the first is taken). The start taken, or 0. */
static inline unsigned long long
boot_span_choose(const struct boot_span *rooms, unsigned n, unsigned long long bytes,
                 const struct boot_span *keep, unsigned nkeep, int low_only,
                 boot_span_try try_it, void *ctx)
{
    for (int above = 0; above < (low_only ? 1 : 2); above++) {
        for (unsigned i = 0; i < n;) {
            struct boot_span room = boot_span_run(rooms, n, &i);
            struct boot_span want = { 0, bytes };

            if (above && boot_span_end(room.base, room.bytes) <= BOOT_SPAN_4G)
                continue;
            if (!above) {
                if (room.base >= BOOT_SPAN_4G)
                    continue;
                if (room.bytes > BOOT_SPAN_4G - room.base)
                    room.bytes = BOOT_SPAN_4G - room.base;
            }
            want.base = boot_span_pick(room, bytes, keep, nkeep);
            if (want.base == 0 || (above && want.base + bytes <= BOOT_SPAN_4G))
                continue;               /* none, or the first pass offered it */
            if (!try_it || try_it(ctx, want))
                return want.base;
        }
    }
    return 0;
}

#endif /* BOOT_FREE_SPAN_H */
