/* ============================================================================
 * klog.h -- Unified kernel logging
 *
 * Levels:
 *   LOG_DEBUG  [INFO] -- serial only (suppressed from framebuffer)
 *   LOG_INFO   [ OK ] -- serial + framebuffer (green prefix)
 *   LOG_WARN   [WARN] -- serial + framebuffer (yellow prefix)
 *   LOG_ERROR  [FAIL] -- serial + framebuffer (red prefix)
 *   LOG_FATAL  [CRIT] -- serial + framebuffer (red prefix), then halt
 *
 * Usage:
 *   klog(LOG_INFO, "drv", "PS/2 mouse initialized (IRQ %u)", 12);
 *   klog(LOG_ERROR, "fs", "failed to mount C:");
 * ============================================================================ */

#pragma once

#include "kernel/types.h"
#include "boot/crash_log.h"

typedef enum {
    LOG_DEBUG = 0,   /* [INFO] serial only */
    LOG_INFO  = 1,   /* [ OK ] serial + framebuffer */
    LOG_WARN  = 2,   /* [WARN] serial + framebuffer */
    LOG_ERROR = 3,   /* [FAIL] serial + framebuffer */
    LOG_FATAL = 4,   /* [CRIT] serial + framebuffer, then halt */
} log_level_t;

/* Primary log directory (BlackBox X:\Logs\) with C:\ fallback.
 * Resolved at runtime by klog_disk_init(): prefers X:\Logs\ if BlackBox
 * is mounted, falls back to C:\Impossible\System\Logs\ if not. */
#define KLOG_DIR_BLACKBOX  "X:\\Logs\\"
#define KLOG_DIR_FALLBACK  "C:\\Impossible\\System\\Logs\\"

/* Runtime-resolved log directory (set by klog_disk_init) */
extern const char *klog_dir;
extern int klog_using_blackbox;  /* 1 if X:\Logs\, 0 if C:\ fallback */

/* Log a message with level and subsystem tag.
 * fmt supports: %d, %u, %x, %p, %s, %c, %%  (same as printk)
 *
 * INTEGER ARGUMENTS MUST BE 64-BIT. The format engine reads every numeric
 * conversion as a full 64-bit vararg, so a 32-bit value must be cast at the
 * call site: `klog(..., "%u", (uint64_t)n)`. Passing a bare `int` is not a
 * style nit and does not always show up in testing -- a value that lands in a
 * REGISTER slot is usually zero-extended by the compiler and prints correctly,
 * while the same value in a STACK slot (roughly, the 4th vararg onward) leaves
 * the upper 4 bytes uninitialized and prints garbage. Observed on the test
 * runner's failing-assertion line, whose `int line` was the 7th argument and
 * rendered as `test_harness.c:-194693637781585198`.
 *
 * Messages are truncated at `klog_entry_t.message[256]`, marked with a
 * trailing `~`, and the record still reaches every sink. A caller that cannot
 * afford to lose the tail composes its own bounded record and passes a single
 * "%s" (see `test_fail_record_format` in include/kernel/test/test.h). */
void klog(log_level_t level, const char *subsystem, const char *fmt, ...);

/* Like klog() but bypasses ONLY the per-subsystem rate limiter -- for a caller
 * that already applied its own (e.g. per-process) rate limit, so the shared
 * subsystem cap cannot clip one caller's events on behalf of another. Same
 * verbosity filter, ring/disk/serial sink, and lock discipline as klog(). */
void klog_unrated(log_level_t level, const char *subsystem, const char *fmt, ...);

/* Delivery receipt for ONE record: the acknowledgement klog publishes at the
 * point that record has either reached the wire or been declined.
 *
 * `cookie` is the value handed to klog_receipted(); `delivered` is 1 once the
 * record's serial write has returned with the UART live, and 0 when klog
 * declined to emit it or the UART is suppressed (an excluded console or a
 * refused handoff: serial_write then writes nothing). The
 * only decline a receipted caller can meet TODAY is the verbosity filter,
 * because klog_receipted bypasses the rate limiter; klog_emit acknowledges its
 * rate-limited exit too, so the guarantee belongs to that function's exits
 * rather than to the current set of wrappers. Exactly one call per klog_receipted()
 * invocation, always before that call returns, so a caller that settles an
 * obligation against the receipt is no longer beaten by its own death across
 * the whole remainder of its life -- only across the single call between
 * serial_write returning and the acknowledgement. That residue is NOT zero
 * and the difference matters: an emitter preempted inside that call and then
 * reaped never runs the callback at all. Narrowing it further is not
 * available here (the alternatives are publishing inside serial's own
 * critical section, which couples the UART driver to its consumers, or
 * holding a consumer lock across serial output, which the kernel forbids);
 * closing it belongs to whatever reconciles the resulting stream.
 *
 * `delivered=1` means serial_write RETURNED on a UART that is not suppressed,
 * which is not the same as bytes having left a UART: serial_putchar_raw
 * returns silently when no port was
 * detected (src/kernel/drivers/serial.c), so on a machine with no serial the
 * receipt still reports delivery. That is the honest boundary klog can offer
 * -- it owns the write, not the wire -- and a consumer whose whole channel is
 * the serial log is unaffected by the case, because a host reading that log
 * does not exist in the configuration that produces it.
 *
 * It is also a statement about ONE sink. The receipt fires after serial and
 * BEFORE the framebuffer draw and the synchronous disk append, so `delivered`
 * says nothing about either -- including the disk sink, which is the one that
 * can actually fail (short write, flush failure, unwritable media). Early is
 * the point for the consumer this exists for, whose channel IS serial and
 * which must not wait behind a disk flush; it is spelled out because a later
 * consumer reading `delivered=1` as "this record is durable" would be wrong.
 * Per-sink delivery is a different mechanism, and this is not a down payment
 * on one.
 *
 * CONTRACT -- the callback runs in the emitter's own context at the delivery
 * boundary, holding no klog lock, so it must be:
 *   - synchronous and bounded: no sleeping, no blocking, no yielding;
 *   - safe with interrupts DISABLED. klog is callable from interrupt context
 *     and the irqsave locks restore the CALLER's prior IRQ state, so the
 *     callback inherits whatever the caller had rather than a known state;
 *   - safe to run concurrently on several CPUs;
 *   - frugal with STACK, not just with time. It is invoked with klog_emit's
 *     whole frame live -- the ring-entry snapshot plus the 512-byte serial
 *     line buffer -- so roughly 800 bytes are already spent on whatever stack
 *     the emitter was using, and klog is reachable from the IST stacks;
 *   - free of any klog call, receipted or not. A nested record would complete
 *     its framebuffer and disk output before the outer record reaches those
 *     sinks, reversing sink order against serial and the ring, and a nested
 *     RECEIPTED record can recurse without bound.
 * A spin_lock_irqsave-guarded counter update -- what the user-mode capture
 * accounting does -- fits this contract exactly.
 *
 * The CALLER carries the mirror obligation: never emit a receipted record
 * while holding a lock the callback itself takes. The receipt fires in the
 * emitter's own context, so that is a plain self-deadlock -- these spinlocks
 * are non-recursive and the CPU is already spinning with interrupts off, so
 * it hangs with no diagnostic at all. The shape is one careless edit away
 * wherever a lock guards the decision to log AND the callback settles under
 * the same lock, which is exactly the capture accounting's arrangement: it
 * reserves under s_capture_budget_lock, RELEASES, and only then emits.
 *
 * NOT usable from a panic or fault funnel. Those paths forbid spinlocks
 * outright, because the faulting CPU may already hold the very lock a
 * callback would take (klog_panic_snapshot exists for exactly that reason),
 * so the counter-update shape sanctioned above is illegal there. No receipted
 * record is emitted from such a path today; keep it that way. */
typedef void (*klog_receipt_fn)(uint64_t cookie, int delivered);

/* The callback and its cookie travel as ONE pointer, and that packaging is a
 * measured cost decision rather than a style choice. klog_emit takes the level,
 * subsystem, rate-bypass flag, receipt, format and va_list; passing the
 * callback and cookie separately makes seven integer arguments, which pushes
 * the va_list past r9 and onto the stack. Measured on the release -O2 build:
 * every klog() and klog_unrated() call in the kernel grew an outgoing stack
 * store (`mov %rcx,(%rsp)`) and 16 bytes of frame, on the emitted, filtered
 * AND rate-dropped paths alike. Collapsed into one pointer the argument list
 * fits the six registers again, and an ordinary caller passes a NULL it never
 * dereferences.
 *
 * What that does NOT buy, stated because the obvious reading is wrong: the
 * receipt is not free INSIDE klog_emit. It has to stay live from entry to the
 * delivery boundary several hundred lines later, so the register allocator
 * spills it once into the frame and reloads it before each of the three
 * tests; klog_emit's frame is 856 bytes against 840 before. The residual is
 * accepted rather than engineered away: the only way to compile the ordinary
 * path without a live receipt value is a second copy of klog_emit, which
 * duplicates the hottest function in the kernel to save one store, one
 * reload and 16 bytes of stack. */
struct klog_receipt {
    klog_receipt_fn fn;
    uint64_t        cookie;
};

/* Like klog_unrated() plus a per-record delivery receipt (see above).
 *
 * The receipt is opt-in PER CALL rather than a registered sink so the ordinary
 * path pays one pointer test per exit and nothing else: no global load, no
 * per-thread state, no extra lock on the line that every subsystem in the
 * kernel emits. `ack` may be NULL, which makes this identical to
 * klog_unrated(). */
void klog_receipted(log_level_t level, const char *subsystem,
                    klog_receipt_fn ack, uint64_t cookie,
                    const char *fmt, ...);

/* Capacity of the SERIALIZED subsystem tag, including its NUL.
 *
 * The ring entry below stores the tag as a `const char *` and never copies
 * it, but two serialized records DO copy it into a fixed field: the
 * crash-region record (`klog_crash_entry_t`, declared below, whose
 * on-region layout the next boot reads back) and the panic evidence block
 * (`struct panic_klog_entry` in include/kernel/panic.h). A caller that BUILDS a tag at runtime -- rather
 * than passing a string literal -- must fit this bound, or its evidence is
 * truncated in exactly the paths that matter after a crash, and must give
 * that tag storage that outlives every entry logged under it. */
#define KLOG_SUBSYSTEM_MAX 16

/* Decimal digits in the widest value an unsigned type of `bytes` bytes can
 * hold. `(bytes * 5 + 1) / 2` is exact at every width that occurs here: 3
 * for a 1-byte type (255), 5 for 2 (65535), 10 for 4 (4294967295) and 20
 * for 8 (18446744073709551615). It is stated as a formula rather than a
 * literal so that widening the value being rendered moves the bound with
 * it instead of leaving a buffer sized for the old type. */
#define KLOG_DEC_DIGITS_MAX(bytes) (((bytes) * 5u + 1u) / 2u)

/* Widest whole-seconds field the serial renderer can emit.
 *
 * The renderer derives seconds as a uint32_t (klog.c's klog_emit()), so the
 * worst case is 4294967295 -- ten digits, reached after ~136 years of
 * uptime. The digit buffer there is sized from THIS macro and pins itself
 * against it with a _Static_assert, and consumers that bound the wire cost
 * of a rendered klog line (test_usermode.c's KLOG_WIRE_TIMESTAMP_MAX)
 * derive from it too. Restating the digit count at either site is what let
 * the two drift apart before: the buffer held 8 digits while the wire model
 * assumed 5, and neither knew the other's number. */
#define KLOG_TIMESTAMP_SEC_DIGITS_MAX KLOG_DEC_DIGITS_MAX(sizeof(uint32_t))

/* Render `tag` as `alias` on the DISK sink only, leaving serial unchanged.
 *
 * Exists for one caller class: a subsystem tag that AUTHENTICATES its
 * records to a host reading serial. The live disk log (X:\Logs\Serial_*.log)
 * is openable from ring 3, so a tag that is secret on serial stops being
 * secret the moment it is also written there -- a user process can read the
 * value back and then emit records the host accepts as kernel-owned. The
 * alias keeps the records in the on-disk log for post-mortem diagnosis
 * while keeping the authenticating value out of it.
 *
 * Both pointers must have storage outliving every entry logged under them.
 * Registering is one-shot per boot: a second call is refused, because
 * rewriting the tag would re-attribute entries already queued under the
 * first. Returns 1 when THIS call published the alias, 0 when it was
 * refused -- a caller whose security property depends on the alias being
 * live must check, since a refusal leaves the real tag reaching disk. */
int klog_set_disk_alias(const char *tag, const char *alias);

/* Disk rendering for `subsystem`: the registered alias, or `subsystem`
 * itself when none applies. Applied by the disk sink rather than its
 * callers, because the sink has two of them -- the live per-message flush
 * and the batch ring drain -- and a caller-side substitution silently
 * covers only the first. */
const char *klog_disk_subsystem(const char *subsystem);

/* Ring buffer access for debug console */
typedef struct {
    log_level_t level;
    const char *subsystem;
    uint32_t    timestamp;  /* 10 ms units since boot (KeQueryInterruptTimeCoarse) */
    uint8_t     cpu_id;     /* CPU that logged this entry (0 = BSP) */
    uint8_t     _pad[3];    /* alignment padding */
    uint32_t    pid;        /* process ID (0 during boot) */
    uint32_t    tid;        /* thread ID (0 during boot) */
    char        message[256];
} klog_entry_t;

/* Get pointer to ring buffer and current count.
 * Returns pointer to static array of KLOG_RING_SIZE entries.
 * out_seq: monotonic sequence number (total entries ever written). */
#define KLOG_RING_SIZE 1000

const klog_entry_t *klog_get_ring(uint32_t *out_count, uint32_t *out_head);

/* Copy the entry numbered `seq` out of the ring. 0 when the ring no longer (or
 * not yet) holds it: a writer that waits for a disk is overtaken this way. */
int klog_copy_entry(uint64_t seq, klog_entry_t *out);
uint64_t klog_get_seq(void);

/* ring + count + head + monotonic seq, all from ONE lock acquisition.
 *
 * Use this instead of pairing klog_get_ring() with klog_get_seq() whenever the
 * (head, seq) pair is load-bearing: an append landing between two separate
 * calls advances seq past the captured head, so a window derived from the pair
 * is wider than its own anchor and a consumer walking back from head reads an
 * entry from before the window. */
const klog_entry_t *klog_get_ring_snapshot(uint32_t *out_count,
                                           uint32_t *out_head,
                                           uint64_t *out_seq);

/* Lock-free best-effort snapshot of the last `max` ring entries into `out`
 * (oldest-first); returns the number copied, or 0 when the ring came round to
 * the copy. For the panic path ONLY: takes no lock (the faulting CPU may
 * already hold s_klog_lock). Never use outside a crash collector. */
uint32_t klog_panic_snapshot(klog_entry_t *out, uint32_t max);

/* Set minimum level that appears on the framebuffer.
 * Default: LOG_INFO (i.e., DEBUG is serial-only).
 * Set to LOG_DEBUG to show everything on screen. */
void klog_set_screen_level(log_level_t min_level);

/* Set per-subsystem minimum log level.
 * Entries below this level are dropped entirely (not stored in ring).
 * subsystem: tag string (e.g. "net", "fs"). NULL or "" sets the global default.
 * Up to 32 subsystem overrides can be active simultaneously. */
void klog_set_level(const char *subsystem, log_level_t min_level);

/* Get the current per-subsystem minimum log level.
 * Returns the active override for `subsystem` if one exists, otherwise
 * the global default. NULL or "" returns the global default directly.
 * Used by test infrastructure (TEST_KLOG_SUPPRESS) to save-restore
 * per-subsystem levels around an error-path test. */
log_level_t klog_get_level(const char *subsystem);

/* Query whether an explicit override exists for `subsystem`. Returns
 * 1 if a klog_set_level(subsystem, ...) is active for this tag, 0 if
 * the subsystem falls back to the global default. Used by
 * TEST_KLOG_SUPPRESS so restore can either remove the temporary
 * override (when none existed) or restore its value (when it did). */
int klog_has_override(const char *subsystem);

#ifdef KERNEL_TESTS
/* Test seam over the internal tag classifier `klog_tag_is()`. Returns 1 when
 * `tag` is exactly `name`, optionally followed by ':'.
 *
 * The classifier is static because nothing outside the renderer should call
 * it, but it is the exact helper whose fixed-offset predecessor read past the
 * end of every short tag -- and proving it stays inside its argument needs a
 * direct call under the poisoned-boundary fixture. Routing that proof through
 * klog() itself is not an option: the renderer runs under s_klog_lock with
 * interrupts disabled, and kernel SEH declines to unwind with RFLAGS.IF clear
 * (src/kernel/except.c:761), so the fault would be terminal instead of caught.
 *
 * XREF: 00-infrastructure/TODO-03-kernel-test-harness.md section 11 */
int klog_probe_tag_is(const char *tag, const char *name);

/* One test at a time. The probe and its strings must have static lifetime.
 * The observer runs in the caller's context and must never log. */
struct klog_info_probe {
    const char *tag;
    const char *format;
    void (*observe)(void);
};
void klog_test_probe_info(const struct klog_info_probe *probe);

/* ---- Test-phase error watch (the kernel unit-test runner's [FAIL] audit) ----
 *
 * While a watch is open, every LOG_ERROR record whose tag is not a test tag
 * (TEST, DTEST, UTEST) is judged inside s_klog_lock, after formatting and
 * BEFORE both the verbosity filter and the shared rate limit, so neither a
 * suppressed tag nor a busy one can hide it from the accounting:
 *   - a record from the suite's own execution (klog_watch_ctx_owns) matching
 *     a registered expectation (tag by klog_tag_is, plus a substring of the
 *     formatted message) is counted against it and reaches no sink. Unless it
 *     was also filtered it enters the ring and spends no output budget. An
 *     expectation registered with klog_watch_allow may match and may not; one
 *     from klog_watch_expect fails the suite when nothing matched it;
 *   - a record from the suite's own execution on a tag below its threshold
 *     (TEST_KLOG_SUPPRESS) counts as declared noise;
 *   - any other record while a SUITE window is open is counted as unexpected
 *     (the first is copied for the failure report), whatever context logged
 *     it; it is then printed through the normal rate limit, or dropped by the
 *     filter if its tag is suppressed;
 *   - while only the RUN window is open (between suites) it is counted as
 *     stray, which the runner reports and never gates.
 * A filtered record never enters the ring. Unexpected records are charged to
 * the suite that was running when they were emitted, from whichever CPU or
 * thread; expected ones only to the suite's own execution. The kernel runner
 * opens a window per suite (tests register through TEST_KLOG_EXPECT); the
 * user-mode launcher opens one per ring-3 binary (klog_watch_utest_begin),
 * whose execution is every task captured for that binary.
 * Allocation-free, so it is safe from ISR context and on any CPU.
 *
 * XREF: 00-infrastructure/TODO-03-kernel-test-harness.md section 12 */
#define KLOG_WATCH_MAX_EXPECTS   24u
#define KLOG_WATCH_TAG_MAX       24u   /* bytes incl. NUL */
#define KLOG_WATCH_TEXT_MAX      96u   /* bytes incl. NUL */
#define KLOG_WATCH_LINE_MAX      200u  /* "<tag>: <message>" copy, bytes incl. NUL */

typedef enum {
    KLOG_WATCH_OFF   = 0,
    KLOG_WATCH_RUN   = 1,
    KLOG_WATCH_SUITE = 2,
} klog_watch_mode_t;

struct klog_watch_expect {
    char        tag[KLOG_WATCH_TAG_MAX];
    char        text[KLOG_WATCH_TEXT_MAX];
    const char *file;        /* registering call site (a string literal) */
    int         line;
    uint32_t    hits;
    uint8_t     optional;    /* 1: klog_watch_allow, an unmatched one is not a failure */
    const void *target_thread; /* NULL = suite owner; non-NULL = one-shot target thread */
};

struct klog_watch_report {
    uint32_t                 n_expects;
    struct klog_watch_expect expects[KLOG_WATCH_MAX_EXPECTS];
    uint32_t                 unexpected;     /* SUITE-window records matching nothing */
    uint32_t                 first_cpu;      /* CPU and pid of the first one */
    uint32_t                 first_pid;
    char                     first_line[KLOG_WATCH_LINE_MAX];
};

/* Status codes for klog_watch_expect(). */
#define KLOG_WATCH_OK          0
#define KLOG_WATCH_ERR_ARG    -1   /* NULL or empty tag/text */
#define KLOG_WATCH_ERR_LONG   -2   /* tag or text does not fit: refused, never truncated */
#define KLOG_WATCH_ERR_FULL   -3   /* KLOG_WATCH_MAX_EXPECTS already registered */
#define KLOG_WATCH_ERR_WINDOW -4   /* no SUITE window open */

/* Open the RUN window (resets the stray count). */
void klog_watch_run_begin(void);
/* Close every window; returns the stray count seen while it was open. */
uint32_t klog_watch_run_end(void);
/* Open a SUITE window owned by the calling thread: clears the expectations
 * and the unexpected record. Only records that execution logs (same CPU, task
 * and thread, outside ISR and DPC context) can match an expectation; anything
 * else during the suite is unexpected, so a real failure elsewhere can never
 * be absorbed by an expectation's text.
 * Does nothing while the watch is OFF (outside a run). */
void klog_watch_suite_begin(void);
/* Open a SUITE window for a user-mode binary: its execution is every task
 * captured for `owner_pid` (utest_capture_owner_pid: the launched task and its
 * fork descendants) on the CALLING CPU, outside ISR and DPC context. The CPU
 * is kept because task_current() reads a global cursor, so another CPU can
 * name a captured task while running something else. 0 opens nothing.
 * Does nothing while the watch is OFF. */
void klog_watch_utest_begin(uint32_t owner_pid);
/* Close the SUITE window back to RUN and snapshot it into `out`. */
void klog_watch_suite_end(struct klog_watch_report *out);
/* Register an expectation in the open SUITE window. */
int klog_watch_expect(const char *tag, const char *text, const char *file, int line);
/* Register a one-shot expectation scoped to one specific target thread
 * (matching same-CPU synchronous execution including vector-7 #NM exceptions,
 * rejecting asynchronous ISR, DPC, elevated IRQL, other CPUs, and repeated hits). */
int klog_watch_expect_thread(const char *tag, const char *text,
                             const void *target_thread,
                             const char *file, int line);
struct klog_watch_ctx;
int klog_watch_expect_matches_ctx(const struct klog_watch_expect *x,
                                  const struct klog_watch_ctx *owner,
                                  const struct klog_watch_ctx *from);
/* Register an allowance: an error the window's execution may log (it matches
 * like an expectation and reaches no sink) but need not. For a probe whose
 * outcome legitimately varies, such as an allocation sweep. */
int klog_watch_allow(const char *tag, const char *text, const char *file, int line);
/* The current mode (for the harness's own tests). */
klog_watch_mode_t klog_watch_mode(void);
/* How many failures the runner charges for `r`: one per expectation (not
 * allowance) that never matched, plus one when any unexpected record
 * appeared. Pure. */
uint32_t klog_watch_failures(const struct klog_watch_report *r);
/* Snapshot the open window without closing it. */
void klog_watch_peek(struct klog_watch_report *out);
/* 1 when `tag` already owns a rate-limit slot (so a burst on it would be
 * limited); 0 otherwise. Never creates a slot. Lets a test prove that an
 * expected burst spends none of a limited tag's output budget. */
int klog_probe_rate_limited(const char *tag);

/* The watch's whole state. The live instance is private to klog.c; a test
 * owns a fixture of its own and drives the SAME machine through the
 * klog_watch_fx_* calls below, so testing the matcher never disturbs the
 * live accounting a real error on another CPU must land in. A fixture is
 * caller-owned and unlocked: keep it on one thread. Fields may be set
 * directly (e.g. a counter seeded near its ceiling). */
/* The execution context a record was logged from. Thread and task are the
 * objects themselves (ids are task-local and the scheduler cursor is global,
 * so neither id nor cursor alone names an execution). */
struct klog_watch_ctx {
    uint8_t     valid;     /* 0: the scheduler could not name the context */
    uint8_t     in_dpc;    /* a DPC routine is running on this CPU */
    uint8_t     in_isr;    /* an interrupt handler is running on this CPU */
    uint8_t     irql;      /* the CPU's IRQL; above DISPATCH is never a thread's own */
    uint32_t    cpu;
    const void *task;
    const void *thread;
    uint32_t    capture_owner;  /* the user-mode binary the task is captured for, 0 none;
                                 * in an OWNER, non-zero selects the binary's window */
};

struct klog_watch_state {
    klog_watch_mode_t        mode;
    uint32_t                 stray;   /* RUN-window records outside any suite */
    struct klog_watch_ctx    owner;   /* the suite's execution: only it can match */
    struct klog_watch_report report;
};

/* 1 when a record logged from `ctx` belongs to the window `owner` opened: the
 * same CPU, in ordinary thread context (not an ISR, not a DPC), with both
 * contexts known, and then the same task and thread, or for a user-mode
 * binary's window (owner->capture_owner != 0) a task captured for the same
 * binary. Pure. */
int klog_watch_ctx_owns(const struct klog_watch_ctx *owner, const struct klog_watch_ctx *ctx);
void     klog_watch_fx_init(struct klog_watch_state *st);
void     klog_watch_fx_run_begin(struct klog_watch_state *st);
uint32_t klog_watch_fx_run_end(struct klog_watch_state *st);
void     klog_watch_fx_suite_begin(struct klog_watch_state *st);
void     klog_watch_fx_suite_end(struct klog_watch_state *st, struct klog_watch_report *out);
int      klog_watch_fx_expect(struct klog_watch_state *st, const char *tag, const char *text,
                              const char *file, int line);
int      klog_watch_fx_allow(struct klog_watch_state *st, const char *tag, const char *text,
                             const char *file, int line);
/* Judge a synthetic record exactly as klog_emit judges a real one: 1 = kept
 * off the sinks (matched), 0 = counted and printed, -1 = not watched (or the
 * message does not fit a record). fx_probe logs as the fixture's owner;
 * fx_probe_from logs from `ctx`, to show another context cannot match, and
 * `filtered` marks a record below its tag's threshold (TEST_KLOG_SUPPRESS):
 * the owner's is declared noise, anyone else's stays unexpected. */
int      klog_watch_fx_probe(struct klog_watch_state *st, log_level_t level, const char *tag,
                             const char *message);
int      klog_watch_fx_probe_from(struct klog_watch_state *st, const struct klog_watch_ctx *ctx,
                                  int filtered, log_level_t level, const char *tag,
                                  const char *message);
#endif

/* Remove the explicit override for `subsystem`, making the tag follow
 * the global default again. No-op if no override exists. NULL / "" is
 * a no-op (the global default cannot be removed).
 *
 * SMP note: the override table is a seqlock (include/kernel/sched/seqlock.h).
 * Writers serialize on the seqlock's internal spinlock and bracket every
 * mutation with the odd/even sequence; the hot lock-free reader (the klog()
 * verbosity filter) and the cold query APIs (klog_get_level / klog_has_override)
 * use the seqlock retry loop, so none ever observes a torn {tag, level} pair
 * during the swap-with-last + decrement. */
void klog_remove_override(const char *subsystem);

/* Load per-subsystem log levels from Registry.
 * Reads HKLM\SYSTEM\Logs\Levels\<subsystem> for each known tag.
 * Call after registry_init(). */
void klog_load_levels_from_registry(void);

/* ---- Split init (Phase 0 / Phase 2) ----
 * klog_early_init(): Phase 0 safe -- ring buffer + serial only, no VFS.
 * klog_disk_enable(): Phase 2 safe -- opens log files, starts disk flushing. */
void klog_early_init(void);            /* Phase 0: ring buffer ready */
int  klog_disk_enable(void);           /* Phase 2: VFS-backed disk logging; 1 iff live */
int  klog_name_is_rotated(const char *name); /* a rotated log: <name>.log.N or <name>.jsonl.N, N 1 to 9 */
struct vfs_node;
uint8_t klog_serial_scan(struct vfs_node *dir, uint8_t day_yy, uint8_t day_mm, uint8_t day_dd, uint32_t cap);
int  klog_disk_active(void);           /* 1 iff disk log buffer + mounted target */

/* Get rate-limited dropped count for a subsystem (0 if no drops). */
uint32_t klog_get_dropped(const char *subsystem);

/* ---- Unified disk logging (klog_disk.c) ---- */
void klog_resolve_dir(void);           /* Resolve log dir: X:\ or C:\ fallback */
void klog_disk_init(void);             /* Allocate buffer, scan for log number */
void klog_disk_flush(void);            /* Write ring to C: + buffer to X: (no-op in deferred mode) */
/* 1 when a context may drain the ring to disk: the BSP (the only CPU that runs
 * threads, and so the only one whose file-system locks have an owner), with
 * interrupts on, IRQL at most APC and no panic. Anywhere else the records stay
 * in the ring for the next eligible flush. Pure; exposed for tests. */
int  klog_disk_flush_context_ok(uint32_t cpu, int irqs_on, uint32_t irql, int panicking);
void klog_disk_flush_all(void);        /* Forced single flush -- clears deferred mode (boot end) */
/* Optional progress callback: invoked periodically during a flush with
 * (entries_written, entries_total) so the boot splash can show "Writing boot
 * log... N/M" on a slow USB drain instead of looking hung. NULL disables. */
typedef void (*klog_flush_progress_fn)(uint32_t written, uint32_t total);
void klog_disk_set_flush_progress_cb(klog_flush_progress_fn cb);
int  klog_flush_progress_due(uint32_t total);  /* pure: flush big enough to show progress? tested */
void klog_set_deferred(int enabled);   /* Deferred-flush mode: batch in RAM until flush_all */
#define KLOG_DEFER_ACTIVE    0x1u      /* deferred-flush state: klog_disk_flush() no-op */
#define KLOG_DEFER_DISABLED  0x2u      /* boot-end latch: dominant -- auto-enable suppressed */
int  klog_defer_active(uint32_t state);/* effective deferral: ACTIVE set AND DISABLED clear */
int  klog_slow_media_detected(void);   /* 1 if a flush exceeded KLOG_SLOW_MEDIA_MS (slow boot media) */
struct vfs_node;
int klog_lines_durable(struct vfs_node *f, uint32_t start, int written); /* may a cursor pass the lines added? */
int klog_separator_owed(int owed, int written, int durable, uint32_t size, uint32_t start);
int klog_chunks_durable(struct vfs_node *f, uint32_t start, uint32_t end); /* the same, written in chunks */
uint32_t klog_flush_window(uint64_t cur_seq, uint64_t cursor); /* bounded unflushed count (<= KLOG_RING_SIZE) */
uint32_t klog_lost_count(uint64_t cur_seq, uint64_t cursor);   /* entries lost to ring overflow (> KLOG_RING_SIZE) */
int  klog_dispatch_slot(const char *subsystem);  /* subsystem log slot, or -1 (kernel.log only); pure */
/* Decompress a `.N.lz4` rotated-log archive (klog_lz4_hdr_t + LZ4 block) into dst.
 * Validates magic/version/bounds/CRC32 and that the decode is exactly the recorded
 * uncompressed size. Returns the decompressed byte count, or -1 on malformed/
 * corrupt/truncated input. For the in-OS viewer + host extractor. */
int  klog_decompress_rotated(const void *src, uint32_t src_size,
                             uint8_t *dst, uint32_t dst_cap);
/* Compress src into a [header + LZ4 block] rotated-log archive (the in-memory half
 * of the .N.lz4 writer). Returns total archive size, or -1. dst_cap must be >=
 * 20 + lz4_compress_bound(src_size). Pure; exposed for the roundtrip test. */
int  klog_compress_buffer(const void *src, uint32_t src_size,
                          uint8_t *dst, uint32_t dst_cap);
void klog_disk_set_live(int on);       /* Enable/disable per-entry live mode */
int  klog_disk_live_active(void);      /* Returns 1 if live mode is on */
void klog_disk_append(const klog_entry_t *e);  /* Append entry to FAT32 buffer */

/* ---- Crash-persistent log capture (klog.c) ---- */

#define KLOG_CRASH_MAGIC    BOOT_CRASH_LOG_MAGIC
#define KLOG_CRASH_PAGES    BOOT_CRASH_LOG_PAGES

/* Header at start of crash persistence region (physical memory) */
typedef struct {
    uint32_t magic;             /* KLOG_CRASH_MAGIC */
    uint32_t entry_count;       /* number of ring entries saved */
    uint32_t crc32;             /* IEEE CRC32 of entries after header */
    uint32_t ring_head;         /* ring head at time of crash */
    uint64_t boot_timestamp;    /* 10 ms units since boot (KeQueryInterruptTimeCoarse) */
} klog_crash_header_t;

/* Serialized entry: no pointers, fixed-size for physical memory layout. Sits
 * immediately after the header in the crash region, which is why the two are
 * declared together -- a caller sizing a region needs both. */
typedef struct {
    uint32_t level;
    uint32_t timestamp;
    uint8_t  cpu_id;
    uint8_t  _pad[3];
    uint32_t pid;
    uint32_t tid;
    char     subsystem[KLOG_SUBSYSTEM_MAX];
    char     message[128];
} klog_crash_entry_t;  /* 164 bytes */
/* Pin the serialized crash-entry layout: it is the physical-memory format read
 * back by the next boot's klog_crash_recover, and the persist/recover capacity
 * math divides the region size by this sizeof. A silent field add would change
 * the on-region format and the entry count without warning. */
_Static_assert(sizeof(klog_crash_entry_t) == BOOT_CRASH_LOG_ENTRY_BYTES,
               "klog_crash_entry_t serialized layout must stay 164 bytes");

/* One recovered entry, both texts ended and each on one line. */
klog_crash_entry_t klog_crash_entry_read(const klog_crash_entry_t *from);
/* The loader reads these before it copies a log (include/boot/crash_log.h). */
_Static_assert(sizeof(klog_crash_header_t) == BOOT_CRASH_LOG_HEADER_BYTES &&
               __builtin_offsetof(klog_crash_header_t, magic) == 0 &&
               __builtin_offsetof(klog_crash_header_t, entry_count) == 4 &&
               __builtin_offsetof(klog_crash_header_t, crc32) == 4 * BOOT_CRASH_LOG_CRC_WORD,
               "klog_crash_header_t must stay what crash_log.h describes");

/* Most entries the crash REGION can actually hold, and therefore the most the
 * recovery path can ever produce. Derived from the region rather than from
 * KLOG_RING_SIZE because the two are different bounds: the ring holds 1000
 * entries in RAM, while 128 KiB of region minus its header holds 799 of them.
 * `klog_crash_persist` already clamps to this
 * same arithmetic, so the two sides agree by construction. */
#define KLOG_RECOVERED_MAX \
    ((uint32_t)((KLOG_CRASH_PAGES * 4096u - sizeof(klog_crash_header_t)) / \
                sizeof(klog_crash_entry_t)))

/* Persist ring buffer to reserved physical memory (no kmalloc, no VFS).
 * Called from panic_screen() once the evidence record names the crash, before anything
 * the panic may not come back from. */
void klog_crash_persist(void);

/* Keep new lines out of the ring (on = 1) while the panic owner copies it: no other CPU can
 * then reuse a slot under the copy. At most the one append already past the check still
 * lands, in a slot the save does not read. A line another CPU logs meanwhile is missing from
 * the saved log, and from serial, whose emergency port the panic owner has. */
void klog_ring_hold(uint32_t on);

/* Name the crash region at `phys` in NVRAM for the next boot, or with 0 delete the pointer.
 * Written until a read shows it, so one that is already right is not written at all; after
 * three writes a pointer that a read shows to be another is deleted, and no other is. */
struct boot_uefi_guid;
struct klog_crash_vars {
    uint64_t (*get)(const struct boot_uefi_guid *guid, const uint16_t *name, uint32_t *attrs,
                    uint64_t *size, void *data);
    uint64_t (*set)(const struct boot_uefi_guid *guid, const uint16_t *name, uint32_t attrs,
                    uint64_t size, const void *data);
};
void klog_crash_publish(uint64_t phys, const struct klog_crash_vars *vars);

/* The newest entries of a ring that `seq` entries were ever written to, `max` at most:
 * how many there are, and the slot they begin at. The oldest of a full ring is not one of
 * them: its slot is where the next entry is written before it is counted. Pure; one number names the whole
 * window, so a lock-free reader cannot pair a count with the head of another moment. */
uint32_t klog_ring_window(uint64_t seq, uint32_t max, uint32_t *start);

/* The copy behind klog_panic_snapshot(), of any ring of KLOG_RING_SIZE entries that
 * `*written` entries were ever written to. The window comes from one read of that number,
 * and a copy that the ring came round to is given up, not handed out mixed. */
uint32_t klog_ring_copy(const klog_entry_t *ring, const uint64_t *written,
                        klog_entry_t *out, uint32_t max);

#ifdef KERNEL_TESTS
/* The address the live crash region is written at. */
const void *klog_test_crash_region(void);
#endif

/* Why the `bytes` at `log` are not a whole crash log, or NULL when they are one. Pure. */
const char *klog_crash_log_fault(const klog_crash_header_t *log, uint64_t bytes);

/* The same for `bytes` of physical memory, which are read only where the direct map has
 * them. *log is the log when the answer is NULL. */
const char *klog_crash_log_at(uint64_t phys, uint64_t bytes, const klog_crash_header_t **log);

/* The serialize-and-publish half of klog_crash_persist(), against a
 * CALLER-SUPPLIED region. Returns the number of entries written, clamped to
 * what the region holds.
 *
 * Split out so the publication order can be exercised on a fixture buffer:
 * klog_crash_persist() writes the live region and runs only in panic context,
 * so a test may not call it, which left the ordering this function performs
 * unassertable. The ring globals are READ here and never mutated, so a
 * fixture call has no effect on the live crash region or on logging.
 *
 * PUBLICATION ORDER, which is the contract: the header magic is stored zero
 * WITHOUT a flush of its own; the entries and the rest of the header are
 * written and then flushed as one range, which is what carries that clear to
 * memory; the magic is stored and flushed LAST.
 *
 * The missing flush on the clear is deliberate, and reversing it would be a
 * regression. This region has no ownership arbitration and the panic owner is
 * same-CPU re-entrant, so an eagerly durable clear lets a nested panic destroy
 * a complete record from the outer invocation and then die before writing its
 * replacement. Leaving the clear unflushed does NOT close that window -- a
 * dirty line can be written back by ordinary cache replacement at any time --
 * it only narrows it; the closure is a protocol that never overwrites a
 * complete record in place, tracked as a parked item in this TODO.
 *
 * So the guarantee is weaker than the evidence page's and must not be quoted
 * as equal to it: a reset mid-sequence can leave memory holding the previous
 * tenant's valid magic over partly-replaced entries, and it is the CRC that
 * rejects that, not the ordering. What the ordering buys is that the magic is
 * never published ahead of the entries it vouches for. */
uint32_t klog_crash_serialize_region(uint8_t *region, uint32_t region_size);

/* Replay the previous boot's log to serial ([CRASH-PREV]) when the loader kept one, and
 * reserve and publish this boot's region. Phase 0, after vmm_init(). */
void klog_crash_recover(void);

/* Write recovered crash entries to disk log file.
 * Called after VFS mount in klog_disk_enable(). */
void klog_crash_write_to_disk(void);

/* Bounded, NULL-safe read of one recovered crash entry.
 *
 * The recovered entries lie in the loader's copy of the log, and most boots have none,
 * so every read must be able to answer "no entry". Returns
 * NULL when `pool` is NULL, when `index` is at or past `count`, or when `count`
 * exceeds the pool's KLOG_RECOVERED_MAX capacity (corrupted bookkeeping must not
 * become an out-of-bounds read). Pure: it reads no globals, which is what makes
 * the degraded contract assertable without calling boot infrastructure. */
const klog_crash_entry_t *klog_recovered_at(const klog_crash_entry_t *pool,
                                            uint32_t count, uint32_t index);

/* Is a recovered set coherent enough to serialize? Non-zero when `pool` and
 * `count` agree: a count with no pool behind it, or one past KLOG_RECOVERED_MAX, is
 * corrupted bookkeeping and must not be written out, because the writer's open
 * TRUNCATES and clearing the count afterwards would discard the only in-memory
 * copy of the previous boot's evidence. An EMPTY set (count 0) is coherent;
 * emptiness is a separate question the caller answers first. Pure. */
int klog_recovered_set_ok(const klog_crash_entry_t *pool, uint32_t count);

