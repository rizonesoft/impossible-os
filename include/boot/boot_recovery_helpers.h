/* ============================================================================
 * boot_recovery_helpers.h -- shared pure recovery helpers for bootloader +
 * kernel (post-EBS dwell deadline, load_kernel error classification, and
 * rollover-aware boot-history sequence window + slot selection).
 *
 * Header-only with standard C11 integer types (no UEFI or kernel typedefs) so
 * src/boot/uefi/bootx64.c, src/boot/uefi/boot_history.c,
 * src/kernel/main/boot_history.c, src/kernel/main/boot_health.c, and
 * SUITE=boot unit tests all execute the exact same production logic.
 * ========================================================================== */

#ifndef BOOT_RECOVERY_HELPERS_H
#define BOOT_RECOVERY_HELPERS_H

/* ---- Shared BOOT_ERR_* registry values (pinned to efi.h by _Static_assert
 * in src/boot/uefi/bootx64.c) --------------------------------------------- */
#define BOOT_REC_ERR_ELF_CORRUPT        0x0001u
#define BOOT_REC_ERR_KERNEL_NOT_FOUND   0x0003u
#define BOOT_REC_ERR_ALLOC_FAIL         0x0008u
#define BOOT_REC_ERR_MMAP_GEOMETRY      0x0009u
#define BOOT_REC_ERR_MMAP_GETMAP_FAIL   0x000Au
#define BOOT_REC_ERR_KERNEL_ACCESS      0x001Bu

/* EFI_STATUS codes (UEFI 2.10 Appendix D, 64-bit high-bit error encoding). */
#define BOOT_REC_EFI_ERR_BIT            0x8000000000000000ULL
#define BOOT_REC_EFI_OUT_OF_RESOURCES   (BOOT_REC_EFI_ERR_BIT | 9ULL)
#define BOOT_REC_EFI_NOT_FOUND          (BOOT_REC_EFI_ERR_BIT | 14ULL)
#define BOOT_REC_EFI_ACCESS_DENIED      (BOOT_REC_EFI_ERR_BIT | 15ULL)
#define BOOT_REC_EFI_SECURITY_VIOLATION (BOOT_REC_EFI_ERR_BIT | 26ULL)

/* ---- 1. Post-EBS error dwell with calibrated TSC deadline --------------- */

/* Calibration sanity bounds [100 MHz .. 10 GHz]. Outside this range (including
 * 0 when pre-EBS calibration was unavailable), use conservative bounded
 * fallbacks that neither cut short a healthy 10s dwell at 3-4 GHz nor hang. */
#define BOOT_POST_EBS_TSC_MIN_HZ        100000000ULL
#define BOOT_POST_EBS_TSC_MAX_HZ        10000000000ULL
/* Uncalibrated: 6e9 ticks a second (a 6 GHz TSC's second, so no real clock
 * is cut short), scaled by the seconds asked for; 60e9 for the 10 s dwell. */
#define BOOT_POST_EBS_FALLBACK_TICKS_PER_S 6000000000ULL
#define BOOT_POST_EBS_FALLBACK_DEADLINE (10ULL * BOOT_POST_EBS_FALLBACK_TICKS_PER_S)
#define BOOT_POST_EBS_FALLBACK_THROTTLE 300000000ULL
#define BOOT_POST_EBS_DEADLINE_SLACK_S  2ULL


/* The fatal dwell takes the calibrated rate as measured, from either source.
 * A rate measured against UEFI Stall can only read high (Stall guarantees a
 * MINIMUM delay, UEFI 2.10 section 7.5.2), so it never shortens the nominal
 * dwell; an overrun of k lengthens it k times, and a rate past
 * BOOT_POST_EBS_TSC_MAX_HZ falls to the bounded fallback deadline. */

enum boot_post_ebs_dwell_exit {
    BOOT_DWELL_WALL_OK       = 0,  /* GetTime advanced by wall_secs */
    BOOT_DWELL_TSC_DEADLINE  = 1,  /* TSC deadline expired (e.g. frozen RTC) */
    BOOT_DWELL_FALLBACK_DONE = 2,  /* GetTime unavailable/failed/rollover; TSC cap reached */
    BOOT_DWELL_TSC_STALLED   = 3,  /* the TSC stopped advancing: no deadline can be measured */
};

/* Consecutive identical TSC reads after which the dwell takes the counter as
 * stopped and returns, so the caller still reaches ResetSystem. A running TSC
 * advances between any two reads; a million repeats is well past any
 * hypervisor that briefly holds it. */
#define BOOT_DWELL_TSC_STALL_READS 1000000u

/* Return 0 on success with *out_sec_of_day set to hour*3600 + min*60 + sec,
 * or non-zero on firmware error / unavailable RuntimeServices. */
typedef int (*boot_dwell_gettime_fn)(void *ctx, unsigned long long *out_sec_of_day);
typedef unsigned long long (*boot_dwell_rdtsc_fn)(void *ctx);
typedef void (*boot_dwell_pause_fn)(void *ctx);

static inline unsigned long long
boot_post_ebs_dwell_deadline_ticks(unsigned long long tsc_freq_hz,
                                   unsigned long long wall_secs)
{
    if (tsc_freq_hz >= BOOT_POST_EBS_TSC_MIN_HZ &&
        tsc_freq_hz <= BOOT_POST_EBS_TSC_MAX_HZ) {
        return tsc_freq_hz * (wall_secs + BOOT_POST_EBS_DEADLINE_SLACK_S);
    }
    /* A wait for the rest of a cut-short dwell is bounded by what remains,
     * not by a full ten seconds' fallback. */
    return wall_secs * BOOT_POST_EBS_FALLBACK_TICKS_PER_S;
}

static inline unsigned long long
boot_post_ebs_dwell_min_ticks(unsigned long long tsc_freq_hz,
                              unsigned long long wall_secs)
{
    if (tsc_freq_hz >= BOOT_POST_EBS_TSC_MIN_HZ &&
        tsc_freq_hz <= BOOT_POST_EBS_TSC_MAX_HZ) {
        return tsc_freq_hz * wall_secs;
    }
    return 0ULL;
}

static inline unsigned long long
boot_post_ebs_dwell_throttle_ticks(unsigned long long tsc_freq_hz)
{
    if (tsc_freq_hz >= BOOT_POST_EBS_TSC_MIN_HZ &&
        tsc_freq_hz <= BOOT_POST_EBS_TSC_MAX_HZ) {
        return tsc_freq_hz / 10ULL;
    }
    return BOOT_POST_EBS_FALLBACK_THROTTLE;
}

/* Run the post-EBS error dwell with BOTH a wall-clock target (wall_secs via
 * GetTime, throttled to ~10 Hz) AND calibrated TSC bounds derived from
 * pre-EBS tsc_freq_hz. Guarantees:
 *   - A healthy RTC completes at least wall_secs even when starting just
 *     before an RTC second transition (requires both RTC advance and
 *     calibrated min_ticks), without premature cutoff (deadline has +2s slack).
 *   - A frozen RTC that keeps returning success with the same second exits
 *     once the TSC deadline expires and returns to the caller for ResetSystem.
 *   - A GetTime error or midnight rollover finishes only the remaining TSC
 *     budget rather than starting a second full spin. */
static inline int
boot_post_ebs_dwell_run(boot_dwell_gettime_fn get_time_fn,
                        boot_dwell_rdtsc_fn rdtsc_fn,
                        boot_dwell_pause_fn pause_fn,
                        void *ctx,
                        unsigned long long tsc_freq_hz,
                        unsigned long long wall_secs)
{
    if (!rdtsc_fn)
        return BOOT_DWELL_FALLBACK_DONE;

    unsigned long long min_ticks = boot_post_ebs_dwell_min_ticks(tsc_freq_hz, wall_secs);
    unsigned long long deadline = boot_post_ebs_dwell_deadline_ticks(tsc_freq_hz, wall_secs);
    /* The slack in a calibrated deadline is for RTC polling; with no RTC the
     * TSC alone times the dwell, and a calibrated rate can only read high,
     * so wall_secs of ticks never shortens it. */
    if (!get_time_fn && min_ticks > 0ULL)
        deadline = min_ticks;
    unsigned long long throttle = boot_post_ebs_dwell_throttle_ticks(tsc_freq_hz);
    unsigned long long tsc_start = rdtsc_fn(ctx);
    unsigned long long s0 = 0ULL;
    unsigned long long last_tsc = tsc_start;
    unsigned int same_reads = 0u;

/* Read the TSC for the dwell, returning BOOT_DWELL_TSC_STALLED from the dwell
 * once it has repeated one value BOOT_DWELL_TSC_STALL_READS times running. */
#define BOOT_DWELL_READ_TSC(dst)                                        \
    do {                                                                \
        (dst) = rdtsc_fn(ctx);                                          \
        if ((dst) == last_tsc) {                                        \
            if (++same_reads >= BOOT_DWELL_TSC_STALL_READS)             \
                return BOOT_DWELL_TSC_STALLED;                          \
        } else {                                                        \
            last_tsc = (dst);                                           \
            same_reads = 0u;                                            \
        }                                                               \
    } while (0)

    if (get_time_fn && get_time_fn(ctx, &s0) == 0) {
        for (;;) {
            unsigned long long throttle_start, now;
            BOOT_DWELL_READ_TSC(throttle_start);
            now = throttle_start;

            if (now - tsc_start >= deadline)
                return BOOT_DWELL_TSC_DEADLINE;

            for (;;) {
                if (pause_fn)
                    pause_fn(ctx);
                BOOT_DWELL_READ_TSC(now);
                if (now - tsc_start >= deadline)
                    return BOOT_DWELL_TSC_DEADLINE;
                if (now - throttle_start >= throttle)
                    break;
            }

            unsigned long long sn = 0ULL;
            if (get_time_fn(ctx, &sn) != 0)
                break;  /* runtime service failed -- fall through to remaining TSC cap */
            if (sn < s0)
                break;  /* midnight rollover -- fall through to remaining TSC cap */
            /* wall_secs + 1 whole-second transitions prove wall_secs elapsed
             * whatever the TSC says: the calibration comes from a UEFI Stall,
             * which guarantees only a MINIMUM delay, so an overrunning Stall
             * inflates tsc_freq_hz and with it min_ticks. Without this exit a
             * 4x overrun held a healthy clock's ten-second dwell for forty. */
            if (sn >= s0 + wall_secs + 1ULL)
                return BOOT_DWELL_WALL_OK;
            if (min_ticks > 0ULL) {
                unsigned long long t_now;
                BOOT_DWELL_READ_TSC(t_now);
                if (sn >= s0 + wall_secs && (t_now - tsc_start) >= min_ticks)
                    return BOOT_DWELL_WALL_OK;
            } else {
                /* Uncalibrated TSC: initial subsecond of s0 is unknown (up to 0.99s),
                 * so require one extra whole-second transition to guarantee >= wall_secs. */
                if (sn >= s0 + wall_secs + 1ULL)
                    return BOOT_DWELL_WALL_OK;
            }
        }
    }

    /* Remaining-budget TSC spin (capped at the same tsc_start + deadline). */
    for (;;) {
        unsigned long long now;
        BOOT_DWELL_READ_TSC(now);
        if (now - tsc_start >= deadline)
            return BOOT_DWELL_FALLBACK_DONE;
        if (pause_fn)
            pause_fn(ctx);
    }
#undef BOOT_DWELL_READ_TSC
}

/* ---- 2. load_kernel error reason classification ------------------------- */

/* Map an EFI_STATUS from opening the kernel volume/file to its BOOT_ERR_*
 * registry code. Reserves BOOT_REC_ERR_KERNEL_NOT_FOUND strictly for confirmed
 * absence (EFI_NOT_FOUND); policy/access/media denials map to
 * BOOT_REC_ERR_KERNEL_ACCESS and out-of-resources maps to
 * BOOT_REC_ERR_ALLOC_FAIL. */
static inline unsigned int
boot_load_err_from_open_status(unsigned long long efi_status)
{
    if (efi_status == BOOT_REC_EFI_NOT_FOUND)
        return BOOT_REC_ERR_KERNEL_NOT_FOUND;
    if (efi_status == BOOT_REC_EFI_OUT_OF_RESOURCES)
        return BOOT_REC_ERR_ALLOC_FAIL;
    return BOOT_REC_ERR_KERNEL_ACCESS;
}

/* Map a firmware file I/O failure (GetInfo / Read / SetPosition) vs a
 * short/truncated response on an otherwise successful firmware call. */
static inline unsigned int
boot_load_err_from_io_status(unsigned long long efi_status, int short_read)
{
    if (short_read)
        return BOOT_REC_ERR_ELF_CORRUPT;
    if (efi_status == BOOT_REC_EFI_OUT_OF_RESOURCES)
        return BOOT_REC_ERR_ALLOC_FAIL;
    return BOOT_REC_ERR_KERNEL_ACCESS;
}

/* Retain a single winning EFI_STATUS across fallback volume search so the
 * returned EFI_STATUS and derived BOOT_ERR_* code always describe the exact
 * same failure (OUT_OF_RESOURCES > other non-NOT_FOUND > NOT_FOUND). */
static inline unsigned long long
boot_load_status_merge_search(unsigned long long current_status,
                              unsigned long long efi_status)
{
    if (efi_status == BOOT_REC_EFI_NOT_FOUND)
        return current_status;
    if (current_status == BOOT_REC_EFI_NOT_FOUND ||
        efi_status == BOOT_REC_EFI_OUT_OF_RESOURCES)
        return efi_status;
    return current_status;
}

static inline const char *
boot_load_err_detail(unsigned int err_code)
{
    switch (err_code) {
        case BOOT_REC_ERR_KERNEL_NOT_FOUND:
            return "The requested kernel image was not found.";
        case BOOT_REC_ERR_ELF_CORRUPT:
            return "The kernel ELF image is malformed or failed bounds checks.";
        case BOOT_REC_ERR_ALLOC_FAIL:
            return "Could not allocate or claim memory for the kernel image.";
        case BOOT_REC_ERR_MMAP_GETMAP_FAIL:
            return "UEFI GetMemoryMap failed while preparing kernel memory.";
        case BOOT_REC_ERR_MMAP_GEOMETRY:
            return "UEFI GetMemoryMap returned invalid memory-map geometry.";
        case BOOT_REC_ERR_KERNEL_ACCESS:
            return "Access, policy, or media I/O error while reading the kernel image.";
        default:
            return "The kernel ELF could not be loaded from boot media.";
    }
}

/* ---- 3. Rollover-aware boot-history sequence window + slot selection ---- */

enum boot_history_read_state {
    BOOT_HIST_READ_OK        = 0,  /* variable read and validated */
    BOOT_HIST_READ_ABSENT    = 1,  /* confirmed absent (EFI_NOT_FOUND) */
    BOOT_HIST_READ_REPAIRED  = 2,  /* malformed size/attrs; delete succeeded */
    BOOT_HIST_READ_ERROR     = 3,  /* operational read failure; do not mutate */
    BOOT_HIST_READ_MALFORMED = 4,  /* malformed size/attrs; not yet deleted */
};

/* Sequence space is [1 .. 0xFFFFFFFF]; 0 is reserved as the empty-slot
 * sentinel. After 0xFFFFFFFF, the next sequence wraps directly to 1. */
static inline unsigned int
boot_history_next_seq(unsigned int seq)
{
    unsigned int next = seq + 1u;
    return (next == 0u) ? 1u : next;
}

/* Steps behind `committed_seq` in the circular sequence space [1 .. 0xFFFFFFFF].
 * Returns 0xFFFFFFFFu when either input is 0 (empty/uncommitted sentinel). */
static inline unsigned int
boot_history_seq_age(unsigned int seq, unsigned int committed_seq)
{
    if (seq == 0u || committed_seq == 0u)
        return 0xFFFFFFFFu;
    if (seq <= committed_seq)
        return committed_seq - seq;
    /* Wrapped: seq is near 0xFFFFFFFF and committed_seq wrapped past 1.
     * Number of steps from seq -> 0xFFFFFFFF is (0xFFFFFFFFu - seq), plus
     * `committed_seq` steps from 1 .. committed_seq (since 0 is skipped). */
    return (0xFFFFFFFFu - seq) + committed_seq;
}

/* True iff `seq` belongs to the committed ring window of size `ring_len`
 * ending at `committed_seq` (age in [0, ring_len - 1]). Rejects 0, any torn
 * uncommitted entry ahead of `committed_seq` (even across 0xFFFFFFFF -> 1),
 * and any stale entry older than `ring_len` boots. */
static inline int
boot_history_seq_in_window(unsigned int seq, unsigned int committed_seq,
                           unsigned int ring_len)
{
    if (seq == 0u || committed_seq == 0u || ring_len == 0u)
        return 0;
    return boot_history_seq_age(seq, committed_seq) < ring_len;
}

/* Choose the ring slot to write `new_seq` into, given the current slot
 * sequence numbers and the last committed cookie `committed_seq`:
 *   1. Reuse a slot already holding `new_seq` (retry after a torn cookie write
 *      must not destroy a second committed entry).
 *   2. Prefer the legacy modulo slot (`new_seq % ring_len`) whenever it is
 *      empty or outside the committed window so pre-rollover stores remain
 *      byte-for-byte compatible with older `seq % 8` writers.
 *   3. Use the first empty slot (`seqs[i] == 0`).
 *   4. Evict the first expired or uncommitted slot outside the committed window.
 *   5. Evict the oldest committed slot (largest `boot_history_seq_age`).
 * Preserves all (ring_len - 1) newest committed entries across 0xFFFFFFFF -> 1
 * rollover instead of `new_seq % 8` overwriting slot 1 (UINT32_MAX - 6). */
static inline unsigned int
boot_history_pick_slot(const unsigned int *seqs, unsigned int ring_len,
                       unsigned int committed_seq, unsigned int new_seq)
{
    unsigned int i;

    if (!seqs || ring_len == 0u)
        return 0u;

    for (i = 0u; i < ring_len; i++) {
        if (seqs[i] == new_seq)
            return i;
    }

    unsigned int pref = new_seq % ring_len;
    if (seqs[pref] == 0u ||
        !boot_history_seq_in_window(seqs[pref], committed_seq, ring_len)) {
        return pref;
    }

    for (i = 0u; i < ring_len; i++) {
        if (seqs[i] == 0u)
            return i;
    }
    for (i = 0u; i < ring_len; i++) {
        if (!boot_history_seq_in_window(seqs[i], committed_seq, ring_len))
            return i;
    }

    unsigned int oldest_idx = 0u;
    unsigned int oldest_age = boot_history_seq_age(seqs[0], committed_seq);
    for (i = 1u; i < ring_len; i++) {
        unsigned int age = boot_history_seq_age(seqs[i], committed_seq);
        if (age > oldest_age) {
            oldest_age = age;
            oldest_idx = i;
        }
    }
    return oldest_idx;
}

/* Decide whether an append may proceed after reading both NVRAM variables:
 *   - Returns 0 (abort, skip both writes) on any operational read failure so
 *     a transient GetVariable error never overwrites a good persisted ring or
 *     rewinds BootHistorySeq.
 *   - When BootHistorySeq was confirmed absent, repaired, or zero, clears the
 *     in-memory ring (`*out_clear_ring = 1`) before starting at sequence 1 so
 *     surviving high-sequence slots from an uncommitted history cannot become
 *     visible once cookie 1 commits.
 *   - Otherwise advances the sequence and selects the slot via
 *     boot_history_pick_slot(). */
static inline int
boot_history_prepare_append(enum boot_history_read_state seq_state,
                            enum boot_history_read_state ring_state,
                            unsigned int committed_seq,
                            unsigned int *ring_seqs,
                            unsigned int ring_len,
                            unsigned int *out_new_seq,
                            unsigned int *out_slot,
                            int *out_clear_ring)
{
    unsigned int i;

    if (out_clear_ring)
        *out_clear_ring = 0;
    if (!ring_seqs || ring_len == 0u || !out_new_seq || !out_slot)
        return 0;
    if (seq_state == BOOT_HIST_READ_ERROR || ring_state == BOOT_HIST_READ_ERROR ||
        seq_state == BOOT_HIST_READ_MALFORMED || ring_state == BOOT_HIST_READ_MALFORMED)
        return 0;

    if (seq_state != BOOT_HIST_READ_OK || committed_seq == 0u) {
        committed_seq = 0u;
        for (i = 0u; i < ring_len; i++)
            ring_seqs[i] = 0u;
        if (out_clear_ring)
            *out_clear_ring = 1;
    }

    /* One slot per sequence, the first, as the reader keeps it. A later copy
     * is freed BEFORE the slot is chosen: otherwise a full ring holding a
     * duplicate evicts its oldest unique entry while the expendable copy
     * survives, and that entry is lost for good. */
    for (i = 1u; i < ring_len; i++) {
        unsigned int j;
        if (ring_seqs[i] == 0u)
            continue;
        for (j = 0u; j < i; j++) {
            if (ring_seqs[j] == ring_seqs[i]) {
                ring_seqs[i] = 0u;
                break;
            }
        }
    }

    unsigned int new_seq = boot_history_next_seq(committed_seq);
    unsigned int slot = boot_history_pick_slot(ring_seqs, ring_len, committed_seq, new_seq);

    /* Drop every other slot outside the committed window: an expired entry,
     * or an uncommitted one AHEAD of the cookie. A second slot already
     * holding new_seq is the second kind, and left in place it would commit
     * beside the one written here and read back as two entries for one boot.
     * Both callers zero each slot whose sequence this sets to 0. */
    for (i = 0u; i < ring_len; i++) {
        if (i != slot && ring_seqs[i] != 0u &&
            !boot_history_seq_in_window(ring_seqs[i], committed_seq, ring_len))
            ring_seqs[i] = 0u;
    }
    *out_new_seq = new_seq;
    *out_slot = slot;
    return 1;
}

/* ---- GetMemoryMap buffer sizing and result check (the loader's
 * get_memory_map) ---------------------------------------------------------- */

/* Largest descriptor stride accepted. The spec lets the stride grow past
 * sizeof(EFI_MEMORY_DESCRIPTOR) for future fields; a page is far beyond any. */
#define BOOT_MMAP_DESC_SIZE_MAX 4096u
/* sizeof(EFI_MEMORY_DESCRIPTOR) in UEFI 2.10: Type, pad, Physical/Virtual
 * start, NumberOfPages, Attribute. Pinned against efi.h in bootx64.c. */
#define BOOT_MMAP_DESC_SIZE_MIN 40u
/* Headroom added to each size, in descriptors: the pool allocation and the
 * loader's later allocations (boot stack, handoff page, arena) split ranges
 * and add descriptors, and BOOT_EBS_SLACK_DESCS must still be spare for the
 * ExitBootServices retry, because the buffer is the only one the map ever
 * has. Counted at the largest stride accepted, not the size probe's, which
 * firmware may leave unwritten: at a 1024-byte stride a byte count sized for
 * 48-byte descriptors left four spare and halted the boot. */
#define BOOT_MMAP_SLACK_DESCS   88u
#define BOOT_MMAP_FETCH_SLACK   (BOOT_MMAP_SLACK_DESCS * BOOT_MMAP_DESC_SIZE_MAX)

/* The buffer to allocate for a map the firmware says needs `need` bytes:
 * 0 when `need` is 0 or the headroom would overflow. */
static inline unsigned long long
boot_mmap_capacity(unsigned long long need)
{
    if (need == 0ULL || need > ~0ULL - BOOT_MMAP_FETCH_SLACK)
        return 0ULL;
    return need + BOOT_MMAP_FETCH_SLACK;
}

/* The buffer for a map read that is used and freed before ExitBootServices
 * (the TPM log extent, the PT_LOAD policy snapshot): a page of slack for the
 * allocation's own split, and the fetch loop sizes again if the map outgrew
 * it. Only the EBS buffer carries the descriptor reserve above. */
#define BOOT_MMAP_TEMP_SLACK    4096u
static inline unsigned long long
boot_mmap_temp_capacity(unsigned long long need)
{
    if (need == 0ULL || need > ~0ULL - BOOT_MMAP_TEMP_SLACK)
        return 0ULL;
    return need + BOOT_MMAP_TEMP_SLACK;
}

/* The parent of `child` among `n` candidate parents, from the firmware's
 * child records: has(ctx, i, child) is 1 when record i names `child`, 0 when
 * it does not, -1 when it could not be read. FOUND sets *out_index to the
 * one parent; AMBIGUOUS when two distinct parents name it; UNKNOWN when one
 * record was unreadable, because it may be a second parent even beside a
 * match; NONE when the records name no parent. A candidate equal to
 * `child` is skipped. Each record is asked once. */
#define BOOT_PARENT_FOUND     0
#define BOOT_PARENT_NONE      1
#define BOOT_PARENT_AMBIGUOUS 2
#define BOOT_PARENT_UNKNOWN   3
typedef int (*boot_child_rec_fn)(void *ctx, unsigned long i, const void *child);
static inline int boot_parent_resolve(unsigned long n, const void *const *parents,
                                      boot_child_rec_fn has, void *ctx, const void *child,
                                      unsigned long *out_index)
{
    unsigned long i, idx = 0;
    const void *parent = (const void *)0;
    int matches = 0, failed = 0;

    for (i = 0; i < n; i++) {
        int r;

        if (parents[i] == child)
            continue;
        r = has(ctx, i, child);
        if (r == 1) {
            if (parent != parents[i])
                matches++;
            parent = parents[i];
            idx = i;
        } else if (r < 0) {
            failed = 1;
        }
    }
    if (matches > 1)
        return BOOT_PARENT_AMBIGUOUS;
    if (failed)
        return BOOT_PARENT_UNKNOWN;
    if (matches == 1) {
        if (out_index)
            *out_index = idx;
        return BOOT_PARENT_FOUND;
    }
    return BOOT_PARENT_NONE;
}

/* Whether a successful GetMemoryMap into a `capacity`-byte buffer, returning
 * `got` bytes of `desc_size`-byte descriptors, describes a whole number of
 * sane descriptors inside that buffer. A firmware claiming more bytes than it
 * was given would have the loader read past the allocation. */
static inline int
boot_mmap_fetch_ok(unsigned long long desc_size, unsigned long long got,
                   unsigned long long capacity)
{
    if (desc_size < BOOT_MMAP_DESC_SIZE_MIN || desc_size > BOOT_MMAP_DESC_SIZE_MAX)
        return 0;
    return got != 0ULL && got <= capacity && got % desc_size == 0ULL;
}

/* Spare descriptors a map read must leave in its buffer before the first
 * ExitBootServices attempt, so the retry can read a map that grew by a few
 * splits into the same buffer with GetMemoryMap alone (the Linux EFI stub
 * keeps 8 slack slots for the same reason). */
#define BOOT_EBS_SLACK_DESCS    8u
/* Whether a map of `got` bytes of `desc_size`-byte descriptors leaves at
 * least BOOT_EBS_SLACK_DESCS spare descriptors in a `capacity`-byte buffer. */
static inline int
boot_mmap_headroom_ok(unsigned long long desc_size, unsigned long long got,
                      unsigned long long capacity)
{
    if (desc_size == 0ULL || got > capacity)
        return 0;
    return (capacity - got) / desc_size >= BOOT_EBS_SLACK_DESCS;
}

/* ---- TSC calibration against the ACPI PM timer ---------------------------
 * The PM timer runs at 3.579545 MHz on its own crystal (ACPI 6.5 section
 * 4.8.3.3), so it measures the TSC independently of UEFI Stall, which
 * guarantees only a minimum delay and can overrun on every sample. */

#define BOOT_PM_TIMER_HZ            3579545ULL
#define BOOT_FADT_OFF_PM_TMR_BLK    76u   /* UINT32 I/O port */
#define BOOT_FADT_OFF_PM_TMR_LEN    91u   /* UINT8, 4 when present */
#define BOOT_FADT_OFF_FLAGS         112u  /* UINT32 */
#define BOOT_FADT_OFF_X_PM_TMR_BLK  208u  /* Generic Address Structure, 12 bytes */
#define BOOT_FADT_FLAG_TMR_VAL_EXT  (1u << 8)
#define BOOT_FADT_FLAG_HW_REDUCED   (1u << 20)
#define BOOT_ACPI_GAS_SYSTEM_MEMORY 0u
#define BOOT_ACPI_GAS_SYSTEM_IO     1u

static inline unsigned long long
boot_le_read(const unsigned char *p, unsigned int n)
{
    unsigned long long v = 0ULL;
    while (n-- > 0u)
        v = (v << 8) | p[n];
    return v;
}

/* Whether every byte of [addr, addr + len) is mapped present under the
 * x86-64 page tables rooted at `cr3` with `levels` paging levels (4, or 5 with
 * CR4.LA57). `rd` reads one 8-byte entry at a physical address. A 1 GiB or
 * 2 MiB leaf (PS set at the PDPT or PD level) covers its whole range.
 *
 * The loader runs pre-EBS under firmware page tables, and firmware-published
 * pointers (the ACPI RSDP and its tables, SMBIOS, FPDT) can name an address
 * those tables leave unmapped: a stale XSDT entry, or a table whose declared
 * length runs into an unmapped page. Reading one faults with no handler.
 * Checking presence first turns that into "table absent". Addresses above the
 * lower canonical half, a zero or wrapping range, and a range over
 * BOOT_PT_CHECK_MAX_BYTES are refused. */
#define BOOT_PT_CHECK_MAX_BYTES (16ULL << 20)
#define BOOT_PT_ADDR_MASK       0x000FFFFFFFFFF000ULL
#define BOOT_PT_PRESENT         0x1ULL
#define BOOT_PT_PS              0x80ULL

typedef unsigned long long (*boot_pt_read_fn)(unsigned long long phys, void *ctx);

/* The ACPI version an RSDP is PROVEN usable at, given that its first
 * `readable` bytes are mapped (ACPI 6.5 section 5.2.5.3): 0 when the 20-byte
 * ACPI 1.0 part is not readable, signed "RSD PTR " and checksummed; 2 when
 * the revision is 2 or later and the whole 36-byte structure is readable,
 * declares length 36, passes the extended checksum and names an XSDT; 1
 * otherwise, which is the RSDT through the 20-byte part. */
#define BOOT_RSDP_V1_LEN 20u
#define BOOT_RSDP_V2_LEN 36u

static inline unsigned int
boot_acpi_rsdp_usable_version(const unsigned char *r, unsigned long long readable)
{
    static const char sig[8] = { 'R', 'S', 'D', ' ', 'P', 'T', 'R', ' ' };
    unsigned int i, len;
    unsigned char sum = 0;
    unsigned long long xsdt = 0ULL;

    if (!r || readable < BOOT_RSDP_V1_LEN)
        return 0u;
    for (i = 0; i < 8u; i++) {
        if (r[i] != (unsigned char)sig[i])
            return 0u;
    }
    for (i = 0; i < BOOT_RSDP_V1_LEN; i++)
        sum = (unsigned char)(sum + r[i]);
    if (sum != 0u)
        return 0u;
    if (r[15] < 2u || readable < BOOT_RSDP_V2_LEN)
        return 1u;
    len = (unsigned int)r[20] | ((unsigned int)r[21] << 8) |
          ((unsigned int)r[22] << 16) | ((unsigned int)r[23] << 24);
    if (len != BOOT_RSDP_V2_LEN)
        return 1u;
    for (sum = 0, i = 0; i < BOOT_RSDP_V2_LEN; i++)
        sum = (unsigned char)(sum + r[i]);
    for (i = 0; i < 8u; i++)
        xsdt |= (unsigned long long)r[24u + i] << (8u * i);
    return (sum == 0u && xsdt != 0ULL) ? 2u : 1u;
}

/* How many bytes from addr, at most len, are mapped present before the first
 * page that is not: len when the whole range is readable, 0 when its first
 * byte is not (or the arguments are refused as above). A parser whose input
 * size is only an upper bound (the SMBIOS 3 structure table maximum) walks
 * this prefix rather than demanding the whole bound be mapped. */
static inline unsigned long long
boot_pt_readable_prefix(unsigned long long cr3, unsigned int levels,
                        unsigned long long addr, unsigned long long len,
                        boot_pt_read_fn rd, void *ctx)
{
    unsigned long long cur, end;

    if (!rd || (levels != 4u && levels != 5u) || len == 0ULL ||
        len > BOOT_PT_CHECK_MAX_BYTES || addr > ~0ULL - len)
        return 0ULL;
    end = addr + len;
    if ((end - 1ULL) >> (11u + 9u * levels))
        return 0ULL;   /* outside the lower canonical half */
    for (cur = addr; cur < end;) {
        unsigned long long table = cr3 & BOOT_PT_ADDR_MASK, span = 0ULL;
        unsigned int lvl;

        for (lvl = levels; lvl >= 1u; lvl--) {
            unsigned int shift = 12u + 9u * (lvl - 1u);
            unsigned long long e = rd(table + ((cur >> shift) & 0x1FFULL) * 8ULL, ctx);

            if (!(e & BOOT_PT_PRESENT))
                return cur - addr;
            if (lvl == 1u || ((lvl == 2u || lvl == 3u) && (e & BOOT_PT_PS))) {
                span = 1ULL << shift;
                break;
            }
            table = e & BOOT_PT_ADDR_MASK;
        }
        cur = (cur | (span - 1ULL)) + 1ULL;
    }
    return len;
}

static inline int
boot_pt_range_present(unsigned long long cr3, unsigned int levels,
                      unsigned long long addr, unsigned long long len,
                      boot_pt_read_fn rd, void *ctx)
{
    return len != 0ULL &&
           boot_pt_readable_prefix(cr3, levels, addr, len, rd, ctx) == len;
}

/* The Firmware Basic Boot Performance Table (ACPI 6.5 section 5.2.24.9):
 * an 8-byte header ("FBPT", UINT32 length covering header and records),
 * then performance records, each {UINT16 type, UINT8 length, UINT8 revision}.
 * Returns the offset of the first Firmware Basic Boot Performance Data
 * record (type 2, at least BOOT_FBPT_BASIC_MIN_LEN bytes) that
 * lies wholly inside both the declared length and `avail`, or 0 when there
 * is none or the table is malformed (bad signature, a record shorter than
 * its own header, or one running past the table). */
#define BOOT_FBPT_HDR_LEN        8u
#define BOOT_FBPT_REC_BASIC      0x0002u
#define BOOT_FBPT_BASIC_MIN_LEN  48u
#define BOOT_FBPT_MAX_BYTES      65536u

/* The five timestamps of a basic boot record (reset end, loader load start,
 * loader start, ExitBootServices entry, ExitBootServices exit), little-endian
 * UINT64s at offsets 8, 16, 24, 32 and 40 (ACPI 6.5 Table 5.112). */
#define BOOT_FBPT_BASIC_FIELDS 5u

static inline void
boot_fbpt_basic_read(const unsigned char *rec, unsigned long long out[BOOT_FBPT_BASIC_FIELDS])
{
    unsigned int f, b;

    for (f = 0; f < BOOT_FBPT_BASIC_FIELDS; f++) {
        unsigned long long v = 0ULL;

        for (b = 0; b < 8u; b++)
            v |= (unsigned long long)rec[8u + f * 8u + b] << (8u * b);
        out[f] = v;
    }
}

static inline unsigned int
boot_fbpt_find_basic(const unsigned char *t, unsigned int avail)
{
    unsigned int len, off;

    if (!t || avail < BOOT_FBPT_HDR_LEN ||
        t[0] != 'F' || t[1] != 'B' || t[2] != 'P' || t[3] != 'T')
        return 0u;
    len = (unsigned int)t[4] | ((unsigned int)t[5] << 8) |
          ((unsigned int)t[6] << 16) | ((unsigned int)t[7] << 24);
    if (len < BOOT_FBPT_HDR_LEN || len > avail)
        return 0u;
    for (off = BOOT_FBPT_HDR_LEN; off + 4u <= len;) {
        unsigned int type = (unsigned int)t[off] | ((unsigned int)t[off + 1u] << 8);
        unsigned int rlen = t[off + 2u];

        if (rlen < 4u || rlen > len - off)
            return 0u;
        if (type == BOOT_FBPT_REC_BASIC && rlen >= BOOT_FBPT_BASIC_MIN_LEN)
            return off;
        off += rlen;
    }
    return 0u;
}

/* Where a FADT of `len` bytes puts the PM timer: *out_port is an I/O port
 * (1..0xFFFF) and *out_bits the counter width. X_PM_TMR_BLK supersedes the
 * legacy PM_TMR_BLK when it names an I/O port (ACPI 6.5 Table 5.6); an
 * extended block in any other address space falls back to the legacy port.
 *
 * A memory-mapped PM timer is never used. The loader has no way to read a
 * firmware-named physical address that is certain not to fault: the UEFI
 * memory map says nothing about the page-table mapping, attributes such as
 * EFI_MEMORY_RP mark pages non-present, and the address itself may be stale.
 * Three review rounds each found a new way such a read could fault before any
 * fallback. A port read cannot fault, x86 platforms that are not
 * hardware-reduced provide the port, and calibration without one falls back
 * to UEFI Stall. Returns 0 when there is no port: hardware-reduced ACPI, a
 * table too short for the flags, or no block that qualifies. */
static inline int
boot_fadt_pm_timer(const unsigned char *fadt, unsigned long long len,
                   unsigned int *out_port, unsigned int *out_bits)
{
    unsigned int flags;

    if (!fadt || !out_port || !out_bits || len < BOOT_FADT_OFF_FLAGS + 4u)
        return 0;
    flags = (unsigned int)boot_le_read(fadt + BOOT_FADT_OFF_FLAGS, 4u);
    if (flags & BOOT_FADT_FLAG_HW_REDUCED)
        return 0;
    *out_bits = (flags & BOOT_FADT_FLAG_TMR_VAL_EXT) ? 32u : 24u;
    if (len >= BOOT_FADT_OFF_X_PM_TMR_BLK + 12u &&
        fadt[BOOT_FADT_OFF_X_PM_TMR_BLK] == BOOT_ACPI_GAS_SYSTEM_IO) {
        unsigned long long x_port = boot_le_read(fadt + BOOT_FADT_OFF_X_PM_TMR_BLK + 4u, 8u);
        if (x_port != 0ULL && x_port <= 0xFFFFULL) {
            *out_port = (unsigned int)x_port;
            return 1;
        }
    }
    if (fadt[BOOT_FADT_OFF_PM_TMR_LEN] == 4u) {
        unsigned long long port = boot_le_read(fadt + BOOT_FADT_OFF_PM_TMR_BLK, 4u);
        if (port != 0ULL && port <= 0xFFFFULL) {
            *out_port = (unsigned int)port;
            return 1;
        }
    }
    return 0;
}

/* Ticks from `prev` to `now` on a `bits`-wide wrapping counter. */
static inline unsigned long long
boot_pm_ticks(unsigned int prev, unsigned int now, unsigned int bits)
{
    unsigned long long mask = (bits >= 32u) ? 0xFFFFFFFFULL : ((1ULL << bits) - 1ULL);
    return ((unsigned long long)now - (unsigned long long)prev) & mask;
}

/* The TSC rate implied by `tsc_delta` TSC ticks over `pm_delta` PM-timer
 * ticks, or 0 when either is 0 or the product would overflow. */
static inline unsigned long long
boot_tsc_hz_from_pm(unsigned long long tsc_delta, unsigned long long pm_delta)
{
    if (tsc_delta == 0ULL || pm_delta == 0ULL || tsc_delta > ~0ULL / BOOT_PM_TIMER_HZ)
        return 0ULL;
    return tsc_delta * BOOT_PM_TIMER_HZ / pm_delta;
}

/* One calibration sample's TSC reads: before and after the PM read that
 * starts the window, and before and after the one that ends it. The rate is
 * taken between the endpoint midpoints, and the sample is refused (0) when the
 * two endpoints together are uncertain by more than 1/256 of the span: an SMI
 * between a PM read and its TSC read would otherwise inflate the rate. */
#define BOOT_TSC_PM_UNCERTAINTY_DIV 256ULL

static inline unsigned long long
boot_tsc_hz_from_pm_sample(unsigned long long t0a, unsigned long long t0b,
                           unsigned long long t1a, unsigned long long t1b,
                           unsigned long long pm_ticks)
{
    unsigned long long span, unc;

    if (t0b < t0a || t1a < t0b || t1b < t1a)
        return 0ULL;
    span = t1b - t0a;
    unc = (t0b - t0a) + (t1b - t1a);
    if (span == 0ULL || unc > span / BOOT_TSC_PM_UNCERTAINTY_DIV)
        return 0ULL;
    return boot_tsc_hz_from_pm((t1a + (t1b - t1a) / 2ULL) - (t0a + (t0b - t0a) / 2ULL), pm_ticks);
}

/* When a rate measured against another counter is known. What it is built to
 * survive is one interruption in a measurement, of any length: either counter
 * stands still, or the thread loses the CPU, and no single window shows it.
 * A rate counts once BOOT_RATE_AGREE windows in a row give it to
 * 1/BOOT_RATE_SPREAD_DIV, and then it is their median. An interruption spoils
 * in part only the windows it begins and ends in: two of the five, so the
 * median is a true one or lies between true ones. A window that measured
 * nothing (rate 0) is passed over. Two interruptions are outside that: the
 * rate is then unknown, or within 1/BOOT_RATE_SPREAD_DIV of the true one,
 * which one window of the five still gives. */
#define BOOT_RATE_AGREE       5u
#define BOOT_RATE_SPREAD_DIV  32ULL
#define BOOT_RATE_WINDOWS     16u          /* tried before the rate is unknown */

struct boot_rate_run {
    unsigned long long hz[BOOT_RATE_AGREE];    /* the last ones, 0 = none yet */
};

/* Add a window's rate; the agreed rate, or 0 while there is none. */
static inline unsigned long long
boot_rate_add(struct boot_rate_run *run, unsigned long long hz)
{
    unsigned long long sorted[BOOT_RATE_AGREE], low;
    unsigned int i, j;

    if (hz == 0ULL)
        return 0ULL;
    for (i = 0u; i < BOOT_RATE_AGREE; i++) {
        run->hz[i] = i + 1u < BOOT_RATE_AGREE ? run->hz[i + 1u] : hz;
        for (j = i; j > 0u && sorted[j - 1u] > run->hz[i]; j--)
            sorted[j] = sorted[j - 1u];
        sorted[j] = run->hz[i];
    }
    low = sorted[0];
    return sorted[BOOT_RATE_AGREE - 1u] - low <= low / BOOT_RATE_SPREAD_DIV ? sorted[BOOT_RATE_AGREE / 2u] : 0ULL;
}

/* PM-timer ticks a window spans at least (2 ms), and the TSC ticks one may take before
 * the timer is taken as stopped (10 ms at 10 GHz, 1 s at the slowest plausible
 * 100 MHz). */
#define BOOT_TSC_PM_WINDOW_TICKS 7159u
#define BOOT_TSC_PM_BUDGET_TICKS 100000000ULL
/* Polls a sample may take whatever the TSC says, so a TSC that stops with the
 * timer still ends the loop: about 1 s at a microsecond a poll, against the
 * 2 ms a sample needs. */
#define BOOT_TSC_PM_MAX_POLLS    1000000u

typedef unsigned int (*boot_pm_read_fn)(void *ctx);
typedef unsigned long long (*boot_tsc_read_fn)(void *ctx);

/* The TSC rate against the PM timer, read through `pm_read` (a `bits`-wide
 * counter) and `tsc_read`: what windows with certain endpoints
 * (boot_tsc_hz_from_pm_sample) agree on (boot_rate_add), or 0 when they do not,
 * the TSC runs backwards, or the timer does not cover a window within the TSC
 * budget (a stopped or absent timer). */
static inline unsigned long long
boot_tsc_calibrate_pm_run(boot_pm_read_fn pm_read, boot_tsc_read_fn tsc_read,
                          void *ctx, unsigned int bits)
{
    struct boot_rate_run run = { { 0ULL } };
    unsigned int sample;

    if (!pm_read || !tsc_read)
        return 0ULL;
    for (sample = 0u; sample < BOOT_RATE_WINDOWS; sample++) {
        unsigned long long t0a = tsc_read(ctx);
        unsigned int p0 = pm_read(ctx);
        unsigned long long t0b = tsc_read(ctx);
        unsigned int polls;
        for (polls = 0u; ; polls++) {
            unsigned long long ta, tb, ticks;
            unsigned int p;
            if (polls >= BOOT_TSC_PM_MAX_POLLS)
                return 0ULL;                /* neither clock ended the sample */
            ta = tsc_read(ctx);
            p = pm_read(ctx);
            tb = tsc_read(ctx);
            if (tb < t0a)
                return 0ULL;
            ticks = boot_pm_ticks(p0, p, bits);
            /* Over the budget first: a pause between two polls (an SMI, a
             * descheduled vCPU) can hide whole wraps of the counter, and the
             * ticks it shows would then give a plausible wrong rate. */
            if (tb - t0a > BOOT_TSC_PM_BUDGET_TICKS) {
                if (ticks < BOOT_TSC_PM_WINDOW_TICKS)
                    return 0ULL;            /* the timer does not advance */
                break;                      /* paused mid-sample: take another */
            }
            if (ticks >= BOOT_TSC_PM_WINDOW_TICKS) {
                unsigned long long hz = boot_tsc_hz_from_pm_sample(t0a, t0b, ta, tb, ticks);
                /* A read that takes 4 us or more (a hypervisor's timer, most of all on a busy
                 * host) leaves 2 ms too short for its ends: this window goes on until it is
                 * long enough for them, up to the budget. */
                if (hz == 0ULL)
                    continue;
                hz = boot_rate_add(&run, hz);
                if (hz != 0ULL)
                    return hz;
                break;                      /* not agreed yet: take another window */
            }
        }
    }
    return 0ULL;
}

/* The UEFI Stall fallback for the loader TSC estimate, used when there is no
 * PM timer port, or its windows agree on nothing. Stall guarantees only a MINIMUM delay (UEFI 2.10 section
 * 7.5.2), so an overrun makes a 1 ms window read high; windows that overran
 * unevenly do not agree (boot_rate_add), and a Stall that overruns by the same
 * amount every time is not told from a faster TSC. Returns the rate in Hz, or 0
 * (unknown) when no windows agree, there is no Stall service, a Stall call
 * fails, the TSC does not advance, or the rate falls outside
 * 100 MHz..10 GHz. `stall` returns 0 on success. */
#define BOOT_TSC_CAL_STALL_US   1000u
#define BOOT_TSC_CAL_MIN_HZ     100000000ULL
#define BOOT_TSC_CAL_MAX_HZ     10000000000ULL

typedef int (*boot_stall_fn)(void *ctx, unsigned int usec);

static inline unsigned long long
boot_tsc_calibrate_stall_run(boot_stall_fn stall, boot_tsc_read_fn tsc_read, void *ctx)
{
    struct boot_rate_run run = { { 0ULL } };
    unsigned int window;

    if (!stall || !tsc_read)
        return 0ULL;
    for (window = 0u; window < BOOT_RATE_WINDOWS; window++) {
        unsigned long long a = tsc_read(ctx), b, hz;

        if (stall(ctx, BOOT_TSC_CAL_STALL_US) != 0)
            return 0ULL;
        b = tsc_read(ctx);
        if (b < a)
            return 0ULL;
        /* Past the range the product could wrap, and the rate is refused anyway. */
        if (b - a > BOOT_TSC_CAL_MAX_HZ)
            continue;
        hz = boot_rate_add(&run, (b - a) * (1000000ULL / BOOT_TSC_CAL_STALL_US));
        if (hz != 0ULL)
            return hz >= BOOT_TSC_CAL_MIN_HZ && hz <= BOOT_TSC_CAL_MAX_HZ ? hz : 0ULL;
    }
    return 0ULL;
}

/* May the loader's fatal path call firmware variable services? Only while
 * Boot Services are intact (ExitBootServices not yet attempted) and a
 * firmware watchdog still bounds a call that never returns; otherwise the
 * call could keep the path from its reset forever. */
static inline int boot_fatal_may_persist(int ebs_attempted, int watchdog_bounds)
{
    return !ebs_attempted && watchdog_bounds;
}

/* May the fatal path call the firmware's ResetSystem? Before ExitBootServices
 * only while a watchdog would end a call that never returns; with no watchdog
 * the loader's own x86 reset is taken instead. After an attempted
 * ExitBootServices no watchdog can be armed (only GetMemoryMap and
 * ExitBootServices may be called), and ResetSystem is the platform's defined
 * reset, which UEFI forbids from returning, so it is called, and the x86
 * reset still follows if it returns (Q87). */
static inline int boot_fw_reset_allowed(int ebs_attempted, int watchdog_bounds)
{
    return ebs_attempted || watchdog_bounds;
}

/* Whole seconds a TSC wait must cover when a firmware wait of dwell_ms
 * stopped after elapsed_ms: rounded up, so the dwell is never cut short,
 * and 0 when the firmware wait already covered it. */
static inline unsigned long long boot_dwell_remaining_s(unsigned long long dwell_ms,
                                                       unsigned long long elapsed_ms)
{
    if (elapsed_ms >= dwell_ms)
        return 0ULL;
    return (dwell_ms - elapsed_ms + 999ULL) / 1000ULL;
}

/* The x86 fallback reset's writes to the reset control register (port
 * 0xCF9, Intel PCH RST_CNT): SYS_RST (bit 1) | FULL_RST (bit 3) to arm a
 * power-cycling cold reset, then the same plus RST_CPU (bit 2) to trigger. */
#define BOOT_CF9_SYS_RST   0x02u
#define BOOT_CF9_RST_CPU   0x04u
#define BOOT_CF9_FULL_RST  0x08u
#define BOOT_CF9_ARM       (BOOT_CF9_SYS_RST | BOOT_CF9_FULL_RST)
#define BOOT_CF9_TRIGGER   (BOOT_CF9_ARM | BOOT_CF9_RST_CPU)
#define BOOT_CF9_PORT      0xCF9u

/* The reset's two RST_CNT writes, in order, through `out` (the loader passes
 * a port writer; a test passes a recorder). */
typedef void (*boot_port_out8_fn)(unsigned short port, unsigned char value, void *ctx);
static inline void boot_cf9_reset_writes(boot_port_out8_fn out, void *ctx)
{
    out((unsigned short)BOOT_CF9_PORT, (unsigned char)BOOT_CF9_ARM, ctx);
    out((unsigned short)BOOT_CF9_PORT, (unsigned char)BOOT_CF9_TRIGGER, ctx);
}

/* ---- ABI-mismatch screen line ------------------------------------------- */

/* "<what> <observed>, expected <expected>" into out (NUL-terminated, cut to
 * cap - 1 bytes), with the values in hex when `hex` is set, so the screen
 * names the field that differed and both values. Returns the length. */
static inline unsigned int boot_abi_fault_text(char *out, unsigned int cap, const char *what,
                                               unsigned long long observed,
                                               unsigned long long expected, int hex)
{
    unsigned int n = 0;
    int pass;

    if (!out || cap == 0u)
        return 0u;
/* The character is evaluated whether or not it fits, so a pointer the
 * argument advances keeps moving once the buffer is full. */
#define BOOT_ABI_PUT(c) do { char ch_ = (c); if (n + 1u < cap) out[n++] = ch_; } while (0)
    while (what && *what)
        BOOT_ABI_PUT(*what++);
    for (pass = 0; pass < 2; pass++) {
        unsigned long long v = pass ? expected : observed;
        char digits[20];
        unsigned int d = 0;
        const char *sep = pass ? ", expected " : " ";

        while (*sep)
            BOOT_ABI_PUT(*sep++);
        if (hex) {
            BOOT_ABI_PUT('0');
            BOOT_ABI_PUT('x');
        }
        do {
            unsigned int r = (unsigned int)(hex ? (v & 0xFu) : (v % 10u));
            digits[d++] = (char)(r < 10u ? '0' + r : 'A' + (r - 10u));
            v = hex ? (v >> 4) : (v / 10u);
        } while (v != 0u && d < sizeof(digits));
        while (d > 0u)
            BOOT_ABI_PUT(digits[--d]);
    }
#undef BOOT_ABI_PUT
    out[n] = 0;
    return n;
}

/* "manifest byte <i>: <observed>, expected <expected>" for the first byte at
 * which the two `nbytes`-byte digests differ, values in lowercase hex, so the
 * screen tells the two manifests apart wherever they differ (a damaged last
 * byte included). Digests that do not differ read "manifest matches". Same
 * contract as boot_abi_fault_text. */
static inline unsigned int boot_abi_digest_text(char *out, unsigned int cap,
                                                const unsigned char *observed,
                                                const unsigned char *expected,
                                                unsigned int nbytes)
{
    static const char hexd[] = "0123456789abcdef";
    unsigned int n = 0, i = 0;
    const char *t;

    if (!out || cap == 0u)
        return 0u;
#define BOOT_ABI_PUT(c) do { char ch_ = (c); if (n + 1u < cap) out[n++] = ch_; } while (0)
    while (observed && expected && i < nbytes && observed[i] == expected[i])
        i++;
    if (!observed || !expected || i == nbytes) {
        t = observed && expected ? "manifest matches" : "manifest unavailable";
        while (*t)
            BOOT_ABI_PUT(*t++);
    } else {
        char digits[4];
        unsigned int d = 0, v = i;

        t = "manifest byte ";
        while (*t)
            BOOT_ABI_PUT(*t++);
        do {
            digits[d++] = (char)('0' + v % 10u);
            v /= 10u;
        } while (v != 0u && d < sizeof(digits));
        while (d > 0u)
            BOOT_ABI_PUT(digits[--d]);
        t = ": 0x";
        while (*t)
            BOOT_ABI_PUT(*t++);
        BOOT_ABI_PUT(hexd[observed[i] >> 4]);
        BOOT_ABI_PUT(hexd[observed[i] & 0xFu]);
        t = ", expected 0x";
        while (*t)
            BOOT_ABI_PUT(*t++);
        BOOT_ABI_PUT(hexd[expected[i] >> 4]);
        BOOT_ABI_PUT(hexd[expected[i] & 0xFu]);
    }
#undef BOOT_ABI_PUT
    out[n] = 0;
    return n;
}

#endif /* BOOT_RECOVERY_HELPERS_H */
