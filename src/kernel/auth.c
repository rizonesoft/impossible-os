/* ============================================================================
 * auth.c -- Kernel password hashing (Monocypher Argon2i + kernel CSPRNG)
 *
 * Uses the vendored Monocypher 4.0.2 crypto_argon2() (CRYPTO_ARGON2_I,
 * m=4096 KiB = 4 MiB, passes=3, lanes=1, tag=64 bytes), constant-time
 * crypto_verify64(), and crypto_wipe() to scrub caller-owned stack secrets.
 *
 * Serialization: an IRQ-enabled lock (s_auth_busy, guarded by short spinlock
 * s_auth_lock) with priority inheritance + yield():
 *   - On contention, a higher-priority contender donates its priority to the
 *     current owner (raising owner->priority == contender->priority) before
 *     calling yield(). Because find_next_task() breaks equal-priority ties by
 *     cyclic round-robin, the boosted owner always gets CPU time ahead of any
 *     medium-priority thread and finishes promptly.
 *   - No thread ever enters THREAD_BLOCKED or touches event_blocked_on or
 *     suspend_count, so there is no fixed waiter cap, no dangling stack node,
 *     no recycled-TID wakeup hazard, and no lost-wakeup window.
 *   - Separate s_auth_owner_valid flag ensures PID 0 (boot/main task) is a
 *     first-class owner and contender.
 *   - Non-BSP (AP) callers fail closed before touching BSP scheduler state.
 * ============================================================================ */

#include "kernel/auth.h"
#include "kernel/csprng.h"
#include "kernel/klog.h"
#include "kernel/mm/pmm.h"
#include "kernel/sched/irql.h"
#include "kernel/sched/spinlock.h"
#include "kernel/sched/task.h"
#include "kernel/smp.h"
#include "libc/string.h"
#include "libs/monocypher/monocypher.h"

/* ---- Module state -------------------------------------------------------- */

struct auth_pi_state {
    uint8_t  boosted;
    uint32_t prev_prio;
    uint32_t boosted_to;
};

static void                 *s_work_area      = (void *)0;
static uintptr_t             s_work_phys      = 0;
static uint64_t              s_work_pages     = 0;
static uint32_t              s_auth_init_done = 0;
static uint32_t              s_auth_ready     = 0;
static spinlock_t            s_auth_lock      = SPINLOCK_INIT;
static uint32_t              s_auth_busy      = 0;
static uint8_t               s_auth_owner_valid = 0;
static uint32_t              s_auth_owner_pid = 0;
static uint32_t              s_auth_owner_tid = 0;
static struct auth_pi_state  s_auth_pi        = { 0, 0, 0 };

#ifdef KERNEL_TESTS
static uint32_t              s_auth_test_degraded = 0;
static uint32_t              s_auth_test_cpu_id   = 0;
#endif

_Static_assert(AUTH_HASH_HEX_LEN == 160u, "stored hash hex length must be 160");
_Static_assert(AUTH_HASH_STR_SIZE == 161u, "stored hash buffer must include NUL");
_Static_assert(AUTH_HASH_BYTES == 64u, "crypto_verify64 requires 64-byte tag");

/* ---- Internal helpers ---------------------------------------------------- */

static uint32_t auth_effective_cpu_id(void)
{
#ifdef KERNEL_TESTS
    uint32_t ov = __atomic_load_n(&s_auth_test_cpu_id, __ATOMIC_ACQUIRE);
    if (ov != 0u)
        return ov;
#endif
    return smp_cpu_id();
}

static int auth_caller_context_ok(void)
{
    uint32_t cpu_id = auth_effective_cpu_id();
    if (cpu_id != 0u)
        return 0;
    if (KeGetCurrentIrql() > APC_LEVEL || !irqs_enabled())
        return 0;
    return 1;
}

/* Priority donation helpers. Tracks the owner's priority before our latest
 * boost: if another lock (e.g. a mutex) raised othr->priority after an earlier
 * auth boost (othr->priority != pi->boosted_to), prev_prio updates to that
 * higher intervening priority so auth release never discards it. */
static void auth_donate_priority_locked(struct auth_pi_state *pi,
                                        struct thread *othr,
                                        uint32_t waiter_prio)
{
    if (!pi || !othr || waiter_prio <= othr->priority)
        return;
    if (!pi->boosted || othr->priority != pi->boosted_to)
        pi->prev_prio = othr->priority;
    othr->priority = waiter_prio;
    pi->boosted_to = waiter_prio;
    pi->boosted    = 1;
}

static void auth_restore_priority_locked(struct auth_pi_state *pi,
                                         struct thread *othr)
{
    if (!pi)
        return;
    if (othr && pi->boosted && othr->priority == pi->boosted_to)
        othr->priority = pi->prev_prio;
    pi->boosted    = 0;
    pi->prev_prio  = 0;
    pi->boosted_to = 0;
}

static void auth_acquire(void)
{
    uint64_t flags;
    struct task *cur;
    struct thread *thr;

    spin_lock_irqsave(&s_auth_lock, &flags);
    for (;;) {
        if (!s_auth_busy) {
            cur = task_current();
            thr = thread_current();
            s_auth_busy          = 1u;
            s_auth_owner_valid   = (cur && thr) ? 1 : 0;
            s_auth_owner_pid     = cur ? cur->pid : 0u;
            s_auth_owner_tid     = thr ? thr->id : 0u;
            s_auth_pi.boosted    = 0;
            s_auth_pi.prev_prio  = 0;
            s_auth_pi.boosted_to = 0;
            spin_unlock_irqrestore(&s_auth_lock, flags);
            return;
        }

        thr = thread_current();
        if (thr && s_auth_owner_valid) {
            struct task *ot = task_get_by_pid(s_auth_owner_pid);
            if (ot && ot->state != TASK_DEAD && s_auth_owner_tid < ot->num_threads)
                auth_donate_priority_locked(&s_auth_pi,
                                            &ot->threads[s_auth_owner_tid],
                                            thr->priority);
        }

        spin_unlock_irqrestore(&s_auth_lock, flags);
        yield();
        spin_lock_irqsave(&s_auth_lock, &flags);
    }
}

static void auth_release(void)
{
    uint64_t flags;

    spin_lock_irqsave(&s_auth_lock, &flags);
    if (s_auth_owner_valid && s_auth_pi.boosted) {
        struct task *ot = task_get_by_pid(s_auth_owner_pid);
        if (ot && s_auth_owner_tid < ot->num_threads)
            auth_restore_priority_locked(&s_auth_pi,
                                         &ot->threads[s_auth_owner_tid]);
        else
            auth_restore_priority_locked(&s_auth_pi, (struct thread *)0);
    } else {
        auth_restore_priority_locked(&s_auth_pi, (struct thread *)0);
    }
    s_auth_owner_valid = 0;
    s_auth_owner_pid   = 0u;
    s_auth_owner_tid   = 0u;
    s_auth_busy        = 0u;
    spin_unlock_irqrestore(&s_auth_lock, flags);
}

/* Bounded string length: returns length in [0, max_len], or -1 if no NUL
 * appears within max_len + 1 bytes. */
static int auth_bounded_strlen(const char *s, uint32_t max_len, uint32_t *out_len)
{
    uint32_t i;
    for (i = 0; i <= max_len; i++) {
        if (s[i] == '\0') {
            *out_len = i;
            return 0;
        }
    }
    return -1;
}

static void auth_hex_encode(const uint8_t *in, uint32_t len, char *out)
{
    static const char hex[] = "0123456789abcdef";
    uint32_t i;
    for (i = 0; i < len; i++) {
        out[i * 2u]      = hex[(in[i] >> 4) & 0x0Fu];
        out[i * 2u + 1u] = hex[in[i] & 0x0Fu];
    }
}

static int auth_hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return (int)(c - '0');
    if (c >= 'a' && c <= 'f') return (int)(c - 'a' + 10);
    if (c >= 'A' && c <= 'F') return (int)(c - 'A' + 10);
    return -1;
}

static int auth_hex_decode(const char *in, uint8_t *out, uint32_t out_len)
{
    uint32_t i;
    for (i = 0; i < out_len; i++) {
        int hi = auth_hex_nibble(in[i * 2u]);
        int lo = auth_hex_nibble(in[i * 2u + 1u]);
        if (hi < 0 || lo < 0)
            return -1;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return 0;
}

/* Compute the 64-byte Argon2i tag into `tag_out` using the boot-reserved 4 MiB
 * work area. Caller must have validated auth_ready() and auth_caller_context_ok().
 * Note: vendored Monocypher 4.0.2 crypto_argon2() wipes all work-area blocks
 * through a volatile pointer before returning, so we do not perform a redundant
 * second 4 MiB wipe under the lock. */
static void auth_argon2i_compute(const char *password, uint32_t pass_len,
                                 const uint8_t salt[AUTH_SALT_BYTES],
                                 uint8_t tag_out[AUTH_HASH_BYTES])
{
    crypto_argon2_config cfg = {
        .algorithm = CRYPTO_ARGON2_I,
        .nb_blocks = AUTH_ARGON2_BLOCKS,
        .nb_passes = AUTH_ARGON2_PASSES,
        .nb_lanes  = AUTH_ARGON2_LANES,
    };
    crypto_argon2_inputs in = {
        .pass      = (const uint8_t *)password,
        .salt      = salt,
        .pass_size = pass_len,
        .salt_size = AUTH_SALT_BYTES,
    };

    auth_acquire();
    crypto_argon2(tag_out, AUTH_HASH_BYTES, s_work_area, cfg, in,
                  crypto_argon2_no_extras);
    auth_release();
}

/* ---- Public API ---------------------------------------------------------- */

void auth_init(void)
{
    void *work;

    if (__atomic_load_n(&s_auth_init_done, __ATOMIC_ACQUIRE))
        return;

    work = pmm_alloc_pages_hhdm(AUTH_ARGON2_WORK_BYTES, &s_work_phys,
                                &s_work_pages);
    if (!work) {
        __atomic_store_n(&s_auth_ready, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&s_auth_init_done, 1u, __ATOMIC_RELEASE);
        klog(LOG_ERROR, "auth",
             "monocypher argon2i work area allocation failed (%u KiB) -- auth degraded",
             (uint64_t)AUTH_ARGON2_BLOCKS);
        return;
    }

    crypto_wipe(work, (size_t)AUTH_ARGON2_WORK_BYTES);
    s_work_area = work;
    __atomic_store_n(&s_auth_ready, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&s_auth_init_done, 1u, __ATOMIC_RELEASE);

    klog(LOG_INFO, "auth", "monocypher argon2i ready (m=%u passes=%u)",
         (uint64_t)AUTH_ARGON2_BLOCKS, (uint64_t)AUTH_ARGON2_PASSES);
}

int auth_ready(void)
{
#ifdef KERNEL_TESTS
    if (__atomic_load_n(&s_auth_test_degraded, __ATOMIC_ACQUIRE))
        return 0;
#endif
    return __atomic_load_n(&s_auth_ready, __ATOMIC_ACQUIRE) ? 1 : 0;
}

int auth_generate_salt(uint8_t salt_out[AUTH_SALT_BYTES])
{
    if (!salt_out)
        return -1;
    csprng_fill(salt_out, AUTH_SALT_BYTES);
    return 0;
}

int auth_hash_password(const char *password,
                       const uint8_t salt[AUTH_SALT_BYTES],
                       char hash_out[AUTH_HASH_STR_SIZE])
{
    uint32_t pass_len = 0;
    uint8_t  salt_copy[AUTH_SALT_BYTES];
    uint8_t  tag[AUTH_HASH_BYTES];
    char     record[AUTH_HASH_STR_SIZE];

    if (!hash_out)
        return -1;
    if (!password || !salt || !auth_ready() || !auth_caller_context_ok() ||
        auth_bounded_strlen(password, AUTH_PASSWORD_MAX_LEN, &pass_len) != 0) {
        hash_out[0] = '\0';
        return -1;
    }

    /* Copy salt and build the complete 161-byte record in local buffers before
     * touching hash_out, so callers that reuse password or salt storage as
     * hash_out (in-place aliasing) never corrupt their inputs before hashing. */
    memcpy(salt_copy, salt, AUTH_SALT_BYTES);
    auth_argon2i_compute(password, pass_len, salt_copy, tag);

    auth_hex_encode(salt_copy, AUTH_SALT_BYTES, record);
    auth_hex_encode(tag, AUTH_HASH_BYTES, record + (AUTH_SALT_BYTES * 2u));
    record[AUTH_HASH_HEX_LEN] = '\0';
    memcpy(hash_out, record, AUTH_HASH_STR_SIZE);

    crypto_wipe(salt_copy, sizeof(salt_copy));
    crypto_wipe(tag, sizeof(tag));
    crypto_wipe(record, sizeof(record));
    return 0;
}

int auth_verify_password(const char *password, const char *stored_hash)
{
    uint32_t pass_len = 0;
    uint32_t hash_len = 0;
    uint8_t  salt[AUTH_SALT_BYTES];
    uint8_t  expected_tag[AUTH_HASH_BYTES];
    uint8_t  computed_tag[AUTH_HASH_BYTES];
    int      match = 0;

    if (!password || !stored_hash)
        return 0;
    if (!auth_ready() || !auth_caller_context_ok())
        return 0;
    if (auth_bounded_strlen(password, AUTH_PASSWORD_MAX_LEN, &pass_len) != 0)
        return 0;
    if (auth_bounded_strlen(stored_hash, AUTH_HASH_HEX_LEN, &hash_len) != 0 ||
        hash_len != AUTH_HASH_HEX_LEN)
        return 0;

    if (auth_hex_decode(stored_hash, salt, AUTH_SALT_BYTES) != 0 ||
        auth_hex_decode(stored_hash + (AUTH_SALT_BYTES * 2u),
                        expected_tag, AUTH_HASH_BYTES) != 0) {
        crypto_wipe(salt, sizeof(salt));
        crypto_wipe(expected_tag, sizeof(expected_tag));
        return 0;
    }

    auth_argon2i_compute(password, pass_len, salt, computed_tag);

    /* Constant-time 64-byte comparison (returns 0 on equal, -1 on unequal). */
    match = (crypto_verify64(computed_tag, expected_tag) == 0) ? 1 : 0;

    crypto_wipe(salt, sizeof(salt));
    crypto_wipe(expected_tag, sizeof(expected_tag));
    crypto_wipe(computed_tag, sizeof(computed_tag));
    return match;
}

#ifdef KERNEL_TESTS
int auth_test_set_degraded(int degraded)
{
    return (int)__atomic_exchange_n(&s_auth_test_degraded,
                                    degraded ? 1u : 0u,
                                    __ATOMIC_ACQ_REL);
}

uint32_t auth_test_set_cpu_id_override(uint32_t cpu_id)
{
    return __atomic_exchange_n(&s_auth_test_cpu_id, cpu_id, __ATOMIC_ACQ_REL);
}

int auth_test_verify_pi_invariants(void)
{
    struct thread fake_thr;
    struct auth_pi_state pi;

    memset(&fake_thr, 0, sizeof(fake_thr));
    memset(&pi, 0, sizeof(pi));

    /* 1. Pre-existing mutex donation (prio 12, base 8) boosted by auth (20)
     *    must restore to 12, not base 8. */
    fake_thr.base_priority = 8u;
    fake_thr.priority      = 12u;
    auth_donate_priority_locked(&pi, &fake_thr, 20u);
    if (fake_thr.priority != 20u) return 1;
    auth_restore_priority_locked(&pi, &fake_thr);
    if (fake_thr.priority != 12u) return 2;

    /* 2. Reverse order: mutex raises priority to 25 after auth donated 20;
     *    auth release must NOT clobber 25. */
    fake_thr.priority = 8u;
    auth_donate_priority_locked(&pi, &fake_thr, 20u);
    fake_thr.priority = 25u;
    auth_restore_priority_locked(&pi, &fake_thr);
    if (fake_thr.priority != 25u) return 3;

    /* 3. Interleaved sequence 8 -> 16 (auth) -> 24 (mutex) -> 31 (auth):
     *    auth release must restore to 24 (preserving the intervening mutex
     *    donation), NOT 8. */
    fake_thr.priority = 8u;
    auth_donate_priority_locked(&pi, &fake_thr, 16u);
    if (fake_thr.priority != 16u) return 4;
    fake_thr.priority = 24u;
    auth_donate_priority_locked(&pi, &fake_thr, 31u);
    if (fake_thr.priority != 31u) return 5;
    auth_restore_priority_locked(&pi, &fake_thr);
    if (fake_thr.priority != 24u) return 6;

    return 0;
}
#endif
