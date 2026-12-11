/* ============================================================================
 * ntsys.h -- calls to the native (SSDT) services
 *
 * A native call carries its service number in RAX and its arguments the way
 * the Windows x64 stubs do: the first four in R10, RDX, R8 and R9, the fifth
 * and later ones on the stack from RSP+0x28, above a return address and the
 * four home slots. These helpers build that frame. They are plain inline
 * assembly over abi_numbers.h, so ELF and PE programs use the same ones.
 * ============================================================================ */

#pragma once

#include "abi_numbers.h"

#define NT_CALL_ARGS_MAX  17            /* most arguments any service takes */

/* Copy the RCX arguments after the fourth into a fresh frame below everything in use, call,
 * and put the stack back. The frame is 0x28 + 13 * 8 bytes. */
#define NT_CALL_WITH_FRAME(instruction)        \
    "movq %%rsp, %%r12\n\t"                    \
    "subq $0x130, %%rsp\n\t"                   \
    "andq $-16, %%rsp\n\t"                     \
    "leaq 0x28(%%rsp), %%rdi\n\t"              \
    "cld\n\t"                                  \
    "rep movsq\n\t"                            \
    instruction "\n\t"                         \
    "movq %%r12, %%rsp"

/* The kernel preserves RBX, RBP, RSP and R12 to R15; everything else is its
 * to change. */
#define NT_CALL_DEFINE(name, instruction)                                          \
static inline unsigned long long name(unsigned long long svc,                      \
                                      const unsigned long long *args,              \
                                      unsigned long long argc)                     \
{                                                                                  \
    unsigned long long ret, on_stack = argc > 4 ? argc - 4 : 0;                    \
    const unsigned long long *stack_args = args + 4;                               \
    register unsigned long long r10 __asm__("r10") = args[0];                      \
    register unsigned long long rdx __asm__("rdx") = args[1];                      \
    register unsigned long long r8  __asm__("r8")  = args[2];                      \
    register unsigned long long r9  __asm__("r9")  = args[3];                      \
    __asm__ volatile(NT_CALL_WITH_FRAME(instruction)                               \
                     : "=a"(ret), "+S"(stack_args), "+r"(r10), "+r"(rdx),          \
                       "+r"(r8), "+r"(r9), "+c"(on_stack)                          \
                     : "a"(svc)                                                    \
                     : "rdi", "r11", "r12", "memory", "cc");                \
    return ret;                                                                    \
}

NT_CALL_DEFINE(nt_call_syscall, "syscall")
NT_CALL_DEFINE(nt_call_int2e, "int $0x2E")

/* A call made with a stack pointer of the caller's choosing. Only the four
 * register arguments can be given; the kernel looks for the rest at `rsp`. */
#define NT_CALL_RSP_DEFINE(name, instruction)                                      \
static inline unsigned long long name(unsigned long long svc,                      \
                                      const unsigned long long *args,              \
                                      unsigned long long rsp)                      \
{                                                                                  \
    unsigned long long ret;                                                        \
    register unsigned long long r10 __asm__("r10") = args[0];                      \
    register unsigned long long rdx __asm__("rdx") = args[1];                      \
    register unsigned long long r8  __asm__("r8")  = args[2];                      \
    register unsigned long long r9  __asm__("r9")  = args[3];                      \
    __asm__ volatile("movq %%rsp, %%r12\n\t"                                       \
                     "movq %%rsi, %%rsp\n\t"                                       \
                     instruction "\n\t"                                            \
                     "movq %%r12, %%rsp"                                           \
                     : "=a"(ret), "+S"(rsp), "+r"(r10), "+r"(rdx),                 \
                       "+r"(r8), "+r"(r9)                                          \
                     : "a"(svc)                                                    \
                     : "rcx", "rdi", "r11", "r12", "memory", "cc");                \
    return ret;                                                                    \
}

NT_CALL_RSP_DEFINE(nt_call_syscall_rsp, "syscall")
NT_CALL_RSP_DEFINE(nt_call_int2e_rsp, "int $0x2E")

/* nt_syscall(SSDT_X, a1, ...): the checked call. It compiles only when the
 * kernel's handler for SSDT_X takes exactly the arguments given: ARGC_SSDT_X
 * is read from the handler by scripts/gen-user-abi.py. A service that is not
 * built has no count and cannot be called this way. Pointers are passed as
 * NT_ARG(p). */
#define NT_ARG(p)  ((unsigned long long)(p))

#define nt_syscall(svc, ...) \
    __extension__ ({                                                               \
        _Static_assert(sizeof((unsigned long long[]){ __VA_ARGS__ })               \
                           == ARGC_##svc * sizeof(unsigned long long),             \
                       #svc " does not take that many arguments");                 \
        nt_call_syscall(svc, (const unsigned long long[NT_CALL_ARGS_MAX]){         \
                                 __VA_ARGS__ }, ARGC_##svc);                     \
    })

#define nt_int2e(svc, ...) \
    __extension__ ({                                                               \
        _Static_assert(sizeof((unsigned long long[]){ __VA_ARGS__ })               \
                           == ARGC_##svc * sizeof(unsigned long long),             \
                       #svc " does not take that many arguments");                 \
        nt_call_int2e(svc, (const unsigned long long[NT_CALL_ARGS_MAX]){           \
                               __VA_ARGS__ }, ARGC_##svc);                       \
    })
