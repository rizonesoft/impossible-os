/* ============================================================================
 * nt_rtlenv.c -- ntdll Rtl environment layer (UTF-16 %VAR% expansion)
 *
 * See include/kernel/nt/nt_rtlenv.h for the contract. Arch-neutral: no gdt/idt/
 * msr/cpuid includes. Stateless apart from a single per-call allocation on the
 * NULL-Environment path; no shared mutable state, so no locking is required
 * here (env_build_block_utf16 does its own snapshot under the env mutex).
 *
 * Four invariants keep this safe and consistent with the UTF-8 env layer:
 *  - every block scan is bounded by an EXTENT the caller guarantees is readable
 *    (rtl_env_expand_block), so a stripped terminator fails validation instead
 *    of reading past the allocation; RTL_ENV_BLOCK_MAX_WCHARS is a second
 *    ceiling, not the primary bound. The public ntdll entry cannot express an
 *    extent, so it serves only the NULL form and refuses the rest;
 *  - lookup work is BUDGETED per pass (RTL_ENV_EXPAND_WORK_MAX), so the
 *    O(references * block) product cannot burn unbounded kernel time;
 *  - a NULL Environment is honored via a synthesized current-process block (from
 *    the authoritative UTF-8 environ), not by rejecting the documented ABI form;
 *  - name matching folds ASCII only, matching the UTF-8 storage comparator, so
 *    both expansion paths resolve the same case-insensitive names identically.
 * ============================================================================ */

#include "kernel/nt/nt_rtlenv.h"
#include "kernel/cpu_security.h"   /* __kstack_read_u64 / __kread_u8 / SMAP */
#include "kernel/env.h"
#include "kernel/except.h"         /* KI_EXCEPTION_FRAME / KI_TRY / KI_EXCEPT */
#include "kernel/mm/heap.h"        /* kmalloc / kfree (<= 4 KiB per-call lookup cache) */
#include "kernel/nt/nls_cp.h"      /* nls_cp_utf16_to_utf8 / nls_cp_utf8_to_utf16 */
#include "kernel/nt/zw.h"          /* try_copy_from_user / MM_USER_PROBE_ADDRESS */
#include "kernel/sched/task.h"     /* task_current() */
#include "kernel/types.h"
#include "libc/string.h"           /* memcpy / memset */

/* UTF-16 code units for the ASCII characters we branch on. */
#define RTL_ENV_WPCT   ((uint16_t)'%')
#define RTL_ENV_WEQ    ((uint16_t)'=')

/* Saturation ceiling for the expansion output counter (see rtl_env_expand_pass).
 * A count that reaches this is NOT a length -- the public entry rejects it rather
 * than narrowing a wrapped value into a caller's required-size field. */
#define RTL_ENV_COUNT_SAT   0xFFFFFFFFFFFFFFFFull

/* Saturating +1. Every output-length increment goes through this so the counter
 * can never wrap silently, whatever the block cap is raised to later. */
/* Saturating +n for O(1) pass-1 length accounting (never loops over vlen). */
static uint64_t rtl_env_count_add(uint64_t out, uint64_t add)
{
    if (add >= RTL_ENV_COUNT_SAT - out)
        return RTL_ENV_COUNT_SAT;
    return out + add;
}

static uint64_t rtl_env_count_inc(uint64_t out)
{
    return (out == RTL_ENV_COUNT_SAT) ? out : out + 1u;
}

/* The Rtl expansion path scans a supplied block up to RTL_ENV_BLOCK_MAX_WCHARS,
 * so every block env_create_block can produce must fit inside that bound or a
 * created block could be un-expandable. Only `<=` is required (equality is not):
 * pinning it here catches a future raise of the create cap past the scan cap at
 * COMPILE time rather than as a runtime STATUS_INVALID_PARAMETER (TODO-22 s19). */
_Static_assert(ENV_CREATE_BLOCK_MAX_WCHARS <= RTL_ENV_BLOCK_MAX_WCHARS,
               "a created env block must be consumable by the Rtl expansion scan");

/* THE invariant the s19 cap raise exists to establish: every environ the storage
 * layer accepts must be expandable through the NULL-Environment form. env_set
 * caps env_block_bytes_locked() (environ_bytes + 1) at ENV_BLOCK_MAX, and
 * env_build_block_utf16 builds total = 1 + environ_bytes WCHARs, so the widest
 * legal environ (all-ASCII, one UTF-8 byte -> one WCHAR) needs exactly
 * ENV_BLOCK_MAX WCHARs of scan bound. This holds today with ZERO margin
 * (1 Mi >= 1 Mi); without this assert, raising ENV_BLOCK_MAX by one byte or
 * lowering the scan cap would silently start refusing a legal environ with
 * STATUS_INVALID_PARAMETER, build green and tests green (TODO-22 s19). */
_Static_assert(RTL_ENV_BLOCK_MAX_WCHARS >= ENV_BLOCK_MAX,
               "the Rtl scan bound must cover every environ the store accepts");

/* A representable result must leave room for the WCHAR NUL inside a USHORT byte
 * count. Written as a division so the bound cannot itself wrap: the product form
 * ((n + 1) * 2 <= 0xFFFF) evaluates in 32-bit unsigned and would PASS for a
 * future n >= 0x7FFFFFFF by wrapping the product to 0. */
_Static_assert(RTL_ENV_MAX_RESULT_WCHARS <= (0xFFFFu / 2u) - 1u,
               "RTL_ENV_MAX_RESULT_WCHARS must leave room for the NUL in a USHORT");

/* The work budget must afford at least ONE full-block miss, or a single
 * legitimate `%NAME%` against a maximum-size block would be refused outright and
 * the budget would be rejecting correct programs rather than pathological ones.
 * This is the floor the RTL_ENV_EXPAND_WORK_MAX rationale rests on; pinning it
 * here catches a future cap raise (or budget trim) that inverts the relationship
 * at COMPILE time instead of as a mystery STATUS_INSUFFICIENT_RESOURCES
 * (TODO-22 s20). */
_Static_assert(RTL_ENV_EXPAND_WORK_MAX >= RTL_ENV_BLOCK_MAX_WCHARS,
               "the expansion work budget must afford at least one full-block miss");

/* The counted source ceiling must (1) be exactly representable as the uint32 the
 * inner pass indexes with, so the post-check narrowing cannot truncate, and (2)
 * admit every UNICODE_STRING (`_U`) source, whose Length is a USHORT byte count
 * (<= 32767 WCHARs). Delegating the _U forms down to the counted engine must not
 * start refusing a source the _U ABI used to accept (TODO-22 s25). */
_Static_assert(RTL_ENV_SOURCE_MAX_WCHARS <= 0xFFFFFFFFu,
               "counted source ceiling must narrow to the uint32 pass index exactly");
_Static_assert(RTL_ENV_SOURCE_MAX_WCHARS >= 0xFFFFu / 2u,
               "counted source ceiling must admit every USHORT-bounded _U source");

/* Per-PASS lookup-work accounting. `left` is the remaining budget, `used` the
 * consumed total (compared between the two passes to detect concurrent input
 * mutation), and `exhausted` a sticky flag meaning the pass is INVALID and its
 * output must not be published. Stack-local per call: no shared mutable state,
 * so the file stays lock-free and SMP-safe by construction. */
struct rtl_env_work {
    uint64_t left;
    uint64_t used;
    int      exhausted;
};

/* Charge `cost` WCHAR inspections against the budget. Returns 0 -- and marks the
 * pass exhausted -- when the charge does not FIT, in which case the lookup that
 * incurred it must be abandoned rather than accepted.
 *
 * Refusing the charge before it lands is what makes the ceiling real. Clamping a
 * too-large charge to zero instead would let the lookup that overshot still
 * return its answer, and if it were the LAST lookup of the pass nothing would
 * ever observe the drained balance -- the pass would succeed having spent up to
 * a full extra block scan beyond the ceiling. Checking here, at the point the
 * cost is known, means no path can complete work it could not afford. */
static int rtl_env_work_charge(struct rtl_env_work *w, uint32_t cost)
{
    if ((uint64_t)cost > w->left) {
        w->exhausted = 1;
        return 0;
    }
    w->left -= (uint64_t)cost;
    w->used += (uint64_t)cost;
    return 1;
}

/* ASCII lower-case fold (A-Z only), matching env.c's env_lc storage comparator.
 * Latin-1 / Unicode folding is deliberately NOT applied so the UTF-16 path and
 * the UTF-8 env_get path resolve the same names identically. */
static uint16_t rtl_env_ascii_lc(uint16_t c)
{
    return (c >= (uint16_t)'A' && c <= (uint16_t)'Z') ? (uint16_t)(c + 0x20u) : c;
}

/* Case-insensitive (ASCII) compare of two WCHAR runs of length `n`. */
static int rtl_env_name_ci_eq(const uint16_t *a, const uint16_t *b, uint32_t n)
{
    uint32_t i;
    for (i = 0; i < n; i++)
        if (rtl_env_ascii_lc(a[i]) != rtl_env_ascii_lc(b[i]))
            return 0;
    return 1;
}

/* Validate a double-NUL-terminated block lying entirely within `extent` WCHARs
 * of readable memory, and report BOTH bounds the rest of the file needs:
 *
 *   *out_bound  the terminator INDEX -- the bound the lookup walks;
 *   *out_extent the VERIFIED consumed length in WCHARs (through the terminating
 *               NUL), used for the Destination-overlap matrix.
 *
 * Returns 1 when the block is well-formed within min(extent, cap), else 0.
 *
 * `extent` is the caller's GUARANTEE of readable WCHARs at `block`, so the scan
 * is bounded by it and can never read past the allocation -- a block whose
 * terminator lies outside the extent is malformed, not an excuse to keep
 * scanning. Without an extent the scan trusted the caller's terminator and could
 * run RTL_ENV_BLOCK_MAX_WCHARS (2 MiB) past a short allocation (TODO-22 s20).
 *
 * The empty block is the two-WCHAR "\0\0" form, and both NULs are VERIFIED here
 * rather than assumed: returning only the terminator index forces the caller to
 * reconstruct the extent as `(bound == 0) ? 2 : bound + 1`, which silently
 * promotes a malformed one-WCHAR "\0" allocation into a two-WCHAR range.
 * Deriving both numbers in one place removes that reconstruction entirely. */
static int rtl_env_block_validate(const uint16_t *block, uint32_t extent,
                                  uint32_t *out_bound, uint32_t *out_extent)
{
    uint32_t cap = (extent < RTL_ENV_BLOCK_MAX_WCHARS) ? extent
                                                       : RTL_ENV_BLOCK_MAX_WCHARS;
    uint32_t p = 0;

    /* The smallest legal block is "\0\0"; a 0- or 1-WCHAR extent cannot hold one. */
    if (!block || extent < 2u)
        return 0;

    while (p < cap) {
        if (block[p] == 0) {
            /* Terminating empty entry. An EMPTY block (p == 0) must be a genuine
             * double NUL, and every block spans through this NUL. */
            if (p == 0u) {
                if (block[1] != 0)
                    return 0;
                *out_bound = 0u;
                *out_extent = 2u;
                return 1;
            }
            *out_bound = p;
            *out_extent = p + 1u;
            return 1;
        }
        while (p < cap && block[p] != 0)  /* skip this entry's content */
            p++;
        if (p < cap)
            p++;                          /* skip this entry's NUL */
    }
    return 0;                             /* no terminator within the extent */
}

/* Look up `name` (namelen WCHARs) in `block` (bounded by block_wchars). On a
 * case-insensitive ASCII match sets out_val + out_vlen to the value run and
 * returns 1; returns 0 when absent.
 *
 * `w` carries the remaining WCHAR-inspection budget. A MISS walks the whole
 * block, so that product is the expensive term the budget exists to bound; when
 * it runs out `w->exhausted` is set and the caller ABORTS the pass rather than
 * accepting the truncated lookup as a miss (which would silently expand
 * `%NAME%` to the wrong text). See RTL_ENV_EXPAND_WORK_MAX. */
static int rtl_env_block_lookup(const uint16_t *block, uint32_t block_wchars,
                                const uint16_t *name, uint32_t namelen,
                                const uint16_t **out_val, uint32_t *out_vlen,
                                struct rtl_env_work *w)
{
    uint32_t p = 0;
    while (p < block_wchars && block[p] != 0) {
        uint32_t start = p;
        uint32_t eq;
        uint32_t cost;

        /* Cheap early-out: a drained balance cannot afford even a 1-WCHAR entry,
         * so refuse without scanning this one. rtl_env_work_charge below is the
         * authoritative gate -- this only avoids the wasted scan. A lookup that
         * finishes with exactly 0 left is a real miss, not a refusal, which is
         * why the caller tests the sticky flag and never `left == 0`. */
        if (w->left == 0u) {
            w->exhausted = 1;
            return 0;
        }

        /* A hidden "=X:" drive variable's name BEGINS with '=' (entry
         * "=C:=value"), so that leading '=' is part of the NAME and the
         * separator is the NEXT one. Start the scan one WCHAR in for such an
         * entry; for an ordinary "KEY=VALUE" entry this is the plain first-'='
         * offset. Mirrors the UTF-8 storage comparator (env.c env_entry_keylen)
         * so `%=C:%` resolves identically on both expansion paths -- before this,
         * an "=C:=..." entry split at index 0 and yielded an empty key that no
         * reference could ever name (TODO-22 s19). */
        eq = (block[start] == RTL_ENV_WEQ) ? start + 1u : start;
        while (eq < block_wchars && block[eq] != 0 && block[eq] != RTL_ENV_WEQ)
            eq++;
        if (eq < block_wchars && block[eq] == RTL_ENV_WEQ) {
            uint32_t keylen = eq - start;
            if (keylen == namelen &&
                rtl_env_name_ci_eq(&block[start], name, namelen)) {
                uint32_t vstart = eq + 1;
                uint32_t vend = vstart;
                while (vend < block_wchars && block[vend] != 0)
                    vend++;
                /* Charge the hit (name scan + value scan) BEFORE accepting it: a
                 * hit returns immediately, so an unaffordable one would otherwise
                 * leave the pass with no later check to notice. */
                cost = vend - start;
                if (!rtl_env_work_charge(w, cost))
                    return 0;
                *out_val = &block[vstart];
                *out_vlen = vend - vstart;
                return 1;
            }
        }
        /* Advance to the next entry (past this entry's NUL). */
        while (p < block_wchars && block[p] != 0)
            p++;
        if (p < block_wchars)
            p++;
        /* Charge every WCHAR this entry cost to inspect. The LAST entry of a miss
         * exits the loop below, so an unaffordable charge has to be caught here
         * too, not on a next iteration that never runs. */
        cost = p - start;
        if (!rtl_env_work_charge(w, cost))
            return 0;
    }
    return 0;
}

/* One expansion pass over `src` (src_wchars). When `dst` is NULL this only
 * counts; otherwise it writes at most `dst_cap` WCHARs. Returns the number of
 * output WCHARs excluding the NUL (the full count even if a write is clamped).
 * The two passes agree over immutable, kernel-resident, NON-overlapping inputs;
 * the `dst_cap` clamp is a defensive belt so that even if a caller aliases the
 * destination with Source/Environment (which the public entry also rejects),
 * pass 2 can never write past the length pass 1 counted -- no buffer overrun.
 *
 * The count is a SATURATING uint64: every increment stops at RTL_ENV_COUNT_SAT
 * instead of wrapping. Worst case is far past any representable result -- a
 * 32767-WCHAR Source holds at most 10922 `%V%` references (3 WCHARs each), each
 * expanding to a value up to RTL_ENV_BLOCK_MAX_WCHARS (1 Mi) -> ~1.1e10 WCHARs
 * -- so a uint32 count WOULD wrap at 2^32 and hand the caller a small "required"
 * length for a huge result. (The old 64 KiWCHAR cap topped out near 7.2e8, under
 * 2^32: the raise is what makes the wider count load-bearing.) uint64 cannot wrap
 * at these magnitudes; the saturation is belt-and-braces so the invariant
 * survives any future cap raise, and the public entry rejects a saturated count
 * outright (TODO-22 s19). */
/* Bounded per-call lookup cache (<= 4 KiB kmalloc, 0 PMM) shared across pass 1
 * and pass 2 of rtl_env_expand_counted(). Cuts repeated `%NAME%` misses from
 * O(refs * block) to O(unique_misses * block) while still charging unique cold
 * scans against RTL_ENV_EXPAND_WORK_MAX. */
#define RTL_ENV_CACHE_SLOTS  128u
#define RTL_ENV_CACHE_MASK   (RTL_ENV_CACHE_SLOTS - 1u)
#define RTL_ENV_CACHE_PROBES 4u

enum rtl_env_cache_state {
    RTL_ENV_CACHE_EMPTY = 0,
    RTL_ENV_CACHE_MISS  = 1,
    RTL_ENV_CACHE_HIT   = 2
};

struct rtl_env_cache_entry {
    uint32_t hash;
    uint32_t name_off;
    uint32_t name_len;
    uint32_t val_off;
    uint32_t val_len;
    uint8_t  state;
    uint8_t  _pad[3];
};

_Static_assert(sizeof(struct rtl_env_cache_entry) * RTL_ENV_CACHE_SLOTS <= 4096u,
               "rtl_env lookup cache must stay <= 4 KiB (kmalloc only, no PMM)");

static uint32_t rtl_env_hash_name_ci(const uint16_t *name, uint32_t namelen)
{
    uint32_t h = 2166136261u;
    uint32_t i;
    for (i = 0u; i < namelen; i++) {
        uint16_t c = rtl_env_ascii_lc(name[i]);
        h ^= (uint32_t)(c & 0xFFu);
        h *= 16777619u;
        h ^= (uint32_t)(c >> 8u);
        h *= 16777619u;
    }
    return h;
}

static int rtl_env_cached_lookup(const uint16_t *block, uint32_t block_wchars,
                                 const uint16_t *src, uint32_t name_off,
                                 uint32_t namelen,
                                 struct rtl_env_cache_entry *cache,
                                 const uint16_t **out_val, uint32_t *out_len,
                                 struct rtl_env_work *w)
{
    if (!cache) {
        return rtl_env_block_lookup(block, block_wchars, &src[name_off],
                                    namelen, out_val, out_len, w);
    }

    uint32_t h = rtl_env_hash_name_ci(&src[name_off], namelen);
    uint32_t base = h & RTL_ENV_CACHE_MASK;
    uint32_t p;
    uint32_t insert_slot = base;
    int found_empty = 0;

    for (p = 0u; p < RTL_ENV_CACHE_PROBES; p++) {
        uint32_t idx = (base + p) & RTL_ENV_CACHE_MASK;
        struct rtl_env_cache_entry *e = &cache[idx];
        if (e->state == RTL_ENV_CACHE_EMPTY) {
            if (!found_empty) {
                insert_slot = idx;
                found_empty = 1;
            }
            break;
        }
        if (e->hash == h && e->name_len == namelen &&
            rtl_env_name_ci_eq(&src[e->name_off], &src[name_off], namelen)) {
            /* Cached hit: charge expanded value volume against the work budget
             * so repeated hits on large values cannot bypass the synchronous
             * write bound. Cached misses charge 0, preserving the O(1)
             * repeated-miss optimization. */
            if (e->state == RTL_ENV_CACHE_HIT) {
                uint64_t vcost = (uint64_t)e->val_len;
                if (vcost > w->left) {
                    w->used += w->left;
                    w->left = 0u;
                    w->exhausted = 1;
                    return 0;
                }
                w->left -= vcost;
                w->used += vcost;
                *out_val = block + e->val_off;
                *out_len = e->val_len;
                return 1;
            }
            return 0;
        }
    }

    const uint16_t *val = NULL;
    uint32_t vlen = 0u;
    int hit = rtl_env_block_lookup(block, block_wchars, &src[name_off],
                                   namelen, &val, &vlen, w);
    if (!w->exhausted) {
        struct rtl_env_cache_entry *slot = &cache[insert_slot];
        slot->hash = h;
        slot->name_off = name_off;
        slot->name_len = namelen;
        if (hit && val >= block) {
            slot->val_off = (uint32_t)(val - block);
            slot->val_len = vlen;
            slot->state = (uint8_t)RTL_ENV_CACHE_HIT;
        } else {
            slot->val_off = 0u;
            slot->val_len = 0u;
            slot->state = (uint8_t)RTL_ENV_CACHE_MISS;
        }
    }
    if (hit) {
        *out_val = val;
        *out_len = vlen;
    }
    return hit;
}

static uint64_t rtl_env_expand_pass(const uint16_t *block, uint32_t block_wchars,
                                    const uint16_t *src, uint32_t src_wchars,
                                    uint16_t *dst, uint64_t dst_cap,
                                    struct rtl_env_cache_entry *cache,
                                    struct rtl_env_work *w)
{
    uint32_t i = 0;
    uint64_t out = 0;
    while (i < src_wchars) {
        /* A budget-exhausted lookup produced no usable answer, so the rest of
         * this pass would be built on it. Stop immediately; the caller turns the
         * sticky flag into STATUS_INSUFFICIENT_RESOURCES and publishes nothing. */
        if (w->exhausted)
            break;
        uint16_t c = src[i];
        if (c != RTL_ENV_WPCT) {
            if (dst && out < dst_cap)
                dst[out] = c;
            out = rtl_env_count_inc(out);
            i++;
            continue;
        }
        /* `%` begins a reference. Win32/ntdll ExpandEnvironmentStrings does NOT
         * treat `%%` as an escape: an empty name (`%%`) is an unresolved variable
         * and both percent signs are preserved verbatim, falling out of the
         * empty-name -> literal branch below. (cmd.exe's `%%` -> `%` batch escape
         * is a distinct shell mode, not this Rtl primitive.) */
        {
            uint32_t j = i + 1u;
            while (j < src_wchars && src[j] != RTL_ENV_WPCT)
                j++;
            if (j >= src_wchars) {
                /* No closing '%': copy the remainder verbatim and stop. */
                while (i < src_wchars) {
                    if (dst && out < dst_cap)
                        dst[out] = src[i];
                    out = rtl_env_count_inc(out);
                    i++;
                }
                break;
            }
            {
                uint32_t namelen = j - (i + 1u);
                const uint16_t *val = NULL;
                uint32_t vlen = 0;
                /* Same name-length limit as env_expand (env.c): a reference whose
                 * name exceeds ENV_NAME_MAX cannot name a storable variable, so it
                 * is left literal rather than looked up -- keeps the UTF-8 and
                 * UTF-16 expansion paths consistent (ENV_NAME_MAX counted in WCHARs
                 * here vs UTF-8 bytes there; env names are ASCII, so they agree). */
                if (namelen >= 1u && namelen <= ENV_NAME_MAX &&
                    rtl_env_cached_lookup(block, block_wchars, src, i + 1u,
                                          namelen, cache, &val, &vlen, w)) {
                    if (dst && out < dst_cap && vlen > 0u) {
                        uint64_t avail = dst_cap - out;
                        uint64_t take = ((uint64_t)vlen < avail) ? (uint64_t)vlen : avail;
                        memcpy(dst + out, val, take * 2u);
                    }
                    out = rtl_env_count_add(out, (uint64_t)vlen);
                } else {
                    /* Unknown or empty name: copy the literal `%NAME%`. */
                    uint32_t lit_len = (j - i) + 1u;
                    if (dst && out < dst_cap) {
                        uint64_t avail = dst_cap - out;
                        uint64_t take = ((uint64_t)lit_len < avail) ? (uint64_t)lit_len : avail;
                        memcpy(dst + out, &src[i], take * 2u);
                    }
                    out = rtl_env_count_add(out, (uint64_t)lit_len);
                }
                i = j + 1u;
            }
        }
    }
    return out;
}

/* True if the byte ranges [a, a+alen) and [b, b+blen) overlap. Empty or NULL
 * ranges never overlap. Used to reject an aliased Destination (defined behavior;
 * the pass clamp already guarantees memory safety regardless).
 *
 * Lengths are `size_t`: the counted SIZE_T forms (TODO-22 s25) can present a
 * WCHAR count whose BYTE length exceeds 4 GiB, which a uint32 parameter would
 * TRUNCATE, letting a genuinely aliased range slip past detection. Widening the
 * type removes the truncation but not the endpoint hazard: a base near
 * UINTPTR_MAX plus even a small length wraps `a0 + alen`, so `a0 < b1 && b0 < a1`
 * could read false for an overlapping pair. A range whose end wraps is malformed
 * regardless, so treat it as OVERLAPPING (return 1) -- the only caller rejects on
 * overlap, so a wrapped range is refused rather than trusted, matching how
 * ProbeForRead treats base+len overflow. */
static int rtl_env_ranges_overlap(const void *a, size_t alen,
                                  const void *b, size_t blen)
{
    uintptr_t a0, a1, b0, b1;
    if (!a || !b || alen == 0u || blen == 0u)
        return 0;
    a0 = (uintptr_t)a;
    b0 = (uintptr_t)b;
    /* Reject (as overlapping) any range whose end address wraps the pointer
     * width; the endpoint arithmetic below is only meaningful when it does not. */
    if (alen > (uintptr_t)(~(uintptr_t)0) - a0 ||
        blen > (uintptr_t)(~(uintptr_t)0) - b0)
        return 1;
    a1 = a0 + (uintptr_t)alen;
    b1 = b0 + (uintptr_t)blen;
    return a0 < b1 && b0 < a1;
}

/* Canonical UNICODE_STRING validity for a kernel-resident counted string: even
 * byte Length, Length within MaximumLength, backing Buffer for a non-empty
 * string. Mirrors nt_rtlstr's rtl_us_valid (callers already probed user memory). */
static int rtl_env_us_valid(const UNICODE_STRING *us)
{
    if (!us)
        return 0;
    if (us->Length & 1u)
        return 0;
    if (us->Length > us->MaximumLength)
        return 0;
    if (us->Length != 0u && !us->Buffer)
        return 0;
    return 1;
}

/* The SIZE_T-safe counted expansion engine. Takes the block's bound + extent
 * ALREADY established (either verified by rtl_env_block_validate for a caller-
 * supplied block, or known by construction for a builder-produced one), a RAW
 * (ptr + WCHAR count) Source and Destination rather than a UNICODE_STRING, and
 * the work `budget` to spend per pass. All lengths are WCHAR counts.
 *
 * This is the primitive both ABIs sit on: the counted RtlExpandEnvironmentStrings
 * calls it directly, and the UNICODE_STRING rtl_env_expand_core wraps it (adding
 * the descriptor-overlap checks and the USHORT result ceiling its ABI needs).
 * Keeping the engine free of any UNICODE_STRING ceiling is what lets the SIZE_T
 * form report a result larger than a USHORT can hold; the wrapper re-imposes the
 * ceiling for its own callers (TODO-22 s25).
 *
 * `*ret_wchars` is the required buffer size in WCHARs INCLUDING the terminating
 * NUL, set on BOTH success and STATUS_BUFFER_TOO_SMALL; it is 0 on every other
 * status. On success `dst` holds `*ret_wchars - 1` content WCHARs plus a NUL. */
/* Fault-recoverable copy-in that respects the caller's previous mode and
 * address domain:
 *  - UserMode: always enforces ProbeForRead (< MM_USER_PROBE_ADDRESS) + SMAP
 *    STAC/CLAC + exception-table recovery via try_copy_from_user().
 *  - KernelMode: rejects NULL, address wrap, and non-canonical addresses
 *    (preventing #GP); addresses below MM_USER_PROBE_ADDRESS use
 *    try_copy_from_user() (preserving SMAP STAC/CLAC and demand-paging
 *    recovery), while all kernel-domain addresses >= MM_USER_PROBE_ADDRESS
 *    read through the RIP-keyed guarded kernel-read primitives
 *    (__kstack_read_u64 / __kread_u8, wired in vmm.c for read faults at any
 *    kernel VA while keeping destination write faults terminal). This closes
 *    the check-then-copy TOCTOU and handles frame-0 aliases cleanly. */
static int rtl_env_addr_canonical(uintptr_t a)
{
    uint64_t hi = (uint64_t)a >> 47;
    return (hi == 0u || hi == 0x1FFFFULL);
}

static NTSTATUS rtl_env_safe_copy_in(void *dst, const void *src, uint64_t n)
{
    uintptr_t sa;
    uintptr_t last;
    uint8_t *d;
    const uint8_t *s;
    uint64_t rem;

    if (n == 0u)
        return STATUS_SUCCESS;
    if (!dst || !src)
        return STATUS_ACCESS_VIOLATION;

    if (ssdt_previous_mode() == SSDT_USER_MODE)
        return try_copy_from_user(dst, src, n);

    sa = (uintptr_t)src;
    if (n > (uint64_t)((~(uintptr_t)0) - sa))
        return STATUS_ACCESS_VIOLATION;
    last = sa + (uintptr_t)(n - 1u);
    if (!rtl_env_addr_canonical(sa) || !rtl_env_addr_canonical(last))
        return STATUS_ACCESS_VIOLATION;

    if (sa < (uintptr_t)MM_USER_PROBE_ADDRESS) {
        uint64_t user_part = (uint64_t)((uintptr_t)MM_USER_PROBE_ADDRESS - sa);
        if (n <= user_part)
            return try_copy_from_user(dst, src, n);
        /* KernelMode span crossing MM_USER_PROBE_ADDRESS: copy the below-probe
         * prefix via try_copy_from_user (SMAP + user fault recovery) and fall
         * through to the RIP-keyed guarded kernel-read loop for the suffix. */
        if (try_copy_from_user(dst, src, user_part) != STATUS_SUCCESS)
            return STATUS_ACCESS_VIOLATION;
        dst = (uint8_t *)dst + user_part;
        src = (const uint8_t *)src + user_part;
        n -= user_part;
    }

    d = (uint8_t *)dst;
    s = (const uint8_t *)src;
    rem = n;
    while (rem >= 8u) {
        uint64_t q = 0u;
        if (__kstack_read_u64(&q, s) != 0)
            return STATUS_ACCESS_VIOLATION;
        memcpy(d, &q, 8u);
        d += 8u;
        s += 8u;
        rem -= 8u;
    }
    while (rem > 0u) {
        uint8_t b = 0u;
        if (__kread_u8(&b, s) != 0)
            return STATUS_ACCESS_VIOLATION;
        *d++ = b;
        s++;
        rem--;
    }
    return STATUS_SUCCESS;
}

/* Probe + copy a non-NULL Environment block into a private terminated kernel
 * snapshot with verified extent.
 *   1. Owned blocks (env_create_block / env_create_empty_block / RtlCreateEnvironment)
 *      are pinned via env_block_acquire() so concurrent env_destroy_block()
 *      defers reclamation until the copy completes.
 *   2. Unregistered blocks are scanned in page-bounded chunks via fault-
 *      recoverable try_copy_from_user() (below MM_USER_PROBE_ADDRESS) up to
 *      RTL_ENV_BLOCK_MAX_WCHARS until a valid double-NUL terminator is found,
 *      returning STATUS_ACCESS_VIOLATION on fault or STATUS_INVALID_PARAMETER
 *      if unterminated/over-cap.
 * Free `*out_snap` with `env_buf_free(*out_snap, *out_snap_cap_wchars * 2u)`. */
static NTSTATUS rtl_env_snapshot_foreign_block(const void *env,
                                               uint16_t **out_snap,
                                               uint32_t *out_snap_cap_wchars,
                                               uint32_t *out_bound,
                                               uint32_t *out_extent)
{
    uint32_t owned_wchars = 0u;

    if (!env || !out_snap || !out_snap_cap_wchars || !out_bound || !out_extent)
        return STATUS_INVALID_PARAMETER;
    *out_snap = NULL;
    *out_snap_cap_wchars = 0u;
    *out_bound = 0u;
    *out_extent = 0u;

    /* Path 1: ownership-registry check.
     *  - ENV_OK: caller owns this live block -> pin, snapshot, release.
     *  - ENV_ERR_INVAL: address IS a registered block owned by another task or
     *    already retired -> refuse immediately (STATUS_ACCESS_VIOLATION), NEVER
     *    falling through to the foreign-block scan.
     *  - ENV_ERR_NOTFOUND: genuinely absent from registry -> foreign scan. */
    {
        int arc = env_block_acquire(env, &owned_wchars);
        if (arc == ENV_OK) {
            uint16_t *snap = (uint16_t *)env_buf_alloc(owned_wchars * 2u);
            if (!snap) {
                env_block_release(env);
                return STATUS_NO_MEMORY;
            }
            memcpy(snap, env, (uint64_t)owned_wchars * 2u);
            env_block_release(env);
            if (!rtl_env_block_validate(snap, owned_wchars, out_bound, out_extent)) {
                env_buf_free(snap, owned_wchars * 2u);
                return STATUS_INVALID_PARAMETER;
            }
            *out_snap = snap;
            *out_snap_cap_wchars = owned_wchars;
            return STATUS_SUCCESS;
        }
        if (arc != ENV_ERR_NOTFOUND)
            return STATUS_ACCESS_VIOLATION;
    }

    /* Path 2: unregistered foreign block -- page-bounded probe+copy. */
    if (((uintptr_t)env & 1u) != 0u)
        return STATUS_DATATYPE_MISALIGNMENT;

    uint32_t cap_w = 256u;
    uint16_t *snap = (uint16_t *)env_buf_alloc(cap_w * 2u);
    if (!snap)
        return STATUS_NO_MEMORY;

    uint16_t chunk[256];
    uint32_t total_w = 0u;
    int prev_nul = 0;
    int terminated = 0;
    uint64_t cached_gen = 0u;
    size_t cached_safe_rem = 0u;
    int have_safe_bound = 0;

    while (total_w < RTL_ENV_BLOCK_MAX_WCHARS && !terminated) {
        uintptr_t base = (uintptr_t)env;
        uintptr_t off_bytes = (uintptr_t)total_w * 2u;
        if (off_bytes > (uintptr_t)(~(uintptr_t)0) - base) {
            env_buf_free(snap, cap_w * 2u);
            return STATUS_ACCESS_VIOLATION;
        }
        uintptr_t cur = base + off_bytes;
        uint32_t page_rem_w = (uint32_t)((4096u - (cur & 4095u)) / 2u);
        uint32_t cap_rem_w = RTL_ENV_BLOCK_MAX_WCHARS - total_w;
        uint32_t take_w = page_rem_w;
        if (take_w > 256u)
            take_w = 256u;
        if (take_w > cap_rem_w)
            take_w = cap_rem_w;

        /* Seqlock-style copy over the ownership registry: compute the safe
         * prefix ONCE over the entire remaining scan range and reuse that
         * bound across page-bounded chunks while s_env_blk_reg_gen is stable
         * (O(1) registry scans for an uncontended 2 MiB foreign block). If
         * s_env_blk_reg_gen changes during any chunk copy, discard the chunk,
         * invalidate the cached bound, and retry with a fresh prefix. */
        int chunk_ok = 0;
        int gen_retry;
        for (gen_retry = 0; gen_retry < 8; gen_retry++) {
            if (!have_safe_bound) {
                cached_safe_rem = env_block_safe_foreign_prefix(
                    (const void *)cur, (size_t)cap_rem_w * 2u, &cached_gen);
                have_safe_bound = 1;
            }
            if (cached_safe_rem < 2u) {
                env_buf_free(snap, cap_w * 2u);
                return STATUS_ACCESS_VIOLATION;
            }
            uint32_t try_w = take_w;
            if ((size_t)try_w * 2u > cached_safe_rem)
                try_w = (uint32_t)(cached_safe_rem / 2u);
            NTSTATUS cst = try_copy_from_user(chunk, (const void *)cur,
                                              (uint64_t)try_w * 2u);
            if (cst != STATUS_SUCCESS) {
                env_buf_free(snap, cap_w * 2u);
                return STATUS_ACCESS_VIOLATION;
            }
            if (!env_block_reg_gen_changed(cached_gen)) {
                take_w = try_w;
                cached_safe_rem -= (size_t)take_w * 2u;
                chunk_ok = 1;
                break;
            }
            have_safe_bound = 0;
        }
        if (!chunk_ok) {
            env_buf_free(snap, cap_w * 2u);
            return STATUS_RETRY;
        }

        uint32_t copy_w = take_w;
        uint32_t k;
        for (k = 0u; k < take_w; k++) {
            uint16_t w = chunk[k];
            if (total_w + k == 0u) {
                if (w == 0u)
                    prev_nul = 1;
            } else if (prev_nul) {
                if (w == 0u) {
                    copy_w = k + 1u;
                    terminated = 1;
                    break;
                }
                if (total_w + k == 1u) {
                    /* Leading single NUL followed by non-NUL is malformed. */
                    env_buf_free(snap, cap_w * 2u);
                    return STATUS_INVALID_PARAMETER;
                }
                prev_nul = 0;
            } else if (w == 0u) {
                prev_nul = 1;
            }
        }

        if (total_w + copy_w > cap_w) {
            uint32_t new_cap = cap_w;
            while (new_cap < total_w + copy_w) {
                if (new_cap >= RTL_ENV_BLOCK_MAX_WCHARS / 2u) {
                    new_cap = RTL_ENV_BLOCK_MAX_WCHARS;
                    break;
                }
                new_cap *= 2u;
            }
            uint16_t *grown = (uint16_t *)env_buf_alloc(new_cap * 2u);
            if (!grown) {
                env_buf_free(snap, cap_w * 2u);
                return STATUS_NO_MEMORY;
            }
            memcpy(grown, snap, (uint64_t)total_w * 2u);
            env_buf_free(snap, cap_w * 2u);
            snap = grown;
            cap_w = new_cap;
        }
        memcpy(snap + total_w, chunk, (uint64_t)copy_w * 2u);
        total_w += copy_w;
    }

    if (!terminated || !rtl_env_block_validate(snap, total_w, out_bound, out_extent)) {
        env_buf_free(snap, cap_w * 2u);
        return STATUS_INVALID_PARAMETER;
    }
    *out_snap = snap;
    *out_snap_cap_wchars = cap_w;
    return STATUS_SUCCESS;
}

static NTSTATUS rtl_env_expand_counted(const uint16_t *block, uint32_t block_wchars,
                                       const void *orig_block, uint32_t orig_block_wchars,
                                       const uint16_t *src, uint64_t src_wchars_in,
                                       uint16_t *dst, uint64_t dst_wchars,
                                       uint64_t *ret_wchars, uint64_t budget)
{
    uint32_t src_wchars;              /* narrowed AFTER the source ceiling check */
    uint64_t src_bytes, dst_bytes;
    uint64_t orig_block_bytes;
    uint64_t required;                /* output WCHARs excluding NUL (saturating) */
    uint64_t needed_wchars;           /* required + NUL, wide (avoids wrap) */
    uint64_t pass1_work;              /* lookup work pass 1 consumed */
    struct rtl_env_work work;
    uint16_t stack_src[256];
    uint16_t *src_snap = NULL;
    int src_heap = 0;
    struct rtl_env_cache_entry *cache = NULL;
    NTSTATUS ret_st = STATUS_SUCCESS;

    if (src_wchars_in != 0u && !src)
        return STATUS_INVALID_PARAMETER;
    if (dst_wchars != 0u && !dst)
        return STATUS_INVALID_PARAMETER;

    if (src_wchars_in > (uint64_t)RTL_ENV_SOURCE_MAX_WCHARS)
        return STATUS_INSUFFICIENT_RESOURCES;
    src_wchars = (uint32_t)src_wchars_in;
    src_bytes = (uint64_t)src_wchars * 2u;

    if (dst_wchars > (RTL_ENV_COUNT_SAT / 2u))
        return STATUS_INVALID_PARAMETER;
    dst_bytes = dst_wchars * 2u;
    orig_block_bytes = (uint64_t)orig_block_wchars * 2u;

    /* Check overlap against the ORIGINAL caller ranges (src and orig_block)
     * BEFORE switching reads to private snapshots so caller aliasing is still
     * rejected faithfully. */
    if (rtl_env_ranges_overlap(dst, dst_bytes, src, src_bytes) ||
        rtl_env_ranges_overlap(dst, dst_bytes, orig_block, orig_block_bytes) ||
        (ret_wchars &&
         rtl_env_ranges_overlap(dst, dst_bytes, ret_wchars, sizeof(*ret_wchars))))
        return STATUS_INVALID_PARAMETER;
    if (ret_wchars &&
        (rtl_env_ranges_overlap(ret_wchars, sizeof(*ret_wchars), src, src_bytes) ||
         rtl_env_ranges_overlap(ret_wchars, sizeof(*ret_wchars), orig_block, orig_block_bytes)))
        return STATUS_INVALID_PARAMETER;

    /* Snapshot Source into a private per-call buffer before the two-pass
     * expansion so concurrent Source mutation between pass 1 and pass 2 cannot
     * tear the expansion. */
    if (src_wchars > 0u) {
        if (src_wchars <= 256u) {
            src_snap = stack_src;
        } else {
            src_snap = (uint16_t *)env_buf_alloc(src_wchars * 2u);
            if (!src_snap)
                return STATUS_NO_MEMORY;
            src_heap = 1;
        }
        /* Snapshot Source via fault-recoverable domain-aware copy-in (handles
         * UserMode, HHDM direct-map buffers, kernel image buffers, and unmapped
         * trailing pages cleanly without faulting). */
        if (rtl_env_safe_copy_in(src_snap, src, src_bytes) != STATUS_SUCCESS) {
            if (src_heap)
                env_buf_free(src_snap, src_wchars * 2u);
            return STATUS_ACCESS_VIOLATION;
        }
    }

    /* Bounded <= 4 KiB kmalloc per-call lookup cache (0 PMM). Best-effort: if
     * kmalloc returns NULL, fall back to uncached lookups. */
    size_t cache_bytes = sizeof(struct rtl_env_cache_entry) * RTL_ENV_CACHE_SLOTS;
    if (src_wchars >= 3u) {
        cache = (struct rtl_env_cache_entry *)kmalloc(cache_bytes);
        if (cache)
            memset(cache, 0, cache_bytes);
    }

    /* Pass 1: count the required output length (no write). */
    work.left = budget;
    work.used = 0u;
    work.exhausted = 0;
    required = rtl_env_expand_pass(block, block_wchars, src_snap, src_wchars,
                                   NULL, 0u, cache, &work);
    if (work.exhausted) {
        if (ret_wchars)
            *ret_wchars = 0;
        ret_st = STATUS_INSUFFICIENT_RESOURCES;
        goto cleanup;
    }
    pass1_work = work.used;

    if (required == RTL_ENV_COUNT_SAT) {
        if (ret_wchars)
            *ret_wchars = 0;
        ret_st = STATUS_UNSUCCESSFUL;
        goto cleanup;
    }
    needed_wchars = required + 1u;                    /* include the WCHAR NUL */

    if (ret_wchars)
        *ret_wchars = needed_wchars;

    if (needed_wchars > dst_wchars) {
        ret_st = STATUS_BUFFER_TOO_SMALL;
        goto cleanup;
    }

    if (!dst) {
        ret_st = STATUS_INVALID_PARAMETER;
        goto cleanup;
    }

    /* Pass 2: reset cache to identical empty state so both passes execute the
     * exact same within-pass lookup/eviction sequence and deterministic work
     * even under adversarial hash collisions. */
    {
        uint64_t written;

        if (cache)
            memset(cache, 0, cache_bytes);
        work.left = budget;
        work.used = 0u;
        work.exhausted = 0;
        written = rtl_env_expand_pass(block, block_wchars, src_snap, src_wchars,
                                      dst, required, cache, &work);
        if (work.exhausted || written != required || work.used != pass1_work) {
            if (ret_wchars)
                *ret_wchars = 0;
            ret_st = work.exhausted ? STATUS_INSUFFICIENT_RESOURCES
                                    : STATUS_INVALID_PARAMETER;
            goto cleanup;
        }
    }
    dst[required] = 0;
    ret_st = STATUS_SUCCESS;

cleanup:
    if (cache)
        kfree(cache);
    if (src_heap)
        env_buf_free(src_snap, src_wchars * 2u);
    return ret_st;
}

/* The UNICODE_STRING (`_U`-ABI) adapter over the counted engine. Validates the
 * descriptors, performs the descriptor-overlap rejections the raw engine cannot
 * (its Source/Destination are bare ptr+len), delegates the expansion, then
 * re-imposes the USHORT result ceiling and reports ReturnedLength in BYTES
 * including the NUL -- the convention this ABI's callers (and its tests) expect.
 *
 * Splitting the engine out keeps two costs off the paths that do not owe them: a
 * builder-produced block does not pay a re-scan to re-derive a length its builder
 * already reported, and the budget is a policy INPUT rather than a baked-in
 * constant, so a caller with a tighter tolerance (and the tests, which must reach
 * the fit/overshoot boundary without burning the production ceiling) can supply
 * its own. */
static NTSTATUS rtl_env_expand_core(const uint16_t *block, uint32_t block_wchars,
                                    const void *orig_block, uint32_t orig_block_wchars,
                                    UNICODE_STRING *Source,
                                    UNICODE_STRING *Destination,
                                    uint32_t *ReturnedLength, uint64_t budget)
{
    const uint16_t *src;
    uint16_t *dst_buf;                /* SNAPSHOT of Destination->Buffer */
    uint32_t src_bytes, dst_max;      /* SNAPSHOTs (Source->Length, Dest->MaxLen) */
    uint64_t ret_wchars = 0;          /* engine output: WCHARs incl NUL */
    uint64_t content;                 /* WCHARs excl NUL */
    NTSTATUS status;

    if (!rtl_env_us_valid(Source) || !rtl_env_us_valid(Destination))
        return STATUS_INVALID_PARAMETER;

    src = Source->Buffer;
    src_bytes = Source->Length;
    dst_buf = Destination->Buffer;
    dst_max = Destination->MaximumLength;

    if (rtl_env_ranges_overlap(dst_buf, dst_max, Destination, sizeof(*Destination)) ||
        rtl_env_ranges_overlap(dst_buf, dst_max, Source, sizeof(*Source)) ||
        rtl_env_ranges_overlap(Destination, sizeof(*Destination),
                               orig_block, (uint64_t)orig_block_wchars * 2u) ||
        rtl_env_ranges_overlap(Destination, sizeof(*Destination),
                               src, src_bytes) ||
        rtl_env_ranges_overlap(Destination, sizeof(*Destination),
                               Source, sizeof(*Source)))
        return STATUS_INVALID_PARAMETER;
    if (ReturnedLength &&
        (rtl_env_ranges_overlap(dst_buf, dst_max,
                                ReturnedLength, sizeof(*ReturnedLength)) ||
         rtl_env_ranges_overlap(ReturnedLength, sizeof(*ReturnedLength),
                                src, src_bytes) ||
         rtl_env_ranges_overlap(ReturnedLength, sizeof(*ReturnedLength),
                                orig_block, (uint64_t)orig_block_wchars * 2u) ||
         rtl_env_ranges_overlap(ReturnedLength, sizeof(*ReturnedLength),
                                Source, sizeof(*Source)) ||
         rtl_env_ranges_overlap(ReturnedLength, sizeof(*ReturnedLength),
                                Destination, sizeof(*Destination))))
        return STATUS_INVALID_PARAMETER;

    status = rtl_env_expand_counted(block, block_wchars, orig_block, orig_block_wchars,
                                    src, (uint64_t)(src_bytes / 2u),
                                    dst_buf, (uint64_t)(dst_max / 2u),
                                    &ret_wchars, budget);

    if (status == STATUS_SUCCESS || status == STATUS_BUFFER_TOO_SMALL) {
        content = ret_wchars - 1u;
        if (content > (uint64_t)RTL_ENV_MAX_RESULT_WCHARS) {
            if (ReturnedLength)
                *ReturnedLength = 0;
            return STATUS_UNSUCCESSFUL;
        }
        if (ReturnedLength)
            *ReturnedLength = (uint32_t)(ret_wchars * 2u);
        if (status == STATUS_SUCCESS)
            Destination->Length = (uint16_t)(content * 2u);  /* bytes, excl NUL */
        return status;
    }

    if (ReturnedLength)
        *ReturnedLength = 0;
    return status;
}

NTSTATUS rtl_env_expand_block_budget(const uint16_t *block, uint32_t block_extent,
                                     UNICODE_STRING *Source,
                                     UNICODE_STRING *Destination,
                                     uint32_t *ReturnedLength, uint64_t budget)
{
    uint32_t bound;                   /* lookup bound (terminator index) */
    uint32_t verified_extent;         /* WCHARs the block VERIFIABLY spans */

    if (!rtl_env_block_validate(block, block_extent, &bound, &verified_extent))
        return STATUS_INVALID_PARAMETER;
    return rtl_env_expand_core(block, bound, block, verified_extent, Source, Destination,
                               ReturnedLength, budget);
}

NTSTATUS rtl_env_expand_block(const uint16_t *block, uint32_t block_extent,
                              UNICODE_STRING *Source, UNICODE_STRING *Destination,
                              uint32_t *ReturnedLength)
{
    return rtl_env_expand_block_budget(block, block_extent, Source, Destination,
                                       ReturnedLength, RTL_ENV_EXPAND_WORK_MAX);
}

NTSTATUS RtlExpandEnvironmentStrings_U(void *Environment, UNICODE_STRING *Source,
                                       UNICODE_STRING *Destination,
                                       uint32_t *ReturnedLength)
{
    struct task *cur;
    uint16_t *synth = NULL;
    uint32_t synth_wchars = 0;
    NTSTATUS status;
    int rc;

    if (Environment) {
        uint16_t *snap = NULL;
        uint32_t snap_cap_w = 0, bound = 0, extent = 0;
        status = rtl_env_snapshot_foreign_block(Environment, &snap, &snap_cap_w,
                                                &bound, &extent);
        if (status != STATUS_SUCCESS)
            return status;
        status = rtl_env_expand_core(snap, bound, Environment, extent, Source,
                                     Destination, ReturnedLength,
                                     RTL_ENV_EXPAND_WORK_MAX);
        env_buf_free(snap, snap_cap_w * 2u);
        return status;
    }

    cur = task_current();
    if (!cur)
        return STATUS_INVALID_PARAMETER;
    rc = env_build_block_utf16(cur, &synth, &synth_wchars,
                               RTL_ENV_BLOCK_MAX_WCHARS);
    if (rc == ENV_ERR_NOMEM)
        return STATUS_NO_MEMORY;
    if (rc != ENV_OK)
        return STATUS_INVALID_PARAMETER;

    status = rtl_env_expand_core(synth, synth_wchars, synth, synth_wchars, Source,
                                 Destination, ReturnedLength,
                                 RTL_ENV_EXPAND_WORK_MAX);
    env_free_block_utf16(synth, synth_wchars);
    return status;
}

NTSTATUS RtlExpandEnvironmentStrings(void *Environment,
                                     const uint16_t *Source, uint64_t SourceLength,
                                     uint16_t *Destination, uint64_t DestinationLength,
                                     uint64_t *ReturnLength)
{
    struct task *cur;
    uint16_t *synth = NULL;
    uint32_t synth_wchars = 0;
    NTSTATUS status;
    int rc;

    if (Environment) {
        uint16_t *snap = NULL;
        uint32_t snap_cap_w = 0, bound = 0, extent = 0;
        status = rtl_env_snapshot_foreign_block(Environment, &snap, &snap_cap_w,
                                                &bound, &extent);
        if (status != STATUS_SUCCESS)
            return status;
        status = rtl_env_expand_counted(snap, bound, Environment, extent,
                                        Source, SourceLength,
                                        Destination, DestinationLength,
                                        ReturnLength, RTL_ENV_EXPAND_WORK_MAX);
        env_buf_free(snap, snap_cap_w * 2u);
        return status;
    }

    cur = task_current();
    if (!cur)
        return STATUS_INVALID_PARAMETER;
    rc = env_build_block_utf16(cur, &synth, &synth_wchars,
                               RTL_ENV_BLOCK_MAX_WCHARS);
    if (rc == ENV_ERR_NOMEM)
        return STATUS_NO_MEMORY;
    if (rc != ENV_OK)
        return STATUS_INVALID_PARAMETER;

    status = rtl_env_expand_counted(synth, synth_wchars, synth, synth_wchars,
                                    Source, SourceLength,
                                    Destination, DestinationLength,
                                    ReturnLength, RTL_ENV_EXPAND_WORK_MAX);
    env_free_block_utf16(synth, synth_wchars);
    return status;
}

/* ===========================================================================
 * userenv.dll ExpandEnvironmentStringsForUser (TODO-22 s13)
 *
 * A thin per-user front-end over the shared expansion engine: it builds a
 * bounded UTF-16 block from the target user's environment and expands against it.
 * Today only the NULL-token (calling-process environment) path is supported;
 * per-user token expansion is deferred (see the header contract + env_create_block).
 * =========================================================================== */

NTSTATUS ExpandEnvironmentStringsForUser(struct task *caller, const void *htoken,
                                         UNICODE_STRING *Source,
                                         UNICODE_STRING *Destination,
                                         uint32_t *ReturnedLength)
{
    uint16_t *block = NULL;
    uint32_t block_wchars = 0;
    NTSTATUS status;
    int rc;

    /* Per-user token needs a SID->hive map + LoadUserProfile (env_create_block);
     * refuse rather than expand against the wrong identity. */
    if (htoken != NULL)
        return STATUS_NOT_SUPPORTED;
    if (!caller)
        return STATUS_INVALID_PARAMETER;

    /* Build a private, bounded block from the caller's environ, then reuse the
     * fully-guarded explicit-block expansion path. The block is capped at
     * RTL_ENV_BLOCK_MAX_WCHARS so it is always a valid input to that path (an
     * over-large environ fails to build -> STATUS_INVALID_PARAMETER, matching the
     * RtlExpandEnvironmentStrings_U NULL-Environment over-cap mapping; NOT a
     * retryable STATUS_BUFFER_TOO_SMALL). */
    rc = env_build_block_utf16(caller, &block, &block_wchars,
                               RTL_ENV_BLOCK_MAX_WCHARS);
    if (rc == ENV_ERR_NOMEM)
        return STATUS_NO_MEMORY;
    if (rc != ENV_OK)
        /* Includes ENV_ERR_NOSPACE (environ over the RTL_ENV_BLOCK_MAX_WCHARS
         * cap): map it exactly as the RtlExpandEnvironmentStrings_U NULL-Environment
         * path maps its own build failure -- STATUS_INVALID_PARAMETER, NOT a
         * retryable STATUS_BUFFER_TOO_SMALL (a larger Destination cannot resolve an
         * over-cap INTERNAL block; the size limit is not the caller's buffer). */
        return STATUS_INVALID_PARAMETER;

    /* This caller BUILT the block, so its exact length (including terminators) is
     * already known -- it goes straight to the engine rather than paying a scan to
     * re-derive a number it was just handed. The public ntdll entry refuses a
     * non-NULL Environment precisely because its signature cannot carry this. */
    status = rtl_env_expand_core(block, block_wchars, block, block_wchars, Source,
                                 Destination, ReturnedLength,
                                 RTL_ENV_EXPAND_WORK_MAX);
    env_free_block_utf16(block, block_wchars);
    return status;
}

/* ===========================================================================
 * ntdll Rtl environment exports (TODO-22 s21)
 *
 * Thin routines over the SAME storage API the Nt env syscalls use, so both ABIs
 * observe one authoritative environment with one set of validation rules. See the
 * header for the contract, the uniform foreign-block refusal, and the reachability
 * gate. Nothing here takes environ_lock: env_get_copy / env_set / env_unset /
 * env_create_block each acquire it internally, so calling them while holding it
 * would self-deadlock a non-recursive mutex.
 * =========================================================================== */

/* Map a storage-layer code to the status set these entries document. ENV_ERR_NOSPACE
 * means "block cap reached" for a SET (a quota), which is why it is not mapped here
 * for the create path -- RtlCreateEnvironment maps its own NOSPACE separately. */
static NTSTATUS rtl_env_status_from_env(int rc)
{
    switch (rc) {
    case ENV_OK:              return STATUS_SUCCESS;
    case ENV_ERR_NOTFOUND:    return STATUS_VARIABLE_NOT_FOUND;
    case ENV_ERR_TOOLONG:     return STATUS_NAME_TOO_LONG;
    case ENV_ERR_NOMEM:       return STATUS_NO_MEMORY;
    case ENV_ERR_NOSPACE:     return STATUS_QUOTA_EXCEEDED;
    case ENV_ERR_UNSUPPORTED: return STATUS_NOT_SUPPORTED;
    case ENV_ERR_ACCESS:      return STATUS_ACCESS_VIOLATION;
    default:                  return STATUS_INVALID_PARAMETER;
    }
}

/* Validate a counted (raw ptr + WCHAR count) ntdll env NAME and convert it to
 * NUL-terminated UTF-8 in `name8`, which MUST have room for ENV_NAME_MAX + 1
 * bytes. Enforces ntdll's own name rule; the storage layer applies its (stricter)
 * one afterwards. Shared by the counted RtlQueryEnvironmentVariable and, via the
 * UNICODE_STRING wrapper below, by the `_U` form. */
static NTSTATUS rtl_env_name_wchars_to_utf8(const uint16_t *name, uint32_t wchars,
                                            char *name8)
{
    uint32_t i;
    int cvt;

    if (wchars == 0u || !name)
        return STATUS_INVALID_PARAMETER;            /* empty / absent name */
    for (i = 0; i < wchars; i++) {
        if (name[i] == 0u)
            return STATUS_INVALID_PARAMETER;        /* embedded NUL */
        /* ntdll rejects '=' everywhere EXCEPT position 0, which is what admits the
         * hidden "=X:" drive-cwd name (TODO-22 s12). Checking from index 1 is
         * exactly that rule -- not an oversight. */
        if (i > 0u && name[i] == RTL_ENV_WEQ)
            return STATUS_INVALID_PARAMETER;
    }
    cvt = nls_cp_utf16_to_utf8(name, wchars, (uint8_t *)name8,
                               ENV_NAME_MAX, NLS_CP_STRICT);
    if (cvt < 0)
        return (cvt == NLS_CP_ERR_TOO_SMALL) ? STATUS_NAME_TOO_LONG
                                             : STATUS_INVALID_PARAMETER;
    name8[cvt] = '\0';
    return STATUS_SUCCESS;
}

/* UNICODE_STRING adapter: validate the descriptor, then defer to the counted
 * name validator on its Buffer/Length. */
static NTSTATUS rtl_env_name_to_utf8(const UNICODE_STRING *Name, char *name8)
{
    if (!rtl_env_us_valid(Name))
        return STATUS_INVALID_PARAMETER;
    return rtl_env_name_wchars_to_utf8(Name->Buffer, (uint32_t)(Name->Length / 2u),
                                       name8);
}

/* Shared value-fetch core for the counted and `_U` query forms. Copies the value
 * of the already-validated UTF-8 `name8` into `value` (capacity `value_cap_wchars`
 * WCHARs) from the calling process's authoritative environ. Sets `*ret_wchars` to
 * the value length in WCHARs -- EXCLUDING the NUL on STATUS_SUCCESS, INCLUDING it
 * (the required buffer size) on STATUS_BUFFER_TOO_SMALL. It is written ONLY once
 * the value buffer has been validated and proven not to alias the ret cell, so on
 * an early (pre-validation) failure `*ret_wchars` is left UNTOUCHED -- a caller
 * whose ReturnLength aliases its own Name/Value is never corrupted before the
 * alias is detected. EXACT FIT (value_cap_wchars == content) SUCCEEDS (WRK); the
 * NUL is written only
 * when the buffer leaves room for a whole extra WCHAR past the content, so at
 * exact fit SUCCESS does not imply NUL-termination. `value` may be NULL only when
 * value_cap_wchars is 0 (a size query). No UNICODE_STRING ceiling is applied here
 * -- the `_U` wrapper adds its own. */
/* Shared query helper for a non-NULL Environment block: probes+copies the
 * foreign block via rtl_env_snapshot_foreign_block(), checks overlap against
 * the original caller Environment range, looks up `name_w[0..name_len_w)`, and
 * writes the value/ReturnLength using the exact same WRK exact-fit convention
 * as rtl_env_query_value(). */
static NTSTATUS rtl_env_query_foreign_block(const void *Environment,
                                            const uint16_t *name_w,
                                            uint32_t name_len_w,
                                            uint16_t *value,
                                            uint64_t value_cap_wchars,
                                            uint64_t *ret_wchars,
                                            const void *out_desc,
                                            size_t out_desc_len)
{
    uint16_t *snap = NULL;
    uint32_t snap_cap_w = 0, bound = 0, extent = 0;
    const uint16_t *found_val = NULL;
    uint32_t found_len = 0;
    struct rtl_env_work work;
    NTSTATUS st;

    if (value_cap_wchars > (RTL_ENV_COUNT_SAT / 2u))
        return STATUS_INVALID_PARAMETER;
    if (value_cap_wchars != 0u && !value)
        return STATUS_INVALID_PARAMETER;
    if (name_len_w == 0u || name_len_w > ENV_NAME_MAX || !name_w)
        return STATUS_INVALID_PARAMETER;

    st = rtl_env_snapshot_foreign_block(Environment, &snap, &snap_cap_w,
                                        &bound, &extent);
    if (st != STATUS_SUCCESS)
        return st;

    /* Reject caller output buffer, ReturnLength, or Value descriptor aliasing
     * the original Environment block range. */
    if (rtl_env_ranges_overlap(value, (size_t)value_cap_wchars * 2u,
                               Environment, (size_t)extent * 2u) ||
        (ret_wchars &&
         rtl_env_ranges_overlap(ret_wchars, sizeof(*ret_wchars),
                                Environment, (size_t)extent * 2u)) ||
        (out_desc && out_desc_len > 0u &&
         rtl_env_ranges_overlap(out_desc, out_desc_len,
                                Environment, (size_t)extent * 2u))) {
        env_buf_free(snap, snap_cap_w * 2u);
        return STATUS_INVALID_PARAMETER;
    }

    work.left = RTL_ENV_EXPAND_WORK_MAX;
    work.used = 0u;
    work.exhausted = 0;
    if (!rtl_env_block_lookup(snap, bound, name_w, name_len_w,
                              &found_val, &found_len, &work)) {
        env_buf_free(snap, snap_cap_w * 2u);
        return work.exhausted ? STATUS_INSUFFICIENT_RESOURCES
                              : STATUS_VARIABLE_NOT_FOUND;
    }

    {
        uint32_t guard_wchars;
        if ((uint64_t)found_len > value_cap_wchars)
            guard_wchars = (uint32_t)value_cap_wchars;
        else
            guard_wchars = found_len +
                           (value_cap_wchars > (uint64_t)found_len ? 1u : 0u);
        if (ret_wchars &&
            rtl_env_ranges_overlap(value, (size_t)guard_wchars * 2u,
                                   ret_wchars, sizeof(*ret_wchars))) {
            env_buf_free(snap, snap_cap_w * 2u);
            return STATUS_INVALID_PARAMETER;
        }
    }

    if ((uint64_t)found_len > value_cap_wchars) {
        env_buf_free(snap, snap_cap_w * 2u);
        if (ret_wchars)
            *ret_wchars = (uint64_t)found_len + 1u;
        return STATUS_BUFFER_TOO_SMALL;
    }

    if (found_len > 0u)
        memcpy(value, found_val, (uint64_t)found_len * 2u);
    if (value_cap_wchars > (uint64_t)found_len)
        value[found_len] = 0u;
    if (ret_wchars)
        *ret_wchars = (uint64_t)found_len;
    env_buf_free(snap, snap_cap_w * 2u);
    return STATUS_SUCCESS;
}

static NTSTATUS rtl_env_query_value(const char *name8, uint16_t *value,
                                    uint64_t value_cap_wchars, uint64_t *ret_wchars)
{
    char stack_val[256];
    char *val8 = stack_val;
    struct task *cur;
    uint32_t vcap = (uint32_t)sizeof(stack_val);
    uint32_t val_len8, need_wchars;
    int r, cvt;

    if (value_cap_wchars > (RTL_ENV_COUNT_SAT / 2u))
        return STATUS_INVALID_PARAMETER;
    if (value_cap_wchars != 0u && !value)
        return STATUS_INVALID_PARAMETER;

    cur = task_current();
    if (!cur)
        return STATUS_INVALID_PARAMETER;

    /* Probe into a 256-byte stack buffer first (zero heap round-trip for common
     * small values). On truncation, right-size the retry to returned_length + 1;
     * if a concurrent writer grows the value again between probe and retry, fall
     * back once to ENV_VALUE_MAX + 1 so a legal growing value never fails. */
    r = env_get_copy(cur, name8, val8, vcap);
    if (r >= 0 && (uint32_t)r >= vcap) {
        uint32_t retry_cap = ((uint32_t)r < ENV_VALUE_MAX)
            ? ((uint32_t)r + 1u) : (ENV_VALUE_MAX + 1u);
        val8 = (char *)env_buf_alloc(retry_cap);
        if (!val8)
            return STATUS_NO_MEMORY;
        vcap = retry_cap;
        r = env_get_copy(cur, name8, val8, vcap);
        if (r >= 0 && (uint32_t)r >= vcap && vcap < ENV_VALUE_MAX + 1u) {
            env_buf_free(val8, vcap);
            vcap = ENV_VALUE_MAX + 1u;
            val8 = (char *)env_buf_alloc(vcap);
            if (!val8)
                return STATUS_NO_MEMORY;
            r = env_get_copy(cur, name8, val8, vcap);
        }
    }
    if (r >= 0 && (uint32_t)r >= vcap) {
        if (val8 != stack_val)
            env_buf_free(val8, vcap);
        return STATUS_NAME_TOO_LONG;
    }
    if (r < 0) {
        if (val8 != stack_val)
            env_buf_free(val8, vcap);
        return rtl_env_status_from_env(r);
    }
    val_len8 = (uint32_t)r;

    cvt = nls_cp_utf8_to_utf16((const uint8_t *)val8, val_len8, NULL, 0,
                               NLS_CP_STRICT);
    if (cvt < 0) {
        if (val8 != stack_val)
            env_buf_free(val8, vcap);
        return STATUS_INVALID_PARAMETER;            /* corrupt stored value */
    }
    need_wchars = (uint32_t)cvt;                    /* content, excl NUL */

    {
        uint32_t guard_wchars;
        if ((uint64_t)need_wchars > value_cap_wchars)
            guard_wchars = (uint32_t)value_cap_wchars;
        else
            guard_wchars = need_wchars +
                           (value_cap_wchars > (uint64_t)need_wchars ? 1u : 0u);
        if (ret_wchars &&
            rtl_env_ranges_overlap(value, (size_t)guard_wchars * 2u,
                                   ret_wchars, sizeof(*ret_wchars))) {
            if (val8 != stack_val)
                env_buf_free(val8, vcap);
            return STATUS_INVALID_PARAMETER;
        }
    }

    if ((uint64_t)need_wchars > value_cap_wchars) {
        if (val8 != stack_val)
            env_buf_free(val8, vcap);
        if (ret_wchars)
            *ret_wchars = (uint64_t)need_wchars + 1u;
        return STATUS_BUFFER_TOO_SMALL;
    }

    cvt = nls_cp_utf8_to_utf16((const uint8_t *)val8, val_len8, value,
                               need_wchars, NLS_CP_STRICT);
    if (val8 != stack_val)
        env_buf_free(val8, vcap);
    if (cvt < 0 || (uint32_t)cvt != need_wchars)
        return STATUS_INVALID_PARAMETER;
    if (value_cap_wchars > (uint64_t)need_wchars)
        value[need_wchars] = 0u;
    if (ret_wchars)
        *ret_wchars = (uint64_t)need_wchars;
    return STATUS_SUCCESS;
}

NTSTATUS RtlQueryEnvironmentVariable_U(void *Environment, UNICODE_STRING *Name,
                                       UNICODE_STRING *Value)
{
    char name8[ENV_NAME_MAX + 1u];
    uint16_t *vbuf;
    uint32_t vmax;
    uint64_t ret_wchars = 0;
    uint64_t content;                 /* WCHARs excl NUL */
    uint32_t need_bytes;
    NTSTATUS st;

    if (!Value)
        return STATUS_INVALID_PARAMETER;

    vbuf = Value->Buffer;
    vmax = Value->MaximumLength;
    if (vmax != 0u && !vbuf)
        return STATUS_INVALID_PARAMETER;
    if (rtl_env_ranges_overlap(vbuf, vmax, Value, sizeof(*Value)))
        return STATUS_INVALID_PARAMETER;
    st = rtl_env_name_to_utf8(Name, name8);
    if (st != STATUS_SUCCESS)
        return st;

    if (Environment) {
        st = rtl_env_query_foreign_block(Environment, Name->Buffer,
                                         (uint32_t)(Name->Length / 2u),
                                         vbuf, (uint64_t)(vmax / 2u),
                                         &ret_wchars, Value, sizeof(*Value));
    } else {
        st = rtl_env_query_value(name8, vbuf, (uint64_t)(vmax / 2u), &ret_wchars);
    }
    if (st == STATUS_SUCCESS)
        content = ret_wchars;
    else if (st == STATUS_BUFFER_TOO_SMALL)
        content = ret_wchars - 1u;
    else
        return st;                                  /* Length left untouched */

    need_bytes = (uint32_t)(content * 2u);          /* excl NUL */
    if (need_bytes > 0xFFFEu)
        return STATUS_INVALID_PARAMETER;
    Value->Length = (uint16_t)need_bytes;
    return st;
}

NTSTATUS RtlQueryEnvironmentVariable(void *Environment,
                                     const uint16_t *Name, uint64_t NameLength,
                                     uint16_t *Value, uint64_t ValueLength,
                                     uint64_t *ReturnLength)
{
    char name8[ENV_NAME_MAX + 1u];
    NTSTATUS st;

    if (NameLength > (uint64_t)ENV_NAME_MAX)
        return STATUS_NAME_TOO_LONG;
    st = rtl_env_name_wchars_to_utf8(Name, (uint32_t)NameLength, name8);
    if (st != STATUS_SUCCESS)
        return st;

    if (Environment) {
        return rtl_env_query_foreign_block(Environment, Name,
                                           (uint32_t)NameLength,
                                           Value, ValueLength, ReturnLength,
                                           NULL, 0u);
    }
    return rtl_env_query_value(name8, Value, ValueLength, ReturnLength);
}

NTSTATUS rtl_env_query_block(const uint16_t *block, uint32_t block_extent,
                             UNICODE_STRING *Name, UNICODE_STRING *Value)
{
    char name8[ENV_NAME_MAX + 1u];
    uint32_t bound = 0u, verified_extent = 0u;
    uint16_t *vbuf;
    uint32_t vmax;
    uint32_t vcap_w;
    const uint16_t *found_val = NULL;
    uint32_t found_len = 0u;
    struct rtl_env_work work;
    uint32_t need_bytes;
    NTSTATUS st;

    if (!Value)
        return STATUS_INVALID_PARAMETER;
    vbuf = Value->Buffer;
    vmax = Value->MaximumLength;
    if (vmax != 0u && !vbuf)
        return STATUS_INVALID_PARAMETER;
    if (rtl_env_ranges_overlap(vbuf, vmax, Value, sizeof(*Value)))
        return STATUS_INVALID_PARAMETER;
    st = rtl_env_name_to_utf8(Name, name8);
    if (st != STATUS_SUCCESS)
        return st;
    if (!rtl_env_block_validate(block, block_extent, &bound, &verified_extent))
        return STATUS_INVALID_PARAMETER;
    if (rtl_env_ranges_overlap(vbuf, vmax, block, (uint64_t)verified_extent * 2u) ||
        rtl_env_ranges_overlap(Value, sizeof(*Value), block,
                               (uint64_t)verified_extent * 2u))
        return STATUS_INVALID_PARAMETER;

    work.left = RTL_ENV_EXPAND_WORK_MAX;
    work.used = 0u;
    work.exhausted = 0;
    if (!rtl_env_block_lookup(block, bound, Name->Buffer,
                              (uint32_t)(Name->Length / 2u),
                              &found_val, &found_len, &work)) {
        return work.exhausted ? STATUS_INSUFFICIENT_RESOURCES
                              : STATUS_VARIABLE_NOT_FOUND;
    }

    if ((uint64_t)found_len * 2u > 0xFFFEu)
        return STATUS_INVALID_PARAMETER;
    need_bytes = found_len * 2u;
    vcap_w = vmax / 2u;
    Value->Length = (uint16_t)need_bytes;
    if (found_len > vcap_w)
        return STATUS_BUFFER_TOO_SMALL;
    if (found_len > 0u)
        memcpy(vbuf, found_val, (uint64_t)found_len * 2u);
    if (vcap_w > found_len)
        vbuf[found_len] = 0u;
    return STATUS_SUCCESS;
}

/* Decode one Unicode scalar from UTF-16 with ASCII case-folding so owned-block
 * insertion preserves the UTF-8 store's scalar order (U+E000 < U+10000). */
static uint32_t rtl_env_next_scalar_lc(const uint16_t *s, uint32_t len, uint32_t *idx)
{
    uint32_t i = *idx;
    uint16_t w = s[i++];
    if (w >= 0xD800u && w <= 0xDBFFu && i < len) {
        uint16_t w2 = s[i];
        if (w2 >= 0xDC00u && w2 <= 0xDFFFu) {
            i++;
            *idx = i;
            return 0x10000u + (((uint32_t)(w - 0xD800u) << 10) |
                               (uint32_t)(w2 - 0xDC00u));
        }
    }
    *idx = i;
    return (uint32_t)rtl_env_ascii_lc(w);
}

static int rtl_env_name_ci_cmp(const uint16_t *a, uint32_t alen,
                               const uint16_t *b, uint32_t blen)
{
    uint32_t ia = 0u, ib = 0u;
    while (ia < alen && ib < blen) {
        uint32_t ca = rtl_env_next_scalar_lc(a, alen, &ia);
        uint32_t cb = rtl_env_next_scalar_lc(b, blen, &ib);
        if (ca < cb)
            return -1;
        if (ca > cb)
            return 1;
    }
    if (ia < alen)
        return 1;
    if (ib < blen)
        return -1;
    return 0;
}

static uint32_t rtl_env_entry_key_len(const uint16_t *entry, uint32_t entry_len)
{
    uint32_t start = (entry_len > 0u && entry[0] == RTL_ENV_WEQ) ? 1u : 0u;
    uint32_t k;
    for (k = start; k < entry_len; k++) {
        if (entry[k] == RTL_ENV_WEQ)
            return k;
    }
    return entry_len;
}

/* Mutate a caller-owned Environment block (`void **Environment`) under its
 * ownership-registry contract: `*Environment` must be NULL (create fresh) or a
 * live registered block from env_create_block / env_create_empty_block /
 * RtlCreateEnvironment. Snapshots Name, Value (rejecting embedded NULs and
 * invalid UTF-16), and the pinned old block into private immutable buffers
 * before two-pass sizing/emission, enforces the same store limits as
 * env_replace_from_block_utf16 (ENV_NAME_MAX, ENV_VALUE_MAX, ENV_MAX_ENTRIES,
 * ENV_BLOCK_MAX) so every published block is adoptable by
 * RtlSetCurrentEnvironment, bounds every write by new_wchars, publishes
 * atomically via CAS (large PMM allocations serialized inside env_buf_alloc /
 * env_buf_free), and retires old_blk before releasing its pin to prevent ABA. */
static NTSTATUS rtl_env_set_owned_block(void **Environment,
                                        const uint16_t *name_w,
                                        uint32_t name_len_w,
                                        const uint16_t *val_w,
                                        uint32_t val_len_w,
                                        int is_delete)
{
    uint16_t name_snap[ENV_NAME_MAX];
    char name8[ENV_NAME_MAX + 1u];
    uint16_t val_stack[256];
    uint16_t *val_snap = NULL;
    uint32_t name8_len = 0u;
    uint32_t val8_len = 0u;
    int val_heap = 0;
    NTSTATUS st;
    NTSTATUS ret_st = STATUS_RETRY;
    int attempt;

    if (!Environment || !name_w || name_len_w == 0u)
        return STATUS_INVALID_PARAMETER;
    if (((uintptr_t)Environment & (sizeof(void *) - 1u)) != 0u)
        return STATUS_DATATYPE_MISALIGNMENT;
    {
        void *probe_blk = NULL;
        if (rtl_env_safe_copy_in(&probe_blk, Environment, sizeof(void *)) !=
            STATUS_SUCCESS)
            return STATUS_ACCESS_VIOLATION;
    }
    if (name_len_w > ENV_NAME_MAX)
        return STATUS_NAME_TOO_LONG;
    memcpy(name_snap, name_w, (uint64_t)name_len_w * 2u);

    /* Validate the private snapshot of Name (not the live caller buffer). */
    st = rtl_env_name_wchars_to_utf8(name_snap, name_len_w, name8);
    if (st != STATUS_SUCCESS)
        return st;
    while (name8[name8_len] != '\0')
        name8_len++;
    if (name8[0] == '=') {
        char d = (name8_len == 3u) ? name8[1] : '\0';
        int is_alpha = ((d >= 'A' && d <= 'Z') || (d >= 'a' && d <= 'z'));
        if (name8_len != 3u || !is_alpha || name8[2] != ':')
            return STATUS_INVALID_PARAMETER;
    }

    if (!is_delete && val_len_w > 0u) {
        uint32_t k;
        int v8;
        if (!val_w)
            return STATUS_INVALID_PARAMETER;
        if (val_len_w > ENV_VALUE_MAX)
            return STATUS_NAME_TOO_LONG;
        if (val_len_w <= 256u) {
            val_snap = val_stack;
        } else {
            val_snap = (uint16_t *)env_buf_alloc(val_len_w * 2u);
            if (!val_snap)
                return STATUS_NO_MEMORY;
            val_heap = 1;
        }
        memcpy(val_snap, val_w, (uint64_t)val_len_w * 2u);
        for (k = 0u; k < val_len_w; k++) {
            if (val_snap[k] == 0u) {
                if (val_heap)
                    env_buf_free(val_snap, val_len_w * 2u);
                return STATUS_INVALID_PARAMETER;
            }
        }
        v8 = nls_cp_utf16_to_utf8(val_snap, val_len_w, NULL, 0, NLS_CP_STRICT);
        if (v8 < 0) {
            if (val_heap)
                env_buf_free(val_snap, val_len_w * 2u);
            return STATUS_INVALID_PARAMETER;
        }
        if ((uint32_t)v8 > ENV_VALUE_MAX) {
            if (val_heap)
                env_buf_free(val_snap, val_len_w * 2u);
            return STATUS_NAME_TOO_LONG;
        }
        val8_len = (uint32_t)v8;
    }

    for (attempt = 0; attempt < 8; attempt++) {
        void *old_blk = NULL;
        uint32_t old_wchars = 0u;
        uint32_t old_bound = 0u;
        uint32_t old_extent = 0u;
        uint16_t *old_snap = NULL;

        int acq_rc = env_block_acquire_cell_or_null(Environment, &old_blk, &old_wchars);
        if (acq_rc != ENV_OK) {
            ret_st = (acq_rc == ENV_ERR_ACCESS) ? STATUS_ACCESS_VIOLATION
                                                : STATUS_INVALID_PARAMETER;
            break;
        }
        if (old_blk != NULL) {
            old_snap = (uint16_t *)env_buf_alloc(old_wchars * 2u);
            if (!old_snap) {
                env_block_release(old_blk);
                ret_st = STATUS_NO_MEMORY;
                break;
            }
            memcpy(old_snap, old_blk, (uint64_t)old_wchars * 2u);
            if (!rtl_env_block_validate(old_snap, old_wchars, &old_bound, &old_extent) ||
                old_extent != old_wchars) {
                env_buf_free(old_snap, old_wchars * 2u);
                env_block_release(old_blk);
                ret_st = STATUS_INVALID_PARAMETER;
                break;
            }
        }

        /* Pass 1: compute exact new_wchars and store-quota totals from private
         * immutable snapshots, validating every entry under strict sorted-unique
         * and adoption rules so published blocks stay adoptable by
         * RtlSetCurrentEnvironment without changing any variable's value. */
        uint64_t total_w = 0u;
        uint64_t cum_u8 = 1u;                 /* trailing UTF-8 block NUL */
        uint32_t entry_count = 0u;
        const uint16_t *prev_key = NULL;
        uint32_t prev_klen = 0u;
        int malformed_old = 0;
        uint32_t p = 0u;
        while (p < old_bound) {
            uint32_t e_start = p;
            while (p < old_bound && old_snap[p] != 0u)
                p++;
            uint32_t e_len = p - e_start;
            if (p < old_bound)
                p++;
            if (e_len == 0u)
                break;
            uint32_t klen = rtl_env_entry_key_len(&old_snap[e_start], e_len);
            if (klen == 0u || klen >= e_len) {
                malformed_old = 1;
                break;
            }
            if (prev_key &&
                rtl_env_name_ci_cmp(prev_key, prev_klen,
                                    &old_snap[e_start], klen) >= 0) {
                malformed_old = 1;
                break;
            }
            prev_key = &old_snap[e_start];
            prev_klen = klen;
            if (klen == name_len_w &&
                rtl_env_name_ci_eq(&old_snap[e_start], name_snap, name_len_w))
                continue;
            char rk8[ENV_NAME_MAX + 1u];
            if (rtl_env_name_wchars_to_utf8(&old_snap[e_start], klen, rk8) !=
                STATUS_SUCCESS) {
                malformed_old = 1;
                break;
            }
            uint32_t rk8_len = 0u;
            while (rk8[rk8_len] != '\0')
                rk8_len++;
            if (rk8[0] == '=') {
                char d = (rk8_len == 3u) ? rk8[1] : '\0';
                int is_alpha = ((d >= 'A' && d <= 'Z') || (d >= 'a' && d <= 'z'));
                if (rk8_len != 3u || !is_alpha || rk8[2] != ':') {
                    malformed_old = 1;
                    break;
                }
            }
            uint32_t rv_w = e_len - klen - 1u;
            int rv8 = 0;
            if (rv_w > 0u) {
                rv8 = nls_cp_utf16_to_utf8(&old_snap[e_start + klen + 1u], rv_w,
                                           NULL, 0, NLS_CP_STRICT);
                if (rv8 < 0 || (uint32_t)rv8 > ENV_VALUE_MAX) {
                    malformed_old = 1;
                    break;
                }
            }
            entry_count++;
            cum_u8 += (uint64_t)rk8_len + 1u + (uint64_t)(uint32_t)rv8 + 1u;
            total_w += (uint64_t)e_len + 1u;
        }
        if (malformed_old) {
            if (old_snap)
                env_buf_free(old_snap, old_wchars * 2u);
            if (old_blk)
                env_block_release(old_blk);
            ret_st = STATUS_INVALID_PARAMETER;
            break;
        }
        if (!is_delete) {
            entry_count++;
            cum_u8 += (uint64_t)name8_len + 1u + (uint64_t)val8_len + 1u;
            total_w += (uint64_t)name_len_w + 1u + (uint64_t)val_len_w + 1u;
        }

        if (entry_count > ENV_MAX_ENTRIES || cum_u8 > (uint64_t)ENV_BLOCK_MAX) {
            if (old_snap)
                env_buf_free(old_snap, old_wchars * 2u);
            if (old_blk)
                env_block_release(old_blk);
            ret_st = STATUS_QUOTA_EXCEEDED;
            break;
        }

        uint64_t final_w = (total_w == 0u) ? 2u : (total_w + 1u);
        if (final_w > (uint64_t)ENV_CREATE_BLOCK_MAX_WCHARS) {
            if (old_snap)
                env_buf_free(old_snap, old_wchars * 2u);
            if (old_blk)
                env_block_release(old_blk);
            ret_st = STATUS_BUFFER_TOO_SMALL;
            break;
        }

        uint32_t new_wchars = (uint32_t)final_w;
        uint16_t *tmp = (uint16_t *)env_buf_alloc(new_wchars * 2u);
        if (!tmp) {
            if (old_snap)
                env_buf_free(old_snap, old_wchars * 2u);
            if (old_blk)
                env_block_release(old_blk);
            ret_st = STATUS_NO_MEMORY;
            break;
        }

        /* Pass 2: bounded emission of sorted entries + trailing NUL. */
        uint32_t out = 0u;
        int inserted = is_delete;
        int overflow = 0;
        p = 0u;
        while (p < old_bound && !overflow) {
            uint32_t e_start = p;
            while (p < old_bound && old_snap[p] != 0u)
                p++;
            uint32_t e_len = p - e_start;
            if (p < old_bound)
                p++;
            if (e_len == 0u)
                break;
            uint32_t klen = rtl_env_entry_key_len(&old_snap[e_start], e_len);
            if (klen == name_len_w &&
                rtl_env_name_ci_eq(&old_snap[e_start], name_snap, name_len_w))
                continue;
            if (!inserted &&
                rtl_env_name_ci_cmp(name_snap, name_len_w, &old_snap[e_start], klen) < 0) {
                uint32_t need = name_len_w + 1u + val_len_w + 1u;
                if (need > new_wchars - out) {
                    overflow = 1;
                    break;
                }
                memcpy(tmp + out, name_snap, (uint64_t)name_len_w * 2u);
                out += name_len_w;
                tmp[out++] = RTL_ENV_WEQ;
                if (val_len_w > 0u) {
                    memcpy(tmp + out, val_snap, (uint64_t)val_len_w * 2u);
                    out += val_len_w;
                }
                tmp[out++] = 0u;
                inserted = 1;
            }
            if (e_len + 1u > new_wchars - out) {
                overflow = 1;
                break;
            }
            memcpy(tmp + out, &old_snap[e_start], (uint64_t)e_len * 2u);
            out += e_len;
            tmp[out++] = 0u;
        }
        if (!overflow && !inserted) {
            uint32_t need = name_len_w + 1u + val_len_w + 1u;
            if (need > new_wchars - out) {
                overflow = 1;
            } else {
                memcpy(tmp + out, name_snap, (uint64_t)name_len_w * 2u);
                out += name_len_w;
                tmp[out++] = RTL_ENV_WEQ;
                if (val_len_w > 0u) {
                    memcpy(tmp + out, val_snap, (uint64_t)val_len_w * 2u);
                    out += val_len_w;
                }
                tmp[out++] = 0u;
            }
        }
        if (!overflow) {
            if (out == 0u) {
                if (new_wchars < 2u) {
                    overflow = 1;
                } else {
                    tmp[out++] = 0u;
                    tmp[out++] = 0u;
                }
            } else {
                if (out >= new_wchars)
                    overflow = 1;
                else
                    tmp[out++] = 0u;
            }
        }

        if (old_snap)
            env_buf_free(old_snap, old_wchars * 2u);

        if (overflow || out != new_wchars) {
            env_buf_free(tmp, new_wchars * 2u);
            if (old_blk)
                env_block_release(old_blk);
            ret_st = STATUS_INVALID_PARAMETER;
            break;
        }

        void *new_blk = NULL;
        int wrc = env_block_wrap_copy(tmp, new_wchars, &new_blk);
        env_buf_free(tmp, new_wchars * 2u);
        if (wrc != ENV_OK) {
            if (old_blk)
                env_block_release(old_blk);
            ret_st = (wrc == ENV_ERR_NOMEM) ? STATUS_NO_MEMORY : STATUS_INVALID_PARAMETER;
            break;
        }

        volatile int cas_ok = 0;
        volatile int cas_fault = 0;
        void *volatile expected = old_blk;
        int user_cell = ((uintptr_t)Environment < (uintptr_t)MM_USER_PROBE_ADDRESS);

        {
            KI_EXCEPTION_FRAME(seh_reg);
            if (user_cell)
                KERNEL_ACCESS_USER_BEGIN();
            KI_TRY(seh_reg) {
                void *exp_local = expected;
                cas_ok = __atomic_compare_exchange_n(Environment, &exp_local,
                                                     new_blk, 0,
                                                     __ATOMIC_ACQ_REL,
                                                     __ATOMIC_ACQUIRE) ? 1 : 0;
                expected = exp_local;
            } KI_EXCEPT(seh_reg) {
                cas_fault = 1;
            } KI_END_TRY;
            if (user_cell)
                KERNEL_ACCESS_USER_END();
        }

        if (cas_fault) {
            if (old_blk)
                env_block_release(old_blk);
            env_destroy_block(new_blk);
            ret_st = STATUS_ACCESS_VIOLATION;
            break;
        }
        if (cas_ok) {
            if (old_blk) {
                /* Retire owner ref while our pin still holds old_blk alive,
                 * then drop the pin so no ABA reuse can occur in between. */
                env_destroy_block(old_blk);
                env_block_release(old_blk);
            }
            ret_st = STATUS_SUCCESS;
            break;
        }

        if (old_blk)
            env_block_release(old_blk);
        env_destroy_block(new_blk);
    }

    if (val_heap)
        env_buf_free(val_snap, val_len_w * 2u);
    return ret_st;
}

NTSTATUS RtlSetEnvironmentVariable(void **Environment, UNICODE_STRING *Name,
                                   UNICODE_STRING *Value)
{
    char name8[ENV_NAME_MAX + 1u];
    char *val8;
    struct task *cur;
    uint32_t vlen_w, vcap;
    NTSTATUS st;
    int rc, cvt;

    if (Environment) {
        if (!rtl_env_us_valid(Name))
            return STATUS_INVALID_PARAMETER;
        if (!Value) {
            return rtl_env_set_owned_block(Environment, Name->Buffer,
                                           (uint32_t)(Name->Length / 2u),
                                           NULL, 0u, 1);
        }
        if (!rtl_env_us_valid(Value))
            return STATUS_INVALID_PARAMETER;
        vlen_w = (uint32_t)(Value->Length / 2u);
        return rtl_env_set_owned_block(Environment, Name->Buffer,
                                       (uint32_t)(Name->Length / 2u),
                                       Value->Buffer, vlen_w, 0);
    }

    st = rtl_env_name_to_utf8(Name, name8);
    if (st != STATUS_SUCCESS)
        return st;

    cur = task_current();
    if (!cur)
        return STATUS_INVALID_PARAMETER;

    if (!Value) {
        /* NULL Value deletes. Deleting an absent variable is a SILENT SUCCESS in
         * ntdll -- the caller asked for a state that already holds. */
        rc = env_unset(cur, name8);
        if (rc == ENV_ERR_NOTFOUND)
            return STATUS_SUCCESS;
        return rtl_env_status_from_env(rc);
    }
    if (!rtl_env_us_valid(Value))
        return STATUS_INVALID_PARAMETER;
    vlen_w = (uint32_t)(Value->Length / 2u);
    if (vlen_w == 0u) {
        /* Empty value: a legal set, and handled without touching Value->Buffer,
         * which a zero-Length descriptor is allowed to leave NULL. */
        rc = env_set(cur, name8, "");
        return rtl_env_status_from_env(rc);
    }

    cvt = nls_cp_utf16_to_utf8(Value->Buffer, vlen_w, NULL, 0, NLS_CP_STRICT);
    if (cvt < 0)
        return STATUS_INVALID_PARAMETER;
    vcap = (uint32_t)cvt + 1u;                      /* + NUL */
    val8 = (char *)env_buf_alloc(vcap);
    if (!val8)
        return STATUS_NO_MEMORY;
    cvt = nls_cp_utf16_to_utf8(Value->Buffer, vlen_w, (uint8_t *)val8,
                               vcap - 1u, NLS_CP_STRICT);
    if (cvt < 0) {
        env_buf_free(val8, vcap);
        return STATUS_INVALID_PARAMETER;
    }
    val8[cvt] = '\0';
    /* env_set applies the name/value caps and the ENV_BLOCK_MAX quota; it copies the
     * string, so the scratch buffer is freed immediately after. */
    rc = env_set(cur, name8, val8);
    env_buf_free(val8, vcap);
    return rtl_env_status_from_env(rc);
}

NTSTATUS RtlCreateEnvironment(uint8_t clone_current, void **out_env)
{
    struct task *cur;
    int rc;

    if (!out_env)
        return STATUS_INVALID_PARAMETER;
    *out_env = NULL;

    if (!clone_current) {
        /* EMPTY, not Registry-derived: ntdll walks no Registry, so this is the
         * complete answer (see env_create_empty_block's contract for why this is a
         * separate entry from env_create_block(inherit == 0)). */
        rc = env_create_empty_block(out_env);
    } else {
        cur = task_current();
        if (!cur)
            return STATUS_INVALID_PARAMETER;
        rc = env_create_block(cur, NULL, 1, out_env);
    }

    switch (rc) {
    case ENV_OK:          return STATUS_SUCCESS;
    case ENV_ERR_NOMEM:   return STATUS_NO_MEMORY;
    /* The environ outgrew ENV_CREATE_BLOCK_MAX_WCHARS. Reported as a size failure
     * rather than the SET path's quota status: nothing was rejected for policy, the
     * result simply does not fit the block format's cap. */
    case ENV_ERR_NOSPACE: return STATUS_BUFFER_TOO_SMALL;
    default:              return rtl_env_status_from_env(rc);
    }
}

NTSTATUS RtlDestroyEnvironment(void *env)
{
    /* NTSTATUS rather than VOID is deliberate (see the header): it is the
     * binary-compatible superset when the sources disagree. env_destroy_block is a
     * no-op on NULL and best-effort on a malformed header, so there is no failure to
     * report today -- the status exists for the ABI, not for a condition we hide. */
    env_destroy_block(env);
    return STATUS_SUCCESS;
}

/* Fault-recoverable 64-bit pointer store via kernel SEH (KI_TRY).
 * Rejects NULL, misaligned, address-wrap, and non-canonical targets up front;
 * wraps the store in KI_TRY (with SMAP STAC/CLAC below MM_USER_PROBE_ADDRESS)
 * so an unmapped or read-only cell returns STATUS_ACCESS_VIOLATION. */
static NTSTATUS rtl_env_safe_write_ptr(void **dst, void *val)
{
    uintptr_t a = (uintptr_t)dst;
    volatile int faulted = 0;
    int user_cell;

    if (!dst)
        return STATUS_ACCESS_VIOLATION;
    if ((a & (sizeof(void *) - 1u)) != 0u)
        return STATUS_DATATYPE_MISALIGNMENT;
    if (a > ~(uintptr_t)0 - (sizeof(void *) - 1u))
        return STATUS_ACCESS_VIOLATION;
    if (!rtl_env_addr_canonical(a) ||
        !rtl_env_addr_canonical(a + sizeof(void *) - 1u))
        return STATUS_ACCESS_VIOLATION;

    user_cell = (a < (uintptr_t)MM_USER_PROBE_ADDRESS);
    {
        KI_EXCEPTION_FRAME(seh_reg);
        if (user_cell)
            KERNEL_ACCESS_USER_BEGIN();
        KI_TRY(seh_reg) {
            *(void *volatile *)dst = val;
        } KI_EXCEPT(seh_reg) {
            faulted = 1;
        } KI_END_TRY;
        if (user_cell)
            KERNEL_ACCESS_USER_END();
    }
    return faulted ? STATUS_ACCESS_VIOLATION : STATUS_SUCCESS;
}

NTSTATUS RtlSetCurrentEnvironment(void *Environment, void **PreviousEnvironment)
{
    struct task *cur;
    uint32_t wchars;
    int rc;

    if (PreviousEnvironment &&
        ((uintptr_t)PreviousEnvironment & (sizeof(void *) - 1u)) != 0u)
        return STATUS_DATATYPE_MISALIGNMENT;

    if (!Environment) {
        /* No input block to overlap: clear PreviousEnvironment fault-safely. */
        if (PreviousEnvironment) {
            NTSTATUS wst = rtl_env_safe_write_ptr(PreviousEnvironment, NULL);
            if (wst != STATUS_SUCCESS)
                return wst;
        }
        return STATUS_INVALID_PARAMETER;
    }

    /* Provenance + lifetime pin BEFORE any write through PreviousEnvironment:
     * Environment must be a live caller-owned block in the ownership registry.
     * Establishing its exact extent first prevents an overlapping or unmapped
     * output cell from corrupting the caller's input block or faulting. */
    rc = env_block_acquire(Environment, &wchars);
    if (rc != ENV_OK)
        return STATUS_NOT_SUPPORTED;

    if (PreviousEnvironment &&
        rtl_env_ranges_overlap(PreviousEnvironment, sizeof(void *),
                               Environment, (uint64_t)wchars * 2u)) {
        env_block_release(Environment);
        return STATUS_INVALID_PARAMETER;
    }

    cur = task_current();
    if (!cur) {
        env_block_release(Environment);
        return STATUS_INVALID_PARAMETER;
    }

    rc = env_replace_from_block_utf16(cur, (const uint16_t *)Environment, wchars,
                                      PreviousEnvironment);
    if (rc == ENV_OK)
        env_destroy_block(Environment);
    env_block_release(Environment);
    return rtl_env_status_from_env(rc);
}

NTSTATUS RtlSetEnvironmentStrings(const uint16_t *NewEnvironment,
                                  uint64_t NewEnvironmentSize)
{
    struct task *cur;
    uint32_t wchars;
    int rc;

    if (!NewEnvironment)
        return STATUS_INVALID_PARAMETER;

    /* Size is BYTES and bounds the SCAN, not a single deref. An ODD byte count cannot
     * describe a WCHAR block -- refuse it rather than floor it (flooring would drop a byte
     * and adopt a different block than the caller passed). Zero is not the empty
     * environment (that is the 4-byte "\0\0" form), so size 0 is malformed input. */
    if (NewEnvironmentSize == 0u || (NewEnvironmentSize & 1u) != 0u)
        return STATUS_INVALID_PARAMETER;

    /* Bound the WCHAR count before narrowing to uint32 so a > 4 GiB size cannot wrap the
     * cast. env_replace_from_block_utf16 applies the authoritative block cap; this only
     * closes the narrowing overflow. */
    if ((NewEnvironmentSize / 2u) > (uint64_t)RTL_ENV_BLOCK_MAX_WCHARS)
        return STATUS_QUOTA_EXCEEDED;
    wchars = (uint32_t)(NewEnvironmentSize / 2u);

    cur = task_current();
    if (!cur)
        return STATUS_INVALID_PARAMETER;

    /* Rides the nt_rtlenv kernel-resident input contract: NewEnvironment is trusted to be
     * a mapped block of at least NewEnvironmentSize bytes (a user pointer needs TODO-22
     * s24's probe+copy first). STRICT, all-or-nothing: a missing terminator, an over-cap
     * or malformed entry, or trailing data past the terminator refuses the WHOLE block
     * with the live environment untouched. NULL out_old: the replaced store is freed. */
    rc = env_replace_from_block_utf16(cur, NewEnvironment, wchars, NULL);
    return rtl_env_status_from_env(rc);
}

NTSTATUS RtlCreateEnvironmentEx(void *SourceEnv, void **Environment, uint32_t Flags)
{
    struct task *cur;
    int rc;

    if (!Environment)
        return STATUS_INVALID_PARAMETER;
    *Environment = NULL;

    /* Translating a caller-supplied source block needs the trusted-snapshot boundary
     * TODO-22 s24 owns; refuse a non-NULL source rather than silently ignore it. */
    if (SourceEnv != NULL)
        return STATUS_NOT_SUPPORTED;

    /* Flag precedence: validate BEFORE acting so EMPTY cannot mask a malformed Flags.
     * (1) An unknown bit is STATUS_INVALID_PARAMETER. (2) TRANSLATE_FROM_OEM MODIFIES
     * TRANSLATE and is meaningless alone, so 0x2 without 0x1 is an incompatible
     * combination (STATUS_INVALID_PARAMETER), distinct from (3) a valid-but-unimplemented
     * TRANSLATE request (STATUS_NOT_SUPPORTED, never accept-and-ignore). */
    if ((Flags & ~(RTL_CREATE_ENVIRONMENT_TRANSLATE |
                   RTL_CREATE_ENVIRONMENT_TRANSLATE_FROM_OEM |
                   RTL_CREATE_ENVIRONMENT_EMPTY)) != 0u)
        return STATUS_INVALID_PARAMETER;
    if ((Flags & RTL_CREATE_ENVIRONMENT_TRANSLATE_FROM_OEM) != 0u &&
        (Flags & RTL_CREATE_ENVIRONMENT_TRANSLATE) == 0u)
        return STATUS_INVALID_PARAMETER;
    if ((Flags & (RTL_CREATE_ENVIRONMENT_TRANSLATE |
                  RTL_CREATE_ENVIRONMENT_TRANSLATE_FROM_OEM)) != 0u)
        return STATUS_NOT_SUPPORTED;

    if ((Flags & RTL_CREATE_ENVIRONMENT_EMPTY) != 0u) {
        rc = env_create_empty_block(Environment);
    } else {
        cur = task_current();
        if (!cur)
            return STATUS_INVALID_PARAMETER;
        rc = env_create_block(cur, NULL, 1, Environment);   /* Flags==0 -> clone current */
    }

    switch (rc) {
    case ENV_OK:          return STATUS_SUCCESS;
    case ENV_ERR_NOMEM:   return STATUS_NO_MEMORY;
    /* The environ outgrew ENV_CREATE_BLOCK_MAX_WCHARS -- a size failure (nothing was
     * rejected for policy), mapped as RtlCreateEnvironment maps the same case. */
    case ENV_ERR_NOSPACE: return STATUS_BUFFER_TOO_SMALL;
    default:              return rtl_env_status_from_env(rc);
    }
}
