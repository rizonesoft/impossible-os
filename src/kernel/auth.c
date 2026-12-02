/* ============================================================================
 * auth.c -- Kernel password hashing (Monocypher Argon2i + kernel CSPRNG)
 *
 * Uses the vendored Monocypher 4.0.2 crypto_argon2() (CRYPTO_ARGON2_I,
 * m=4096 KiB = 4 MiB, passes=3, lanes=1, tag=64 bytes), constant-time
 * crypto_verify64(), and crypto_wipe() to scrub caller-owned stack secrets.
 *
 * Serialization: a static per-slot waiter table (TASK_MAX * THREAD_MAX = 512
 * entries, zero stack pointers) guarded by s_auth_q_lock with priority
 * inheritance and non-handoff release:
 *   - Separate occupancy flags (s_auth_wait_used[], s_auth_owner_valid) so
 *     PID 0 (boot/main task) is a first-class owner and waiter.
 *   - Every blocked waiter tags thread.event_blocked_on with a unique auth
 *     sentinel (cleared on thread creation/reuse by task.c), so a recycled TID
 *     blocked in thread_join() or another wait can never receive an auth wake.
 *   - Suspended waiters (suspend_count > 0) have their auth wait cleared on
 *     release without waking them prematurely; NtResumeThread wakes them when
 *     suspend_count reaches 0.
 *   - Priority inheritance records the owner's pre-boost priority and boosted
 *     target so overlapping donations from other locks (e.g. mutex) are never
 *     discarded or clobbered on auth release.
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

#define AUTH_WAIT_SLOTS (TASK_MAX * THREAD_MAX)

/* Unique address tag stored in thread.event_blocked_on while blocked in
 * auth_acquire(). task.c resets event_blocked_on to NULL on every thread
 * creation and slot reuse, distinguishing a live auth wait from a recycled
 * TID blocked in thread_join() or another event. Never dereferenced. */
static uint8_t s_auth_wait_tag = 0;
#define AUTH_WAIT_SENTINEL ((struct event *)(void *)&s_auth_wait_tag)

static void     *s_work_area             = (void *)0;
static uintptr_t s_work_phys             = 0;
static uint64_t  s_work_pages            = 0;
static uint32_t  s_auth_init_done        = 0;
static uint32_t  s_auth_ready            = 0;
static spinlock_t s_auth_q_lock          = SPINLOCK_INIT;
static uint32_t  s_auth_busy             = 0;
static uint8_t   s_auth_owner_valid      = 0;
static uint32_t  s_auth_owner_pid        = 0;
static uint32_t  s_auth_owner_tid        = 0;
static uint8_t   s_auth_owner_boosted    = 0;
static uint32_t  s_auth_owner_prev_prio  = 0;
static uint32_t  s_auth_owner_boosted_to = 0;
static uint8_t   s_auth_wait_used[AUTH_WAIT_SLOTS];
static uint32_t  s_auth_wait_pid[AUTH_WAIT_SLOTS];

#ifdef KERNEL_TESTS
static uint32_t  s_auth_test_degraded    = 0;
static uint32_t  s_auth_test_cpu_id      = 0;
#endif

_Static_assert(AUTH_HASH_HEX_LEN == 160u, "stored hash hex length must be 160");
_Static_assert(AUTH_HASH_STR_SIZE == 161u, "stored hash buffer must include NUL");
_Static_assert(AUTH_HASH_BYTES == 64u, "crypto_verify64 requires 64-byte tag");
_Static_assert(AUTH_WAIT_SLOTS == (TASK_MAX * THREAD_MAX),
               "waiter table must cover every (task, thread) slot");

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

/* Priority donation helpers (called under s_auth_q_lock). Preserves any
 * pre-existing donation from another lock (saving prev_prio rather than
 * resetting to base_priority) and avoids clobbering a higher donation that
 * arrived after ours. */
static void auth_donate_priority_locked(struct thread *othr, uint32_t waiter_prio)
{
    if (!othr || waiter_prio <= othr->priority)
        return;
    if (!s_auth_owner_boosted)
        s_auth_owner_prev_prio = othr->priority;
    othr->priority          = waiter_prio;
    s_auth_owner_boosted_to = waiter_prio;
    s_auth_owner_boosted    = 1;
}

static void auth_restore_priority_locked(struct thread *othr)
{
    if (othr && s_auth_owner_boosted && othr->priority == s_auth_owner_boosted_to)
        othr->priority = s_auth_owner_prev_prio;
    s_auth_owner_boosted    = 0;
    s_auth_owner_prev_prio  = 0;
    s_auth_owner_boosted_to = 0;
}

/* Decide whether a queued waiter slot is still our live, unsuspended auth
 * waiter. Clears event_blocked_on when ending an auth wait; returns 1 iff
 * the caller should invoke task_wake_thread(wt, tid). */
static int auth_prepare_wake_waiter_locked(struct task *wt, uint32_t tid)
{
    struct thread *wthr;

    if (!wt || wt->state == TASK_DEAD || tid >= wt->num_threads)
        return 0;
    wthr = &wt->threads[tid];
    if (wthr->event_blocked_on != AUTH_WAIT_SENTINEL)
        return 0;
    if (__atomic_load_n(&wthr->state, __ATOMIC_ACQUIRE) != THREAD_BLOCKED)
        return 0;

    /* End the auth wait; if suspended, leave THREAD_BLOCKED so NtResumeThread
     * makes it runnable once suspend_count reaches 0. */
    wthr->event_blocked_on = (struct event *)0;
    return (wthr->suspend_count == 0u) ? 1 : 0;
}

static int auth_acquire(void)
{
    uint64_t flags;
    struct task *cur;
    struct thread *thr;
    uint32_t slot;

    spin_lock_irqsave(&s_auth_q_lock, &flags);
    for (;;) {
        if (!s_auth_busy) {
            cur = task_current();
            thr = thread_current();
            s_auth_busy             = 1u;
            s_auth_owner_valid      = (cur && thr) ? 1 : 0;
            s_auth_owner_pid        = cur ? cur->pid : 0u;
            s_auth_owner_tid        = thr ? thr->id : 0u;
            s_auth_owner_boosted    = 0;
            s_auth_owner_prev_prio  = 0;
            s_auth_owner_boosted_to = 0;
            spin_unlock_irqrestore(&s_auth_q_lock, flags);
            return 0;
        }

        cur = task_current();
        thr = thread_current();
        if (!cur || !thr ||
            thr->parent_task >= TASK_MAX || thr->id >= THREAD_MAX) {
            spin_unlock_irqrestore(&s_auth_q_lock, flags);
            return -1;
        }

        slot = thr->parent_task * THREAD_MAX + thr->id;
        s_auth_wait_used[slot] = 1;
        s_auth_wait_pid[slot]  = cur->pid;

        if (s_auth_owner_valid) {
            struct task *ot = task_get_by_pid(s_auth_owner_pid);
            if (ot && ot->state != TASK_DEAD && s_auth_owner_tid < ot->num_threads)
                auth_donate_priority_locked(&ot->threads[s_auth_owner_tid], thr->priority);
        }

        thr->event_blocked_on = AUTH_WAIT_SENTINEL;
        __atomic_store_n(&thr->state, THREAD_BLOCKED, __ATOMIC_RELEASE);
        spin_unlock_irqrestore(&s_auth_q_lock, flags);
        yield();
        spin_lock_irqsave(&s_auth_q_lock, &flags);
        if (thr->event_blocked_on == AUTH_WAIT_SENTINEL)
            thr->event_blocked_on = (struct event *)0;
        if (s_auth_wait_used[slot] && s_auth_wait_pid[slot] == cur->pid) {
            s_auth_wait_used[slot] = 0;
            s_auth_wait_pid[slot]  = 0u;
        }
    }
}

static void auth_release(void)
{
    uint64_t flags;
    uint32_t slot;

    spin_lock_irqsave(&s_auth_q_lock, &flags);
    if (s_auth_owner_valid && s_auth_owner_boosted) {
        struct task *ot = task_get_by_pid(s_auth_owner_pid);
        if (ot && s_auth_owner_tid < ot->num_threads)
            auth_restore_priority_locked(&ot->threads[s_auth_owner_tid]);
        else
            auth_restore_priority_locked((struct thread *)0);
    } else {
        auth_restore_priority_locked((struct thread *)0);
    }
    s_auth_owner_valid = 0;
    s_auth_owner_pid   = 0u;
    s_auth_owner_tid   = 0u;
    s_auth_busy        = 0u;

    /* Non-handoff wakeup: clear s_auth_busy first and wake every live,
     * unsuspended auth waiter whose event_blocked_on still matches our sentinel. */
    for (slot = 0; slot < AUTH_WAIT_SLOTS; slot++) {
        if (s_auth_wait_used[slot]) {
            uint32_t pid = s_auth_wait_pid[slot];
            uint32_t tid = slot % THREAD_MAX;
            struct task *wt = task_get_by_pid(pid);
            s_auth_wait_used[slot] = 0;
            s_auth_wait_pid[slot]  = 0u;
            if (auth_prepare_wake_waiter_locked(wt, tid))
                task_wake_thread(wt, tid);
        }
    }
    spin_unlock_irqrestore(&s_auth_q_lock, flags);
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
 * second 4 MiB wipe under the lock. Returns 0 on success, -1 if lock cannot be
 * acquired. */
static int auth_argon2i_compute(const char *password, uint32_t pass_len,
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

    if (auth_acquire() != 0)
        return -1;
    crypto_argon2(tag_out, AUTH_HASH_BYTES, s_work_area, cfg, in,
                  crypto_argon2_no_extras);
    auth_release();
    return 0;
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
    if (auth_argon2i_compute(password, pass_len, salt_copy, tag) != 0) {
        crypto_wipe(salt_copy, sizeof(salt_copy));
        hash_out[0] = '\0';
        return -1;
    }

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

    if (auth_argon2i_compute(password, pass_len, salt, computed_tag) != 0) {
        crypto_wipe(salt, sizeof(salt));
        crypto_wipe(expected_tag, sizeof(expected_tag));
        return 0;
    }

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

int auth_test_verify_wait_invariants(void)
{
    static struct task fake_task;
    uint64_t flags;
    int rc = 0;

    memset(&fake_task, 0, sizeof(fake_task));
    fake_task.pid         = 0u; /* verify PID 0 works identically to nonzero PIDs */
    fake_task.state       = TASK_READY;
    fake_task.num_threads = 4u;

    spin_lock_irqsave(&s_auth_q_lock, &flags);

    /* 1. Overlapping PI: pre-existing mutex donation (prio 12, base 8) boosted
     *    by auth waiter (prio 20) restores to 12 (not base 8) on auth release. */
    fake_task.threads[0].base_priority = 8u;
    fake_task.threads[0].priority      = 12u;
    s_auth_owner_boosted               = 0;
    auth_donate_priority_locked(&fake_task.threads[0], 20u);
    if (fake_task.threads[0].priority != 20u) rc = 1;
    auth_restore_priority_locked(&fake_task.threads[0]);
    if (rc == 0 && fake_task.threads[0].priority != 12u) rc = 2;

    /* 2. Overlapping PI (reverse order): if another lock raises priority to 25
     *    after auth donated 20, auth release must NOT clobber 25. */
    fake_task.threads[0].priority = 8u;
    auth_donate_priority_locked(&fake_task.threads[0], 20u);
    fake_task.threads[0].priority = 25u;
    auth_restore_priority_locked(&fake_task.threads[0]);
    if (rc == 0 && fake_task.threads[0].priority != 25u) rc = 3;

    /* 3. Recycled TID blocked in thread_join (event_blocked_on == NULL) must
     *    NOT be woken. */
    fake_task.threads[1].state            = THREAD_BLOCKED;
    fake_task.threads[1].event_blocked_on = (struct event *)0;
    fake_task.threads[1].suspend_count    = 0u;
    if (rc == 0 && auth_prepare_wake_waiter_locked(&fake_task, 1u) != 0) rc = 4;

    /* 4. Suspended auth waiter (suspend_count == 1) clears event_blocked_on
     *    but must NOT be woken prematurely. */
    fake_task.threads[2].state            = THREAD_BLOCKED;
    fake_task.threads[2].event_blocked_on = AUTH_WAIT_SENTINEL;
    fake_task.threads[2].suspend_count    = 1u;
    if (rc == 0 && auth_prepare_wake_waiter_locked(&fake_task, 2u) != 0) rc = 5;
    if (rc == 0 && fake_task.threads[2].event_blocked_on != (struct event *)0) rc = 6;

    /* 5. Live, unsuspended auth waiter IS woken and its sentinel cleared. */
    fake_task.threads[3].state            = THREAD_BLOCKED;
    fake_task.threads[3].event_blocked_on = AUTH_WAIT_SENTINEL;
    fake_task.threads[3].suspend_count    = 0u;
    if (rc == 0 && auth_prepare_wake_waiter_locked(&fake_task, 3u) != 1) rc = 7;
    if (rc == 0 && fake_task.threads[3].event_blocked_on != (struct event *)0) rc = 8;

    /* 6. TASK_DEAD waiter is never woken even with sentinel set. */
    fake_task.state                       = TASK_DEAD;
    fake_task.threads[3].event_blocked_on = AUTH_WAIT_SENTINEL;
    if (rc == 0 && auth_prepare_wake_waiter_locked(&fake_task, 3u) != 0) rc = 9;

    spin_unlock_irqrestore(&s_auth_q_lock, flags);
    return rc;
}
#endif
