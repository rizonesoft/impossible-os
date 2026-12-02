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
