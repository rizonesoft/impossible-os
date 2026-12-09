/* kernel_segment.h -- whether one PT_LOAD of the kernel is linked where the
 * loader maps it.
 *
 * Shared by the UEFI loader (load_kernel, which refuses the image before any
 * copy when a segment fails) and the kernel test build, so the refusal is
 * tested on the loader's own predicate rather than on a copy of it.
 *
 * The kernel runs linked high: each segment is mapped at its load address
 * plus the kernel window base, so a segment linked anywhere else (a stale low
 * VMA over a valid 32 MiB load address, say) would run at an address nothing
 * maps. Each starts on its own page so it can carry its own permissions, lies
 * at or above the image load base and wholly short of the window's last page
 * (past it the VA wraps into the low half), and none is both writable and
 * executable. Plain types only: the loader and the kernel include it. */
#ifndef BOOT_KERNEL_SEGMENT_H
#define BOOT_KERNEL_SEGMENT_H

#include "free_span.h"

#define BOOT_KSEG_PF_X 1u   /* ELF p_flags executable (PF_X) */
#define BOOT_KSEG_PF_W 2u   /* ELF p_flags writable (PF_W) */

static inline int
boot_kernel_segment_linked_ok(unsigned long long vaddr, unsigned long long paddr,
                              unsigned long long memsz, unsigned int flags,
                              unsigned long long va_offset, unsigned long long phys_base,
                              unsigned long long phys_limit)
{
    struct boot_span segment = { paddr, memsz };

    return vaddr - paddr == va_offset &&
           (paddr & 0xFFFULL) == 0 &&
           boot_span_within(segment, phys_base, phys_limit) &&
           (flags & (BOOT_KSEG_PF_W | BOOT_KSEG_PF_X)) != (BOOT_KSEG_PF_W | BOOT_KSEG_PF_X);
}

#endif /* BOOT_KERNEL_SEGMENT_H */
