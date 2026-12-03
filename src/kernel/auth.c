/* ============================================================================
 * auth.c -- Kernel password hashing (Monocypher Argon2i + kernel CSPRNG)
 *
 * Uses the vendored Monocypher 4.0.2 crypto_argon2() (CRYPTO_ARGON2_I,
 * m=4096 KiB = 4 MiB, passes=3, lanes=1, tag=64 bytes), constant-time
 * crypto_verify64(), and crypto_wipe() to scrub caller-owned stack secrets.
 *
 * Serialization: non-blocking atomic try-lock (s_auth_busy) around each hash,
 * whose 4 MiB Argon2i work area is allocated for it and freed after it, so at
 * most one area exists at a time. No scheduler wait queues, no yield()
 * loop, and no priority mutation, so it is SMP-safe across all CPUs and cannot
 * starve a suspended owner's resumer or clobber unrelated priority changes.
 * ============================================================================ */

#include "kernel/auth.h"
#include "kernel/csprng.h"
#include "kernel/klog.h"
#include "kernel/mm/pmm.h"
#include "kernel/sched/irql.h"
#include "kernel/sched/spinlock.h"
#include "libc/string.h"
#include "libs/monocypher/monocypher.h"

/* ---- Module state -------------------------------------------------------- */

static uint32_t  s_auth_init_done = 0;
static uint32_t  s_auth_ready     = 0;
static uint32_t  s_auth_busy      = 0;

#ifdef KERNEL_TESTS
static uint32_t  s_auth_test_degraded = 0;
#endif

_Static_assert(AUTH_HASH_HEX_LEN == 160u, "stored hash hex length must be 160");
_Static_assert(AUTH_HASH_STR_SIZE == 161u, "stored hash buffer must include NUL");
_Static_assert(AUTH_HASH_BYTES == 64u, "crypto_verify64 requires 64-byte tag");

/* ---- Internal helpers ---------------------------------------------------- */

static int auth_caller_context_ok(void)
{
    if (KeGetCurrentIrql() > APC_LEVEL || !irqs_enabled())
        return 0;
    return 1;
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

/* Non-blocking try-lock bounding Argon2i to one hash at a time, so at most one
 * 4 MiB work area exists however many callers race (a memory bound, not just
 * mutual exclusion: each hash allocates its own area).
 * WORKAROUND: non-blocking try-lock until kernel mutex.c lost-wakeup
 * (02-kernel-core/TODO-05 s6) and task.c reap-order (03-memory-concurrency/
 * TODO-07 s3) land. Swap to mutex_lock/mutex_unlock once those are fixed. */
static int auth_try_acquire_work_area(void)
{
    return (__atomic_exchange_n(&s_auth_busy, 1u, __ATOMIC_ACQUIRE) == 0u) ? 1 : 0;
}

static void auth_release_work_area(void)
{
    __atomic_store_n(&s_auth_busy, 0u, __ATOMIC_RELEASE);
}

/* Compute the 64-byte Argon2i tag into `tag_out` in a 4 MiB work area
 * allocated for this hash and freed after it. Hashing runs at logon and on a
 * password change, never continuously, so the area is not pinned for the whole
 * uptime (a pinned 4 MiB cost a small machine its contiguous wallpaper decode).
 * Caller must have validated auth_ready() and auth_caller_context_ok().
 * Returns 0 on success, AUTH_ERR_BUSY if another hash is running, or
 * AUTH_ERR_NOMEM if the work area cannot be allocated.
 * Note: vendored Monocypher 4.0.2 crypto_argon2() wipes all work-area blocks
 * through a volatile pointer before returning, so the frames go back to the
 * PMM already wiped. */
#ifndef KERNEL_TESTS
struct auth_work_obs;   /* tests only; production passes NULL */
#endif

static int auth_argon2i_compute(const char *password, uint32_t pass_len,
                                const uint8_t salt[AUTH_SALT_BYTES],
                                uint8_t tag_out[AUTH_HASH_BYTES],
                                struct auth_work_obs *obs)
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

    uintptr_t work_phys = 0;
    uint64_t  work_pages = 0;
    void     *work;

    if (!auth_try_acquire_work_area())
        return AUTH_ERR_BUSY;

    work = pmm_alloc_pages_hhdm(AUTH_ARGON2_WORK_BYTES, &work_phys, &work_pages);
    if (!work) {
        auth_release_work_area();
        klog(LOG_WARN, "auth", "argon2i work area allocation failed (%u KiB)",
             (uint64_t)AUTH_ARGON2_BLOCKS);
        return AUTH_ERR_NOMEM;
    }

    crypto_argon2(tag_out, AUTH_HASH_BYTES, work, cfg, in,
                  crypto_argon2_no_extras);

#ifdef KERNEL_TESTS
    {
        uint64_t released = pmm_free_contiguous(work_phys, work_pages);

        if (obs) {
            obs->phys = work_phys;
            obs->pages = work_pages;
            obs->released = released;
            obs->filled = 1;
        }
    }
#else
    (void)obs;
    pmm_free_contiguous(work_phys, work_pages);
#endif
    auth_release_work_area();
    return 0;
}

/* ---- Public API ---------------------------------------------------------- */

void auth_init(void)
{
    if (__atomic_load_n(&s_auth_init_done, __ATOMIC_ACQUIRE))
        return;
    __atomic_store_n(&s_auth_ready, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&s_auth_init_done, 1u, __ATOMIC_RELEASE);
    klog(LOG_INFO, "auth", "monocypher argon2i ready (m=%u passes=%u, work area per hash)",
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

static int auth_hash_core(const char *password, const uint8_t salt[AUTH_SALT_BYTES],
                          char hash_out[AUTH_HASH_STR_SIZE], struct auth_work_obs *obs)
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
     * hash_out (in-place aliasing) never corrupt their inputs before hashing
     * or on AUTH_ERR_BUSY retry. */
    memcpy(salt_copy, salt, AUTH_SALT_BYTES);
    int rc = auth_argon2i_compute(password, pass_len, salt_copy, tag, obs);
    if (rc != 0) {
        crypto_wipe(salt_copy, sizeof(salt_copy));
        crypto_wipe(tag, sizeof(tag));
        return rc;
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

int auth_hash_password(const char *password,
                       const uint8_t salt[AUTH_SALT_BYTES],
                       char hash_out[AUTH_HASH_STR_SIZE])
{
    return auth_hash_core(password, salt, hash_out, (struct auth_work_obs *)0);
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

    if (auth_argon2i_compute(password, pass_len, salt, computed_tag,
                             (struct auth_work_obs *)0) != 0) {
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

int auth_test_try_acquire_busy(void)
{
    return auth_try_acquire_work_area();
}

void auth_test_release_busy(void)
{
    auth_release_work_area();
}

int auth_test_hash_observed(const char *password, const uint8_t salt[AUTH_SALT_BYTES],
                            char hash_out[AUTH_HASH_STR_SIZE], struct auth_work_obs *obs)
{
    obs->filled = 0;
    return auth_hash_core(password, salt, hash_out, obs);
}
#endif
