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
 * Boot lifecycle:
 *   auth_init() reserves the single 4 MiB Argon2 work area on the BSP BEFORE
 *   smp_init() so PMM allocation cannot race any AP worker. Runtime calls
 *   must run on the BSP (smp_cpu_id() == 0) at IRQL <= APC_LEVEL with hardware
 *   interrupts enabled (irqs_enabled()), and serialize on a static per-slot
 *   wait table (TASK_MAX * THREAD_MAX = 512 slots, PID-validated, zero stack
 *   pointers) with priority inheritance and non-handoff release so any number
 *   of waiters block cleanly, reaped waiters cannot dangle, dead tasks cannot
 *   strand the lock, and medium-priority threads cannot starve a higher-priority
 *   waiter. If boot reservation fails (OOM), auth_ready() returns 0 and both
 *   hash and verify fail closed.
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

/* ---- Lifecycle ----------------------------------------------------------- */

/* Reserve the 4 MiB Argon2i work area via pmm_alloc_pages_hhdm().
 * Must be called once on the BSP after PMM/HHDM init and BEFORE smp_init().
 * Idempotent. On OOM, degrades cleanly (auth_ready() == 0) and fails closed. */
void auth_init(void);

/* Returns 1 if the Argon2i work area is reserved and ready, 0 if degraded or
 * not yet initialized. */
int auth_ready(void);

/* ---- Password hashing & verification ------------------------------------- */

/* Fill a 16-byte random salt directly from the kernel CSPRNG (csprng_fill).
 * Returns 0 on success, -1 if salt_out is NULL. */
int auth_generate_salt(uint8_t salt_out[AUTH_SALT_BYTES]);

/* Hash `password` with `salt` using Monocypher Argon2i (m=4096, passes=3,
 * lanes=1, tag=64) and write the 160-char lowercase hex string plus NUL
 * terminator into `hash_out[AUTH_HASH_STR_SIZE]`.
 * Must be called at IRQL <= APC_LEVEL.
 * Returns 0 on success, -1 on invalid input, elevated IRQL, or !auth_ready(). */
int auth_hash_password(const char *password,
                       const uint8_t salt[AUTH_SALT_BYTES],
                       char hash_out[AUTH_HASH_STR_SIZE]);

/* Verify `password` against a 160-char hex `stored_hash` ({salt_hex32}{tag_hex128})
 * using constant-time crypto_verify64().
 * Must be called at IRQL <= APC_LEVEL.
 * Returns 1 on match, 0 on mismatch, malformed input, elevated IRQL, or
 * !auth_ready() (fail-closed). */
int auth_verify_password(const char *password, const char *stored_hash);

#ifdef KERNEL_TESTS
/* Test-only seam: temporarily force degraded (not-ready) state without freeing
 * or reallocating the boot-reserved PMM work area after SMP is online.
 * Returns the previous degraded flag. */
int auth_test_set_degraded(int degraded);

/* Test-only seam: override the CPU ID fed into the production `cpu_id != 0`
 * BSP check (0 = use real smp_cpu_id(), >0 = simulate AP cpu_id). */
uint32_t auth_test_set_cpu_id_override(uint32_t cpu_id);

/* Test-only seam: exercise priority-inheritance donation/restoration and
 * waiter wakeup guards (recycled-TID sentinel, TASK_DEAD, suspend_count)
 * against synthetic thread/task structs without disturbing live scheduler state.
 * Returns 0 if all internal invariants pass, nonzero error code otherwise. */
int auth_test_verify_wait_invariants(void);
#endif
