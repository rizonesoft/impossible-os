/* ============================================================================
 * ssdt.h -- System Service Descriptor Table (SSDT)
 *
 * The SSDT is a flat array of function pointers indexed by the 12-bit
 * service number in RAX. ntdll stubs do: mov rax, <number>; syscall.
 *
 * Two tables exist:
 *   Table 0 (main):   indices 0x0000-0x03FF -- NtXxx kernel APIs
 *   Table 1 (shadow): indices 0x1000-0x13FF -- NtGdiXxx/NtUserXxx (Win32k)
 *
 * The high 2 bits of the 14-bit service number select the table:
 *   bits 13:12 = 00 -> main SSDT
 *   bits 13:12 = 01 -> shadow SSDT (Win32k)
 *   bits 11:0         -> index into selected table
 *
 * Unimplemented slots point to ssdt_stub_not_implemented() which
 * returns STATUS_NOT_IMPLEMENTED.
 * ============================================================================ */

#pragma once

#include "kernel/types.h"
#include "kernel/nt/ntstatus.h"
#include "kernel/abi_hash.h"    /* ARGC_SSDT_*: the published argument counts */

/* ---- Handler signature --------------------------------------------------- */

/* A handler takes exactly the arguments its service has, each a uint64_t, so
 * its declaration is the one place a service's argument count is written. The
 * table stores the pointer untyped beside that count, and dispatch calls it
 * through the exact type the count names. */
typedef NTSTATUS (*SSDT_HANDLER)(void);

typedef uint64_t SSDT_W;

/* The most arguments a service may take, as on Windows. Four arrive in
 * registers and the rest on the caller's stack. */
#define SSDT_ARGC_MAX   17
#define SSDT_ARGC_REGS  4

/* Where the fifth argument lies above the caller's stack pointer: the return
 * address and the four home slots of a Win64 call come first. */
#define SSDT_STACK_ARGS_OFFSET  0x28

/* The argument count of handler `fn`, read by the compiler from its type. A
 * handler whose parameters are not all uint64_t does not compile. */
#define SSDT_ARGC(fn) _Generic(&(fn), \
    NTSTATUS (*)(void): 0, \
    NTSTATUS (*)(SSDT_W): 1, \
    NTSTATUS (*)(SSDT_W, SSDT_W): 2, \
    NTSTATUS (*)(SSDT_W, SSDT_W, SSDT_W): 3, \
    NTSTATUS (*)(SSDT_W, SSDT_W, SSDT_W, SSDT_W): 4, \
    NTSTATUS (*)(SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W): 5, \
    NTSTATUS (*)(SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W): 6, \
    NTSTATUS (*)(SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W): 7, \
    NTSTATUS (*)(SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W): 8, \
    NTSTATUS (*)(SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W): 9, \
    NTSTATUS (*)(SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, \
                    SSDT_W): 10, \
    NTSTATUS (*)(SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, \
                    SSDT_W, SSDT_W): 11, \
    NTSTATUS (*)(SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, \
                    SSDT_W, SSDT_W, SSDT_W): 12, \
    NTSTATUS (*)(SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, \
                    SSDT_W, SSDT_W, SSDT_W, SSDT_W): 13, \
    NTSTATUS (*)(SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, \
                    SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W): 14, \
    NTSTATUS (*)(SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, \
                    SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W): 15, \
    NTSTATUS (*)(SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, \
                    SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W): 16, \
    NTSTATUS (*)(SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, \
                    SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W, SSDT_W): 17)

/* A service and its handler, as the arguments of ssdt_register() and its
 * wrappers. The count the build published for user stubs
 * (abi/generated/abi_contract.h) must be the one the handler really has. */
#define SSDT_ENTRY(svc, fn) \
    svc, (SSDT_HANDLER)(void *)(fn), __extension__ ({ \
        _Static_assert(SSDT_ARGC(fn) == ARGC_##svc, \
            #fn " does not take the argument count published for " #svc \
            ": run scripts/gen-user-abi.py"); \
        (uint32_t)SSDT_ARGC(fn); })

/* A service that only reports that it is not built yet. It reads no argument,
 * and no count is published, so no user stub for it compiles. */
#define SSDT_ENTRY_UNBUILT(svc, fn) \
    svc, (SSDT_HANDLER)(void *)(fn), __extension__ ({ \
        _Static_assert(SSDT_ARGC(fn) == 0, \
            #fn " reads arguments: register it with SSDT_ENTRY"); \
        0u; })

/* ---- Table structure ----------------------------------------------------- */

#define SSDT_MAIN_MAX       1024    /* main table capacity (indices 0x000-0x3FF) */
#define SSDT_SHADOW_MAX     1024    /* shadow table capacity (indices 0x000-0x3FF) */

#define SSDT_TABLE_MAIN     0       /* table selector for main SSDT */
#define SSDT_TABLE_SHADOW   1       /* table selector for Win32k shadow */

#define SSDT_TABLE_SHIFT    12      /* bits 13:12 select table */
#define SSDT_INDEX_MASK     0x0FFF  /* bits 11:0 = index within table */

typedef struct {
    SSDT_HANDLER *handlers;     /* array of function pointers */
    uint8_t      *argc;         /* each handler's argument count */
    /* count: registered extent (highest registered index+1; starts at the
     * declared service count). NOT a bound, NOT the live total -- use max for
     * bounds and implemented for the live count. */
    uint32_t      count;
    uint32_t      max;          /* handler-array capacity -- the ONLY dispatch/register bound */
    uint32_t      implemented;  /* number of non-stub (live) entries */
    const char   *name;         /* "main" or "shadow" */
} SSDT_TABLE;

/* ---- Public API ---------------------------------------------------------- */

/* Initialize main and shadow SSDT tables. All slots default to
 * STATUS_NOT_IMPLEMENTED stub. Call once during Phase 3 init. */
void ssdt_init(void);

/* Dispatch a call from kernel code (the ZwXxx aliases). Extracts the table
 * selector from bits 13:12 and the index from bits 11:0. A service with more
 * than these six arguments is refused with STATUS_INVALID_PARAMETER. */
NTSTATUS ssdt_dispatch(uint32_t service_number,
                       uint64_t a1, uint64_t a2, uint64_t a3,
                       uint64_t a4, uint64_t a5, uint64_t a6);

/* The same for a service with more arguments: `words` in order, the rest 0. */
NTSTATUS ssdt_dispatch_words(uint32_t service_number, const uint64_t words[SSDT_ARGC_MAX]);

/* Dispatch a call from ring 3. The fifth argument on are read from the caller's
 * stack, as many as the service has; a stack that cannot be read gives
 * STATUS_ACCESS_VIOLATION and the handler does not run. */
NTSTATUS ssdt_dispatch_user(uint32_t service_number,
                            uint64_t a1, uint64_t a2, uint64_t a3,
                            uint64_t a4, uint64_t user_rsp);

/* Register a handler and its argument count, written
 * ssdt_register(SSDT_ENTRY(service, handler)).
 * Returns 0 on success, -1 if the index or the count is out of range. */
int ssdt_register(uint32_t service_number, SSDT_HANDLER handler, uint32_t argc);

/* The first service not registered with the count the contract has for it, or -1. */
int ssdt_check_contract(void);

/* Get the SSDT table struct for inspection (e.g., for NtQuerySystemInformation). */
const SSDT_TABLE *ssdt_get_table(uint32_t table_id);

/* What an unregistered slot holds -- returns STATUS_NOT_IMPLEMENTED. */
NTSTATUS ssdt_stub_not_implemented(void);
