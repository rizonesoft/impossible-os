/* ============================================================================
 * memmap_boot.h -- UEFI-safe single source for the HHDM address-space
 * constants the bootloader must mirror.
 *
 * PURE #defines (no kernel/types.h, no typedefs) so BOTH sides include this
 * ONE file:
 *   - include/kernel/mm/memmap.h  (the canonical kernel layout header)
 *   - src/boot/uefi/bootx64.c     (the freestanding UEFI bootloader)
 *
 * Because there is exactly one definition, the bootloader cannot drift from
 * the kernel the way a hand-copied literal can -- this is stronger than the
 * boot_info_mirror.h convention, which leaves cross-checking to the
 * boot-info-manifest tool. Any change here changes both consumers at once.
 *
 * Only the constants the bootloader genuinely needs live here; the rest of
 * the virtual layout (windows, translation helpers, containment asserts)
 * stays in memmap.h, which includes this file.
 * ============================================================================ */

#pragma once

/* HHDM: fixed-offset direct map of physical RAM. Linux-compatible base;
 * sparse: usable RAM NX + writable, plus the firmware aliases below; never User. */
#define MM_HHDM_BASE          0xffff888000000000ULL  /* alias of physical 0 */
#define MM_HHDM_SIZE          0x0000400000000000ULL  /* 64 TiB of RAM */

/* Firmware memory the HHDM also aliases (firmware tables above 4 GiB). Firmware names
 * its tables by PHYSICAL address and may place them anywhere, including above
 * the 4 GiB boot identity map, so the loader aliases the memory types that
 * hold them into the direct map at phys + MM_HHDM_BASE, NX and never User,
 * with the same PAT index as the identity map (so the effective memory type
 * is the MTRR type and every alias of a page agrees). Only a descriptor whose
 * attribute says it is cacheable (EFI_MEMORY_WB) is aliased, so device space
 * is never given a cacheable mapping:
 *   - EfiACPIReclaimMemory (9) and EfiACPIMemoryNVS (10): WRITABLE. ACPICA
 *     stores to the FACS global lock and to AML SystemMemory regions in NVS,
 *     and reads its tables through the same mapping;
 *   - EfiRuntimeServicesData (6): read-only (the kernel only reads the
 *     runtime table and the tables firmware publishes there);
 *   - every other type: not aliased (RESERVED and PERSISTENT can hold device
 *     space or terabytes, and runtime CODE is never read as data).
 * Usable RAM keeps its own writable class and has priority: a page is never
 * given two classes. The loader advertises the aliases with BOOT_CAP_FW_ALIAS
 * once they are installed, and the kernel uses them only then. */
#define MM_EFI_MEMORY_WB      0x8ULL   /* EFI_MEMORY_WB (UEFI 2.10 section 7.2) */
#define MM_FW_ALIAS_NONE      0u
#define MM_FW_ALIAS_RO        1u
#define MM_FW_ALIAS_RW        2u
#define MM_FW_ALIAS_CLASS(uefi_type, attr)                                     \
    ((((attr) & MM_EFI_MEMORY_WB) == 0ULL) ? MM_FW_ALIAS_NONE :               \
     ((uefi_type) == 9u || (uefi_type) == 10u) ? MM_FW_ALIAS_RW :             \
     ((uefi_type) == 6u) ? MM_FW_ALIAS_RO : MM_FW_ALIAS_NONE)

/* UEFI runtime services run through the boot identity map (physical ==
 * virtual), so every runtime range must lie below 4 GiB and clear of the one
 * page the kernel maps at the same virtual address in every address space:
 * KUSER_SHARED_DATA (the Windows-fixed user address; kusd.h asserts it). The
 * kernel checks every range the loader hands over. */
#define MM_RT_IDENTITY_END    0x0000000100000000ULL  /* 4 GiB */
#define MM_KUSD_PAGE_VA       0x000000007ffe0000ULL

/* The descriptors the runtime map carries: SetVirtualAddressMap must be given
 * EVERY runtime range, so runtime code and data plus any other descriptor
 * firmware marks EFI_MEMORY_RUNTIME (flash and other runtime MMIO). The loader
 * withholds the whole map when one of them cannot be carried. */
#define MM_EFI_MEMORY_RUNTIME 0x8000000000000000ULL
#define MM_RT_MAP_CARRIES(uefi_type, attr)                                     \
    ((uefi_type) == 5u || (uefi_type) == 6u ||                                 \
     (((attr) & MM_EFI_MEMORY_RUNTIME) != 0ULL))

/* Kernel image window (memmap.h explains the -2 GiB base and -mcmodel=kernel).
 * The loader maps every PT_LOAD at p_paddr + MM_KERNEL_VIRT_BASE and refuses
 * an image whose segments break that offset, so both constants live here.
 *
 * MM_KERNEL_PHYS_BASE is the image LMA (src/boot/linker.ld KERNEL_PHYS_BASE,
 * kept equal by hand: a linker script cannot include this header, and
 * scripts/overnight/bss-headroom.py checks the built ELF against it). It is
 * 2 MiB aligned, and it sits at or above USER_PT_WINDOW_END (0xA00000; the
 * assert is in user_range.h, which owns that window) because user processes
 * still identity-map the user window and exec writes there (todo/answers.md
 * Q3 (b)). It is 32 MiB, not the 10 MiB that rule allows, because OVMF's
 * MEMFD (SEC page tables, PEI FV, DXE FV) occupies 0x800000-0x1600000 as
 * ACPI NVS or BootServicesData while the loader runs (permanently ACPI NVS on
 * an SMM build), and the loader only loads into Conventional memory
 * (todo/answers.md Q125). */
#define MM_KERNEL_VIRT_BASE   0xffffffff80000000ULL
#define MM_KERNEL_PHYS_BASE   0x0000000002000000ULL   /* 32 MiB */
#define MM_KERNEL_IMAGE_BASE  (MM_KERNEL_VIRT_BASE + MM_KERNEL_PHYS_BASE)
/* The window runs from MM_KERNEL_VIRT_BASE to the top of the address space, so
 * a load address at or past this size would wrap its VA into the low half. */
#define MM_KERNEL_IMAGE_SIZE  0x0000000080000000ULL   /* 2 GiB, to top of VA */

_Static_assert(MM_KERNEL_VIRT_BASE + (MM_KERNEL_IMAGE_SIZE - 1ULL) == ~0ULL,
    "the kernel image window must end exactly at the top of the address space");

/* The window's last page belongs to KPTI's trampoline (KPTI_TRAMPOLINE_VA in
 * kpti.h, mapped over whatever is there), so a loaded image ends below it:
 * the loader refuses a PT_LOAD past this load address, and
 * scripts/overnight/bss-headroom.py refuses the build. */
#define MM_KERNEL_IMAGE_LOAD_SIZE (MM_KERNEL_IMAGE_SIZE - 0x1000ULL)

_Static_assert((MM_KERNEL_PHYS_BASE & 0x1fffffULL) == 0ULL,
    "the kernel LMA must be 2 MiB aligned");

/* Hard ceiling for the kernel PML4 physical frame: the AP trampoline loads
 * CR3 with a 32-bit `mov cr3, eax`, so the root must stay below 4 GiB. */
#define MM_PML4_PHYS_LIMIT    0x0000000100000000ULL  /* 4 GiB */

/* PML4 slot the HHDM base lands in ((BASE >> 39) & 0x1ff = 273); the 64 TiB
 * window occupies 128 slots (273..400 inclusive). The bootloader installs
 * leaves per slot; the section-9 walker uses these to find the right entry. */
#define MM_HHDM_PML4_SLOT       ((MM_HHDM_BASE >> 39) & 0x1ffULL)
#define MM_HHDM_PML4_SLOT_LAST  (MM_HHDM_PML4_SLOT + (MM_HHDM_SIZE >> 39) - 1ULL)

_Static_assert(MM_HHDM_PML4_SLOT == 273ULL,
    "HHDM base must live in PML4 slot 273");
_Static_assert(MM_HHDM_PML4_SLOT_LAST == 400ULL,
    "HHDM 64 TiB window must end at PML4 slot 400");
