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
#include "../include/ntsys.h"

typedef struct {
    unsigned short  Length;
    unsigned short  MaximumLength;
    unsigned int    pad;
    unsigned short *Buffer;
} pe_ustr;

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

static inline unsigned short pe_read_fcw(void)
{
    unsigned short fcw = 0;
    __asm__ volatile("fnstcw %0" : "=m"(fcw));
    return fcw;
}

static inline unsigned int pe_read_mxcsr(void)
{
    unsigned int mxcsr = 0;
    __asm__ volatile("stmxcsr %0" : "=m"(mxcsr));
    return mxcsr;
}

static inline void pe_write_mxcsr(unsigned int mxcsr)
{
    __asm__ volatile("ldmxcsr %0" : : "m"(mxcsr));
}

static int pe_cpu_has_avx(void)
{
    unsigned int eax, ebx, ecx, edx;
    __asm__ volatile("cpuid"
                     : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                     : "a"(1u), "c"(0u));
    /* Bit 27 = OSXSAVE, Bit 28 = AVX */
    if ((ecx & ((1u << 27) | (1u << 28))) != ((1u << 27) | (1u << 28)))
        return 0;
    __asm__ volatile("xgetbv" : "=a"(eax), "=d"(edx) : "c"(0u));
    /* XCR0 bits 1 (SSE) and 2 (AVX) must both be active */
    return (eax & 0x6u) == 0x6u;
}

/* Load all 16 XMM registers + target MXCSR, yield via INT 0x80 inside the same
 * asm sequence (so the compiler cannot clobber volatile XMM registers), then
 * store all 16 XMM registers, MXCSR, and FCW back for byte-exact comparison. */
static void pe_xmm16_yield_round(const unsigned char want[256],
                                 unsigned char got[256],
                                 unsigned int target_mxcsr,
                                 unsigned int *got_mxcsr,
                                 unsigned short *got_fcw)
{
    unsigned int m = target_mxcsr;
    unsigned int om = 0;
    unsigned short fcw = 0;

    __asm__ volatile(
        "ldmxcsr %[in_m]\n\t"
        "movdqu   0(%[w]), %%xmm0\n\t"
        "movdqu  16(%[w]), %%xmm1\n\t"
        "movdqu  32(%[w]), %%xmm2\n\t"
        "movdqu  48(%[w]), %%xmm3\n\t"
        "movdqu  64(%[w]), %%xmm4\n\t"
        "movdqu  80(%[w]), %%xmm5\n\t"
        "movdqu  96(%[w]), %%xmm6\n\t"
        "movdqu 112(%[w]), %%xmm7\n\t"
        "movdqu 128(%[w]), %%xmm8\n\t"
        "movdqu 144(%[w]), %%xmm9\n\t"
        "movdqu 160(%[w]), %%xmm10\n\t"
        "movdqu 176(%[w]), %%xmm11\n\t"
        "movdqu 192(%[w]), %%xmm12\n\t"
        "movdqu 208(%[w]), %%xmm13\n\t"
        "movdqu 224(%[w]), %%xmm14\n\t"
        "movdqu 240(%[w]), %%xmm15\n\t"
        "movq %[sys_y], %%rax\n\t"
        "int $0x80\n\t"
        "movdqu %%xmm0,    0(%[g])\n\t"
        "movdqu %%xmm1,   16(%[g])\n\t"
        "movdqu %%xmm2,   32(%[g])\n\t"
        "movdqu %%xmm3,   48(%[g])\n\t"
        "movdqu %%xmm4,   64(%[g])\n\t"
        "movdqu %%xmm5,   80(%[g])\n\t"
        "movdqu %%xmm6,   96(%[g])\n\t"
        "movdqu %%xmm7,  112(%[g])\n\t"
        "movdqu %%xmm8,  128(%[g])\n\t"
        "movdqu %%xmm9,  144(%[g])\n\t"
        "movdqu %%xmm10, 160(%[g])\n\t"
        "movdqu %%xmm11, 176(%[g])\n\t"
        "movdqu %%xmm12, 192(%[g])\n\t"
        "movdqu %%xmm13, 208(%[g])\n\t"
        "movdqu %%xmm14, 224(%[g])\n\t"
        "movdqu %%xmm15, 240(%[g])\n\t"
        "stmxcsr %[out_m]\n\t"
        "fnstcw %[out_fcw]\n\t"
        : [out_m] "=m"(om), [out_fcw] "=m"(fcw)
        : [w] "r"(want), [g] "r"(got), [in_m] "m"(m),
          [sys_y] "i"((long)SYS_YIELD)
        : "rax", "rcx", "r11", "memory",
          "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7",
          "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15");

    *got_mxcsr = om;
    *got_fcw = fcw;
}

static void pe_ymm16_yield_round(const unsigned char want[512],
                                 unsigned char got[512],
                                 unsigned int target_mxcsr,
                                 unsigned int *got_mxcsr,
                                 unsigned short *got_fcw)
{
    unsigned int m = target_mxcsr;
    unsigned int om = 0;
    unsigned short fcw = 0;

    __asm__ volatile(
        "ldmxcsr %[in_m]\n\t"
        "vmovdqu   0(%[w]), %%ymm0\n\t"
        "vmovdqu  32(%[w]), %%ymm1\n\t"
        "vmovdqu  64(%[w]), %%ymm2\n\t"
        "vmovdqu  96(%[w]), %%ymm3\n\t"
        "vmovdqu 128(%[w]), %%ymm4\n\t"
        "vmovdqu 160(%[w]), %%ymm5\n\t"
        "vmovdqu 192(%[w]), %%ymm6\n\t"
        "vmovdqu 224(%[w]), %%ymm7\n\t"
        "vmovdqu 256(%[w]), %%ymm8\n\t"
        "vmovdqu 288(%[w]), %%ymm9\n\t"
        "vmovdqu 320(%[w]), %%ymm10\n\t"
        "vmovdqu 352(%[w]), %%ymm11\n\t"
        "vmovdqu 384(%[w]), %%ymm12\n\t"
        "vmovdqu 416(%[w]), %%ymm13\n\t"
        "vmovdqu 448(%[w]), %%ymm14\n\t"
        "vmovdqu 480(%[w]), %%ymm15\n\t"
        "movq %[sys_y], %%rax\n\t"
        "int $0x80\n\t"
        "vmovdqu %%ymm0,    0(%[g])\n\t"
        "vmovdqu %%ymm1,   32(%[g])\n\t"
        "vmovdqu %%ymm2,   64(%[g])\n\t"
        "vmovdqu %%ymm3,   96(%[g])\n\t"
        "vmovdqu %%ymm4,  128(%[g])\n\t"
        "vmovdqu %%ymm5,  160(%[g])\n\t"
        "vmovdqu %%ymm6,  192(%[g])\n\t"
        "vmovdqu %%ymm7,  224(%[g])\n\t"
        "vmovdqu %%ymm8,  256(%[g])\n\t"
        "vmovdqu %%ymm9,  288(%[g])\n\t"
        "vmovdqu %%ymm10, 320(%[g])\n\t"
        "vmovdqu %%ymm11, 352(%[g])\n\t"
        "vmovdqu %%ymm12, 384(%[g])\n\t"
        "vmovdqu %%ymm13, 416(%[g])\n\t"
        "vmovdqu %%ymm14, 448(%[g])\n\t"
        "vmovdqu %%ymm15, 480(%[g])\n\t"
        "stmxcsr %[out_m]\n\t"
        "fnstcw %[out_fcw]\n\t"
        : [out_m] "=m"(om), [out_fcw] "=m"(fcw)
        : [w] "r"(want), [g] "r"(got), [in_m] "m"(m),
          [sys_y] "i"((long)SYS_YIELD)
        : "rax", "rcx", "r11", "memory",
          "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7",
          "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15");

    *got_mxcsr = om;
    *got_fcw = fcw;
}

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
    if (nt_syscall(SSDT_NtQueryEnvironmentVariable, (unsigned long long)&name,
               (unsigned long long)&out, (unsigned long long)&len) == STATUS_SUCCESS) {
        /* Synchronous SYS_EXEC must start the new image with clean FCW 0x037F
         * and MXCSR 0x1F80, never inheriting the outgoing image's 0x7F80. */
        if (pe_read_fcw() != 0x037Fu || pe_read_mxcsr() != 0x1F80u)
            return 6;
        return (out.Length == 2u && got[0] == (unsigned short)'1' && s_ran == 0x5EEDu) ? 0 : 2;
    }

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
    /* Dirty MXCSR right before synchronous SYS_EXEC with no intervening yield
     * so EXEC_SECOND proves exec dropped outgoing FPU ownership. */
    pe_write_mxcsr(0x7F80u);
    __asm__ volatile("int $0x80"
                     : "=a"(rc)
                     : "a"((long)SYS_EXEC), "D"(argv[0]), "S"(argv), "d"(envp)
                     : "rcx", "r11", "memory");
    return 3;
}

typedef struct {
    unsigned char tag;
    unsigned int  target_mxcsr;
    int           use_avx;
    volatile unsigned int started;
    volatile unsigned int done;
    volatile unsigned int status;
} pe_fpu_worker_ctx;

static pe_fpu_worker_ctx s_pe_worker;

__attribute__((used, noinline))
static void pe_fpu_worker_win64(pe_fpu_worker_ctx *ctx)
{
    unsigned char want_xmm[256] __attribute__((aligned(32)));
    unsigned char got_xmm[256]  __attribute__((aligned(32)));
    unsigned char want_ymm[512] __attribute__((aligned(32)));
    unsigned char got_ymm[512]  __attribute__((aligned(32)));
    unsigned int i, r, got_m = 0;
    unsigned short got_f = 0;

    if (!ctx) {
        s_pe_worker.status = 10u;
        __atomic_store_n(&s_pe_worker.done, 1u, __ATOMIC_RELEASE);
        return;
    }

    /* Fresh user thread must start from clean FCW 0x037F and MXCSR 0x1F80. */
    if (pe_read_fcw() != 0x037Fu || pe_read_mxcsr() != 0x1F80u) {
        ctx->status = 11u;
        __atomic_store_n(&ctx->done, 1u, __ATOMIC_RELEASE);
        return;
    }

    for (i = 0; i < 256u; i++)
        want_xmm[i] = (unsigned char)((ctx->tag ^ (i * 19u + 5u)) & 0xFFu);
    for (i = 0; i < 512u; i++)
        want_ymm[i] = (unsigned char)((ctx->tag ^ (i * 23u + 9u)) & 0xFFu);

    __atomic_store_n(&ctx->started, 1u, __ATOMIC_RELEASE);

    for (r = 0; r < 12u; r++) {
        if (ctx->use_avx) {
            pe_ymm16_yield_round(want_ymm, got_ymm, ctx->target_mxcsr, &got_m, &got_f);
            for (i = 0; i < 512u; i++) {
                if (got_ymm[i] != want_ymm[i]) {
                    ctx->status = 12u;
                    __atomic_store_n(&ctx->done, 1u, __ATOMIC_RELEASE);
                    return;
                }
            }
        } else {
            pe_xmm16_yield_round(want_xmm, got_xmm, ctx->target_mxcsr, &got_m, &got_f);
            for (i = 0; i < 256u; i++) {
                if (got_xmm[i] != want_xmm[i]) {
                    ctx->status = 13u;
                    __atomic_store_n(&ctx->done, 1u, __ATOMIC_RELEASE);
                    return;
                }
            }
        }
        if (got_m != ctx->target_mxcsr || got_f != 0x037Fu) {
            ctx->status = 14u;
            __atomic_store_n(&ctx->done, 1u, __ATOMIC_RELEASE);
            return;
        }
    }

    ctx->status = 0u;
    __atomic_store_n(&ctx->done, 1u, __ATOMIC_RELEASE);
}

#define PE_SSDT_NtCreateThread     0x0036u
#define PE_SSDT_NtTerminateThread  0x0039u

/* Win64 ABI entry bridge: uthread_build enters via iret with arg in RDI and
 * RSP 16-byte aligned; reserve 32-byte Win64 home space (0x20) so CALL pushes
 * the 8-byte return address and pe_fpu_worker_win64 enters with RSP % 16 == 8. */
__attribute__((naked))
static void pe_thread_entry_thunk(void)
{
    __asm__ volatile(
        "movq %%rdi, %%rcx\n\t"
        "subq $0x20, %%rsp\n\t"
        "call pe_fpu_worker_win64\n\t"
        "addq $0x20, %%rsp\n\t"
        "movq %[svc], %%rax\n\t"
        "xorq %%r10, %%r10\n\t"
        "xorq %%rdx, %%rdx\n\t"
        "syscall\n\t"
        "1: pause\n\t"
        "jmp 1b\n\t"
        : : [svc] "i"((unsigned long long)PE_SSDT_NtTerminateThread));
}

static long pe_fpu_thread_test(void)
{
    unsigned char want_xmm[256] __attribute__((aligned(32)));
    unsigned char got_xmm[256]  __attribute__((aligned(32)));
    unsigned char want_ymm[512] __attribute__((aligned(32)));
    unsigned char got_ymm[512]  __attribute__((aligned(32)));
    unsigned long long th = 0; /* stack-resident for NtCreateThread probe */
    unsigned int i, r, got_m = 0, spins = 0;
    unsigned short got_f = 0;
    int use_avx = pe_cpu_has_avx();
    unsigned long long st;

    s_pe_worker.tag = 0x5Au;
    s_pe_worker.target_mxcsr = 0x5F80u;
    s_pe_worker.use_avx = use_avx;
    s_pe_worker.started = 0;
    s_pe_worker.done = 0;
    s_pe_worker.status = 99u;

    for (i = 0; i < 256u; i++)
        want_xmm[i] = (unsigned char)((0xA5u ^ (i * 17u + 3u)) & 0xFFu);
    for (i = 0; i < 512u; i++)
        want_ymm[i] = (unsigned char)((0xA5u ^ (i * 29u + 7u)) & 0xFFu);

    /* Dirty main thread MXCSR before creating worker so worker proves clean start. */
    pe_write_mxcsr(0x3F80u);

    {
        const unsigned long long ct_args[NT_CALL_ARGS_MAX] = {
            NT_ARG(&th),
            0ULL,
            (unsigned long long)-1LL,
            NT_ARG(pe_thread_entry_thunk),
            NT_ARG(&s_pe_worker),
            0ULL
        };
        st = nt_call_syscall(PE_SSDT_NtCreateThread, ct_args, ARGC_SSDT_NtCreateThread);
    }
    if (st != STATUS_SUCCESS || th == 0ULL)
        return 7;

    while (!__atomic_load_n(&s_pe_worker.started, __ATOMIC_ACQUIRE) &&
           !__atomic_load_n(&s_pe_worker.done, __ATOMIC_ACQUIRE) &&
           spins < 2000u) {
        __asm__ volatile("int $0x80" : : "a"((long)SYS_YIELD) : "rcx", "r11", "memory");
        spins++;
    }

    for (r = 0; r < 12u; r++) {
        if (use_avx) {
            pe_ymm16_yield_round(want_ymm, got_ymm, 0x3F80u, &got_m, &got_f);
            for (i = 0; i < 512u; i++) {
                if (got_ymm[i] != want_ymm[i])
                    return 8;
            }
        } else {
            pe_xmm16_yield_round(want_xmm, got_xmm, 0x3F80u, &got_m, &got_f);
            for (i = 0; i < 256u; i++) {
                if (got_xmm[i] != want_xmm[i])
                    return 8;
            }
        }
        if (got_m != 0x3F80u || got_f != 0x037Fu)
            return 9;
    }

    spins = 0;
    while (!__atomic_load_n(&s_pe_worker.done, __ATOMIC_ACQUIRE) && spins < 4000u) {
        __asm__ volatile("int $0x80" : : "a"((long)SYS_YIELD) : "rcx", "r11", "memory");
        spins++;
    }
    (void)nt_syscall(SSDT_NtClose, th);

    if (!__atomic_load_n(&s_pe_worker.done, __ATOMIC_ACQUIRE))
        return 15;
    if (s_pe_worker.status != 0u)
        return (long)s_pe_worker.status;
    return 0;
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
    st = pe_fpu_thread_test();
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
