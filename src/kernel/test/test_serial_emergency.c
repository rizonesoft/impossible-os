/* ============================================================================
 * test_serial_emergency.c -- unit tests for the abort-safe serial acquire /
 * release policy (bare-metal-hardening: abort-safe panic serial).
 *
 * The property under test is the one the emergency path exists to provide:
 * acquisition NEVER blocks. `serial_write_emergency` itself cannot be unit
 * tested (it drives real UART ports and masks interrupts), so the lock policy
 * is split into `serial_emergency_acquire` / `serial_emergency_release`, which
 * operate on a CALLER-SUPPLIED spinlock. Every test below therefore runs
 * against a local fixture lock -- no UART, no g_serial_lock, no boot
 * infrastructure, and no way for a test to arm the one-way emergency latch and
 * degrade serial output for the rest of the boot.
 *
 * Covers:
 *   - free lock       -> acquire returns 1 and the lock is held afterwards
 *   - release(held=1) -> lock is released
 *   - HELD lock       -> acquire RETURNS (does not spin) and reports 0
 *   - release(held=0) -> does NOT release a lock this caller never acquired
 *   - NULL lock       -> acquire reports 0, release is a no-op (no deref)
 *   - the emergency latch is NOT armed during a normal boot
 *   - the wedged-transmitter budget: N timeouts saturate, a drain returns only
 *     the caller's own reservation, and the count is monotonic in timeouts
 *   - rerouted-write routing: the arming CPU is kept, others dropped, and both
 *     unknown cases fail OPEN
 *   - epoch-tokened reservations: a token from a dead epoch cannot spend the
 *     live epoch's charge, a refusal token is inert, and a same-epoch double
 *     return saturates instead of wrapping
 *   - per-CPU charge attribution: charges are recorded against the reserving
 *     CPU, voided across an epoch, and the refund is bounded by what that CPU
 *     actually holds
 *   - __kread_u8: the guarded caller-string read succeeds on valid kernel
 *     memory and rejects the operands that would #GP rather than #PF
 *   - g_serial_lock ownership: the owner word is paired with the lock across
 *     every acquisition path, and the park-time force-release is owner-scoped
 *   - NMI nesting depth: the signal the panic context predicate needs in order
 *     to see a fault taken INSIDE an NMI handler, which the vector cannot show
 * ============================================================================ */

#include "kernel/test/test.h"
#include "kernel/idt.h"            /* NMI nesting depth under test */
#include "kernel/panic.h"          /* panic_declared_ctx truth table */
#include "kernel/vectors.h"        /* VECTOR_NMI */
#include "kernel/drivers/serial.h"
#include "kernel/drivers/serial_emergency.h"
#include "kernel/boot_info.h"      /* BOOT_SERIAL_SOURCE_* -- port-selection rows */
#include "kernel/sched/spinlock.h"
#include "kernel/cpu_security.h"   /* __kread_u8 + __kstr_read_guarded (under test) */
#include "libc/string.h"           /* memset -- fixture buffer prefill */

/* Two distinct fixture identities. Concrete APIC ids rather than 0/1 so a test
 * that accidentally compared the RAW id against the ENCODED owner would fail
 * instead of coincidentally passing. */
#define TEST_SERIAL_ID_A   7u
#define TEST_SERIAL_ID_B   9u
#define TEST_SERIAL_OWNER_A  SERIAL_LOCK_OWNER_OF(TEST_SERIAL_ID_A)
#define TEST_SERIAL_OWNER_B  SERIAL_LOCK_OWNER_OF(TEST_SERIAL_ID_B)

static int test_serial_lock_held(const serial_lock_t *lock)
{
    return lock->owner != SERIAL_LOCK_FREE;
}

/* A free lock is acquirable, and acquisition takes it AND records the owner in
 * the same word -- there is no second store to observe. */
static void test_serial_emergency_acquire_free_lock(void)
{
    serial_lock_t lock = SERIAL_LOCK_INIT;
    int acquired;

    TEST_ASSERT_EQ(test_serial_lock_held(&lock), 0, "fixture lock starts free");

    acquired = serial_emergency_acquire(&lock, TEST_SERIAL_OWNER_A);
    TEST_ASSERT_EQ(acquired, 1, "acquire on a free lock reports success");
    TEST_ASSERT_EQ(lock.owner, TEST_SERIAL_OWNER_A,
                   "acquire took the lock AND recorded the owner in one word");

    serial_emergency_release(&lock, acquired);
    TEST_ASSERT_EQ(lock.owner, SERIAL_LOCK_FREE,
                   "release(acquired=1) frees the lock and clears the owner");
}

/* THE load-bearing test: acquiring a lock somebody else holds must RETURN,
 * reporting failure, rather than spinning. Reaching the assertion at all is
 * half the proof -- a blocking implementation hangs the suite here, which is
 * exactly the panic-path deadlock this section removes. */
static void test_serial_emergency_acquire_held_lock_does_not_block(void)
{
    serial_lock_t lock = SERIAL_LOCK_INIT;
    int acquired;

    /* Simulate the interrupted code holding the lock, as a DIFFERENT owner. */
    TEST_ASSERT_EQ(serial_lock_try_acquire_owned(&lock, TEST_SERIAL_OWNER_B), 1,
                   "fixture holder took the lock");

    acquired = serial_emergency_acquire(&lock, TEST_SERIAL_OWNER_A);
    TEST_ASSERT_EQ(acquired, 0, "acquire on a held lock reports failure");
    TEST_ASSERT_EQ(lock.owner, TEST_SERIAL_OWNER_B,
                   "the original holder still owns it, unchanged");

    TEST_ASSERT_EQ(serial_lock_try_release_owned(&lock, TEST_SERIAL_OWNER_B), 1,
                   "fixture holder released cleanly");
}

/* A caller that did NOT acquire must not release. Getting this wrong would let
 * the emergency writer free a lock the interrupted code still holds, corrupting
 * that code's critical section instead of merely interleaving bytes. */
static void test_serial_emergency_release_without_acquire_is_noop(void)
{
    serial_lock_t lock = SERIAL_LOCK_INIT;

    TEST_ASSERT_EQ(serial_lock_try_acquire_owned(&lock, TEST_SERIAL_OWNER_B), 1,
                   "fixture holder took the lock");

    serial_emergency_release(&lock, 0);
    TEST_ASSERT_EQ(lock.owner, TEST_SERIAL_OWNER_B,
                   "release(acquired=0) left the other owner's lock held");

    TEST_ASSERT_EQ(serial_lock_try_release_owned(&lock, TEST_SERIAL_OWNER_B), 1,
                   "fixture holder released cleanly");
}

/* The force-release path is owner-scoped: a CPU that owns nothing must leave a
 * live holder's lock ALONE. This is the branch that stops a parking CPU from
 * stealing the UART out from under a CPU that is still using it. */
static void test_serial_lock_release_wrong_owner_leaves_holder(void)
{
    serial_lock_t lock = SERIAL_LOCK_INIT;

    TEST_ASSERT_EQ(serial_lock_try_acquire_owned(&lock, TEST_SERIAL_OWNER_B), 1,
                   "holder B took the lock");

    TEST_ASSERT_EQ(serial_lock_try_release_owned(&lock, TEST_SERIAL_OWNER_A), 0,
                   "A does not own the lock, so its release reports failure");
    TEST_ASSERT_EQ(lock.owner, TEST_SERIAL_OWNER_B,
                   "B's live lock is left exactly as it was");

    /* And a force-release against a FREE lock must not claim it. */
    TEST_ASSERT_EQ(serial_lock_try_release_owned(&lock, TEST_SERIAL_OWNER_B), 1,
                   "B released its own lock");
    TEST_ASSERT_EQ(serial_lock_try_release_owned(&lock, TEST_SERIAL_OWNER_A), 0,
                   "releasing an already-free lock reports failure");
    TEST_ASSERT_EQ(lock.owner, SERIAL_LOCK_FREE, "the lock stayed free");
}

/* Same-owner re-entry must FAIL. This is the panic/NMI shape: an abort taken on
 * a CPU that already holds the lock re-enters the emergency writer and presents
 * the SAME encoded owner. Treating a matching owner as re-entrant success would
 * be a disaster -- the inner release would then free a lock the outer critical
 * section is still inside, permitting concurrent UART access with no signal.
 * The CAS gets this right for free by expecting FREE rather than comparing
 * owners, but nothing proved it until this test. */
/* An RTS/CTS console: the transmit wait sees THRE only while CTS is asserted. */
static void test_serial_tx_lsr_view_cts(void)
{
    TEST_ASSERT_EQ((uint64_t)serial_tx_lsr_view(0x60u, 0x00u, 1), 0x40u,
                   "CTS deasserted withholds THRE when flow control is required");
    TEST_ASSERT_EQ((uint64_t)serial_tx_lsr_view(0x60u, 0x10u, 1), 0x60u, "CTS asserted passes THRE");
    TEST_ASSERT_EQ((uint64_t)serial_tx_lsr_view(0x60u, 0x00u, 0), 0x60u,
                   "without flow control CTS is not consulted");
    TEST_ASSERT_EQ((uint64_t)serial_tx_lsr_view(0x01u, 0x00u, 1), 0x01u, "other LSR bits are kept");
}

static void test_serial_lock_same_owner_reentry_is_refused(void)
{
    serial_lock_t lock = SERIAL_LOCK_INIT;
    int outer, inner;

    outer = serial_emergency_acquire(&lock, TEST_SERIAL_OWNER_A);
    TEST_ASSERT_EQ(outer, 1, "the outer acquisition took the lock");

    inner = serial_emergency_acquire(&lock, TEST_SERIAL_OWNER_A);
    TEST_ASSERT_EQ(inner, 0, "the SAME owner is refused a second acquisition");
    TEST_ASSERT_EQ(lock.owner, TEST_SERIAL_OWNER_A,
                   "the outer ownership is left byte-identical");

    /* The nested caller must honour its own failed result: releasing on a failed
     * acquire is exactly the bug this shape would cause. */
    serial_emergency_release(&lock, inner);
    TEST_ASSERT_EQ(lock.owner, TEST_SERIAL_OWNER_A,
                   "a failed nested acquire releases nothing");

    serial_emergency_release(&lock, outer);
    TEST_ASSERT_EQ(lock.owner, SERIAL_LOCK_FREE,
                   "the original acquisition still releases cleanly");
}

/* The raw-id-to-encoded conversion the real handoff wrapper performs. Every
 * other fixture passes an already-encoded owner, so none of them would notice
 * serial_lock_release_if_owner() being changed to pass a raw id, a different
 * mask, or a different identity source -- and the visible symptom would only be
 * a parking CPU silently failing to hand back the UART. */
static void test_serial_lock_release_if_owner_for_encodes_raw_id(void)
{
    serial_lock_t lock = SERIAL_LOCK_INIT;

    /* Raw id 0 is the case a raw/encoded mix-up breaks first: encoded it is 1,
     * but passed through raw it would read as SERIAL_LOCK_FREE and be refused. */
    TEST_ASSERT_EQ(serial_lock_try_acquire_owned(&lock,
                                                 SERIAL_LOCK_OWNER_OF(0u)), 1,
                   "CPU 0 holds the lock");
    TEST_ASSERT_EQ(serial_lock_release_if_owner_for(&lock, 0u), 1,
                   "the wrapper encodes raw id 0 and releases it");
    TEST_ASSERT_EQ(lock.owner, SERIAL_LOCK_FREE, "the lock is free again");

    /* Top of the mask, the other end a wrong mask would break. */
    TEST_ASSERT_EQ(serial_lock_try_acquire_owned(
                       &lock, SERIAL_LOCK_OWNER_OF(SERIAL_LOCK_ID_MASK)), 1,
                   "the highest addressable CPU holds the lock");
    TEST_ASSERT_EQ(serial_lock_release_if_owner_for(&lock, SERIAL_LOCK_ID_MASK),
                   1, "the wrapper encodes the top of the mask and releases it");
    TEST_ASSERT_EQ(lock.owner, SERIAL_LOCK_FREE, "the lock is free again");

    /* A foreign id must still be refused THROUGH the wrapper, not just through
     * the policy call underneath it. */
    TEST_ASSERT_EQ(serial_lock_try_acquire_owned(&lock,
                                                 SERIAL_LOCK_OWNER_OF(3u)), 1,
                   "CPU 3 holds the lock");
    TEST_ASSERT_EQ(serial_lock_release_if_owner_for(&lock, 5u), 0,
                   "CPU 5 releases nothing it does not own");
    TEST_ASSERT_EQ(lock.owner, SERIAL_LOCK_OWNER_OF(3u),
                   "CPU 3's live lock is untouched");

    TEST_ASSERT_EQ(serial_lock_release_if_owner_for((serial_lock_t *)0, 3u), 0,
                   "a NULL lock is rejected without dereference");
    TEST_ASSERT_EQ(serial_lock_release_if_owner_for(&lock, 3u), 1,
                   "the real owner released cleanly through the wrapper");
}

/* SERIAL_LOCK_FREE is not a usable identity. It cannot come out of
 * SERIAL_LOCK_OWNER_OF, so it only reaches the policy from a caller that built
 * an owner some other way -- and accepting it would let an "acquire" store the
 * free value, taking the lock and leaving it unlocked at the same time. */
static void test_serial_lock_free_is_not_an_identity(void)
{
    serial_lock_t lock = SERIAL_LOCK_INIT;

    TEST_ASSERT_EQ(serial_lock_try_acquire_owned(&lock, SERIAL_LOCK_FREE), 0,
                   "acquiring as the free value is refused");
    TEST_ASSERT_EQ(lock.owner, SERIAL_LOCK_FREE, "the lock was not taken");

    TEST_ASSERT_EQ(serial_lock_try_acquire_owned(&lock, TEST_SERIAL_OWNER_A), 1,
                   "a real identity still acquires");
    TEST_ASSERT_EQ(serial_lock_try_release_owned(&lock, SERIAL_LOCK_FREE), 0,
                   "releasing as the free value is refused");
    TEST_ASSERT_EQ(lock.owner, TEST_SERIAL_OWNER_A, "the live holder is intact");

    TEST_ASSERT_EQ(serial_lock_try_release_owned(&lock, TEST_SERIAL_OWNER_A), 1,
                   "the real owner released cleanly");
}

/* Every APIC id the mask admits must round-trip to a DISTINCT owner value that
 * is never the free value. An encoding that aliased two ids would let one CPU
 * force-release another's lock; one that produced FREE would make a held lock
 * look free. */
static void test_serial_lock_owner_encoding_is_injective(void)
{
    uint32_t id;

    for (id = 0; id <= SERIAL_LOCK_ID_MASK; id++) {
        TEST_ASSERT_EQ(SERIAL_LOCK_OWNER_OF(id) != SERIAL_LOCK_FREE, 1,
                       "no APIC id encodes to the free value");
        TEST_ASSERT_EQ(SERIAL_LOCK_OWNER_OF(id), id + 1u,
                       "owner encoding is exactly id + 1 across the mask");
    }
    /* The mask is what makes it total: an id above it folds back in range
     * rather than producing a value the lock word could not hold. */
    TEST_ASSERT_EQ(SERIAL_LOCK_OWNER_OF(SERIAL_LOCK_ID_MASK + 1u),
                   SERIAL_LOCK_OWNER_OF(0u),
                   "ids above the mask fold, they do not escape it");
}

/* NULL must be inert on both halves -- the panic path is the worst possible
 * place to take a #PF out of a diagnostic helper. */
static void test_serial_emergency_null_lock_is_inert(void)
{
    /* A held witness lock stands in for unrelated kernel state: if a NULL
     * release performed a wild write instead of returning, the most likely
     * casualty is a neighbouring lock word. Asserting the witness is untouched
     * proves more than "the call returned" does. */
    serial_lock_t witness = SERIAL_LOCK_INIT;

    TEST_ASSERT_EQ(serial_emergency_acquire((serial_lock_t *)0,
                                            TEST_SERIAL_OWNER_A), 0,
                   "acquire(NULL) reports failure rather than dereferencing");
    TEST_ASSERT_EQ(serial_lock_try_release_owned((serial_lock_t *)0,
                                                 TEST_SERIAL_OWNER_A), 0,
                   "release(NULL) reports failure rather than dereferencing");

    TEST_ASSERT_EQ(serial_lock_try_acquire_owned(&witness, TEST_SERIAL_OWNER_B),
                   1, "witness lock held");

    /* acquired=1 is the hostile combination: a caller claiming it holds a lock
     * that does not exist. */
    serial_emergency_release((serial_lock_t *)0, 1);
    serial_emergency_release((serial_lock_t *)0, 0);

    TEST_ASSERT_EQ(witness.owner, TEST_SERIAL_OWNER_B,
                   "release(NULL, ...) left unrelated lock state untouched");

    TEST_ASSERT_EQ(serial_lock_try_release_owned(&witness, TEST_SERIAL_OWNER_B),
                   1, "witness released cleanly");
}

/* The latch is one-way and only a terminal path arms it. If this fails, some
 * boot path called serial_enter_emergency() and every subsequent serial write
 * in the system silently dropped to the unlocked, byte-interleaving path. */
static void test_serial_emergency_latch_not_armed_during_boot(void)
{
    TEST_ASSERT_EQ(serial_in_emergency(), 0,
                   "emergency mode is not armed on a healthy boot");
}


/* --- wedged-transmitter budget arithmetic ---------------------------------
 * This arithmetic already regressed once: a revision charged each timeout
 * twice, so the budget saturated after four full waits instead of eight, and
 * an earlier one zeroed the counter on every drained byte, which made the
 * "whole panic" bound meaningless for an intermittently-draining UART. Both
 * were found by review rather than by a test. These pin the contract. */

/* Reserving without returning is what a timeout does. Exactly
 * SERIAL_EMERG_STUCK_BYTES of them must fit, and the next must be refused. */
static void test_serial_emergency_budget_saturates(void)
{
    uint32_t granted = 0;
    uint32_t i;

    serial_emerg_reset_for_test();
    TEST_ASSERT_EQ(serial_emerg_waits(), 0, "budget starts unspent");

    /* 64 attempts is far past any sane ceiling; count how many are granted. */
    for (i = 0; i < 64u; i++) {
        if (serial_emerg_reserve() == SERIAL_EMERG_NO_TOKEN)
            break;
        granted++;
    }

    TEST_ASSERT_EQ(granted, 8, "exactly 8 full waits are granted before saturation");
    TEST_ASSERT_EQ(serial_emerg_waits(), 8, "charge equals the waits granted");
    TEST_ASSERT_EQ(serial_emerg_reserve(), SERIAL_EMERG_NO_TOKEN,
                   "a saturated budget refuses");

    serial_emerg_reset_for_test();
}

/* A byte that DRAINS returns its own reservation, so a healthy transmitter
 * never accumulates charge no matter how many bytes it sends. */
static void test_serial_emergency_budget_drain_returns_reservation(void)
{
    uint32_t i;

    serial_emerg_reset_for_test();

    for (i = 0; i < 32u; i++) {
        uint32_t token = serial_emerg_reserve();
        TEST_ASSERT_NEQ(token, SERIAL_EMERG_NO_TOKEN,
                       "healthy byte gets an allowance");
        serial_emerg_return(token);
    }

    TEST_ASSERT_EQ(serial_emerg_waits(), 0,
                   "32 drained bytes leave the budget unspent");

    serial_emerg_reset_for_test();
}

/* The mixed case the reset used to break: a success must return only its OWN
 * reservation, never erase a timeout already charged. */
static void test_serial_emergency_budget_drain_does_not_erase_timeout(void)
{
    uint32_t second;

    serial_emerg_reset_for_test();

    TEST_ASSERT_NEQ(serial_emerg_reserve(), SERIAL_EMERG_NO_TOKEN,
                   "first byte reserves");
    /* ...and times out: no return. */
    TEST_ASSERT_EQ(serial_emerg_waits(), 1, "timeout leaves its charge");

    second = serial_emerg_reserve();
    TEST_ASSERT_NEQ(second, SERIAL_EMERG_NO_TOKEN, "second byte reserves");
    serial_emerg_return(second);                /* ...and drains */

    TEST_ASSERT_EQ(serial_emerg_waits(), 1,
                   "a drained byte did not erase the earlier timeout's charge");

    serial_emerg_reset_for_test();
}


/* --- rerouted-write routing (owner vs non-owner vs unknown) ---------------
 * Once the latch is armed, an ordinary serial_write from the panic owner is the
 * crash evidence and must survive; one from a CPU still running user code is
 * stdout and must be discarded before it can take the lock or spend the
 * terminal budget. Getting the unknown cases wrong in the SAFE direction
 * matters most: a dropped panic record is worse than an interleaved one. */
static void test_serial_emergency_routing_owner_vs_other(void)
{
    TEST_ASSERT_EQ(serial_emerg_should_drop_for(3u, 3u), 0,
                   "the arming CPU's own rerouted write is kept");
    TEST_ASSERT_EQ(serial_emerg_should_drop_for(4u, 3u), 1,
                   "another CPU's rerouted write is dropped");
    TEST_ASSERT_EQ(serial_emerg_should_drop_for(0u, 1u), 1,
                   "CPU 0 is not special -- it drops when it is not the owner");
}

/* FAIL OPEN on either unknown: an unidentifiable writer, or no owner recorded
 * (arming happened on a CPU with no per-CPU data), must preserve output. */
static void test_serial_emergency_routing_fails_open(void)
{
    TEST_ASSERT_EQ(serial_emerg_should_drop_for(SERIAL_EMERG_NO_OWNER, 2u), 0,
                   "unidentifiable writer keeps its output");
    TEST_ASSERT_EQ(serial_emerg_should_drop_for(2u, SERIAL_EMERG_NO_OWNER), 0,
                   "no recorded owner keeps every writer's output");
    TEST_ASSERT_EQ(serial_emerg_should_drop_for(SERIAL_EMERG_NO_OWNER,
                                                SERIAL_EMERG_NO_OWNER), 0,
                   "both unknown still fails open");
}


/* Returning a token whose slot is ALREADY free must not corrupt the field --
 * the accounting must stay usable rather than wrapping to a saturated state.
 *
 * This pins the defensive behavior only. It deliberately does NOT assert that a
 * token is idempotent, because it is not: a slot index is handed straight back
 * out by the next reserve, so returning a stale token AFTER its slot has been
 * reallocated would release the new holder's charge. Tokens are single-use by
 * contract (see serial_emerg_return); this test covers the no-reallocation case
 * a defensive check can actually catch. */
static void test_serial_emergency_stale_return_does_not_corrupt_budget(void)
{
    uint32_t token;

    serial_emerg_reset_for_test();

    token = serial_emerg_reserve();
    TEST_ASSERT_NEQ(token, SERIAL_EMERG_NO_TOKEN, "reserved one allowance");
    serial_emerg_return(token);
    TEST_ASSERT_EQ(serial_emerg_waits(), 0, "the return gave the charge back");

    serial_emerg_return(token);             /* slot already free, none reissued */
    TEST_ASSERT_EQ(serial_emerg_waits(), 0,
                   "a return with nothing to give back left the field at zero");

    /* And the budget must still be fully usable afterwards -- a wrap would show
     * up here as a refusal, since a saturated field grants nothing. */
    token = serial_emerg_reserve();
    TEST_ASSERT_NEQ(token, SERIAL_EMERG_NO_TOKEN,
                   "the budget still grants allowances");
    TEST_ASSERT_EQ(serial_emerg_waits(), 1, "and charges exactly one for it");
    serial_emerg_return(token);

    serial_emerg_reset_for_test();
}

/* THE SECTION 17 REGRESSION TEST for the wedged-UART reservation.
 *
 * The hole: a reservation taken before an epoch is published, returned after it,
 * decremented the NEW epoch's charge -- so a panic could be granted up to a full
 * extra ceiling of full-length UART waits beyond the two-phase bound. The token
 * names the epoch its charge landed in, and a return validates it, so a stale
 * return now finds a bumped generation and does nothing. */
static void test_serial_emergency_stale_token_cannot_spend_new_epoch(void)
{
    uint32_t stale, fresh;

    serial_emerg_reset_for_test();

    stale = serial_emerg_reserve();             /* epoch A */
    TEST_ASSERT_NEQ(stale, SERIAL_EMERG_NO_TOKEN, "epoch A granted an allowance");

    serial_emerg_reset_for_test();              /* stands in for arming's clear */
    TEST_ASSERT_EQ(serial_emerg_waits(), 0, "the new epoch starts unspent");

    fresh = serial_emerg_reserve();             /* epoch B charges 1 */
    TEST_ASSERT_NEQ(fresh, SERIAL_EMERG_NO_TOKEN, "epoch B granted an allowance");
    TEST_ASSERT_EQ(serial_emerg_waits(), 1, "epoch B holds its own charge");

    serial_emerg_return(stale);                 /* the stale return arrives */
    TEST_ASSERT_EQ(serial_emerg_waits(), 1,
                   "a token from a dead epoch does not spend the live one");

    serial_emerg_return(fresh);                 /* the live one still works */
    TEST_ASSERT_EQ(serial_emerg_waits(), 0,
                   "a live token still returns its own charge");

    serial_emerg_reset_for_test();
}

/* An invalid token is inert. Reserve returns SERIAL_EMERG_NO_TOKEN when it
 * refuses, and that value must never decrement anything -- otherwise a caller
 * that was denied an allowance could still credit one back. */
static void test_serial_emergency_no_token_return_is_inert(void)
{
    uint32_t token;

    serial_emerg_reset_for_test();

    token = serial_emerg_reserve();
    TEST_ASSERT_NEQ(token, SERIAL_EMERG_NO_TOKEN, "reserved one allowance");
    TEST_ASSERT_EQ(serial_emerg_waits(), 1, "the charge is held");

    serial_emerg_return(SERIAL_EMERG_NO_TOKEN);
    TEST_ASSERT_EQ(serial_emerg_waits(), 1,
                   "returning a refusal token changes nothing");

    serial_emerg_reset_for_test();
}

/* Per-CPU charge attribution. The async-isolation refund needs to know what ITS
 * dump spent, and the global charge cannot say: a delta across two reads of a
 * shared counter credits another CPU's concurrent charge to whoever measured
 * last. These counters are per writer, so the difference is exact. */
static void test_serial_emergency_charges_are_attributed_per_cpu(void)
{
    uint32_t t1, t2;

    serial_emerg_reset_for_test();
    TEST_ASSERT_EQ(serial_emerg_charges_self(), 0,
                   "a fresh epoch holds no charges for this CPU");

    t1 = serial_emerg_reserve();
    t2 = serial_emerg_reserve();
    TEST_ASSERT_NEQ(t1, SERIAL_EMERG_NO_TOKEN, "first reserve granted");
    TEST_ASSERT_NEQ(t2, SERIAL_EMERG_NO_TOKEN, "second reserve granted");
    TEST_ASSERT_EQ(serial_emerg_charges_self(), 2,
                   "both reserves are recorded against this CPU");

    serial_emerg_return(t1);
    TEST_ASSERT_EQ(serial_emerg_charges_self(), 1,
                   "a return drops this CPU's held count");
    serial_emerg_return(t2);
    TEST_ASSERT_EQ(serial_emerg_charges_self(), 0,
                   "returning both leaves this CPU holding nothing");

    serial_emerg_reset_for_test();
}

/* A new epoch voids this CPU's recorded charges, because the publishing clear
 * erased them from the global budget too. Without this the refund would hand
 * back charges that no longer exist, replenishing a live panic's allowance. */
static void test_serial_emergency_charges_reset_across_epoch(void)
{
    serial_emerg_reset_for_test();

    TEST_ASSERT_NEQ(serial_emerg_reserve(), SERIAL_EMERG_NO_TOKEN, "charge taken");
    TEST_ASSERT_EQ(serial_emerg_charges_self(), 1, "this CPU holds it");

    serial_emerg_reset_for_test();
    TEST_ASSERT_EQ(serial_emerg_charges_self(), 0,
                   "a new epoch voids this CPU's old charges");
}

/* The reclamation is BOUNDED by what this CPU actually holds, and it REPORTS
 * what it freed, so a parking CPU cannot drain a concurrent writer's charge out
 * of the shared budget nor credit one that was never there. */
static void test_serial_emergency_reclaim_self_is_bounded(void)
{
    serial_emerg_reset_for_test();

    TEST_ASSERT_NEQ(serial_emerg_reserve(), SERIAL_EMERG_NO_TOKEN, "one charge taken");
    TEST_ASSERT_EQ(serial_emerg_waits(), 1, "budget shows the one charge");

    TEST_ASSERT_EQ(serial_emerg_reclaim_self(), 1u,
                   "the reclamation reports the one reservation it freed");
    TEST_ASSERT_EQ(serial_emerg_waits(), 0,
                   "and gave back exactly the reservation this CPU held");
    TEST_ASSERT_EQ(serial_emerg_charges_self(), 0, "so it holds nothing after");

    /* Reclaiming again must not go negative or credit the budget. */
    TEST_ASSERT_EQ(serial_emerg_reclaim_self(), 0u,
                   "a second reclamation finds nothing to free");
    TEST_ASSERT_EQ(serial_emerg_waits(), 0, "and credits nothing");

    serial_emerg_reset_for_test();
}

/* ABORT SCHEDULE 1: an abort immediately after the claim compare-exchange, with
 * no wait charged. The reservation was TAKEN and never spent, so a CPU parking
 * forever owes it back -- this is the leak in its simplest form. */
static void test_serial_emergency_reclaim_returns_an_untouched_reservation(void)
{
    serial_emerg_reset_for_test();

    TEST_ASSERT_NEQ(serial_emerg_reserve(), SERIAL_EMERG_NO_TOKEN,
                    "a reservation is taken and the abort lands here");
    TEST_ASSERT_EQ(serial_emerg_waits(), 1u, "it is outstanding against the budget");

    TEST_ASSERT_EQ(serial_emerg_reclaim_self(), 1u, "parking hands it back");
    TEST_ASSERT_EQ(serial_emerg_waits(), 0u,
                   "so the next panic gets the full budget, not a short one");

    serial_emerg_reset_for_test();
}

/* ABORT SCHEDULE 2: an abort after a timeout has been charged. A wait the
 * transmitter never answered is a charge the machine has already paid, and the
 * ceiling is monotonic in those -- so the parking path must leave it standing.
 *
 * This is the property that makes the whole design more than "refund
 * everything": without the TIMED-OUT mark the two schedules are byte-identical
 * and no reclamation can tell them apart. */
static void test_serial_emergency_reclaim_preserves_a_charged_timeout(void)
{
    uint32_t timed_out, untouched;

    serial_emerg_reset_for_test();

    timed_out = serial_emerg_reserve();
    TEST_ASSERT_NEQ(timed_out, SERIAL_EMERG_NO_TOKEN, "a reservation that will wait");
    untouched = serial_emerg_reserve();
    TEST_ASSERT_NEQ(untouched, SERIAL_EMERG_NO_TOKEN, "and one that never does");

    TEST_ASSERT_EQ((uint32_t)serial_emerg_mark_timeout(timed_out), 1u,
                   "the wait times out and the charge is recorded");
    TEST_ASSERT_EQ(serial_emerg_waits(), 2u, "both are outstanding");

    TEST_ASSERT_EQ(serial_emerg_reclaim_self(), 1u,
                   "parking reclaims ONLY the reservation that never waited");
    TEST_ASSERT_EQ(serial_emerg_waits(), 1u, "the real timeout still stands");
    TEST_ASSERT_EQ(serial_emerg_charges_self(), 1u,
                   "and is still attributed to the CPU that spent it");

    serial_emerg_reset_for_test();
}

/* Marking is a transition to a STATE, not the consumption of a one-shot token,
 * so a second mark is inert rather than corrupting -- and a mark from another
 * CPU's identity cannot charge a reservation it does not own. The second half is
 * the ceiling-integrity property: a foreign mark that stuck would let one CPU
 * make another CPU's reservation permanently unreclaimable. */
static void test_serial_emergency_mark_timeout_is_idempotent_and_owned(void)
{
    uint32_t token;

    serial_emerg_reset_for_test();
    serial_emerg_set_ledger_id_for_test(1u);

    token = serial_emerg_reserve();
    TEST_ASSERT_NEQ(token, SERIAL_EMERG_NO_TOKEN, "CPU 1 reserves");

    TEST_ASSERT_EQ((uint32_t)serial_emerg_mark_timeout(token), 1u, "and charges it");
    TEST_ASSERT_EQ((uint32_t)serial_emerg_mark_timeout(token), 1u,
                   "a second mark reports the same state and changes nothing");
    TEST_ASSERT_EQ(serial_emerg_waits(), 1u, "still exactly one charge");

    serial_emerg_set_ledger_id_for_test(2u);
    TEST_ASSERT_EQ((uint32_t)serial_emerg_mark_timeout(token), 0u,
                   "another CPU cannot charge a reservation it does not own");
    TEST_ASSERT_EQ((uint32_t)serial_emerg_reclaim_self(), 0u,
                   "nor reclaim it");
    TEST_ASSERT_EQ(serial_emerg_waits(), 1u, "CPU 1's charge is untouched");

    serial_emerg_set_ledger_id_for_test(1u);
    TEST_ASSERT_EQ(serial_emerg_reclaim_self(), 0u,
                   "and its owner leaves it standing too, because it really waited");

    serial_emerg_set_ledger_id_for_test(SERIAL_EMERG_NO_OWNER);
    serial_emerg_reset_for_test();
}

/* A STALE TOKEN CANNOT MAKE A NEW EPOCH'S RESERVATION UNRECLAIMABLE.
 *
 * The mark validates the claim word against the token's OWN generation, exactly
 * as the return does, so what it cannot do is reach a claim minted under a
 * later epoch. That is the property with teeth: a reservation belonging to the
 * new epoch, marked by an old token that happened to name the same slot, would
 * look like a genuine timeout forever -- permanently unreclaimable, and
 * subtracted from every later panic's budget.
 *
 * Marking the token's own DEAD claim is deliberately NOT asserted to fail. The
 * bump already retired that word: waits, charges_self and the reclamation all
 * gate on the live generation, so nothing counts it either way, and the next
 * reserve takes the slot by exact compare-exchange over whatever it holds. */
static void test_serial_emergency_mark_timeout_cannot_reach_a_new_epoch(void)
{
    uint32_t token;

    serial_emerg_reset_for_test();

    token = serial_emerg_reserve();
    TEST_ASSERT_NEQ(token, SERIAL_EMERG_NO_TOKEN, "a reservation in the old epoch");

    serial_emerg_reset_for_test();          /* publishes a new accounting epoch */
    TEST_ASSERT_EQ(serial_emerg_waits(), 0u,
                   "the bump retired it: nothing counts the dead claim");

    /* BEFORE the slot is reused. The publication leaves the old word in place,
     * so the stale token still matches the claim it minted -- and marking it
     * would be a write that can lose a concurrent reserve its exact
     * compare-exchange and make a sweep report a saturated budget with
     * allowances free. Rejected on the LIVE latch, not on the slot word. */
    TEST_ASSERT_EQ((uint32_t)serial_emerg_mark_timeout(token), 0u,
                   "a token from the retired epoch marks nothing");

    TEST_ASSERT_NEQ(serial_emerg_reserve(), SERIAL_EMERG_NO_TOKEN,
                    "a fresh reservation takes the slot in the new epoch");
    TEST_ASSERT_EQ((uint32_t)serial_emerg_mark_timeout(token), 0u,
                   "and the stale token cannot charge THAT one");
    TEST_ASSERT_EQ(serial_emerg_reclaim_self(), 1u,
                   "so the fresh reservation is still reclaimable on a park");
    TEST_ASSERT_EQ(serial_emerg_waits(), 0u, "and the budget comes back whole");

    serial_emerg_reset_for_test();
}

/* --- guarded caller-string read ------------------------------------------
 * __kread_u8 is what lets the emergency writer and panic_collect_evidence walk
 * a caller string whose pointer may itself be the corruption being reported.
 * The live unmapped-page recovery runs through page_fault_handler and is
 * serial-validated (it needs a real #PF); what is unit-testable is the
 * success path and the up-front rejections that must NOT reach the load,
 * because a non-canonical operand raises #GP, which a #PF fixup cannot catch. */
static void test_serial_emergency_kread_u8_reads_valid_bytes(void)
{
    const char src[4] = { 'O', 'K', '\0', 'x' };
    uint8_t     b     = 0xFFu;

    TEST_ASSERT_EQ((uint32_t)__kread_u8(&b, &src[0]), 0u,
                   "__kread_u8 on a valid kernel address succeeds");
    TEST_ASSERT_EQ((uint32_t)b, (uint32_t)'O', "and returns the byte at it");

    TEST_ASSERT_EQ((uint32_t)__kread_u8(&b, &src[2]), 0u,
                   "reading the terminator succeeds");
    TEST_ASSERT_EQ((uint32_t)b, 0u, "and reports it as zero, ending a walk");
}

/* --- bounded guarded string read (section 24) ----------------------------
 * __kstr_read_guarded is the same guarantee over a whole string in ONE
 * protected loop: the panic collector copied ~2,900 bytes through a call per
 * byte before its record was durable. As with __kread_u8 the live #PF recovery
 * is serial-validated; what is unit-testable is the copy semantics, the
 * terminator discipline, and the four stop reasons -- and the stop reason is
 * load-bearing, because a walk that clipped at the canonical boundary and
 * reported a clean terminator would render a corrupt pointer as complete text. */
static void test_kstr_read_guarded_copies_and_terminates(void)
{
    char dst[8];
    uint32_t stop = 0xFFu;

    memset(dst, 'Z', sizeof dst);
    TEST_ASSERT_EQ(__kstr_read_guarded(dst, "abc", sizeof dst, &stop), 3u,
                   "copies the payload length, excluding the terminator");
    TEST_ASSERT_EQ(stop, KSTR_STOP_NUL, "and reports the source terminator");
    TEST_ASSERT_EQ((uint32_t)dst[0], (uint32_t)'a', "first byte copied");
    TEST_ASSERT_EQ((uint32_t)dst[2], (uint32_t)'c', "last byte copied");
    TEST_ASSERT_EQ((uint32_t)dst[3], 0u, "destination is NUL-terminated");
    TEST_ASSERT_EQ((uint32_t)dst[4], (uint32_t)'Z',
                   "and nothing past the terminator is touched");

    /* An empty source stores nothing but must still terminate: the panic path
     * distinguishes this from unreadable by the stop reason, not by length. */
    memset(dst, 'Z', sizeof dst);
    TEST_ASSERT_EQ(__kstr_read_guarded(dst, "", sizeof dst, &stop), 0u,
                   "an empty source copies nothing");
    TEST_ASSERT_EQ(stop, KSTR_STOP_NUL, "and is reported as a clean terminator");
    TEST_ASSERT_EQ((uint32_t)dst[0], 0u, "with the destination terminated");
}

static void test_kstr_read_guarded_bounds_the_copy(void)
{
    char dst[4];
    uint32_t stop = 0xFFu;

    /* cap is the FULL destination size and the terminator is reserved inside
     * it, so a longer source yields cap-1 payload bytes and never overruns. */
    memset(dst, 'Z', sizeof dst);
    TEST_ASSERT_EQ(__kstr_read_guarded(dst, "abcdef", sizeof dst, &stop), 3u,
                   "a longer source is truncated to cap-1 payload bytes");
    TEST_ASSERT_EQ(stop, KSTR_STOP_CAP, "and reports budget exhaustion");
    TEST_ASSERT_EQ((uint32_t)dst[3], 0u, "the last byte is the terminator");

    /* cap 1 leaves room for the terminator only. */
    memset(dst, 'Z', sizeof dst);
    TEST_ASSERT_EQ(__kstr_read_guarded(dst, "abc", 1u, &stop), 0u,
                   "cap 1 copies no payload");
    TEST_ASSERT_EQ((uint32_t)dst[0], 0u, "but still terminates");
    TEST_ASSERT_EQ((uint32_t)dst[1], (uint32_t)'Z', "without touching dst[1]");

    /* cap 0 has nowhere to put a terminator, so it must write NOTHING. */
    memset(dst, 'Z', sizeof dst);
    TEST_ASSERT_EQ(__kstr_read_guarded(dst, "abc", 0u, &stop), 0u,
                   "cap 0 copies nothing");
    TEST_ASSERT_EQ((uint32_t)dst[0], (uint32_t)'Z',
                   "and writes no terminator it has no room for");
}

/* The stop reason must separate UNREADABLE from TERMINATED. A non-canonical
 * source is rejected before the load (a #GP there is not recoverable by a #PF
 * fixup), exactly as __kread_u8 rejects it -- and it must surface as NONCANON,
 * not as a clean empty string, or the panic path prints "no reason given" for a
 * pointer that was part of the corruption. */
static void test_kstr_read_guarded_reports_unreadable(void)
{
    char dst[8];
    uint32_t stop = 0xFFu;

    memset(dst, 'Z', sizeof dst);
    TEST_ASSERT_EQ(__kstr_read_guarded(dst, (const char *)0, sizeof dst, &stop),
                   0u, "a NULL source copies nothing");
    TEST_ASSERT_EQ(stop, KSTR_STOP_NONCANON,
                   "and is reported unreadable, not as a terminator");
    TEST_ASSERT_EQ((uint32_t)dst[0], 0u, "with the destination still terminated");

    /* Non-canonical: the middle of the 4-level hole. Same address family the
     * __kread_u8 rejection test uses. */
    memset(dst, 'Z', sizeof dst);
    TEST_ASSERT_EQ(__kstr_read_guarded(dst, (const char *)0x0000800000000000ull,
                                       sizeof dst, &stop), 0u,
                   "a non-canonical source copies nothing");
    TEST_ASSERT_EQ(stop, KSTR_STOP_NONCANON, "and reports NONCANON");

    /* stop is optional -- the collector passes NULL because a truncated field
     * in a forensic record IS the report. That must not fault. */
    memset(dst, 'Z', sizeof dst);
    TEST_ASSERT_EQ(__kstr_read_guarded(dst, "hi", sizeof dst, (uint32_t *)0), 2u,
                   "a NULL stop pointer is accepted");
}

/* The canonical-half CLIP, which is the half of the primitive a mapped-address
 * test cannot reach: a source whose RANGE runs off the end of its half has a
 * canonical base and a non-canonical interior, and the walk must stop at the
 * boundary and SAY so -- a silent clip would render a corrupt pointer as a
 * complete string, the one outcome the per-byte walk never produced. Exercising
 * it through the loop would need an address that is both on a half edge and
 * mapped, which no test can arrange, so the arithmetic is tested directly (same
 * reasoning as the fixup-lookup case below). */
static void test_kstr_read_budget_clips_at_the_canonical_half(void)
{
    char probe[8];
    int  clipped = 0xFF;

    /* An ordinary kernel address: cap binds, nothing is clipped. */
    TEST_ASSERT_EQ(kstr_read_budget(probe, sizeof probe, &clipped), 7u,
                   "an ordinary source gets the full cap-1 payload budget");
    TEST_ASSERT_EQ((uint32_t)clipped, 0u, "and is not reported as clipped");

    /* The LAST address of the low half: exactly one byte remains before the
     * canonical hole, so the budget must be 1 and the clip must be reported. */
    TEST_ASSERT_EQ(kstr_read_budget((const void *)0x00007FFFFFFFFFFFull, 8u,
                                    &clipped), 1u,
                   "the last low-half address leaves a one-byte budget");
    TEST_ASSERT_EQ((uint32_t)clipped, 1u, "and reports the clip");

    /* Four bytes short of the hole: the clip still binds, at 5. */
    TEST_ASSERT_EQ(kstr_read_budget((const void *)0x00007FFFFFFFFFFBull, 8u,
                                    &clipped), 5u,
                   "a source near the hole is clipped to what remains in-half");
    TEST_ASSERT_EQ((uint32_t)clipped, 1u, "and reports the clip");

    /* Five bytes short with cap 6 (budget 5): the half boundary and the cap
     * bind at the same value, and that is NOT a clip -- reporting one would
     * turn an ordinary truncation into an "unreadable" verdict. */
    TEST_ASSERT_EQ(kstr_read_budget((const void *)0x00007FFFFFFFFFFBull, 6u,
                                    &clipped), 5u,
                   "cap and boundary agreeing yields that budget");
    TEST_ASSERT_EQ((uint32_t)clipped, 0u, "and is not a clip");

    /* THE TOP OF THE ADDRESS SPACE. The high half ends at UINT64_MAX, so a
     * budget computed as (end - a) with an exclusive end would wrap to a huge
     * value here and hand the loop an unbounded walk. */
    TEST_ASSERT_EQ(kstr_read_budget((const void *)~(uint64_t)0, 8u, &clipped),
                   1u, "the top address yields one byte, not a wrapped budget");
    TEST_ASSERT_EQ((uint32_t)clipped, 1u, "and reports the clip");

    /* The BASE of the high half has the whole upper half ahead of it, so cap
     * binds -- the same arithmetic must not mistake a half start for an end. */
    TEST_ASSERT_EQ(kstr_read_budget((const void *)0xFFFF800000000000ull, 8u,
                                    &clipped), 7u,
                   "the high-half base gets the full budget");
    TEST_ASSERT_EQ((uint32_t)clipped, 0u, "and is not clipped");

    /* cap 0 has no payload and no terminator slot. */
    TEST_ASSERT_EQ(kstr_read_budget(probe, 0u, &clipped), 0u, "cap 0 -> 0");
    TEST_ASSERT_EQ((uint32_t)clipped, 0u, "and is not a clip");
}

/* The exception-table routing decision, testable without provoking a real #PF
 * (same reasoning as the __kread_u8 lookup case): a mistyped label or a dropped
 * direction check would still boot, and the loop would either stop recovering
 * or start swallowing unrelated kernel WRITE faults. */
static void test_kstr_read_fixup_lookup_routes_reads_only(void)
{
    extern char __kstr_read_fault[], __kstr_read_fixup[];
    uint64_t fault = (uint64_t)(uintptr_t)__kstr_read_fault;
    uint64_t out   = 0u;

    TEST_ASSERT_EQ((uint32_t)kstr_read_fixup_lookup(fault, 0, &out), 1u,
                   "a read fault at the guarded load is ours");
    TEST_ASSERT_EQ(out, (uint64_t)(uintptr_t)__kstr_read_fixup,
                   "and routes to this loop's own fixup");

    out = 0u;
    TEST_ASSERT_EQ((uint32_t)kstr_read_fixup_lookup(fault, 1, &out), 0u,
                   "a WRITE fault at that RIP is not ours (dst is trusted)");
    TEST_ASSERT_EQ(out, 0u, "and leaves the caller's fixup untouched");

    TEST_ASSERT_EQ((uint32_t)kstr_read_fixup_lookup(fault + 1u, 0, &out), 0u,
                   "a read fault at any other RIP is not ours");
    TEST_ASSERT_EQ((uint32_t)kstr_read_fixup_lookup(fault, 0, (uint64_t *)0), 0u,
                   "a NULL fixup out-parameter is rejected");

    /* The two guarded loads must not share a label: page_fault_handler matches
     * the EXACT faulting instruction, so an overlap would route one primitive's
     * fault into the other's fixup. */
    TEST_ASSERT_EQ((uint32_t)kread_u8_fixup_lookup(fault, 0, &out), 0u,
                   "the byte-load lookup does not claim the string-loop label");
}

/* A TOKEN CARRYING BITS THIS LEDGER NEVER MINTS AUTHORISES NOTHING.
 *
 * The validator used to extract its fields by mask and ignore everything else,
 * so a word with stray bits set validated and went on to release or charge a
 * live allowance. Bit 16 is the one that matters: it is reserved in the token
 * and it is SERIAL_CLAIM_TIMEDOUT in the claim word, so the two layouts collide
 * exactly there -- a claim word passed where a token belongs is the plausible
 * way this arrives, not a random corruption. */
static void test_serial_emergency_non_canonical_token_is_refused(void)
{
    uint32_t token;

    serial_emerg_reset_for_test();

    token = serial_emerg_reserve();
    TEST_ASSERT_NEQ(token, SERIAL_EMERG_NO_TOKEN, "a reservation is taken");
    TEST_ASSERT_EQ(serial_emerg_waits(), 1u, "and is outstanding");

    /* Bit 16: reserved in the token, the timed-out flag in the claim word. */
    TEST_ASSERT_EQ((uint32_t)serial_emerg_mark_timeout(token | 0x00010000u), 0u,
                   "a token with the claim's timed-out bit set marks nothing");
    serial_emerg_return(token | 0x00010000u);
    TEST_ASSERT_EQ(serial_emerg_waits(), 1u,
                   "and releases nothing: the charge still stands");

    /* Any other reserved bit is refused on the same rule, not by enumeration. */
    TEST_ASSERT_EQ((uint32_t)serial_emerg_mark_timeout(token | 0x40000000u), 0u,
                   "nor does a token with a high reserved bit set");
    serial_emerg_return(token | 0x00800000u);
    TEST_ASSERT_EQ(serial_emerg_waits(), 1u, "nor one with a middle reserved bit");

    /* The canonical token still works, so the check rejects strays rather than
     * everything -- the control that makes the assertions above mean something. */
    serial_emerg_return(token);
    TEST_ASSERT_EQ(serial_emerg_waits(), 0u,
                   "while the token as minted releases its own charge");

    serial_emerg_reset_for_test();
}

/* A CHARGED RESERVATION CANNOT BE GIVEN BACK THROUGH THE RETURN PATH EITHER.
 *
 * The reclamation is not the only way a charge could leak back into the budget:
 * serial_emerg_return reloads the claim word and releases it by exact compare,
 * and a marked word compares exactly as well as an unmarked one -- so without an
 * explicit refusal, returning a token after its wait timed out replenishes the
 * ceiling by one full-length wait on a UART already known to be wedged.
 *
 * Not reachable from serial_putchar_raw_bounded today, where a drain and a
 * timeout are mutually exclusive. Asserted anyway, because that is a property of
 * the single caller and this is a property of the ledger. */
static void test_serial_emergency_return_cannot_erase_a_charged_timeout(void)
{
    uint32_t token;

    serial_emerg_reset_for_test();

    token = serial_emerg_reserve();
    TEST_ASSERT_NEQ(token, SERIAL_EMERG_NO_TOKEN, "a reservation is taken");
    TEST_ASSERT_EQ((uint32_t)serial_emerg_mark_timeout(token), 1u,
                   "and its wait times out");

    serial_emerg_return(token);
    TEST_ASSERT_EQ(serial_emerg_waits(), 1u,
                   "returning the charged token gives nothing back");
    TEST_ASSERT_EQ(serial_emerg_charges_self(), 1u,
                   "the charge is still attributed to the CPU that spent it");
    TEST_ASSERT_EQ(serial_emerg_reclaim_self(), 0u,
                   "and a park does not free it either");

    serial_emerg_reset_for_test();
}

/* THE WHOLE BUDGET, AND ITS LAST SLOT. Every other reclaim test holds two or
 * three allowances, so a sweep that stopped one short -- the classic off-by-one
 * on SERIAL_EMERG_STUCK_BYTES -- would pass all of them while leaking one
 * full-length wait from every saturated parking CPU.
 *
 * Driven at exactly the ceiling, twice: once with the final allowance untouched
 * (it must come back) and once with only the final allowance charged (it must
 * stand while all the others come back). The pair pins both ends of the sweep. */
static void test_serial_emergency_reclaim_sweeps_the_whole_budget(void)
{
    uint32_t tokens[SERIAL_EMERG_STUCK_BYTES];
    uint32_t i;

    serial_emerg_reset_for_test();

    for (i = 0; i < SERIAL_EMERG_STUCK_BYTES; i++) {
        tokens[i] = serial_emerg_reserve();
        TEST_ASSERT_NEQ(tokens[i], SERIAL_EMERG_NO_TOKEN,
                        "the whole ceiling is reservable");
    }
    TEST_ASSERT_EQ(serial_emerg_waits(), SERIAL_EMERG_STUCK_BYTES,
                   "the budget is saturated");

    TEST_ASSERT_EQ(serial_emerg_reclaim_self(), SERIAL_EMERG_STUCK_BYTES,
                   "a park reclaims every allowance, including the last slot");
    TEST_ASSERT_EQ(serial_emerg_waits(), 0u, "so the budget comes back whole");

    /* Again, with ONLY the final allowance charged. */
    serial_emerg_reset_for_test();
    for (i = 0; i < SERIAL_EMERG_STUCK_BYTES; i++) {
        tokens[i] = serial_emerg_reserve();
        TEST_ASSERT_NEQ(tokens[i], SERIAL_EMERG_NO_TOKEN, "saturated again");
    }
    TEST_ASSERT_EQ((uint32_t)serial_emerg_mark_timeout(
                       tokens[SERIAL_EMERG_STUCK_BYTES - 1u]), 1u,
                   "the LAST allowance is the one that really waited");

    TEST_ASSERT_EQ(serial_emerg_reclaim_self(), SERIAL_EMERG_STUCK_BYTES - 1u,
                   "the park reclaims every allowance except that one");
    TEST_ASSERT_EQ(serial_emerg_waits(), 1u, "which still stands");
    TEST_ASSERT_EQ(serial_emerg_charges_self(), 1u, "and is still attributed");

    serial_emerg_reset_for_test();
}

/* THE DEFECT SECTION 29 EXISTS TO FIX, written as the schedule that produced it.
 *
 * An outer panic invocation takes a reservation. A nested abort lands inside its
 * dump and samples what this CPU holds -- which ALREADY INCLUDES the outer one --
 * then takes a reservation of its own and parks the CPU forever. The old refund
 * gave back `charges_self() - charges_before`, which is 1, so the outer
 * reservation stayed charged with nobody alive to return it.
 *
 * The reclamation is not a delta and therefore covers both. The entry sample is
 * still taken here, deliberately, because it is what makes the fixture a
 * regression test rather than a restatement: it is the exact quantity the broken
 * arithmetic was built from, and asserting the reclamation EXCEEDS it is what a
 * reintroduced delta would fail. */
static void test_serial_emergency_reclaim_covers_a_nested_invocation(void)
{
    uint32_t charges_before;

    serial_emerg_reset_for_test();

    /* The outer invocation's dump. */
    TEST_ASSERT_NEQ(serial_emerg_reserve(), SERIAL_EMERG_NO_TOKEN,
                    "the outer dump takes a reservation");

    /* The nested abort's entry snapshot: the outer charge is already inside it. */
    charges_before = serial_emerg_charges_self();
    TEST_ASSERT_EQ(charges_before, 1u,
                   "the nested invocation's baseline already contains the outer charge");

    TEST_ASSERT_NEQ(serial_emerg_reserve(), SERIAL_EMERG_NO_TOKEN,
                    "the nested dump takes one of its own");
    TEST_ASSERT_EQ(serial_emerg_charges_self(), 2u, "so this CPU now holds two");

    /* What the delta refund would have handed back: 2 - 1 = 1, leaving the outer
     * reservation leaked for the rest of the epoch. */
    TEST_ASSERT_EQ(serial_emerg_reclaim_self(), 2u,
                   "the parking CPU reclaims BOTH, not just what the nested dump spent");
    TEST_ASSERT_EQ(serial_emerg_waits(), 0u,
                   "so a later real panic finds the whole budget, not a short one");

    serial_emerg_reset_for_test();
}

/* THE per-CPU isolation property, proved on one CPU via the ledger-identity
 * seam. Without this every reserve/reclaim in the suite runs under one identity,
 * so a global counter would pass every other test in this file. */
static void test_serial_emergency_reclaim_isolated_between_cpu_ids(void)
{
    serial_emerg_reset_for_test();

    serial_emerg_set_ledger_id_for_test(1u);
    TEST_ASSERT_NEQ(serial_emerg_reserve(), SERIAL_EMERG_NO_TOKEN, "CPU 1 charges");
    TEST_ASSERT_EQ(serial_emerg_charges_self(), 1, "CPU 1 holds its charge");

    serial_emerg_set_ledger_id_for_test(2u);
    TEST_ASSERT_NEQ(serial_emerg_reserve(), SERIAL_EMERG_NO_TOKEN, "CPU 2 charges");
    TEST_ASSERT_EQ(serial_emerg_charges_self(), 1,
                   "CPU 2 holds only its own charge, not CPU 1's");
    TEST_ASSERT_EQ(serial_emerg_waits(), 2, "the global budget shows both");

    /* CPU 2 parks and reclaims. CPU 1's reservation must not be touched. */
    TEST_ASSERT_EQ(serial_emerg_reclaim_self(), 1u,
                   "CPU 2 reclaims exactly its own reservation");
    TEST_ASSERT_EQ(serial_emerg_charges_self(), 0, "and holds nothing after");
    TEST_ASSERT_EQ(serial_emerg_waits(), 1,
                   "CPU 1's charge survived another CPU's reclamation");

    serial_emerg_set_ledger_id_for_test(1u);
    TEST_ASSERT_EQ(serial_emerg_charges_self(), 1,
                   "CPU 1 still holds exactly what it reserved");

    serial_emerg_set_ledger_id_for_test(SERIAL_EMERG_NO_OWNER);
    serial_emerg_reset_for_test();
}

/* The guarded read is OPT-IN. Written as a mutation test: flipping the
 * implementation to `ctx != PANIC_CTX_NMI` -- the natural-looking form -- would
 * route UNKNOWN callers through the IRETQ-based fixup and reintroduce the
 * nested-NMI IST2 hazard, and this is the assertion that catches it. */
static void test_serial_emergency_guarded_read_context_is_opt_in(void)
{
    TEST_ASSERT_EQ(serial_emerg_ctx_allows_guarded_read(PANIC_CTX_NORMAL), 1,
                   "the ordinary panic / #DF / #MC context may use the guarded read");
    TEST_ASSERT_EQ(serial_emerg_ctx_allows_guarded_read(PANIC_CTX_NMI), 0,
                   "NMI context must not: the fixup IRETQ re-arms NMI delivery");
    TEST_ASSERT_EQ(serial_emerg_ctx_allows_guarded_read(PANIC_CTX_UNKNOWN), 0,
                   "an undeclared context takes the restrictive answer");
    TEST_ASSERT_EQ(serial_emerg_ctx_allows_guarded_read(3u), 0,
                   "an unrecognized context value degrades safely");
    TEST_ASSERT_EQ(serial_emerg_ctx_allows_guarded_read(0xFFFFFFFFu), 0,
                   "and so does a wild one");
}

/* The exception-table wiring for the guarded read. The live fault-and-resume
 * path needs a real #PF and stays serial-validated; what is pinned here is the
 * routing DECISION, which would otherwise rot silently -- a mistyped label stops
 * recovery, and a dropped direction check starts swallowing unrelated kernel
 * write faults as if they were ours. */
static void test_serial_emergency_kread_u8_fixup_routing(void)
{
    extern char __kread_u8_fault[], __kread_u8_fixup[];
    uint64_t fault_rip = (uint64_t)(uintptr_t)__kread_u8_fault;
    uint64_t out       = 0u;

    TEST_ASSERT_EQ((uint32_t)kread_u8_fixup_lookup(fault_rip, 0, &out), 1u,
                   "a READ fault at the guarded load is ours");
    TEST_ASSERT_EQ(out, (uint64_t)(uintptr_t)__kread_u8_fixup,
                   "and it routes to that load's own fixup label");

    out = 0u;
    TEST_ASSERT_EQ((uint32_t)kread_u8_fixup_lookup(fault_rip, 1, &out), 0u,
                   "a WRITE fault at the same RIP is NOT ours");
    TEST_ASSERT_EQ(out, 0u, "and leaves the fixup output untouched");

    TEST_ASSERT_EQ((uint32_t)kread_u8_fixup_lookup(fault_rip + 1u, 0, &out), 0u,
                   "a read fault at any other RIP is not ours");
    TEST_ASSERT_EQ((uint32_t)kread_u8_fixup_lookup(fault_rip, 0, (uint64_t *)0), 0u,
                   "a NULL output pointer is rejected rather than dereferenced");
}

/* Slot IDENTITY, not just slot COUNT. Every other accounting test here would
 * still pass if reserve handed out the wrong slot or return cleared a
 * neighbour's, because popcounts do not change. This creates a HOLE among
 * occupied slots and pins which token comes back. */
static void test_serial_emergency_slot_reuse_picks_the_freed_slot(void)
{
    uint32_t t0, t1, t2, again;

    serial_emerg_reset_for_test();

    t0 = serial_emerg_reserve();
    t1 = serial_emerg_reserve();
    t2 = serial_emerg_reserve();
    TEST_ASSERT_EQ(serial_emerg_waits(), 3, "three slots occupied");
    TEST_ASSERT_NEQ(t0, t1, "each reservation gets a distinct token");
    TEST_ASSERT_NEQ(t1, t2, "and they keep being distinct");

    /* Free the MIDDLE one, leaving a hole between two live charges. */
    serial_emerg_return(t1);
    TEST_ASSERT_EQ(serial_emerg_waits(), 2, "exactly one slot was freed");

    again = serial_emerg_reserve();
    TEST_ASSERT_EQ(again, t1, "the freed slot is the one reissued");
    TEST_ASSERT_EQ(serial_emerg_waits(), 3, "and it is charged again");

    /* The neighbours must be untouched and still individually returnable. */
    serial_emerg_return(t0);
    TEST_ASSERT_EQ(serial_emerg_waits(), 2, "returning t0 released exactly one");
    serial_emerg_return(t2);
    TEST_ASSERT_EQ(serial_emerg_waits(), 1, "returning t2 released exactly one");
    serial_emerg_return(again);
    TEST_ASSERT_EQ(serial_emerg_waits(), 0, "all slots accounted for");
    TEST_ASSERT_EQ(serial_emerg_charges_self(), 0, "and the ledger agrees");

    serial_emerg_reset_for_test();
}

/* A malformed token must be rejected, not shifted by. The slot field is 8 bits
 * wide, so a corrupt token can name slot 32..255; `1u << 32` is undefined in C
 * and on x86 the count masks to 5 bits, which would turn slot 32 into bit 0 and
 * clear a LIVE charge while looking like a rejected token. */
static void test_serial_emergency_malformed_token_is_rejected(void)
{
    uint32_t held;
    uint32_t bad;

    serial_emerg_reset_for_test();

    held = serial_emerg_reserve();
    TEST_ASSERT_NEQ(held, SERIAL_EMERG_NO_TOKEN, "one real charge is held");
    TEST_ASSERT_EQ(serial_emerg_waits(), 1, "and the budget shows it");

    /* Slot 8 is past the ceiling; 32 and 255 are the shift-aliasing cases.
     *
     * The bad token REUSES held's generation and replaces only the slot byte.
     * Building it as TOKEN_VALID | bad would encode generation 0, and since the
     * suite resets the epoch repeatedly, `held` carries a nonzero generation --
     * so the generation check would reject every bad token before the shift was
     * ever reached, and this test would pass just as happily against the
     * unfixed code. Keeping the live generation is what makes slots 32 and 255
     * actually target the held slot under the buggy shift. */
    for (bad = 8u; bad != 0u; bad = (bad == 8u) ? 31u :
                                    (bad == 31u) ? 32u :
                                    (bad == 32u) ? 255u : 0u) {
        serial_emerg_return((held & ~(uint32_t)0xFFu) | bad);
        TEST_ASSERT_EQ(serial_emerg_waits(), 1,
                       "a token naming a nonexistent slot released nothing");
        TEST_ASSERT_EQ(serial_emerg_charges_self(), 1,
                       "and left the ledger alone");
    }

    /* A NONZERO token with the VALID bit cleared. Every other refusal case
     * above keeps VALID set, and the "no allowance" token is zero, so a
     * regression from testing `token & SERIAL_EMERG_TOKEN_VALID` to testing
     * `token != 0` would pass all of them -- and would then let a token
     * carrying a live generation and a live slot release a real charge,
     * lengthening the stall budget by a full-length wait. */
    serial_emerg_return(held & ~SERIAL_EMERG_TOKEN_VALID);
    TEST_ASSERT_EQ(serial_emerg_waits(), 1,
                   "a nonzero token without the VALID bit releases nothing");
    TEST_ASSERT_EQ(serial_emerg_charges_self(), 1,
                   "and the charge stays attributed to this CPU");

    serial_emerg_return(held);
    TEST_ASSERT_EQ(serial_emerg_waits(), 0, "the real token still works");

    serial_emerg_reset_for_test();
}

/* The OFF-to-INIT-to-ARMED transitions, tested through the pure helpers that
 * serial_enter_emergency itself uses -- the live latch is one-way and arming it
 * in a test would degrade serial output for the rest of the boot.
 *
 * The generation-preservation assertion is the load-bearing one: an earlier
 * revision dropped the generation in the claim, which rewound epoch identity and
 * let a deliberately-invalidated token return a live panic's charge. No
 * reset-based test can reach that transition. */
static void test_serial_emergency_latch_transitions_preserve_generation(void)
{
    /* An OFF word carrying generation 5. The reserved span that once held the
     * slot bitmap is set too, so a transition that leaked it back into a live
     * field would be visible rather than silently harmless. */
    uint32_t off   = (5u << 12) | (3u << 20);
    uint32_t claim = serial_emerg_claim_word(off, 7u);
    uint32_t armed;

    TEST_ASSERT_EQ((claim >> 12) & 0xFFu, 5u,
                   "OFF->INIT PRESERVES the generation, never rewinds it");
    TEST_ASSERT_EQ(claim & 0xFFu, 7u, "and records the claiming owner");
    TEST_ASSERT_EQ(claim & 0xC0000000u, 0x40000000u, "and the state is INIT");
    TEST_ASSERT_EQ(claim & 0x0FF00000u, 0u,
                   "and leaves the reserved span clear rather than carrying it");

    armed = serial_emerg_publish_word(claim);
    TEST_ASSERT_EQ((armed >> 12) & 0xFFu, 6u,
                   "INIT->ARMED ADVANCES the generation exactly once");
    TEST_ASSERT_EQ(armed & 0xFFu, 7u, "while keeping the owner immutable");
    TEST_ASSERT_EQ(armed & 0xC0000000u, 0x80000000u, "and the state is ARMED");
    TEST_ASSERT_EQ(armed & 0x0FF00000u, 0u, "and the reserved span stays clear");
}

/* THE ALLOWANCE IS RELEASED BY THE GENERATION BUMP, NOT BY A SECOND PASS.
 *
 * This is the property that replaced the explicit slot-bitmap clear: every
 * outstanding claim carries the epoch it was taken in, so advancing the
 * generation invalidates all of them at once. Asserted through the reset hook,
 * which starts a new epoch exactly as the publishing compare-exchange does. */
static void test_serial_emergency_epoch_bump_releases_every_allowance(void)
{
    uint32_t held[SERIAL_EMERG_STUCK_BYTES];
    uint32_t i, n = 0;

    serial_emerg_reset_for_test();

    while (n < SERIAL_EMERG_STUCK_BYTES) {
        uint32_t t = serial_emerg_reserve();
        if (t == SERIAL_EMERG_NO_TOKEN) break;
        held[n++] = t;
    }
    TEST_ASSERT_EQ(n, SERIAL_EMERG_STUCK_BYTES,
                   "every advertised allowance can actually be reserved");
    TEST_ASSERT_EQ(serial_emerg_waits(), SERIAL_EMERG_STUCK_BYTES,
                   "and each one reads back as an outstanding charge");
    TEST_ASSERT_EQ(serial_emerg_reserve(), SERIAL_EMERG_NO_TOKEN,
                   "a saturated budget refuses rather than exceeding the ceiling");

    serial_emerg_reset_for_test();
    TEST_ASSERT_EQ(serial_emerg_waits(), 0u,
                   "one generation bump releases every allowance at once");
    TEST_ASSERT_EQ(serial_emerg_charges_self(), 0u,
                   "and leaves nothing attributed to this CPU");

    /* Stale claims must be RECLAIMABLE, not merely uncounted: the words are
     * deliberately never cleared, so a reserve that could not take them over
     * would strand the whole budget after the first epoch. */
    for (i = 0; i < n; i++)
        serial_emerg_return(held[i]);
    TEST_ASSERT_EQ(serial_emerg_waits(), 0u,
                   "and a token from the dead epoch releases nothing");

    n = 0;
    while (n < SERIAL_EMERG_STUCK_BYTES) {
        uint32_t t = serial_emerg_reserve();
        if (t == SERIAL_EMERG_NO_TOKEN) break;
        held[n++] = t;
    }
    TEST_ASSERT_EQ(n, SERIAL_EMERG_STUCK_BYTES,
                   "the full budget is reclaimable in the fresh epoch");

    for (i = 0; i < n; i++)
        serial_emerg_return(held[i]);
    serial_emerg_reset_for_test();
}

/* EVERY ALLOWANCE IS REACHABLE, not just the lowest free one.
 *
 * A reserve that stopped at the first slot it could not take would report the
 * budget exhausted while most of it sat idle. Driven here by holding a claim on
 * slot 0 and requiring the remaining allowances to still be issued. */
static void test_serial_emergency_reserve_sweeps_past_a_held_slot(void)
{
    uint32_t first, t, n = 0;
    uint32_t held[SERIAL_EMERG_STUCK_BYTES];

    serial_emerg_reset_for_test();

    first = serial_emerg_reserve();
    TEST_ASSERT_EQ(first & SERIAL_EMERG_TOKEN_VALID, SERIAL_EMERG_TOKEN_VALID,
                   "the first reservation succeeds");
    TEST_ASSERT_EQ(first & 0xFFu, 0u, "and takes the lowest allowance");

    while ((t = serial_emerg_reserve()) != SERIAL_EMERG_NO_TOKEN)
        held[n++] = t;

    TEST_ASSERT_EQ(n, SERIAL_EMERG_STUCK_BYTES - 1u,
                   "the held slot costs exactly one allowance, not the rest");
    TEST_ASSERT_EQ(serial_emerg_waits(), SERIAL_EMERG_STUCK_BYTES,
                   "and the budget reads fully spent, never short");

    serial_emerg_return(first);
    while (n--)
        serial_emerg_return(held[n]);
    TEST_ASSERT_EQ(serial_emerg_waits(), 0u, "returning them all clears the budget");
    serial_emerg_reset_for_test();
}

/* A RETURN CANNOT CROSS CPUS. The claim records an owner, so a token handed to a
 * different CPU releases nothing -- otherwise one CPU could hand back a charge
 * attributed to another and put the ceiling back out by a full-length wait,
 * which is the failure the composite claim exists to make impossible. */
static void test_serial_emergency_return_rejects_a_foreign_owner(void)
{
    uint32_t token;

    serial_emerg_reset_for_test();
    serial_emerg_set_ledger_id_for_test(3u);

    token = serial_emerg_reserve();
    TEST_ASSERT_EQ(token & SERIAL_EMERG_TOKEN_VALID, SERIAL_EMERG_TOKEN_VALID,
                   "CPU 3 takes an allowance");
    TEST_ASSERT_EQ(serial_emerg_charges_self(), 1u, "and is charged for it");

    serial_emerg_set_ledger_id_for_test(4u);
    TEST_ASSERT_EQ(serial_emerg_charges_self(), 0u,
                   "another CPU is charged nothing for it");
    serial_emerg_return(token);
    TEST_ASSERT_EQ(serial_emerg_waits(), 1u,
                   "and returning CPU 3's token releases nothing");
    TEST_ASSERT_EQ(serial_emerg_reclaim_self(), 0u,
                   "nor can a parking CPU reclaim a charge it does not own");
    TEST_ASSERT_EQ(serial_emerg_waits(), 1u, "so the charge still stands");

    serial_emerg_set_ledger_id_for_test(3u);
    serial_emerg_return(token);
    TEST_ASSERT_EQ(serial_emerg_waits(), 0u,
                   "while the owning CPU releases exactly its own charge");

    serial_emerg_set_ledger_id_for_test(SERIAL_EMERG_NO_OWNER);
    serial_emerg_reset_for_test();
}

/* THE OVERRIDE RESTORE IS PROVED, NOT PERFORMED.
 *
 * Every owner-isolation test above ends by storing SERIAL_EMERG_NO_OWNER, and
 * none of them exercises ledger identity afterwards -- so a restore path that
 * left a fake id selected would pass all of them, silently attribute later
 * suites' charges to a CPU that does not exist, and undermine exactly the
 * attribution evidence those tests are cited for.
 *
 * The fake id is derived from the real one rather than fixed, because a
 * hardcoded fake that happened to equal this machine's APIC id would make the
 * isolation assertion vacuous on that machine only. */
static void test_serial_emergency_restore_ledger_identity(void *unused)
{
    (void)unused;
    serial_emerg_set_ledger_id_for_test(SERIAL_EMERG_NO_OWNER);
}

static void test_serial_emergency_ledger_override_restores(void)
{
    uint32_t real = cpu_panic_safe_apic_id() & 0xFFu;
    uint32_t fake = real ^ 1u;
    uint32_t token;

    /* Registered BEFORE the overrides, and NOT because an assertion could end
     * the test early -- TEST_ASSERT_EQ records a failure and returns, it does
     * not unwind. The reason is ordering: a cleanup registered after the first
     * override would not exist yet if this function were ever restructured to
     * return between the two, and a fake ledger id surviving into later suites
     * misattributes their charges silently. */
    test_add_action(test_serial_emergency_restore_ledger_identity, 0);

    serial_emerg_reset_for_test();
    serial_emerg_set_ledger_id_for_test(SERIAL_EMERG_NO_OWNER);

    token = serial_emerg_reserve();
    TEST_ASSERT_NEQ(token, SERIAL_EMERG_NO_TOKEN, "the real identity reserves");
    TEST_ASSERT_EQ(serial_emerg_charges_self(), 1u,
                   "and NO_OWNER selects the real CPUID identity, not a stub");

    serial_emerg_set_ledger_id_for_test(fake);
    TEST_ASSERT_EQ(serial_emerg_charges_self(), 0u,
                   "a different id is charged nothing for it");

    serial_emerg_set_ledger_id_for_test(SERIAL_EMERG_NO_OWNER);
    TEST_ASSERT_EQ(serial_emerg_charges_self(), 1u,
                   "and restoring NO_OWNER selects the real identity again");

    serial_emerg_return(token);
    TEST_ASSERT_EQ(serial_emerg_waits(), 0u,
                   "so the restored identity can still return its own token");
    serial_emerg_reset_for_test();
}

/* THE CLAIM AND ITS EXACT INVERSE, driven directly.
 *
 * That the transition is ONE lock-prefixed instruction is not assertable from
 * here -- a two-step implementation reaches an identical post-state, which is
 * why tools/atomic-claim-check disassembles the built object instead. What IS
 * assertable is the exactness contract those instructions implement: a claim
 * lands only over the word the caller observed, and a release frees only the
 * claim the caller actually holds. */
static void test_serial_emergency_claim_is_exact(void)
{
    uint32_t gen;

    serial_emerg_reset_for_test();
    gen = 0u;

    /* Reserve slot 0 so the array holds a known live claim, then read the epoch
     * back out of the token rather than assuming it. */
    {
        uint32_t t = serial_emerg_reserve();
        TEST_ASSERT_EQ(t & SERIAL_EMERG_TOKEN_VALID, SERIAL_EMERG_TOKEN_VALID,
                       "a reservation succeeds on a fresh epoch");
        TEST_ASSERT_EQ(t & 0xFFu, 0u, "taking slot 0");
        gen = (t >> 8) & 0xFFu;
    }

    /* A TOKEN NEVER NAMES A DEAD EPOCH. The generation is read before the claim
     * compare-exchange and lives in a different word, so a publication can land
     * between them; reserve re-reads it afterwards and releases the claim rather
     * than handing back an allowance nothing counts while its holder still
     * spends a full-length wait. A single CPU cannot schedule that interleaving,
     * so what is asserted here is the post-condition it exists to guarantee. */
    TEST_ASSERT_EQ(gen, serial_emerg_gen_for_test(),
                   "a granted token always names the LIVE epoch");

    /* A claim over a stale expectation must FAIL and change nothing: this is
     * what stops a second CPU from overwriting a live charge. */
    TEST_ASSERT_EQ((uint32_t)serial_emerg_claim_slot(0u, 0u /*expect FREE*/,
                                                     gen, 9u), 0u,
                   "claiming a live slot with a FREE expectation is refused");
    TEST_ASSERT_EQ(serial_emerg_waits(), 1u, "and the live charge still stands");
    TEST_ASSERT_EQ(serial_emerg_charges_self(), 1u,
                   "still attributed to the CPU that took it");

    /* A release over a wrong expectation must be equally inert. */
    TEST_ASSERT_EQ((uint32_t)serial_emerg_release_slot(0u, 0u), 0u,
                   "releasing with a stale expectation is refused");
    TEST_ASSERT_EQ(serial_emerg_waits(), 1u, "and frees nothing");

    /* An unheld slot is claimable, and the claim shows up as a charge owned by
     * the id the caller named. */
    TEST_ASSERT_EQ((uint32_t)serial_emerg_claim_slot(1u, 0u, gen, 9u), 1u,
                   "an unheld slot is claimable over a FREE expectation");
    TEST_ASSERT_EQ(serial_emerg_waits(), 2u, "which is a second outstanding charge");
    TEST_ASSERT_EQ((uint32_t)serial_emerg_release_slot(1u, 0u), 0u,
                   "and a mismatched release still cannot free it");

    serial_emerg_reset_for_test();
    TEST_ASSERT_EQ(serial_emerg_waits(), 0u, "the epoch bump clears both");
}

/* --- the emergency string walk (section 26) ------------------------------
 * The walk cuts a record into SERIAL_EMERG_CHUNK pieces, stops at
 * SERIAL_EMERG_MAX_CHARS, continues past a capacity stop but not past a fault,
 * and appends the unreadable marker after whatever it managed to read. None of
 * that was observable while every byte left through the UART, so a walk that
 * dropped the final partial chunk, stopped early on a capacity result, or
 * emitted the marker instead of the text would have looked identical.
 *
 * Static rather than a local: the collector is larger than a panic-path frame
 * should ever be, and the tests run one at a time. */
#define WALK_SINK_CAP  2048u
static struct {
    char     buf[WALK_SINK_CAP];
    uint32_t len;
    uint32_t calls;
    uint32_t first_len;
    uint32_t last_len;
    uint32_t overflow;
} g_walk;

static char g_walk_src[SERIAL_EMERG_MAX_CHARS + SERIAL_EMERG_CHUNK + 1u];

static void test_walk_collect(void *sink, const char *buf, uint32_t len)
{
    uint32_t i;

    (void)sink;
    if (len > WALK_SINK_CAP - g_walk.len) { g_walk.overflow++; return; }
    for (i = 0; i < len; i++)
        g_walk.buf[g_walk.len + i] = buf[i];
    g_walk.len += len;
    if (!g_walk.calls)
        g_walk.first_len = len;
    g_walk.last_len = len;
    g_walk.calls++;
}

static void test_walk_reset(void)
{
    memset(&g_walk, 0, sizeof g_walk);
}

/* Fill a source of `n` printable characters and terminate it. */
static const char *test_walk_source(uint32_t n)
{
    uint32_t i;

    for (i = 0; i < n; i++)
        g_walk_src[i] = (char)('a' + (i % 26u));
    g_walk_src[n] = '\0';
    return g_walk_src;
}

static void test_serial_emergency_walk_cuts_records_at_the_chunk_edge(void)
{
    /* Shorter than one chunk: one emission of exactly the payload. */
    test_walk_reset();
    serial_emerg_walk_for_test("panic", PANIC_CTX_NORMAL, test_walk_collect, 0);
    TEST_ASSERT_EQ(g_walk.calls, 1u, "a short record is emitted in one piece");
    TEST_ASSERT_EQ(g_walk.len, 5u, "of exactly its own length");
    TEST_ASSERT_EQ((uint32_t)(memcmp(g_walk.buf, "panic", 5u) == 0), 1u,
                   "and the bytes are the caller's, unaltered");

    /* Exactly one chunk. The guarded read reports a TERMINATOR stop here, not a
     * capacity one: the walk passes cap = budget + 1 because the primitive
     * reserves a byte for the terminator, so a 128-byte string is copied whole
     * and its NUL is reached. The capacity path is what the next case drives. */
    test_walk_reset();
    serial_emerg_walk_for_test(test_walk_source(SERIAL_EMERG_CHUNK),
                               PANIC_CTX_NORMAL, test_walk_collect, 0);
    TEST_ASSERT_EQ(g_walk.len, SERIAL_EMERG_CHUNK,
                   "a full-chunk record emits every byte and no more");
    TEST_ASSERT_EQ(g_walk.calls, 1u, "in a single emission");

    /* One byte past the edge: the capacity stop must CONTINUE the walk, and the
     * trailing partial chunk must not be dropped. */
    test_walk_reset();
    serial_emerg_walk_for_test(test_walk_source(SERIAL_EMERG_CHUNK + 1u),
                               PANIC_CTX_NORMAL, test_walk_collect, 0);
    TEST_ASSERT_EQ(g_walk.calls, 2u,
                   "a record past the chunk edge continues past the capacity stop");
    TEST_ASSERT_EQ(g_walk.first_len, SERIAL_EMERG_CHUNK, "a full first chunk");
    TEST_ASSERT_EQ(g_walk.last_len, 1u, "and the trailing byte is not dropped");
    TEST_ASSERT_EQ(g_walk.len, SERIAL_EMERG_CHUNK + 1u,
                   "so the whole record reaches the sink");
    TEST_ASSERT_EQ(g_walk.overflow, 0u, "and nothing overran the collector");
}

static void test_serial_emergency_walk_stops_at_the_character_ceiling(void)
{
    const char *src;

    /* EXACTLY the ceiling: every byte must survive, and the record must end
     * because the string ended, not because the walk clipped it. */
    test_walk_reset();
    src = test_walk_source(SERIAL_EMERG_MAX_CHARS);
    serial_emerg_walk_for_test(src, PANIC_CTX_NORMAL, test_walk_collect, 0);
    TEST_ASSERT_EQ(g_walk.len, SERIAL_EMERG_MAX_CHARS,
                   "a record of exactly the ceiling is emitted whole");
    TEST_ASSERT_EQ(g_walk.calls, SERIAL_EMERG_MAX_CHARS / SERIAL_EMERG_CHUNK,
                   "in whole chunks, with no short final emission");
    TEST_ASSERT_EQ((uint32_t)(memcmp(g_walk.buf, src, SERIAL_EMERG_MAX_CHARS) == 0),
                   1u, "byte for byte, in order");
    TEST_ASSERT_EQ(g_walk.overflow, 0u, "and nothing overran the collector");

    /* ONE byte over: the extra byte must be absent, not merely uncounted. The
     * adjacent boundaries are tested separately because an off-by-one that
     * clipped at MAX-1 or admitted MAX+1 still reports a plausible aggregate
     * length on a coarse over-long input. */
    test_walk_reset();
    src = test_walk_source(SERIAL_EMERG_MAX_CHARS + 1u);
    serial_emerg_walk_for_test(src, PANIC_CTX_NORMAL, test_walk_collect, 0);
    TEST_ASSERT_EQ(g_walk.len, SERIAL_EMERG_MAX_CHARS,
                   "one byte past the ceiling truncates to the ceiling exactly");
    TEST_ASSERT_EQ((uint32_t)(memcmp(g_walk.buf, src, SERIAL_EMERG_MAX_CHARS) == 0),
                   1u, "keeping every byte up to it");
    TEST_ASSERT_EQ(g_walk.last_len, SERIAL_EMERG_CHUNK,
                   "the final chunk is full, so the ceiling clipped it, not the walk");

    /* Well past the ceiling: the same answer, so the bound is the ceiling and
     * not some property of how far the source happened to run. */
    test_walk_reset();
    serial_emerg_walk_for_test(
        test_walk_source(SERIAL_EMERG_MAX_CHARS + SERIAL_EMERG_CHUNK),
        PANIC_CTX_NORMAL, test_walk_collect, 0);
    TEST_ASSERT_EQ(g_walk.len, SERIAL_EMERG_MAX_CHARS,
                   "and a far-over-long record stops at the same place");
    TEST_ASSERT_EQ(g_walk.overflow, 0u, "with nothing overrunning the collector");
}

/* An unreadable source must produce the marker rather than silence: an empty
 * tail is indistinguishable from a short string, and the difference is "that is
 * all it said" versus "the pointer describing the crash was itself corrupt".
 *
 * Driven with a NON-CANONICAL source, the same fault surface the guarded-read
 * tests above use: the live unmapped-page recovery needs a real #PF and is
 * serial-validated, while a non-canonical address is rejected before the load
 * and reaches the identical stop reason. */
static void test_serial_emergency_walk_marks_an_unreadable_source(void)
{
    static const char mark[] = "<truncated: unreadable>";

    test_walk_reset();
    serial_emerg_walk_for_test((const char *)0x0000800000000000ull,
                               PANIC_CTX_NORMAL, test_walk_collect, 0);

    TEST_ASSERT_EQ(g_walk.calls, 1u,
                   "an unreadable source still emits -- silence would be a lie");
    TEST_ASSERT_EQ(g_walk.len, (uint32_t)(sizeof mark - 1u),
                   "and what it emits is the marker, whole");
    TEST_ASSERT_EQ((uint32_t)(memcmp(g_walk.buf, mark, sizeof mark - 1u) == 0), 1u,
                   "with the exact text a serial log reader is looking for");

    /* A readable record must NOT carry it. */
    test_walk_reset();
    serial_emerg_walk_for_test("clean", PANIC_CTX_NORMAL, test_walk_collect, 0);
    TEST_ASSERT_EQ(g_walk.len, 5u, "a readable record ends without a marker");
}

/* NMI context takes the unguarded byte walk instead of the guarded loop, because
 * recovery through IRETQ would re-arm NMI delivery while the outer NMI still
 * owns IST2. It must divide the record identically -- the chunking is not a
 * property of which read primitive was used. */
static void test_serial_emergency_walk_chunks_alike_in_nmi_context(void)
{
    test_walk_reset();
    serial_emerg_walk_for_test(test_walk_source(SERIAL_EMERG_CHUNK + 1u),
                               PANIC_CTX_NMI, test_walk_collect, 0);

    TEST_ASSERT_EQ(g_walk.calls, 2u, "the unguarded walk chunks at the same edge");
    TEST_ASSERT_EQ(g_walk.first_len, SERIAL_EMERG_CHUNK, "with a full first chunk");
    TEST_ASSERT_EQ(g_walk.len, SERIAL_EMERG_CHUNK + 1u,
                   "and loses no byte of the record");

    test_walk_reset();
    serial_emerg_walk_for_test(
        test_walk_source(SERIAL_EMERG_MAX_CHARS + SERIAL_EMERG_CHUNK),
        PANIC_CTX_NMI, test_walk_collect, 0);
    TEST_ASSERT_EQ(g_walk.len, SERIAL_EMERG_MAX_CHARS,
                   "and honours the same character ceiling");
}

/* Neither a NULL record nor a NULL sink may walk anything: the panic path is the
 * worst possible place to take a fault out of a diagnostic helper. */
static void test_serial_emergency_walk_refuses_null_operands(void)
{
    test_walk_reset();
    serial_emerg_walk_for_test(0, PANIC_CTX_NORMAL, test_walk_collect, 0);
    TEST_ASSERT_EQ(g_walk.calls, 0u, "a NULL record emits nothing at all");

    serial_emerg_walk_for_test("text", PANIC_CTX_NORMAL, 0, 0);
    TEST_ASSERT_EQ(g_walk.calls, 0u, "and a NULL sink is inert rather than fatal");
}

static void test_serial_emergency_kread_u8_rejects_bad_operands(void)
{
    uint8_t b = 0xFFu;

    TEST_ASSERT_EQ((uint32_t)(int32_t)__kread_u8(&b, (const void *)0x0000800000000000ULL),
                   (uint32_t)(int32_t)-1,
                   "a non-canonical address is rejected before the load");
    TEST_ASSERT_EQ((uint32_t)(int32_t)__kread_u8((uint8_t *)0, (const void *)&b),
                   (uint32_t)(int32_t)-1,
                   "a NULL destination is rejected");
    TEST_ASSERT_EQ((uint32_t)b, 0xFFu,
                   "a rejected read leaves the destination untouched");
}

/* ---- g_serial_lock ownership handoff ----
 *
 * Against a FIXTURE lock and a FIXTURE owner word, never the real globals. An
 * earlier revision asserted on the live owner word directly; that was both racy
 * (on SMP another CPU may legitimately hold the serial lock at the instant of
 * the assertion, so the expected zero is nondeterministic under unrelated serial
 * traffic) and weak (it passed even with ownership recording removed entirely).
 * The fixture form proves the branch that actually prevents the hang: a matching
 * owner RELEASES the lock. */
static void test_serial_lock_handoff_releases_for_owner(void)
{
    serial_lock_t  fixture = SERIAL_LOCK_INIT;
    const uint32_t me      = SERIAL_LOCK_OWNER_OF(6u);

    /* The acquire IS the owner record now -- there is no separate word to seed,
     * which is precisely the property under test. */
    TEST_ASSERT_EQ(serial_lock_try_acquire_owned(&fixture, me), 1,
                   "acquiring a free lock records this owner in the same word");
    TEST_ASSERT_EQ(fixture.owner, me,
                   "the lock word names its holder with no second store");

    TEST_ASSERT_EQ(serial_lock_try_release_owned(&fixture, me), 1,
                   "the recorded owner is allowed to release the lock");
    TEST_ASSERT_EQ(fixture.owner, SERIAL_LOCK_FREE,
                   "a successful handoff clears the owner AND frees the lock -- "
                   "this is what stops the surviving CPU hanging on its next write");
}

/* The other half, and the one that must never fire: a CPU that does not own the
 * lock must leave a live holder completely untouched. Without this the park-time
 * release would be a way for one CPU to steal another CPU's serial lock. */
static void test_serial_lock_handoff_refuses_foreign_owner(void)
{
    serial_lock_t fixture = SERIAL_LOCK_INIT;

    TEST_ASSERT_EQ(serial_lock_try_acquire_owned(&fixture,
                                                 SERIAL_LOCK_OWNER_OF(6u)), 1,
                   "CPU 6 holds the fixture lock");

    TEST_ASSERT_EQ(serial_lock_try_release_owned(&fixture,
                                                 SERIAL_LOCK_OWNER_OF(8u)), 0,
                   "a CPU that does not own the lock releases nothing");
    TEST_ASSERT_EQ(fixture.owner, SERIAL_LOCK_OWNER_OF(6u),
                   "the real holder's record is left exactly as it was");

    TEST_ASSERT_EQ(serial_lock_try_release_owned(&fixture,
                                                 SERIAL_LOCK_OWNER_OF(6u)), 1,
                   "the live holder released cleanly");
}

/* Safe to call unconditionally: the panic async-park path invokes it without
 * knowing whether the faulting step held the lock at all. */
static void test_serial_lock_handoff_inert_when_unowned(void)
{
    serial_lock_t fixture = SERIAL_LOCK_INIT;

    TEST_ASSERT_EQ(serial_lock_try_release_owned(&fixture,
                                                 SERIAL_LOCK_OWNER_OF(4u)), 0,
                   "releasing a free, unowned lock reports no handoff");
    TEST_ASSERT_EQ(fixture.owner, SERIAL_LOCK_FREE, "the free lock stays free");

    TEST_ASSERT_EQ(serial_lock_try_release_owned((serial_lock_t *)0,
                                                 SERIAL_LOCK_OWNER_OF(4u)), 0,
                   "a NULL lock is rejected without dereference");
    TEST_ASSERT_EQ(serial_lock_try_acquire_owned((serial_lock_t *)0,
                                                 SERIAL_LOCK_OWNER_OF(4u)), 0,
                   "a NULL lock is rejected on the acquire side too");
}

/* ---- NMI nesting depth ----
 *
 * Pure per-CPU counter arithmetic: no boot infrastructure, no interrupt is
 * raised, and the test restores the depth it started from. The counter is what
 * lets the panic context predicate distinguish a fault taken INSIDE an NMI
 * handler (which must NOT use the fault-suppressed read, because its fixup
 * IRETQs and re-arms NMI over the outer NMI's live IST2 frames) from an ordinary
 * fault, in the case where frame->int_no names only the inner vector. */
static void test_nmi_depth_nests_and_unwinds(void)
{
    TEST_ASSERT_EQ(idt_nmi_depth_raw(), 0u,
                   "no NMI is in flight while the test suite runs");
    TEST_ASSERT_EQ((uint32_t)idt_in_nmi(), 0u,
                   "in_nmi is false at depth zero");

    idt_nmi_enter();
    TEST_ASSERT_EQ(idt_nmi_depth_raw(), 1u, "one enter raises the depth to 1");
    TEST_ASSERT_EQ((uint32_t)idt_in_nmi(), 1u, "in_nmi is true at depth 1");

    idt_nmi_enter();
    TEST_ASSERT_EQ(idt_nmi_depth_raw(), 2u, "the depth NESTS rather than latching");
    TEST_ASSERT_EQ((uint32_t)idt_in_nmi(), 1u, "in_nmi stays true while nested");

    idt_nmi_exit();
    TEST_ASSERT_EQ(idt_nmi_depth_raw(), 1u, "one exit unwinds one level only");
    TEST_ASSERT_EQ((uint32_t)idt_in_nmi(), 1u,
                   "in_nmi is STILL true with an outer NMI live -- the whole point");

    idt_nmi_exit();
    TEST_ASSERT_EQ(idt_nmi_depth_raw(), 0u, "the balanced pair returns to zero");
    TEST_ASSERT_EQ((uint32_t)idt_in_nmi(), 0u, "in_nmi is false once unwound");
}

/* An unbalanced exit must SATURATE, never wrap. Underflow would set the depth to
 * 0xFFFFFFFF and pin this CPU in "inside NMI" for the rest of the boot, silently
 * disabling the guarded read on a CPU that is not in an NMI at all -- turning a
 * safety signal into a permanent degradation. */
static void test_nmi_depth_exit_saturates_at_zero(void)
{
    TEST_ASSERT_EQ(idt_nmi_depth_raw(), 0u, "precondition: depth starts at zero");

    idt_nmi_exit();
    TEST_ASSERT_EQ(idt_nmi_depth_raw(), 0u,
                   "an unbalanced exit saturates at zero instead of wrapping");
    TEST_ASSERT_EQ((uint32_t)idt_in_nmi(), 0u,
                   "a saturated depth does not report a phantom NMI context");

    idt_nmi_exit();
    TEST_ASSERT_EQ(idt_nmi_depth_raw(), 0u, "repeated unbalanced exits stay at zero");
}

/* ---- the panic context decision itself ----
 *
 * The counter tests above prove only that a number goes up and down. THIS is the
 * assertion that pins the fix: reverting panic_declared_ctx to the old
 * vector-only predicate, or dropping the depth term at any consumer, restores
 * the guarded-read/IST2 corruption path -- and would leave every other test in
 * this file green. Needs neither a real NMI nor a real fault: a stack frame with
 * the vector field set and explicit depth manipulation is the whole input space.
 *
 * Restores the depth it borrows, so it cannot leak state into a later suite. */
static void test_panic_declared_ctx_vector_and_depth(void)
{
    struct interrupt_frame nmi_frame = {0};
    struct interrupt_frame pf_frame  = {0};

    nmi_frame.int_no = VECTOR_NMI;
    pf_frame.int_no  = 14u;             /* #PF -- the live nested-abort route */

    TEST_ASSERT_EQ(idt_nmi_depth_raw(), 0u, "precondition: depth starts at zero");

    TEST_ASSERT_EQ(panic_declared_ctx(&nmi_frame), (uint32_t)PANIC_CTX_NMI,
                   "a direct NMI entry is NMI context on the vector alone");
    TEST_ASSERT_EQ(panic_declared_ctx(&pf_frame), (uint32_t)PANIC_CTX_NORMAL,
                   "an ordinary page fault is NORMAL context at depth zero");
    TEST_ASSERT_EQ(panic_declared_ctx((struct interrupt_frame *)0),
                   (uint32_t)PANIC_CTX_NORMAL,
                   "a software panic outside any NMI is NORMAL context");

    idt_nmi_enter();

    /* THE CASE THE VECTOR CANNOT SEE: same page-fault frame, but taken INSIDE
     * an NMI handler. Vector says 14, depth says NMI, and NMI must win. */
    TEST_ASSERT_EQ(panic_declared_ctx(&pf_frame), (uint32_t)PANIC_CTX_NMI,
                   "a fault taken INSIDE an NMI is NMI context despite its vector");
    TEST_ASSERT_EQ(panic_declared_ctx((struct interrupt_frame *)0),
                   (uint32_t)PANIC_CTX_NMI,
                   "a NULL frame nested inside an NMI is still NMI context");
    TEST_ASSERT_EQ(panic_declared_ctx(&nmi_frame), (uint32_t)PANIC_CTX_NMI,
                   "an NMI frame at depth stays NMI context");

    idt_nmi_exit();

    TEST_ASSERT_EQ(panic_declared_ctx(&pf_frame), (uint32_t)PANIC_CTX_NORMAL,
                   "once the NMI unwinds, an ordinary fault is NORMAL again");
    TEST_ASSERT_EQ(idt_nmi_depth_raw(), 0u, "the test restores the depth it took");
}

/* The consequence, spelled out end to end: NMI context must DENY the guarded
 * read. Asserting the predicate and the gate separately would let a correct
 * classification feed a gate that ignores it. */
static void test_panic_nested_nmi_denies_guarded_read(void)
{
    struct interrupt_frame pf_frame = {0};

    pf_frame.int_no = 14u;

    TEST_ASSERT_EQ(serial_emerg_ctx_allows_guarded_read(panic_declared_ctx(&pf_frame)),
                   1, "an ordinary fault may use the fault-suppressed read");

    idt_nmi_enter();
    TEST_ASSERT_EQ(serial_emerg_ctx_allows_guarded_read(panic_declared_ctx(&pf_frame)),
                   0, "a fault nested inside an NMI must NOT use it -- its fixup "
                      "IRETQ would re-arm NMI over the outer NMI's IST2 frames");
    idt_nmi_exit();

    TEST_ASSERT_EQ(serial_emerg_ctx_allows_guarded_read(panic_declared_ctx(&pf_frame)),
                   1, "the guarded read is available again once unwound");
}

/* ---- Boot port-selection policy (S30) ----
 *
 * The rows below are the whole answer to "does a bootloader-reported port of 0
 * mean no UART". The load-bearing one is the NONE row: it must keep the
 * caller's default rather than return 0, because zeroing the port from
 * boot_info is the 2026-04-11 incident, where a machine whose COM1 worked lost
 * all kernel serial output to a scratch-register probe that false-negatived on
 * its firmware. The no-UART finding is carried by serial_uart_probed_absent()
 * and spends its effect on the emergency wait budget instead. */

static void test_serial_select_port_adopts_a_positive_probe(void)
{
    TEST_ASSERT_EQ((uint32_t)serial_select_port(0x2F8u, BOOT_SERIAL_SOURCE_PROBE,
                                                0x3F8u),
                   0x2F8u, "an I/O-probe result overrides the COM1 default");
    TEST_ASSERT_EQ((uint32_t)serial_select_port(0x3E8u, BOOT_SERIAL_SOURCE_SPCR,
                                                0x3F8u),
                   0x3E8u, "an SPCR base overrides the COM1 default");
}

static void test_serial_select_port_keeps_default_on_no_uart(void)
{
    TEST_ASSERT_EQ((uint32_t)serial_select_port(0u, BOOT_SERIAL_SOURCE_NONE,
                                                0x3F8u),
                   0x3F8u,
                   "a no-UART probe keeps the default rather than silencing output");
    TEST_ASSERT_EQ((uint32_t)serial_select_port(0x2F8u, BOOT_SERIAL_SOURCE_NONE,
                                                0x3F8u),
                   0x3F8u,
                   "the source governs: a base reported alongside NONE is not adopted");
}

static void test_serial_select_port_is_an_allowlist(void)
{
    /* NOT an anything-but-NONE test. This value decides which I/O port Phase 0
     * programs and the panic path writes to forever after, and boot_info's
     * header validation covers the envelope rather than this field -- so an
     * undefined source byte must not reach a default-positive branch and let
     * corrupted provenance pick a base. */
    TEST_ASSERT_EQ((uint32_t)serial_select_port(0x2F8u, 3u, 0x3F8u), 0x3F8u,
                   "an undefined source byte is refused, not treated as positive");
    TEST_ASSERT_EQ((uint32_t)serial_select_port(0x2F8u, 0xFFu, 0x3F8u), 0x3F8u,
                   "and so is 0xFF, which corruption is likeliest to produce");

    /* The scratch-register probe tries exactly COM1 and COM2, so a PROBE source
     * naming anything else did not come from that probe whatever it claims. */
    TEST_ASSERT_EQ((uint32_t)serial_select_port(0x3E8u, BOOT_SERIAL_SOURCE_PROBE,
                                                0x3F8u),
                   0x3F8u, "a PROBE source naming COM3 is refused");
    TEST_ASSERT_EQ((uint32_t)serial_select_port(SERIAL_PORT_COM1,
                                                BOOT_SERIAL_SOURCE_PROBE, 0x2F8u),
                   (uint32_t)SERIAL_PORT_COM1, "a PROBE source naming COM1 is adopted");
    TEST_ASSERT_EQ((uint32_t)serial_select_port(SERIAL_PORT_COM3,
                                                BOOT_SERIAL_SOURCE_SPCR, 0x3F8u),
                   (uint32_t)SERIAL_PORT_COM3,
                   "the same base IS adopted from SPCR, which may name COM3");
}

static void test_serial_select_port_refuses_a_non_legacy_base(void)
{
    /* With boot_info v26 body CRC-32C integrity active, SPCR accepts the four
     * legacy ISA COM bases below 0x1000 plus any 8-byte-aligned PCI/SuperIO
     * I/O base in [0x1000..SERIAL_PORT_BASE_MAX]. Fixed legacy hardware below
     * 0x1000 (motherboard ISA < 0x100, ATA 0x1F0/0x170, PCI CONFIG_ADDRESS
     * 0x0CF8), unaligned bases, and wrapping bases (> 0xFFF8) stay refused. */
    TEST_ASSERT_EQ((uint32_t)serial_select_port(0x0080u, BOOT_SERIAL_SOURCE_SPCR,
                                                0x3F8u),
                   0x3F8u, "motherboard POST port 0x80 is refused");
    TEST_ASSERT_EQ((uint32_t)serial_select_port(0x01F0u, BOOT_SERIAL_SOURCE_SPCR,
                                                0x3F8u),
                   0x3F8u, "primary ATA base 0x1F0 is refused");
    TEST_ASSERT_EQ((uint32_t)serial_select_port(0x0170u, BOOT_SERIAL_SOURCE_SPCR,
                                                0x3F8u),
                   0x3F8u, "secondary ATA base 0x170 is refused");
    TEST_ASSERT_EQ((uint32_t)serial_select_port(0x0CF8u, BOOT_SERIAL_SOURCE_SPCR,
                                                0x3F8u),
                   0x3F8u, "PCI CONFIG_ADDRESS 0x0CF8 is refused");
    TEST_ASSERT_EQ((uint32_t)serial_select_port(0x1001u, BOOT_SERIAL_SOURCE_SPCR,
                                                0x3F8u),
                   0x3F8u, "unaligned PCI/SuperIO base 0x1001 is refused");
    TEST_ASSERT_EQ((uint32_t)serial_select_port(0xFFF9u, BOOT_SERIAL_SOURCE_SPCR,
                                                0x3F8u),
                   0x3F8u, "wrapping base above SERIAL_PORT_BASE_MAX is refused");
    TEST_ASSERT_EQ((uint32_t)serial_select_port(0x1000u, BOOT_SERIAL_SOURCE_SPCR,
                                                0x3F8u),
                   0x1000u, "8-byte-aligned PCI/SuperIO base 0x1000 is adopted from SPCR");
    TEST_ASSERT_EQ((uint32_t)serial_select_port(0x3000u, BOOT_SERIAL_SOURCE_SPCR,
                                                0x3F8u),
                   0x3000u, "vendor-custom PCI UART base 0x3000 is adopted from SPCR");
    TEST_ASSERT_EQ((uint32_t)serial_select_port(SERIAL_PORT_BASE_MAX,
                                                BOOT_SERIAL_SOURCE_SPCR, 0x3F8u),
                   (uint32_t)SERIAL_PORT_BASE_MAX,
                   "aligned arithmetic ceiling 0xFFF8 is adopted from SPCR");
    TEST_ASSERT_EQ((uint32_t)serial_select_port(SERIAL_PORT_COM4,
                                                BOOT_SERIAL_SOURCE_SPCR, 0x3F8u),
                   (uint32_t)SERIAL_PORT_COM4, "COM4 from SPCR is adopted");
}

static void test_serial_select_port_keeps_default_on_a_contradiction(void)
{
    TEST_ASSERT_EQ((uint32_t)serial_select_port(0u, BOOT_SERIAL_SOURCE_SPCR,
                                                0x3F8u),
                   0x3F8u,
                   "a positive source naming no base is a contradiction: keep the default");
    TEST_ASSERT_EQ((uint32_t)serial_select_port(0u, BOOT_SERIAL_SOURCE_PROBE,
                                                0x3F8u),
                   0x3F8u,
                   "and the same holds for the I/O-probe source");
}

static void test_serial_select_port_never_returns_zero(void)
{
    /* THE INVARIANT THE DRIVER'S ABSENT ZERO-PORT GUARDS REST ON. s_serial_port
     * starts non-zero and this is its only other writer, so sweeping every
     * source across a present and an absent reported base must never produce a
     * base the driver would then outb() to. */
    static const uint8_t sources[] = {
        (uint8_t)BOOT_SERIAL_SOURCE_NONE, (uint8_t)BOOT_SERIAL_SOURCE_SPCR,
        (uint8_t)BOOT_SERIAL_SOURCE_PROBE, 0xFFu,
    };
    static const uint16_t ports[] = { 0u, 0x2F8u, 0xFFF8u };
    uint32_t s, p;

    for (s = 0u; s < (uint32_t)(sizeof sources / sizeof sources[0]); s++)
        for (p = 0u; p < (uint32_t)(sizeof ports / sizeof ports[0]); p++)
            TEST_ASSERT(serial_select_port(ports[p], sources[s], 0x3F8u) != 0u,
                        "no source and port pair can zero a non-zero default");
}

static void test_serial_first_probe_ready_always_sends(void)
{
    /* THE ROW THAT MAKES BELIEVING A NEGATIVE PROBE SAFE. A machine whose
     * scratch-register probe false-negatived still has a working transmitter,
     * and it answers the readiness check -- so the byte goes out before the
     * probed-absent state is ever consulted. Reversing these two tests is the
     * regression this assertion exists to catch. */
    TEST_ASSERT_EQ(serial_emerg_first_probe(1, 1), SERIAL_PROBE_SEND_NOW,
                   "a ready transmitter sends even when the boot probe found no UART");
    TEST_ASSERT_EQ(serial_emerg_first_probe(1, 0), SERIAL_PROBE_SEND_NOW,
                   "a ready transmitter sends without taking an allowance");
}

static void test_serial_probe_absent_retires_on_first_liveness(void)
{
    /* THE MULTI-BYTE SEQUENCE THE TRUTH TABLE ALONE DOES NOT COVER. On a
     * machine whose scratch probe false-negatived, byte 1 finds THRE set and
     * goes out; byte 2 is issued while byte 1 is still draining, finds THRE
     * CLEAR, and would take SKIP_WAIT -- emitting roughly one character of the
     * record and dropping the rest. One observed readiness therefore retires
     * the boot verdict permanently. */
    TEST_ASSERT_EQ(serial_emerg_probe_absent_next(1, 1), 0,
                   "a transmitter that answers retires the absent verdict");
    TEST_ASSERT_EQ(serial_emerg_first_probe(0, 0), SERIAL_PROBE_MAY_WAIT,
                   "so the NEXT busy byte waits instead of being dropped");
    TEST_ASSERT_EQ(serial_emerg_probe_absent_next(0, 1), 1,
                   "a transmitter that never answers keeps the verdict");
    TEST_ASSERT_EQ(serial_emerg_probe_absent_next(0, 0), 0,
                   "and the state never moves back from present to absent");
}

static void test_serial_first_probe_absent_never_waits(void)
{
    TEST_ASSERT_EQ(serial_emerg_first_probe(0, 1), SERIAL_PROBE_SKIP_WAIT,
                   "no UART plus no readiness drops the byte without reserving");
}

static void test_serial_first_probe_present_may_wait(void)
{
    TEST_ASSERT_EQ(serial_emerg_first_probe(0, 0), SERIAL_PROBE_MAY_WAIT,
                   "a real but busy transmitter takes the ordinary budget path");
}

/* The bounded acquire takes a free lock and forgets a recovered holder. */
static void test_serial_acquire_wait_free_lock(void)
{
    serial_lock_t lock = SERIAL_LOCK_INIT;
    volatile uint32_t gave_up = TEST_SERIAL_OWNER_B;

    TEST_ASSERT_EQ(serial_emergency_acquire_wait(&lock, TEST_SERIAL_OWNER_A, 0u, &gave_up), 1,
                   "a free lock is acquired even with no wait budget");
    TEST_ASSERT_EQ(lock.owner, TEST_SERIAL_OWNER_A, "and records the owner");
    TEST_ASSERT_EQ(gave_up, SERIAL_LOCK_FREE,
                   "a successful acquire clears the given-up holder");
    serial_emergency_release(&lock, 1);
}

/* A lock held by THIS owner is the interrupted code's: never waited on. The
 * budget is the largest there is, so a wait here would hang the suite. */
static void test_serial_acquire_wait_own_holder_returns(void)
{
    serial_lock_t lock = SERIAL_LOCK_INIT;
    volatile uint32_t gave_up = SERIAL_LOCK_FREE;

    TEST_ASSERT_EQ(serial_lock_try_acquire_owned(&lock, TEST_SERIAL_OWNER_A), 1,
                   "fixture: this owner already holds it");
    TEST_ASSERT_EQ(serial_emergency_acquire_wait(&lock, TEST_SERIAL_OWNER_A, 0xFFFFFFFFu,
                                                 &gave_up), 0,
                   "its own holder returns 0 at once");
    TEST_ASSERT_EQ(lock.owner, TEST_SERIAL_OWNER_A, "the lock word is untouched");
    TEST_ASSERT_EQ(gave_up, SERIAL_LOCK_FREE, "and nobody is marked given-up");
    serial_lock_try_release_owned(&lock, TEST_SERIAL_OWNER_A);
}

/* Another holder is waited on for the budget, then remembered, and a holder
 * already outlasting one full wait is not waited on again (the second call
 * has the largest budget, so waiting would hang the suite). */
static void test_serial_acquire_wait_gives_up_once(void)
{
    serial_lock_t lock = SERIAL_LOCK_INIT;
    volatile uint32_t gave_up = SERIAL_LOCK_FREE;

    TEST_ASSERT_EQ(serial_lock_try_acquire_owned(&lock, TEST_SERIAL_OWNER_B), 1,
                   "fixture: another owner holds it");
    TEST_ASSERT_EQ(serial_emergency_acquire_wait(&lock, TEST_SERIAL_OWNER_A, 64u, &gave_up), 0,
                   "a held lock is not acquired once the budget runs out");
    TEST_ASSERT_EQ(lock.owner, TEST_SERIAL_OWNER_B, "the holder keeps it");
    TEST_ASSERT_EQ(gave_up, TEST_SERIAL_OWNER_B, "and is remembered as given up on");
    TEST_ASSERT_EQ(serial_emergency_acquire_wait(&lock, TEST_SERIAL_OWNER_A, 0xFFFFFFFFu,
                                                 &gave_up), 0,
                   "a given-up holder is not waited on a second time");
    serial_lock_try_release_owned(&lock, TEST_SERIAL_OWNER_B);
}

/* Invalid input is refused with the lock word left as it was. */
static void test_serial_acquire_wait_invalid_input(void)
{
    serial_lock_t lock = SERIAL_LOCK_INIT;

    TEST_ASSERT_EQ(serial_emergency_acquire_wait((serial_lock_t *)0, TEST_SERIAL_OWNER_A, 0u,
                                                 (volatile uint32_t *)0), 0,
                   "a NULL lock is refused");
    TEST_ASSERT_EQ(serial_emergency_acquire_wait(&lock, SERIAL_LOCK_FREE, 0u,
                                                 (volatile uint32_t *)0), 0,
                   "the FREE owner is refused");
    TEST_ASSERT_EQ(lock.owner, SERIAL_LOCK_FREE, "and the lock stays free");
}

struct test_emit_guard_rec {
    uint32_t calls;
    uint64_t rflags_inside;
};

static void test_emit_guard_record(void *ctx)
{
    struct test_emit_guard_rec *r = (struct test_emit_guard_rec *)ctx;
    uint64_t rf = 0u;
    __asm__ volatile ("pushfq; pop %0" : "=r"(rf));
    r->calls++;
    r->rflags_inside = rf;
}

/* Suppressed UART (BOOT_SERIAL_SOURCE_EXCLUDED, port 0) must bail out of
 * serial_emergency_emit_guarded() BEFORE local_irq_save() so a recoverable
 * caller never returns with RFLAGS.IF cleared and zero UART accesses occur.
 * Uses an isolated recording backend without touching the live console UART. */
static void test_serial_suppressed_recoverable_preserves_if(void)
{
    struct test_emit_guard_rec rec;
    uint64_t rflags_before = 0u;
    uint64_t rflags_after  = 0u;

    /* 1. Suppressed path: zero backend calls, RFLAGS.IF untouched. */
    rec.calls = 0u;
    rec.rflags_inside = 0u;
    __asm__ volatile ("pushfq; pop %0" : "=r"(rflags_before));
    serial_emergency_emit_guarded(1, test_emit_guard_record, &rec);
    __asm__ volatile ("pushfq; pop %0" : "=r"(rflags_after));
    if ((rflags_before & (1ULL << 9)) != 0u &&
        (rflags_after  & (1ULL << 9)) == 0u) {
        __asm__ volatile ("sti");
    }
    TEST_ASSERT((rflags_before & (1ULL << 9)) != 0u,
                "interrupts are enabled before suppressed guarded emit");
    TEST_ASSERT_EQ(rflags_after & (1ULL << 9), rflags_before & (1ULL << 9),
                   "suppressed guarded emit preserves RFLAGS.IF");
    TEST_ASSERT_EQ(rec.calls, 0u,
                   "suppressed guarded emit performs zero UART backend calls");

    /* 2. Active path (IF=1 at entry): body runs with IRQs masked, IF restored. */
    rec.calls = 0u;
    rec.rflags_inside = (1ULL << 9);
    __asm__ volatile ("pushfq; pop %0" : "=r"(rflags_before));
    serial_emergency_emit_guarded(0, test_emit_guard_record, &rec);
    __asm__ volatile ("pushfq; pop %0" : "=r"(rflags_after));
    TEST_ASSERT_EQ(rec.calls, 1u,
                   "unsuppressed guarded emit invokes backend exactly once");
    TEST_ASSERT_EQ(rec.rflags_inside & (1ULL << 9), 0u,
                   "unsuppressed guarded emit runs backend with IRQs masked");
    TEST_ASSERT_EQ(rflags_after & (1ULL << 9), rflags_before & (1ULL << 9),
                   "unsuppressed guarded emit restores RFLAGS.IF on return");

    /* 3. Active path (IF=0 at entry): must NOT re-enable interrupts on return. */
    rec.calls = 0u;
    rec.rflags_inside = (1ULL << 9);
    uint64_t rflags_saved = 0u;
    uint64_t rflags_cli_after = 0u;
    __asm__ volatile ("pushfq; pop %0; cli" : "=r"(rflags_saved) :: "memory");
    serial_emergency_emit_guarded(0, test_emit_guard_record, &rec);
    __asm__ volatile ("pushfq; pop %0" : "=r"(rflags_cli_after));
    if ((rflags_saved & (1ULL << 9)) != 0u)
        __asm__ volatile ("sti" ::: "memory");
    TEST_ASSERT_EQ(rec.calls, 1u,
                   "IF=0 active guarded emit invokes backend once");
    TEST_ASSERT_EQ(rec.rflags_inside & (1ULL << 9), 0u,
                   "IF=0 active guarded emit keeps IRQs masked in backend");
    TEST_ASSERT_EQ(rflags_cli_after & (1ULL << 9), 0u,
                   "IF=0 active guarded emit does not re-enable IF on return");
}

void test_register_serial_emergency(void)
{
    test_suite_register_cat("serial: an RTS/CTS console waits for CTS to send",
                            test_serial_tx_lsr_view_cts, TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: suppressed recoverable emit preserves IF",
                            test_serial_suppressed_recoverable_preserves_if,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: bounded acquire takes a free lock",
                            test_serial_acquire_wait_free_lock, TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: bounded acquire never waits on itself",
                            test_serial_acquire_wait_own_holder_returns, TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: bounded acquire gives up on a holder once",
                            test_serial_acquire_wait_gives_up_once, TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: bounded acquire refuses invalid input",
                            test_serial_acquire_wait_invalid_input, TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: a ready transmitter always sends",
                            test_serial_first_probe_ready_always_sends,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: probe-absent retires on first liveness",
                            test_serial_probe_absent_retires_on_first_liveness,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: absent UART never spends a wait",
                            test_serial_first_probe_absent_never_waits,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: a busy present UART may wait",
                            test_serial_first_probe_present_may_wait,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: port selection adopts a positive probe",
                            test_serial_select_port_adopts_a_positive_probe,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: no-UART probe keeps the default port",
                            test_serial_select_port_keeps_default_on_no_uart,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: port selection is an allowlist",
                            test_serial_select_port_is_an_allowlist,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: a non-legacy base is refused",
                            test_serial_select_port_refuses_a_non_legacy_base,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: a self-contradicting report keeps the default",
                            test_serial_select_port_keeps_default_on_a_contradiction,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: port selection never returns zero",
                            test_serial_select_port_never_returns_zero,
                            TEST_CAT_BOOT);

    test_suite_register_cat("serial_lock: owner handoff releases for owner",
                            test_serial_lock_handoff_releases_for_owner,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_lock: handoff refuses a foreign owner",
                            test_serial_lock_handoff_refuses_foreign_owner,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_lock: handoff inert when unowned",
                            test_serial_lock_handoff_inert_when_unowned,
                            TEST_CAT_BOOT);
    test_suite_register_cat("panic_ctx: vector and NMI depth truth table",
                            test_panic_declared_ctx_vector_and_depth,
                            TEST_CAT_BOOT);
    test_suite_register_cat("panic_ctx: nested NMI denies the guarded read",
                            test_panic_nested_nmi_denies_guarded_read,
                            TEST_CAT_BOOT);
    test_suite_register_cat("nmi_depth: nests and unwinds one level per exit",
                            test_nmi_depth_nests_and_unwinds,
                            TEST_CAT_BOOT);
    test_suite_register_cat("nmi_depth: unbalanced exit saturates at zero",
                            test_nmi_depth_exit_saturates_at_zero,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: free lock is acquired",
                            test_serial_emergency_acquire_free_lock,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: held lock does not block",
                            test_serial_emergency_acquire_held_lock_does_not_block,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: release without acquire is a no-op",
                            test_serial_emergency_release_without_acquire_is_noop,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: NULL lock is inert",
                            test_serial_emergency_null_lock_is_inert,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_lock: wrong owner leaves the live holder",
                            test_serial_lock_release_wrong_owner_leaves_holder,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_lock: the free value is not an identity",
                            test_serial_lock_free_is_not_an_identity,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_lock: owner encoding is injective",
                            test_serial_lock_owner_encoding_is_injective,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_lock: same-owner re-entry is refused",
                            test_serial_lock_same_owner_reentry_is_refused,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_lock: handoff wrapper encodes a raw id",
                            test_serial_lock_release_if_owner_for_encodes_raw_id,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: latch not armed during boot",
                            test_serial_emergency_latch_not_armed_during_boot,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: budget saturates after 8 waits",
                            test_serial_emergency_budget_saturates,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: drained byte returns its reservation",
                            test_serial_emergency_budget_drain_returns_reservation,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: drain does not erase a timeout charge",
                            test_serial_emergency_budget_drain_does_not_erase_timeout,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: rerouted write routing by owner",
                            test_serial_emergency_routing_owner_vs_other,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: routing fails open when unknown",
                            test_serial_emergency_routing_fails_open,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: stale return does not corrupt the budget",
                            test_serial_emergency_stale_return_does_not_corrupt_budget,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: stale token cannot spend a new epoch",
                            test_serial_emergency_stale_token_cannot_spend_new_epoch,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: returning a refusal token is inert",
                            test_serial_emergency_no_token_return_is_inert,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: charges are attributed per CPU",
                            test_serial_emergency_charges_are_attributed_per_cpu,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: a new epoch voids held charges",
                            test_serial_emergency_charges_reset_across_epoch,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: reclaim is bounded by charges held",
                            test_serial_emergency_reclaim_self_is_bounded,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: reclaim returns an untouched reservation",
                            test_serial_emergency_reclaim_returns_an_untouched_reservation,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: reclaim preserves a charged timeout",
                            test_serial_emergency_reclaim_preserves_a_charged_timeout,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: mark timeout is idempotent and owned",
                            test_serial_emergency_mark_timeout_is_idempotent_and_owned,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: mark timeout cannot reach a new epoch",
                            test_serial_emergency_mark_timeout_cannot_reach_a_new_epoch,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: __kread_u8 reads valid kernel bytes",
                            test_serial_emergency_kread_u8_reads_valid_bytes,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: __kread_u8 rejects #GP operands",
                            test_serial_emergency_kread_u8_rejects_bad_operands,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: a non-canonical token is refused",
                            test_serial_emergency_non_canonical_token_is_refused,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: return cannot erase a charged timeout",
                            test_serial_emergency_return_cannot_erase_a_charged_timeout,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: reclaim sweeps the whole budget",
                            test_serial_emergency_reclaim_sweeps_the_whole_budget,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: reclaim covers a nested invocation",
                            test_serial_emergency_reclaim_covers_a_nested_invocation,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: reclaim is isolated between CPU ids",
                            test_serial_emergency_reclaim_isolated_between_cpu_ids,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: guarded read context is opt-in",
                            test_serial_emergency_guarded_read_context_is_opt_in,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: __kread_u8 fixup routing",
                            test_serial_emergency_kread_u8_fixup_routing,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: guarded string copy terminates",
                            test_kstr_read_guarded_copies_and_terminates,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: guarded string copy is bounded",
                            test_kstr_read_guarded_bounds_the_copy,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: guarded string copy reports unreadable",
                            test_kstr_read_guarded_reports_unreadable,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: guarded string clips at canonical half",
                            test_kstr_read_budget_clips_at_the_canonical_half,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: guarded string fixup routing",
                            test_kstr_read_fixup_lookup_routes_reads_only,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: slot reuse reissues the freed slot",
                            test_serial_emergency_slot_reuse_picks_the_freed_slot,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: malformed token is rejected",
                            test_serial_emergency_malformed_token_is_rejected,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: latch transitions preserve generation",
                            test_serial_emergency_latch_transitions_preserve_generation,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: ledger override restores identity",
                            test_serial_emergency_ledger_override_restores,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: claim and release are exact",
                            test_serial_emergency_claim_is_exact,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: epoch bump releases every allowance",
                            test_serial_emergency_epoch_bump_releases_every_allowance,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: reserve sweeps past a held slot",
                            test_serial_emergency_reserve_sweeps_past_a_held_slot,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: return rejects a foreign owner",
                            test_serial_emergency_return_rejects_a_foreign_owner,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: walk cuts records at the chunk edge",
                            test_serial_emergency_walk_cuts_records_at_the_chunk_edge,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: walk stops at the character ceiling",
                            test_serial_emergency_walk_stops_at_the_character_ceiling,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: walk marks an unreadable source",
                            test_serial_emergency_walk_marks_an_unreadable_source,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: walk chunks alike in NMI context",
                            test_serial_emergency_walk_chunks_alike_in_nmi_context,
                            TEST_CAT_BOOT);
    test_suite_register_cat("serial_emergency: walk refuses NULL operands",
                            test_serial_emergency_walk_refuses_null_operands,
                            TEST_CAT_BOOT);
}
