/* kimage.h -- the kernel image's physical extent.
 *
 * The kernel runs linked in the -2 GiB window (MM_KERNEL_VIRT_BASE) and is
 * loaded at MM_KERNEL_PHYS_BASE (memmap_boot.h; the higher-half relocation), so a
 * linker symbol is a VIRTUAL address: its frame is mm_image_virt_to_phys()
 * of it, never the symbol itself. Code that reserves, refuses or compares
 * physical ranges against the image asks here.
 */
#ifndef KERNEL_MM_KIMAGE_H
#define KERNEL_MM_KIMAGE_H

#include "kernel/types.h"
#include "kernel/mm/memmap.h"

extern char __kernel_start[];
extern char __kernel_end[];

/* First byte of the loaded image (its LMA). */
static inline uint64_t kimage_phys_start(void)
{
    return mm_image_virt_to_phys(__kernel_start);
}

/* One past the image's last byte, .bss included (page aligned by the script). */
static inline uint64_t kimage_phys_end(void)
{
    return mm_image_virt_to_phys(__kernel_end - 1) + 1u;
}

/* The bus address a device must be given for a kernel buffer (the higher-half
 * relocation). A driver hands a device one of three kinds of kernel pointer:
 *   - the image (.data, .bss, a static buffer), within
 *     [__kernel_start, __kernel_end);
 *   - the direct map (the boot stack, a walk pointer);
 *   - the bring-up identity map below 4 GiB (PMM frames, the heap, task
 *     stacks).
 * Anything else (NULL, a user address above the identity map, an MMIO or
 * fixmap window, the image window outside the image) is refused with
 * MM_DMA_INVALID. Inside those windows the number alone proves nothing: the
 * image's low identity alias is gone, the direct map is sparse, and a guard
 * page or a hole can sit inside a span. So the address comes from the live
 * kernel tables (vmm_dma_span): every byte mapped, one physically contiguous
 * run. Every descriptor-write primitive (virtqueue descriptor, xHCI TRB, AHCI
 * PRD and command list) translates through here. */
#define MM_DMA_INVALID 0xFFFFFFFFFFFFFFFFULL

uint64_t vmm_dma_span(uintptr_t virt, uint64_t len, int dev_writes);
#ifdef KERNEL_TESTS
uint64_t vmm_test_dma_span_lock_held(uintptr_t virt, uint64_t len);
#endif

static inline int mm_dma_window_ok(uint64_t v)
{
    if (mm_virt_in_image(v))
        return v >= (uint64_t)(uintptr_t)__kernel_start && v < (uint64_t)(uintptr_t)__kernel_end;
    return mm_virt_in_hhdm(v) || (v != 0u && v < MM_USER_LOW_IDENTITY_END);
}

/* The bus address of [virt, virt + len), or MM_DMA_INVALID when either end is
 * outside the windows above or any byte is unmapped or not contiguous; with
 * dev_writes, also when any page is not writable (the device stores there). */
static inline uint64_t mm_virt_to_dma_span_dir(const void *virt, uint64_t len, int dev_writes)
{
    uint64_t v = (uint64_t)(uintptr_t)virt;

    if (len == 0u || len - 1u > ~(uint64_t)0 - v)
        return MM_DMA_INVALID;
    if (!mm_dma_window_ok(v) || !mm_dma_window_ok(v + len - 1u))
        return MM_DMA_INVALID;
    return vmm_dma_span((uintptr_t)v, len, dev_writes);
}

/* A buffer the device reads. */
static inline uint64_t mm_virt_to_dma_span(const void *virt, uint64_t len)
{
    return mm_virt_to_dma_span_dir(virt, len, 0);
}

/* A buffer the device writes: a read into memory, a status or event byte. */
static inline uint64_t mm_virt_to_dma_span_w(const void *virt, uint64_t len)
{
    return mm_virt_to_dma_span_dir(virt, len, 1);
}

static inline uint64_t mm_virt_to_dma(const void *virt)
{
    return mm_virt_to_dma_span(virt, 1u);
}

#endif /* KERNEL_MM_KIMAGE_H */
