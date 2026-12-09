/* elf_entry.h -- whether an ELF symbol is the image's defined entry function.
 *
 * Shared by the UEFI loader (load_kernel, which picks kernel_main) and the
 * kernel's test suite, so the rule is tested where it runs. Plain C types
 * only: the loader has no kernel headers and the kernel no UEFI ones.
 */
#ifndef BOOT_ELF_ENTRY_H
#define BOOT_ELF_ENTRY_H

#define ELF_ENTRY_STT_FUNC      2u
#define ELF_ENTRY_STB_GLOBAL    1u
#define ELF_ENTRY_SHN_UNDEF     0u
#define ELF_ENTRY_SHN_LORESERVE 0xff00u
#define ELF_ENTRY_SHF_EXECINSTR 0x4ull

/* A global function symbol (st_info: binding STB_GLOBAL, type STT_FUNC; the
 * entry is exported, so a file-local kernel_main a stale e_entry happens to
 * name is never it) whose value is the ELF
 * entry, defined in a real section of this file (not SHN_UNDEF, not a reserved
 * index, below e_shnum) that is executable and holds the value. sec_flags,
 * sec_addr and sec_size are that section's header fields; the caller reads
 * them only when shndx < shnum. */
static inline int
elf_entry_symbol_ok(unsigned char st_info, unsigned long long value, unsigned long long entry,
                    unsigned shndx, unsigned shnum, unsigned long long sec_flags,
                    unsigned long long sec_addr, unsigned long long sec_size)
{
    return (st_info & 0xFu) == ELF_ENTRY_STT_FUNC && (st_info >> 4) == ELF_ENTRY_STB_GLOBAL &&
           value == entry &&
           shndx != ELF_ENTRY_SHN_UNDEF && shndx < ELF_ENTRY_SHN_LORESERVE && shndx < shnum &&
           (sec_flags & ELF_ENTRY_SHF_EXECINSTR) != 0 &&
           value >= sec_addr && value - sec_addr < sec_size;
}

/* The System V ELF64 symbol and section-header layouts, in plain types so the
 * walk below compiles in the loader and the kernel tests alike. */
struct elf_entry_sym {
    unsigned int       st_name;
    unsigned char      st_info;
    unsigned char      st_other;
    unsigned short     st_shndx;
    unsigned long long st_value;
    unsigned long long st_size;
};
struct elf_entry_shdr {
    unsigned int       sh_name;
    unsigned int       sh_type;
    unsigned long long sh_flags;
    unsigned long long sh_addr;
    unsigned long long sh_offset;
    unsigned long long sh_size;
    unsigned int       sh_link;
    unsigned int       sh_info;
    unsigned long long sh_addralign;
    unsigned long long sh_entsize;
};
_Static_assert(sizeof(struct elf_entry_sym) == 24, "Elf64_Sym is 24 bytes");
_Static_assert(sizeof(struct elf_entry_shdr) == 64, "Elf64_Shdr is 64 bytes");

/* The value of a kernel_main symbol that elf_entry_symbol_ok accepts; 0 when
 * none does. Every symbol of that name is judged: a file-local kernel_main
 * from another translation unit, listed first, does not hide the defined
 * entry after it. A name is read only within strtab_size. */
static inline unsigned long long
elf_entry_find(const struct elf_entry_sym *syms, unsigned long long nsyms,
               const char *strtab, unsigned long long strtab_size,
               const struct elf_entry_shdr *shdr, unsigned shnum, unsigned long long entry)
{
    static const char want[] = "kernel_main";

    for (unsigned long long j = 0; j < nsyms; j++) {
        unsigned long long off = syms[j].st_name, k;
        unsigned sec = syms[j].st_shndx;

        if (off >= strtab_size || strtab_size - off < sizeof(want))
            continue;
        for (k = 0; k < sizeof(want) && strtab[off + k] == want[k]; k++)
            ;
        if (k != sizeof(want) || sec >= shnum)
            continue;
        if (elf_entry_symbol_ok(syms[j].st_info, syms[j].st_value, entry, sec, shnum,
                                shdr[sec].sh_flags, shdr[sec].sh_addr, shdr[sec].sh_size))
            return syms[j].st_value;
    }
    return 0;
}

#endif /* BOOT_ELF_ENTRY_H */
