/* ============================================================================
 * auth.h -- Kernel password hashing (Monocypher Argon2i + kernel CSPRNG)
 *
 * Provides memory-hard password hashing (Argon2i, 4 MiB work area, 3 passes,
 * 1 lane, 64-byte tag) with 16-byte random salts from csprng_fill() and
 * constant-time verification via crypto_verify64().
 *
 * Stored hash format v1 (NUL-terminated C string, AUTH_HASH_STR_SIZE = 161 bytes):
 *   {salt_hex32}{tag_hex128}\0
 * Persistent account records that store this format must carry a version
 * discriminator before future parameter migrations ship.
 *
 * Lifecycle:
 *   auth_init() marks the service ready. Each hash allocates its own 4 MiB
 *   Argon2 work area and frees it afterwards (nothing is pinned for the
 *   uptime); an allocation failure returns AUTH_ERR_NOMEM. Runtime calls
 *   must run at IRQL <= APC_LEVEL with hardware interrupts enabled
 *   (irqs_enabled()), and serialize across CPUs with a non-blocking atomic
 *   try-lock on the shared 4 MiB work area (no blocking wait or priority
 *   donation until mutex.c lost-wakeup in 02-kernel-core/TODO-05 s6 lands):
 *   contended auth_hash_password() returns AUTH_ERR_BUSY and contended
 *   auth_verify_password() fails closed (returns 0).
 *   If the work area cannot be allocated, hash returns AUTH_ERR_NOMEM and
 *   verify fails closed.
 * ============================================================================ */

#pragma once

#include "kernel/types.h"

/* ---- Parameters & sizes -------------------------------------------------- */

#define AUTH_SALT_BYTES         16u
#define AUTH_HASH_BYTES         64u
#define AUTH_HASH_HEX_LEN       ((AUTH_SALT_BYTES + AUTH_HASH_BYTES) * 2u) /* 160 */
#define AUTH_HASH_STR_SIZE      (AUTH_HASH_HEX_LEN + 1u)                   /* 161 (160 + NUL) */
#define AUTH_PASSWORD_MAX_LEN   1024u

#define AUTH_ARGON2_BLOCKS      4096u  /* 4096 x 1 KiB = 4 MiB work area */
#define AUTH_ARGON2_PASSES      3u
#define AUTH_ARGON2_LANES       1u
#define AUTH_ARGON2_WORK_BYTES  ((uint64_t)AUTH_ARGON2_BLOCKS * 1024ULL)

#define AUTH_ERR_BUSY           (-2)
#define AUTH_ERR_NOMEM          (-3)

/* ---- Lifecycle ----------------------------------------------------------- */

/* Mark password hashing ready. Called once in Phase 2; idempotent. It
 * reserves no memory: each hash allocates its 4 MiB work area itself. */
void auth_init(void);

/* Returns 1 once auth_init() has run (and the test seam has not forced the
 * degraded state), else 0. It promises no memory: a hash can still return
 * AUTH_ERR_NOMEM. */
int auth_ready(void);

/* ---- Password hashing & verification ------------------------------------- */

/* Fill a 16-byte random salt directly from the kernel CSPRNG (csprng_fill).
 * Returns 0 on success, -1 if salt_out is NULL. */
int auth_generate_salt(uint8_t salt_out[AUTH_SALT_BYTES]);

/* Hash `password` with `salt` using Monocypher Argon2i (m=4096, passes=3,
 * lanes=1, tag=64) and write the 160-char lowercase hex string plus NUL
 * terminator into `hash_out[AUTH_HASH_STR_SIZE]`.
 * Must be called at IRQL <= APC_LEVEL with interrupts enabled.
 * Supports in-place aliasing (password == hash_out or salt == hash_out).
 * Returns 0 on success, AUTH_ERR_BUSY (-2) if another caller currently holds
 * the 4 MiB work area (leaving hash_out untouched so aliased callers can retry
 * safely), AUTH_ERR_NOMEM (-3) if the 4 MiB work area cannot be allocated
 * (hash_out likewise untouched), or -1 on invalid input, elevated IRQL, IF=0,
 * or !auth_ready(). */
int auth_hash_password(const char *password,
                       const uint8_t salt[AUTH_SALT_BYTES],
                       char hash_out[AUTH_HASH_STR_SIZE]);

/* Verify `password` against a 160-char hex `stored_hash` ({salt_hex32}{tag_hex128})
 * using constant-time crypto_verify64().
 * Must be called at IRQL <= APC_LEVEL with interrupts enabled.
 * Returns 1 on match, 0 on mismatch, malformed input, elevated IRQL, IF=0,
 * another hash running, work-area allocation failure, or !auth_ready()
 * (fail-closed). */
int auth_verify_password(const char *password, const char *stored_hash);

#ifdef KERNEL_TESTS
/* Test-only seam: temporarily force degraded (not-ready) state.
 * Returns the previous degraded flag. */
int auth_test_set_degraded(int degraded);

/* Test-only seams: acquire/release the 4 MiB Argon2i work-area try-lock using
 * the production atomic try-lock path so tests never clobber a real owner.
 * auth_test_try_acquire_busy() returns 1 on acquisition, 0 if already busy.
 * Call auth_test_release_busy() ONLY after a successful acquisition. */
int  auth_test_try_acquire_busy(void);
void auth_test_release_busy(void);

/* What one hash did with its work area, filled by that call alone: the
 * physical run, its page count, and how many of its frames the call's own
 * free released (counted under the PMM lock). `filled` is set only when the
 * call reached the free. */
struct auth_work_obs {
    uintptr_t phys;
    uint64_t  pages;
    uint64_t  released;
    int       filled;
};

/* auth_hash_password that reports its own work-area use into *obs. */
int auth_test_hash_observed(const char *password, const uint8_t salt[AUTH_SALT_BYTES],
                            char hash_out[AUTH_HASH_STR_SIZE], struct auth_work_obs *obs);
#endif
