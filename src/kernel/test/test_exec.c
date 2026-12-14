/* ============================================================================
 * test_exec.c -- Binary format system unit tests
 *
 * Tests exec dispatcher, EIF loader, and module registration.
 *
 * XREF: 02-kernel-core/TODO-17-binary-system.md §Unit Tests
 * ============================================================================ */

#ifdef KERNEL_TESTS

#include "kernel/test/test.h"
#include "kernel/sched/task.h"   /* fault_site_arm_set: the PE name-map site */
#include "kernel/exec.h"
#include "kernel/eif.h"
#include "kernel/nt/ssdt.h"
#include "kernel/nt/service_numbers.h"
#include "kernel/pe.h"
#include "kernel/nt/kusd.h"
#include "kernel/pe_loader.h"
#include "kernel/elf.h"
#include "kernel/errno.h"
#include "kernel/mm/heap.h"
#include "kernel/mm/user_range.h"
#include "kernel/mm/vmm.h"
#include "kernel/cpuid.h"
#include "kernel/sched/spinlock.h"
#include "kernel/cpu_security.h"
#include "kernel/test/klog_suppress.h"
#include "kernel/mm/pmm.h"
#include "kernel/mm/swap.h"
#include "kernel/rtl/unwind.h"
#include "libs/lz4.h"
#include "libc/string.h"

/* ---- Exec dispatcher tests ---- */

static void test_exec_bad_magic(void)
{
    int err = 0;
    uint8_t bad_data[] = { 0xDE, 0xAD, 0xBE, 0xEF, 0, 0, 0, 0 };
    uint64_t entry = exec_load(bad_data, sizeof(bad_data), &err);
    TEST_ASSERT_EQ(entry, 0, "exec_load rejects unknown magic");
    TEST_ASSERT_EQ(err, ENOEXEC, "exec_load sets ENOEXEC for bad magic");
}

static void test_exec_null_data(void)
{
    int err = 0;
    uint64_t entry = exec_load((const uint8_t *)0, 0, &err);
    TEST_ASSERT_EQ(entry, 0, "exec_load rejects NULL data");
    TEST_ASSERT_EQ(err, ENOEXEC, "exec_load sets ENOEXEC for NULL");
}

static void test_exec_errno(void)
{
    /* Behavioral errno path: a buffer shorter than the 4-byte minimum magic
     * must be rejected with ENOEXEC before any format match runs (exec.c
     * size < 4 guard) -- distinct from the null-data and full-length
     * bad-magic paths above. */
    int err = 99;
    uint8_t tiny[3] = { 0x7F, 'E', 'L' };  /* valid ELF prefix but sub-magic-length */
    uint64_t entry = exec_load(tiny, sizeof(tiny), &err);
    TEST_ASSERT_EQ(entry, 0, "exec_load rejects sub-magic-length buffer");
    TEST_ASSERT_EQ(err, ENOEXEC, "exec_load sets ENOEXEC for short buffer");
}

/* ---- ELF loader malformed-input rejection tests ----
 * Each test corrupts one field of an otherwise-valid ELF64 image so that
 * elf_load() rejects it in the pass-1 validation walk, BEFORE the pass-2
 * segment copy. Rejected images never touch user memory (that is the whole
 * point of the two-pass split), so these are safe to run in the kernel test
 * harness. They lock in the ELF bounds hardening: attacker-controlled uint64
 * wrap in the phdr table / segment file bounds / user-range check, p_filesz >
 * p_memsz, overlapping PT_LOAD ranges, and e_entry not inside an executable
 * segment. The fixture is a genuinely valid single-PF_X-segment ELF whose
 * e_entry lands in that segment, so each test isolates exactly one defect. */

static uint8_t s_elf_buf[256];

static void elf_test_build_valid(void)
{
    struct elf64_header *h = (struct elf64_header *)s_elf_buf;
    struct elf64_phdr *p = (struct elf64_phdr *)(s_elf_buf + sizeof(struct elf64_header));
    uint32_t i;
    for (i = 0; i < sizeof(s_elf_buf); i++) s_elf_buf[i] = 0;
    h->e_ident[0] = 0x7F; h->e_ident[1] = 'E'; h->e_ident[2] = 'L'; h->e_ident[3] = 'F';
    h->e_ident[4] = ELFCLASS64; h->e_ident[5] = ELFDATA2LSB;
    h->e_type = ET_EXEC; h->e_machine = EM_X86_64;
    h->e_entry = USER_ELF_BASE;  /* inside the single PF_X segment below */
    h->e_phoff = sizeof(struct elf64_header);
    h->e_phentsize = sizeof(struct elf64_phdr);
    h->e_phnum = 1;
    p->p_type = PT_LOAD;
    p->p_flags = PF_R | PF_X;
    p->p_offset = 0; p->p_filesz = 0; p->p_memsz = 16;
    p->p_vaddr = USER_ELF_BASE;
}

/* A GNU property note whose namesz rounds up past 2^32 must not wrap back so
 * its descriptor is read from its own name bytes. Control: the same note with
 * namesz 0 does reach the property, so the fixture exercises the parser. */
static void elf_test_put32(uint8_t *b, uint32_t v)
{
    b[0] = (uint8_t)v; b[1] = (uint8_t)(v >> 8); b[2] = (uint8_t)(v >> 16); b[3] = (uint8_t)(v >> 24);
}

static void test_elf_property_note_namesz_wrap(void)
{
    struct elf64_header *h = (struct elf64_header *)s_elf_buf;
    struct elf64_phdr *p = (struct elf64_phdr *)(s_elf_buf + sizeof(struct elf64_header));
    uint32_t note_off = (uint32_t)(sizeof(struct elf64_header) + 2 * sizeof(struct elf64_phdr));
    uint8_t *n = s_elf_buf + note_off;
    struct elf_load_result r;

    elf_test_build_valid();
    h->e_phnum = 2;
    p[1].p_type = PT_GNU_PROPERTY;
    p[1].p_flags = PF_R;
    p[1].p_offset = note_off;
    p[1].p_filesz = 32;
    elf_test_put32(n + 4, 16);                        /* descsz */
    elf_test_put32(n + 8, 5);                         /* NT_GNU_PROPERTY_TYPE_0 */
    elf_test_put32(n + 12, GNU_PROPERTY_X86_FEATURE_1_AND);
    elf_test_put32(n + 16, 4);
    elf_test_put32(n + 20, GNU_PROPERTY_X86_FEATURE_1_IBT | GNU_PROPERTY_X86_FEATURE_1_SHSTK);

    elf_test_put32(n + 0, 0);                         /* namesz 0: descriptor at +12 */
    r = elf_parse(s_elf_buf, sizeof(s_elf_buf));
    TEST_ASSERT_EQ(r.success, 1, "an image with a property note parses");
    TEST_ASSERT_EQ(r.cet_ibt, 1, "control: a well-formed note is read");
    r = elf_accept(s_elf_buf, sizeof(s_elf_buf));
    TEST_ASSERT_EQ(r.success, 1, "it is accepted");
    TEST_ASSERT_EQ(r.cet_ibt, 0, "without its notes being read");

    elf_test_put32(n + 0, 0xFFFFFFF9u);               /* rounds to 2^32 */
    r = elf_parse(s_elf_buf, sizeof(s_elf_buf));
    TEST_ASSERT_EQ(r.cet_ibt, 0, "a namesz that wraps is not read as a descriptor");
    TEST_ASSERT_EQ(r.cet_shstk, 0, "and sets no CET flag");
}

static void test_elf_reject_bad_phentsize(void)
{
    struct elf64_header *h = (struct elf64_header *)s_elf_buf;
    struct elf_load_result r;
    elf_test_build_valid();
    h->e_phentsize = 8;  /* != sizeof(elf64_phdr) */
    r = elf_load(s_elf_buf, sizeof(s_elf_buf));
    TEST_ASSERT_EQ(r.success, 0, "elf_load rejects bad e_phentsize");
}

static void test_elf_reject_phoff_overflow(void)
{
    struct elf64_header *h = (struct elf64_header *)s_elf_buf;
    struct elf_load_result r;
    elf_test_build_valid();
    h->e_phoff = 0xFFFFFFFFFFFFFF00ULL;  /* would wrap in phoff+table */
    r = elf_load(s_elf_buf, sizeof(s_elf_buf));
    TEST_ASSERT_EQ(r.success, 0, "elf_load rejects wrapping e_phoff");
}

static void test_elf_reject_offset_overflow(void)
{
    struct elf64_phdr *p = (struct elf64_phdr *)(s_elf_buf + sizeof(struct elf64_header));
    struct elf_load_result r;
    elf_test_build_valid();
    p->p_offset = 0xFFFFFFFFFFFFFF00ULL;  /* p_offset + p_filesz would wrap */
    p->p_filesz = 0x200;
    r = elf_load(s_elf_buf, sizeof(s_elf_buf));
    TEST_ASSERT_EQ(r.success, 0, "elf_load rejects wrapping p_offset");
}

static void test_elf_reject_filesz_gt_memsz(void)
{
    struct elf64_phdr *p = (struct elf64_phdr *)(s_elf_buf + sizeof(struct elf64_header));
    struct elf_load_result r;
    elf_test_build_valid();
    TEST_KLOG_SUPPRESS("elf");  /* reject path logs LOG_ERROR -- silence [FAIL]-lookalike */
    p->p_offset = 0; p->p_filesz = 128; p->p_memsz = 64;  /* dest overflow attempt */
    r = elf_load(s_elf_buf, sizeof(s_elf_buf));
    TEST_ASSERT_EQ(r.success, 0, "elf_load rejects p_filesz > p_memsz");
}

static void test_elf_reject_vaddr_overflow(void)
{
    struct elf64_phdr *p = (struct elf64_phdr *)(s_elf_buf + sizeof(struct elf64_header));
    struct elf_load_result r;
    elf_test_build_valid();
    TEST_KLOG_SUPPRESS("elf");  /* reject path logs LOG_ERROR -- silence [FAIL]-lookalike */
    p->p_vaddr = 0xFFFFFFFFFFFFFF00ULL;  /* high vaddr + small memsz wraps below END */
    p->p_memsz = 16; p->p_filesz = 0;
    r = elf_load(s_elf_buf, sizeof(s_elf_buf));
    TEST_ASSERT_EQ(r.success, 0, "elf_load rejects wrapping p_vaddr");
}

/* e_entry in an inter-segment gap: the single valid segment stays, but e_entry
 * points past it. Pass 1 rejects (no PF_X segment covers e_entry) before any
 * copy, so the stale-residue-exec path is blocked non-destructively. */
static void test_elf_reject_entry_outside_segment(void)
{
    struct elf64_header *h = (struct elf64_header *)s_elf_buf;
    struct elf_load_result r;
    elf_test_build_valid();
    h->e_entry = USER_ELF_BASE + 0x1000;  /* in user range, outside the 16-byte segment */
    r = elf_load(s_elf_buf, sizeof(s_elf_buf));
    TEST_ASSERT_EQ(r.success, 0, "elf_load rejects e_entry outside all segments");
}

/* e_entry inside a non-executable segment: clearing PF_X must reject even
 * though e_entry is inside the segment's address range. */
static void test_elf_reject_entry_non_exec(void)
{
    struct elf64_phdr *p = (struct elf64_phdr *)(s_elf_buf + sizeof(struct elf64_header));
    struct elf_load_result r;
    elf_test_build_valid();
    p->p_flags = PF_R;  /* no PF_X; e_entry still at USER_ELF_BASE */
    r = elf_load(s_elf_buf, sizeof(s_elf_buf));
    TEST_ASSERT_EQ(r.success, 0, "elf_load rejects e_entry in a non-exec segment");
}

/* Excessive program-header count: e_phnum above ELF_MAX_PHNUM must be rejected
 * in elf_validate BEFORE the O(n^2) overlap walk, closing the crafted-ELF
 * exec-path DoS (tens of thousands of zero-sized PT_LOADs forcing ~2 billion
 * comparisons). Rejection happens on header validation, so no memory is touched. */
static void test_elf_reject_excessive_phnum(void)
{
    struct elf64_header *h = (struct elf64_header *)s_elf_buf;
    struct elf_load_result r;
    elf_test_build_valid();
    h->e_phnum = ELF_MAX_PHNUM + 1;  /* over the cap; table need not even fit */
    r = elf_load(s_elf_buf, sizeof(s_elf_buf));
    TEST_ASSERT_EQ(r.success, 0, "elf_load rejects e_phnum over ELF_MAX_PHNUM");
}

/* Two overlapping PT_LOAD segments: the spec forbids overlap, and allowing it
 * would let a dummy PF_X segment satisfy the entry check while a later non-exec
 * segment overwrites the bytes. Pass 1 rejects the overlap before any copy. */
static void test_elf_reject_overlapping_segments(void)
{
    struct elf64_header *h = (struct elf64_header *)s_elf_buf;
    struct elf64_phdr *p = (struct elf64_phdr *)(s_elf_buf + sizeof(struct elf64_header));
    struct elf_load_result r;
    elf_test_build_valid();
    TEST_KLOG_SUPPRESS("elf");  /* overlap reject logs LOG_ERROR -- silence [FAIL]-lookalike */
    h->e_phnum = 2;
    p[1].p_type = PT_LOAD;
    p[1].p_flags = PF_R | PF_W;
    p[1].p_offset = 0; p[1].p_filesz = 0; p[1].p_memsz = 16;
    p[1].p_vaddr = USER_ELF_BASE + 8;  /* overlaps [BASE, BASE+16) */
    r = elf_load(s_elf_buf, sizeof(s_elf_buf));
    TEST_ASSERT_EQ(r.success, 0, "elf_load rejects overlapping PT_LOAD segments");
}

/* An image may come up to the main thread's stack and not into it. */
static void test_elf_reject_segment_in_stack(void)
{
    struct elf64_header *h = (struct elf64_header *)s_elf_buf;
    struct elf64_phdr *p = (struct elf64_phdr *)(s_elf_buf + sizeof(struct elf64_header));

    elf_test_build_valid();
    h->e_entry = p->p_vaddr = USER_IMAGE_END - 16u;
    TEST_ASSERT_EQ(elf_parse(s_elf_buf, sizeof(s_elf_buf)).success, 1, "a segment that ends where the stack starts");
    TEST_KLOG_SUPPRESS("elf");
    p->p_memsz = 17;
    TEST_ASSERT_EQ(elf_parse(s_elf_buf, sizeof(s_elf_buf)).success, 0, "one byte into the stack");
    h->e_entry = p->p_vaddr = USER_IMAGE_END;
    p->p_memsz = 16;
    TEST_ASSERT_EQ(elf_parse(s_elf_buf, sizeof(s_elf_buf)).success, 0, "all of it in the stack");
}

/* A program that asks for an executable stack is refused; the same one asking
 * for an ordinary stack is taken. */
static void test_elf_reject_executable_stack(void)
{
    struct elf64_header *h = (struct elf64_header *)s_elf_buf;
    struct elf64_phdr *p = (struct elf64_phdr *)(s_elf_buf + sizeof(struct elf64_header));

    elf_test_build_valid();
    h->e_phnum = 2;
    p[1].p_type = PT_GNU_STACK;
    p[1].p_flags = PF_R | PF_W;
    TEST_ASSERT_EQ(elf_parse(s_elf_buf, sizeof(s_elf_buf)).success, 1, "an ordinary stack");
    TEST_KLOG_SUPPRESS("elf");
    p[1].p_flags = PF_R | PF_W | PF_X;
    TEST_ASSERT_EQ(elf_parse(s_elf_buf, sizeof(s_elf_buf)).success, 0, "an executable one");
}

/* A program's stack is never executable: the top 16 KiB above its 1-page
 * PROT_NONE guard page (and the window above USER_ELF_BASE + guard for a PE). */
static void test_exec_stack_no_execute(void)
{
    static const struct { int is_pe; uintptr_t va; int nx; } want[] = {
        { 0, USER_ELF_BASE, 0 }, { 0, USER_IMAGE_END - 4096u, 0 },
        { 0, USER_MAIN_STACK_BASE, 1 }, { 0, USER_ELF_END - 4096u, 1 },
        { 1, USER_ELF_BASE + USER_STACK_GUARD_SIZE, 1 }, { 1, USER_ELF_END - 4096u, 1 },
    };
    static const struct { int is_pe; uintptr_t guard_va; } guards[] = {
        { 0, USER_IMAGE_END },
        { 1, USER_ELF_BASE },
    };
    uint32_t i;

    if (!cpu_has(CPU_FEATURE_NX)) { TEST_SKIP("no NX on this CPU"); return; }
    for (i = 0; i < sizeof(guards) / sizeof(guards[0]); i++) {
        uintptr_t root = task_exec_test_address_space(guards[i].is_pe);
        uint64_t raw;

        if (!root) { TEST_SKIP("no memory for an address space"); return; }
        raw = vmm_query_pte_raw_in(root, guards[i].guard_va);
        TEST_ASSERT((raw & VMM_FLAG_PAGE_OWNED) != 0 && (raw & VMM_FLAG_PRESENT) == 0,
                    "stack guard page is owned and non-present (PROT_NONE)");
        vmm_destroy_user_pml4(root);
    }
    for (i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
        uintptr_t root = task_exec_test_address_space(want[i].is_pe), phys;
        uint64_t prot = 0;

        if (!root) { TEST_SKIP("no memory for an address space"); return; }
        TEST_ASSERT(vmm_user_leaf(root, want[i].va, &phys, &prot), "the page is there");
        TEST_ASSERT(prot & VMM_FLAG_WRITABLE, "and takes a write");
        TEST_ASSERT_EQ((prot & VMM_FLAG_NX) != 0, want[i].nx, "and runs only outside the stack");
        vmm_destroy_user_pml4(root);
    }
}

/* ---- Module registration tests ---- */

static void test_module_struct_size(void)
{
    TEST_ASSERT_EQ(sizeof(loaded_module_t), 368, "loaded_module_t == 368 bytes");
}

static void test_module_register_and_find(void)
{
    loaded_module_t mod;
    loaded_module_t found;
    uint8_t *p = (uint8_t *)&mod;
    uint32_t i;
    for (i = 0; i < sizeof(mod); i++) p[i] = 0;

    mod.base_address = 0xA00000;
    mod.size_of_image = 0x20000;
    mod.entry_point = 0xA00100;
    mod.format = EXEC_FMT_ELF;
    mod.name[0] = 'h'; mod.name[1] = 'e'; mod.name[2] = 'l';
    mod.name[3] = 'l'; mod.name[4] = 'o'; mod.name[5] = 0;

    int ret = exec_register_module((process_t *)0, &mod);
    TEST_ASSERT_EQ(ret, 0, "exec_register_module succeeds");

    /* Find by entry point (middle of module) */
    ret = exec_find_module_by_pc(0xA00100, &found);
    TEST_ASSERT_EQ(ret, 0, "find_by_pc finds module at entry");
    TEST_ASSERT_EQ(found.base_address, 0xA00000, "found module has correct base");
    TEST_ASSERT_EQ(found.size_of_image, 0x20000, "found module has correct size");

    /* Find at exact base address */
    ret = exec_find_module_by_pc(0xA00000, &found);
    TEST_ASSERT_EQ(ret, 0, "find_by_pc finds module at exact base");

    /* Find at last valid byte (base + size - 1) */
    ret = exec_find_module_by_pc(0xA1FFFF, &found);
    TEST_ASSERT_EQ(ret, 0, "find_by_pc finds module at last byte");

    /* Address at exact end (base + size) should NOT match */
    ret = exec_find_module_by_pc(0xA20000, &found);
    TEST_ASSERT_EQ(ret, -1, "find_by_pc misses at exact end");

    /* Address past end of module should not match */
    ret = exec_find_module_by_pc(0xB00000, &found);
    TEST_ASSERT_EQ(ret, -1, "find_by_pc returns -1 for miss");
}

static void test_module_register_null(void)
{
    int ret = exec_register_module((process_t *)0, (const loaded_module_t *)0);
    TEST_ASSERT_EQ(ret, -1, "exec_register_module rejects NULL");
}

static void test_module_register_invalid(void)
{
    loaded_module_t mod;
    uint8_t *p = (uint8_t *)&mod;
    uint32_t i;
    for (i = 0; i < sizeof(mod); i++) p[i] = 0;

    /* Zero base_address should be rejected */
    mod.base_address = 0;
    mod.size_of_image = 0x1000;
    int ret = exec_register_module((process_t *)0, &mod);
    TEST_ASSERT_EQ(ret, -1, "rejects zero base_address");

    /* Zero size_of_image should be rejected */
    mod.base_address = 0xC00000;
    mod.size_of_image = 0;
    ret = exec_register_module((process_t *)0, &mod);
    TEST_ASSERT_EQ(ret, -1, "rejects zero size_of_image");
}

static void test_module_find_null_out(void)
{
    int ret = exec_find_module_by_pc(0xA00000, (loaded_module_t *)0);
    TEST_ASSERT_EQ(ret, -1, "find_by_pc rejects NULL out buffer");
}

static void test_module_count(void)
{
    uint32_t count = exec_module_count();
    TEST_ASSERT_NEQ((uint64_t)count, 0, "module count > 0 after registration");
}

/* ---- PE32+ parser tests ---- */

/* Helper: build a minimal valid PE32+ header in a buffer.
 * Returns the total size written. Buffer must be >= 512 bytes. */
static uint32_t build_minimal_pe32plus(uint8_t *buf)
{
    uint32_t i;
    for (i = 0; i < 512; i++) buf[i] = 0;

    /* DOS header: MZ magic + e_lfanew at 0x3C pointing to offset 0x80 */
    buf[0] = 'M'; buf[1] = 'Z';
    buf[0x3C] = 0x80; /* e_lfanew = 0x80 */

    /* PE signature at 0x80 */
    buf[0x80] = 'P'; buf[0x81] = 'E'; buf[0x82] = 0; buf[0x83] = 0;

    /* COFF header at 0x84: Machine=0x8664, NumberOfSections=1,
     * SizeOfOptionalHeader=240 */
    buf[0x84] = 0x64; buf[0x85] = 0x86;  /* Machine = AMD64 */
    buf[0x86] = 0x01; buf[0x87] = 0x00;  /* NumberOfSections = 1 */
    buf[0x94] = 0xF0; buf[0x95] = 0x00;  /* SizeOfOptionalHeader = 240 */
    buf[0x96] = 0x22; buf[0x97] = 0x00;  /* Characteristics = EXECUTABLE_IMAGE | LARGE_ADDRESS_AWARE */

    /* Optional header at 0x98: Magic=0x20B, AddressOfEntryPoint=0x1000,
     * ImageBase=0x140000000, SizeOfImage=0x2000, SizeOfHeaders=0x200,
     * NumberOfRvaAndSizes=16 */
    buf[0x98] = 0x0B; buf[0x99] = 0x02;  /* Magic = PE32+ */
    buf[0xA8] = 0x00; buf[0xA9] = 0x10;  /* AddressOfEntryPoint = 0x1000 */
    buf[0xB0] = 0x00; buf[0xB1] = 0x00;
    buf[0xB2] = 0x00; buf[0xB3] = 0x40;
    buf[0xB4] = 0x01; buf[0xB5] = 0x00;  /* ImageBase = 0x140000000 */
    buf[0xB9] = 0x10;                    /* SectionAlignment = 0x1000 */
    buf[0xBD] = 0x02;                    /* FileAlignment = 0x200 */
    /* SizeOfImage at Optional Header offset 0x38 = file offset 0x98+0x38=0xD0 */
    buf[0xD0] = 0x00; buf[0xD1] = 0x20;  /* SizeOfImage = 0x2000 */
    /* SizeOfHeaders at Optional Header offset 0x3C = file offset 0xD4 */
    buf[0xD4] = 0x00; buf[0xD5] = 0x02;  /* SizeOfHeaders = 0x200 */
    buf[0xDC] = 0x03;                    /* Subsystem = WINDOWS_CUI (opt+0x44) */
    /* NumberOfRvaAndSizes at Optional Header offset 0x6C = file offset 0x98+0x6C=0x104 */
    buf[0x104] = 0x10;  /* NumberOfRvaAndSizes = 16 */

    /* Section header at 0x98 + 240 = 0x188 (fits in 512 bytes) */
    /* .text section: VirtualSize=0x100, VirtualAddress=0x1000,
     * SizeOfRawData=0x100, PointerToRawData=0x200,
     * Characteristics=0x60000020 (CODE | EXECUTE | READ) */
    buf[0x188] = '.'; buf[0x189] = 't'; buf[0x18A] = 'e';
    buf[0x18B] = 'x'; buf[0x18C] = 't';
    buf[0x190] = 0x00; buf[0x191] = 0x01;  /* VirtualSize = 0x100 */
    buf[0x194] = 0x00; buf[0x195] = 0x10;  /* VirtualAddress = 0x1000 */
    buf[0x198] = 0x00; buf[0x199] = 0x01;  /* SizeOfRawData = 0x100 */
    buf[0x19C] = 0x00; buf[0x19D] = 0x02;  /* PointerToRawData = 0x200 */
    buf[0x1AC] = 0x20; buf[0x1AD] = 0x00;
    buf[0x1AE] = 0x00; buf[0x1AF] = 0x60;  /* Characteristics = 0x60000020 */

    return 512;
}

static void test_pe_struct_sizes(void)
{
    TEST_ASSERT_EQ(sizeof(pe_dos_header_t), 64, "pe_dos_header_t == 64 bytes");
    TEST_ASSERT_EQ(sizeof(pe_coff_header_t), 20, "pe_coff_header_t == 20 bytes");
    TEST_ASSERT_EQ(sizeof(pe_optional_header64_t), 240, "pe_optional_header64_t == 240 bytes");
    TEST_ASSERT_EQ(sizeof(pe_section_header_t), 40, "pe_section_header_t == 40 bytes");
    TEST_ASSERT_EQ(sizeof(pe_data_directory_t), 8, "pe_data_directory_t == 8 bytes");
}

static void test_pe_constants(void)
{
    TEST_ASSERT_EQ(PE_DOS_MAGIC, 0x5A4D, "PE_DOS_MAGIC == 'MZ'");
    TEST_ASSERT_EQ(PE_SIGNATURE, 0x00004550, "PE_SIGNATURE == 'PE\\0\\0'");
    TEST_ASSERT_EQ(PE_SIGNATURE_SIZE, 4, "PE_SIGNATURE_SIZE == 4");
    TEST_ASSERT_EQ(PE_MACHINE_AMD64, 0x8664, "PE_MACHINE_AMD64 == 0x8664");
    TEST_ASSERT_EQ(PE_MACHINE_I386, 0x014C, "PE_MACHINE_I386 == 0x014C");
    TEST_ASSERT_EQ(PE_OPT_MAGIC_PE32, 0x10B, "PE_OPT_MAGIC_PE32 == 0x10B");
    TEST_ASSERT_EQ(PE_OPT_MAGIC_PE32PLUS, 0x20B, "PE_OPT_MAGIC_PE32PLUS == 0x20B");
    /* Relocation types are wire values from the PE/COFF spec ("Base Relocation Types"): a swapped
     * HIGH/LOW or a wrong HIGHLOW/HIGHADJ would mis-decode every entry the section 5 walk reads. */
    TEST_ASSERT_EQ(IMAGE_REL_BASED_ABSOLUTE, 0, "IMAGE_REL_BASED_ABSOLUTE == 0");
    TEST_ASSERT_EQ(IMAGE_REL_BASED_HIGH, 1, "IMAGE_REL_BASED_HIGH == 1");
    TEST_ASSERT_EQ(IMAGE_REL_BASED_LOW, 2, "IMAGE_REL_BASED_LOW == 2");
    TEST_ASSERT_EQ(IMAGE_REL_BASED_HIGHLOW, 3, "IMAGE_REL_BASED_HIGHLOW == 3");
    TEST_ASSERT_EQ(IMAGE_REL_BASED_HIGHADJ, 4, "IMAGE_REL_BASED_HIGHADJ == 4");
    TEST_ASSERT_EQ(IMAGE_REL_BASED_DIR64, 10, "IMAGE_REL_BASED_DIR64 == 10");
}

static void test_pe_validate_valid(void)
{
    uint8_t buf[512];
    build_minimal_pe32plus(buf);

    pe_validate_result_t r = pe_validate(buf, sizeof(buf));
    TEST_ASSERT_EQ(r.ok, 1, "pe_validate accepts valid PE32+");
    TEST_ASSERT_EQ(r.err, 0, "pe_validate sets err=0 on success");
    TEST_ASSERT_EQ(r.num_sections, 1, "pe_validate sees 1 section");
}

static void test_pe_validate_32bit(void)
{
    uint8_t buf[512];
    build_minimal_pe32plus(buf);

    /* Change Optional Header Magic from 0x20B to 0x10B (PE32) */
    buf[0x98] = 0x0B; buf[0x99] = 0x01;

    pe_validate_result_t r = pe_validate(buf, sizeof(buf));
    TEST_ASSERT_EQ(r.ok, 0, "pe_validate rejects 32-bit PE");
    TEST_ASSERT_EQ(r.err, ENOEXEC, "pe_validate sets ENOEXEC for 32-bit PE");
}

static void test_pe_validate_truncated(void)
{
    uint8_t buf[32];
    uint32_t i;
    for (i = 0; i < sizeof(buf); i++) buf[i] = 0;
    buf[0] = 'M'; buf[1] = 'Z';

    pe_validate_result_t r = pe_validate(buf, sizeof(buf));
    TEST_ASSERT_EQ(r.ok, 0, "pe_validate rejects truncated PE");
    TEST_ASSERT_EQ(r.err, ENOEXEC, "pe_validate sets ENOEXEC for truncated PE");
}

static void test_pe_validate_bad_magic(void)
{
    uint8_t buf[64];
    uint32_t i;
    for (i = 0; i < sizeof(buf); i++) buf[i] = 0;
    buf[0] = 0xDE; buf[1] = 0xAD;

    pe_validate_result_t r = pe_validate(buf, sizeof(buf));
    TEST_ASSERT_EQ(r.ok, 0, "pe_validate rejects non-MZ magic");
    TEST_ASSERT_EQ(r.err, ENOEXEC, "pe_validate sets ENOEXEC for bad magic");
}

static void test_pe_validate_null(void)
{
    pe_validate_result_t r = pe_validate((const uint8_t *)0, 0);
    TEST_ASSERT_EQ(r.ok, 0, "pe_validate rejects NULL data");
    TEST_ASSERT_EQ(r.err, ENOEXEC, "pe_validate sets ENOEXEC for NULL data");
}

/* ---- PE32+ section loader tests ---- */

static void test_pe_load_maps_and_returns_entry(void)
{
    uint8_t buf[1024];
    uint32_t i;
    for (i = 0; i < sizeof(buf); i++) buf[i] = 0;
    build_minimal_pe32plus(buf);

    /* pe_load should validate, map sections, and return entry VA */
    uint64_t entry = pe_load(buf, sizeof(buf));
    /* Entry = ImageBase(0x140000000) + AddressOfEntryPoint(0x1000) */
    TEST_ASSERT_EQ(entry, 0x140001000ULL, "pe_load returns correct entry VA");
    if (entry != 0x140001000ULL)
        return;
    TEST_ASSERT((vmm_query_flags(0x140000000ULL) & VMM_FLAG_PRESENT) != 0, "the header page is mapped");
    if (cpu_has(CPU_FEATURE_NX))
        TEST_ASSERT((vmm_query_flags(0x140000000ULL) & VMM_FLAG_NX) != 0,
                    "the header page is never executable");

    /* Each case owns its image: a loaded image owns heap state (its demand-zero
     * run table), so leaving it for the next case reads as a leak here. */
    pe_unload(0x140000000ULL);
}

/* An IAT entry that straddles a page boundary is written through each page's
 * own frame: two frames that are not neighbours receive one half each. An
 * aligned entry goes to one frame. */
static void test_pe_iat_write_straddle(void)
{
    const uintptr_t va = 0x140430000ULL;
    uintptr_t f0 = pmm_alloc_frame(), gap = pmm_alloc_frame(), f1 = pmm_alloc_frame();
    int oom = 0;
    uint32_t i;

    TEST_ASSERT(f0 && gap && f1, "three frames");
    if (!f0 || !gap || !f1)
        goto out_frames;
    TEST_ASSERT_EQ(vmm_map_page(va, f0, VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE | VMM_FLAG_NX), 0,
                   "first IAT page mapped");
    TEST_ASSERT_EQ(vmm_map_page(va + VMM_PAGE_SIZE, f1,
                                VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE | VMM_FLAG_NX), 0,
                   "second IAT page mapped to a frame that is not its neighbour");
    {
        uint8_t *p0 = (uint8_t *)mm_phys_to_hhdm(f0), *p1 = (uint8_t *)mm_phys_to_hhdm(f1);
        uint8_t *pg = (uint8_t *)mm_phys_to_hhdm(gap);

        for (i = 0; i < VMM_PAGE_SIZE; i++) { p0[i] = 0; p1[i] = 0; pg[i] = 0; }
        TEST_ASSERT_EQ(pe_test_write_iat(va + VMM_PAGE_SIZE - 3, 0x0807060504030201ULL, &oom), 1,
                       "a straddling entry is written");
        TEST_ASSERT_EQ(p0[VMM_PAGE_SIZE - 3], 0x01, "its first byte ends the first page");
        TEST_ASSERT_EQ(p0[VMM_PAGE_SIZE - 1], 0x03, "and its third");
        TEST_ASSERT_EQ(p1[0], 0x04, "the fourth begins the second page's frame");
        TEST_ASSERT_EQ(p1[4], 0x08, "and the eighth follows it");
        TEST_ASSERT_EQ(pg[0], 0x00, "the frame between them is untouched");
        TEST_ASSERT_EQ(pe_test_write_iat(va + 0x10, 0x1122334455667788ULL, &oom), 1,
                       "an aligned entry is written");
        TEST_ASSERT_EQ(p0[0x10], 0x88, "into its page's frame");
        TEST_ASSERT_EQ(p0[0x17], 0x11, "all eight bytes");
        vmm_unmap_page(va + VMM_PAGE_SIZE, 0);
        p0[VMM_PAGE_SIZE - 3] = 0;
        TEST_ASSERT_EQ(pe_test_write_iat(va + VMM_PAGE_SIZE - 3, 0x0807060504030201ULL, &oom), 0,
                       "a straddling entry whose second page is gone is refused");
        TEST_ASSERT_EQ(p0[VMM_PAGE_SIZE - 3], 0x00, "before its first half is written");
        TEST_ASSERT_EQ(oom, 0, "and not as an allocation failure");
    }
    vmm_unmap_page(va, 0);
    vmm_reclaim_empty_tables(va);
out_frames:
    if (f0) pmm_free_frame(f0);
    if (gap) pmm_free_frame(gap);
    if (f1) pmm_free_frame(f1);
}

static void test_pe_load_registers_module(void)
{
    uint8_t buf[1024];
    uint32_t i;
    for (i = 0; i < sizeof(buf); i++) buf[i] = 0;
    build_minimal_pe32plus(buf);
    uint64_t entry = pe_load(buf, sizeof(buf));
    TEST_ASSERT_EQ(entry, 0x140001000ULL, "pe_load maps the image to register");
    if (entry != 0x140001000ULL)
        return;

    /* After pe_load, exec_find_module_by_pc should find the module */
    loaded_module_t mod;
    int ret = exec_find_module_by_pc(0x140001000ULL, &mod);
    TEST_ASSERT_EQ(ret, 0, "pe_load registered module in crash registry");
    TEST_ASSERT_EQ(mod.base_address, 0x140000000ULL, "PE module base correct");
    TEST_ASSERT_EQ(mod.format, (uint64_t)EXEC_FMT_PE, "PE module format correct");
    TEST_ASSERT_EQ(mod.size_of_image, 0x2000ULL, "PE module covers the image");

    /* Release the test image so 0x140000000 is free for ring-3 PE tests */
    pe_unload(0x140000000ULL);
    TEST_ASSERT_EQ(vmm_query_flags(0x140000000ULL) & VMM_FLAG_PRESENT, 0,
                   "pe_unload unmapped header page");

    /* A SizeOfImage short of its SectionAlignment is rounded up and mapped
     * whole, so the module the image registers spans the same pages: a PC in
     * the mapped tail belongs to the image, not to no module. */
    buf[0xD0] = 0x00; buf[0xD1] = 0x18;      /* SizeOfImage = 0x1800 */
    entry = pe_load(buf, sizeof(buf));
    TEST_ASSERT_EQ(entry, 0x140001000ULL, "an unaligned SizeOfImage still loads");
    if (entry != 0x140001000ULL)
        return;
    ret = exec_find_module_by_pc(0x140001900ULL, &mod);
    TEST_ASSERT_EQ(ret, 0, "a PC in the mapped tail finds the module");
    TEST_ASSERT_EQ(mod.size_of_image, 0x2000ULL, "the module spans the mapped extent");
    pe_unload(0x140000000ULL);
}

static void pe_test_set_base(uint8_t *buf, uint64_t base);

static void test_pe_validate_odd_lfanew(void)
{
    /* Build a valid PE32+ image whose e_lfanew is odd (0x81) so every header
     * past DOS sits at a misaligned byte offset. */
    uint8_t base_img[1024];
    uint8_t odd_img[1025];
    uint32_t i;
    pe_validate_result_t r;
    pe_image_layout_t lay;

    for (i = 0; i < sizeof(base_img); i++) base_img[i] = 0;
    for (i = 0; i < sizeof(odd_img); i++) odd_img[i] = 0;
    build_minimal_pe32plus(base_img);

    /* Copy DOS header [0..0x3F], bump e_lfanew from 0x80 to 0x81, and shift
     * PE signature + COFF + Optional + Section headers right by 1 byte. */
    for (i = 0; i < 64; i++) odd_img[i] = base_img[i];
    odd_img[0x3C] = 0x81;
    for (i = 0x80; i < 0x1B0; i++) odd_img[i + 1] = base_img[i];
    /* Keep SizeOfHeaders >= 0x1B1 (0x200 already covers 0x1B1). */

    r = pe_validate(odd_img, sizeof(odd_img));
    TEST_ASSERT_EQ(r.ok, 1, "pe_validate accepts odd e_lfanew=0x81");
    TEST_ASSERT_EQ(r.pe_err, PE_OK, "pe_validate sets PE_OK for odd e_lfanew");
    TEST_ASSERT_EQ((uintptr_t)(r.coff - odd_img), 0x85U, "coff byte view at odd offset 0x85");
    TEST_ASSERT_EQ(pe_preflight(odd_img, sizeof(odd_img), &r, &lay), 0,
                   "pe_preflight accepts odd e_lfanew=0x81");
    TEST_ASSERT_EQ(lay.image_base, 0x140000000ULL, "odd e_lfanew ImageBase decoded");
}

static void test_pe_load_ex_errors_and_strerror(void)
{
    exec_ticket_t ticket;
    uint8_t buf[1024];
    uint32_t i;
    uint64_t entry = 0xDEADULL;

    TEST_ASSERT(pe_strerror(PE_OK)[0] != '\0', "pe_strerror(PE_OK) non-empty");
    TEST_ASSERT(pe_strerror(PE_ERR_BAD_DOS)[0] != '\0', "pe_strerror(BAD_DOS) non-empty");
    TEST_ASSERT(pe_strerror(PE_ERR_ALLOC)[0] != '\0', "pe_strerror(ALLOC) non-empty");

    for (i = 0; i < sizeof(buf); i++) buf[i] = 0;
    TEST_KLOG_EXPECT("pe", pe_strerror(PE_ERR_BAD_DOS));
    TEST_ASSERT_EQ(pe_load_ex(buf, sizeof(buf), &entry), PE_ERR_BAD_DOS,
                   "pe_load_ex returns PE_ERR_BAD_DOS on bad MZ");
    TEST_ASSERT_EQ(entry, 0, "entry_va_out zeroed on failure");

    build_minimal_pe32plus(buf);
    buf[0x80] = 'X';
    TEST_KLOG_EXPECT("pe", pe_strerror(PE_ERR_BAD_SIG));
    TEST_ASSERT_EQ(pe_load_ex(buf, sizeof(buf), &entry), PE_ERR_BAD_SIG,
                   "pe_load_ex returns PE_ERR_BAD_SIG on bad PE sig");

    build_minimal_pe32plus(buf);
    buf[0x84] = 0x4C; buf[0x85] = 0x01; /* i386 */
    TEST_KLOG_EXPECT("pe", pe_strerror(PE_ERR_NOT_AMD64));
    TEST_ASSERT_EQ(pe_load_ex(buf, sizeof(buf), &entry), PE_ERR_NOT_AMD64,
                   "pe_load_ex returns PE_ERR_NOT_AMD64 on i386");

    build_minimal_pe32plus(buf);
    buf[0x98] = 0x0B; buf[0x99] = 0x01; /* PE32 */
    TEST_KLOG_EXPECT("pe", pe_strerror(PE_ERR_NOT_PE32PLUS));
    TEST_ASSERT_EQ(pe_load_ex(buf, sizeof(buf), &entry), PE_ERR_NOT_PE32PLUS,
                   "pe_load_ex returns PE_ERR_NOT_PE32PLUS on PE32");

    /* Process launch takes a program only: a DLL, or an image the linker
     * left without EXECUTABLE_IMAGE, is refused before anything is mapped. */
    build_minimal_pe32plus(buf);
    buf[0x97] = 0x20;                   /* Characteristics |= DLL */
    TEST_KLOG_EXPECT("pe", pe_strerror(PE_ERR_NOT_EXE));
    TEST_ASSERT_EQ(pe_load_ex(buf, sizeof(buf), &entry), PE_ERR_NOT_EXE,
                   "pe_load_ex refuses a DLL as a process image");
    TEST_ASSERT_EQ(entry, 0, "and returns no entry point");
    build_minimal_pe32plus(buf);
    buf[0x96] = 0x20;                   /* LARGE_ADDRESS_AWARE without EXECUTABLE_IMAGE */
    TEST_ASSERT_EQ(pe_load_ex(buf, sizeof(buf), &entry), PE_ERR_NOT_EXE,
                   "pe_load_ex refuses an image without EXECUTABLE_IMAGE");
    build_minimal_pe32plus(buf);
    buf[0x97] = 0x20;                   /* a resource-only DLL: no entry point */
    buf[0xA8] = 0x00; buf[0xA9] = 0x00;
    TEST_ASSERT_EQ(pe_load_ex(buf, sizeof(buf), &entry), PE_ERR_NOT_EXE,
                   "a zero-entry DLL is refused as a DLL, not as a bad layout");
    build_minimal_pe32plus(buf);
    buf[0xDC] = 0x01;                   /* Subsystem = NATIVE: still a program */
    TEST_ASSERT_EQ(pe_admit(buf, sizeof(buf)), 0, "an ordinary native program is admitted");
    buf[0x97] = 0x10;                   /* the same image marked IMAGE_FILE_SYSTEM */
    TEST_ASSERT_EQ(pe_load_ex(buf, sizeof(buf), &entry), PE_ERR_NOT_EXE,
                   "a system-file image (a driver) is not a process image");
    build_minimal_pe32plus(buf);
    buf[0xDC] = 0x0A;                   /* Subsystem = EFI_APPLICATION */
    TEST_ASSERT_EQ(pe_load_ex(buf, sizeof(buf), &entry), PE_ERR_NOT_EXE,
                   "an EFI application is not a process image");

    /* The exec admit check judges the same from the bytes alone, so exec can
     * refuse before it replaces the caller's image. */
    build_minimal_pe32plus(buf);
    TEST_ASSERT_EQ(pe_admit(buf, sizeof(buf)), 0, "a console program is admitted");
    TEST_ASSERT_EQ(exec_reserve(buf, sizeof(buf), &ticket, (int *)0), 0, "and exec admits it");
    exec_release(&ticket);
    buf[0xDC] = 0x02;                   /* Subsystem = WINDOWS_GUI */
    TEST_ASSERT_EQ(pe_admit(buf, sizeof(buf)), 0, "a GUI program is admitted");
    buf[0x97] = 0x20;                   /* DLL */
    {
        int aerr = 0;
        TEST_ASSERT_EQ(exec_reserve(buf, sizeof(buf), &ticket, &aerr), -1, "a DLL is refused");
        TEST_ASSERT_EQ(aerr, ENOEXEC, "with ENOEXEC");
    }
    for (i = 0; i < 16; i++) buf[i] = 'x';
    TEST_ASSERT_EQ(exec_reserve(buf, 16, &ticket, (int *)0), -1, "and a file no format matches");

    /* Invalid SectionAlignment -> PE_ERR_BAD_LAYOUT */
    build_minimal_pe32plus(buf);
    buf[0xB8] = 0x00; buf[0xB9] = 0x08; /* SectionAlignment = 0x800 (< 4096) */
    TEST_KLOG_EXPECT("pe", "SectionAlignment");
    TEST_KLOG_EXPECT("pe", pe_strerror(PE_ERR_BAD_LAYOUT));
    TEST_ASSERT_EQ(pe_load_ex(buf, sizeof(buf), &entry), PE_ERR_BAD_LAYOUT,
                   "pe_load_ex returns PE_ERR_BAD_LAYOUT on bad alignment");

    /* ImageBase + SizeOfImage crossing PE_MAX_IMAGE_END -> PE_ERR_ALLOC */
    build_minimal_pe32plus(buf);
    pe_test_set_base(buf, (uint64_t)PE_MAX_IMAGE_END - 0x10000ULL);
    buf[0xD0] = 0x00; buf[0xD1] = 0x00; buf[0xD2] = 0x02; /* SizeOfImage = 0x20000 */
    TEST_KLOG_EXPECT("pe", "runs past the user address space");
    TEST_KLOG_EXPECT("pe", "address-space limit failed (image refused before mapping)");
    TEST_ASSERT_EQ(pe_load_ex(buf, sizeof(buf), &entry), PE_ERR_ALLOC,
                   "pe_load_ex returns PE_ERR_ALLOC when crossing user ceiling");
}

/* A section whose raw data starts near 4 GiB: its second page's bytes are
 * at file offset 0x100000FFF, not at the 32-bit alias 0xFFF. */
static void test_pe_section_copy_past_4g(void)
{
    uint64_t off = 0;
    uint32_t n = pe_section_page_copy(0xFFFFFFFFu, 0x3000u, 0x1000u,
                                      0x200000000ULL, &off);

    TEST_ASSERT_EQ(off, 0x100000FFFULL, "file offset kept in 64 bits past 4 GiB");
    TEST_ASSERT_EQ(n, 0x1000u, "a whole page is copied from the high offset");
    n = pe_section_page_copy(0xFFFFF000u, 0x3000u, 0x2000u, 0x100001800ULL, &off);
    TEST_ASSERT_EQ(n, 0x800u, "the copy stops at the end of the file");
    n = pe_section_page_copy(0x200u, 0xFFFFFFF0u, 0xFFFFF000u, 0x200000000ULL, &off);
    TEST_ASSERT_EQ(n, 0xFF0u, "the raw-size bound does not wrap near 4 GiB");
    n = pe_section_page_copy(0x200u, 0x1000u, 0x1000u, 0x10000u, &off);
    TEST_ASSERT_EQ(n, 0u, "past the raw size is zero fill");
}

static void test_pe_load_bss_and_demand_zero(void)
{
    uint8_t buf[1024];
    uint32_t i;
    uint64_t base = 0x140100000ULL;
    uint64_t entry = 0;
    uint32_t load_allocs = 0;

    for (i = 0; i < sizeof(buf); i++) buf[i] = 0;
    build_minimal_pe32plus(buf);
    pe_test_set_base(buf, base);

    /* 2 sections: .text (RVA 0x1000, VSize 0x1000, RawSize 0x200 at 0x200)
     *           + .bss  (RVA 0x2000, VSize 0x10000 = 16 zero-fill pages, RawSize 0)
     * Total SizeOfImage = 0x12000 (18 pages: 2 file-backed + 16 demand-zero). */
    buf[0x86] = 2;  /* NumberOfSections = 2 */
    buf[0xD0] = 0x00; buf[0xD1] = 0x20; buf[0xD2] = 0x01; /* SizeOfImage = 0x12000 */

    /* Section 1 (.bss) at offset 0x188 + 40 = 0x1B0 */
    buf[0x1B0] = '.'; buf[0x1B1] = 'b'; buf[0x1B2] = 's'; buf[0x1B3] = 's';
    buf[0x1B8] = 0x00; buf[0x1B9] = 0x00; buf[0x1BA] = 0x01; /* VirtualSize = 0x10000 */
    buf[0x1BC] = 0x00; buf[0x1BD] = 0x20; /* VirtualAddress = 0x2000 */
    /* SizeOfRawData = 0, PointerToRawData = 0 (BSS-only section) */
    buf[0x1D4] = 0x80; buf[0x1D5] = 0x00; buf[0x1D6] = 0x00; buf[0x1D7] = 0xC0; /* RW uninit */

    /* The load's own frames, on a per-task record no other CPU can move. */
    pmm_test_track_begin();
    {
        int rc = pe_load_ex(buf, sizeof(buf), &entry);
        (void)pmm_test_track_end(&load_allocs);
        TEST_ASSERT_EQ(rc, PE_OK,
                       "pe_load_ex loads image with 16-page BSS section");
        if (rc != PE_OK)
            return;
    }
    TEST_ASSERT_EQ(entry, base + 0x1000ULL, "entry VA matches ImageBase + entry RVA");

    /* Only file-backed pages (header + .text = 2 frames) plus at most a few
     * page-table frames should be allocated -- never all 16 BSS pages. */
    TEST_ASSERT(load_allocs < 10, "demand-zero BSS did not eagerly allocate 16 frames");
    for (i = 0; i < 16u; i++)
        TEST_ASSERT_EQ(vmm_query_flags((uintptr_t)(base + 0x2000ULL + (uint64_t)i * 0x1000ULL)) &
                           VMM_FLAG_PRESENT, 0,
                       "every BSS page is non-present before first touch");

    /* BSS pages must be unmapped before first touch */
    TEST_ASSERT_EQ(vmm_query_flags((uintptr_t)(base + 0x2000ULL)) & VMM_FLAG_PRESENT, 0,
                   "BSS page 0 not present before first touch");
    TEST_ASSERT_EQ(vmm_query_flags((uintptr_t)(base + 0x11000ULL)) & VMM_FLAG_PRESENT, 0,
                   "BSS page 15 not present before first touch");

    /* First touch of BSS page 0 via fault-recoverable copy_from_user/copy_to_user */
    {
        uint8_t byte = 0xFF;
        uint8_t write_val = 0x5A;
        const void *bss0 = (const void *)(uintptr_t)(base + 0x2000ULL);
        void *bss0_rw = (void *)(uintptr_t)(base + 0x2000ULL);
        TEST_ASSERT_EQ(copy_from_user(&byte, bss0, 1), 0,
                       "fault-recoverable read of BSS page 0 succeeds");
        TEST_ASSERT_EQ(byte, 0, "demand-zero BSS page 0 reads zero on first touch");
        TEST_ASSERT_EQ(copy_to_user(bss0_rw, &write_val, 1), 0,
                       "fault-recoverable write to BSS page 0 succeeds");
        TEST_ASSERT_EQ(copy_from_user(&byte, bss0, 1), 0,
                       "fault-recoverable re-read of BSS page 0 succeeds");
        TEST_ASSERT_EQ(byte, 0x5A, "demand-zero BSS page 0 is writable");
        TEST_ASSERT((vmm_query_flags((uintptr_t)(base + 0x2000ULL)) & VMM_FLAG_PRESENT) != 0,
                    "BSS page 0 is present after first touch");
        TEST_ASSERT_EQ(vmm_query_flags((uintptr_t)(base + 0x11000ULL)) & VMM_FLAG_PRESENT, 0,
                       "untouched BSS page 15 remains unmapped");
    }

    /* Inject PMM allocation failure on first touch of BSS page 1 (runs before
     * s_pe_lock is acquired, at PASSIVE_LEVEL): must recover cleanly. */
    {
        uint8_t byte = 0xFF;
        const void *bss1 = (const void *)(uintptr_t)(base + 0x3000ULL);
        uint64_t trig_before = pmm_alloc_fail_injections_triggered();
        pmm_alloc_fail_countdown_set(1);
        TEST_ASSERT(copy_from_user(&byte, bss1, 1) != 0,
                    "BSS first-touch backing failure recovers cleanly via uaccess");
        pmm_alloc_fail_countdown_clear();
        TEST_ASSERT(pmm_alloc_fail_injections_triggered() > trig_before,
                    "PMM failure injector fired during BSS first touch");
        TEST_ASSERT_EQ(vmm_query_flags((uintptr_t)(base + 0x3000ULL)) & VMM_FLAG_PRESENT, 0,
                       "failed BSS page 1 remains unmapped");
        TEST_ASSERT_EQ(copy_from_user(&byte, bss1, 1), 0,
                       "subsequent touch of BSS page 1 succeeds after failure cleared");
        TEST_ASSERT_EQ(byte, 0, "BSS page 1 reads zero after recovery");
    }

    pe_unload(base);
    {
        loaded_module_t mod;
        TEST_ASSERT(exec_find_module_by_pc(base + 0x1000ULL, &mod) != 0,
                    "pe_unload unregistered module from exec registry");
    }
}

static void test_pe_load_rollback_on_map_fail(void)
{
    uint8_t buf[1024];
    uint32_t i;
    uint64_t base1 = 0x1C0000000ULL; /* cold 7 GiB PDPT/PD/PT path */
    uint64_t base2 = 0x1E0000000ULL; /* second cold distinct base */
    uint64_t entry = 0;
    uint32_t taken = 0;

    for (i = 0; i < sizeof(buf); i++) buf[i] = 0;
    build_minimal_pe32plus(buf);
    pe_test_set_base(buf, base1);

    /* Every frame check below is judged by this task's own allocations and
     * releases (pmm_test_track_*), intermediate page tables included, never by
     * the machine-wide free count another CPU moves. */

    /* Cold-path map failure: fail the 2nd vmm_map_page() call (.text after
     * header mapped) and assert exact PMM frame restoration including all
     * newly allocated intermediate page tables (PT/PD/PDPT). */
    /* One record: the error string and the failing step together. */
    TEST_KLOG_EXPECT("pe", "address-space limit failed (cannot map");
    pmm_test_track_begin();
    vmm_map_fail_countdown_set(2);
    TEST_ASSERT_EQ(pe_load_ex(buf, sizeof(buf), &entry), PE_ERR_ALLOC,
                   "pe_load_ex returns PE_ERR_ALLOC on cold vmm_map_page failure");
    vmm_map_fail_countdown_clear();
    TEST_ASSERT_EQ(pmm_test_track_end(&taken), 1,
                   "cold rollback reclaimed both data and intermediate PT/PD frames");
    TEST_ASSERT(taken >= 1u, "the failed load took at least the header frame");

    TEST_ASSERT_EQ(vmm_query_flags((uintptr_t)base1) & VMM_FLAG_PRESENT, 0,
                   "rollback unmapped header page after map failure");

    /* Confirm reservation slot was released.
     * Gate cleanup on retry_rc == PE_OK so a failed retry never unloads an
     * image owned by another fixture. */
    {
        int retry_rc;

        pmm_test_track_begin();
        retry_rc = pe_load_ex(buf, sizeof(buf), &entry);
        TEST_ASSERT_EQ(retry_rc, PE_OK,
                       "retry load at same cold base succeeds after rollback");
        if (retry_rc == PE_OK) {
            pe_unload(base1);
        }
        TEST_ASSERT_EQ(pmm_test_track_end(&taken), 1,
                       "pe_unload gave back every frame the retry load took");
    }

    /* Second cold base: fail import validation after mapping all sections */
    pe_test_set_base(buf, base2);
    buf[0x110] = 0xF0; buf[0x111] = 0x1F; /* PE_DIR_IMPORT RVA = 0x1FF0 (truncated) */
    buf[0x114] = 40;                      /* Size = 40 -> runs past SizeOfImage */
    TEST_KLOG_EXPECT("pe", "import resolution failed (while resolving imports)");
    pmm_test_track_begin();
    TEST_ASSERT_EQ(pe_load_ex(buf, sizeof(buf), &entry), PE_ERR_IMPORTS,
                   "cold base import failure returns PE_ERR_IMPORTS");
    TEST_ASSERT_EQ(pmm_test_track_end(&taken), 1,
                   "cold import-failure rollback reclaimed all data and PT/PD frames");
    TEST_ASSERT(taken >= 2u, "the import failure came after mapping the sections");
}

static void test_pe_demand_zero_protection_denied(void)
{
    uint8_t buf[1024];
    uint32_t i;
    uint64_t base = 0x140400000ULL;
    uint64_t entry = 0;
    uint8_t val = 0x77;

    for (i = 0; i < sizeof(buf); i++) buf[i] = 0;
    build_minimal_pe32plus(buf);
    pe_test_set_base(buf, base);
    buf[0x86] = 2; /* NumberOfSections = 2 */
    buf[0xD0] = 0x00; buf[0xD1] = 0x30; /* SizeOfImage = 0x3000 */

    /* Section 1 (.rodata) at 0x1B0: RVA 0x2000, VirtualSize 0x1000, RawSize 0,
     * Characteristics = PE_SCN_MEM_READ only (read-only + NX deferred page). */
    buf[0x1B0] = '.'; buf[0x1B1] = 'r'; buf[0x1B2] = 'o';
    buf[0x1B8] = 0x00; buf[0x1B9] = 0x10;
    buf[0x1BC] = 0x00; buf[0x1BD] = 0x20;
    buf[0x1D4] = 0x40; buf[0x1D5] = 0x00; buf[0x1D6] = 0x00; buf[0x1D7] = 0x40;

    {
        int rc = pe_load_ex(buf, sizeof(buf), &entry);
        TEST_ASSERT_EQ(rc, PE_OK, "load image with RO+NX deferred section");
        if (rc != PE_OK)
            return;
    }

    /* Ring-3 write to RO deferred page and fetch on NX deferred page must both
     * return PE_DZ_FAULT_DENIED (distinct from 0) and leave page unmapped. */
    TEST_ASSERT_EQ(pe_handle_demand_zero_fault((uintptr_t)(base + 0x2000ULL),
                                               0x2ULL | 0x4ULL),
                   PE_DZ_FAULT_DENIED,
                   "ring-3 write to RO deferred page returns PE_DZ_FAULT_DENIED");
    TEST_ASSERT_EQ(pe_handle_demand_zero_fault((uintptr_t)(base + 0x2000ULL),
                                               0x10ULL | 0x4ULL),
                   PE_DZ_FAULT_DENIED,
                   "ring-3 fetch on NX deferred page returns PE_DZ_FAULT_DENIED");
    TEST_ASSERT_EQ(vmm_query_flags((uintptr_t)(base + 0x2000ULL)) & VMM_FLAG_PRESENT, 0,
                   "denied protection faults left deferred page unmapped");

    /* Supervisor uaccess write to RO deferred page must recover cleanly */
    TEST_ASSERT(copy_to_user((void *)(uintptr_t)(base + 0x2000ULL), &val, 1) != 0,
                "copy_to_user to RO deferred page fails cleanly without panic");
    TEST_ASSERT_EQ(vmm_query_flags((uintptr_t)(base + 0x2000ULL)) & VMM_FLAG_PRESENT, 0,
                   "failed copy_to_user left RO deferred page unmapped");

    /* Legal read backs the RO page; subsequent present-bit write must STILL
     * return PE_DZ_FAULT_DENIED (never falling through to panic_screen). */
    {
        uint8_t rbyte = 0xFF;
        TEST_ASSERT_EQ(copy_from_user(&rbyte, (const void *)(uintptr_t)(base + 0x2000ULL), 1), 0,
                       "legal read of RO deferred page succeeds");
        TEST_ASSERT_EQ(rbyte, 0, "RO deferred page reads zero after legal read");
        TEST_ASSERT((vmm_query_flags((uintptr_t)(base + 0x2000ULL)) & VMM_FLAG_PRESENT) != 0,
                    "RO deferred page is present after legal read");
        TEST_ASSERT_EQ(pe_handle_demand_zero_fault((uintptr_t)(base + 0x2000ULL),
                                                   0x1ULL | 0x2ULL | 0x4ULL),
                       PE_DZ_FAULT_DENIED,
                       "present-bit ring-3 write to RO page still returns PE_DZ_FAULT_DENIED");
        TEST_ASSERT(copy_to_user((void *)(uintptr_t)(base + 0x2000ULL), &val, 1) != 0,
                    "copy_to_user to present RO page recovers cleanly without panic");
    }

    pe_unload(base);

    /* Writable BSS page backed then tightened to RO via vmm_protect() must
     * STILL classify a ring-3 write as PE_DZ_FAULT_DENIED using live PTEs. */
    buf[0x1D7] = 0xC0; /* Characteristics = RW (PE_SCN_MEM_READ | PE_SCN_MEM_WRITE) */
    {
        int rc = pe_load_ex(buf, sizeof(buf), &entry);
        TEST_ASSERT_EQ(rc, PE_OK, "load image with RW deferred BSS for tighten test");
        if (rc == PE_OK) {
            uintptr_t bss_va = (uintptr_t)(base + 0x2000ULL);
            uint8_t rbyte = 0xFF;
            /* A cold BSS page sharing a PT with eager pages has no leaf, so
             * its first touch zero-fills instead of returning DENIED. Also
             * verify protecting the PE header PAGE_NOACCESS leaves header
             * reads denied while the owner can still first-touch cold BSS. */
            TEST_ASSERT_EQ(vmm_query_pte_raw(bss_va), 0ULL,
                           "an untouched cold BSS page has no leaf");
            TEST_ASSERT_EQ(vmm_protect((uintptr_t)base, 0), 0,
                           "protect PE header PAGE_NOACCESS");
            TEST_ASSERT_EQ(pe_handle_demand_zero_fault((uintptr_t)base, 0x4ULL),
                           PE_DZ_FAULT_DENIED,
                           "PAGE_NOACCESS PE header read returns DENIED");
            TEST_ASSERT_EQ(copy_from_user(&rbyte, (const void *)bss_va, 1), 0,
                           "back RW deferred BSS page with PAGE_NOACCESS header");
            TEST_ASSERT_EQ(rbyte, 0, "first touch zero-filled");
            TEST_ASSERT_EQ(vmm_protect((uintptr_t)base,
                                       VMM_FLAG_PRESENT | VMM_FLAG_USER | VMM_FLAG_NX),
                           0, "restore RO PE header after cold BSS touch");
            TEST_ASSERT_EQ(vmm_protect(bss_va,
                                       VMM_FLAG_PRESENT | VMM_FLAG_USER | VMM_FLAG_NX),
                           0, "tighten backed BSS page to RO+NX");
            TEST_ASSERT_EQ(pe_handle_demand_zero_fault(bss_va,
                                                       0x1ULL | 0x2ULL | 0x4ULL),
                           PE_DZ_FAULT_DENIED,
                           "write to tightened-RO BSS page returns PE_DZ_FAULT_DENIED");
            TEST_ASSERT(copy_to_user((void *)bss_va, &val, 1) != 0,
                        "copy_to_user to tightened-RO BSS page recovers cleanly");

            /* PAGE_NOACCESS (flags=0, Present=0 with preserved backing frame):
             * must deny reads, never re-zero, and preserve contents on restore. */
            TEST_ASSERT_EQ(vmm_protect(bss_va,
                                       VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE |
                                       VMM_FLAG_USER | VMM_FLAG_NX),
                           0, "restore RW on backed BSS page");
            {
                uint8_t mark = 0x42;
                TEST_ASSERT_EQ(copy_to_user((void *)bss_va, &mark, 1), 0,
                               "write 0x42 to restored RW BSS page");
                /* Stale present-bit ring-3 write fault on now-writable page
                 * must retry (PE_DZ_FAULT_HANDLED) rather than panicking,
                 * while PF_EC_PROTKEY (bit 5 / PKRU) must NOT retry. */
                TEST_ASSERT_EQ(pe_handle_demand_zero_fault(bss_va,
                                                           0x1ULL | 0x2ULL | 0x4ULL),
                               PE_DZ_FAULT_HANDLED,
                               "present write fault on now-writable BSS retries");
                TEST_ASSERT_EQ(pe_handle_demand_zero_fault(bss_va,
                                                           0x1ULL | 0x4ULL | 0x20ULL),
                               PE_DZ_FAULT_DENIED,
                               "PF_EC_PROTKEY fault denies cleanly without retry or panic");
                TEST_ASSERT_EQ(pe_handle_demand_zero_fault(bss_va,
                                                           0x1ULL | 0x4ULL | 0x40ULL),
                               PE_DZ_FAULT_DENIED,
                               "PF_EC_SHADOW_STACK fault denies cleanly without retry or panic");
                TEST_ASSERT_EQ(vmm_protect(bss_va, 0), 0,
                               "apply PAGE_NOACCESS (flags=0) to backed BSS page");
                TEST_ASSERT_EQ(pe_handle_demand_zero_fault(bss_va, 0x4ULL),
                               PE_DZ_FAULT_DENIED,
                               "read on PAGE_NOACCESS backed BSS returns PE_DZ_FAULT_DENIED");
                TEST_ASSERT(copy_from_user(&rbyte, (const void *)bss_va, 1) != 0,
                            "copy_from_user on PAGE_NOACCESS BSS fails cleanly");
                TEST_ASSERT_EQ(vmm_protect(bss_va,
                                           VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE |
                                           VMM_FLAG_USER | VMM_FLAG_NX),
                               0, "restore RW after PAGE_NOACCESS");
                rbyte = 0;
                TEST_ASSERT_EQ(copy_from_user(&rbyte, (const void *)bss_va, 1), 0,
                               "read back BSS page after restoring from PAGE_NOACCESS");
                TEST_ASSERT_EQ(rbyte, 0x42,
                               "PAGE_NOACCESS preserved original BSS backing frame contents");
            }
            /* Verify ring-3 write to an eagerly-mapped RO header/section page
             * inside the loaded image also classifies as PE_DZ_FAULT_DENIED
             * (process-local containment, never kernel panic_screen). */
            TEST_ASSERT_EQ(pe_handle_demand_zero_fault((uintptr_t)base,
                                                       0x1ULL | 0x2ULL | 0x4ULL),
                           PE_DZ_FAULT_DENIED,
                           "ring-3 write to eager RO PE header page returns DENIED");
            pe_unload(base);
        }
    }

    /* Verify a PE section with Characteristics = 0 (no READ/WRITE/EXECUTE)
     * denies reads on both its eager file-backed page (base + 0x2000) and its
     * deferred zero-fill tail (base + 0x3000) without allocating any frame on
     * the denied cold read. */
    buf[0xD1]  = 0x40; /* SizeOfImage = 0x4000 */
    buf[0x1B9] = 0x20; /* Section 1 VirtualSize = 0x2000 */
    buf[0x1C0] = 0x00; buf[0x1C1] = 0x02; /* SizeOfRawData = 0x200 */
    buf[0x1C4] = 0x00; buf[0x1C5] = 0x02; /* PointerToRawData = 0x200 */
    buf[0x1D4] = 0x00; buf[0x1D7] = 0x00; /* Characteristics = 0 (PAGE_NOACCESS) */
    {
        int rc = pe_load_ex(buf, sizeof(buf), &entry);
        TEST_ASSERT_EQ(rc, PE_OK, "load image with PAGE_NOACCESS section");
        if (rc == PE_OK) {
            uintptr_t eager_va = (uintptr_t)(base + 0x2000ULL);
            uintptr_t tail_va  = (uintptr_t)(base + 0x3000ULL);
            uint32_t denied_allocs = 0;

            /* Per-task record: another CPU's allocations cannot move it. */
            pmm_test_track_begin();
            TEST_ASSERT((vmm_query_pte_raw(eager_va) & VMM_FLAG_PRESENT) == 0 &&
                        vmm_query_pte_raw(eager_va) != 0,
                        "no-access eager page installed non-present with backing frame");
            TEST_ASSERT_EQ(pe_handle_demand_zero_fault(eager_va, 0x4ULL),
                           PE_DZ_FAULT_DENIED,
                           "no-access section eager page read returns DENIED");
            TEST_ASSERT_EQ(pe_handle_demand_zero_fault(tail_va, 0x4ULL),
                           PE_DZ_FAULT_DENIED,
                           "no-access section deferred tail read returns DENIED");
            TEST_ASSERT_EQ(vmm_query_pte_raw(tail_va), 0ULL,
                           "denied cold no-access read left PTE untouched");
            (void)pmm_test_track_end(&denied_allocs);
            TEST_ASSERT_EQ(denied_allocs, 0u,
                           "denied cold no-access read consumed zero frames");
            pe_unload(base);
        }
    }

    /* Verify vmm_protect() rejects swap-encoded PTEs for both even (0) and
     * odd (1) swap slots without corrupting their raw entries. */
    {
        uintptr_t sw_va = 0x140420000ULL;
        uintptr_t sw_frame = pmm_alloc_frame();
        if (sw_frame) {
            if (vmm_map_page(sw_va, sw_frame,
                             VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE | VMM_FLAG_NX) == 0) {
                uint64_t enc0 = (1ULL << 1) | (0ULL << 9);
                uint64_t enc1 = (1ULL << 1) | (1ULL << 9);
                TEST_ASSERT_EQ(vmm_cas_active_pte(sw_va, enc0, sw_frame), 0,
                               "encoded swap slot 0 into test PTE");
                TEST_ASSERT(vmm_protect(sw_va, VMM_FLAG_PRESENT | VMM_FLAG_USER) != 0,
                            "vmm_protect rejects even swap slot 0");
                TEST_ASSERT_EQ(vmm_query_pte_raw(sw_va), enc0,
                               "swap slot 0 raw PTE preserved");
                TEST_ASSERT_EQ(vmm_cas_active_pte_exact(sw_va, enc0,
                                                        sw_frame | VMM_KERNEL_RW),
                               0, "restored synthetic swap slot 0 before unmap");
                vmm_unmap_page(sw_va, 0);

                TEST_ASSERT_EQ(vmm_map_page(sw_va, sw_frame,
                                            VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE | VMM_FLAG_NX),
                               0, "remapped swap test page for slot 1");
                TEST_ASSERT_EQ(vmm_cas_active_pte(sw_va, enc1, sw_frame), 0,
                               "encoded swap slot 1 into test PTE");
                TEST_ASSERT(vmm_protect(sw_va, VMM_FLAG_PRESENT | VMM_FLAG_USER) != 0,
                            "vmm_protect rejects odd swap slot 1");
                TEST_ASSERT_EQ(vmm_query_pte_raw(sw_va), enc1,
                               "swap slot 1 raw PTE preserved");
                TEST_ASSERT(vmm_cas_active_pte_exact(sw_va, enc0,
                                                     sw_frame | VMM_KERNEL_RW) != 0,
                            "vmm_cas_active_pte_exact rejects mismatched swap marker");
                TEST_ASSERT_EQ(vmm_cas_active_pte_exact(sw_va, enc1,
                                                        sw_frame | VMM_KERNEL_RW),
                               0, "vmm_cas_active_pte_exact installs on exact swap marker");
                vmm_unmap_page(sw_va, 0);
                TEST_ASSERT(vmm_cas_active_pte_exact(sw_va, enc1,
                                                     sw_frame | VMM_KERNEL_RW) != 0,
                            "vmm_cas_active_pte_exact rejects after unmap cleared marker");
                vmm_reclaim_empty_tables(sw_va);
            }
            pmm_free_frame(sw_frame);
        }
    }
}

static void test_pe_pdata_lazy_and_oom_rollback(void)
{
    uint8_t buf[1024];
    uint32_t i;
    uint64_t base = 0x140500000ULL;
    uintptr_t anchor_va = (uintptr_t)(base + 0x4000ULL);
    uintptr_t anchor_frame = pmm_alloc_frame();
    uint64_t entry = 0;

    TEST_ASSERT(anchor_frame != 0, "allocated PT anchor frame for .pdata test");
    if (!anchor_frame)
        return;
    {
        /* Before the anchor the 2 MiB unit has no PT: admission charges the
         * missing tables once for the three pages sharing it, and the
         * deferred-run check counts them for its two accessible runs and
         * not for an inaccessible one. */
        unsigned int missing = vmm_missing_table_levels((uintptr_t)base);
        uint64_t st[3] = { base + 0x1000ULL, base + 0x2000ULL, base + 0x3000ULL };
        uint64_t en[3] = { base + 0x2000ULL, base + 0x3000ULL, base + 0x4000ULL };
        uint64_t fl[3] = { VMM_FLAG_PRESENT, VMM_FLAG_PRESENT, 0 };

        for (i = 0; i < sizeof(buf); i++) buf[i] = 0;
        build_minimal_pe32plus(buf);
        pe_test_set_base(buf, base);
        buf[0x86] = 2;
        buf[0xD0] = 0x00; buf[0xD1] = 0x30;
        buf[0x1B0] = '.'; buf[0x1B1] = 'p'; buf[0x1B2] = 'd';
        buf[0x1B8] = 0x00; buf[0x1B9] = 0x10;
        buf[0x1BC] = 0x00; buf[0x1BD] = 0x20;
        buf[0x1D4] = 0x40; buf[0x1D5] = 0x00; buf[0x1D6] = 0x00; buf[0x1D7] = 0x40;
        TEST_ASSERT(missing >= 1u, "the unit holds no PT before the anchor");
        TEST_ASSERT_EQ(pe_test_admission_frames(buf, sizeof(buf)), 3u + missing,
                       "admission adds each missing table once for pages sharing it");
        TEST_ASSERT_EQ(pe_test_dz_need(st, en, fl, 3u), 2u + missing,
                       "deferred pages are charged with their missing tables, once");
    }
    /* The final admission decision: a deferred section from RVA 0x2000 to
     * 0x201000 (511 pages) whose last page lies in a 2 MiB unit with no page
     * table, with free frames for the pages but not that table, refuses the
     * load and rolls it back whole (entry zeroed, nothing mapped, every frame
     * given back, the base free for the next load). */
    {
        uint64_t far = base + 0x200000ULL;
        uint32_t taken = 0;
        unsigned int far_missing = vmm_missing_table_levels((uintptr_t)far);
        int rc;

        for (i = 0; i < sizeof(buf); i++) buf[i] = 0;
        build_minimal_pe32plus(buf);
        pe_test_set_base(buf, base);
        buf[0x86] = 2;
        buf[0xD0] = 0x00; buf[0xD1] = 0x10; buf[0xD2] = 0x20;   /* SizeOfImage 0x201000 */
        buf[0x1B0] = '.'; buf[0x1B1] = 'b'; buf[0x1B2] = 's'; buf[0x1B3] = 's';
        buf[0x1B8] = 0x00; buf[0x1B9] = 0xF0; buf[0x1BA] = 0x1F; /* VirtualSize 0x1FF000 */
        buf[0x1BC] = 0x00; buf[0x1BD] = 0x20;                    /* RVA 0x2000 */
        buf[0x1D4] = 0x80; buf[0x1D5] = 0x00; buf[0x1D6] = 0x00; buf[0x1D7] = 0xC0;
        TEST_ASSERT(far_missing >= 1u, "the deferred page's unit holds no PT");
        entry = 0x1234u;
        TEST_KLOG_EXPECT("pe", "demand-zero pages and their tables");
        pmm_test_track_begin();
        /* Enough for the 511 pages, not for the far unit's tables. */
        rc = pe_test_load_final_free(buf, sizeof(buf), &entry, 511u);
        TEST_ASSERT_EQ(rc, PE_ERR_ALLOC, "one table short of the deferred need refuses the load");
        TEST_ASSERT_EQ(entry, 0, "entry_va_out zeroed on the refused admission");
        TEST_ASSERT((vmm_query_flags((uintptr_t)base) & VMM_FLAG_PRESENT) == 0 &&
                    (vmm_query_flags((uintptr_t)(base + 0x1000ULL)) & VMM_FLAG_PRESENT) == 0,
                    "the refused load leaves no eager page mapped");
        TEST_ASSERT_EQ(pmm_test_track_end(&taken), 1, "the refused load gives back every frame");
        /* Exactly the pages and the far PT (the eager pages have created the
         * levels the two units share by then): admitted, at the same base. */
        rc = pe_test_load_final_free(buf, sizeof(buf), &entry, 512u);
        TEST_ASSERT_EQ(rc, PE_OK, "the image loads at its base with exactly enough frames");
        if (rc == PE_OK)
            pe_unload(base);
    }
    if (vmm_map_page(anchor_va, anchor_frame,
                     VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE | VMM_FLAG_NX) != 0) {
        pmm_free_frame(anchor_frame);
        TEST_ASSERT(0, "mapped PT anchor page");
        return;
    }

    for (i = 0; i < sizeof(buf); i++) buf[i] = 0;
    build_minimal_pe32plus(buf);
    pe_test_set_base(buf, base);
    buf[0x86] = 2; /* NumberOfSections = 2 */
    buf[0xD0] = 0x00; buf[0xD1] = 0x30; /* SizeOfImage = 0x3000 */

    /* Section 1 (.pdata) at 0x1B0: RVA 0x2000, VirtualSize 0x1000, RawSize 0
     * (deferred BSS run) referenced by DataDirectory[PE_DIR_EXCEPTION=3]. */
    buf[0x1B0] = '.'; buf[0x1B1] = 'p'; buf[0x1B2] = 'd';
    buf[0x1B8] = 0x00; buf[0x1B9] = 0x10;
    buf[0x1BC] = 0x00; buf[0x1BD] = 0x20;
    buf[0x1D4] = 0x40; buf[0x1D5] = 0x00; buf[0x1D6] = 0x00; buf[0x1D7] = 0x40;

    /* DataDirectory[3] (EXCEPTION) at 0x108 + 3*8 = 0x120: RVA 0x2000, Size 24 */
    buf[0x120] = 0x00; buf[0x121] = 0x20;
    buf[0x124] = 24;

    /* .pdata with no raw data is zero-fill and is NOT backed at load: an
     * all-zero exception directory holds no entries, and the unwinder reads it
     * fault-free (an unbacked page reads as no entry). So with PT anchored the
     * load needs exactly two frames (header, .text): a failure injected on a
     * third allocation is never reached, and the load succeeds. */
    /* With the PT anchored the admission check asks for the three pages the
     * image can take (header, .text, .pdata) and no page table. */
    TEST_ASSERT_EQ(pe_test_admission_frames(buf, sizeof(buf)), 3u,
                   "admission charges no table the anchored PT already provides");
    pmm_test_track_begin();
    pmm_alloc_fail_countdown_set(3);
    {
        uint32_t taken = 0;
        int rc = pe_load_ex(buf, sizeof(buf), &entry);
        pmm_alloc_fail_countdown_clear();
        TEST_ASSERT_EQ(rc, PE_OK, "zero-fill .pdata needs no frame at load (third allocation never made)");
        if (rc == PE_OK) {
            /* Judged by this image's own leaves, not the machine-wide free
             * count another CPU's allocation would move. */
            TEST_ASSERT((vmm_query_flags((uintptr_t)base) & VMM_FLAG_PRESENT) != 0,
                        "the header page is backed");
            TEST_ASSERT((vmm_query_flags((uintptr_t)(base + 0x1000ULL)) & VMM_FLAG_PRESENT) != 0,
                        "the .text page is backed");
            TEST_ASSERT((vmm_query_flags((uintptr_t)(base + 0x2000ULL)) &
                         VMM_FLAG_PRESENT) == 0,
                        "the zero-fill .pdata page stays unbacked after registration");
            /* Verify ring-3 write to an eagerly-mapped RO header/section page
             * inside the loaded image also classifies as PE_DZ_FAULT_DENIED
             * (process-local containment, never kernel panic_screen). */
            TEST_ASSERT_EQ(pe_handle_demand_zero_fault((uintptr_t)base,
                                                       0x1ULL | 0x2ULL | 0x4ULL),
                           PE_DZ_FAULT_DENIED,
                           "ring-3 write to eager RO PE header page returns DENIED");
            pe_unload(base);
            TEST_ASSERT((vmm_query_flags((uintptr_t)base) & VMM_FLAG_PRESENT) == 0 &&
                        (vmm_query_flags((uintptr_t)(base + 0x1000ULL)) & VMM_FLAG_PRESENT) == 0,
                        "unload unmaps the header and .text pages");
            TEST_ASSERT_EQ(pmm_test_track_end(&taken), 1,
                           "unload gives back every frame the load took");
            TEST_ASSERT(taken >= 2u, "the load took the header and .text frames");
        }
    }

    /* A failure on an allocation the load does need (#2, .text) rolls back
     * every frame and zeroes the entry out-parameter. */
    entry = 0x1234u;
    TEST_KLOG_EXPECT("pe", "address-space limit failed (cannot map");
    {
        uint32_t taken = 0;
        int rc;

        /* Judged by the frames this task's load took and gave back, not by
         * the machine-wide free count. */
        pmm_test_track_begin();
        pmm_alloc_fail_countdown_set(2);
        rc = pe_load_ex(buf, sizeof(buf), &entry);
        pmm_alloc_fail_countdown_clear();
        TEST_ASSERT_EQ(pmm_test_track_end(&taken), 1, ".text OOM gives back every frame it took");
        TEST_ASSERT(taken >= 1u, "the load took the header frame before .text failed");
        TEST_ASSERT_EQ(rc, PE_ERR_ALLOC, ".text OOM returns PE_ERR_ALLOC");
        TEST_ASSERT_EQ(entry, 0, "entry_va_out zeroed on OOM");
        TEST_ASSERT((vmm_query_flags((uintptr_t)base) & VMM_FLAG_PRESENT) == 0 &&
                    (vmm_query_flags((uintptr_t)(base + 0x1000ULL)) & VMM_FLAG_PRESENT) == 0,
                    ".text OOM leaves no page of the image mapped");
        /* The reservation was released too: the same image loads again at
         * the same base. */
        rc = pe_load_ex(buf, sizeof(buf), &entry);
        TEST_ASSERT_EQ(rc, PE_OK, "the image loads again at its base after the OOM rollback");
        if (rc == PE_OK)
            pe_unload(base);
    }

    vmm_unmap_page(anchor_va, 1);
    vmm_reclaim_empty_tables(anchor_va);
}

/* exec claims its image record before its commit point, for an address space
 * that does not exist yet: what another process has at the span is no matter,
 * a span no process may have is refused, and the claim is loaded into or given
 * back. */
static void test_pe_exec_reservation(void)
{
    uint8_t buf[1024];
    uint64_t base = 0x140260000ULL;
    uint64_t entry = 0;
    exec_ticket_t t;
    int err = 0;
    uint8_t first;

    memset(buf, 0, sizeof(buf));
    build_minimal_pe32plus(buf);
    pe_test_set_base(buf, base);
    /* Stacks, TEBs, PEB and the shared page: every process has those. */
    pe_test_set_base(buf, KUSD_USER_VA & ~0xFFFFULL);
    TEST_ASSERT_EQ(exec_reserve(buf, sizeof(buf), &t, &err), -1, "a span each process uses is refused");
    TEST_ASSERT(t.fmt == (const exec_format_t *)0, "a refused claim holds nothing");
    pe_test_set_base(buf, base);

    TEST_ASSERT_EQ(pe_load_ex(buf, sizeof(buf), &entry), PE_OK, "an occupant takes the span");
    if (entry == 0)
        return;
    first = *(volatile uint8_t *)(uintptr_t)base;
    TEST_ASSERT_EQ(exec_reserve(buf, sizeof(buf), &t, &err), 0, "which a new program does not mind");
    TEST_ASSERT_EQ(*(volatile uint8_t *)(uintptr_t)base, first, "the occupant is untouched");
    exec_release(&t);
    pe_unload(base);

    TEST_ASSERT_EQ(exec_reserve(buf, sizeof(buf), &t, &err), 0, "a free span is claimed");
    TEST_ASSERT(t.fmt != (const exec_format_t *)0, "the claim is held");
    TEST_ASSERT_EQ(t.admitted, 1, "and it admits the file, so task_exec does not validate it again");
    entry = exec_load_fmt_ticket(buf, sizeof(buf), &t, &err, (const char **)0);
    TEST_ASSERT(entry != 0, "the exec loads into its claim");
    TEST_ASSERT(t.fmt == (const exec_format_t *)0, "and the load consumed it");
    if (entry != 0)
        pe_unload(base);

    /* A file that is not a program is refused by the same one validation,
     * as not a program rather than as busy, and holds nothing. */
    {
        uint8_t dll[1024];
        memset(dll, 0, sizeof(dll));
        build_minimal_pe32plus(dll);
        pe_test_set_base(dll, base);
        dll[0x97] = 0x20;                   /* Characteristics |= DLL */
        err = 0;
        TEST_ASSERT_EQ(exec_reserve(dll, sizeof(dll), &t, &err), -1, "a DLL is refused before exec");
        TEST_ASSERT_EQ(err, ENOEXEC, "as not a program");
        TEST_ASSERT(t.fmt == (const exec_format_t *)0 && !t.admitted, "and holds nothing");
        TEST_ASSERT_EQ(exec_reserve(buf, sizeof(buf), &t, &err), 0, "the span it named is still free");
        exec_release(&t);
    }

    /* A claim handed to a load of an image naming another span is given back,
     * not stranded: the claimed span can be claimed again at once. */
    {
        uint8_t other[1024];
        memset(other, 0, sizeof(other));
        build_minimal_pe32plus(other);
        pe_test_set_base(other, base + 0x100000ULL);
        TEST_KLOG_EXPECT("pe", "reservation does not name");
        TEST_ASSERT_EQ(exec_reserve(buf, sizeof(buf), &t, &err), 0, "span A claimed");
        TEST_ASSERT_EQ(pe_load_reserved(other, sizeof(other), t.token), 0ULL,
                       "a load of span B refuses span A's claim");
        TEST_ASSERT_EQ(exec_reserve(buf, sizeof(buf), &t, &err), 0,
                       "and span A is free again at once");
        exec_release(&t);
    }

    TEST_ASSERT_EQ(exec_reserve(buf, sizeof(buf), &t, &err), 0, "claimed again");
    exec_release(&t);
    exec_release(&t);
    TEST_ASSERT(t.fmt == (const exec_format_t *)0, "a released claim is empty, twice over");
    TEST_ASSERT_EQ(pe_load_ex(buf, sizeof(buf), &entry), PE_OK, "a given-back span loads again");
    if (entry != 0)
        pe_unload(base);
}

/* A program there is no image record for is refused before its address space
 * is made. */
static void test_exec_refused_before_address_space(void)
{
    uint8_t buf[1024];
    exec_ticket_t t[64];
    uint32_t n;

    memset(buf, 0, sizeof(buf));
    build_minimal_pe32plus(buf);
    for (n = 0; n < 64; n++) {
        pe_test_set_base(buf, 0x140260000ULL + n * 0x100000ULL);
        if (exec_reserve(buf, sizeof(buf), &t[n], (int *)0) != 0)
            break;
    }
    TEST_ASSERT(n > 0 && n < 64, "each image record is claimed");
    TEST_ASSERT_EQ(fault_site_arm_set(FI_ALLOC_PMM, FAULT_SITE_EXEC_PRIVATE_FRAMES), 0, "armed");
    TEST_KLOG_EXPECT("sched", "there is no place for the image");
    TEST_ASSERT_EQ(task_exec(buf, sizeof(buf), (struct task_exec_staging *)0), -1, "the exec is refused");
    TEST_ASSERT(fault_site_arm_peek(FI_ALLOC_PMM) != 0, "with no page of a new address space asked for");
    fault_site_arm_clear(FI_ALLOC_PMM);
    while (n-- > 0)
        exec_release(&t[n]);
}

static void test_pe_load_collision_preserves_existing(void)
{
    uint8_t buf[1024];
    uint32_t i;
    uint64_t base = 0x140250000ULL;
    uintptr_t sentinel_va = (uintptr_t)(base + 0x1000ULL);
    uintptr_t sentinel_frame = pmm_alloc_frame();
    uint64_t entry = 0;

    TEST_ASSERT(sentinel_frame != 0, "allocated sentinel frame");
    if (!sentinel_frame) return;

    memset(mm_phys_to_hhdm(sentinel_frame), 0xA5, VMM_PAGE_SIZE);
    if (vmm_map_page(sentinel_va, sentinel_frame,
                     VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE | VMM_FLAG_USER | VMM_FLAG_NX) != 0) {
        pmm_free_frame(sentinel_frame);
        TEST_ASSERT(0, "mapped sentinel page at colliding VA");
        return;
    }

    for (i = 0; i < sizeof(buf); i++) buf[i] = 0;
    build_minimal_pe32plus(buf);
    pe_test_set_base(buf, base);

    TEST_KLOG_EXPECT("pe", "address-space limit failed (VA");
    TEST_ASSERT_EQ(pe_load_ex(buf, sizeof(buf), &entry), PE_ERR_ALLOC,
                   "colliding pe_load_ex returns PE_ERR_ALLOC");
    {
        uintptr_t cur_phys = vmm_get_physical(sentinel_va);
        TEST_ASSERT_EQ(cur_phys, sentinel_frame,
                       "collision rejection preserved existing sentinel translation");
        if (cur_phys != sentinel_frame)
            return;
    }
    TEST_ASSERT_EQ(*(volatile uint8_t *)sentinel_va, 0xA5,
                   "collision rejection preserved sentinel page contents");

    /* Also verify collision rejection against a non-present PAGE_NOACCESS
     * sentinel page (Present=0, phys!=0): load must fail and restoring the
     * sentinel must recover its original 0xA5 bytes. */
    TEST_ASSERT_EQ(vmm_protect(sentinel_va, 0), 0,
                   "protect sentinel page PAGE_NOACCESS");
    TEST_ASSERT_EQ(pe_load_ex(buf, sizeof(buf), &entry), PE_ERR_ALLOC,
                   "pe_load_ex rejects pre-existing PAGE_NOACCESS page");
    TEST_ASSERT_EQ(vmm_protect(sentinel_va,
                               VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE |
                               VMM_FLAG_USER | VMM_FLAG_NX),
                   0, "restore sentinel page after PAGE_NOACCESS collision");
    TEST_ASSERT_EQ(vmm_get_physical(sentinel_va), sentinel_frame,
                   "PAGE_NOACCESS collision preserved sentinel frame");
    if (vmm_get_physical(sentinel_va) == sentinel_frame) {
        TEST_ASSERT_EQ(*(volatile uint8_t *)sentinel_va, 0xA5,
                       "PAGE_NOACCESS collision preserved sentinel bytes");
    }

    vmm_unmap_page(sentinel_va, 1);
    vmm_reclaim_empty_tables(sentinel_va);

    /* The reserved mmap (4-5 GiB) window must be rejected. */
    pe_test_set_base(buf, PE_RESERVED_MMAP_START);
    TEST_KLOG_EXPECT("pe", "overlaps the reserved mmap");
    TEST_KLOG_EXPECT("pe", pe_strerror(PE_ERR_ALLOC));
    TEST_ASSERT_EQ(pe_load_ex(buf, sizeof(buf), &entry), PE_ERR_ALLOC,
                   "pe_load_ex rejects ImageBase inside mmap 4-5 GiB window");
}

static void test_pe_import_short_name_no_bss_overback(void)
{
    /* File-backed .text at RVA 0x1000 (full 4 KiB) with an import descriptor
     * whose short DLL name ("ntdll.dll\0") sits at RVA 0x1FF0 (16 bytes before
     * the page boundary) and one by-name thunk ("NtClose\0"), immediately
     * followed by a demand-zero .bss at RVA 0x2000. Loading must resolve the
     * import AND must NOT eagerly back the untouched .bss page. */
    const uint32_t file_sz = 0x1200; /* 0x200 headers + 0x1000 .text */
    uint8_t *buf = (uint8_t *)kmalloc(file_sz);
    uint64_t base = 0x140280000ULL;
    uint64_t entry = 0;
    uint32_t i;

    TEST_ASSERT(buf != (uint8_t *)0, "kmalloc for short-name import fixture");
    if (!buf) return;
    for (i = 0; i < file_sz; i++) buf[i] = 0;

    build_minimal_pe32plus(buf);
    pe_test_set_base(buf, base);
    buf[0x86] = 2; /* NumberOfSections = 2 */
    buf[0xD0] = 0x00; buf[0xD1] = 0x30; /* SizeOfImage = 0x3000 */

    /* Section 0 (.text): VirtualSize = 0x1000, SizeOfRawData = 0x1000 at 0x200 */
    buf[0x190] = 0x00; buf[0x191] = 0x10; /* VirtualSize = 0x1000 */
    buf[0x198] = 0x00; buf[0x199] = 0x10; /* SizeOfRawData = 0x1000 */
    buf[0x1AC] = 0x20; buf[0x1AD] = 0x00; buf[0x1AE] = 0x00; buf[0x1AF] = 0xE0; /* RWX for IAT */

    /* Section 1 (.bss) at 0x1B0: RVA 0x2000, VirtualSize = 0x1000, RawSize = 0 */
    buf[0x1B0] = '.'; buf[0x1B1] = 'b'; buf[0x1B2] = 's'; buf[0x1B3] = 's';
    buf[0x1B8] = 0x00; buf[0x1B9] = 0x10; /* VirtualSize = 0x1000 */
    buf[0x1BC] = 0x00; buf[0x1BD] = 0x20; /* VirtualAddress = 0x2000 */
    buf[0x1D4] = 0x80; buf[0x1D5] = 0x00; buf[0x1D6] = 0x00; buf[0x1D7] = 0xC0;

    /* DataDirectory[PE_DIR_IMPORT=1] at 0x108 + 8 = 0x110: RVA 0x1100, Size 40 */
    buf[0x110] = 0x00; buf[0x111] = 0x11;
    buf[0x114] = 40;

    /* Import descriptor at file offset 0x200 + 0x100 = 0x300 (RVA 0x1100):
     * OriginalFirstThunk = 0x1140 (1 thunk -> hint/name at RVA 0x1F80)
     * Name               = 0x1FF0 ("ntdll.dll\0" near end of page 1)
     * FirstThunk         = 0x1150 (IAT slot, pre-seeded with 0xDEAD) */
    buf[0x300] = 0x40; buf[0x301] = 0x11; /* OriginalFirstThunk */
    buf[0x30C] = 0xF0; buf[0x30D] = 0x1F; /* Name RVA = 0x1FF0 */
    buf[0x310] = 0x50; buf[0x311] = 0x11; /* FirstThunk */

    /* ILT[0] at file offset 0x200 + 0x140 = 0x340 -> Hint/Name at RVA 0x1F80 */
    buf[0x340] = 0x80; buf[0x341] = 0x1F;
    /* IAT[0] sentinel at file offset 0x200 + 0x150 = 0x350 */
    buf[0x350] = 0xAD; buf[0x351] = 0xDE;

    /* Hint/Name at file offset 0x200 + 0xF80 = 0x1180 (RVA 0x1F80): Hint=0, "NtReadFile\0" */
    {
        static const char fn[] = "NtReadFile";
        for (i = 0; i < sizeof(fn); i++)
            buf[0x1182 + i] = (uint8_t)fn[i];
    }

    /* Write "ntdll.dll\0" at file offset 0x200 + 0xFF0 = 0x11F0 (RVA 0x1FF0) */
    {
        static const char dll[] = "ntdll.dll";
        for (i = 0; i < sizeof(dll); i++)
            buf[0x11F0 + i] = (uint8_t)dll[i];
    }

    {
        int rc = pe_load_ex(buf, file_sz, &entry);
        TEST_ASSERT_EQ(rc, PE_OK,
                       "PE with short DLL name near page boundary loads");
        if (rc != PE_OK) {
            kfree(buf);
            return;
        }
    }
    /* Confirm the import walker resolved NtReadFile to its nonzero SSDT index */
    {
        uintptr_t iat_va = (uintptr_t)(base + 0x1150ULL);
        uintptr_t iat_phys = vmm_get_physical(iat_va);
        TEST_ASSERT(iat_phys != 0, "IAT page is mapped after successful PE load");
        if (iat_phys != 0) {
            uint64_t iat_val = *(volatile uint64_t *)iat_va;
            TEST_ASSERT_EQ(iat_val, (uint64_t)SSDT_NtReadFile,
                           "import walker resolved NtReadFile into IAT slot");
        }
    }
    TEST_ASSERT_EQ(vmm_query_flags((uintptr_t)(base + 0x2000ULL)) & VMM_FLAG_PRESENT, 0,
                   "short DLL name did not over-back adjacent demand-zero BSS page");
    pe_unload(base);

    /* A name-map page that cannot be had, with its directory page live,
     * fails the load for memory, gives back every frame, and leaves the base
     * free for a retry. */
    {
        uint32_t taken = 0;
        int rc;

        TEST_KLOG_EXPECT("pe", "Malformed import descriptor 0");
        TEST_KLOG_EXPECT("pe", pe_strerror(PE_ERR_ALLOC));
        entry = 0;
        TEST_ASSERT_EQ(fault_site_arm_set(FI_ALLOC_PMM, FAULT_SITE_PE_NAME_MAP), 0,
                       "the name-map site arms");
        pmm_test_track_begin();
        rc = pe_load_ex(buf, file_sz, &entry);
        TEST_ASSERT_EQ(pmm_test_track_end(&taken), 1, "every frame the failed load took is given back");
        fault_site_arm_clear(FI_ALLOC_PMM);
        TEST_ASSERT_EQ(rc, PE_ERR_ALLOC, "a name-map page failing fails the load for memory");
        TEST_ASSERT_EQ(entry, 0, "with no entry point");
        rc = pe_load_ex(buf, file_sz, &entry);
        TEST_ASSERT_EQ(rc, PE_OK, "a retry at the same base loads");
        if (rc == PE_OK)
            pe_unload(base);
    }
    kfree(buf);
}

static void test_pe_load_many_dz_runs(void)
{
    /* 65 sections, each 1 file-backed page + 1 zero-fill page = 65 separated
     * demand-zero runs (exceeds any fixed 64-entry table). Heap-allocated to
     * keep kernel .bss headroom intact. */
    const uint32_t nsec = 65;
    const uint32_t hdr_end = 0x188 + nsec * 40;
    const uint32_t file_sz = 0x1000; /* headers + 1 shared raw page at 0xE00 */
    uint8_t *buf = (uint8_t *)kmalloc(file_sz);
    uint64_t base = 0x140300000ULL;
    uint64_t entry = 0;
    uint32_t i, s;

    TEST_ASSERT(buf != (uint8_t *)0, "kmalloc for 65-section PE fixture");
    if (!buf) return;
    for (i = 0; i < file_sz; i++) buf[i] = 0;

    build_minimal_pe32plus(buf);
    pe_test_set_base(buf, base);
    buf[0x86] = (uint8_t)nsec; buf[0x87] = 0;
    /* SizeOfHeaders = 0x1000 (covers hdr_end = 0xBB0) */
    buf[0xD4] = 0x00; buf[0xD5] = 0x10;
    /* SizeOfImage = 0x1000 + 65 * 0x2000 = 0x83000 */
    {
        uint32_t soi = 0x1000u + nsec * 0x2000u;
        buf[0xD0] = (uint8_t)(soi & 0xFF);
        buf[0xD1] = (uint8_t)((soi >> 8) & 0xFF);
        buf[0xD2] = (uint8_t)((soi >> 16) & 0xFF);
        buf[0xD3] = (uint8_t)((soi >> 24) & 0xFF);
    }
    (void)hdr_end;
    for (s = 0; s < nsec; s++) {
        uint8_t *sh = buf + 0x188 + s * 40;
        uint32_t rva = 0x1000u + s * 0x2000u;
        sh[0] = '.'; sh[1] = 's';
        /* VirtualSize = 0x2000 (1 file page + 1 zero-fill page) */
        sh[0x08] = 0x00; sh[0x09] = 0x20;
        sh[0x0C] = (uint8_t)(rva & 0xFF);
        sh[0x0D] = (uint8_t)((rva >> 8) & 0xFF);
        sh[0x0E] = (uint8_t)((rva >> 16) & 0xFF);
        sh[0x0F] = (uint8_t)((rva >> 24) & 0xFF);
        /* SizeOfRawData = 0x200 at PointerToRawData = 0xE00 */
        sh[0x10] = 0x00; sh[0x11] = 0x02;
        sh[0x14] = 0x00; sh[0x15] = 0x0E;
        /* RWX for section 0, RW for rest */
        sh[0x24] = 0x20; sh[0x25] = 0x00; sh[0x26] = 0x00;
        sh[0x27] = (s == 0) ? 0xE0 : 0xC0;
    }

    {
        int rc = pe_load_ex(buf, file_sz, &entry);
        TEST_ASSERT_EQ(rc, PE_OK,
                       "pe_load_ex handles 65 separated demand-zero runs");
        if (rc != PE_OK) {
            kfree(buf);
            return;
        }
    }
    /* Touch the 65th section's zero-fill tail page (RVA 0x1000 + 64*0x2000 + 0x1000) */
    {
        uintptr_t tail65 = (uintptr_t)(base + 0x1000ULL + 64ULL * 0x2000ULL + 0x1000ULL);
        uint8_t byte = 0xFF;
        uint8_t write_val = 0x3C;
        TEST_ASSERT_EQ(vmm_query_flags(tail65) & VMM_FLAG_PRESENT, 0,
                       "65th zero-fill run is demand-backed (not present)");
        TEST_ASSERT_EQ(copy_from_user(&byte, (const void *)tail65, 1), 0,
                       "fault-recoverable read of 65th zero-fill run succeeds");
        TEST_ASSERT_EQ(byte, 0, "65th zero-fill run reads zero on first touch");
        TEST_ASSERT_EQ(copy_to_user((void *)tail65, &write_val, 1), 0,
                       "fault-recoverable write to 65th zero-fill run succeeds");
        TEST_ASSERT_EQ(copy_from_user(&byte, (const void *)tail65, 1), 0,
                       "fault-recoverable re-read of 65th zero-fill run succeeds");
        TEST_ASSERT_EQ(byte, 0x3C, "65th zero-fill run is writable");
    }

    pe_unload(base);
    kfree(buf);
}

static void test_pe_load_rejects_low_imagebase(void)
{
    TEST_KLOG_EXPECT("pe", "invalid section or header layout");
    uint8_t buf[512];
    build_minimal_pe32plus(buf);

    /* Set ImageBase to 0x1000 (below PE_MIN_IMAGE_BASE) */
    buf[0xB0] = 0x00; buf[0xB1] = 0x10;
    buf[0xB2] = 0x00; buf[0xB3] = 0x00;
    buf[0xB4] = 0x00; buf[0xB5] = 0x00;

    uint64_t entry = pe_load(buf, sizeof(buf));
    TEST_ASSERT_EQ(entry, 0, "pe_load rejects low ImageBase");
}

/* ---- PE32+ import resolver tests ---- */

/* pe_preflight's layout rules (PE/COFF spec: sections ascending and adjacent
 * at SectionAlignment). An image that leaves a page below SizeOfImage
 * unmapped is refused, because the import walk reads any RVA the file names
 * below SizeOfImage: before 2026-11-11 such an image made exec fault in the
 * kernel (the fuzzer's reproducer is in tools/fuzz/corpus/pe/). */
static void pe_test_set_base(uint8_t *buf, uint64_t base)
{
    uint32_t b;
    for (b = 0; b < 8; b++) buf[0xB0 + b] = (uint8_t)(base >> (b * 8));
}

/* A PE32+ optional header is a 112-byte prefix plus NumberOfRvaAndSizes
 * directories, so an image with no directories has a 112-byte header and is
 * valid; directories the header does not hold are refused. */
static void test_pe_short_optional_header(void)
{
    uint8_t buf[1024];
    pe_validate_result_t v;
    pe_image_layout_t lay;
    uint32_t i;

    for (i = 0; i < sizeof(buf); i++) buf[i] = 0;
    build_minimal_pe32plus(buf);
    for (i = 0; i < 40u; i++) {              /* section header to 0x98 + 0x70 */
        buf[0x108 + i] = buf[0x188 + i];
        buf[0x188 + i] = 0;
    }
    buf[0x94] = 0x70; buf[0x95] = 0x00;      /* SizeOfOptionalHeader = 112 */
    buf[0x104] = 0x00;                       /* NumberOfRvaAndSizes = 0 */
    TEST_ASSERT_EQ(pe_preflight(buf, sizeof(buf), &v, &lay), 0,
                   "a 112-byte optional header with no directories is accepted");
    TEST_ASSERT_EQ(lay.num_rva_sizes, 0u, "and has no data directories");
    buf[0x104] = 0x01;                       /* one directory, no room for it */
    TEST_ASSERT(pe_preflight(buf, sizeof(buf), &v, &lay) != 0,
                "a directory past SizeOfOptionalHeader is refused");
    buf[0x104] = 0x00;
    buf[0x94] = 0x6F;                        /* one byte short of the prefix */
    TEST_ASSERT(pe_preflight(buf, sizeof(buf), &v, &lay) != 0,
                "a header shorter than the fixed prefix is refused");
}

static void test_pe_preflight_layout(void)
{
    TEST_KLOG_EXPECT("pe", "sections must be ascending and adjacent");
    TEST_KLOG_EXPECT("pe", "but SizeOfImage rounds to");
    TEST_KLOG_EXPECT("pe", "SectionAlignment 0x0 is not a power of two");
    TEST_KLOG_EXPECT("pe", "SectionAlignment 0x800 is not a power of two");
    TEST_KLOG_EXPECT("pe", "FileAlignment 0x100 invalid for SectionAlignment");
    TEST_KLOG_EXPECT("pe", "is not a multiple of 64 KiB");
    TEST_KLOG_EXPECT("pe", "Image 0x800000000000+0x2000 runs past the user address space");
    TEST_KLOG_EXPECT("pe", "Image 0xffff800000000000+0x2000 runs past the user address space");
    TEST_KLOG_EXPECT("pe", "exceeds file size 0x400");
    uint8_t buf[1024];
    pe_validate_result_t v;
    pe_image_layout_t lay;
    uint32_t i;

    for (i = 0; i < sizeof(buf); i++) buf[i] = 0;
    build_minimal_pe32plus(buf);
    TEST_ASSERT_EQ(pe_preflight(buf, sizeof(buf), &v, &lay), 0, "a well-formed image is accepted");
    TEST_ASSERT_EQ(lay.section_alignment, 0x1000, "SectionAlignment recorded");
    TEST_ASSERT_EQ(lay.mapped_size, 0x2000, "the mapped size covers SizeOfImage");

    buf[0x195] = 0x20;                        /* .text at 0x2000: a gap at 0x1000 */
    buf[0xA9] = 0x20;                         /* keep entry RVA inside .text so adjacency check runs */
    buf[0xD1] = 0x30;                         /* SizeOfImage 0x3000 */
    TEST_ASSERT(pe_preflight(buf, sizeof(buf), &v, &lay) != 0, "a gap after the headers is refused");
    buf[0x195] = 0x10;
    buf[0xA9] = 0x10;                         /* restore entry RVA to 0x1000 */
    TEST_ASSERT(pe_preflight(buf, sizeof(buf), &v, &lay) != 0,
                "sections that end before SizeOfImage are refused");
    buf[0xD1] = 0x20;
    TEST_ASSERT_EQ(pe_preflight(buf, sizeof(buf), &v, &lay), 0, "restored image accepted");

    buf[0xB9] = 0x00;                         /* SectionAlignment 0 */
    TEST_ASSERT(pe_preflight(buf, sizeof(buf), &v, &lay) != 0, "SectionAlignment 0 is refused");
    buf[0xB9] = 0x08;                         /* 0x800: below a page */
    TEST_ASSERT(pe_preflight(buf, sizeof(buf), &v, &lay) != 0, "SectionAlignment below a page is refused");
    buf[0xB9] = 0x10;
    buf[0xBD] = 0x01;                         /* FileAlignment 0x100 */
    TEST_ASSERT(pe_preflight(buf, sizeof(buf), &v, &lay) != 0, "FileAlignment below 512 is refused");
    buf[0xBD] = 0x02;
    buf[0xB1] = 0x10;                         /* ImageBase 0x140001000 */
    TEST_ASSERT(pe_preflight(buf, sizeof(buf), &v, &lay) != 0, "an ImageBase off 64 KiB is refused");
    buf[0xB1] = 0x00;

    /* The image must lie above the low 4 GiB, clear of reserved mmap/NT-allocation
     * windows, and inside the user half. */
    pe_test_set_base(buf, 0x10000000ULL);     /* 256 MiB: inside the identity map */
    TEST_ASSERT(pe_preflight(buf, sizeof(buf), &v, &lay) != 0, "an ImageBase in the low identity map is refused");
    pe_test_set_base(buf, PE_MIN_IMAGE_BASE); /* 4 GiB: reserved mmap window */
    TEST_KLOG_EXPECT("pe", "overlaps the reserved mmap");
    TEST_ASSERT(pe_preflight(buf, sizeof(buf), &v, &lay) != 0, "ImageBase at reserved mmap start is refused");
    TEST_ASSERT_EQ(v.pe_err, PE_ERR_ALLOC, "reserved mmap overlap sets PE_ERR_ALLOC");
    pe_test_set_base(buf, PE_RESERVED_MMAP_END);
    TEST_ASSERT_EQ(pe_preflight(buf, sizeof(buf), &v, &lay), 0, "the first address past mmap window is accepted");
    pe_test_set_base(buf, MM_USER_END - 0x10000ULL);
    TEST_ASSERT_EQ(pe_preflight(buf, sizeof(buf), &v, &lay), 0, "the last 64 KiB of the user half is accepted");
    pe_test_set_base(buf, MM_USER_END);       /* non-canonical: aliases the kernel half */
    TEST_ASSERT(pe_preflight(buf, sizeof(buf), &v, &lay) != 0, "an image past the user half is refused");
    pe_test_set_base(buf, 0xFFFF800000000000ULL);
    TEST_ASSERT(pe_preflight(buf, sizeof(buf), &v, &lay) != 0, "an ImageBase in the kernel half is refused");
    pe_test_set_base(buf, 0x140000000ULL);

    /* SizeOfHeaders past EOF and short of section table end must both fail */
    buf[0xD4] = 0x00; buf[0xD5] = 0x05;       /* SizeOfHeaders = 0x500 > sizeof(buf) (0x400) */
    TEST_KLOG_EXPECT("pe", "SizeOfHeaders");
    TEST_ASSERT(pe_preflight(buf, sizeof(buf), &v, &lay) != 0, "SizeOfHeaders past EOF is refused");
    TEST_ASSERT_EQ(v.pe_err, PE_ERR_BAD_LAYOUT, "truncated SizeOfHeaders sets PE_ERR_BAD_LAYOUT");
    buf[0xD4] = 0xAF; buf[0xD5] = 0x01;       /* SizeOfHeaders = 0x1AF < section table end 0x1B0 */
    TEST_ASSERT(pe_preflight(buf, sizeof(buf), &v, &lay) != 0, "SizeOfHeaders short of section table is refused");
    TEST_ASSERT_EQ(v.pe_err, PE_ERR_BAD_LAYOUT, "short SizeOfHeaders sets PE_ERR_BAD_LAYOUT");
    buf[0xD4] = 0x00; buf[0xD5] = 0x02;

    /* Entry RVA in headers or non-executable section must be refused */
    TEST_KLOG_EXPECT("pe", "not inside an executable section");
    buf[0xA8] = 0x00; buf[0xA9] = 0x01;       /* AddressOfEntryPoint = 0x100 (in headers) */
    TEST_ASSERT(pe_preflight(buf, sizeof(buf), &v, &lay) != 0, "entry RVA in headers is refused");
    TEST_ASSERT_EQ(v.pe_err, PE_ERR_BAD_LAYOUT, "header entry RVA sets PE_ERR_BAD_LAYOUT");
    buf[0xA8] = 0x00; buf[0xA9] = 0x10;       /* restore AddressOfEntryPoint = 0x1000 */
    buf[0x1AF] = 0x40;                        /* clear PE_SCN_MEM_EXECUTE on .text */
    TEST_ASSERT(pe_preflight(buf, sizeof(buf), &v, &lay) != 0, "entry RVA in non-exec section is refused");
    TEST_ASSERT_EQ(v.pe_err, PE_ERR_BAD_LAYOUT, "non-exec entry RVA sets PE_ERR_BAD_LAYOUT");
    buf[0x1AF] = 0x60;                        /* restore RX on .text */

    buf[0x199] = 0x04;                        /* SizeOfRawData 0x400: past the file */
    TEST_ASSERT(pe_preflight(buf, sizeof(buf), &v, &lay) != 0, "raw data past the file is refused");
}

/* pe_walk_imports over an image laid out in memory: one DLL, one by-name
 * import, then the malformed shapes it must refuse. */
static uint32_t s_walk_writes;
static uint64_t s_walk_last;
static const void *walk_find_dll(void *ctx, const char *n) { (void)ctx; return n[0] == 'k' ? n : (const char *)0; }
static uint32_t walk_lookup(void *ctx, const void *d, const char *f)
{
    (void)ctx;
    if (f[0] != 'E') return (uint32_t)-1;
    /* The same name can resolve to a different index in each DLL. */
    return strcmp((const char *)d, "kernelbase.dll") == 0 ? 0x143u : 0x42u;
}
static uint32_t s_walk_fail_at = 0xFFFFFFFFu;   /* write number that reports an unmapped page */
static int walk_write(void *ctx, uint32_t rva, uint64_t val)
{
    uint8_t *img = (uint8_t *)ctx;
    uint32_t b;
    if (s_walk_writes == s_walk_fail_at) {
        s_walk_writes++;
        return 0;
    }
    for (b = 0; b < 8; b++) img[rva + b] = (uint8_t)(val >> (b * 8));
    s_walk_writes++;
    s_walk_last = val;
    return 1;
}

/* Records the name pages the walk backs: a name ending before its page
 * boundary must not back the next page, and an unbackable page refuses. */
static uint32_t s_walk_name_calls, s_walk_name_end, s_walk_ensure_fail_rva = 0xFFFFFFFFu;
static uint32_t s_walk_thunk_calls;
static int walk_ensure(void *ctx, uint32_t rva, uint32_t len)
{
    (void)ctx;
    if (rva == s_walk_ensure_fail_rva)
        return 0;
    if (len == PE_THUNK64_SIZE)
        s_walk_thunk_calls++;
    if (len != PE_THUNK64_SIZE && len != (uint32_t)sizeof(pe_import_descriptor_t)) {
        s_walk_name_calls++;
        if (rva + len > s_walk_name_end)
            s_walk_name_end = rva + len;
    }
    return 1;
}

/* The walk's pages of bits live past the test image, at a fixed offset that
 * clears the largest image these tests walk (no static: the kernel image has
 * no room for new .bss). */
#define WALK_SEEN_OFF   0x14000u
#define WALK_SEEN_CHUNKS 3u             /* per map: read, then written */
#define WALK_SEEN_PAGES (2u * WALK_SEEN_CHUNKS)
static uint8_t *walk_seen_page(void *ctx, uint32_t chunk)
{
    uint32_t map = chunk / PE_NAME_SEEN_CHUNKS, c = chunk % PE_NAME_SEEN_CHUNKS;

    return c < WALK_SEEN_CHUNKS && map < 2
        ? (uint8_t *)ctx + WALK_SEEN_OFF + (map * WALK_SEEN_CHUNKS + c) * 4096u : (uint8_t *)0;
}

static uint8_t *walk_no_seen_page(void *ctx, uint32_t chunk)
{
    (void)ctx; (void)chunk;
    return (uint8_t *)0;
}

static void test_pe_walk_imports(void)
{
    TEST_KLOG_EXPECT("pe", "Malformed import descriptor 0 -- aborting import resolution");
    enum { IMG_BYTES = 0x3000 };
    uintptr_t img_phys = 0;
    uint64_t img_pages = 0;
    /* The walk's pages of bits live past the image, in the same allocation. */
    uint8_t *img = (uint8_t *)pmm_alloc_pages_hhdm(WALK_SEEN_OFF + WALK_SEEN_PAGES * 4096u, &img_phys, &img_pages);
    TEST_ASSERT_NOT_NULL(img, "img");
    if (!img)
        return;
    pe_import_ops_t ops = { walk_find_dll, walk_lookup, walk_write, (void *)0, img, walk_seen_page };
    uint32_t i, dlls = 0;
    uint8_t *d = img + 0x2000;

    for (i = 0; i < IMG_BYTES; i++) img[i] = 0;
    /* Descriptor: OFT 0x2040, Name 0x2080, FT 0x2060; then an all-zero one. */
    d[0x00] = 0x40; d[0x01] = 0x20;
    d[0x0C] = 0x80; d[0x0D] = 0x20;
    d[0x10] = 0x60; d[0x11] = 0x20;
    d[0x40] = 0xA0; d[0x41] = 0x20;           /* INT[0] -> hint/name at 0x20A0 */
    memcpy(d + 0x80, "kernel32.dll", 13);
    memcpy(d + 0xA2, "ExitProcess", 12);

    s_walk_writes = 0;
    TEST_ASSERT_EQ(pe_walk_imports(img, IMG_BYTES, 0x2000, 40, &ops, &dlls), 1,
                   "one import resolved");
    TEST_ASSERT_EQ(dlls, 1, "one DLL walked");
    TEST_ASSERT_EQ(s_walk_writes, 1, "one IAT entry written");
    TEST_ASSERT_EQ(img[0x2060], 0x42, "the IAT holds the SSDT index");

    TEST_ASSERT_EQ(pe_walk_imports(img, IMG_BYTES, 0, 0, &ops, &dlls), 0,
                   "no import directory resolves nothing");
    TEST_ASSERT_EQ(pe_walk_imports(img, IMG_BYTES, 0x2FF0, 40, &ops, &dlls), -1,
                   "a directory past the image is refused");

    d[0xA2] = 'X';                            /* unknown function: stubbed */
    TEST_ASSERT_EQ(pe_walk_imports(img, IMG_BYTES, 0x2000, 40, &ops, &dlls), 0,
                   "an unknown function resolves nothing");
    TEST_ASSERT_EQ(s_walk_last, PE_STUB_THUNK_ADDR, "and its IAT entry is the stub");

    d[0xA2] = 'E';                            /* a known name again */
    d[0x44] = 0x01;                           /* INT[0] bit 32 set: reserved in a by-name thunk */
    s_walk_writes = 0;
    TEST_ASSERT_EQ(pe_walk_imports(img, IMG_BYTES, 0x2000, 40, &ops, &dlls), -1,
                   "a by-name thunk with reserved bits set is refused");
    TEST_ASSERT_EQ(s_walk_writes, 0, "and nothing reaches the IAT");
    d[0x44] = 0x00;
    d[0x43] = 0x80;                           /* bit 31: also reserved */
    TEST_ASSERT_EQ(pe_walk_imports(img, IMG_BYTES, 0x2000, 40, &ops, &dlls), -1,
                   "a by-name thunk with bit 31 set is refused");
    d[0x43] = 0x00;
    d[0xA2] = 'X';

    d[0x47] = 0x80;                           /* INT[0] by ordinal */
    TEST_ASSERT_EQ(pe_walk_imports(img, IMG_BYTES, 0x2000, 40, &ops, &dlls), 0,
                   "an ordinal import is stubbed");
    d[0x42] = 0x01;                           /* bit 16: reserved in an ordinal thunk */
    s_walk_writes = 0;
    TEST_ASSERT_EQ(pe_walk_imports(img, IMG_BYTES, 0x2000, 40, &ops, &dlls), -1,
                   "an ordinal thunk with reserved bits set is refused");
    TEST_ASSERT_EQ(s_walk_writes, 0, "and nothing reaches the IAT");
    d[0x42] = 0x00;
    d[0x47] = 0x00;

    /* A valid lookup entry whose IAT slot runs off the image end, and a lookup
     * table with no terminator inside the image: both are refused, not a short
     * success that leaves an import unbound. */
    d[0x10] = 0xFC; d[0x11] = 0x2F;           /* FirstThunk 0x2FFC: 4 bytes left */
    s_walk_writes = 0;
    TEST_ASSERT_EQ(pe_walk_imports(img, IMG_BYTES, 0x2000, 40, &ops, &dlls), -1,
                   "a truncated IAT slot is refused");
    TEST_ASSERT_EQ(s_walk_writes, 0, "and nothing reaches the IAT");
    d[0x10] = 0x60; d[0x11] = 0x20;
    d[0x00] = 0xFC; d[0x01] = 0x2F;           /* OriginalFirstThunk 0x2FFC */
    TEST_ASSERT_EQ(pe_walk_imports(img, IMG_BYTES, 0x2000, 40, &ops, &dlls), -1,
                   "a lookup table running past the image is refused");
    d[0x00] = 0x40; d[0x01] = 0x20;

    for (i = 0x2080; i < IMG_BYTES; i++) img[i] = 'k';
    TEST_ASSERT_EQ(pe_walk_imports(img, IMG_BYTES, 0x2000, 40, &ops, &dlls), -1,
                   "a DLL name with no NUL in the image is refused");

    d[0x0C] = 0xFF; d[0x0D] = 0x2F;           /* Name RVA 0x2FFF: one byte left */
    TEST_ASSERT_EQ(pe_walk_imports(img, IMG_BYTES, 0x2000, 40, &ops, &dlls), -1,
                   "a DLL name at the image end is refused");

    /* No INT (OriginalFirstThunk 0): the IAT is read and then overwritten,
     * two imports, then a terminator that must stay untouched. */
    for (i = 0; i < IMG_BYTES; i++) img[i] = 0;
    d[0x0C] = 0x80; d[0x0D] = 0x20;
    d[0x10] = 0x60; d[0x11] = 0x20;
    d[0x60] = 0xA0; d[0x61] = 0x20;           /* IAT[0] -> "ExitProcess" */
    d[0x68] = 0xC0; d[0x69] = 0x20;           /* IAT[1] -> "EndTask" */
    memcpy(d + 0x80, "kernel32.dll", 13);
    memcpy(d + 0xA2, "ExitProcess", 12);
    memcpy(d + 0xC2, "EndTask", 8);
    s_walk_writes = 0;
    TEST_ASSERT_EQ(pe_walk_imports(img, IMG_BYTES, 0x2000, 40, &ops, &dlls), 2,
                   "both imports resolve through the IAT alone");
    TEST_ASSERT_EQ(s_walk_writes, 2, "two IAT entries written");
    TEST_ASSERT_EQ(img[0x2060], 0x42, "the first IAT entry holds its SSDT index");
    TEST_ASSERT_EQ(img[0x2068], 0x42, "the second IAT entry holds its SSDT index");
    TEST_ASSERT_EQ(img[0x2070], 0, "the terminator is untouched");

    /* An IAT page the loader could not write fails the whole walk. */
    for (i = 0; i < 16; i++) img[0x2060 + i] = 0;
    d[0x60] = 0xA0; d[0x61] = 0x20;
    d[0x68] = 0xC0; d[0x69] = 0x20;
    s_walk_writes = 0;
    s_walk_fail_at = 1;                       /* the second write fails */
    TEST_ASSERT_EQ(pe_walk_imports(img, IMG_BYTES, 0x2000, 40, &ops, &dlls), -1,
                   "a failed IAT write fails the walk");
    /* The first write failing ends the walk: no later slot is attempted. */
    for (i = 0; i < 16; i++) img[0x2060 + i] = 0;
    d[0x60] = 0xA0; d[0x61] = 0x20;
    d[0x68] = 0xC0; d[0x69] = 0x20;
    s_walk_writes = 0;
    s_walk_fail_at = 0;
    TEST_ASSERT_EQ(pe_walk_imports(img, IMG_BYTES, 0x2000, 40, &ops, &dlls), -1,
                   "a failed first IAT write fails the walk");
    TEST_ASSERT_EQ(s_walk_writes, 1, "and the walk attempts no write after it");
    s_walk_fail_at = 0xFFFFFFFFu;

    /* Names read through ensure_readable: one backing request per page of
     * names (both sit on page 0x2000, after the DLL name's own), none
     * past the page that holds its NUL, and a page that cannot be backed
     * refuses the walk before the name is used. */
    d[0x60] = 0xA0; d[0x61] = 0x20;
    d[0x68] = 0xC0; d[0x69] = 0x20;
    ops.ensure_readable = walk_ensure;
    s_walk_name_calls = 0;
    s_walk_name_end = 0;
    s_walk_thunk_calls = 0;
    TEST_ASSERT_EQ(pe_walk_imports(img, IMG_BYTES, 0x2000, 40, &ops, &dlls), 2,
                   "both imports resolve with names backed on demand");
    TEST_ASSERT_EQ(s_walk_name_calls, 2u, "the DLL name, then one request for the names' page");
    TEST_ASSERT_EQ(s_walk_thunk_calls, 1u, "the lookup table's one page is checked once");
    TEST_ASSERT(s_walk_name_end <= 0x3000u, "no name request crosses past its page");
    d[0x60] = 0xA0; d[0x61] = 0x20;
    d[0x68] = 0xC0; d[0x69] = 0x20;
    s_walk_ensure_fail_rva = 0x20A2;          /* "ExitProcess" cannot be backed */
    TEST_ASSERT_EQ(pe_walk_imports(img, IMG_BYTES, 0x2000, 40, &ops, &dlls), -1,
                   "a name page that cannot be backed refuses the walk");
    s_walk_ensure_fail_rva = 0xFFFFFFFFu;

    /* A name across an interior page boundary: both pages are backed, and a
     * second page that cannot be backed refuses the walk before that import's
     * IAT slot is written. */
    memcpy(img + 0x0FFC, "ExitProcess", 12);  /* 0x0FFC-0x1007: hint at 0x0FFA */
    d[0x60] = 0xFA; d[0x61] = 0x0F;
    d[0x68] = 0xC0; d[0x69] = 0x20;
    s_walk_name_calls = 0;
    TEST_ASSERT_EQ(pe_walk_imports(img, IMG_BYTES, 0x2000, 40, &ops, &dlls), 2,
                   "a name across a page boundary resolves");
    TEST_ASSERT_EQ(s_walk_name_calls, 4u, "its two pages are backed separately");
    for (i = 0; i < 16; i++) img[0x2060 + i] = 0;
    d[0x60] = 0xFA; d[0x61] = 0x0F;
    d[0x68] = 0xC0; d[0x69] = 0x20;
    s_walk_ensure_fail_rva = 0x1000;          /* the name's second page */
    s_walk_writes = 0;
    TEST_ASSERT_EQ(pe_walk_imports(img, IMG_BYTES, 0x2000, 40, &ops, &dlls), -1,
                   "a name whose second page cannot be backed refuses the walk");
    TEST_ASSERT_EQ(s_walk_writes, 0u, "before its IAT slot is written");
    s_walk_ensure_fail_rva = 0xFFFFFFFFu;

    /* One hint/name record named by eight lookup entries: the format allows
     * it, and the names it reads add up to more than the image holds, so the
     * record must be read once, not charged on every entry. */
    for (i = 0; i < IMG_BYTES; i++) img[i] = 0;
    d[0x0C] = 0x80; d[0x0D] = 0x20;           /* Name "kernel32.dll" */
    d[0x10] = 0x00; d[0x11] = 0x21;           /* FirstThunk 0x2100, no INT */
    memcpy(d + 0x80, "kernel32.dll", 13);
    for (i = 0; i < 2000; i++) img[0x100 + i] = 'q';  /* hint at 0xFE, a 2,000-char name */
    for (i = 0; i < 8; i++) { d[0x100 + i * 8] = 0xFE; d[0x101 + i * 8] = 0x00; }
    s_walk_writes = 0;
    s_walk_name_calls = 0;
    TEST_ASSERT_EQ(pe_walk_imports(img, IMG_BYTES, 0x2000, 40, &ops, &dlls), 0,
                   "eight entries naming one long record load (stubbed: not exported)");
    TEST_ASSERT_EQ(s_walk_writes, 8u, "every IAT slot is written");
    TEST_ASSERT_EQ(img[0x2138], (uint8_t)(PE_STUB_THUNK_ADDR & 0xFF), "the last one too");
    TEST_ASSERT_EQ(s_walk_name_calls, 2u, "the DLL name and the shared record are each read once");

    /* And when the entries naming it sit under descriptors that alternate
     * between two DLLs: eight descriptors, each with its own IAT slot, name
     * one 2,000-character record. It crosses a page boundary so the
     * last-page cache alone cannot hide a repeated scan. */
    for (i = 0; i < IMG_BYTES; i++) img[i] = 0;
    memcpy(img + 0x2180, "kernel32.dll", 13);
    memcpy(img + 0x2190, "kernelbase.dll", 15);
    img[0xC00] = 'E';
    for (i = 1; i < 2000; i++) img[0xC00 + i] = 'q';  /* hint at 0xBFE */
    for (i = 0; i < 8; i++) {
        uint8_t *di = d + i * 20;
        uint32_t ft = 0x2200 + i * 16, name = (i & 1) ? 0x2190 : 0x2180;
        di[0x0C] = (uint8_t)name; di[0x0D] = (uint8_t)(name >> 8);
        di[0x10] = (uint8_t)ft;   di[0x11] = (uint8_t)(ft >> 8);
        img[ft] = 0xFE; img[ft + 1] = 0x0B;  /* one entry, then the zero terminator */
    }
    s_walk_writes = 0;
    s_walk_name_calls = 0;
    TEST_ASSERT_EQ(pe_walk_imports(img, IMG_BYTES, 0x2000, 180, &ops, &dlls), 8,
                   "alternating DLLs naming one long record all resolve");
    TEST_ASSERT_EQ(dlls, 8u, "every descriptor is walked");
    TEST_ASSERT_EQ(s_walk_writes, 8u, "every IAT slot is written");
    for (i = 0; i < 8; i++) {
        uint32_t ft = 0x2200 + i * 16;
        TEST_ASSERT_EQ(le64_at(img + ft), (i & 1) ? 0x143u : 0x42u,
                       "each IAT slot holds its own DLL's export");
        TEST_ASSERT_EQ(le64_at(img + ft + 8), 0u, "the IAT terminator stays zero");
    }
    TEST_ASSERT_EQ(s_walk_name_calls, 10u, "eight DLL names and both shared name pages, each checked once");

    /* Two descriptors with their own lookup tables and one IAT: the first
     * installs an export, the second a stub over it. The second write would
     * erase a binding the walk counted as resolved, so the walk is refused. */
    for (i = 0; i < IMG_BYTES; i++) img[i] = 0;
    memcpy(img + 0x2180, "kernel32.dll", 13);
    memcpy(img + 0x102, "Eat", 4);            /* resolves: hint at 0x100 */
    memcpy(img + 0x112, "Fig", 4);            /* stubbed: hint at 0x110 */
    for (i = 0; i < 2; i++) {
        uint8_t *di = d + i * 20;
        uint32_t lut = 0x2300 + i * 16;
        di[0x00] = (uint8_t)lut;  di[0x01] = (uint8_t)(lut >> 8);
        di[0x0C] = 0x80;          di[0x0D] = 0x21;    /* kernel32.dll at 0x2180 */
        di[0x10] = 0x00;          di[0x11] = 0x24;    /* one IAT at 0x2400 */
        img[lut] = (uint8_t)(i * 0x10);       /* hint RVA 0x100 or 0x110 */
        img[lut + 1] = 0x01;
    }
    s_walk_writes = 0;
    TEST_KLOG_EXPECT("pe", "Malformed import descriptor 1 -- aborting import resolution");
    TEST_ASSERT(pe_walk_imports(img, IMG_BYTES, 0x2000, 60, &ops, &dlls) < 0,
                "a second import that changes a filled IAT slot is refused");
    TEST_ASSERT_EQ(s_walk_writes, 1u, "after the first write only");
    TEST_ASSERT_EQ(img[0x2400], 0x42, "which keeps its export");

    /* The second slot one byte below the first, both naming the same export:
     * the second write's byte 0 lands on a byte no write set, its byte 1 on
     * the first slot's low byte, which it would change from 0x42 to 0. */
    for (i = 0; i < IMG_BYTES; i++) img[i] = 0;
    memcpy(img + 0x2180, "kernel32.dll", 13);
    memcpy(img + 0x102, "Eat", 4);
    for (i = 0; i < 2; i++) {
        uint8_t *di = d + i * 20;
        uint32_t lut = 0x2300 + i * 16, ft = 0x2400 - i;
        di[0x00] = (uint8_t)lut;  di[0x01] = (uint8_t)(lut >> 8);
        di[0x0C] = 0x80;          di[0x0D] = 0x21;
        di[0x10] = (uint8_t)ft;   di[0x11] = (uint8_t)(ft >> 8);
        img[lut + 1] = 0x01;                  /* hint RVA 0x100 */
    }
    s_walk_writes = 0;                        /* its error line: the expectation above */
    TEST_ASSERT(pe_walk_imports(img, IMG_BYTES, 0x2000, 60, &ops, &dlls) < 0,
                "a slot overlapping a filled one at its second byte is refused");
    TEST_ASSERT_EQ(s_walk_writes, 1u, "before the second write");
    TEST_ASSERT_EQ(img[0x2400], 0x42, "the first binding is kept");
    pmm_free_contiguous(img_phys, img_pages);
}

static void walk_put32(uint8_t *p, uint32_t v)
{
    uint32_t b;
    for (b = 0; b < 4; b++) p[b] = (uint8_t)(v >> (b * 8));
}

static void walk_put64(uint8_t *p, uint64_t v)
{
    uint32_t b;
    for (b = 0; b < 8; b++) p[b] = (uint8_t)(v >> (b * 8));
}

/* One descriptor at `at`: Name 0x80, OriginalFirstThunk `oft`, FirstThunk `ft`. */
static void walk_put_desc(uint8_t *img, uint32_t at, uint32_t oft, uint32_t ft)
{
    walk_put32(img + at + 0x00, oft);
    walk_put32(img + at + 0x0C, 0x80);
    walk_put32(img + at + 0x10, ft);
}

/* Every table the walk reads ends only at a complete zero terminator inside the
 * image and its cap: these are the shapes at each edge, valid and not. */
static void test_pe_walk_import_bounds(void)
{
    TEST_KLOG_EXPECT("pe", "Malformed import descriptor 0 -- aborting import resolution");
    TEST_KLOG_EXPECT("pe", "Malformed import descriptor 2 -- aborting import resolution");
    enum { WB_IMG = 0x14000, WB_DIR = 0x100, WB_INT = 0x1000, WB_IAT = 0x9100 };
    uintptr_t img_phys = 0;
    uint64_t img_pages = 0;
    uint8_t *img = (uint8_t *)pmm_alloc_pages_hhdm(WALK_SEEN_OFF + WALK_SEEN_PAGES * 4096u, &img_phys, &img_pages);
    TEST_ASSERT_NOT_NULL(img, "img");
    if (!img)
        return;
    pe_import_ops_t ops = { walk_find_dll, walk_lookup, walk_write, (void *)0, img, walk_seen_page };
    _Static_assert(WB_IMG <= WALK_SEEN_OFF, "the pages of bits lie past the image");
    uint32_t i, dlls = 0;

    for (i = 0; i < WB_IMG; i++) img[i] = 0;
    memcpy(img + 0x42, "ExitProcess", 12);    /* name record at 0x40, hint 0 */
    memcpy(img + 0x80, "kernel32.dll", 13);
    walk_put_desc(img, WB_DIR, WB_INT, WB_IAT);

    /* The thunk cap: exactly PE_MAX_THUNKS_PER_DLL imports then a terminator load;
     * one more import is refused instead of being left unbound. */
    for (i = 0; i < PE_MAX_THUNKS_PER_DLL; i++) walk_put64(img + WB_INT + i * 8, 0x40);
    s_walk_writes = 0;
    TEST_ASSERT_EQ(pe_walk_imports(img, WB_IMG, WB_DIR, 40, &ops, &dlls), (int)PE_MAX_THUNKS_PER_DLL,
                   "a lookup table of exactly the cap resolves every import");
    TEST_ASSERT_EQ(s_walk_writes, PE_MAX_THUNKS_PER_DLL, "and writes every IAT slot");
    walk_put64(img + WB_INT + PE_MAX_THUNKS_PER_DLL * 8, 0x40);
    TEST_ASSERT_EQ(pe_walk_imports(img, WB_IMG, WB_DIR, 40, &ops, &dlls), -1,
                   "one import past the cap is refused");
    for (i = 1; i <= PE_MAX_THUNKS_PER_DLL; i++) walk_put64(img + WB_INT + i * 8, 0);

    /* A lookup terminator in the image's last 8 bytes, and an WB_IAT whose last slot
     * ends the image, both load. */
    walk_put_desc(img, WB_DIR, WB_INT, 0x0F00);
    s_walk_writes = 0;
    TEST_ASSERT_EQ(pe_walk_imports(img, WB_INT + 16, WB_DIR, 40, &ops, &dlls), 1,
                   "a lookup terminator ending the image loads");
    TEST_ASSERT_EQ(s_walk_writes, 1, "one IAT entry written");
    walk_put_desc(img, WB_DIR, 0x0E00, WB_INT + 8);
    walk_put64(img + 0x0E00, 0x40);
    s_walk_writes = 0;
    TEST_ASSERT_EQ(pe_walk_imports(img, WB_INT + 16, WB_DIR, 40, &ops, &dlls), 1,
                   "an IAT whose last slot ends the image loads");
    TEST_ASSERT_EQ(s_walk_writes, 1, "one IAT entry written");
    walk_put64(img + 0x0E00, 0);
    walk_put64(img + WB_INT + 8, 0);          /* that IAT slot was INT[1]: clear it */
    walk_put_desc(img, WB_DIR, WB_INT, WB_IAT);

    /* Name records: truncated at the image end, and with no NUL within the cap. */
    walk_put64(img + WB_INT, WB_IMG - 2);
    TEST_ASSERT_EQ(pe_walk_imports(img, WB_IMG, WB_DIR, 40, &ops, &dlls), -1,
                   "a name record cut off by the image end is refused");
    /* A known export whose NUL is the image's last byte binds; the same image
     * one byte shorter puts that NUL past the end and is refused, nothing
     * written, although the byte after the logical image is a readable 0. */
    memcpy(img + 0x9202, "E", 2);             /* record at 0x9200, hint 0, NUL at 0x9203 */
    walk_put64(img + WB_INT, 0x9200);
    s_walk_writes = 0;
    s_walk_last = 0;
    TEST_ASSERT_EQ(pe_walk_imports(img, 0x9204, WB_DIR, 40, &ops, &dlls), 1,
                   "a known export whose NUL ends the image resolves");
    TEST_ASSERT_EQ(s_walk_writes, 1, "and writes its IAT slot");
    TEST_ASSERT_EQ(s_walk_last, 0x42, "with the export's address");
    s_walk_writes = 0;
    TEST_ASSERT_EQ(pe_walk_imports(img, 0x9203, WB_DIR, 40, &ops, &dlls), -1,
                   "the same name with its NUL one byte past the image is refused");
    TEST_ASSERT_EQ(s_walk_writes, 0, "and nothing reaches the IAT");
    for (i = 0; i < 8; i++) img[WB_IAT + i] = 0;
    img[0x9202] = 0;
    /* A function name has no length limit but the image (the Windows loader
     * sets none): one longer than any DLL name may be, terminated, that no
     * export matches is stubbed and the next import still binds; a name whose
     * NUL would lie past the image is refused. */
    walk_put64(img + WB_INT, 0x12000);
    walk_put64(img + WB_INT + 8, 0x40);
    for (i = 0; i < PE_MAX_NAME_LEN + 100; i++) img[0x12002 + i] = 'Z';
    s_walk_writes = 0;
    TEST_ASSERT_EQ(pe_walk_imports(img, WB_IMG, WB_DIR, 40, &ops, &dlls), 1,
                   "a terminated function name past the DLL-name limit is stubbed, not refused");
    TEST_ASSERT_EQ(s_walk_writes, 2, "and both IAT slots are written");
    TEST_ASSERT_EQ(s_walk_last, 0x42, "the import after it still binds");
    for (i = 0x12002; i < WB_IMG; i++) img[i] = 'Z';
    s_walk_writes = 0;
    TEST_ASSERT_EQ(pe_walk_imports(img, WB_IMG, WB_DIR, 40, &ops, &dlls), -1,
                   "a name with no NUL before the image ends is refused");
    TEST_ASSERT_EQ(s_walk_writes, 0, "and nothing reaches the IAT");
    for (i = 0x12000; i < WB_IMG; i++) img[i] = 0;
    walk_put64(img + WB_INT + 8, 0);
    walk_put64(img + WB_INT, 0x40);

    /* The same for a DLL name: exactly PE_MAX_NAME_LEN characters reach
     * find_dll and bind; one more is refused before anything is written. */
    walk_put32(img + WB_DIR + 0x0C, 0x12000);
    for (i = 0; i < PE_MAX_NAME_LEN; i++) img[0x12000 + i] = 'k';
    s_walk_writes = 0;
    TEST_ASSERT_EQ(pe_walk_imports(img, WB_IMG, WB_DIR, 40, &ops, &dlls), 1,
                   "a terminated DLL name of the maximum length binds");
    TEST_ASSERT_EQ(s_walk_last, 0x42, "with its import resolved");
    img[0x12000 + PE_MAX_NAME_LEN] = 'k';
    s_walk_writes = 0;
    TEST_ASSERT_EQ(pe_walk_imports(img, WB_IMG, WB_DIR, 40, &ops, &dlls), -1,
                   "a DLL name one past the maximum length is refused");
    TEST_ASSERT_EQ(s_walk_writes, 0, "and nothing reaches the IAT");
    for (i = 0; i <= PE_MAX_NAME_LEN; i++) img[0x12000 + i] = 0;
    walk_put32(img + WB_DIR + 0x0C, 0x80);

    /* Lookup entries may share a hint/name record: 4,096 entries naming one
     * 4,000-character record read it once, and every slot is written. */
    for (i = 0; i < 4000; i++) img[0x12002 + i] = 'Z';
    for (i = 0; i < PE_MAX_THUNKS_PER_DLL; i++) walk_put64(img + WB_INT + i * 8, 0x12000);
    s_walk_writes = 0;
    TEST_ASSERT_EQ(pe_walk_imports(img, WB_IMG, WB_DIR, 40, &ops, &dlls), 0,
                   "entries sharing one long record load");
    TEST_ASSERT_EQ(s_walk_writes, PE_MAX_THUNKS_PER_DLL, "and every slot is written");

    /* Each name byte is read once a walk, however records are shared:
     * entries alternating between a long record and a suffix of it read the
     * record once, and every slot is written. */
    for (i = 0; i < PE_MAX_THUNKS_PER_DLL; i++)
        walk_put64(img + WB_INT + i * 8, (i & 1) ? 0x12040 : 0x12000);
    ops.ensure_readable = walk_ensure;     /* to count the name reads */
    s_walk_writes = 0;
    s_walk_name_calls = 0;
    TEST_ASSERT_EQ(pe_walk_imports(img, WB_IMG, WB_DIR, 40, &ops, &dlls), 0,
                   "a record and its suffix, alternating, load");
    TEST_ASSERT_EQ(s_walk_writes, PE_MAX_THUNKS_PER_DLL, "and every slot is written");
    TEST_ASSERT_EQ(s_walk_name_calls, 2u, "the DLL name and the record's page, each backed once");

    /* And two disjoint records, alternating: each is read once, whatever
     * their addresses (no cache slot for them to share). */
    for (i = 0; i < 4000; i++) img[0x12002 + i] = 0;
    for (i = 0; i < 2000; i++) {
        img[0x12002 + i] = 'Z';
        img[0x12802 + i] = 'Y';
    }
    for (i = 0; i < PE_MAX_THUNKS_PER_DLL; i++)
        walk_put64(img + WB_INT + i * 8, (i & 1) ? 0x12800 : 0x12000);
    s_walk_writes = 0;
    s_walk_name_calls = 0;
    TEST_ASSERT_EQ(pe_walk_imports(img, WB_IMG, WB_DIR, 40, &ops, &dlls), 0,
                   "two disjoint long records, alternating, load");
    TEST_ASSERT_EQ(s_walk_writes, PE_MAX_THUNKS_PER_DLL, "and every slot is written");
    TEST_ASSERT_EQ(s_walk_name_calls, 2u, "the DLL name, then both records' one page, checked once");
    ops.ensure_readable = (int (*)(void *, uint32_t, uint32_t))0;
    for (i = 1; i < PE_MAX_THUNKS_PER_DLL; i++) walk_put64(img + WB_INT + i * 8, 0);

    /* RVAs at the top of their range are refused, never wrapped into the
     * image: a name record at the largest 31-bit lookup RVA, then a DLL name
     * (a full 32-bit field) at 2^32 - 1. */
    walk_put64(img + WB_INT, 0x7FFFFFFEULL);
    TEST_ASSERT_EQ(pe_walk_imports(img, WB_IMG, WB_DIR, 40, &ops, &dlls), -1,
                   "a name record at the top of the lookup RVA range is refused");
    walk_put64(img + WB_INT, 0x12000ULL);
    {
        uint8_t saved[4];
        for (i = 0; i < 4; i++) saved[i] = img[WB_DIR + 0x0C + i];
        walk_put32(img + WB_DIR + 0x0C, 0xFFFFFFFFu);
        TEST_ASSERT_EQ(pe_walk_imports(img, WB_IMG, WB_DIR, 40, &ops, &dlls), -1,
                       "a DLL name RVA at 2^32 - 1 is refused");
        for (i = 0; i < 4; i++) img[WB_DIR + 0x0C + i] = saved[i];
    }
    for (i = 0; i < 0x1000; i++) img[0x12000 + i] = 0;

    /* Descriptors may share a DLL name: 52 of them naming one 2,000-character
     * name (104,052 bytes read in all, more than the image holds), each with
     * one ordinal import in its own IAT slot, all load. */
    for (i = 0; i < 2000; i++) img[0x12000 + i] = 'k';
    for (i = 0; i < 52; i++) {
        walk_put_desc(img, WB_DIR + i * 20, 0, WB_IAT + i * 16);
        walk_put32(img + WB_DIR + i * 20 + 0x0C, 0x12000);
        walk_put64(img + WB_IAT + i * 16, 0x8000000000000001ULL);
    }
    s_walk_writes = 0;
    TEST_ASSERT_EQ(pe_walk_imports(img, WB_IMG, WB_DIR, 52 * 20, &ops, &dlls), 0,
                   "52 descriptors sharing one long DLL name load (ordinals are stubbed)");
    TEST_ASSERT_EQ(dlls, 52u, "every descriptor is walked");
    TEST_ASSERT_EQ(s_walk_writes, 52u, "and every slot is written");
    for (i = 0; i < 53 * 20; i++) img[WB_DIR + i] = 0;
    for (i = 0; i < 52 * 16; i++) img[WB_IAT + i] = 0;
    for (i = 0; i < 2000; i++) img[0x12000 + i] = 0;
    walk_put_desc(img, WB_DIR, WB_INT, WB_IAT);

    /* An IAT slot over a name the walk has read is refused before it is
     * written: the slot at 0x40 holds the record the lookup table names. */
    walk_put64(img + WB_INT, 0x40);
    walk_put_desc(img, WB_DIR, WB_INT, 0x40);
    s_walk_writes = 0;
    TEST_ASSERT_EQ(pe_walk_imports(img, WB_IMG, WB_DIR, 40, &ops, &dlls), -1,
                   "an IAT slot over a name already read is refused");
    TEST_ASSERT_EQ(s_walk_writes, 0, "and the name is not written over");
    TEST_ASSERT(memcmp(img + 0x42, "ExitProcess", 12) == 0, "the name is intact");

    /* A lookup entry an IAT write has changed is not read: the first slot lies
     * over the second entry, and its stub (zero) would end the table there,
     * loading with the second import unbound. */
    walk_put64(img + WB_INT, 0x8000000000000001ULL);
    walk_put64(img + WB_INT + 8, 0x8000000000000002ULL);
    walk_put64(img + WB_INT + 16, 0);
    walk_put_desc(img, WB_DIR, WB_INT, WB_INT + 8);
    s_walk_writes = 0;
    TEST_ASSERT_EQ(pe_walk_imports(img, WB_IMG, WB_DIR, 40, &ops, &dlls), -1,
                   "a two-import table cut short by its own IAT write is refused");
    TEST_ASSERT_EQ(s_walk_writes, 1u, "after the one write that changed it");
    walk_put64(img + WB_INT + 8, 0);
    walk_put64(img + WB_INT, 0x40);
    walk_put_desc(img, WB_DIR, WB_INT, WB_IAT);

    /* The pages of bits are asked for only as the walk reaches a name: with
     * none to give, an image without imports still loads and one with a named
     * import is refused. */
    {
        pe_import_ops_t none = ops;
        none.name_seen_page = walk_no_seen_page;
        TEST_ASSERT_EQ(pe_walk_imports(img, WB_IMG, 0, 0, &none, &dlls), 0,
                       "no import directory asks for no page");
        TEST_ASSERT_EQ(pe_walk_imports(img, WB_IMG, WB_DIR, 40, &none, &dlls), -1,
                       "a name with no page to record it in refuses the walk");
    }

    walk_put64(img + WB_INT, 0x40);
    for (i = 0; i < 4000; i++) img[0x12002 + i] = 0;

    /* Empty names are malformed records, not missing exports; a nonempty unknown
     * name is still stubbed. */
    walk_put64(img + WB_INT, 0x200);          /* hint, then NUL at once */
    s_walk_writes = 0;
    TEST_ASSERT_EQ(pe_walk_imports(img, WB_IMG, WB_DIR, 40, &ops, &dlls), -1,
                   "an empty import name is refused");
    TEST_ASSERT_EQ(s_walk_writes, 0, "and nothing reaches the IAT");
    img[0x202] = 'Z';                         /* "Z": well formed, not exported */
    s_walk_writes = 0;
    TEST_ASSERT_EQ(pe_walk_imports(img, WB_IMG, WB_DIR, 40, &ops, &dlls), 0,
                   "an unknown nonempty name is stubbed");
    TEST_ASSERT_EQ(s_walk_last, PE_STUB_THUNK_ADDR, "with the stub in its IAT slot");
    img[0x202] = 0;
    walk_put64(img + WB_INT, 0x40);
    img[0x80] = 0;                            /* empty DLL name */
    TEST_ASSERT_EQ(pe_walk_imports(img, WB_IMG, WB_DIR, 40, &ops, &dlls), -1,
                   "an empty DLL name is refused");
    img[0x80] = 'k';

    /* A present table with a declared size of 0 is still walked. */
    s_walk_writes = 0;
    TEST_ASSERT_EQ(pe_walk_imports(img, WB_IMG, WB_DIR, 0, &ops, &dlls), 1,
                   "a nonzero import RVA with size 0 is walked");
    TEST_ASSERT_EQ(s_walk_writes, 1, "and its import is installed");

    /* A descriptor with exactly one of Name and FirstThunk zero is refused,
     * with nothing written. */
    walk_put32(img + WB_DIR + 0x0C, 0);       /* Name 0, FirstThunk live */
    s_walk_writes = 0;
    TEST_ASSERT_EQ(pe_walk_imports(img, WB_IMG, WB_DIR, 40, &ops, &dlls), -1,
                   "a live descriptor with a zero Name is refused");
    TEST_ASSERT_EQ(s_walk_writes, 0, "and nothing reaches the IAT");
    walk_put_desc(img, WB_DIR, WB_INT, 0);    /* Name live, FirstThunk 0 */
    TEST_ASSERT_EQ(pe_walk_imports(img, WB_IMG, WB_DIR, 40, &ops, &dlls), -1,
                   "a live descriptor with a zero FirstThunk is refused");
    TEST_ASSERT_EQ(s_walk_writes, 0, "and nothing is written at RVA 0");
    walk_put_desc(img, WB_DIR, WB_INT, WB_IAT);

    /* The declared size bounds nothing: a complete list whose declaration runs
     * past the image loads; a list truncated by the image end does not. */
    TEST_ASSERT_EQ(pe_walk_imports(img, WB_IMG, WB_DIR, 0xFFFFFFFFu, &ops, &dlls), 1,
                   "a complete list with an oversized declared size loads");

    /* The descriptor list: PE_MAX_IMPORT_DLLS then a terminator loads; one more
     * live descriptor, or a list with no terminator inside the image, is refused. */
    for (i = 0; i < PE_MAX_IMPORT_DLLS; i++) walk_put_desc(img, WB_DIR + i * 20, WB_INT, WB_IAT);
    TEST_ASSERT_EQ(pe_walk_imports(img, WB_IMG, WB_DIR, 20, &ops, &dlls), (int)PE_MAX_IMPORT_DLLS,
                   "exactly the descriptor cap loads, read past a short declared size");
    TEST_ASSERT_EQ(dlls, PE_MAX_IMPORT_DLLS, "every DLL walked");
    walk_put_desc(img, WB_DIR + PE_MAX_IMPORT_DLLS * 20, WB_INT, WB_IAT);
    TEST_ASSERT_EQ(pe_walk_imports(img, WB_IMG, WB_DIR, 20, &ops, &dlls), -1,
                   "one descriptor past the cap is refused");
    walk_put_desc(img, WB_IMG - 20, WB_INT, WB_IAT);
    TEST_ASSERT_EQ(pe_walk_imports(img, WB_IMG, WB_IMG - 20, 20, &ops, &dlls), -1,
                   "a descriptor list with no terminator in the image is refused");

    /* The thunk budget: SizeOfImage / 8 imports per walk, by name or ordinal.
     * Descriptors sharing one 900-entry ordinal table and one IAT replay its
     * writes; in a 16 KiB image (2,048 imports) two load and three are
     * refused after exactly the budget's writes. */
    for (i = 0; i < 0x4000; i++) img[i] = 0;
    memcpy(img + 0x80, "kernel32.dll", 13);
    for (i = 0; i < 900; i++) walk_put64(img + 0x200 + i * 8, PE_ORDINAL_FLAG64 | 1u);
    walk_put_desc(img, 0x100, 0x200, 0x2000);
    walk_put_desc(img, 0x114, 0x200, 0x2000);
    s_walk_writes = 0;
    TEST_ASSERT_EQ(pe_walk_imports(img, 0x4000, 0x100, 40, &ops, &dlls), 0,
                   "two descriptors sharing an ordinal table fit the thunk budget");
    TEST_ASSERT_EQ(s_walk_writes, 1800, "and write every slot of both");
    walk_put_desc(img, 0x128, 0x200, 0x2000);
    s_walk_writes = 0;
    TEST_ASSERT_EQ(pe_walk_imports(img, 0x4000, 0x100, 60, &ops, &dlls), -1,
                   "a third replay of the table exceeds the thunk budget and is refused");
    TEST_ASSERT_EQ(s_walk_writes, 0x4000 / 8, "after exactly the budget's writes");
    pmm_free_contiguous(img_phys, img_pages);
}

static void test_pe_import_struct_sizes(void)
{
    TEST_ASSERT_EQ(sizeof(pe_import_descriptor_t), 20, "pe_import_descriptor_t == 20 bytes");
    TEST_ASSERT_EQ(sizeof(pe_export_entry_t), 16, "pe_export_entry_t == 16 bytes");
    TEST_ASSERT_EQ(sizeof(pe_thunk_data64_t), 8, "pe_thunk_data64_t == 8 bytes");
    TEST_ASSERT_EQ(sizeof(pe_base_reloc_block_t), 8, "pe_base_reloc_block_t == 8 bytes");
    TEST_ASSERT_EQ(sizeof(pe_base_reloc_entry_t), 2, "pe_base_reloc_entry_t == 2 bytes");
}

static void test_pe_reloc_and_thunk_helpers(void)
{
    /* Synthetic relocation block and 64-bit thunks at a guaranteed odd address
     * (_Alignas(8) + 1) to verify PE_FIELD + le*_at byte-safe decoding. */
    _Alignas(8) uint8_t raw[31] = {
        0xAA,                                           /* +0: 1-byte misalignment pad */
        0x00, 0x20, 0x00, 0x00,                         /* +1: VirtualAddress = 0x2000 */
        0x0C, 0x00, 0x00, 0x00,                         /* +5: SizeOfBlock = 12 (8 + 2*2) */
        0x38, 0xA2,                                     /* +9: entry 0: DIR64 (0xA), off 0x238 */
        0x00, 0x00,                                     /* +11: entry 1: ABSOLUTE (0x0), off 0 */
        0x2A, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x80, /* +13: ordinal thunk (bit 63 + 42) */
        0x56, 0x34, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, /* +21: name-RVA thunk (0x3456) */
        0x00, 0x00                                      /* +29: tail pad */
    };
    const uint8_t *blk = raw + 1;
    uint32_t page_rva = le32_at(PE_FIELD(blk, pe_base_reloc_block_t, VirtualAddress));
    uint32_t blk_size = le32_at(PE_FIELD(blk, pe_base_reloc_block_t, SizeOfBlock));
    pe_base_reloc_entry_t e0 = le16_at(blk + PE_RELOC_BLOCK_HDR_SIZE);
    pe_base_reloc_entry_t e1 = le16_at(blk + PE_RELOC_BLOCK_HDR_SIZE + PE_RELOC_ENTRY_SIZE);
    pe_thunk_data64_t ord_thunk;
    pe_thunk_data64_t name_thunk;

    TEST_ASSERT_EQ(((uintptr_t)blk) & 1U, 1U, "fixture pointer is guaranteed unaligned");
    TEST_ASSERT_EQ(page_rva, 0x2000U, "reloc block VirtualAddress decoded");
    TEST_ASSERT_EQ(blk_size, 12U, "reloc block SizeOfBlock decoded");
    TEST_ASSERT_EQ((blk_size - PE_RELOC_BLOCK_HDR_SIZE) / PE_RELOC_ENTRY_SIZE, 2U,
                   "reloc entry count matches block size");
    TEST_ASSERT_EQ(PE_RELOC_TYPE(e0), IMAGE_REL_BASED_DIR64, "entry 0 type is DIR64");
    TEST_ASSERT_EQ(PE_RELOC_OFFSET(e0), 0x238U, "entry 0 offset is 0x238");
    TEST_ASSERT_EQ(PE_RELOC_TYPE(e1), IMAGE_REL_BASED_ABSOLUTE, "entry 1 type is ABSOLUTE");
    TEST_ASSERT_EQ(PE_RELOC_OFFSET(e1), 0U, "entry 1 offset is 0");

    ord_thunk.Ordinal = le64_at(raw + 13);
    name_thunk.AddressOfData = le64_at(raw + 21);
    TEST_ASSERT((ord_thunk.Ordinal & PE_ORDINAL_FLAG64) != 0,
                "literal bit-63 thunk decodes as ordinal import");
    TEST_ASSERT_EQ(ord_thunk.Ordinal & 0xFFFFULL, 42ULL,
                   "literal ordinal thunk value is 42");
    TEST_ASSERT((name_thunk.AddressOfData & PE_ORDINAL_FLAG64) == 0,
                "literal flag-clear thunk decodes as name-RVA import");
    TEST_ASSERT_EQ(name_thunk.AddressOfData, 0x3456ULL,
                   "literal name-RVA thunk value is 0x3456");
}

/* ---- EIF loader tests ---- */

static void test_eif_bad_magic(void)
{
    uint8_t bad[] = { 0xDE, 0xAD, 0xBE, 0xEF, 0,0,0,0,0,0,0,0,0,0,0,0,
                      0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
                      0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0 };
    uint64_t entry = eif_load(bad, sizeof(bad));
    TEST_ASSERT_EQ(entry, 0, "eif_load rejects bad magic");
}

static void test_eif_too_small(void)
{
    uint8_t small[] = { 'E', 'I', 'F', '!' };
    uint64_t entry = eif_load(small, sizeof(small));
    TEST_ASSERT_EQ(entry, 0, "eif_load rejects data smaller than header");
}

static void test_eif_struct_sizes(void)
{
    TEST_ASSERT_EQ(sizeof(eif_header_t), 64, "eif_header_t == 64 bytes");
    TEST_ASSERT_EQ(sizeof(eif_segment_t), 32, "eif_segment_t == 32 bytes");
    TEST_ASSERT_EQ(sizeof(eif_import_t), 8, "eif_import_t == 8 bytes");
}

static void test_eif_constants(void)
{
    TEST_ASSERT_EQ(EIF_FLAG_SIGNED, 8, "EIF_FLAG_SIGNED == 8");
    TEST_ASSERT_EQ(EIF_MAX_IMPORTS, EIF_DISPATCH_TABLE_MAX,
                   "EIF_MAX_IMPORTS == EIF_DISPATCH_TABLE_MAX");
}

/* Lay down a minimal valid EIF header (magic/version/arch, everything else
 * zeroed) into buf. Each rule-6/7/8 rejection test below corrupts exactly one
 * field; every one rejects during eif_validate or pass 1 of the segment walk,
 * so none reach the pass-2 copy -- no user frame or PMM state is mutated. */
static void eif_test_build_header(uint8_t *buf, uint64_t size)
{
    eif_header_t *h = (eif_header_t *)buf;
    uint64_t k;
    for (k = 0; k < size; k++)
        buf[k] = 0;
    h->magic = EIF_MAGIC;
    h->version = EIF_VERSION;
    h->arch = EIF_ARCH_X86_64;
    h->load_base = 0;
}

/* Rule 6: segment_count above the loader cap is rejected before the table is
 * walked. */
static void test_eif_reject_too_many_segments(void)
{
    uint8_t buf[64];
    eif_header_t *h = (eif_header_t *)buf;
    eif_test_build_header(buf, sizeof(buf));
    TEST_KLOG_SUPPRESS("eif");
    h->segment_count = EIF_MAX_SEGMENTS + 1;
    h->segment_offset = sizeof(eif_header_t);
    TEST_ASSERT_EQ(eif_load(buf, sizeof(buf)), 0,
                   "eif_load rejects segment_count over EIF_MAX_SEGMENTS");
}

/* Rule 6: import_count above the loader cap is rejected before the table is
 * walked (and before it could overrun the dispatch table it writes). */
static void test_eif_reject_too_many_imports(void)
{
    uint8_t buf[64];
    eif_header_t *h = (eif_header_t *)buf;
    eif_test_build_header(buf, sizeof(buf));
    TEST_KLOG_SUPPRESS("eif");
    h->segment_count = 0;
    h->import_count = EIF_MAX_IMPORTS + 1;
    h->import_offset = sizeof(eif_header_t);
    TEST_ASSERT_EQ(eif_load(buf, sizeof(buf)), 0,
                   "eif_load rejects import_count over EIF_MAX_IMPORTS");
}

/* Rule 8: a metadata_offset pointing past the end of an unsigned file is
 * rejected (its range [metadata_offset, file_size) would be empty/OOB). */
static void test_eif_reject_metadata_out_of_bounds(void)
{
    uint8_t buf[64];
    eif_header_t *h = (eif_header_t *)buf;
    eif_test_build_header(buf, sizeof(buf));
    TEST_KLOG_SUPPRESS("eif");
    h->metadata_offset = sizeof(buf) + 0x1000;  /* past EOF, unsigned file */
    TEST_ASSERT_EQ(eif_load(buf, sizeof(buf)), 0,
                   "eif_load rejects metadata_offset past end of file");
}

/* Rule 7: segments must be sorted by ascending, non-overlapping vaddr. Two
 * BSS-only segments (file_size 0) at the same vaddr are individually valid but
 * overlap; rejected in pass 1 before any copy. */
static void test_eif_reject_unsorted_segments(void)
{
    uint8_t buf[128];  /* 64-byte header + two 32-byte segment entries */
    eif_header_t *h = (eif_header_t *)buf;
    eif_segment_t *seg;
    eif_test_build_header(buf, sizeof(buf));
    TEST_KLOG_SUPPRESS("eif");
    h->segment_count = 2;
    h->segment_offset = sizeof(eif_header_t);
    seg = (eif_segment_t *)(buf + sizeof(eif_header_t));
    seg[0].vaddr = USER_ELF_BASE; seg[0].file_offset = 0;
    seg[0].file_size = 0; seg[0].mem_size = 0x1000; seg[0].flags = EIF_SEG_READ;
    seg[1].vaddr = USER_ELF_BASE; seg[1].file_offset = 0;
    seg[1].file_size = 0; seg[1].mem_size = 0x1000; seg[1].flags = EIF_SEG_READ;
    TEST_ASSERT_EQ(eif_load(buf, sizeof(buf)), 0,
                   "eif_load rejects non-ascending/overlapping segments");
}

static int eif_test_no_import(uint32_t id)
{
    (void)id;
    return 0;
}

static void test_eif_reject_segment_in_stack(void)
{
    uint8_t buf[96];
    eif_header_t *h = (eif_header_t *)buf;
    eif_segment_t *seg = (eif_segment_t *)(buf + sizeof(eif_header_t));
    static eif_check_result_t chk;

    eif_test_build_header(buf, sizeof(buf));
    h->segment_count = 1;
    h->segment_offset = sizeof(eif_header_t);
    h->entry_point = seg->vaddr = USER_IMAGE_END - 0x1000u;
    seg->mem_size = 0x1000; seg->flags = EIF_SEG_READ | EIF_SEG_EXEC;
    TEST_ASSERT_EQ(eif_check(buf, sizeof(buf), eif_test_no_import, &chk), 1,
                   "a segment that ends where the stack starts");
    TEST_KLOG_SUPPRESS("eif");
    seg->mem_size = 0x1001;
    TEST_ASSERT_EQ(eif_check(buf, sizeof(buf), eif_test_no_import, &chk), 0, "one byte into the stack");
    h->entry_point = seg->vaddr = USER_IMAGE_END;
    seg->mem_size = 0x1000;
    TEST_ASSERT_EQ(eif_check(buf, sizeof(buf), eif_test_no_import, &chk), 0, "all of it in the stack");
}

/* Atomicity (validation precedes mutation): a file with a VALID segment but an
 * out-of-range entry point is rejected in the validation phase, before any
 * segment is copied -- so a failed exec cannot overwrite the prior image. */
static void test_eif_reject_bad_entry_valid_segments(void)
{
    uint8_t buf[96];  /* 64-byte header + one 32-byte segment */
    eif_header_t *h = (eif_header_t *)buf;
    eif_segment_t *seg;
    eif_test_build_header(buf, sizeof(buf));
    TEST_KLOG_SUPPRESS("eif");
    h->segment_count = 1;
    h->segment_offset = sizeof(eif_header_t);
    h->entry_point = USER_ELF_END + 0x1000;  /* out of user range */
    seg = (eif_segment_t *)(buf + sizeof(eif_header_t));
    seg->vaddr = USER_ELF_BASE; seg->file_offset = 0;
    seg->file_size = 0; seg->mem_size = 0x1000; seg->flags = EIF_SEG_READ;
    TEST_ASSERT_EQ(eif_load(buf, sizeof(buf)), 0,
                   "eif_load rejects out-of-range entry point with valid segments");
}

/* Atomicity: a file with a VALID segment but an out-of-range REQUIRED import is
 * rejected in the validation phase (imports are validated before the copy). */
static void test_eif_reject_bad_import_valid_segments(void)
{
    uint8_t buf[104];  /* header + one segment + one import */
    eif_header_t *h = (eif_header_t *)buf;
    eif_segment_t *seg;
    eif_import_t *imp;
    eif_test_build_header(buf, sizeof(buf));
    TEST_KLOG_SUPPRESS("eif");
    h->segment_count = 1;
    h->segment_offset = sizeof(eif_header_t);
    h->import_count = 1;
    h->import_offset = sizeof(eif_header_t) + sizeof(eif_segment_t);
    h->entry_point = USER_ELF_BASE;  /* entry_va valid; isolates the import fail */
    seg = (eif_segment_t *)(buf + sizeof(eif_header_t));
    seg->vaddr = USER_ELF_BASE; seg->file_offset = 0;
    seg->file_size = 0; seg->mem_size = 0x1000; seg->flags = EIF_SEG_READ;
    imp = (eif_import_t *)(buf + sizeof(eif_header_t) + sizeof(eif_segment_t));
    /* SSDT_MAIN_MAX (0x400) is the FIRST id past the main table -- ssdt_dispatch
     * cannot reach it, so a required import here must be rejected before mutation
     * (the index-mask 0x0FFF bound would have wrongly accepted it). */
    imp->syscall_id = SSDT_MAIN_MAX;
    imp->flags = 0;                          /* required (not OPTIONAL) */
    TEST_ASSERT_EQ(eif_load(buf, sizeof(buf)), 0,
                   "eif_load rejects out-of-range required import with valid segments");
}

/* Rule 3 canonical order: an unsigned file (SIGNED flag clear) must have
 * signature_offset == 0. A non-zero signature_offset on an unsigned file is
 * rejected so it cannot truncate its own metadata range. */
static void test_eif_reject_unsigned_with_signature(void)
{
    uint8_t buf[64];
    eif_header_t *h = (eif_header_t *)buf;
    eif_test_build_header(buf, sizeof(buf));
    TEST_KLOG_SUPPRESS("eif");
    /* EIF_FLAG_SIGNED intentionally NOT set */
    h->signature_offset = 32;  /* non-zero, in-file */
    TEST_ASSERT_EQ(eif_load(buf, sizeof(buf)), 0,
                   "eif_load rejects unsigned file with non-zero signature_offset");
}

/* ---- Compressed-segment decompression ----
 * eif_decompress_segment decodes and checks one segment for eif_load; it writes
 * only into the caller's dst, so these write no user memory. */

/* A valid LZ4 stream round-trips to the exact declared size and bytes. */
static void test_eif_decompress_roundtrip(void)
{
    static const uint8_t plain[64] =
        "The quick brown fox jumps over the lazy dog -- LZ4 round trip.";
    uint8_t comp[128];
    uint8_t out[64];
    int csize, k, ok = 1;
    csize = lz4_compress(plain, sizeof(plain), comp, sizeof(comp));
    TEST_ASSERT(csize > 0, "lz4_compress produced a stream");
    TEST_ASSERT_EQ(eif_decompress_segment(comp, (uint32_t)csize, out,
                                          sizeof(out), sizeof(plain)), 1,
                   "eif_decompress_segment accepts a valid stream at exact size");
    for (k = 0; k < (int)sizeof(plain); k++)
        if (out[k] != plain[k]) ok = 0;
    TEST_ASSERT(ok, "decompressed bytes match the original");
}

/* A corrupt stream is rejected (LZ4_decompress_safe returns negative). */
static void test_eif_decompress_reject_corrupt(void)
{
    static const uint8_t garbage[16] = {
        0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
        0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    uint8_t out[64];
    TEST_ASSERT_EQ(eif_decompress_segment(garbage, sizeof(garbage),
                                          out, sizeof(out), 64), 0,
                   "eif_decompress_segment rejects a corrupt stream");
}

/* A valid stream whose real output size != the declared mem_size is rejected. */
static void test_eif_decompress_reject_size_mismatch(void)
{
    static const uint8_t plain[32] = "hello compressed world 12345678";
    uint8_t comp[128];
    uint8_t out[64];
    int csize = lz4_compress(plain, sizeof(plain), comp, sizeof(comp));
    TEST_ASSERT(csize > 0, "compress ok");
    TEST_ASSERT_EQ(eif_decompress_segment(comp, (uint32_t)csize, out,
                                          sizeof(out), sizeof(plain) + 1), 0,
                   "eif_decompress_segment rejects a size that lies about the stream");
}

/* src_size==0 is a pure-BSS segment: ok iff expect==0. */
static void test_eif_decompress_pure_bss(void)
{
    uint8_t out[8];
    TEST_ASSERT_EQ(eif_decompress_segment((const uint8_t *)0, 0, out, sizeof(out), 0), 1,
                   "src_size==0 && expect==0 succeeds (pure BSS)");
    TEST_ASSERT_EQ(eif_decompress_segment((const uint8_t *)0, 0, out, sizeof(out), 4), 0,
                   "src_size==0 && expect>0 fails");
}

/* dst_cap < expect is rejected before any decode, with no overflow. */
static void test_eif_decompress_reject_small_cap(void)
{
    static const uint8_t plain[40] = "capacity guard payload 0123456789abcdef!";
    uint8_t comp[128];
    uint8_t out[16];   /* deliberately smaller than the decompressed size */
    int csize = lz4_compress(plain, sizeof(plain), comp, sizeof(comp));
    TEST_ASSERT(csize > 0, "compress ok");
    TEST_ASSERT_EQ(eif_decompress_segment(comp, (uint32_t)csize, out,
                                          sizeof(out), sizeof(plain)), 0,
                   "dst_cap < expect is rejected without overflow");
}

/* Entry point must land inside a loaded EXECUTABLE segment, not merely the user
 * window (shared identity-mapped range may hold stale residue). A read-only
 * segment covering the entry VA is rejected. */
static void test_eif_reject_entry_not_in_exec_segment(void)
{
    uint8_t buf[96];  /* header + one segment */
    eif_header_t *h = (eif_header_t *)buf;
    eif_segment_t *seg;
    eif_test_build_header(buf, sizeof(buf));
    TEST_KLOG_SUPPRESS("eif");
    h->segment_count = 1;
    h->segment_offset = sizeof(eif_header_t);
    h->entry_point = USER_ELF_BASE;  /* lands in the segment below */
    seg = (eif_segment_t *)(buf + sizeof(eif_header_t));
    seg->vaddr = USER_ELF_BASE; seg->file_offset = 0;
    seg->file_size = 0; seg->mem_size = 0x1000;
    seg->flags = EIF_SEG_READ;  /* NOT executable */
    TEST_ASSERT_EQ(eif_load(buf, sizeof(buf)), 0,
                   "eif_load rejects entry point not inside an executable segment");
}

/* A required import to an in-range SSDT slot that is still the not-implemented
 * stub is rejected (availability means registered, not merely in range). */
static void test_eif_reject_unregistered_import(void)
{
    uint8_t buf[104];  /* header + segment + import */
    eif_header_t *h = (eif_header_t *)buf;
    eif_segment_t *seg;
    eif_import_t *imp;
    const SSDT_TABLE *tbl = ssdt_get_table(SSDT_TABLE_MAIN);
    uint32_t unreg = SSDT_MAIN_MAX;  /* sentinel: none found */
    uint32_t k;

    /* Find an in-range main-SSDT slot that is still the stub. */
    if (tbl && tbl->handlers) {
        for (k = SSDT_MAIN_MAX; k-- > 0; ) {
            if (tbl->handlers[k] == ssdt_stub_not_implemented) { unreg = k; break; }
        }
    }
    if (unreg == SSDT_MAIN_MAX) {
        TEST_SKIP("no unregistered main-SSDT slot available");
        return;
    }

    eif_test_build_header(buf, sizeof(buf));
    TEST_KLOG_SUPPRESS("eif");
    h->segment_count = 1;
    h->segment_offset = sizeof(eif_header_t);
    h->import_count = 1;
    h->import_offset = sizeof(eif_header_t) + sizeof(eif_segment_t);
    h->entry_point = USER_ELF_BASE;
    seg = (eif_segment_t *)(buf + sizeof(eif_header_t));
    seg->vaddr = USER_ELF_BASE; seg->file_offset = 0;
    seg->file_size = 0; seg->mem_size = 0x1000; seg->flags = EIF_SEG_EXEC;
    imp = (eif_import_t *)(buf + sizeof(eif_header_t) + sizeof(eif_segment_t));
    imp->syscall_id = unreg;  /* in range but unregistered */
    imp->flags = 0;           /* required */
    TEST_ASSERT_EQ(eif_load(buf, sizeof(buf)), 0,
                   "eif_load rejects required import to an unregistered in-range slot");
}

/* Canonical section order (spec rule 2): placing the import table before the
 * segment table is rejected even though each table is individually in-bounds. */
static void test_eif_reject_out_of_order_sections(void)
{
    uint8_t buf[104];  /* header + import table + segment table */
    eif_header_t *h = (eif_header_t *)buf;
    eif_test_build_header(buf, sizeof(buf));
    TEST_KLOG_SUPPRESS("eif");
    h->import_count = 1;
    h->segment_count = 1;
    h->import_offset = sizeof(eif_header_t);                          /* 64 */
    h->segment_offset = sizeof(eif_header_t) + sizeof(eif_import_t);  /* 72 */
    TEST_ASSERT_EQ(eif_load(buf, sizeof(buf)), 0,
                   "eif_load rejects sections in non-canonical order");
}

/* Canonical order (spec rule 2): segment DATA must sit after all tables. A
 * segment whose file range points back into the segment table is rejected even
 * though the range is in-bounds against EOF. */
static void test_eif_reject_segment_data_over_table(void)
{
    uint8_t buf[96];  /* header + one 32-byte segment (tables_end = 96) */
    eif_header_t *h = (eif_header_t *)buf;
    eif_segment_t *seg;
    eif_test_build_header(buf, sizeof(buf));
    TEST_KLOG_SUPPRESS("eif");
    h->segment_count = 1;
    h->segment_offset = sizeof(eif_header_t);
    h->entry_point = USER_ELF_BASE;
    seg = (eif_segment_t *)(buf + sizeof(eif_header_t));
    seg->vaddr = USER_ELF_BASE;
    seg->file_offset = sizeof(eif_header_t);  /* 64 -- inside the segment table */
    seg->file_size = 8;                       /* non-empty file data */
    seg->mem_size = 0x1000; seg->flags = EIF_SEG_EXEC;
    TEST_ASSERT_EQ(eif_load(buf, sizeof(buf)), 0,
                   "eif_load rejects segment data overlapping a table");
}

/* Rule 2: an ABSENT table (count 0) must carry offset 0. A zero-count import
 * table with a non-zero offset would skip the canonical-order cursor -- reject. */
static void test_eif_reject_absent_table_nonzero_offset(void)
{
    uint8_t buf[96];  /* header + one 32-byte segment */
    eif_header_t *h = (eif_header_t *)buf;
    eif_segment_t *seg;
    eif_test_build_header(buf, sizeof(buf));
    TEST_KLOG_SUPPRESS("eif");
    h->segment_count = 1;
    h->segment_offset = sizeof(eif_header_t);
    h->entry_point = USER_ELF_BASE;
    h->import_count = 0;                       /* absent import table ... */
    h->import_offset = sizeof(eif_header_t);   /* ... but non-zero offset -> reject */
    seg = (eif_segment_t *)(buf + sizeof(eif_header_t));
    seg->vaddr = USER_ELF_BASE;
    seg->file_size = 0; seg->mem_size = 0x1000; seg->flags = EIF_SEG_EXEC;
    TEST_ASSERT_EQ(eif_load(buf, sizeof(buf)), 0,
                   "eif_load rejects a zero-count table with a non-zero offset");
}

/* The segment `reserved` field must be 0 -- a crafted binary that sets it is
 * rejected (spec compliance on untrusted disk-sourced data). */
static void test_eif_reject_segment_reserved_nonzero(void)
{
    uint8_t buf[96];
    eif_header_t *h = (eif_header_t *)buf;
    eif_segment_t *seg;
    eif_test_build_header(buf, sizeof(buf));
    TEST_KLOG_SUPPRESS("eif");
    h->segment_count = 1;
    h->segment_offset = sizeof(eif_header_t);
    h->entry_point = USER_ELF_BASE;
    seg = (eif_segment_t *)(buf + sizeof(eif_header_t));
    seg->vaddr = USER_ELF_BASE;
    seg->file_size = 0; seg->mem_size = 0x1000; seg->flags = EIF_SEG_EXEC;
    seg->reserved = 1;                          /* must be 0 -> reject */
    TEST_ASSERT_EQ(eif_load(buf, sizeof(buf)), 0,
                   "eif_load rejects a segment with a non-zero reserved field");
}

/* API-version gate (spec rule 4): an EIF requiring a NEWER OS API version than
 * the loader provides is rejected. The fixture is otherwise VALID (a page-aligned
 * executable segment), so ONLY the too-new api_version causes rejection -- remove
 * the gate and this fixture would proceed to load. Rejection fires at the early
 * api_version check, before any segment copy, so no real user memory is touched.
 * (The accept path api_version<=current is not unit-tested: a successful load
 * memcpys into the identity-mapped 0x800000 user range, which this harness
 * avoids -- all EIF tests are rejection-only.) */
static void test_eif_reject_api_version_too_new(void)
{
    uint8_t buf[104];  /* header(64) + one 32-byte segment + 8 bytes file data */
    eif_header_t *h = (eif_header_t *)buf;
    eif_segment_t *seg;
    eif_test_build_header(buf, sizeof(buf));
    TEST_KLOG_SUPPRESS("eif");
    h->api_version = EIF_CURRENT_API_VERSION + 1;   /* needs a newer OS -> reject */
    h->segment_count = 1;
    h->segment_offset = sizeof(eif_header_t);
    h->entry_point = USER_ELF_BASE;
    seg = (eif_segment_t *)(buf + sizeof(eif_header_t));
    seg->vaddr = USER_ELF_BASE;
    seg->file_offset = sizeof(eif_header_t) + sizeof(eif_segment_t);  /* 96 */
    seg->file_size = 8; seg->mem_size = 0x1000; seg->flags = EIF_SEG_READ | EIF_SEG_EXEC;
    TEST_ASSERT_EQ(eif_load(buf, sizeof(buf)), 0,
                   "eif_load rejects an otherwise-valid binary requiring a newer API version");
}

/* ---- EIF metadata parser -- pure, no mutation, safe to call directly ---- */

static int meta_streq(const char *a, const char *b)
{
    uint32_t i = 0;
    while (a[i] && b[i]) {
        if (a[i] != b[i])
            return 0;
        i++;
    }
    return a[i] == b[i];
}

static void meta_put_u32(uint8_t *buf, uint32_t pos, uint32_t v)
{
    buf[pos]     = (uint8_t)v;
    buf[pos + 1] = (uint8_t)(v >> 8);
    buf[pos + 2] = (uint8_t)(v >> 16);
    buf[pos + 3] = (uint8_t)(v >> 24);
}

/* Append one [key_len][key][val_len][val] record; return the new position. */
static uint32_t meta_put_kv(uint8_t *buf, uint32_t pos,
                            const char *key, const char *val)
{
    uint32_t kl = 0, vl = 0, i;
    while (key[kl]) kl++;
    while (val[vl]) vl++;
    meta_put_u32(buf, pos, kl); pos += 4;
    for (i = 0; i < kl; i++) buf[pos++] = (uint8_t)key[i];
    meta_put_u32(buf, pos, vl); pos += 4;
    for (i = 0; i < vl; i++) buf[pos++] = (uint8_t)val[i];
    return pos;
}

/* Well-formed name/version/author records populate the decode struct. */
static void test_eif_metadata_parsed(void)
{
    uint8_t buf[256];
    eif_header_t *h = (eif_header_t *)buf;
    eif_metadata_t meta;
    uint32_t pos;
    eif_test_build_header(buf, sizeof(buf));
    h->metadata_offset = sizeof(eif_header_t);
    pos = sizeof(eif_header_t);
    pos = meta_put_kv(buf, pos, "name", "hello");
    pos = meta_put_kv(buf, pos, "version", "1.0");
    pos = meta_put_kv(buf, pos, "author", "acme");
    meta_put_u32(buf, pos, 0);   /* key_len==0 terminator */
    TEST_ASSERT_EQ(eif_parse_metadata(buf, sizeof(buf), h, &meta), 1,
                   "eif_parse_metadata accepts well-formed metadata");
    TEST_ASSERT(meta_streq(meta.name, "hello"), "metadata name parsed");
    TEST_ASSERT(meta_streq(meta.version, "1.0"), "metadata version parsed");
    TEST_ASSERT(meta_streq(meta.author, "acme"), "metadata author parsed");
}

/* A value length that runs past the metadata range end is rejected. */
static void test_eif_metadata_reject_truncated(void)
{
    uint8_t buf[128];
    eif_header_t *h = (eif_header_t *)buf;
    eif_metadata_t meta;
    uint32_t pos = sizeof(eif_header_t), i;
    eif_test_build_header(buf, sizeof(buf));
    TEST_KLOG_SUPPRESS("eif");
    h->metadata_offset = sizeof(eif_header_t);
    meta_put_u32(buf, pos, 4); pos += 4;                 /* key_len = 4 */
    for (i = 0; i < 4; i++) buf[pos++] = (uint8_t)"name"[i];
    meta_put_u32(buf, pos, 100); pos += 4;               /* val_len past end */
    TEST_ASSERT_EQ(eif_parse_metadata(buf, pos + 8, h, &meta), 0,
                   "eif_parse_metadata rejects value length past range end");
}

/* metadata_offset==0 is a valid no-metadata binary; out is all-zero. */
static void test_eif_metadata_absent_ok(void)
{
    uint8_t buf[64];
    eif_header_t *h = (eif_header_t *)buf;
    eif_metadata_t meta;
    eif_test_build_header(buf, sizeof(buf));
    h->metadata_offset = 0;
    TEST_ASSERT_EQ(eif_parse_metadata(buf, sizeof(buf), h, &meta), 1,
                   "eif_parse_metadata accepts metadata_offset==0");
    TEST_ASSERT_EQ(meta.name[0], 0, "absent metadata yields empty name");
    TEST_ASSERT_EQ(meta.build_id_len, 0, "absent metadata yields no build_id");
}

/* More than EIF_MAX_METADATA_RECORDS records is rejected before mutation. */
static void test_eif_metadata_reject_over_cap(void)
{
    uint8_t buf[1024];
    eif_header_t *h = (eif_header_t *)buf;
    eif_metadata_t meta;
    uint32_t pos = sizeof(eif_header_t), i;
    eif_test_build_header(buf, sizeof(buf));
    TEST_KLOG_SUPPRESS("eif");
    h->metadata_offset = sizeof(eif_header_t);
    for (i = 0; i < EIF_MAX_METADATA_RECORDS + 1; i++) {
        meta_put_u32(buf, pos, 1); pos += 4;   /* key_len = 1 (unknown key) */
        buf[pos++] = 'x';
        meta_put_u32(buf, pos, 0); pos += 4;   /* val_len = 0 */
    }
    TEST_ASSERT_EQ(eif_parse_metadata(buf, pos + 8, h, &meta), 0,
                   "eif_parse_metadata rejects over-cap record count");
}

/* build_id is a raw byte blob: length captured, bytes copied verbatim. */
static void test_eif_metadata_build_id(void)
{
    uint8_t buf[128];
    eif_header_t *h = (eif_header_t *)buf;
    eif_metadata_t meta;
    uint32_t pos = sizeof(eif_header_t), i;
    static const uint8_t bid[4] = { 0xDE, 0xAD, 0xBE, 0xEF };
    eif_test_build_header(buf, sizeof(buf));
    h->metadata_offset = sizeof(eif_header_t);
    meta_put_u32(buf, pos, 8); pos += 4;
    for (i = 0; i < 8; i++) buf[pos++] = (uint8_t)"build_id"[i];
    meta_put_u32(buf, pos, 4); pos += 4;
    for (i = 0; i < 4; i++) buf[pos++] = bid[i];
    meta_put_u32(buf, pos, 0);   /* terminator */
    TEST_ASSERT_EQ(eif_parse_metadata(buf, sizeof(buf), h, &meta), 1,
                   "eif_parse_metadata accepts a build_id record");
    TEST_ASSERT_EQ(meta.build_id_len, 4, "build_id length captured");
    TEST_ASSERT_EQ(meta.build_id[0], 0xDE, "build_id byte 0 copied");
    TEST_ASSERT_EQ(meta.build_id[3], 0xEF, "build_id byte 3 copied");
}

/* ---- Header flag validation (CET reservation + fail-closed unknown bits) ---- */

/* The reserved CET capability bits and existing flags are known/accepted. */
static void test_eif_flags_cet_known(void)
{
    TEST_ASSERT_EQ(eif_flags_known(EIF_FLAG_CET_IBT), 1, "CET_IBT flag is known");
    TEST_ASSERT_EQ(eif_flags_known(EIF_FLAG_CET_SHSTK), 1, "CET_SHSTK flag is known");
    TEST_ASSERT_EQ(eif_flags_known(EIF_FLAG_CET_IBT | EIF_FLAG_CET_SHSTK |
                                   EIF_FLAG_CONSOLE), 1, "combined known flags accepted");
    TEST_ASSERT_EQ(eif_flags_known(0), 1, "no flags is known");
}

/* Any bit outside EIF_FLAG_KNOWN_MASK is unknown, including a known+unknown mix. */
static void test_eif_flags_unknown_rejected(void)
{
    TEST_ASSERT_EQ(eif_flags_known(1u << 8), 0, "flag bit 8 is unknown");
    TEST_ASSERT_EQ(eif_flags_known(1u << 31), 0, "flag bit 31 is unknown");
    TEST_ASSERT_EQ(eif_flags_known(EIF_FLAG_CET_SHSTK | (1u << 8)), 0,
                   "known+unknown flag mix is rejected");
}

/* Non-vacuous: an otherwise-valid binary carrying an unknown flag bit is
 * rejected by eif_load before the segment copy (removing the flag gate would
 * let it fall through to the 0x800000 mutation). */
static void test_eif_reject_unknown_flag(void)
{
    uint8_t buf[104];
    eif_header_t *h = (eif_header_t *)buf;
    eif_segment_t *seg;
    eif_test_build_header(buf, sizeof(buf));
    TEST_KLOG_SUPPRESS("eif");
    h->flags = 1u << 8;   /* unknown flag bit -> reject */
    h->segment_count = 1;
    h->segment_offset = sizeof(eif_header_t);
    h->entry_point = USER_ELF_BASE;
    seg = (eif_segment_t *)(buf + sizeof(eif_header_t));
    seg->vaddr = USER_ELF_BASE;
    seg->file_offset = sizeof(eif_header_t) + sizeof(eif_segment_t);
    seg->file_size = 8; seg->mem_size = 0x1000; seg->flags = EIF_SEG_READ | EIF_SEG_EXEC;
    TEST_ASSERT_EQ(eif_load(buf, sizeof(buf)), 0,
                   "eif_load rejects an otherwise-valid binary with an unknown flag bit");
}

/* ---- Registration ---- */

/* ---- Round-2 regressions: unwind PAGE_NOACCESS, per-root images,
 *      active-CR3 no-fault copy, and swap displaced-slot release ---- */

static void test_pe_unwind_noaccess_and_unload_safe(void)
{
    uint8_t *buf = (uint8_t *)kmalloc(0x800);
    uint64_t base = 0x1C0040000ULL;
    uint64_t entry = 0;
    int rc;

    TEST_ASSERT(buf != (void *)0, "allocated PE fixture for unwind test");
    if (!buf)
        return;

    /* Build a PE with:
     *   - section 0 (.text, RVA 0x1000, RX, 1 page)
     *   - section 1 (.pdata, RVA 0x2000, R, 1 page): 1 RUNTIME_FUNCTION entry
     *     covering [0x1000, 0x1040) whose UnwindInfoAddress = 0x3000
     *   - section 2 (.noacc, RVA 0x3000, PAGE_NOACCESS / flags=0, 1 page) */
    memset(buf, 0, 0x800);
    buf[0] = 'M'; buf[1] = 'Z';
    *(uint32_t *)(buf + 0x3C) = 0x80;
    buf[0x80] = 'P'; buf[0x81] = 'E';
    *(uint16_t *)(buf + 0x84) = PE_MACHINE_AMD64;
    *(uint16_t *)(buf + 0x86) = 3;
    *(uint16_t *)(buf + 0x94) = 0xF0;
    *(uint16_t *)(buf + 0x96) = 0x0022;
    *(uint16_t *)(buf + 0x98) = PE_OPT_MAGIC_PE32PLUS;
    *(uint16_t *)(buf + 0xDC) = PE_SUBSYSTEM_WINDOWS_CUI;
    *(uint32_t *)(buf + 0xA8) = 0x1000;
    *(uint64_t *)(buf + 0xB0) = base;
    *(uint32_t *)(buf + 0xB8) = 0x1000;
    *(uint32_t *)(buf + 0xBC) = 0x200;
    *(uint32_t *)(buf + 0xD0) = 0x4000;
    *(uint32_t *)(buf + 0xD4) = 0x400;
    *(uint32_t *)(buf + 0x104) = 16;
    /* PE_DIR_EXCEPTION (index 3) at opt+0x70 + 3*8 = 0x120 */
    *(uint32_t *)(buf + 0x120) = 0x2000;
    *(uint32_t *)(buf + 0x124) = (uint32_t)sizeof(RUNTIME_FUNCTION);

    /* Section 0: .text at file 0x400 */
    memcpy(buf + 0x188, ".text\0\0\0", 8);
    *(uint32_t *)(buf + 0x188 + 8)  = 0x1000;
    *(uint32_t *)(buf + 0x188 + 12) = 0x1000;
    *(uint32_t *)(buf + 0x188 + 16) = 0x200;
    *(uint32_t *)(buf + 0x188 + 20) = 0x400;
    *(uint32_t *)(buf + 0x188 + 36) = PE_SCN_MEM_READ | PE_SCN_MEM_EXECUTE | PE_SCN_CNT_CODE;
    buf[0x400] = 0xC3;

    /* Section 1: .pdata at file 0x600 */
    memcpy(buf + 0x1B0, ".pdata\0\0", 8);
    *(uint32_t *)(buf + 0x1B0 + 8)  = 0x1000;
    *(uint32_t *)(buf + 0x1B0 + 12) = 0x2000;
    *(uint32_t *)(buf + 0x1B0 + 16) = 0x200;
    *(uint32_t *)(buf + 0x1B0 + 20) = 0x600;
    *(uint32_t *)(buf + 0x1B0 + 36) = PE_SCN_MEM_READ;
    *(uint32_t *)(buf + 0x600) = 0x1000;  /* BeginAddress */
    *(uint32_t *)(buf + 0x604) = 0x1040;  /* EndAddress */
    *(uint32_t *)(buf + 0x608) = 0x3000;  /* UnwindInfoAddress -> PAGE_NOACCESS */

    /* Section 2: .noacc (no R/W/X -> PAGE_NOACCESS) */
    memcpy(buf + 0x1D8, ".noacc\0\0", 8);
    *(uint32_t *)(buf + 0x1D8 + 8)  = 0x1000;
    *(uint32_t *)(buf + 0x1D8 + 12) = 0x3000;
    *(uint32_t *)(buf + 0x1D8 + 16) = 0;
    *(uint32_t *)(buf + 0x1D8 + 20) = 0;
    *(uint32_t *)(buf + 0x1D8 + 36) = 0;

    rc = pe_load_ex(buf, 0x800, &entry);
    TEST_ASSERT_EQ(rc, PE_OK, "loaded PE with .pdata pointing into PAGE_NOACCESS");
    if (rc == PE_OK) {
        uint64_t found_base = 0;
        PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(base + 0x1008, &found_base, (void *)0);
        TEST_ASSERT(rf != (void *)0, "RtlLookupFunctionEntry found .pdata entry");
        TEST_ASSERT_EQ(found_base, base, "RtlLookupFunctionEntry returned image base");
        if (rf) {
            CONTEXT *ctx = (CONTEXT *)kmalloc(sizeof(CONTEXT));
            TEST_ASSERT(ctx != (void *)0, "allocated CONTEXT for unwind test");
            if (ctx) {
                uint64_t fake_stack[2] = { 0xCAFEBABE12345678ULL, 0 };
                uint64_t est_frame = 0;
                uint32_t unwind_allocs = 0;

                /* 1. UnwindInfoAddress in PAGE_NOACCESS must leaf-fallback without
                 *    supervisor fault and without allocating any frame. */
                memset(ctx, 0, sizeof(CONTEXT));
                ctx->Rip = base + 0x1008;
                ctx->Rsp = (uint64_t)(uintptr_t)&fake_stack[0];
                pmm_test_track_begin();
                void *hdl = RtlVirtualUnwind(0, found_base, base + 0x1008, rf,
                                             ctx, (void **)0, &est_frame, (void *)0);
                TEST_ASSERT(hdl == (void *)0, "PAGE_NOACCESS unwind returns NULL handler");
                TEST_ASSERT_EQ(ctx->Rip, 0xCAFEBABE12345678ULL,
                               "PAGE_NOACCESS unwind fell back cleanly to leaf pop");
                (void)pmm_test_track_end(&unwind_allocs);
                TEST_ASSERT_EQ(unwind_allocs, 0u,
                               "PAGE_NOACCESS unwind allocated zero frames");

                /* 2. Unreadable stack pointer must stop safely with Rip=0, no fault. */
                memset(ctx, 0, sizeof(CONTEXT));
                ctx->Rip = base + 0x1008;
                ctx->Rsp = base + 0x3000;  /* PAGE_NOACCESS address */
                (void)RtlVirtualUnwind(0, found_base, base + 0x1008, rf,
                                       ctx, (void **)0, &est_frame, (void *)0);
                TEST_ASSERT_EQ(ctx->Rip, 0ULL,
                               "unreadable stack slot stops safely with Rip=0");

                /* 3. Unload between RtlLookupFunctionEntry and RtlVirtualUnwind must
                 *    not fault when RtlVirtualUnwind reads the unmapped rf pointer. */
                pe_unload(base);
                memset(ctx, 0, sizeof(CONTEXT));
                ctx->Rip = base + 0x1008;
                ctx->Rsp = (uint64_t)(uintptr_t)&fake_stack[0];
                hdl = RtlVirtualUnwind(0, found_base, base + 0x1008, rf,
                                       ctx, (void **)0, &est_frame, (void *)0);
                TEST_ASSERT(hdl == (void *)0, "post-unload unwind returns NULL handler");
                TEST_ASSERT_EQ(ctx->Rip, 0xCAFEBABE12345678ULL,
                               "post-unload unwind fell back cleanly to leaf pop");
                kfree(ctx);
            } else {
                pe_unload(base);
            }
        } else {
            pe_unload(base);
        }
    }

    /* The x64 ABI aligns RUNTIME_FUNCTION to 4 bytes. An exception directory
     * at an odd RVA inside the image is refused like an out-of-image one: the
     * image loads, but nothing is registered, so no lookup can hand back a
     * misaligned RUNTIME_FUNCTION pointer. */
    *(uint32_t *)(buf + 0x120) = 0x2002;
    rc = pe_load_ex(buf, 0x800, &entry);
    TEST_ASSERT_EQ(rc, PE_OK, "a PE with a misaligned exception directory still loads");
    if (rc == PE_OK) {
        loaded_module_t mod;
        int found = exec_find_module_by_pc(base + 0x1008, &mod);
        TEST_ASSERT_EQ(found, 0, "the image is registered");
        if (found == 0) {   /* mod is written only on success */
            TEST_ASSERT_EQ(mod.pdata_base, 0ULL, "a misaligned exception directory is not registered");
            TEST_ASSERT_EQ(mod.pdata_size, 0ULL, "and records no size");
        }
        pe_unload(base);
    }
    kfree(buf);
}

/* Run the calling task in `root`, 0 for the kernel's: the scheduler reloads
 * what the task record says. */
static void exec_test_enter_root(uintptr_t root)
{
    uint64_t flags;
    uintptr_t cr3 = root ? root : vmm_get_kernel_cr3();

    __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    task_current()->cr3 = root;
    __asm__ volatile("mov %0, %%cr3" : : "r"(cr3) : "memory");
    __asm__ volatile("pushq %0; popfq" :: "r"(flags) : "memory", "cc");
}

/* The path and arguments of an exec are copied up to where they end: one that
 * ends at the end of a page asks nothing of the next, and one that does not
 * end is refused. */
static void test_exec_snapshot_str(void)
{
    const uintptr_t va = 0x10000000u;
    uintptr_t root = vmm_create_user_pml4(), frame = pmm_alloc_frame();
    char *page, *copy = (char *)0;
    uint32_t len = 0, i;

    if (!root || !frame || vmm_map_user_leaf(root, va, frame, VMM_USER_RW | VMM_FLAG_PAGE_OWNED) != 0) {
        if (frame)
            pmm_free_frame(frame);
        vmm_destroy_user_pml4(root);
        TEST_SKIP("no memory");
        return;
    }
    page = (char *)mm_phys_to_hhdm(frame);
    for (i = 0; i < 4096u; i++)
        page[i] = 'a' + (char)(i % 26u);
    exec_test_enter_root(root);
    TEST_ASSERT(exec_test_snapshot_str((const char *)va, 8192u, &copy, &len) < 0, "no end: the next page is asked for");
    TEST_ASSERT(exec_test_snapshot_str((const char *)va, 4096u, &copy, &len) < 0, "nor one longer than is allowed");
    page[4095] = '\0';
    for (i = 4094u; i < 4096u; i++) {
        TEST_ASSERT_EQ(exec_test_snapshot_str((const char *)va + i, 8192u, &copy, &len), 0, "it ends with its page");
        TEST_ASSERT_EQ(len, 4095u - i, "its length");
        kfree(copy);
    }
    copy = (char *)0;
    if (exec_test_snapshot_str((const char *)va, 4096u, &copy, &len) == 0) {
        TEST_ASSERT_EQ(len, 4095u, "the longest allowed");
        TEST_ASSERT_EQ(memcmp(copy, page, 4096u), 0, "is copied whole");
        kfree(copy);
    } else {
        TEST_ASSERT(0, "the longest allowed is taken");
    }
    exec_test_enter_root(0);
    vmm_destroy_user_pml4(root);
}

/* An EIF only its decoding shows to be bad: a compressed stream that is not. */
#define EXEC_TEST_EIF_SIZE 128u
static void exec_test_bad_stream_eif(uint8_t *buf)
{
    eif_header_t *h = (eif_header_t *)buf;
    eif_segment_t *seg = (eif_segment_t *)(buf + sizeof(*h));

    eif_test_build_header(buf, EXEC_TEST_EIF_SIZE);
    h->flags = EIF_FLAG_COMPRESSED;
    h->load_base = USER_ELF_BASE;
    h->segment_count = 1;
    h->segment_offset = sizeof(*h);
    seg->file_offset = sizeof(*h) + sizeof(*seg);
    seg->file_size = 32;
    seg->mem_size = 4096;
    seg->flags = EIF_SEG_READ | EIF_SEG_EXEC;
    memset(buf + seg->file_offset, 0xFF, 32);
}

/* A compressed segment is decoded into its place. */
static void test_eif_load_compressed(void)
{
    uint8_t plain[256], buf[512];
    eif_header_t *h = (eif_header_t *)buf;
    eif_segment_t *seg = (eif_segment_t *)(buf + sizeof(*h));
    uintptr_t root = vmm_create_user_pml4(), frame = pmm_alloc_frame();
    uint32_t i;
    int n, same = 1;

    if (!root || !frame || vmm_map_user_page(root, USER_ELF_BASE, frame) != 0) {
        if (frame)
            pmm_free_frame(frame);
        vmm_destroy_user_pml4(root);
        TEST_SKIP("no memory");
        return;
    }
    for (i = 0; i < sizeof(plain); i++)
        plain[i] = (uint8_t)(i / 16u);
    exec_test_bad_stream_eif(buf);
    n = lz4_compress(plain, sizeof(plain), buf + seg->file_offset, sizeof(buf) - seg->file_offset);
    TEST_ASSERT(n > 0 && n < (int)sizeof(plain), "the segment compresses");
    seg->file_size = (uint32_t)n;
    seg->mem_size = sizeof(plain);
    exec_test_enter_root(root);
    TEST_ASSERT_EQ(eif_load(buf, seg->file_offset + (uint64_t)n), (uint64_t)USER_ELF_BASE, "it loads");
    for (i = 0; i < sizeof(plain); i++)
        same &= ((const volatile uint8_t *)USER_ELF_BASE)[i] == plain[i];
    TEST_ASSERT(same, "with its bytes in place");
    exec_test_enter_root(0);
    vmm_destroy_user_pml4(root);
}

/* A refused exec leaves its caller as it was. `early`: refused with no page of
 * a new address space asked for; else its loader refuses it. */
static void exec_refused_whole(const uint8_t *buf, uint64_t size, int early, const char *what)
{
    const uintptr_t va = 0x10000000u;
    struct task *self = task_current();
    uintptr_t root = vmm_create_user_pml4(), frame = pmm_alloc_frame();
    uint64_t free0;
    int i, refused = 0;

    if (!root || !frame || vmm_map_user_page(root, va, frame) != 0) {
        if (frame)
            pmm_free_frame(frame);
        vmm_destroy_user_pml4(root);
        TEST_SKIP("no memory");
        return;
    }
    exec_test_enter_root(root);
    *(volatile uint64_t *)va = 0x5AFE5AFEu;
    /* Once for what a first exec leaves allocated, then eight to count by. */
    TEST_ASSERT_EQ(task_exec(buf, size, (struct task_exec_staging *)0), -1, what);
    free0 = pmm_get_free_frames();
    for (i = 0; i < 8; i++)
        refused += task_exec(buf, size, (struct task_exec_staging *)0) == -1;
    TEST_ASSERT_EQ(refused, 8, "each time");
    TEST_ASSERT(pmm_get_free_frames() + 8u > free0, "each new address space went back whole");
    if (early)
        TEST_ASSERT_EQ(fault_site_arm_set(FI_ALLOC_PMM, FAULT_SITE_EXEC_PRIVATE_FRAMES), 0, "armed");
    TEST_ASSERT_EQ(task_exec(buf, size, (struct task_exec_staging *)0), -1, what);
    if (early) {
        TEST_ASSERT(fault_site_arm_peek(FI_ALLOC_PMM) != 0, "before a new address space");
        fault_site_arm_clear(FI_ALLOC_PMM);
    }
    TEST_ASSERT_EQ(self->cr3, root, "the caller has its own address space");
    TEST_ASSERT_EQ(vmm_active_root(), root, "and runs in it");
    TEST_ASSERT_EQ(*(volatile uint64_t *)va, 0x5AFE5AFEull, "with its data");
    exec_test_enter_root(0);
    vmm_destroy_user_pml4(root);
}

static void test_exec_late_refusal(void)
{
    uint8_t buf[1024];
    uint32_t i;

    TEST_KLOG_SUPPRESS("pe");
    TEST_KLOG_SUPPRESS("elf");
    TEST_KLOG_SUPPRESS("eif");
    TEST_KLOG_SUPPRESS("sched");
    TEST_KLOG_EXPECT("exec", "PE32+ loader failed");
    TEST_KLOG_EXPECT("exec", "EIF loader failed");
    /* A PE whose import directory runs past its image: twice, as the first
     * must give its place back. */
    for (i = 0; i < 2; i++) {
        memset(buf, 0, sizeof(buf));
        build_minimal_pe32plus(buf);
        pe_test_set_base(buf, 0x1C0200000ULL);
        buf[0x110] = 0xF0; buf[0x111] = 0x1F;
        buf[0x114] = 40;
        exec_refused_whole(buf, sizeof(buf), 0, "a PE with a bad import directory");
    }
    memset(buf, 0, sizeof(buf));
    buf[0] = 0x7F; buf[1] = 'E'; buf[2] = 'L'; buf[3] = 'F';
    exec_refused_whole(buf, 64, 1, "a damaged ELF");
    eif_test_build_header(buf, 64);
    ((eif_header_t *)buf)->metadata_offset = 0x1000;
    exec_refused_whole(buf, 64, 1, "a damaged EIF");
    exec_test_bad_stream_eif(buf);
    exec_refused_whole(buf, EXEC_TEST_EIF_SIZE, 0, "an EIF with a bad stream");
}

/* A TEB of two pages for the calling task, with no thread switch while it has
 * it: the scheduler expects a program's. 0, or -1 with no memory. */
static int exec_test_tls_begin(uintptr_t va)
{
    uint32_t i;

    for (i = 0; i < 2u; i++) {
        uintptr_t frame = pmm_alloc_frame();

        if (!frame || vmm_map_user_page(task_current()->cr3, va + i * 4096u, frame) != 0) {
            if (frame)
                pmm_free_frame(frame);
            return -1;
        }
    }
    return 0;
}

/* Thread-local storage goes with the program it was made by: a refused exec
 * leaves it, and the next program starts with none. */
static void test_exec_tls(void)
{
    const uintptr_t teb = 0x10000000u;
    struct task *self = task_current();
    uint8_t junk[EXEC_TEST_EIF_SIZE];
    uintptr_t next;
    uint64_t flags, read = 0;
    int slot = 0, i;

    if (self->teb) {
        TEST_SKIP("the calling task is a program");
        return;
    }
    TEST_KLOG_SUPPRESS("eif");
    TEST_KLOG_SUPPRESS("exec");
    TEST_KLOG_SUPPRESS("sched");
    exec_test_bad_stream_eif(junk);
    next = vmm_create_user_pml4();
    if (!next) {
        TEST_SKIP("no memory");
        return;
    }
    exec_test_enter_root(next);
    if (exec_test_tls_begin(teb) != 0) {
        TEST_SKIP("no memory");
        goto done;
    }
    flags = local_irq_save();
    self->teb = (void *)teb;
    for (i = 0; i < 65; i++)
        slot = tls_alloc(self->pid);
    if (slot == 64)
        tls_set_value(self->pid, 64u, 0xCAFEBABEu);
    self->teb = (void *)0;
    local_irq_restore(flags);
    TEST_ASSERT_EQ(slot, 64, "the 65th slot is an expansion slot");

    TEST_ASSERT_EQ(task_exec(junk, sizeof(junk), (struct task_exec_staging *)0), -1, "an exec is refused");
    flags = local_irq_save();
    self->teb = (void *)teb;
    read = tls_get_value(self->pid, 64u);
    self->teb = (void *)0;
    local_irq_restore(flags);
    TEST_ASSERT_EQ(read, 0xCAFEBABEull, "and the slot keeps its value");

    next = vmm_create_user_pml4();
    if (!next) {
        TEST_SKIP("no memory");
        goto done;
    }
    task_exec_test_replace_root(next);
    if (exec_test_tls_begin(teb) != 0) {
        TEST_SKIP("no memory");
        goto done;
    }
    flags = local_irq_save();
    self->teb = (void *)teb;
    slot = tls_alloc(self->pid);
    for (i = 1; i < 65; i++)
        if (tls_alloc(self->pid) != i)
            break;
    read = tls_get_value(self->pid, 64u);
    self->teb = (void *)0;
    local_irq_restore(flags);
    TEST_ASSERT_EQ(slot, 0, "the next program's first slot is the first");
    TEST_ASSERT_EQ(i, 65, "and it has all of them");
    TEST_ASSERT_EQ(read, 0ull, "empty");
done:
    task_exec_test_replace_root(0);
}

/* Two processes with different images at one base: each has its own code,
 * exception table and cold pages, and the end of one leaves the other's. */
static void test_pe_images_are_per_process(void)
{
    const uint64_t base = 0x1C0100000ULL;
    uint8_t *buf = (uint8_t *)kmalloc(0x800);
    uintptr_t root[2] = { vmm_create_user_pml4(), vmm_create_user_pml4() }, clone, phys;
    uint64_t entry, prot, found;
    uint32_t k;

    if (!buf || !root[0] || !root[1]) {
        kfree(buf);
        vmm_destroy_user_pml4(root[0]);
        vmm_destroy_user_pml4(root[1]);
        TEST_SKIP("no memory");
        return;
    }
    memset(buf, 0, 0x800);
    buf[0] = 'M'; buf[1] = 'Z';
    *(uint32_t *)(buf + 0x3C) = 0x80;
    buf[0x80] = 'P'; buf[0x81] = 'E';
    *(uint16_t *)(buf + 0x84) = PE_MACHINE_AMD64;
    *(uint16_t *)(buf + 0x86) = 3;
    *(uint16_t *)(buf + 0x94) = 0xF0;
    *(uint16_t *)(buf + 0x96) = 0x0022;
    *(uint16_t *)(buf + 0x98) = PE_OPT_MAGIC_PE32PLUS;
    *(uint16_t *)(buf + 0xDC) = PE_SUBSYSTEM_WINDOWS_CUI;
    *(uint32_t *)(buf + 0xA8) = 0x1000;
    *(uint64_t *)(buf + 0xB0) = base;
    *(uint32_t *)(buf + 0xB8) = 0x1000;
    *(uint32_t *)(buf + 0xBC) = 0x200;
    *(uint32_t *)(buf + 0xD0) = 0x4000;
    *(uint32_t *)(buf + 0xD4) = 0x400;
    *(uint32_t *)(buf + 0x104) = 16;
    *(uint32_t *)(buf + 0x120) = 0x2000;    /* exception directory */
    *(uint32_t *)(buf + 0x124) = (uint32_t)sizeof(RUNTIME_FUNCTION);
    memcpy(buf + 0x188, ".text\0\0\0", 8);
    *(uint32_t *)(buf + 0x188 + 8)  = 0x1000;
    *(uint32_t *)(buf + 0x188 + 12) = 0x1000;
    *(uint32_t *)(buf + 0x188 + 16) = 0x200;
    *(uint32_t *)(buf + 0x188 + 20) = 0x400;
    *(uint32_t *)(buf + 0x188 + 36) = PE_SCN_MEM_READ | PE_SCN_MEM_EXECUTE | PE_SCN_CNT_CODE;
    memcpy(buf + 0x1B0, ".pdata\0\0", 8);
    *(uint32_t *)(buf + 0x1B0 + 8)  = 0x1000;
    *(uint32_t *)(buf + 0x1B0 + 12) = 0x2000;
    *(uint32_t *)(buf + 0x1B0 + 16) = 0x200;
    *(uint32_t *)(buf + 0x1B0 + 20) = 0x600;
    *(uint32_t *)(buf + 0x1B0 + 36) = PE_SCN_MEM_READ;
    memcpy(buf + 0x1D8, ".bss\0\0\0\0", 8);
    *(uint32_t *)(buf + 0x1D8 + 8)  = 0x1000;
    *(uint32_t *)(buf + 0x1D8 + 12) = 0x3000;
    *(uint32_t *)(buf + 0x1D8 + 36) = PE_SCN_MEM_READ | PE_SCN_MEM_WRITE;
    *(uint32_t *)(buf + 0x608) = 0x1000;    /* any readable unwind record */

    /* The first process's function is at 0x1000, the second's at 0x1040. */
    for (k = 0; k < 2; k++) {
        buf[0x400] = (uint8_t)(0xC3u - k);
        *(uint32_t *)(buf + 0x600) = 0x1000u + k * 0x40u;
        *(uint32_t *)(buf + 0x604) = 0x1040u + k * 0x40u;
        exec_test_enter_root(root[k]);
        entry = 0;
        TEST_ASSERT_EQ(pe_load_ex(buf, 0x800, &entry), PE_OK, "each process loads its image at the base");
    }
    exec_test_enter_root(root[0]);
    TEST_ASSERT(RtlLookupFunctionEntry(base + 0x1008, &found, (void *)0) != (void *)0, "one's function");
    TEST_ASSERT(RtlLookupFunctionEntry(base + 0x1048, &found, (void *)0) == (void *)0, "not the other's");
    TEST_ASSERT_EQ(pe_is_image_va((uintptr_t)(base + 0x1000)), 1, "an image page, so not swapped");
    TEST_ASSERT_EQ(swap_out((uintptr_t)(base + 0x1000)), -1, "the swapper refuses it");
    TEST_ASSERT_EQ(pe_handle_demand_zero_fault(base + 0x3000, 0x6), PE_DZ_FAULT_HANDLED, "a cold page fills");
    TEST_ASSERT(vmm_user_leaf(root[0], base + 0x1000, &phys, &prot) &&
                *(const uint8_t *)mm_phys_to_hhdm(phys) == 0xC3u, "one's code");
    TEST_ASSERT(vmm_user_leaf(root[1], base + 0x1000, &phys, &prot) &&
                *(const uint8_t *)mm_phys_to_hhdm(phys) == 0xC2u, "the other's");
    TEST_ASSERT_EQ(vmm_user_leaf(root[1], base + 0x3000, &phys, &prot), 0, "whose cold page is cold still");

    /* A fork's copy of the first: image and tables of its own. */
    clone = vmm_create_user_pml4();
    TEST_ASSERT(clone && vmm_copy_user_pages(root[0], clone, 0, 0) == 0 &&
                pe_root_clone(root[0], clone) == 0 && exec_root_clone(root[0], clone) == 0, "forked");

    pe_unload(base);
    TEST_ASSERT_EQ(pe_is_image_va((uintptr_t)(base + 0x1000)), 0, "unloaded here");
    TEST_ASSERT(RtlLookupFunctionEntry(base + 0x1008, &found, (void *)0) == (void *)0, "with its functions");
    exec_test_enter_root(root[1]);
    TEST_ASSERT(RtlLookupFunctionEntry(base + 0x1048, &found, (void *)0) != (void *)0, "the other has its own");
    TEST_ASSERT_EQ(pe_handle_demand_zero_fault(base + 0x3000, 0x6), PE_DZ_FAULT_HANDLED, "and fills its page");
    if (clone) {
        exec_test_enter_root(clone);
        TEST_ASSERT(RtlLookupFunctionEntry(base + 0x1008, &found, (void *)0) != (void *)0, "so has the fork");
        TEST_ASSERT_EQ(pe_is_image_va((uintptr_t)(base + 0x3000)), 1, "in its own image");
    }
    exec_test_enter_root(0);
    TEST_ASSERT_EQ(pe_handle_demand_zero_fault(base + 0x3000, 0x6), PE_DZ_FAULT_DENIED,
                   "another process's image is nothing to demand");
    vmm_destroy_user_pml4(root[0]);
    vmm_destroy_user_pml4(root[1]);
    vmm_destroy_user_pml4(clone);

    /* The records went with the roots: the base loads again, and again. */
    for (k = 0; k < 20u; k++) {
        uintptr_t r = vmm_create_user_pml4();
        int rc;

        exec_test_enter_root(r);
        rc = r ? pe_load_ex(buf, 0x800, &entry) : PE_OK;
        exec_test_enter_root(0);
        vmm_destroy_user_pml4(r);
        if (rc != PE_OK)
            break;
    }
    TEST_ASSERT_EQ(k, 20u, "a process that ends with its image loaded leaves no record");
    kfree(buf);
}

/* The loader keeps the kernel image envelope out of the writable direct map
 * (W^X), so a kernel static or the boot stack has no HHDM alias. The nofault
 * copy must still read it (unwinding walks exactly those frames). */
static const uint64_t s_nofault_image_probe = 0x1122334455667788ULL;
static void test_vmm_copy_active_nofault_image_frames(void)
{
    uint64_t got = 0;
    TEST_ASSERT_EQ(vmm_copy_active_nofault((uintptr_t)&s_nofault_image_probe, &got, sizeof(got)), 0,
                   "nofault copy reads a kernel static (image frame, no direct-map alias)");
    TEST_ASSERT_EQ(got, 0x1122334455667788ULL, "and returns its bytes");
    volatile uint64_t local = 0xA5A55A5A0F0FF0F0ULL;
    got = 0;
    TEST_ASSERT_EQ(vmm_copy_active_nofault((uintptr_t)&local, &got, sizeof(got)), 0,
                   "nofault copy reads a stack local");
    TEST_ASSERT_EQ(got, 0xA5A55A5A0F0FF0F0ULL, "and returns its bytes");
}

static void test_vmm_copy_active_nofault_and_swap_replace(void)
{
    uintptr_t test_va = 0x1C0300000ULL;
    uintptr_t k_frame = pmm_alloc_frame();
    uintptr_t u_frame = pmm_alloc_frame();
    uintptr_t u_pml4  = vmm_create_user_pml4();
    uint8_t out[8];

    TEST_ASSERT(k_frame != 0 && u_frame != 0 && u_pml4 != 0,
                "allocated frames and user PML4 for active nofault copy test");
    if (k_frame && u_frame && u_pml4) {
        uint64_t saved_cr3;
        memset(mm_phys_to_hhdm(k_frame), 0xAA, 4096);
        memset(mm_phys_to_hhdm(u_frame), 0x55, 4096);

        /* Unmapped VA and noncanonical VA (same low 48 bits) must return -1. */
        TEST_ASSERT_EQ(vmm_copy_active_nofault(test_va, out, sizeof(out)), -1,
                       "vmm_copy_active_nofault returns -1 on unmapped VA");

        /* Map k_frame in kernel root, then verify active kernel CR3 sees 0xAA
         * while a noncanonical alias with the same low 48 bits is rejected. */
        TEST_ASSERT_EQ(vmm_map_page(test_va, k_frame, VMM_KERNEL_RW), 0,
                       "mapped k_frame at test_va");
        TEST_ASSERT_EQ(vmm_copy_active_nofault(test_va | (1ULL << 50),
                                               out, sizeof(out)), -1,
                       "vmm_copy_active_nofault rejects noncanonical address");
        memset(out, 0, sizeof(out));
        TEST_ASSERT_EQ(vmm_copy_active_nofault(test_va, out, sizeof(out)), 0,
                       "vmm_copy_active_nofault succeeds on mapped kernel VA");
        TEST_ASSERT_EQ(out[0], 0xAA, "kernel CR3 reads k_frame byte 0xAA");

        /* Install a distinct private frame (0x55) at the same test_va in u_pml4
         * and verify switching CR3 reads 0x55 from the active root, not 0xAA. */
        {
            TEST_ASSERT_EQ(vmm_map_user_leaf(u_pml4, test_va, u_frame, VMM_KERNEL_RW), 0, "mapped in the root");
            exec_test_enter_root(u_pml4);
            memset(out, 0, sizeof(out));
            TEST_ASSERT_EQ(vmm_copy_active_nofault(test_va, out, sizeof(out)), 0,
                           "vmm_copy_active_nofault succeeds on private CR3");
            TEST_ASSERT_EQ(out[0], 0x55,
                           "active private CR3 reads u_frame byte 0x55, not kernel 0xAA");
            exec_test_enter_root(0);
        }

        /* Verify vmm_cas_active_pte_sw rejects a stale writable expectation
         * after vmm_protect downgrades the page to read-only. */
        {
            uint64_t stale_rw = (k_frame & PTE_ADDR_MASK) | VMM_KERNEL_RW;
            uint64_t observed = 0;
            TEST_ASSERT_EQ(vmm_protect(test_va, VMM_FLAG_PRESENT | VMM_FLAG_NX), 0,
                           "downgraded test_va to RO before CAS-SW check");
            TEST_ASSERT_EQ(vmm_cas_active_pte_sw(test_va, stale_rw,
                                                 SWAP_ENCODE_PTE(0), &observed), -1,
                           "vmm_cas_active_pte_sw rejects stale RW flags after RO downgrade");
            TEST_ASSERT((observed & VMM_FLAG_WRITABLE) == 0 &&
                        (observed & VMM_FLAG_PRESENT) != 0,
                        "observed PTE reflects RO downgrade");
            TEST_ASSERT_EQ(vmm_protect(test_va, VMM_KERNEL_RW), 0,
                           "restored test_va to RW");
        }

        /* Verify vmm_clear_active_accessed ignores a mismatched frame and
         * clears ONLY Accessed while preserving Dirty on a matching frame. */
        {
            uint64_t before_ad = (k_frame & PTE_ADDR_MASK) | VMM_KERNEL_RW |
                                 VMM_FLAG_ACCESSED | VMM_FLAG_DIRTY;
            TEST_ASSERT_EQ(vmm_cas_active_pte(test_va, before_ad, k_frame), 0,
                           "seeded Accessed+Dirty bits for clock aging check");
            vmm_clear_active_accessed(test_va, k_frame + 0x1000);
            TEST_ASSERT((vmm_read_active_pte(test_va) & VMM_FLAG_ACCESSED) != 0,
                        "vmm_clear_active_accessed skips mismatched physical frame");
            vmm_clear_active_accessed(test_va, k_frame);
            {
                uint64_t after_ad = vmm_read_active_pte(test_va);
                TEST_ASSERT((after_ad & VMM_FLAG_ACCESSED) == 0 &&
                            (after_ad & VMM_FLAG_DIRTY) != 0,
                            "vmm_clear_active_accessed cleared Accessed and preserved Dirty");
            }
        }

        /* Swap a displaced marker via vmm_map_page: verify swap_used returns
         * to baseline when vmm_map_page overwrites SWAP_ENCODE_PTE(slot). */
        {
            uint32_t used_before = swap_used;
            uint32_t slot = SWAP_MAX_SLOTS - 1u;
            uint8_t saved_in_use = swap_slots[slot].in_use;
            uintptr_t saved_va = swap_slots[slot].virt_addr;
            if (!saved_in_use) {
                swap_slots[slot].in_use = 1;
                swap_slots[slot].virt_addr = test_va;
                swap_used++;
                TEST_ASSERT_EQ(vmm_cas_active_pte(test_va, SWAP_ENCODE_PTE(slot), k_frame), 0,
                               "installed synthetic swap marker at test_va");
                TEST_ASSERT_EQ(vmm_map_page(test_va, u_frame, VMM_KERNEL_RW), 0,
                               "vmm_map_page replaced swap marker");
                TEST_ASSERT_EQ(swap_slots[slot].in_use, 0,
                               "vmm_map_page released displaced swap slot");
                TEST_ASSERT_EQ(swap_used, used_before,
                               "swap_used returned to baseline after marker overwrite");
                /* Restore k_frame for cleanup */
                (void)vmm_map_page(test_va, k_frame, VMM_KERNEL_RW);
            } else {
                swap_slots[slot].virt_addr = saved_va;
            }
        }

        __asm__ volatile("mov %%cr3, %0" : "=r"(saved_cr3));
        (void)saved_cr3;
        vmm_unmap_page(test_va, 0);
    }
    if (u_pml4)  vmm_destroy_user_pml4(u_pml4);
    if (u_frame) pmm_free_frame(u_frame);
    if (k_frame) pmm_free_frame(k_frame);
}

void test_register_exec(void)
{
    /* Exec dispatcher tests */
    test_suite_register_cat("Exec: bad magic", test_exec_bad_magic, TEST_CAT_EXEC);
    test_suite_register_cat("Exec: null data", test_exec_null_data, TEST_CAT_EXEC);
    test_suite_register_cat("Exec: short buffer ENOEXEC", test_exec_errno, TEST_CAT_EXEC);

    /* ELF loader malformed-input rejection */
    test_suite_register_cat("ELF: reject bad phentsize", test_elf_reject_bad_phentsize, TEST_CAT_EXEC);
    test_suite_register_cat("ELF: property note namesz cannot wrap", test_elf_property_note_namesz_wrap, TEST_CAT_EXEC);
    test_suite_register_cat("ELF: reject phoff overflow", test_elf_reject_phoff_overflow, TEST_CAT_EXEC);
    test_suite_register_cat("ELF: reject offset overflow", test_elf_reject_offset_overflow, TEST_CAT_EXEC);
    test_suite_register_cat("ELF: reject filesz>memsz", test_elf_reject_filesz_gt_memsz, TEST_CAT_EXEC);
    test_suite_register_cat("ELF: reject vaddr overflow", test_elf_reject_vaddr_overflow, TEST_CAT_EXEC);
    test_suite_register_cat("ELF: reject entry outside segment", test_elf_reject_entry_outside_segment, TEST_CAT_EXEC);
    test_suite_register_cat("ELF: reject entry non-exec", test_elf_reject_entry_non_exec, TEST_CAT_EXEC);
    test_suite_register_cat("ELF: reject excessive phnum", test_elf_reject_excessive_phnum, TEST_CAT_EXEC);
    test_suite_register_cat("ELF: reject a segment in the stack", test_elf_reject_segment_in_stack, TEST_CAT_EXEC);
    test_suite_register_cat("EIF: reject a segment in the stack", test_eif_reject_segment_in_stack, TEST_CAT_EXEC);
    test_suite_register_cat("ELF: reject an executable stack", test_elf_reject_executable_stack, TEST_CAT_EXEC);
    test_suite_register_cat("exec: a stack is never executable", test_exec_stack_no_execute, TEST_CAT_EXEC);
    test_suite_register_cat("ELF: reject overlapping segments", test_elf_reject_overlapping_segments, TEST_CAT_EXEC);

    /* Module registration tests */
    test_suite_register_cat("Exec: module struct size", test_module_struct_size, TEST_CAT_EXEC);
    test_suite_register_cat("Exec: module register+find", test_module_register_and_find, TEST_CAT_EXEC);
    test_suite_register_cat("Exec: module register NULL", test_module_register_null, TEST_CAT_EXEC);
    test_suite_register_cat("Exec: module register invalid", test_module_register_invalid, TEST_CAT_EXEC);
    test_suite_register_cat("Exec: module find NULL out", test_module_find_null_out, TEST_CAT_EXEC);
    test_suite_register_cat("Exec: module count", test_module_count, TEST_CAT_EXEC);

    /* PE32+ parser tests */
    test_suite_register_cat("PE: struct sizes", test_pe_struct_sizes, TEST_CAT_EXEC);
    test_suite_register_cat("PE: constants", test_pe_constants, TEST_CAT_EXEC);
    test_suite_register_cat("PE: validate valid PE32+", test_pe_validate_valid, TEST_CAT_EXEC);
    test_suite_register_cat("PE: validate rejects 32-bit", test_pe_validate_32bit, TEST_CAT_EXEC);
    test_suite_register_cat("PE: validate rejects truncated", test_pe_validate_truncated, TEST_CAT_EXEC);
    test_suite_register_cat("PE: validate rejects bad magic", test_pe_validate_bad_magic, TEST_CAT_EXEC);
    test_suite_register_cat("PE: validate rejects NULL", test_pe_validate_null, TEST_CAT_EXEC);

    /* PE32+ section loader tests */
    test_suite_register_cat("PE: preflight layout rules", test_pe_preflight_layout, TEST_CAT_EXEC);
    test_suite_register_cat("PE: short optional header", test_pe_short_optional_header, TEST_CAT_EXEC);
    test_suite_register_cat("PE: import table walk", test_pe_walk_imports, TEST_CAT_EXEC);
    test_suite_register_cat("PE: import table bounds", test_pe_walk_import_bounds, TEST_CAT_EXEC);
    test_suite_register_cat("PE: load maps+returns entry", test_pe_load_maps_and_returns_entry, TEST_CAT_EXEC);
    test_suite_register_cat("PE: load registers module", test_pe_load_registers_module, TEST_CAT_EXEC);
    test_suite_register_cat("PE: IAT entry across a page boundary", test_pe_iat_write_straddle,
                            TEST_CAT_EXEC);
    test_suite_register_cat("PE: validate odd e_lfanew", test_pe_validate_odd_lfanew, TEST_CAT_EXEC);
    test_suite_register_cat("PE: load_ex errors+strerror", test_pe_load_ex_errors_and_strerror, TEST_CAT_EXEC);
    test_suite_register_cat("PE: load BSS+demand-zero", test_pe_load_bss_and_demand_zero, TEST_CAT_EXEC);
    test_suite_register_cat("PE: section copy offset past 4 GiB", test_pe_section_copy_past_4g, TEST_CAT_EXEC);
    test_suite_register_cat("PE: demand-zero prot denied",
                            test_pe_demand_zero_protection_denied, TEST_CAT_EXEC);
    test_suite_register_cat("PE: lazy .pdata + OOM",
                            test_pe_pdata_lazy_and_oom_rollback, TEST_CAT_EXEC);
    test_suite_register_cat("PE: load rollback on map fail", test_pe_load_rollback_on_map_fail, TEST_CAT_EXEC);
    test_suite_register_cat("PE: collision preserves existing",
                            test_pe_load_collision_preserves_existing, TEST_CAT_EXEC);
    test_suite_register_cat("PE: exec claims the span before it commits",
                            test_pe_exec_reservation, TEST_CAT_EXEC);
    test_suite_register_cat("exec: refused before its address space",
                            test_exec_refused_before_address_space, TEST_CAT_EXEC);
    test_suite_register_cat("PE: short name no BSS overback",
                            test_pe_import_short_name_no_bss_overback, TEST_CAT_EXEC);
    test_suite_register_cat("PE: load 65 demand-zero runs", test_pe_load_many_dz_runs, TEST_CAT_EXEC);
    test_suite_register_cat("PE: load rejects low ImageBase", test_pe_load_rejects_low_imagebase, TEST_CAT_EXEC);
    test_suite_register_cat("PE: unwind PAGE_NOACCESS safe",
                            test_pe_unwind_noaccess_and_unload_safe, TEST_CAT_EXEC);
    test_suite_register_cat("PE: exec revokes parent CR3 grants",
                            test_pe_images_are_per_process, TEST_CAT_EXEC);
    test_suite_register_cat("EIF: a compressed segment loads", test_eif_load_compressed, TEST_CAT_EXEC);
    test_suite_register_cat("exec: a late refusal keeps the caller", test_exec_late_refusal, TEST_CAT_EXEC);
    test_suite_register_cat("exec: thread-local storage starts again", test_exec_tls, TEST_CAT_EXEC);
    test_suite_register_cat("exec: copy of a path or argument", test_exec_snapshot_str, TEST_CAT_EXEC);
    test_suite_register_cat("VMM: nofault copy reads image frames",
                            test_vmm_copy_active_nofault_image_frames, TEST_CAT_EXEC);
    test_suite_register_cat("PE: active nofault copy & swap replace",
                            test_vmm_copy_active_nofault_and_swap_replace, TEST_CAT_EXEC);

    /* PE32+ import resolver tests */
    test_suite_register_cat("PE: import struct sizes", test_pe_import_struct_sizes, TEST_CAT_EXEC);
    test_suite_register_cat("PE: reloc+thunk helpers", test_pe_reloc_and_thunk_helpers, TEST_CAT_EXEC);

    /* EIF loader tests */
    test_suite_register_cat("EIF: bad magic", test_eif_bad_magic, TEST_CAT_EXEC);
    test_suite_register_cat("EIF: too small", test_eif_too_small, TEST_CAT_EXEC);
    test_suite_register_cat("EIF: struct sizes", test_eif_struct_sizes, TEST_CAT_EXEC);
    test_suite_register_cat("EIF: constants", test_eif_constants, TEST_CAT_EXEC);
    test_suite_register_cat("EIF: reject too many segments", test_eif_reject_too_many_segments, TEST_CAT_EXEC);
    test_suite_register_cat("EIF: reject too many imports", test_eif_reject_too_many_imports, TEST_CAT_EXEC);
    test_suite_register_cat("EIF: reject metadata OOB", test_eif_reject_metadata_out_of_bounds, TEST_CAT_EXEC);
    test_suite_register_cat("EIF: reject unsorted segments", test_eif_reject_unsorted_segments, TEST_CAT_EXEC);
    test_suite_register_cat("EIF: reject bad entry", test_eif_reject_bad_entry_valid_segments, TEST_CAT_EXEC);
    test_suite_register_cat("EIF: reject bad import", test_eif_reject_bad_import_valid_segments, TEST_CAT_EXEC);
    test_suite_register_cat("EIF: reject unsigned+sig", test_eif_reject_unsigned_with_signature, TEST_CAT_EXEC);
    test_suite_register_cat("EIF: reject entry non-exec", test_eif_reject_entry_not_in_exec_segment, TEST_CAT_EXEC);
    test_suite_register_cat("EIF: reject unreg import", test_eif_reject_unregistered_import, TEST_CAT_EXEC);
    test_suite_register_cat("EIF: reject out-of-order", test_eif_reject_out_of_order_sections, TEST_CAT_EXEC);
    test_suite_register_cat("EIF: reject seg data over table", test_eif_reject_segment_data_over_table, TEST_CAT_EXEC);
    test_suite_register_cat("EIF: absent-table offset", test_eif_reject_absent_table_nonzero_offset, TEST_CAT_EXEC);
    test_suite_register_cat("EIF: segment reserved!=0", test_eif_reject_segment_reserved_nonzero, TEST_CAT_EXEC);
    test_suite_register_cat("EIF: api_version too new", test_eif_reject_api_version_too_new, TEST_CAT_EXEC);
    /* EIF LZ4 compressed-segment decompression */
    test_suite_register_cat("EIF: decompress round-trip", test_eif_decompress_roundtrip, TEST_CAT_EXEC);
    test_suite_register_cat("EIF: decompress corrupt", test_eif_decompress_reject_corrupt, TEST_CAT_EXEC);
    test_suite_register_cat("EIF: decompress size mismatch", test_eif_decompress_reject_size_mismatch, TEST_CAT_EXEC);
    test_suite_register_cat("EIF: decompress pure BSS", test_eif_decompress_pure_bss, TEST_CAT_EXEC);
    test_suite_register_cat("EIF: decompress small cap", test_eif_decompress_reject_small_cap, TEST_CAT_EXEC);

    /* EIF header flag validation (CET reservation + fail-closed unknown bits) */
    test_suite_register_cat("EIF: CET flags known", test_eif_flags_cet_known, TEST_CAT_EXEC);
    test_suite_register_cat("EIF: unknown flags rejected", test_eif_flags_unknown_rejected, TEST_CAT_EXEC);
    test_suite_register_cat("EIF: reject unknown flag load", test_eif_reject_unknown_flag, TEST_CAT_EXEC);

    /* EIF metadata key-value parser */
    test_suite_register_cat("EIF: metadata parsed", test_eif_metadata_parsed, TEST_CAT_EXEC);
    test_suite_register_cat("EIF: metadata truncated", test_eif_metadata_reject_truncated, TEST_CAT_EXEC);
    test_suite_register_cat("EIF: metadata absent OK", test_eif_metadata_absent_ok, TEST_CAT_EXEC);
    test_suite_register_cat("EIF: metadata over cap", test_eif_metadata_reject_over_cap, TEST_CAT_EXEC);
    test_suite_register_cat("EIF: metadata build_id", test_eif_metadata_build_id, TEST_CAT_EXEC);
}

#endif /* KERNEL_TESTS */
