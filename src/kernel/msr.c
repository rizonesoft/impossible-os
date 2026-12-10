/* ============================================================================
 * msr.c -- #GP-safe MSR probe implementation
 *
 * Each probe instruction has a static fault/fixup label pair. isr_handler()
 * asks msr_probe_fixup_lookup() about every #GP and, when the faulting RIP is
 * a probe, resumes at its fixup. There is no lock and no shared state: a CPU
 * that stalls inside a probe owns nothing another CPU needs (an abandoned AP
 * must not be able to stop the BSP's own probes), and an unrelated #GP can
 * never be mistaken for a probe's.
 *
 * XREF: 02-kernel-core/TODO-09-x86-64-architecture.md
 * ============================================================================ */

#include "kernel/msr.h"
#include "kernel/idt.h"

extern char __msr_read_fault[], __msr_read_fixup[];
extern char __msr_write_fault[], __msr_write_fixup[];

int msr_probe_fixup_lookup(uint64_t rip, uint64_t *fixup_out)
{
    if (rip == (uint64_t)(uintptr_t)__msr_read_fault)
        *fixup_out = (uint64_t)(uintptr_t)__msr_read_fixup;
    else if (rip == (uint64_t)(uintptr_t)__msr_write_fault)
        *fixup_out = (uint64_t)(uintptr_t)__msr_write_fixup;
    else
        return 0;
    return 1;
}

/* The guarded instructions, each alone in a branch-free noinline function so
 * its global labels are emitted exactly once. Nonzero = it faulted. */
__attribute__((noinline))
static int msr_read_insn(uint32_t index, uint32_t *lo, uint32_t *hi)
{
    uint32_t a = 0, d = 0;
    int failed = 0;

    __asm__ volatile (
        ".globl __msr_read_fault\n\t"
        ".globl __msr_read_fixup\n\t"
        "__msr_read_fault:\n\t"
        "rdmsr\n\t"
        "jmp 1f\n\t"
        "__msr_read_fixup:\n\t"
        "movl $1, %[f]\n\t"
        "1:\n\t"
        : [f]"+r"(failed), "+a"(a), "+d"(d)
        : "c"(index)
        : "memory");
    *lo = a;
    *hi = d;
    return failed;
}

__attribute__((noinline))
static int msr_write_insn(uint32_t index, uint32_t lo, uint32_t hi)
{
    int failed = 0;

    __asm__ volatile (
        ".globl __msr_write_fault\n\t"
        ".globl __msr_write_fixup\n\t"
        "__msr_write_fault:\n\t"
        "wrmsr\n\t"
        "jmp 1f\n\t"
        "__msr_write_fixup:\n\t"
        "movl $1, %[f]\n\t"
        "1:\n\t"
        : [f]"+r"(failed)
        : "a"(lo), "d"(hi), "c"(index)
        : "memory");
    return failed;
}

/* Both probes need the kernel IDT: before idt_init(), IDTR still points at the
 * UEFI IDT, so a real #GP (KVM denying IA32_MPERF, say) would halt in firmware.
 * Report "unavailable" so callers take their existing fallback paths. */
int msr_try_read(uint32_t index, uint64_t *out)
{
    uint32_t lo, hi;

    if (out)
        *out = 0;
    if (!idt_is_loaded() || msr_read_insn(index, &lo, &hi))
        return -1;
    if (out)
        *out = ((uint64_t)hi << 32) | lo;
    return 0;
}

int msr_try_write(uint32_t index, uint64_t value)
{
    if (!idt_is_loaded())
        return -1;
    return msr_write_insn(index, (uint32_t)value, (uint32_t)(value >> 32)) ? -1 : 0;
}
