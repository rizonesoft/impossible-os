/* ============================================================================
 * auth.c -- Kernel password hashing (Monocypher Argon2i + kernel CSPRNG)
 *
 * Uses the vendored Monocypher 4.0.2 crypto_argon2() (CRYPTO_ARGON2_I,
 * m=4096 KiB = 4 MiB, passes=3, lanes=1, tag=64 bytes), constant-time
 * crypto_verify64(), and crypto_wipe() to scrub the work area and stack
 * secrets before releasing the lock.
 *
 * Serialization: an IRQ-enabled atomic yield lock (s_auth_busy) protects the
 * single boot-reserved 4 MiB work area. Unlike a spinlock, IRQs remain enabled
 * across the multi-millisecond Argon2i pass so timer ticks and HID polling are
 * never starved; unlike the current mutex wait-queue path, a contending thread
 * stays THREAD_READY and yields, so there is no lost-wakeup window.
 * ============================================================================ */

#include "kernel/auth.h"
#include "kernel/csprng.h"
#include "kernel/klog.h"
#include "kernel/mm/pmm.h"
#include "kernel/sched/irql.h"
#include "kernel/sched/task.h"
#include "libs/monocypher/monocypher.h"

/* ---- Module state -------------------------------------------------------- */

static void     *s_work_area      = (void *)0;
static uintptr_t s_work_phys      = 0;
static uint64_t  s_work_pages     = 0;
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

static void auth_lock(void)
{
    while (__atomic_exchange_n(&s_auth_busy, 1u, __ATOMIC_ACQUIRE) != 0u)
        thread_yield();
}

static void auth_unlock(void)
{
    __atomic_store_n(&s_auth_busy, 0u, __ATOMIC_RELEASE);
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
 * work area. Caller must have validated auth_ready() and IRQL <= APC_LEVEL. */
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

    auth_lock();
    crypto_argon2(tag_out, AUTH_HASH_BYTES, s_work_area, cfg, in,
                  crypto_argon2_no_extras);
    crypto_wipe(s_work_area, (size_t)AUTH_ARGON2_WORK_BYTES);
    auth_unlock();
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
    uint8_t  tag[AUTH_HASH_BYTES];

    if (hash_out)
        hash_out[0] = '\0';

    if (!password || !salt || !hash_out)
        return -1;
    if (!auth_ready())
        return -1;
    if (KeGetCurrentIrql() > APC_LEVEL)
        return -1;
    if (auth_bounded_strlen(password, AUTH_PASSWORD_MAX_LEN, &pass_len) != 0)
        return -1;

    auth_argon2i_compute(password, pass_len, salt, tag);

    auth_hex_encode(salt, AUTH_SALT_BYTES, hash_out);
    auth_hex_encode(tag, AUTH_HASH_BYTES, hash_out + (AUTH_SALT_BYTES * 2u));
    hash_out[AUTH_HASH_HEX_LEN] = '\0';

    crypto_wipe(tag, sizeof(tag));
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
    if (!auth_ready())
        return 0;
    if (KeGetCurrentIrql() > APC_LEVEL)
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
#endif
