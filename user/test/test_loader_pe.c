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
 * Entry point first execs its own file, whose span it holds (SYS_EXEC
 * must refuse that and keep the caller's environment), then calls INT
 * 0x80 with RAX = SYS_EXIT (3), RDI = 0.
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

/* A collision SYS_EXEC must refuse before it touches the caller: this
 * image's preferred span is held by this very process, so execing its own
 * file names a taken span. The refusal returns -1 and the environment the
 * exec offered must not replace this process's own; it is read back through
 * the NT environment services (SYSCALL, Windows x64 convention: service in
 * RAX, arguments in R10, RDX, R8). No fork, so no task slot is spent.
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

/* Copy `s` to the stack buffer `d` (NUL-terminated, at most cap bytes). */
static char *pe_copy(char *d, unsigned int cap, const char *s)
{
    unsigned int n = 0;

    while (s[n] && n + 1 < cap) {
        d[n] = s[n];
        n++;
    }
    d[n] = 0;
    return d;
}

/* 0 when the self-exec is refused with the caller's environment intact;
 * otherwise the step that failed (exit statuses 2-4). Every buffer a call
 * reads or writes is on this process's stack: the NT probes refuse
 * pointers into the PE image above the 0x7FFF0000 user ceiling. */
static long pe_self_exec_collision(void)
{
    char self[24], refused[16];
    char *argv[2], *envp[2];
    unsigned short nw[16], vw[4], got[4];
    pe_ustr name, zero, out;
    unsigned int len = 0;
    long rc;

    argv[0] = pe_copy(self, sizeof(self), "test_loader_pe.exe");
    argv[1] = (char *)0;
    envp[0] = pe_copy(refused, sizeof(refused), "EXEC_REFUSED=1");
    envp[1] = (char *)0;
    pe_wide(&name, nw, 16u, "EXEC_REFUSED");
    pe_wide(&zero, vw, 4u, "0");
    pe_wide(&out, got, 4u, "");

    if (pe_nt3(SSDT_NtSetEnvironmentVariable, (unsigned long long)&name,
               (unsigned long long)&zero, 0ULL) != STATUS_SUCCESS)
        return 2;
    __asm__ volatile("int $0x80"
                     : "=a"(rc)
                     : "a"((long)SYS_EXEC), "D"(self), "S"(argv), "d"(envp)
                     : "rcx", "r11", "memory");
    if (rc != -1)
        return 3;
    if (pe_nt3(SSDT_NtQueryEnvironmentVariable, (unsigned long long)&name,
               (unsigned long long)&out, (unsigned long long)&len) != STATUS_SUCCESS ||
        out.Length != 2u || got[0] != (unsigned short)'0')
        return 4;
    return 0;
}

__attribute__((noreturn))
void _start(void)
{
    long st = pe_self_exec_collision();

    if (st != 0)
        pe_exit(st);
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
