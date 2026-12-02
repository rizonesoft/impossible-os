/* ============================================================================
 * auth.c -- Kernel password hashing (Monocypher Argon2i + kernel CSPRNG)
 *
 * Uses the vendored Monocypher 4.0.2 crypto_argon2() (CRYPTO_ARGON2_I,
 * m=4096 KiB = 4 MiB, passes=3, lanes=1, tag=64 bytes), constant-time
 * crypto_verify64(), and crypto_wipe() to scrub caller-owned stack secrets.
 *
 * Serialization: an unbounded FIFO intrusive wait queue (one stack-allocated
 * struct auth_waiter per contending thread) guarded by s_auth_q_lock with
 * direct ownership handoff. Every contending thread blocks in THREAD_BLOCKED
 * under the short spinlock before yield(), so there is no fixed waiter cap,
 * no lost-wakeup window, no higher-priority starvation of a lower-priority
 * owner, and maskable interrupts stay enabled across the Argon2i computation.
 * Non-BSP (AP) callers fail closed before touching BSP scheduler state.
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

struct auth_waiter {
    struct task        *task;
    uint32_t            tid;
    uint8_t             granted;
    struct auth_waiter *next;
};

static void               *s_work_area      = (void *)0;
static uintptr_t           s_work_phys      = 0;
static uint64_t            s_work_pages     = 0;
static uint32_t            s_auth_init_done = 0;
static uint32_t            s_auth_ready     = 0;
static spinlock_t          s_auth_q_lock    = SPINLOCK_INIT;
static uint32_t            s_auth_busy      = 0;
static struct auth_waiter *s_auth_q_head    = (struct auth_waiter *)0;
static struct auth_waiter *s_auth_q_tail    = (struct auth_waiter *)0;

#ifdef KERNEL_TESTS
static uint32_t            s_auth_test_degraded = 0;
static uint32_t            s_auth_test_force_ap = 0;
#endif

_Static_assert(AUTH_HASH_HEX_LEN == 160u, "stored hash hex length must be 160");
_Static_assert(AUTH_HASH_STR_SIZE == 161u, "stored hash buffer must include NUL");
_Static_assert(AUTH_HASH_BYTES == 64u, "crypto_verify64 requires 64-byte tag");

/* ---- Internal helpers ---------------------------------------------------- */

static int auth_caller_context_ok(void)
{
#ifdef KERNEL_TESTS
    if (__atomic_load_n(&s_auth_test_force_ap, __ATOMIC_ACQUIRE))
        return 0;
#endif
    if (smp_cpu_id() != 0u)
        return 0;
    if (KeGetCurrentIrql() > APC_LEVEL || !irqs_enabled())
        return 0;
    return 1;
}

static int auth_acquire(void)
{
    uint64_t flags;
    struct auth_waiter w;
    struct task *cur;
    struct thread *thr;

    spin_lock_irqsave(&s_auth_q_lock, &flags);
    if (!s_auth_busy) {
        s_auth_busy = 1u;
        spin_unlock_irqrestore(&s_auth_q_lock, flags);
        return 0;
    }

    cur = task_current();
    thr = thread_current();
    if (!cur || !thr) {
        spin_unlock_irqrestore(&s_auth_q_lock, flags);
        return -1;
    }

    w.task    = cur;
    w.tid     = thr->id;
    w.granted = 0;
    w.next    = (struct auth_waiter *)0;
    if (s_auth_q_tail) {
        s_auth_q_tail->next = &w;
        s_auth_q_tail = &w;
    } else {
        s_auth_q_head = &w;
        s_auth_q_tail = &w;
    }

    for (;;) {
        if (w.granted) {
            spin_unlock_irqrestore(&s_auth_q_lock, flags);
            return 0;
        }
        __atomic_store_n(&thr->state, THREAD_BLOCKED, __ATOMIC_RELEASE);
        spin_unlock_irqrestore(&s_auth_q_lock, flags);
        yield();
        spin_lock_irqsave(&s_auth_q_lock, &flags);
    }
}

static void auth_release(void)
{
    uint64_t flags;

    spin_lock_irqsave(&s_auth_q_lock, &flags);
    while (s_auth_q_head) {
        struct auth_waiter *w = s_auth_q_head;
        s_auth_q_head = w->next;
        if (!s_auth_q_head)
            s_auth_q_tail = (struct auth_waiter *)0;
        w->next = (struct auth_waiter *)0;

        if (w->task && w->tid < w->task->num_threads) {
            struct thread *wt = &w->task->threads[w->tid];
            uint32_t st = __atomic_load_n(&wt->state, __ATOMIC_ACQUIRE);
            if (st != THREAD_DEAD && st != THREAD_FREE) {
                /* Direct FIFO handoff: keep s_auth_busy = 1 and wake w. */
                w->granted = 1;
                task_wake_thread(w->task, w->tid);
                spin_unlock_irqrestore(&s_auth_q_lock, flags);
                return;
            }
        }
    }
    s_auth_busy = 0u;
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

int auth_test_set_force_ap(int force_ap)
{
    return (int)__atomic_exchange_n(&s_auth_test_force_ap,
                                    force_ap ? 1u : 0u,
                                    __ATOMIC_ACQ_REL);
}
#endif
