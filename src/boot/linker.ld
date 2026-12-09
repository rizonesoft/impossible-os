/* ============================================================================
 * Linker Script -- 64-bit kernel memory layout
 *
 * The kernel links in the -2 GiB window (VMA) and loads at KERNEL_PHYS_BASE
 * (LMA). The UEFI bootloader (src/boot/uefi/bootx64.c) copies each PT_LOAD to
 * its p_paddr, maps it at p_paddr + KERNEL_VIRT_BASE with the segment's own
 * permissions (refusing an image whose segments break that offset), resolves
 * `kernel_main` from the symbol table and calls it at its high address. ENTRY
 * below is conventional; the symbol-table lookup is authoritative.
 *
 * KERNEL_VIRT_BASE and KERNEL_PHYS_BASE MUST equal MM_KERNEL_VIRT_BASE and
 * MM_KERNEL_PHYS_BASE in include/kernel/mm/memmap_boot.h: a linker script
 * cannot include a C header. scripts/overnight/bss-headroom.py checks the
 * built ELF against the header on every build.
 *
 * Three PT_LOAD segments, one per permission, each starting on a fresh page so
 * the loader can map them with 4 KiB pages: text RX, rodata R, data+bss RW.
 *
 * Alternate boot protocols (Multiboot2, GRUB, Limine, legacy BIOS, EFI stub
 * direct boot, kexec) are explicit non-goals per the alt-boot policy doc
 * (docs/boot/alt-boot.md).
 * ============================================================================ */

KERNEL_VIRT_BASE = 0xffffffff80000000;
KERNEL_PHYS_BASE = 0x2000000;

ENTRY(kernel_main)
OUTPUT_FORMAT(elf64-x86-64)

PHDRS
{
    text   PT_LOAD FLAGS(5);   /* R X */
    rodata PT_LOAD FLAGS(4);   /* R   */
    data   PT_LOAD FLAGS(6);   /* R W */
}

SECTIONS
{
    . = KERNEL_VIRT_BASE + KERNEL_PHYS_BASE;
    __kernel_start = .;

    /* Code section */
    .text ALIGN(4K) : AT(ADDR(.text) - KERNEL_VIRT_BASE)
    {
        __text_start = .;
        *(.text)
        __text_end = .;
    } :text

    /* Read-only data. `*(.rodata .rodata.*)` collects the orphan sections
     * Clang emits for string literals + constants (.rodata.str1.*,
     * .rodata.cst*) so the full rodata span -- not just *(.rodata) -- is
     * covered by the W^X read-only pass (kernel_rodata_protect). */
    .rodata ALIGN(4K) : AT(ADDR(.rodata) - KERNEL_VIRT_BASE)
    {
        __rodata_start = .;
        *(.rodata .rodata.*)
    } :rodata

    /* Boot-protocol descriptor (boot_proto.c). Placed in its own
     * output section so the bootloader can find it by name in the
     * ELF section header table. KEEP(*) prevents LTO / --gc-sections
     * from dropping it. Lives inside the kernel's PT_LOAD segment
     * (no separate program header needed -- bootloader walks the
     * section table, not program headers, to locate it). `kernel_boot_proto`
     * is `const` and only read (by the bootloader, before EBS), so it joins
     * the W^X read-only span below. */
    .bootproto ALIGN(8) : AT(ADDR(.bootproto) - KERNEL_VIRT_BASE)
    {
        KEEP(*(.bootproto))
    } :rodata

    /* Initialized data -- first WRITABLE section, on a fresh page.
     * __rodata_end is pinned to the .data start so the W^X read-only span
     * [__rodata_start, __rodata_end) brackets EVERY allocated non-writable
     * section the linker places between .rodata and .data: .bootproto, the
     * orphan .reloc, .firmware_capsule_refused (const refusal sentinels), and
     * any future read-only orphan (lld ranks RO orphans before .data). All
     * are const / never written at runtime, so bracketing by data-start --
     * not by enumerating section names -- is drift-proof. */
    .data ALIGN(4K) : AT(ADDR(.data) - KERNEL_VIRT_BASE)
    {
        __rodata_end = .;
        /* `*(.data .data.*)` -- the `.data.*` glob mirrors the `.bss .bss.*`
         * rule below: without it, a named/retained `.data.*` subsection would
         * orphan past __kernel_end, in memory pmm hands out (the exact
         * drift Codex caught for .bss). None exist today under -fno-pie. */
        *(.data .data.*)
    } :data

    /* Uninitialized data (BSS) -- zeroed by the UEFI bootloader when
     * copying PT_LOAD segments with p_memsz > p_filesz.
     *
     * `*(.bss .bss.*)` catches BOTH the catch-all .bss section AND any
     * retained-or-named subsections (e.g. `.bss.bsp_boot_stack` emitted
     * by clang when a C object has `__attribute__((retain))`). Without
     * the `.bss.*` glob, retained subsections land AFTER __kernel_end
     * in memory pmm hands out -- Codex caught a real boot-time
     * stack/bitmap overlap from exactly that drift. */
    .bss ALIGN(4K) : AT(ADDR(.bss) - KERNEL_VIRT_BASE)
    {
        *(COMMON)
        *(.bss .bss.*)
    } :data

    /* End of kernel */
    . = ALIGN(4K);
    __kernel_end = .;

    /* Physical bounds of the loaded image, for code that reserves or checks
     * physical memory (pmm, boot payload and boot stack overlap checks). */
    __kernel_phys_start = __kernel_start - KERNEL_VIRT_BASE;
    __kernel_phys_end   = __kernel_end - KERNEL_VIRT_BASE;
}
