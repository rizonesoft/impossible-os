/* ============================================================================
 * test_loader_pe.c -- Binary-format loader coverage: PE32+
 *
 * Minimal PE32+ binary that exits 0 immediately. Built with
 * clang --target=x86_64-pc-windows-msvc + lld-link to produce an
 * `MZ`-magic PE32+ executable (NOT the ELF crt0+libc pipeline that
 * every other test binary uses). Exercises the exec dispatcher's
 * pe_load() path end-to-end: MZ magic -> pe_validate -> section
 * mapping -> AddressOfEntryPoint jump -> our _start -> SYS_EXIT(0)
 * via INT 0x80. Launcher emits `format=PE32+` before the PASS
 * verdict.
 *
 * Entry point execs its own file once, at the base this image has too, then
 * calls INT 0x80 with RAX = SYS_EXIT (3), RDI = 0.
 * Impossible OS's INT 0x80 handler is wired from user mode
 * regardless of CS selector -- both ELF-linked and PE-linked
 * binaries hit the same kernel handler. The ABI conventions for
 * the two binary formats differ on the CRT side (ELF uses SysV,
 * Windows uses Win64) but the INT 0x80 syscall numbers are the
 * same for both, so a bare asm entry that bypasses the CRT works
 * equally well from either.
 *
 * No C main() here because the Windows CRT is not linked -- lld-link
 * is told to use `_start` as the entry point directly, and the
 * Windows runtime libraries (ucrt, vcruntime) are not available
 * cross-compiling from Linux. Tiny hand-assembled entry is the
 * whole binary.
 *
 * Scope: this is format-coverage only. No user-mode Win32 API
 * surface -- that is's test_win32.exe (which ALSO happens to
 * be ELF-linked today because Impossible OS does not yet have a
 * user-mode PE32+ loader for C programs; §15's binary proves the
 * kernel PE loader works, not the Win32 API on top of it).
 *
 * Why INT 0x80 and not SYSCALL: the SYSCALL instruction requires
 * each caller's MSR setup (LSTAR, STAR, FMASK) to be programmed
 * correctly and matched against the Win64 ABI. INT 0x80 works the
 * same way for any CS selector and is the proven path -- same
 * reason test_win32.c's shim routes Win32 calls through INT 0x80.
 * ============================================================================ */

/* A process may exec a program whose preferred base is its own: the new one
 * gets an address space of its own, with fresh data and the environment the
 * exec gave it. The environment also says which of the two this is, so there
 * is one exec and no fork.
 * Numbers come from the user ABI facade over the generated contract
 * (pure defines, no ELF-only code). */
#include "../include/abi_numbers.h"

typedef struct {
    unsigned short  Length;
    unsigned short  MaximumLength;
    unsigned int    pad;
    unsigned short *Buffer;
} pe_ustr;

static unsigned long long pe_nt3(unsigned long long svc, unsigned long long a1,
                                 unsigned long long a2, unsigned long long a3)
{
    unsigned long long ret;
    register unsigned long long r10 __asm__("r10") = a1;
    register unsigned long long rdx __asm__("rdx") = a2;
    register unsigned long long r8  __asm__("r8")  = a3;
    register unsigned long long r9  __asm__("r9")  = 0;
    __asm__ volatile("syscall"
                     : "=a"(ret), "+r"(r10), "+r"(rdx), "+r"(r8), "+r"(r9)
                     : "a"(svc)
                     : "rcx", "r11", "memory");
    return ret;
}

__attribute__((noreturn)) static void pe_exit(long status)
{
    __asm__ volatile("int $0x80" : : "a"((long)SYS_EXIT), "D"(status) : "rcx", "r11", "memory");
    for (;;)
        __asm__ volatile("pause");
}

/* Copy `s` (ASCII, NUL-terminated) to `w` as UTF-16 and describe it. */
static void pe_wide(pe_ustr *u, unsigned short *w, unsigned int cap, const char *s)
{
    unsigned int n = 0;

    while (s[n] && n + 1 < cap) {
        w[n] = (unsigned short)(unsigned char)s[n];
        n++;
    }
    w[n] = 0;
    u->Length = (unsigned short)(n * 2u);
    u->MaximumLength = (unsigned short)(cap * 2u);
    u->pad = 0;
    u->Buffer = w;
}

/* Characters in the last argument when the arguments fill the frame. */
#define PE_EXACT_FIT_TAIL 3735

static volatile unsigned int s_ran = 0x5EEDu;

/* 0 in the program the exec started; the first does not return unless a step
 * failed (exit statuses 2-4). The NT call's buffers are on this process's
 * stack: its probes refuse pointers into the PE image above the
 * 0x7FFF0000 user ceiling. */
static long pe_self_exec(void)
{
    static char *argv[6], *envp[2];     /* in the image, like the strings */
    static volatile char full[4096], tail[4096];
    unsigned short nw[16], got[4];
    pe_ustr name, out;
    unsigned int len = 0, i;
    long rc;

    pe_wide(&name, nw, 16u, "EXEC_SECOND");
    pe_wide(&out, got, 4u, "");
    if (pe_nt3(SSDT_NtQueryEnvironmentVariable, (unsigned long long)&name,
               (unsigned long long)&out, (unsigned long long)&len) == STATUS_SUCCESS)
        return (out.Length == 2u && got[0] == (unsigned short)'1' && s_ran == 0x5EEDu) ? 0 : 2;

    if (s_ran != 0x5EEDu)
        return 4;
    s_ran = 1u;
    argv[0] = (char *)"test_loader_pe.exe";
    argv[1] = argv[2] = argv[3] = (char *)full;
    argv[4] = (char *)tail;
    argv[5] = (char *)0;
    for (i = 0; i < sizeof(full) - 1u; i++)
        full[i] = tail[i] = 'x';
    envp[0] = (char *)"EXEC_SECOND=1";
    envp[1] = (char *)0;
    /* The largest argument frame there is, 16 KiB to the byte: 8 more in the
     * last argument would be refused. */
    tail[PE_EXACT_FIT_TAIL] = '\0';
    __asm__ volatile("int $0x80"
                     : "=a"(rc)
                     : "a"((long)SYS_EXEC), "D"(argv[0]), "S"(argv), "d"(envp)
                     : "rcx", "r11", "memory");
    return 3;
}

/* Stack `calls` calls of 2 KiB deep, all of it between the bounds the TEB
 * gives. */
__attribute__((noinline))
static int pe_stack_holds(unsigned int calls)
{
    volatile unsigned char deep[2048];
    unsigned long long base, limit;
    int held;

    deep[0] = 1u;
    __asm__("mov %%gs:8, %0" : "=r"(base));
    __asm__("mov %%gs:16, %0" : "=r"(limit));
    held = (unsigned long long)&deep[0] >= limit && (unsigned long long)&deep[sizeof(deep)] <= base &&
           (calls == 0 || pe_stack_holds(calls - 1u));
    return held && deep[0] == 1u;
}

__attribute__((noreturn))
void _start(void)
{
    long st = pe_self_exec();

    if (st != 0)
        pe_exit(st);
    if (!pe_stack_holds(10u))   /* more than an ELF's main stack */
        pe_exit(5);
    /* SYS_EXIT = 3, arg = exit status (0 = success).
     * Windows x64 ABI clobbers RCX/R11 across function boundaries,
     * and the INT 0x80 handler clobbers them per our x86-64 syscall
     * convention (ELF crt0 does the same). Since this function is
     * noreturn nothing reads clobbered registers after the inline
     * asm, so the "rcx", "r11" clobber list is cosmetic but kept
     * for parity with the ELF crt0 asm in user/lib/crt0.asm. */
    __asm__ volatile(
        "mov $3, %%rax\n\t"     /* RAX = SYS_EXIT */
        "xor %%rdi, %%rdi\n\t"  /* RDI = 0 (exit status) */
        "int $0x80"
        :
        :
        : "rax", "rdi", "rcx", "r11", "memory"
    );
    /* sys_exit never returns; paranoia hlt if it ever did. */
    for (;;)
        __asm__ volatile("pause");
}
