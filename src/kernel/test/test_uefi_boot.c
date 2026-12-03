/* ============================================================================
 * test_uefi_boot.c -- UEFI boot infrastructure unit tests
 *
 * Tests UEFI runtime services availability, variable access, boot info
 * struct population, SMBIOS UUID, and Secure Boot registry mirror.
 *
 * XREF: 01-boot-platform/TODO-02-uefi-hardening-secureboot.md Unit Tests
 * ============================================================================ */

#ifdef KERNEL_TESTS

#include "kernel/test/test.h"
#include "kernel/uefi_runtime.h"
#include "kernel/uefi_vars.h"
#include "kernel/uefi_config.h"
#include "kernel/boot_info.h"
#include "kernel/smbios.h"
#include "kernel/nt/ntstatus.h"
#include "kernel/loader_vars_readback.h"
#include "registry.h"
#include "boot/free_span.h"
#include "boot/uki_cmdline_check.h"
#include "boot/uki_cmdline_media_role.h"
#include "boot/sha256_boot.h"
#include "boot/devpath_filepath.h"
#include "main/main_internal.h"
#include "kernel/crypto/sha256.h"

/* ---- UEFI Runtime Services ---- */

static void test_uefi_rt_available(void)
{
    int avail = uefi_rt_available();
    TEST_ASSERT_EQ(avail, 1,
                   "uefi_rt_available() returns 1 (runtime services preserved)");
}

/* ---- UEFI Variable Access ---- */

static void test_uefi_var_get_secureboot(void)
{
    static const uint16_t sb_name[] = {
        'S','e','c','u','r','e','B','o','o','t', 0
    };
    efi_guid_t global = EFI_GLOBAL_VARIABLE_GUID_INIT;
    uint8_t val = 0;
    size_t sz = sizeof(val);
    NTSTATUS s = uefi_var_get(sb_name, &global, &val, &sz, (uint32_t *)0);
    /* Must return SUCCESS (variable exists) or NOT_FOUND (no SB on this platform) */
    TEST_ASSERT(s == STATUS_SUCCESS || s == STATUS_NOT_FOUND,
                "uefi_var_get(SecureBoot) returns SUCCESS or NOT_FOUND");
}

static void test_uefi_var_u32_roundtrip(void)
{
    /* Use the Impossible OS vendor GUID to avoid touching firmware variables */
    static const uint16_t test_name[] = {
        'T','e','s','t','V','a','r','3','2', 0
    };
    efi_guid_t vendor = IMPOSSIBLE_OS_VENDOR_GUID_INIT;
    uint32_t write_val = 0xDEADBEEF;
    uint32_t read_val = 0;
    NTSTATUS s_set, s_get;

    s_set = uefi_var_set_u32(test_name, &vendor, write_val);
    if (s_set != STATUS_SUCCESS) {
        /* Some firmware (QEMU) may not support SetVariable -- skip */
        TEST_SKIP("uefi_var_set_u32 not supported on this platform");
        return;
    }
    s_get = uefi_var_get_u32(test_name, &vendor, &read_val);
    TEST_ASSERT_EQ(s_get, STATUS_SUCCESS,
                   "uefi_var_get_u32 returns SUCCESS after set");
    TEST_ASSERT_EQ(read_val, write_val,
                   "uefi_var_get_u32 reads back written value");
    /* Clean up: delete the test variable (size=0) */
    uefi_var_set(test_name, &vendor, (void *)0, 0, 0);
}

/* ---- Boot Info Struct ---- */

static void test_boot_info_framebuffer(void)
{
    TEST_ASSERT(g_boot_info.fb.width > 0,
                "boot_info.fb.width > 0 (GOP negotiated)");
    TEST_ASSERT(g_boot_info.fb.height > 0,
                "boot_info.fb.height > 0 (GOP negotiated)");
}

static void test_boot_info_hidpi(void)
{
    if (g_boot_info.fb.width >= 2560) {
        TEST_ASSERT_EQ(g_boot_info.hidpi, 1,
                       "hidpi == 1 when fb.width >= 2560");
    } else {
        TEST_ASSERT_EQ(g_boot_info.hidpi, 0,
                       "hidpi == 0 when fb.width < 2560");
    }
}

/* ---- SMBIOS UUID ---- */

static void test_smbios_uuid(void)
{
    uint8_t uuid[16];
    int found = smbios_get_system_uuid(uuid);
    /* On QEMU, SMBIOS exists but UUID may be all zeros.
     * On real hardware, UUID should be non-zero. Just verify no crash. */
    TEST_ASSERT(found == 0 || found == 1,
                "smbios_get_system_uuid returns 0 or 1 (no crash)");
}

/* ---- Secure Boot State Consistency ---- */

static void test_secureboot_state_consistency(void)
{
    /* boot_info.secure_boot_enabled should match the UEFI SecureBoot variable.
     * We can't read the raw variable in test context without calling uefi_get_variable
     * (which is a live firmware call -- allowed since it's read-only). Instead,
     * verify consistency with the uefi_secureboot_enabled() accessor. */
    int sb_api = uefi_secureboot_enabled();
    TEST_ASSERT_EQ(g_boot_info.secure_boot_enabled, (uint8_t)sb_api,
                   "boot_info.secure_boot_enabled matches uefi_secureboot_enabled()");
}

/* ---- Registry BIOS Vendor ---- */

static void test_registry_bios_vendor(void)
{
    HKEY hKey;
    long err = RegOpenKeyEx(HKEY_LOCAL_MACHINE, "HARDWARE\\BIOS", 0,
                            KEY_READ, &hKey);
    if (err != ERROR_SUCCESS) {
        TEST_SKIP("HKLM\\HARDWARE\\BIOS key not found");
        return;
    }
    {
        char buf[128];
        uint32_t size = sizeof(buf);
        uint32_t type = 0;
        err = RegQueryValueEx(hKey, "BIOSVendor", (void *)0, &type,
                              (uint8_t *)buf, &size);
        if (err != ERROR_SUCCESS) {
            RegCloseKey(hKey);
            TEST_SKIP("BIOSVendor value not found");
            return;
        }
        TEST_ASSERT(size > 1,
                    "HKLM\\HARDWARE\\BIOS\\BIOSVendor is non-empty");
    }
    RegCloseKey(hKey);
}

/* ---- Secure Boot DB Registry Mirror (S9) ---- */

static void test_secureboot_db_registry_mirror(void)
{
    const struct secureboot_db_info *dbi = secureboot_get_db_info();
    HKEY hKey;
    long err;

    if (!dbi) {
        TEST_SKIP("secureboot_get_db_info() returned NULL");
        return;
    }

    err = RegOpenKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\SecureBoot", 0,
                       KEY_READ, &hKey);
    if (err != ERROR_SUCCESS) {
        TEST_SKIP("HKLM\\SYSTEM\\SecureBoot key not found");
        return;
    }

    {
        uint32_t reg_db = 0, reg_dbx = 0;
        uint32_t size, type;

        size = sizeof(reg_db);
        type = 0;
        err = RegQueryValueEx(hKey, "DbEntries", (void *)0, &type,
                              (uint8_t *)&reg_db, &size);
        if (err == ERROR_SUCCESS) {
            TEST_ASSERT_EQ(reg_db, dbi->db_entries,
                           "DbEntries matches secureboot_get_db_info()->db_entries");
        }

        size = sizeof(reg_dbx);
        type = 0;
        err = RegQueryValueEx(hKey, "DbxEntries", (void *)0, &type,
                              (uint8_t *)&reg_dbx, &size);
        if (err == ERROR_SUCCESS) {
            TEST_ASSERT_EQ(reg_dbx, dbi->dbx_entries,
                           "DbxEntries matches secureboot_get_db_info()->dbx_entries");
        }
    }
    RegCloseKey(hKey);
}

/* ---- UKI signed-payload addresses (v14 ABI; whole-chain Secure Boot) ---- */

static void test_uki_initrd_section_size_consistent(void)
{
    /* Invariant: when the bootloader publishes uki_initrd_addr != 0,
     * uki_initrd_size MUST also be > 0. A non-zero pointer with a
     * zero size means the bootloader copied the section but reported
     * it as absent -- a state inconsistency that would mislead the
     * kernel-side initrd consumer. */
    if (g_boot_info.uki_initrd_addr != 0) {
        TEST_ASSERT(g_boot_info.uki_initrd_size > 0,
                    "uki_initrd_size > 0 when uki_initrd_addr is non-zero");
    } else {
        TEST_ASSERT_EQ(g_boot_info.uki_initrd_size, (uint64_t)0,
                       "uki_initrd_size == 0 when uki_initrd_addr is 0");
    }
    /* Same invariant for recovery and modules. */
    if (g_boot_info.uki_recovery_addr != 0) {
        TEST_ASSERT(g_boot_info.uki_recovery_size > 0,
                    "uki_recovery_size > 0 when uki_recovery_addr is non-zero");
    } else {
        TEST_ASSERT_EQ(g_boot_info.uki_recovery_size, (uint64_t)0,
                       "uki_recovery_size == 0 when uki_recovery_addr is 0");
    }
    if (g_boot_info.uki_modules_addr != 0) {
        TEST_ASSERT(g_boot_info.uki_modules_size > 0,
                    "uki_modules_size > 0 when uki_modules_addr is non-zero");
    } else {
        TEST_ASSERT_EQ(g_boot_info.uki_modules_size, (uint64_t)0,
                       "uki_modules_size == 0 when uki_modules_addr is 0");
    }
}

static void test_boot_flag_uki_implies_no_disk_initrd(void)
{
    /* Cross-check: if the UKI flag is set in boot_info.flags, the
     * payload-loading path must come exclusively from the v14 fields
     * (which can be 0/0 if the UKI shipped no payload sections). The
     * kernel-side initrd loader (when wired) must reject any disk
     * path under this flag -- the bootloader rejection in
     * parse_boot_conf is the upstream check; this test asserts the
     * boot_info publication invariant the kernel observes. If the
     * UKI flag is not set, payload addresses must all be zero
     * (split-path boot does not populate them). */
    if ((g_boot_info.flags & BOOT_FLAG_INVOKED_VIA_UKI) == 0) {
        TEST_ASSERT_EQ(g_boot_info.uki_initrd_addr, (uint64_t)0,
                       "uki_initrd_addr == 0 when not invoked via UKI");
        TEST_ASSERT_EQ(g_boot_info.uki_recovery_addr, (uint64_t)0,
                       "uki_recovery_addr == 0 when not invoked via UKI");
        TEST_ASSERT_EQ(g_boot_info.uki_modules_addr, (uint64_t)0,
                       "uki_modules_addr == 0 when not invoked via UKI");
    }
}

/* Where the loader puts the kernel file: the highest page of a free range that
 * stays clear of the kernel's own segments. */
static void test_kernel_buffer_span(void)
{
    const uint64_t mib = 1024ULL * 1024;
    const struct boot_span kernel = { 1 * mib, 8 * mib };
    const struct boot_span two[2] = { { 1 * mib, 8 * mib }, { 20 * mib, 2 * mib } };
    const struct boot_span wraps = { 30 * mib, ~0ULL };
    const struct boot_span odd = { 20 * mib + 5, 1 };
    const struct boot_span none = { 10 * mib, 0 };
    struct boot_span room = { 1 * mib, 25 * mib };

    TEST_ASSERT_EQ(boot_span_pick(room, 17 * mib, &kernel, 1), 9 * mib,
                   "one range holds the kernel and the buffer side by side");
    TEST_ASSERT_EQ(boot_span_pick(room, 18 * mib, &kernel, 1), 0ULL,
                   "no room beside the kernel");
    TEST_ASSERT_EQ(boot_span_pick(room, 25 * mib, (void *)0, 0), 1 * mib,
                   "a range of exactly the size");
    TEST_ASSERT_EQ(boot_span_pick(room, 26 * mib, (void *)0, 0), 0ULL,
                   "a range too small");
    TEST_ASSERT_EQ(boot_span_pick(room, 5 * mib, two, 2), 15 * mib,
                   "below a range that covers the top");
    TEST_ASSERT_EQ(boot_span_pick(room, 11 * mib, two, 2), 9 * mib,
                   "exactly between two ranges");
    TEST_ASSERT_EQ(boot_span_pick(room, 12 * mib, two, 2), 0ULL,
                   "moved below one range into another");
    TEST_ASSERT_EQ(boot_span_pick(room, 4 * mib, &wraps, 1), 22 * mib,
                   "a range that wraps is above this one");
    TEST_ASSERT_EQ(boot_span_pick(room, 6 * mib, &odd, 1), 14 * mib,
                   "the start stays on a page below an unaligned range");
    TEST_ASSERT_EQ(boot_span_pick(room, 4 * mib, &none, 1), 22 * mib,
                   "an empty range is not in the way");
    TEST_ASSERT_EQ(boot_span_pick(room, 0, &kernel, 1), 0ULL, "no bytes, no buffer");
    {
        /* The loader's handoff page and boot stack: a low fragment under the
         * kept 1 MiB offers nothing, the range above it its top page, so the
         * order in which firmware hands out low pages cannot hide it. */
        const struct boot_span low1m = { 0, 1 * mib };
        const struct boot_span frag = { 0x60000ULL, 0x8000ULL };
        const struct boot_span above = { 2 * mib, 1 * mib };

        TEST_ASSERT_EQ(boot_span_pick(frag, 0x1000ULL, &low1m, 1), 0ULL,
                       "eight low pages under the kept 1 MiB offer nothing");
        TEST_ASSERT_EQ(boot_span_pick(above, 0x1000ULL, &low1m, 1), 3 * mib - 0x1000ULL,
                       "the range above offers its top page");
    }
    room.base = ~0ULL - 2 * mib + 1;
    room.bytes = ~0ULL;
    TEST_ASSERT_EQ(boot_span_pick(room, 4 * mib, (void *)0, 0), 0ULL,
                   "a range that wraps ends at the last address");
}

/* Firmware's ranges may overlap: the rooms are the free ranges less every page
 * a taken range covers, wherever it lies over them. */
static void test_kernel_buffer_overlap(void)
{
    const uint64_t mib = 1024ULL * 1024, page = 4096, F = BOOT_SPAN_FREE;
    struct boot_span s[12] = {
        { (40 * mib) | F, 8 * mib },            /* free, listed out of order */
        { 33 * mib - page, page },              /* taken: the top page of the room below */
        { (1 * mib) | F, 32 * mib },
        { 20 * mib, page },                     /* taken: one page in the middle */
    };

    TEST_ASSERT_EQ(boot_span_free_rooms(s, 4, 12), 3u, "three rooms");
    TEST_ASSERT_EQ(s[0].base, 1 * mib, "below the middle page");
    TEST_ASSERT_EQ(s[0].bytes, 19 * mib, "up to it");
    TEST_ASSERT_EQ(s[1].base, 20 * mib + page, "above it");
    TEST_ASSERT_EQ(s[1].bytes, 13 * mib - 2 * page, "up to the taken top page");
    TEST_ASSERT_EQ(s[2].base, 40 * mib, "the room listed first, in order");
    TEST_ASSERT_EQ(boot_span_pick(s[1], 8 * mib, (void *)0, 0), 25 * mib - page,
                   "a buffer goes a page under the taken top page");

    {   /* A taken range over part of a room cuts only that part. */
        struct boot_span t[8] = { { (1 * mib) | F, 4 * mib }, { 2 * mib, 2 * mib } };
        TEST_ASSERT_EQ(boot_span_free_rooms(t, 2, 8), 2u, "below and above it");
        TEST_ASSERT_EQ(t[0].bytes, 1 * mib, "below the taken part");
        TEST_ASSERT_EQ(t[1].base, 4 * mib, "above it");
        TEST_ASSERT_EQ(t[1].bytes, 1 * mib, "to the room's end");
    }
    {   /* A taken range over the whole of memory leaves nothing; a too-small array refuses. */
        struct boot_span t[4] = { { (1 * mib) | F, 4 * mib }, { 0, ~0ULL } };
        TEST_ASSERT_EQ(boot_span_free_rooms(t, 2, 4), 0u, "one over everything leaves no room");
        t[0].base = (1 * mib) | F; t[0].bytes = 4 * mib;
        t[1].base = 2 * mib; t[1].bytes = page;
        TEST_ASSERT_EQ(boot_span_free_rooms(t, 2, 3), ~0u, "rooms that do not fit are refused");
    }
    {   /* Free ranges that touch make one room. */
        struct boot_span t[6] = { { (2 * mib) | F, 1 * mib }, { (1 * mib) | F, 1 * mib } };
        TEST_ASSERT_EQ(boot_span_free_rooms(t, 2, 6), 1u, "two touching ranges are one room");
        TEST_ASSERT_EQ(t[0].base, 1 * mib, "from the lower one");
        TEST_ASSERT_EQ(t[0].bytes, 2 * mib, "to the upper one's end");
    }
    {   /* Twenty copies of one free range over twenty taken pages leave the
         * rooms of one copy, and fit twice the descriptors: each copy cut on
         * its own would make 420 pieces. */
        struct boot_span t[82];
        unsigned k;

        for (k = 0; k < 20; k++) {
            t[k].base = (1 * mib) | F;
            t[k].bytes = 41 * page;
            t[20 + k].base = 1 * mib + (2 * k + 1) * page;
            t[20 + k].bytes = page;
        }
        TEST_ASSERT_EQ(boot_span_free_rooms(t, 40, 82), 21u, "the rooms of the union");
        TEST_ASSERT_EQ(t[20].base, 1 * mib + 40 * page, "the last room is above the last taken page");
    }
}

/* A firmware whose 16 pages are two free ranges, [0, 5) and [5, 16), without page 9. */
static int claim_span_take(void *ctx, unsigned long long base, unsigned long long pages)
{
    uint32_t *held = (uint32_t *)ctx, want = ((1u << pages) - 1) << (base / 4096);

    if ((*held & want) != 0 || (want & (1u << 9)) != 0 || ((want & 0x1Fu) && (want & ~0x1Fu)))
        return 0;
    *held |= want;
    return 1;
}

/* The same firmware frees only what one request took: a range inside one free range. */
static int claim_span_drop(void *ctx, unsigned long long base, unsigned long long pages)
{
    uint32_t *held = (uint32_t *)ctx;
    uint32_t want = (uint32_t)(((1ull << pages) - 1) << (base / 4096));

    if ((*held & want) != want || ((want & 0x1Fu) && (want & ~0x1Fu)))
        return 0;
    *held &= ~want;
    return 1;
}

static void test_kernel_claim_spans(void)
{
    uint32_t held = 0;

    TEST_ASSERT_EQ(boot_span_claim(3 * 4096, 5, claim_span_take, &held), 1, "across two free ranges");
    TEST_ASSERT_EQ(held, 0xF8u, "all five pages, each once");
    TEST_ASSERT_EQ(boot_span_claim(8 * 4096, 1, claim_span_take, &held), 1, "a page on its own");
    TEST_ASSERT_EQ(boot_span_claim(10 * 4096, 2, claim_span_take, &held), 1, "in one free range");
    TEST_ASSERT_EQ(held, 0xDF8u, "those and no more");
    TEST_ASSERT_EQ(boot_span_claim(8 * 4096, 4, claim_span_take, &held), 0, "one that is held");
    held = 0;
    TEST_ASSERT_EQ(boot_span_claim(8 * 4096, 4, claim_span_take, &held), 0, "one that is never free");

    /* The kernel's pages are claimed all or none, and given back as taken. */
    held = 0;
    TEST_ASSERT_EQ(boot_span_claim_whole(3 * 4096, 8, claim_span_take, claim_span_drop, &held), 0,
                   "a range over the page that is never free is refused");
    TEST_ASSERT_EQ(held, 0u, "and every page taken before the refusal is given back");
    TEST_ASSERT_EQ(boot_span_claim_whole(3 * 4096, 5, claim_span_take, claim_span_drop, &held), 1,
                   "a range across two free ranges is claimed");
    TEST_ASSERT_EQ(held, 0xF8u, "all of it");
    boot_span_release(3 * 4096, 5, claim_span_drop, &held);
    TEST_ASSERT_EQ(held, 0u, "and given back in the pieces it was taken in");
    held = 1u << 12;
    TEST_ASSERT_EQ(boot_span_claim_whole(10 * 4096, 4, claim_span_take, claim_span_drop, &held), 0,
                   "a range ending on a held page is refused");
    TEST_ASSERT_EQ(held, 1u << 12, "leaving only the page that was held");
}

/* A firmware that answers a request only inside one of its rooms, once for each page. */
struct room_firmware {
    const struct boot_span *rooms;
    unsigned n, refuse;                 /* the request it refuses, counted from 1 */
    unsigned asked;
    uint64_t pages, next;
};

static int room_take(void *ctx, unsigned long long base, unsigned long long pages)
{
    struct room_firmware *fw = (struct room_firmware *)ctx;

    if (++fw->asked == fw->refuse || base != fw->next)
        return 0;
    for (unsigned i = 0; i < fw->n; i++) {
        struct boot_span piece = { base, pages * 4096 };
        if (boot_span_within(piece, fw->rooms[i].base, fw->rooms[i].base + fw->rooms[i].bytes)) {
            fw->pages += pages;
            fw->next = base + piece.bytes;
            return 1;
        }
    }
    return 0;
}

/* The loader's fixed page-table frames are claimed a page at a time; a
 * refusal part way gives back exactly what was taken, last first. */
struct page_firmware {
    uint64_t refuse;                    /* the page it refuses */
    uint64_t asked[8], freed[8];
    unsigned nasked, nfreed;
};

static int page_take(void *ctx, unsigned long long base, unsigned long long pages)
{
    struct page_firmware *fw = (struct page_firmware *)ctx;

    if (pages != 1 || fw->nasked == 8)
        return 0;
    fw->asked[fw->nasked++] = base;
    return base != fw->refuse;
}

static void page_give(void *ctx, unsigned long long base, unsigned long long pages)
{
    struct page_firmware *fw = (struct page_firmware *)ctx;

    if (pages == 1 && fw->nfreed < 8)
        fw->freed[fw->nfreed++] = base;
}

static void test_page_table_frames_claim(void)
{
    struct page_firmware fw = { 0x73000, { 0 }, { 0 }, 0, 0 };
    unsigned long long refused = 0;

    TEST_ASSERT_EQ(boot_span_claim_each(0x70000, 6, page_take, page_give, &fw, &refused), 0,
                   "an interior refusal fails the claim");
    TEST_ASSERT_EQ(refused, 0x73000ULL, "and names the refused page");
    TEST_ASSERT_EQ(fw.nasked, 4u, "no page past the refused one is asked for");
    TEST_ASSERT_EQ(fw.nfreed, 3u, "every page taken is given back");
    TEST_ASSERT_EQ(fw.freed[0], 0x72000ULL, "the last taken first");
    TEST_ASSERT_EQ(fw.freed[1], 0x71000ULL, "then the one before it");
    TEST_ASSERT_EQ(fw.freed[2], 0x70000ULL, "and the first last");

    fw = (struct page_firmware){ 0x70000, { 0 }, { 0 }, 0, 0 };
    TEST_ASSERT_EQ(boot_span_claim_each(0x70000, 6, page_take, page_give, &fw, &refused), 0,
                   "a refused first page fails the claim");
    TEST_ASSERT_EQ(fw.nfreed, 0u, "with nothing to give back");

    fw = (struct page_firmware){ ~0ULL, { 0 }, { 0 }, 0, 0 };
    refused = 0;
    TEST_ASSERT_EQ(boot_span_claim_each(0x70000, 6, page_take, page_give, &fw, &refused), 1,
                   "six free pages are claimed");
    TEST_ASSERT_EQ(fw.nasked, 6u, "one request a page");
    TEST_ASSERT_EQ(fw.asked[5], 0x75000ULL, "up to the last frame");
    TEST_ASSERT_EQ(fw.nfreed, 0u, "and none given back");
}

/* A claim asks once for each room it crosses, wherever the rooms end. */
static void test_kernel_claim_rooms(void)
{
    struct boot_span rooms[16];
    const struct boot_span file = { 0x1000000, 4096ULL * 4096 }, log = { 0x10F1000, 32 * 4096 };
    struct room_firmware fw = { rooms, 16, 0, 0, 0, file.base };

    /* 4,096 pages with an end at page 257, 513 and each 256 after; halves need 136 requests. */
    for (unsigned i = 0; i < 16; i++) {
        uint64_t from = i == 0 ? 0 : i * 256 + 1, to = i == 15 ? 4096 : (i + 1) * 256 + 1;
        rooms[15 - i] = (struct boot_span){ file.base + from * 4096, (to - from) * 4096 };
    }
    boot_span_sort(rooms, 16);
    unsigned next = 0;
    struct boot_span run = boot_span_run(rooms, 16, &next);
    TEST_ASSERT_EQ(run.base, file.base, "the run begins with the lowest room");
    TEST_ASSERT_EQ(run.bytes, file.bytes, "and takes in all sixteen, in any order");
    TEST_ASSERT_EQ(next, 16u, "in one pass");
    TEST_ASSERT_EQ(boot_span_claim_rooms(file, rooms, 16, room_take, &fw), 1, "the whole run");
    TEST_ASSERT_EQ(fw.pages, 4096ULL, "each page once");
    TEST_ASSERT_EQ(fw.asked, 16u, "one request a room");

    fw = (struct room_firmware){ rooms, 16, 0, 0, 0, log.base };
    TEST_ASSERT_EQ(boot_span_claim_rooms(log, rooms, 16, room_take, &fw), 1, "a log across two rooms");
    TEST_ASSERT_EQ(fw.asked, 2u, "in two requests");
    TEST_ASSERT_EQ(fw.pages, 32ULL, "all of it");
    fw = (struct room_firmware){ rooms, 16, 2, 0, 0, log.base };
    TEST_ASSERT_EQ(boot_span_claim_rooms(log, rooms, 16, room_take, &fw), 0, "the second one refused");
    fw = (struct room_firmware){ &rooms[15], 1, 0, 0, 0, log.base };
    TEST_ASSERT_EQ(boot_span_claim_rooms(log, &rooms[15], 1, room_take, &fw), 0, "in no room");
    TEST_ASSERT_EQ(fw.asked, 0u, "asks for nothing");
    const struct boot_span twice[2] = { { 0x100000, 0x1000 }, { 0x100000, 0x3000 } };
    const struct boot_span three = { 0x100000, 0x3000 };
    next = 0;
    run = boot_span_run(twice, 2, &next);
    TEST_ASSERT_EQ(run.bytes, three.bytes, "rooms that begin together are the longest one");
    fw = (struct room_firmware){ twice, 2, 0, 0, 0, three.base };
    TEST_ASSERT_EQ(boot_span_claim_rooms(three, twice, 2, room_take, &fw), 1, "rooms that begin together");
    TEST_ASSERT_EQ(fw.asked, 1u, "the longest serves");
    {
        /* The loader's boot stack: two adjacent 128 KiB descriptors hold the
         * 256 KiB run between them, clear of the kept low 1 MiB, in one
         * request per descriptor. */
        const struct boot_span halves[2] = { { 0x200000, 0x20000 }, { 0x220000, 0x20000 } };
        const struct boot_span low1m = { 0, 0x100000 };
        struct boot_span stack = { 0, 0x40000 };

        next = 0;
        run = boot_span_run(halves, 2, &next);
        stack.base = boot_span_pick(run, stack.bytes, &low1m, 1);
        TEST_ASSERT_EQ(stack.base, 0x200000ULL, "a stack across two descriptors is found");
        fw = (struct room_firmware){ halves, 2, 0, 0, 0, stack.base };
        TEST_ASSERT_EQ(boot_span_claim_rooms(stack, halves, 2, room_take, &fw), 1, "and claimed");
        TEST_ASSERT_EQ(fw.asked, 2u, "one request a descriptor");
    }

    /* Two that overlap, found and claimed in both orders. */
    for (unsigned order = 0; order < 2; order++) {
        struct boot_span over[2] = { { order ? 0xA000 : 0x2000, 0xA000 }, { order ? 0x2000 : 0xA000, 0xA000 } };
        struct boot_span want = { 0, 0x11000 };
        boot_span_sort(over, 2);
        next = 0;
        run = boot_span_run(over, 2, &next);
        want.base = boot_span_pick(run, want.bytes, (void *)0, 0);
        TEST_ASSERT_EQ(want.base, 0x3000ULL, "a span that neither holds");
        fw = (struct room_firmware){ over, 2, 0, 0, 0, want.base };
        TEST_ASSERT_EQ(boot_span_claim_rooms(want, over, 2, room_take, &fw), 1, "is claimed");
        TEST_ASSERT_EQ(fw.pages, 17ULL, "each page once");
    }

    struct boot_span gap[3] = { { 0x9000, 0x1000 }, { 0x1000, 0x1000 }, { 0x2000, 0x1000 } };
    boot_span_sort(gap, 3);
    next = 0;
    run = boot_span_run(gap, 3, &next);
    TEST_ASSERT_EQ(run.bytes, 0x2000ULL, "a gap ends a run");
    run = boot_span_run(gap, 3, &next);
    TEST_ASSERT_EQ(run.base, 0x9000ULL, "and the next begins after it");

    /* A descriptor that wraps makes nothing free, above its base or anywhere. */
    struct boot_span wraps = boot_span_pages(0x200000000ULL, ~0ULL >> 12);
    TEST_ASSERT_EQ(wraps.bytes, 0ULL, "a wrapping descriptor is no range");
    TEST_ASSERT_EQ(boot_span_pages(0x1000, ~0ULL).bytes, 0ULL, "nor a count that overflows");
    TEST_ASSERT_EQ(boot_span_pages(0x1000, 3).bytes, 0x3000ULL, "three pages");
    TEST_ASSERT_EQ(boot_span_pages(~0xFFFULL - 0x1000, 1).bytes, 0x1000ULL, "the last that fits");
    TEST_ASSERT_EQ(boot_span_pages(~0xFFFULL, 1).bytes, 0ULL, "the end is past the last address");
    TEST_ASSERT_EQ(next, 3u, "the last");
}

static void test_kernel_entry_span(void)
{
    const struct boot_span code = { 0x100000, 0x1000 }, none = { 0x100000, 0 }, top = { ~0ULL - 15, 64 };

    TEST_ASSERT_EQ(boot_span_holds(code, 0x100000), 1, "its first byte");
    TEST_ASSERT_EQ(boot_span_holds(code, 0x100FFF), 1, "its last");
    TEST_ASSERT_EQ(boot_span_holds(code, 0x101000), 0, "the one after");
    TEST_ASSERT_EQ(boot_span_holds(code, 0xFFFFF), 0, "the one before");
    TEST_ASSERT_EQ(boot_span_holds(none, 0x100000), 0, "an empty segment holds nothing");
    TEST_ASSERT_EQ(boot_span_holds(top, ~0ULL), 1, "the last byte of the address space");
}

/* A segment follows the one before it when the two share no page. */
static void test_kernel_segment_order(void)
{
    const struct boot_span first = { 0x100000, 0x1000 }, at_end = { 0x101000, 16 };
    const struct boot_span shares = { 0x101800, 16 }, inside = { 0x100800, 16 }, below = { 0xFF000, 16 };
    const struct boot_span odd = { 0x100000, 0x1001 }, top = { ~0ULL - 4095, 8192 };

    TEST_ASSERT_EQ(boot_span_follows(first, at_end), 1, "on the next page");
    TEST_ASSERT_EQ(boot_span_follows(odd, shares), 0, "on the page the first ends on");
    TEST_ASSERT_EQ(boot_span_follows(first, inside), 0, "inside it");
    TEST_ASSERT_EQ(boot_span_follows(first, below), 0, "below it");

    struct boot_span run = { 0x100000, 0x1000 };
    const struct boot_span next = { 0x101000, 0x2000 }, wraps = { 0x103000, ~0ULL };
    TEST_ASSERT_EQ(boot_span_join(&run, next), 1, "joined");
    TEST_ASSERT_EQ(run.bytes, 0x3000ULL, "by its length");
    TEST_ASSERT_EQ(boot_span_join(&run, next), 0, "not twice");
    TEST_ASSERT_EQ(boot_span_join(&run, wraps), 0, "not past the top");
    TEST_ASSERT_EQ(boot_span_within(run, 0x100000, 0x103000), 1, "exactly inside");
    TEST_ASSERT_EQ(boot_span_within(run, 0x101000, 0x103000), 0, "below the floor");
    TEST_ASSERT_EQ(boot_span_within(run, 0x100000, 0x102FFF), 0, "past the top");
    TEST_ASSERT_EQ(boot_span_within(wraps, 0x100000, ~0ULL), 0, "a wrapping span");
    TEST_ASSERT_EQ(boot_span_follows(top, first), 0, "after one that wraps");
}

static void test_uki_cmdline_rejects_initrd_token(void)
{
    /* Bare initrd= at start of buffer must be detected. */
    const unsigned char buf1[] = "initrd=disk-payload.img";
    const char *r1 = uki_find_disk_override_token(buf1, sizeof(buf1) - 1);
    TEST_ASSERT(r1 != (const char *)0,
                "uki_find_disk_override_token detects 'initrd=' at offset 0");

    /* initrd= preceded by space must be detected. */
    const unsigned char buf2[] = "console=ttyS0 initrd=disk.img quiet";
    const char *r2 = uki_find_disk_override_token(buf2, sizeof(buf2) - 1);
    TEST_ASSERT(r2 != (const char *)0,
                "uki_find_disk_override_token detects 'initrd=' after space");

    /* "noinitrd=foo" must NOT match (initrd= not at token start). */
    const unsigned char buf3[] = "console=ttyS0 noinitrd=foo";
    const char *r3 = uki_find_disk_override_token(buf3, sizeof(buf3) - 1);
    TEST_ASSERT_EQ(r3, (const char *)0,
                   "uki_find_disk_override_token rejects substring match 'noinitrd='");

    /* module= (singular) and recovery_image= (full key) -- the
     * actual parser keys per parse_conf_kv in bootx64.c. */
    const unsigned char buf4[] = "module=foo.eif";
    TEST_ASSERT(uki_find_disk_override_token(buf4, sizeof(buf4) - 1) != (const char *)0,
                "uki_find_disk_override_token detects 'module=' at offset 0");
    const unsigned char buf5[] = "recovery_image=foo.img";
    TEST_ASSERT(uki_find_disk_override_token(buf5, sizeof(buf5) - 1) != (const char *)0,
                "uki_find_disk_override_token detects 'recovery_image=' at offset 0");

    /* "modules=" plural and "recovery=" short are NOT parser keys.
     * Helper deliberately ignores them -- rejecting them would be
     * defense theater since the parser never stages those. */
    const unsigned char buf4b[] = "modules=foo.cpio";
    TEST_ASSERT_EQ(uki_find_disk_override_token(buf4b, sizeof(buf4b) - 1),
                   (const char *)0,
                   "uki_find_disk_override_token does not flag non-parser key 'modules='");
    const unsigned char buf5b[] = "recovery=foo.img";
    TEST_ASSERT_EQ(uki_find_disk_override_token(buf5b, sizeof(buf5b) - 1),
                   (const char *)0,
                   "uki_find_disk_override_token does not flag non-parser key 'recovery='");

    /* Clean cmdline (no override tokens) must return NULL. */
    const unsigned char buf6[] = "console=ttyS0,115200 quiet noapic";
    TEST_ASSERT_EQ(uki_find_disk_override_token(buf6, sizeof(buf6) - 1),
                   (const char *)0,
                   "uki_find_disk_override_token returns NULL on clean cmdline");

    /* Empty buffer / NULL safety. */
    TEST_ASSERT_EQ(uki_find_disk_override_token(buf1, 0),
                   (const char *)0,
                   "uki_find_disk_override_token returns NULL on zero-length buffer");
    TEST_ASSERT_EQ(uki_find_disk_override_token((const unsigned char *)0, 100),
                   (const char *)0,
                   "uki_find_disk_override_token returns NULL on NULL buffer");

    /* Tab + newline + carriage return as separators. */
    const unsigned char buf7[] = "x\tinitrd=foo";
    TEST_ASSERT(uki_find_disk_override_token(buf7, sizeof(buf7) - 1) != (const char *)0,
                "uki_find_disk_override_token detects 'initrd=' after tab");
    const unsigned char buf8[] = "x\nrecovery_image=bar";
    TEST_ASSERT(uki_find_disk_override_token(buf8, sizeof(buf8) - 1) != (const char *)0,
                "uki_find_disk_override_token detects 'recovery_image=' after newline");
    const unsigned char buf8b[] = "x\rmodule=baz.eif";
    TEST_ASSERT(uki_find_disk_override_token(buf8b, sizeof(buf8b) - 1) != (const char *)0,
                "uki_find_disk_override_token detects 'module=' after CR");

    /* Truncated near end: "initrd" without "=" must NOT match. */
    const unsigned char buf9[] = "initrd";
    TEST_ASSERT_EQ(uki_find_disk_override_token(buf9, sizeof(buf9) - 1),
                   (const char *)0,
                   "uki_find_disk_override_token requires trailing '=' for initrd");

    /* "module" without "=" must NOT match. */
    const unsigned char buf9b[] = "module";
    TEST_ASSERT_EQ(uki_find_disk_override_token(buf9b, sizeof(buf9b) - 1),
                   (const char *)0,
                   "uki_find_disk_override_token requires trailing '=' for module");

    /* "recovery_imag" (truncated key) must NOT match. */
    const unsigned char buf9c[] = "recovery_imag=foo";
    TEST_ASSERT_EQ(uki_find_disk_override_token(buf9c, sizeof(buf9c) - 1),
                   (const char *)0,
                   "uki_find_disk_override_token requires full 'recovery_image=' key");
}

/* ---- SecureBoot Drift Detection (gap-audit 2026-05-01 M2) ---- */

static void test_secureboot_drift_detection(void)
{
    /* The boot snapshot must already be captured (uefi_secureboot_init
     * runs in Phase 1 before any test runs). A no-op revalidate should
     * report no drift because no UEFI variables changed between init
     * and now. */
    int initial_drift = uefi_secureboot_drift_detected();
    int tick_result = uefi_secureboot_revalidate_tick();

    /* If an earlier test or boot-time anomaly already flagged drift
     * we can not assert "no drift" -- only that the tick result is
     * idempotent (sticky once set). */
    if (initial_drift) {
        TEST_ASSERT_EQ(uefi_secureboot_drift_detected(), 1,
                       "drift flag is sticky once set");
        return;
    }

    TEST_ASSERT_EQ(tick_result, 0,
                   "revalidate_tick returns 0 when state matches boot snapshot");
    TEST_ASSERT_EQ(uefi_secureboot_drift_detected(), 0,
                   "drift flag stays clear when no mismatch observed");

    /* refresh() re-reads UEFI variables and re-runs the comparison.
     * On a non-tampered system the variables match the boot snapshot,
     * so this should also report no drift. On a system without UEFI
     * runtime services available the function returns 0 (no drift
     * signal possible) -- still 0. */
    int refresh_result = uefi_secureboot_refresh();
    TEST_ASSERT_EQ(refresh_result, 0,
                   "refresh returns 0 on untampered system");
    TEST_ASSERT_EQ(uefi_secureboot_drift_detected(), 0,
                   "drift flag still clear after refresh on untampered system");
}

/* ---- Serial Detection (S10: SPCR Auto-Detection) ---- */

static void test_serial_source_valid(void)
{
    /* serial_source must be 0 (none), 1 (SPCR), 2 (I/O probe), or 3 (excluded) */
    TEST_ASSERT(g_boot_info.serial_source <= BOOT_SERIAL_SOURCE_EXCLUDED,
                "serial_source is 0 (none), 1 (SPCR), 2 (probe), or 3 (excluded)");
}

static void test_serial_source_matches_port(void)
{
    /* If serial_port is set, serial_source must be SPCR or PROBE (not NONE/EXCLUDED) */
    if (g_boot_info.serial_port != 0) {
        TEST_ASSERT(g_boot_info.serial_source == BOOT_SERIAL_SOURCE_SPCR ||
                    g_boot_info.serial_source == BOOT_SERIAL_SOURCE_PROBE,
                    "serial_source is SPCR or PROBE when serial_port is set");
    }
    if (g_boot_info.serial_source == BOOT_SERIAL_SOURCE_EXCLUDED) {
        TEST_ASSERT_EQ((uint64_t)g_boot_info.serial_port, 0u,
                       "BOOT_SERIAL_SOURCE_EXCLUDED pairs with serial_port == 0");
    }
}

static void test_serial_baud_valid(void)
{
    /* If serial_source is non-zero, baud must be a standard rate or 0 */
    if (g_boot_info.serial_source > 0) {
        uint32_t baud = g_boot_info.serial_baud;
        TEST_ASSERT(baud == 9600 || baud == 19200 || baud == 38400 ||
                    baud == 57600 || baud == 115200 || baud == 0,
                    "serial_baud is a standard rate (or 0 for default)");
    }
}

static void test_serial_port_standard(void)
{
    /* serial_source == 2 (I/O probe fallback) is COM1 or COM2 only --
     * the no-SPCR scratch-register probe in serial_early_init only
     * checks those two ports.  serial_source == 1 (SPCR) accepts any
     * firmware-declared 16-bit I/O base in [1, 0xFFF8] because SPCR
     * (ACPI Serial Port Console Redirection) may legitimately
     * advertise COM3 (0x3E8), COM4 (0x2E8), or a vendor-custom
     * address; the bootloader broadened to honor that.  Upper bound
     * stays at 0xFFF8 so the 16550 register block (base..base+7)
     * stays inside the 16-bit I/O port space. */
    if (g_boot_info.serial_port == 0)
        return;
    if (g_boot_info.serial_source == 2) {
        TEST_ASSERT(g_boot_info.serial_port == 0x3F8 ||
                    g_boot_info.serial_port == 0x2F8,
                    "I/O-probe fallback: serial_port is COM1 or COM2");
    } else if (g_boot_info.serial_source == 1) {
        TEST_ASSERT(g_boot_info.serial_port <= 0xFFF8,
                    "SPCR: serial_port within 16-bit I/O port space");
    }
}

/* ---- UKI (Unified Kernel Image) ---- */

/* BOOT_FLAG_INVOKED_VIA_UKI is part of BOOT_FLAG_MASK_KNOWN; the
 * boot_rollback_validate path rejects unknown flag bits, so adding
 * the flag to the mask is part of the v10 ABI contract. */
static void test_uki_flag_in_known_mask(void)
{
    TEST_ASSERT((BOOT_FLAG_MASK_KNOWN & BOOT_FLAG_INVOKED_VIA_UKI) != 0,
                "BOOT_FLAG_INVOKED_VIA_UKI is part of BOOT_FLAG_MASK_KNOWN");
}

/* The four flag bits MUST occupy distinct positions; a collision would
 * silently merge two semantic states (e.g. UKI invocation conflated
 * with rollback refusal). */
static void test_uki_flag_distinct_position(void)
{
    uint32_t all = BOOT_FLAG_ROLLBACK_REFUSAL |
                   BOOT_FLAG_ROLLBACK_READ_FAILED |
                   BOOT_FLAG_WARM_UPDATE |
                   BOOT_FLAG_INVOKED_VIA_UKI;
    TEST_ASSERT_EQ(__builtin_popcount(all), 4,
                   "four BOOT_FLAG_* bits occupy distinct positions");
    TEST_ASSERT((BOOT_FLAG_INVOKED_VIA_UKI &
                 (BOOT_FLAG_ROLLBACK_REFUSAL |
                  BOOT_FLAG_ROLLBACK_READ_FAILED |
                  BOOT_FLAG_WARM_UPDATE)) == 0,
                "BOOT_FLAG_INVOKED_VIA_UKI does not overlap any prior flag");
}

/* The flag bit's existence implies BOOT_INFO_VERSION >= 10; the
 * version bump is what tells the kernel the bit is meaningful. */
static void test_uki_flag_implies_v10_abi(void)
{
    TEST_ASSERT(BOOT_INFO_VERSION >= 10,
                "BOOT_INFO_VERSION >= 10 (UKI flag bit landed in v10)");
}

/* ---- EFI System Partition integrity (TODO-02 ESP integrity) -----------
 *
 * The bootloader's esp_integrity_check() runs pre-load and writes
 * three new fields plus mirrors the result to the registry. We verify
 * (1) the boot_info ABI carries the fields at the v11 layout, (2)
 * size_mb is non-zero on the disk-boot smoke path (i.e. when BlockIO
 * was usable), and (3) the registry seed produced HKLM\HARDWARE\BOOT
 * \ESP\Uuid as a non-empty string when the boot device is GPT (the
 * common smoke-test case). These are runtime oracle queries -- no
 * live boot infrastructure is invoked from the test body.
 */

static void test_esp_integrity_v11_abi(void)
{
    TEST_ASSERT(BOOT_INFO_VERSION >= 11,
                "BOOT_INFO_VERSION >= 11 (ESP integrity fields landed in v11)");
    /* The struct must contain the three new fields by name at the
     * compile-time layout. The static asserts in boot_info.h enforce
     * total size; the runtime test confirms the producer actually
     * stored sane values into them. */
    uint32_t valid_bit = (uint32_t)g_boot_info.esp_type_guid_valid;
    TEST_ASSERT(valid_bit <= 1,
                "esp_type_guid_valid is a single bit (0 or 1)");
    uint32_t fs_type = (uint32_t)g_boot_info.esp_filesystem_type;
    TEST_ASSERT(fs_type <= 2,
                "esp_filesystem_type in {0=unknown, 1=FAT16, 2=FAT32}");
}

/* Disk-boot path: when the bootloader had BlockIO available it
 * populates esp_size_mb. UKI mode also populates from the partition's
 * BlockIO before fast-skipping, so a zero here means BlockIO was
 * absent (PXE / RAM-disk only). The registry seed mirrors the same
 * value, so cross-check that they agree. */
static void test_esp_size_mb_consistency(void)
{
    HKEY hKey = (HKEY)0;
    if (RegOpenKeyEx(HKEY_LOCAL_MACHINE, "HARDWARE\\BOOT\\ESP",
                     0, KEY_READ, &hKey) != ERROR_SUCCESS) {
        TEST_SKIP("HKLM\\HARDWARE\\BOOT\\ESP key absent -- non-disk boot path");
    }
    uint32_t size_mb = 0;
    uint32_t reg_dword = 0;
    if (RegGetDword(hKey, "SizeMB", &reg_dword) == ERROR_SUCCESS)
        size_mb = reg_dword;
    RegCloseKey(hKey);
    TEST_ASSERT_EQ((uint64_t)size_mb,
                   (uint64_t)g_boot_info.esp_size_mb,
                   "registry SizeMB matches g_boot_info.esp_size_mb");
}

/* GPT boot path: the registry seed writes Uuid as the formatted
 * unique partition GUID (matches PartitionGUID). On non-GPT boots
 * (network, MBR-only test image) the seed writes an empty string so
 * the key always has a value. We just verify the Uuid string is
 * either empty (non-GPT) or a 36-char canonical form. */
static void test_esp_registry_uuid_format(void)
{
    HKEY hKey = (HKEY)0;
    if (RegOpenKeyEx(HKEY_LOCAL_MACHINE, "HARDWARE\\BOOT\\ESP",
                     0, KEY_READ, &hKey) != ERROR_SUCCESS) {
        TEST_SKIP("HKLM\\HARDWARE\\BOOT\\ESP key absent -- non-disk boot path");
    }
    char uuid_str[64];
    uuid_str[0] = '\0';
    long rc = RegGetString(hKey, "Uuid", uuid_str, sizeof(uuid_str));
    RegCloseKey(hKey);
    TEST_ASSERT(rc == ERROR_SUCCESS,
                "HKLM\\HARDWARE\\BOOT\\ESP\\Uuid value is present");
    uuid_str[sizeof(uuid_str) - 1] = '\0';
    /* Length is either 0 (non-GPT) or 36 (canonical GUID). */
    uint32_t len = 0;
    while (len < sizeof(uuid_str) - 1 && uuid_str[len] != '\0') len++;
    TEST_ASSERT(len == 0 || len == 36,
                "Uuid string is empty or 36-char canonical GUID");
    if (len == 36) {
        /* Canonical form: 8-4-4-4-12 hex with dashes at fixed positions. */
        TEST_ASSERT(uuid_str[8] == '-' && uuid_str[13] == '-' &&
                    uuid_str[18] == '-' && uuid_str[23] == '-',
                    "Uuid dashes at positions 8/13/18/23");
    }
}

/* ---- Win32 Firmware Variable + Table Surface (TODO-02 firmware section) ----
 *
 * The kernel32 export table reserves SSDT slots for the Win32 firmware
 * variable + table APIs. The user-mode kernel32 trampoline (the
 * Win32 API surface TODO Console & Process API, not yet shipped) handles
 * the actual ANSI/Wide conversion + GUID parsing. These tests verify
 * (1) the export-table sort invariant survived the new insertions,
 * (2) the QueryVariableInfo registry mirror at HKLM\SYSTEM\SecureBoot
 * \Vars carries either VarsValid=1 + non-zero sizes OR VarsValid=0
 * (unavailable -- distinguishable from real zero quota), (3)
 * NtQuerySystemInformation(SystemFirmwareTableInformation) responds
 * coherently to the ACPI enumerate path. */

#include "kernel/pe.h"
#include "kernel/nt/ssdt.h"
#include "kernel/nt/service_numbers.h"
#include "boot/crash_log.h"

static void __attribute__((minsize)) test_uefi_reserved_vars(void)
{
    struct boot_uefi_guid g = BOOT_CRASH_LOG_GUID;
    static const struct boot_uefi_guid vendor = IMPOSSIBLE_OS_VENDOR_GUID_INIT;
    static const uint16_t unset[] = u"ImpossibleUnset";

    TEST_ASSERT(uefi_var_is_reserved(&g, BOOT_CRASH_LOG_VAR), "the crash-log pointer");
    TEST_ASSERT(uefi_var_is_reserved(&vendor, u"ImpossibleOS-MarkGood"), "MarkGood");
    TEST_ASSERT(!uefi_var_is_reserved(&vendor, unset), "another name of the vendor's");
    /* A delete through the syscall, of a name nothing uses: refused before the firmware
     * could say that it does not exist. */
    TEST_ASSERT_EQ(ssdt_dispatch(SSDT_NtSetSystemEnvironmentValueEx, (uint64_t)(uintptr_t)unset,
                                 (uint64_t)(uintptr_t)&g, 0, 0, 0, 0),
                   STATUS_ACCESS_DENIED, "refused");
    g.data1++;
    TEST_ASSERT(!uefi_var_is_reserved(&g, BOOT_CRASH_LOG_VAR), "another namespace");
}

static void test_kernel32_exports_sorted(void)
{
    int violations = pe_exports_sorted_check();
    TEST_ASSERT_EQ(violations, 0,
                   "pe_exports_sorted_check returns 0 (kernel32+ntdll tables strictly sorted)");
}

/* HKLM\SYSTEM\SecureBoot\Vars must always carry VarsValid; the size
 * fields are present iff VarsValid=1. Either shape is correct -- the
 * test rejects the broken intermediate state where VarsValid is
 * missing or VarsValid=0 with size keys present. */
static void test_vars_registry_validity_contract(void)
{
    HKEY hKey = (HKEY)0;
    long rc = RegOpenKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\SecureBoot\\Vars",
                           0, KEY_READ, &hKey);
    if (rc != ERROR_SUCCESS) {
        TEST_SKIP("HKLM\\SYSTEM\\SecureBoot\\Vars absent -- registry not seeded");
    }
    uint32_t valid = 0xFFFFFFFFu;
    long vrc = RegGetDword(hKey, "VarsValid", &valid);
    TEST_ASSERT(vrc == ERROR_SUCCESS,
                "VarsValid DWORD is present");
    TEST_ASSERT(valid <= 1,
                "VarsValid is a single bit (0 or 1)");
    if (valid == 1) {
        uint64_t max_storage = 0;
        long mrc = RegGetQword(hKey, "MaxStorageSize", &max_storage);
        TEST_ASSERT(mrc == ERROR_SUCCESS && max_storage > 0,
                    "VarsValid=1 implies MaxStorageSize > 0");
    } else {
        /* VarsValid=0: size keys MUST be absent (no truthy 0 sentinel). */
        uint64_t probe = 0;
        long mrc = RegGetQword(hKey, "MaxStorageSize", &probe);
        TEST_ASSERT(mrc != ERROR_SUCCESS,
                    "VarsValid=0 implies MaxStorageSize key is absent");
    }
    RegCloseKey(hKey);
}

/* SystemFirmwareTableInformation enumerate of the ACPI provider should
 * return STATUS_SUCCESS with a non-zero list (every UEFI system has
 * at least one ACPI table -- typically FACP+APIC+HPET). */
static void test_nt_query_system_information_acpi_enum(void)
{
    /* FW_PROVIDER_ACPI = 0x49504341 ('ACPI' little-endian) */
    /* SystemFirmwareTableInformation = 76 */
    struct {
        uint32_t provider_signature;
        uint32_t action;
        uint32_t table_id;
        uint32_t table_buffer_length;
        uint32_t buf[64];
    } req;
    uint32_t i;
    for (i = 0; i < sizeof(req) / sizeof(uint32_t); i++)
        ((uint32_t *)&req)[i] = 0;
    req.provider_signature = 0x49504341u; /* 'ACPI' */
    req.action = 0;                       /* enumerate */
    req.table_buffer_length = sizeof(req.buf);

    uint32_t return_length = 0;
    NTSTATUS s = ssdt_dispatch(SSDT_NtQuerySystemInformation,
                               76,                 /* info class */
                               (uint64_t)(uintptr_t)&req,
                               sizeof(req),
                               (uint64_t)(uintptr_t)&return_length,
                               0, 0);
    /* On a system with no ACPI tables (extremely rare) the call
     * returns STATUS_NOT_FOUND; on a normal UEFI boot it returns
     * STATUS_SUCCESS with a non-zero TableBufferLength. Accept either
     * but reject any other status. */
    TEST_ASSERT(s == STATUS_SUCCESS || s == STATUS_NOT_FOUND,
                "SystemFirmwareTableInformation+ACPI+enumerate returns SUCCESS or NOT_FOUND");
    if (s == STATUS_SUCCESS) {
        TEST_ASSERT(req.table_buffer_length >= 4,
                    "ACPI enumerate returns at least one 4-byte signature");
    }
}

/* ---- MAT region inventory + RT property mismatch ---- */

static void test_mat_classify_guard(void)
{
    /* RP set: guard regardless of other bits. */
    TEST_ASSERT_EQ((int)mat_classify_attr(EFI_MEMORY_RP),
                   (int)MAT_CLASS_GUARD, "RP -> GUARD");
    TEST_ASSERT_EQ((int)mat_classify_attr(EFI_MEMORY_RP | EFI_MEMORY_RO),
                   (int)MAT_CLASS_GUARD, "RP+RO -> GUARD (RP wins)");
}

static void test_mat_classify_code(void)
{
    /* RO + executable (no XP) = code region. */
    TEST_ASSERT_EQ((int)mat_classify_attr(EFI_MEMORY_RO),
                   (int)MAT_CLASS_CODE, "RO -> CODE");
}

static void test_mat_classify_data(void)
{
    /* Writable + non-executable (XP) = data region. */
    TEST_ASSERT_EQ((int)mat_classify_attr(EFI_MEMORY_XP),
                   (int)MAT_CLASS_DATA, "XP -> DATA");
}

static void test_mat_classify_rodata(void)
{
    /* RO + XP = read-only constants. */
    TEST_ASSERT_EQ((int)mat_classify_attr(EFI_MEMORY_RO | EFI_MEMORY_XP),
                   (int)MAT_CLASS_RODATA, "RO+XP -> RODATA");
}

static void test_mat_classify_wx_violation(void)
{
    /* Writable AND executable (no RO, no XP) = W^X violation. */
    TEST_ASSERT_EQ((int)mat_classify_attr(0),
                   (int)MAT_CLASS_WX_VIOLATION, "0 attr -> WX_VIOLATION");
}

static void test_mat_get_entry_null_guard(void)
{
    TEST_ASSERT_EQ(mat_get_entry(0, 0), 0, "NULL out -> 0");
}

static void test_mat_get_entry_range_guard(void)
{
    mat_entry_t e;
    /* MAT_MAX_ENTRIES + 1000 is guaranteed out of range whether the
     * runtime cache is empty or full. */
    TEST_ASSERT_EQ(mat_get_entry(MAT_MAX_ENTRIES + 1000, &e), 0,
                   "huge idx -> 0");
}

static void test_mat_count_consistent(void)
{
    /* Whatever count is, it must not exceed the cache cap. */
    uint32_t n = mat_get_count();
    TEST_ASSERT(n <= MAT_MAX_ENTRIES, "mat_get_count <= MAT_MAX_ENTRIES");
}

static void test_rt_property_mismatches_nonneg(void)
{
    int n = uefi_rt_property_mismatches();
    TEST_ASSERT(n >= 0, "uefi_rt_property_mismatches returns nonnegative");
    /* On QEMU OVMF the mismatch count is typically 0; on weird firmware
     * it may be non-zero. Either way the value must be sane. */
    TEST_ASSERT(n <= 14, "mismatches bounded by service count");
}

static void test_rt_supported_implies_pointer_callable(void)
{
    /* Invariant: every bit still set in s_supported after
     * uefi_runtime_init() must correspond to a non-NULL function
     * pointer. The mismatch checker clears bits whose pointer is NULL,
     * so wrappers gating on s_supported cannot null-deref.
     *
     * We don't have direct access to s_rt, but we exercise the
     * critical wrapper surface: if the mismatch fix is in place AND
     * a service bit is set, the wrapper must not return UEFI_NOT_FOUND
     * specifically because of NULL. Smoke-check: rt_property_mismatches
     * is 0 on a healthy firmware (OVMF). On firmware with mismatches,
     * the bits would have been cleared, so the residual set bits are
     * always callable. The strongest test we can run from here is
     * range-bounded counter sanity already covered above. */
    uint32_t supported = uefi_rt_supported();
    int mismatches = uefi_rt_property_mismatches();
    /* If RT properties table absent, supported defaults to 0xFFFFFFFF
     * and no mismatches are computed (s_rt may be NULL on degraded). */
    if (uefi_rt_available()) {
        TEST_ASSERT(supported != 0,
                    "RT available => at least one service bit set");
    }
    (void)mismatches;
}

/* ===== ESRT decoder + capsule-policy primitive tests ===== */

static int strs_eq(const char *a, const char *b)
{
    while (*a && *b) { if (*a != *b) return 0; a++; b++; }
    return *a == 0 && *b == 0;
}

static void test_esrt_decode_status_known(void)
{
    /* Spot-check both ends + middle of the UEFI 2.10 Table 23-3 range
     * so a future drift in any one mnemonic surfaces as a single
     * named failure rather than a generic regression. */
    TEST_ASSERT(strs_eq(esrt_decode_status(ESRT_STATUS_SUCCESS), "SUCCESS"),
        "ESRT_STATUS_SUCCESS decodes to \"SUCCESS\"");
    TEST_ASSERT(strs_eq(esrt_decode_status(ESRT_STATUS_ERROR_INSUFFICIENT_RESOURCES),
                        "ERROR_INSUFFICIENT_RESOURCES"),
        "INSUFFICIENT_RESOURCES decoded mnemonic");
    TEST_ASSERT(strs_eq(esrt_decode_status(ESRT_STATUS_ERROR_AUTH_ERROR),
                        "ERROR_AUTH_ERROR"),
        "AUTH_ERROR decoded mnemonic");
    TEST_ASSERT(strs_eq(esrt_decode_status(ESRT_STATUS_ERROR_PWR_EVT_BATT),
                        "ERROR_PWR_EVT_BATT"),
        "ERROR_PWR_EVT_BATT decoded mnemonic (UEFI 2.7+)");
    TEST_ASSERT(strs_eq(esrt_decode_status(ESRT_STATUS_ERROR_UNSATISFIED_DEPENDENCIES),
                        "ERROR_UNSATISFIED_DEPENDENCIES"),
        "ERROR_UNSATISFIED_DEPENDENCIES decoded mnemonic (UEFI 2.7+)");
}

static void test_esrt_decode_status_reserved(void)
{
    /* Future spec values fall through to "Reserved" so operator UX
     * cannot silently lie about an unknown status code.  Boundary
     * is 0x08 (UNSATISFIED_DEPENDENCIES, the highest valid mnemonic
     * in UEFI 2.10); 0x09+ is "Reserved". */
    TEST_ASSERT(strs_eq(esrt_decode_status(0xFFFFFFFF), "Reserved"),
        "out-of-range status decodes to \"Reserved\"");
    TEST_ASSERT(strs_eq(esrt_decode_status(9), "Reserved"),
        "9 (one past UNSATISFIED_DEPENDENCIES) decodes to \"Reserved\"");
}

static void test_esrt_decode_type_table(void)
{
    TEST_ASSERT(strs_eq(esrt_decode_type(ESRT_FW_TYPE_SYSTEM), "System"),
        "type SYSTEM decoded");
    TEST_ASSERT(strs_eq(esrt_decode_type(ESRT_FW_TYPE_DEVICE), "Device"),
        "type DEVICE decoded");
    TEST_ASSERT(strs_eq(esrt_decode_type(ESRT_FW_TYPE_UEFI_DRIVER), "Driver"),
        "type DRIVER decoded");
    TEST_ASSERT(strs_eq(esrt_decode_type(ESRT_FW_TYPE_UNKNOWN), "Unknown"),
        "type UNKNOWN decoded");
    TEST_ASSERT(strs_eq(esrt_decode_type(99), "Unknown"),
        "out-of-range type falls back to \"Unknown\"");
}

static void test_esrt_capsule_helpers_oor_idx_returns_zero(void)
{
    /* On QEMU OVMF without ESRT firmware, esrt_count() == 0, so any
     * idx is out-of-range.  Both helpers must return 0 cleanly --
     * never read past the cache or crash on an empty inventory. */
    TEST_ASSERT_EQ(esrt_rollback_floor_ok(0), 0,
        "rollback_floor_ok(0) returns 0 when inventory empty");
    TEST_ASSERT_EQ(esrt_rollback_floor_ok(99), 0,
        "rollback_floor_ok(99) returns 0 on OOR idx");
    TEST_ASSERT_EQ(esrt_capsule_persists_across_reset(0), 0,
        "persists_across_reset(0) returns 0 when inventory empty");
    TEST_ASSERT_EQ(esrt_capsule_persists_across_reset(99), 0,
        "persists_across_reset(99) returns 0 on OOR idx");
}

/* persist_across_reset checks bit 0x00010000 (UEFI 2.10 section 8.5.3).
 * Verifying the literal here would be tautological -- the compiler
 * already enforces what is in the #define -- so coverage of that bit
 * lives in the live capsule-policy consumer (TODO-27 advanced UEFI
 * work) where a real ESRT entry's capsule_flags drives the helper. */

/* ---- UKI cmdline media_role parser (artifact-format media-role
 * cross-format contract; UKI cmdline takes precedence over disk
 * /IPOS/role.txt in media_role_detect_and_record). */

static void test_media_role_uki_cmdline(void)
{
    /* Each canonical role at offset 0. */
    const unsigned char b1[] = "media_role=normal";
    TEST_ASSERT_EQ((uint64_t)uki_cmdline_extract_media_role(b1, sizeof(b1) - 1),
                   (uint64_t)BOOT_MEDIA_ROLE_NORMAL,
                   "media_role=normal -> NORMAL");
    const unsigned char b2[] = "media_role=installer";
    TEST_ASSERT_EQ((uint64_t)uki_cmdline_extract_media_role(b2, sizeof(b2) - 1),
                   (uint64_t)BOOT_MEDIA_ROLE_INSTALLER,
                   "media_role=installer -> INSTALLER");
    const unsigned char b3[] = "media_role=live";
    TEST_ASSERT_EQ((uint64_t)uki_cmdline_extract_media_role(b3, sizeof(b3) - 1),
                   (uint64_t)BOOT_MEDIA_ROLE_LIVE,
                   "media_role=live -> LIVE");
    const unsigned char b4[] = "media_role=recovery";
    TEST_ASSERT_EQ((uint64_t)uki_cmdline_extract_media_role(b4, sizeof(b4) - 1),
                   (uint64_t)BOOT_MEDIA_ROLE_RECOVERY,
                   "media_role=recovery -> RECOVERY");
    const unsigned char b5[] = "media_role=manufacturing";
    TEST_ASSERT_EQ((uint64_t)uki_cmdline_extract_media_role(b5, sizeof(b5) - 1),
                   (uint64_t)BOOT_MEDIA_ROLE_MANUFACTURING,
                   "media_role=manufacturing -> MANUFACTURING");
    const unsigned char b6[] = "media_role=diagnostics";
    TEST_ASSERT_EQ((uint64_t)uki_cmdline_extract_media_role(b6, sizeof(b6) - 1),
                   (uint64_t)BOOT_MEDIA_ROLE_DIAGNOSTICS,
                   "media_role=diagnostics -> DIAGNOSTICS");

    /* Whitespace-bounded recognition: token after space, tab, newline. */
    const unsigned char b7[] = "console=ttyS0 media_role=recovery quiet";
    TEST_ASSERT_EQ((uint64_t)uki_cmdline_extract_media_role(b7, sizeof(b7) - 1),
                   (uint64_t)BOOT_MEDIA_ROLE_RECOVERY,
                   "media_role= recognized after space");
    const unsigned char b8[] = "k=v\tmedia_role=installer\n";
    TEST_ASSERT_EQ((uint64_t)uki_cmdline_extract_media_role(b8, sizeof(b8) - 1),
                   (uint64_t)BOOT_MEDIA_ROLE_INSTALLER,
                   "media_role= recognized after tab; trailing newline trimmed");

    /* Case-insensitive value match. */
    const unsigned char b9[] = "media_role=RECOVERY";
    TEST_ASSERT_EQ((uint64_t)uki_cmdline_extract_media_role(b9, sizeof(b9) - 1),
                   (uint64_t)BOOT_MEDIA_ROLE_RECOVERY,
                   "media_role=RECOVERY upper-case accepted");
    const unsigned char b10[] = "media_role=ReCoVeRy";
    TEST_ASSERT_EQ((uint64_t)uki_cmdline_extract_media_role(b10, sizeof(b10) - 1),
                   (uint64_t)BOOT_MEDIA_ROLE_RECOVERY,
                   "media_role=ReCoVeRy mixed-case accepted");
}

static void test_media_role_uki_cmdline_rejections(void)
{
    /* NULL / empty buffer. */
    TEST_ASSERT_EQ((uint64_t)uki_cmdline_extract_media_role((const unsigned char *)0, 0),
                   (uint64_t)BOOT_MEDIA_ROLE_UNSET,
                   "NULL/0 -> UNSET");

    /* Substring at non-token-start position must NOT match (no
     * leading whitespace before "media_role="). */
    const unsigned char b1[] = "noprefixmedia_role=recovery";
    TEST_ASSERT_EQ((uint64_t)uki_cmdline_extract_media_role(b1, sizeof(b1) - 1),
                   (uint64_t)BOOT_MEDIA_ROLE_UNSET,
                   "non-token-start substring rejected");

    /* Unrecognized name -> UNSET (not NORMAL fallback; caller
     * decides fallback policy). */
    const unsigned char b2[] = "media_role=hostile";
    TEST_ASSERT_EQ((uint64_t)uki_cmdline_extract_media_role(b2, sizeof(b2) - 1),
                   (uint64_t)BOOT_MEDIA_ROLE_UNSET,
                   "unrecognized value -> UNSET");

    /* Empty value. */
    const unsigned char b3[] = "media_role=";
    TEST_ASSERT_EQ((uint64_t)uki_cmdline_extract_media_role(b3, sizeof(b3) - 1),
                   (uint64_t)BOOT_MEDIA_ROLE_UNSET,
                   "empty value -> UNSET");

    /* Oversized value (>14 bytes) -> UNSET. */
    const unsigned char b4[] = "media_role=verylongstring";
    TEST_ASSERT_EQ((uint64_t)uki_cmdline_extract_media_role(b4, sizeof(b4) - 1),
                   (uint64_t)BOOT_MEDIA_ROLE_UNSET,
                   "oversized value -> UNSET");

    /* Explicit `media_role=unset` is rejected: UNSET is the
     * producer-must-overwrite sentinel, never a legal payload. */
    const unsigned char b5[] = "media_role=unset";
    TEST_ASSERT_EQ((uint64_t)uki_cmdline_extract_media_role(b5, sizeof(b5) - 1),
                   (uint64_t)BOOT_MEDIA_ROLE_UNSET,
                   "explicit 'unset' value -> UNSET (producer-sentinel guard)");

    /* Token appears mid-line, take the FIRST occurrence. */
    const unsigned char b6[] = "media_role=installer media_role=recovery";
    TEST_ASSERT_EQ((uint64_t)uki_cmdline_extract_media_role(b6, sizeof(b6) - 1),
                   (uint64_t)BOOT_MEDIA_ROLE_INSTALLER,
                   "first media_role= occurrence wins");
}

/* Registration */


/* ---- Loader self-measurement primitives (measured-boot attribution) ----
 * Both headers are compiled INTO BOOTX64.EFI, where nothing can test them: the
 * loader has no harness and firmware will not hand it a malformed device path
 * on demand. They are pure and header-only precisely so the assertions can live
 * here instead. */

/* The two copies must agree on their output size before a byte-wise comparison
 * between them means anything: iterating one length over the other's buffer
 * would either read past it or leave bytes unchecked. This file is the only
 * place both headers are visible, so it is the only place the pin can live. */
_Static_assert(SHA256B_DIGEST_LEN == SHA256_DIGEST_LEN,
    "loader and kernel SHA-256 digest lengths must match");
_Static_assert(SHA256B_BLOCK_LEN == SHA256_BLOCK_LEN,
    "loader and kernel SHA-256 block lengths must match");

/* The loader's SHA-256 is a second copy of the kernel's. A differential test is
 * what keeps them one algorithm; the KAT below is what stops both from being
 * wrong together. */
static void test_sha256_boot_matches_kernel(void)
{
    static const unsigned int lens[] = { 0u, 1u, 3u, 55u, 56u, 63u, 64u, 65u, 1000u };
    static unsigned char msg[1000];
    unsigned char boot_digest[SHA256B_DIGEST_LEN];
    uint8_t kern_digest[SHA256_DIGEST_LEN];
    unsigned int i, n, mismatches = 0;

    for (i = 0; i < 1000u; i++)
        msg[i] = (unsigned char)(i * 31u + 7u);

    for (n = 0; n < (unsigned int)(sizeof(lens) / sizeof(lens[0])); n++) {
        sha256b(msg, (unsigned long long)lens[n], boot_digest);
        sha256(msg, lens[n], kern_digest);
        for (i = 0; i < SHA256B_DIGEST_LEN; i++) {
            if (boot_digest[i] != (unsigned char)kern_digest[i])
                mismatches++;
        }
    }
    TEST_ASSERT_EQ((int)mismatches, 0,
        "loader sha256b matches kernel sha256 over 9 lengths incl. both padding branches");
}

/* Known-answer, not just agreement: two implementations can agree and both be
 * wrong. Runs the same two vectors the loader runs before it trusts itself. */
static void test_sha256_boot_selftest_vectors(void)
{
    TEST_ASSERT_EQ(sha256b_selftest(), 1,
                   "sha256b_selftest passes the FIPS 180-4 abc + 56-byte vectors");
}

/* The loader streams the file in 64 KiB chunks, so chunked and one-shot must be
 * identical or the digest depends on the read size rather than the file. */
static void test_sha256_boot_streaming_equals_oneshot(void)
{
    static const unsigned int chunks[] = { 1u, 63u, 64u, 65u, 127u };
    static unsigned char msg[600];
    unsigned char oneshot[SHA256B_DIGEST_LEN];
    unsigned char streamed[SHA256B_DIGEST_LEN];
    unsigned int i, c, mismatches = 0;

    for (i = 0; i < 600u; i++)
        msg[i] = (unsigned char)(i ^ 0x5Au);
    sha256b(msg, 600ull, oneshot);

    for (c = 0; c < (unsigned int)(sizeof(chunks) / sizeof(chunks[0])); c++) {
        struct sha256b_ctx ctx;
        unsigned int off = 0;

        sha256b_init(&ctx);
        while (off < 600u) {
            unsigned int take = chunks[c];
            if (off + take > 600u)
                take = 600u - off;
            sha256b_update(&ctx, &msg[off], (unsigned long long)take);
            off += take;
        }
        sha256b_final(&ctx, streamed);
        for (i = 0; i < SHA256B_DIGEST_LEN; i++) {
            if (streamed[i] != oneshot[i])
                mismatches++;
        }
    }
    TEST_ASSERT_EQ((int)mismatches, 0,
        "sha256b chunked updates (1/63/64/65/127 B) equal the one-shot digest");
}

/* --- device-path FILEPATH parser fixtures --- */

/* Append one device-path node. `text` is ASCII widened to CHAR16; pass NULL for
 * a payload-free node. Returns the new offset. */
static unsigned int dpfix_node(unsigned char *buf, unsigned int off,
                               unsigned char type, unsigned char subtype,
                               const char *text, int with_nul)
{
    unsigned int chars = 0;
    unsigned int len;
    unsigned int i;

    if (text) {
        while (text[chars])
            chars++;
        if (with_nul)
            chars++;
    }
    len = 4u + chars * 2u;
    buf[off + 0u] = type;
    buf[off + 1u] = subtype;
    buf[off + 2u] = (unsigned char)(len & 0xFFu);
    buf[off + 3u] = (unsigned char)((len >> 8) & 0xFFu);
    for (i = 0; i < chars; i++) {
        unsigned short ch = (unsigned short)(unsigned char)text[i];
        buf[off + 4u + i * 2u] = (unsigned char)(ch & 0xFFu);
        buf[off + 5u + i * 2u] = (unsigned char)((ch >> 8) & 0xFFu);
    }
    return off + len;
}

/* Compare a CHAR16 result against ASCII. */
static int dpfix_equals(const unsigned short *got, const char *want)
{
    unsigned int i = 0;

    while (want[i]) {
        if (got[i] != (unsigned short)(unsigned char)want[i])
            return 0;
        i++;
    }
    return got[i] == 0;
}

/* The binary classifier gives each boot transport the type the text
 * classifier gives it, so a skipped DevicePathToText loses no class. */
/* The MBR signature text: eight hex digits from the little-endian bytes, and
 * empty when the signature is zero (style known from PartitionInfo only). */
static void test_boot_mbr_signature_str(void)
{
    static const uint8_t sig[4] = { 0x78, 0x56, 0x34, 0x12 };
    static const uint8_t none[4] = { 0, 0, 0, 0 };
    char out[9];

    boot_mbr_signature_str(sig, out);
    TEST_ASSERT_EQ(__builtin_memcmp(out, "12345678", 9), 0, "an MBR signature reads as eight hex digits");
    boot_mbr_signature_str(none, out);
    TEST_ASSERT_EQ(out[0], '\0', "a zero MBR signature is published as unknown (empty)");
}

static void test_dpfp_msg_device_type(void)
{
    /* USB(6) MAC(37) IPv4(27) END: the deepest complete node, network, wins. */
    static const unsigned char usb_net[6 + 37 + 27 + 4] = {
        0x03, 0x05, 6, 0, 0, 0,
        0x03, 0x0B, 37, 0, [6 + 36] = 0,
        [43] = 0x03, [44] = 0x0C, [45] = 27, [46] = 0,
        [70] = 0x7F, [71] = 0xFF, [72] = 4, [73] = 0,
    };
    /* USB(6) END: removable USB storage. */
    static const unsigned char usb_only[6 + 4] = { 0x03, 0x05, 6, 0, 0, 0, 0x7F, 0xFF, 4, 0 };
    /* USB(6), then a 20-byte IPv4 node (between the two layouts), END. */
    static const unsigned char usb_bad_ip[6 + 20 + 4] = {
        0x03, 0x05, 6, 0, 0, 0,
        0x03, 0x0C, 20, 0, [26] = 0x7F, [27] = 0xFF, [28] = 4, [29] = 0,
    };
    /* A header-only NVMe node, then SATA(10), END: SATA is the class. */
    static const unsigned char bad_nvme_sata[4 + 10 + 4] = {
        0x03, 0x17, 4, 0,
        0x03, 0x12, 10, 0, 0, 0, 0, 0, 0, 0,
        0x7F, 0xFF, 4, 0,
    };

    TEST_ASSERT_EQ(dpfp_msg_device_type(0x12u, 10u), 1u, "SATA node -> type 1");
    TEST_ASSERT_EQ(dpfp_msg_device_type(0x17u, 16u), 2u, "NVMe node -> type 2");
    TEST_ASSERT_EQ(dpfp_msg_device_type(0x05u, 6u), 3u, "USB node -> type 3");
    TEST_ASSERT_EQ(dpfp_msg_device_type(0x0Bu, 37u), 4u, "MAC node -> network");
    TEST_ASSERT_EQ(dpfp_msg_device_type(0x0Cu, 19u), 4u, "pre-2.4 IPv4 node -> network");
    TEST_ASSERT_EQ(dpfp_msg_device_type(0x0Cu, 27u), 4u, "IPv4 node -> network");
    TEST_ASSERT_EQ(dpfp_msg_device_type(0x0Cu, 20u), 0u, "an IPv4 length between layouts sets none");
    TEST_ASSERT_EQ(dpfp_msg_device_type(0x0Cu, 26u), 0u, "a 26-byte IPv4 node sets none");
    TEST_ASSERT_EQ(dpfp_msg_device_type(0x0Du, 43u), 4u, "pre-2.4 IPv6 node -> network");
    TEST_ASSERT_EQ(dpfp_msg_device_type(0x0Du, 60u), 4u, "IPv6 node -> network");
    TEST_ASSERT_EQ(dpfp_msg_device_type(0x0Du, 44u), 0u, "an IPv6 length between layouts sets none");
    TEST_ASSERT_EQ(dpfp_msg_device_type(0x18u, 4u), 4u, "URI node -> network");
    TEST_ASSERT_EQ(dpfp_msg_device_type(0x1Au, 5u), 5u, "SD node -> type 5");
    TEST_ASSERT_EQ(dpfp_msg_device_type(0x1Du, 5u), 6u, "eMMC node -> type 6");
    TEST_ASSERT_EQ(dpfp_msg_device_type(0x0Bu, 36u), 0u, "a short MAC node sets none");
    TEST_ASSERT_EQ(dpfp_msg_device_type(0x17u, 4u), 0u, "a header-only NVMe node sets no class");
    TEST_ASSERT_EQ(dpfp_msg_device_type(0x05u, 4u), 0u, "a header-only USB node sets no class");
    TEST_ASSERT_EQ(dpfp_msg_device_type(0x12u, 9u), 0u, "a short SATA node sets no class");

    TEST_ASSERT_EQ(dpfp_path_device_type(usb_net, sizeof(usb_net)), 4u,
                   "USB, MAC, IPv4: a network boot, not removable USB storage");
    TEST_ASSERT_EQ(dpfp_path_device_type(usb_only, sizeof(usb_only)), 3u, "USB alone: USB");
    TEST_ASSERT_EQ(dpfp_path_device_type(usb_bad_ip, sizeof(usb_bad_ip)), 3u,
                   "a partial IPv4 node after USB leaves USB");
    TEST_ASSERT_EQ(dpfp_path_device_type(bad_nvme_sata, sizeof(bad_nvme_sata)), 1u,
                   "a header-only NVMe node before SATA leaves SATA");
    TEST_ASSERT_EQ(dpfp_path_device_type(usb_net, 6u + 36u), 3u,
                   "a node past the measured size is not read");
    TEST_ASSERT_EQ(dpfp_path_device_type(usb_net, 0u), 0u, "an unmeasured path names no class");
}

static void test_dpfp_single_node_path(void)
{
    unsigned char buf[128];
    unsigned short out[64];
    unsigned int end;
    enum dpfp_status st;

    end = dpfix_node(buf, 0u, DPFP_TYPE_MEDIA, DPFP_SUBTYPE_FILEPATH,
                     "\\EFI\\BOOT\\BOOTX64.EFI", 1);
    end = dpfix_node(buf, end, DPFP_TYPE_END, DPFP_SUBTYPE_END_ENTIRE, (const char *)0, 0);

    st = dpfp_extract(buf, end, out, 64u);
    TEST_ASSERT(st == DPFP_OK && dpfix_equals(out, "\\EFI\\BOOT\\BOOTX64.EFI"),
                "dpfp_extract returns the ESP-relative path from a single FILEPATH node");
}

static void test_dpfp_accepts_missing_terminator(void)
{
    unsigned char buf[128];
    unsigned short out[64];
    unsigned int end;
    enum dpfp_status st;

    end = dpfix_node(buf, 0u, DPFP_TYPE_MEDIA, DPFP_SUBTYPE_FILEPATH,
                     "\\EFI\\BOOT\\BOOTX64.EFI", 0);
    end = dpfix_node(buf, end, DPFP_TYPE_END, DPFP_SUBTYPE_END_ENTIRE, (const char *)0, 0);

    st = dpfp_extract(buf, end, out, 64u);
    TEST_ASSERT(st == DPFP_OK && dpfix_equals(out, "\\EFI\\BOOT\\BOOTX64.EFI"),
                "dpfp_extract accepts a FILEPATH node whose string is not NUL terminated");
}

static void test_dpfp_joins_multiple_nodes(void)
{
    unsigned char buf[192];
    unsigned short out[64];
    unsigned int end;
    enum dpfp_status st;

    end = dpfix_node(buf, 0u, DPFP_TYPE_MEDIA, DPFP_SUBTYPE_FILEPATH, "\\EFI\\BOOT", 1);
    end = dpfix_node(buf, end, DPFP_TYPE_MEDIA, DPFP_SUBTYPE_FILEPATH, "BOOTX64.EFI", 1);
    end = dpfix_node(buf, end, DPFP_TYPE_END, DPFP_SUBTYPE_END_ENTIRE, (const char *)0, 0);

    st = dpfp_extract(buf, end, out, 64u);
    TEST_ASSERT(st == DPFP_OK && dpfix_equals(out, "\\EFI\\BOOT\\BOOTX64.EFI"),
                "dpfp_extract joins two FILEPATH nodes with exactly one separator");
}

/* All four separator combinations at a node boundary. UEFI 2.10 spec 10.3.5.4
 * concatenation must collapse a doubled separator: an empty path component is a
 * different path, and Open would fail on a device path that was valid. */
static void test_dpfp_separator_combinations(void)
{
    unsigned char buf[192];
    unsigned short out[64];
    unsigned int end;
    int ok = 0;

    /* neither side carries a separator -> one is inserted */
    end = dpfix_node(buf, 0u, DPFP_TYPE_MEDIA, DPFP_SUBTYPE_FILEPATH, "EFI", 1);
    end = dpfix_node(buf, end, DPFP_TYPE_MEDIA, DPFP_SUBTYPE_FILEPATH, "BOOT", 1);
    end = dpfix_node(buf, end, DPFP_TYPE_END, DPFP_SUBTYPE_END_ENTIRE, (const char *)0, 0);
    if (dpfp_extract(buf, end, out, 64u) == DPFP_OK && dpfix_equals(out, "EFI\\BOOT"))
        ok++;

    /* trailing separator only -> copied as-is */
    end = dpfix_node(buf, 0u, DPFP_TYPE_MEDIA, DPFP_SUBTYPE_FILEPATH, "EFI\\", 1);
    end = dpfix_node(buf, end, DPFP_TYPE_MEDIA, DPFP_SUBTYPE_FILEPATH, "BOOT", 1);
    end = dpfix_node(buf, end, DPFP_TYPE_END, DPFP_SUBTYPE_END_ENTIRE, (const char *)0, 0);
    if (dpfp_extract(buf, end, out, 64u) == DPFP_OK && dpfix_equals(out, "EFI\\BOOT"))
        ok++;

    /* leading separator only -> copied as-is */
    end = dpfix_node(buf, 0u, DPFP_TYPE_MEDIA, DPFP_SUBTYPE_FILEPATH, "EFI", 1);
    end = dpfix_node(buf, end, DPFP_TYPE_MEDIA, DPFP_SUBTYPE_FILEPATH, "\\BOOT", 1);
    end = dpfix_node(buf, end, DPFP_TYPE_END, DPFP_SUBTYPE_END_ENTIRE, (const char *)0, 0);
    if (dpfp_extract(buf, end, out, 64u) == DPFP_OK && dpfix_equals(out, "EFI\\BOOT"))
        ok++;

    /* BOTH sides carry one -> collapsed to a single separator */
    end = dpfix_node(buf, 0u, DPFP_TYPE_MEDIA, DPFP_SUBTYPE_FILEPATH, "EFI\\", 1);
    end = dpfix_node(buf, end, DPFP_TYPE_MEDIA, DPFP_SUBTYPE_FILEPATH, "\\BOOT", 1);
    end = dpfix_node(buf, end, DPFP_TYPE_END, DPFP_SUBTYPE_END_ENTIRE, (const char *)0, 0);
    if (dpfp_extract(buf, end, out, 64u) == DPFP_OK && dpfix_equals(out, "EFI\\BOOT"))
        ok++;

    TEST_ASSERT_EQ(ok, 4,
        "dpfp_extract yields EFI\\BOOT for all four node-boundary separator combinations");
}

static void test_dpfp_rejects_embedded_nul(void)
{
    unsigned char buf[128];
    unsigned short out[64];
    unsigned int end;
    enum dpfp_status st;

    end = dpfix_node(buf, 0u, DPFP_TYPE_MEDIA, DPFP_SUBTYPE_FILEPATH, "\\EFI\\X", 1);
    /* Widen the node by two characters behind the NUL the helper just wrote. */
    buf[2] = (unsigned char)((4u + 8u * 2u) & 0xFFu);
    buf[3] = 0u;
    buf[4u + 7u * 2u + 0u] = 'Y'; buf[4u + 7u * 2u + 1u] = 0u;
    end += 2u;
    end = dpfix_node(buf, end, DPFP_TYPE_END, DPFP_SUBTYPE_END_ENTIRE, (const char *)0, 0);

    st = dpfp_extract(buf, end, out, 64u);
    TEST_ASSERT(st == DPFP_EMBEDDED_NUL && out[0] == 0,
                "dpfp_extract refuses a NUL with characters behind it and empties the output");
}

static void test_dpfp_rejects_malformed_lengths(void)
{
    unsigned char buf[64];
    unsigned short out[32];
    int refusals = 0;

    /* length < 4 */
    buf[0] = DPFP_TYPE_MEDIA; buf[1] = DPFP_SUBTYPE_FILEPATH; buf[2] = 3u; buf[3] = 0u;
    if (dpfp_extract(buf, 8u, out, 32u) == DPFP_BAD_NODE && out[0] == 0)
        refusals++;

    /* length runs past the measured object */
    buf[2] = 64u; buf[3] = 0u;
    if (dpfp_extract(buf, 8u, out, 32u) == DPFP_BAD_NODE)
        refusals++;

    /* odd payload: a CHAR16 string cannot have an odd byte count */
    buf[2] = 7u; buf[3] = 0u;
    if (dpfp_extract(buf, 8u, out, 32u) == DPFP_BAD_NODE)
        refusals++;

    TEST_ASSERT_EQ(refusals, 3,
        "dpfp_extract refuses length < 4, a node past the measure, and an odd payload");
}

static void test_dpfp_rejects_ambiguous_shapes(void)
{
    unsigned char buf[128];
    unsigned short out[64];
    unsigned int end;
    int refusals = 0;

    /* END_INSTANCE: which instance carries the file is undefined */
    end = dpfix_node(buf, 0u, DPFP_TYPE_MEDIA, DPFP_SUBTYPE_FILEPATH, "\\A", 1);
    end = dpfix_node(buf, end, DPFP_TYPE_END, DPFP_SUBTYPE_END_INSTANCE, (const char *)0, 0);
    if (dpfp_extract(buf, end, out, 64u) == DPFP_MULTI_INSTANCE && out[0] == 0)
        refusals++;

    /* A messaging URI node: an HTTP-booted loader is not a file on a volume */
    end = dpfix_node(buf, 0u, 0x03u, 0x18u, "http://boot/x.efi", 1);
    end = dpfix_node(buf, end, DPFP_TYPE_END, DPFP_SUBTYPE_END_ENTIRE, (const char *)0, 0);
    if (dpfp_extract(buf, end, out, 64u) == DPFP_UNSUPPORTED)
        refusals++;

    /* No END node at all */
    end = dpfix_node(buf, 0u, DPFP_TYPE_MEDIA, DPFP_SUBTYPE_FILEPATH, "\\A", 1);
    if (dpfp_extract(buf, end, out, 64u) == DPFP_NO_END)
        refusals++;

    /* Well formed, but carries no path */
    end = dpfix_node(buf, 0u, DPFP_TYPE_END, DPFP_SUBTYPE_END_ENTIRE, (const char *)0, 0);
    if (dpfp_extract(buf, end, out, 64u) == DPFP_NONE)
        refusals++;

    TEST_ASSERT_EQ(refusals, 4,
        "dpfp_extract refuses END_INSTANCE, a non-FILEPATH node, a missing END and an empty path");
}

static void test_dpfp_bounds_output_buffer(void)
{
    unsigned char buf[128];
    unsigned short small[4];
    unsigned short exact[7];
    unsigned int end;
    enum dpfp_status over, fits;

    end = dpfix_node(buf, 0u, DPFP_TYPE_MEDIA, DPFP_SUBTYPE_FILEPATH, "\\ABCDE", 1);
    end = dpfix_node(buf, end, DPFP_TYPE_END, DPFP_SUBTYPE_END_ENTIRE, (const char *)0, 0);

    over = dpfp_extract(buf, end, small, 4u);
    /* Control: 6 characters plus the terminator fit in exactly 7 units, so the
     * overflow refusal above is a bound rather than an off-by-one. */
    fits = dpfp_extract(buf, end, exact, 7u);

    TEST_ASSERT(over == DPFP_OVERFLOW && small[0] == 0
                && fits == DPFP_OK && dpfix_equals(exact, "\\ABCDE"),
                "dpfp_extract refuses an overlong path and accepts one that exactly fits");
}

static void test_dpfp_rejects_bad_arguments(void)
{
    unsigned char buf[8];
    unsigned short out[8];
    int refusals = 0;

    buf[0] = DPFP_TYPE_END; buf[1] = DPFP_SUBTYPE_END_ENTIRE; buf[2] = 4u; buf[3] = 0u;

    if (dpfp_extract((const void *)0, 4u, out, 8u) == DPFP_BADARG)
        refusals++;
    if (dpfp_extract(buf, 4u, (unsigned short *)0, 8u) == DPFP_BADARG)
        refusals++;
    if (dpfp_extract(buf, 4u, out, 0u) == DPFP_BADARG)
        refusals++;
    if (dpfp_extract(buf, 3u, out, 8u) == DPFP_SHORT && out[0] == 0)
        refusals++;

    TEST_ASSERT_EQ(refusals, 4,
        "dpfp_extract refuses NULL path, NULL output, zero capacity and a sub-header measure");
}


/* ---- Boot Loader Interface readback (loader_vars_readback.c) ---- */

#define LRB_VOL (EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS)

static void test_loader_readback_selected_classify(void)
{
    static const uint16_t alt[] = u"smoke-alt";
    static const uint16_t no_nul[] = { 's', 'm', 'o' };
    static const uint16_t inner_nul[] = { 's', 0, 'o', 0 };
    static const uint16_t wide[] = { 's', 0x0100u, 0 };
    unsigned int ok = 0;

    ok += loader_readback_classify_selected(STATUS_NOT_FOUND, 0, 0, 0, "") == LOADER_READBACK_MATCH;
    ok += loader_readback_classify_selected(STATUS_NOT_FOUND, 0, 0, 0, "smoke-alt")
          == LOADER_READBACK_MISSING;
    ok += loader_readback_classify_selected(STATUS_SUCCESS, LRB_VOL, alt, sizeof(alt), "")
          == LOADER_READBACK_UNEXPECTED;
    ok += loader_readback_classify_selected(STATUS_SUCCESS, LRB_VOL, alt, sizeof(alt), "smoke-alt")
          == LOADER_READBACK_MATCH;
    ok += loader_readback_classify_selected(STATUS_SUCCESS, LRB_VOL | EFI_VARIABLE_NON_VOLATILE,
                                            alt, sizeof(alt), "smoke-alt") == LOADER_READBACK_BAD_ATTRS;
    ok += loader_readback_classify_selected(STATUS_SUCCESS, LRB_VOL, alt, sizeof(alt), "smoke")
          == LOADER_READBACK_MISMATCH;
    ok += loader_readback_classify_selected(STATUS_SUCCESS, LRB_VOL, alt, sizeof(alt), "smoke-alt2")
          == LOADER_READBACK_MISMATCH;
    ok += loader_readback_classify_selected(STATUS_SUCCESS, LRB_VOL, no_nul, sizeof(no_nul), "smo")
          == LOADER_READBACK_MISMATCH;
    ok += loader_readback_classify_selected(STATUS_SUCCESS, LRB_VOL, inner_nul, sizeof(inner_nul), "s")
          == LOADER_READBACK_MISMATCH;
    ok += loader_readback_classify_selected(STATUS_SUCCESS, LRB_VOL, alt, sizeof(alt) - 1u, "smoke-alt")
          == LOADER_READBACK_MISMATCH;
    ok += loader_readback_classify_selected(STATUS_SUCCESS, LRB_VOL, wide, sizeof(wide), "s\x01")
          == LOADER_READBACK_MISMATCH;
    ok += loader_readback_classify_selected(STATUS_BUFFER_TOO_SMALL, 0, 0, 0, "smoke-alt")
          == LOADER_READBACK_UNREADABLE;
    TEST_ASSERT_EQ(ok, 12u,
        "LoaderEntrySelected: equal or absent-as-expected matches; any other shape, attribute or error does not");
}

static void test_loader_readback_info_classify(void)
{
    static const uint16_t info[] = u"Impossible OS bootloader 1.0";
    static const uint16_t empty[] = { 0 };
    unsigned int ok = 0;

    ok += loader_readback_classify_info(STATUS_SUCCESS, LRB_VOL, info, sizeof(info)) == LOADER_READBACK_MATCH;
    ok += loader_readback_classify_info(STATUS_NOT_FOUND, 0, 0, 0) == LOADER_READBACK_MISSING;
    ok += loader_readback_classify_info(STATUS_SUCCESS, LRB_VOL, empty, sizeof(empty)) == LOADER_READBACK_MISMATCH;
    ok += loader_readback_classify_info(STATUS_SUCCESS, UEFI_VAR_NV_BOOT_RUNTIME, info, sizeof(info))
          == LOADER_READBACK_BAD_ATTRS;
    ok += loader_readback_classify_info(STATUS_ACCESS_DENIED, 0, 0, 0) == LOADER_READBACK_UNREADABLE;
    TEST_ASSERT_EQ(ok, 5u, "LoaderInfo must be a non-empty volatile string");
}

/* Firmware reporting success with more data than our buffer holds must not
 * reach a caller as success: it would read past the buffer. */
static void test_uefi_var_get_inflated_size(void)
{
    unsigned int ok = 0;
    ok += uefi_var_get_checked_status(UEFI_SUCCESS, 256u, 258u) == UEFI_BUFFER_TOO_SMALL;
    ok += uefi_var_get_checked_status(UEFI_SUCCESS, 256u, 256u) == UEFI_SUCCESS;
    ok += uefi_var_get_checked_status(UEFI_SUCCESS, 256u, 0u) == UEFI_SUCCESS;
    ok += uefi_var_get_checked_status(UEFI_NOT_FOUND, 256u, 9999u) == UEFI_NOT_FOUND;
    ok += uefi_var_get_checked_status(UEFI_BUFFER_TOO_SMALL, 256u, 300u) == UEFI_BUFFER_TOO_SMALL;
    TEST_ASSERT_EQ(ok, 5u,
        "success with an inflated size is BUFFER_TOO_SMALL; a size that fits and other statuses pass through");
}

/* The live check on this boot: the firmware still holds what the loader
 * published, and it agrees with boot_info. Read-only firmware query. */
static void test_loader_readback_live(void)
{
    TEST_ASSERT_EQ(loader_vars_readback(), 0u,
        "LoaderInfo and LoaderEntrySelected read back as boot_info records them");
}


/* The enforcing predicate admits exactly one state, a readable User or
 * Deployed Mode with a PK, and every single deviation from it refuses. */
static void test_uefi_secureboot_enforcing_eval(void)
{
    const struct uefi_sb_mode user = {
        .sb_valid = 1, .secure_boot = 1,
        .setup_status = UEFI_SB_BYTE_READ, .setup_raw = 0,
        .audit_status = UEFI_SB_BYTE_READ, .audit_raw = 0,
        .pk_present = 1,
    };
    struct uefi_sb_mode m;

    TEST_ASSERT_EQ(uefi_secureboot_enforcing_eval(&user), 1, "User Mode with PK enforces");
    TEST_ASSERT_EQ(uefi_secureboot_enforcing_eval((const struct uefi_sb_mode *)0), 0,
                   "no input refuses");

    m = user; m.sb_valid = 0;
    TEST_ASSERT_EQ(uefi_secureboot_enforcing_eval(&m), 0, "unreadable SecureBoot refuses");
    m = user; m.secure_boot = 0;
    TEST_ASSERT_EQ(uefi_secureboot_enforcing_eval(&m), 0, "SecureBoot off refuses");
    m = user; m.secure_boot = 2;
    TEST_ASSERT_EQ(uefi_secureboot_enforcing_eval(&m), 0, "an out-of-range SecureBoot refuses");
    m = user; m.setup_raw = 1;
    TEST_ASSERT_EQ(uefi_secureboot_enforcing_eval(&m), 0,
                   "Setup Mode refuses even when SecureBoot reads 1");
    m = user; m.setup_raw = 2;
    TEST_ASSERT_EQ(uefi_secureboot_enforcing_eval(&m), 0,
                   "a malformed SetupMode byte does not pass for User Mode");
    m = user; m.setup_status = UEFI_SB_BYTE_ERROR;
    TEST_ASSERT_EQ(uefi_secureboot_enforcing_eval(&m), 0,
                   "an unreadable SetupMode does not pass for User Mode");
    m = user; m.setup_status = UEFI_SB_BYTE_ABSENT;
    TEST_ASSERT_EQ(uefi_secureboot_enforcing_eval(&m), 0,
                   "an absent SetupMode does not pass for User Mode");
    m = user; m.audit_raw = 1;
    TEST_ASSERT_EQ(uefi_secureboot_enforcing_eval(&m), 0, "Audit Mode refuses");
    m = user; m.audit_raw = 2;
    TEST_ASSERT_EQ(uefi_secureboot_enforcing_eval(&m), 0, "a malformed AuditMode byte refuses");
    m = user; m.audit_status = UEFI_SB_BYTE_ERROR;
    TEST_ASSERT_EQ(uefi_secureboot_enforcing_eval(&m), 0, "an unreadable AuditMode refuses");
    m = user; m.audit_status = UEFI_SB_BYTE_ABSENT; m.audit_raw = 7;
    TEST_ASSERT_EQ(uefi_secureboot_enforcing_eval(&m), 1,
                   "an absent AuditMode (pre-2.5 firmware) is not Audit Mode");
    m = user; m.pk_present = 0;
    TEST_ASSERT_EQ(uefi_secureboot_enforcing_eval(&m), 0, "no Platform Key refuses");
}

/* Revalidation drift over the raw mode bytes: a byte that turns malformed or
 * disappears latches drift; a read that failed on either side does not. */
static void test_uefi_sb_mode_bytes_drifted(void)
{
    const struct uefi_sb_mode boot = {
        .setup_status = UEFI_SB_BYTE_READ, .setup_raw = 0,
        .audit_status = UEFI_SB_BYTE_READ, .audit_raw = 0,
    };
    struct uefi_sb_mode live;

    live = boot;
    TEST_ASSERT_EQ(uefi_sb_mode_bytes_drifted(&boot, &live), 0, "unchanged bytes do not drift");
    live = boot; live.setup_raw = 2;
    TEST_ASSERT_EQ(uefi_sb_mode_bytes_drifted(&boot, &live), 1, "SetupMode 0 -> 2 drifts");
    live = boot; live.setup_status = UEFI_SB_BYTE_ABSENT;
    TEST_ASSERT_EQ(uefi_sb_mode_bytes_drifted(&boot, &live), 1, "SetupMode read -> absent drifts");
    live = boot; live.audit_raw = 2;
    TEST_ASSERT_EQ(uefi_sb_mode_bytes_drifted(&boot, &live), 1, "AuditMode 0 -> 2 drifts");
    live = boot; live.setup_status = UEFI_SB_BYTE_ERROR; live.setup_raw = 9;
    TEST_ASSERT_EQ(uefi_sb_mode_bytes_drifted(&boot, &live), 0, "a failed live read is not drift");
    live = boot;
    {
        struct uefi_sb_mode b2 = boot;
        b2.audit_status = UEFI_SB_BYTE_ERROR;
        live.audit_raw = 1;
        TEST_ASSERT_EQ(uefi_sb_mode_bytes_drifted(&b2, &live), 0,
                       "a byte the boot could not read has no baseline");
    }
    {
        struct uefi_sb_mode b3 = boot;
        b3.setup_status = UEFI_SB_BYTE_ERROR;
        live = boot; live.setup_raw = 1;
        TEST_ASSERT_EQ(uefi_sb_mode_bytes_drifted(&b3, &live), 0,
                       "a failed boot SetupMode read followed by Setup Mode is not drift");
    }
    live = boot; live.setup_raw = 1;
    TEST_ASSERT_EQ(uefi_sb_mode_bytes_drifted(&boot, &live), 1, "User Mode -> Setup Mode drifts");
    TEST_ASSERT_EQ(uefi_sb_mode_bytes_drifted((const struct uefi_sb_mode *)0, &live), 0,
                   "no input is not drift");
}

void test_register_uefi_boot(void)
{
    test_suite_register_cat("UEFI: boot device class from a binary Messaging node",
                            test_dpfp_msg_device_type, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI boot: MBR signature text, empty when unknown",
                            test_boot_mbr_signature_str, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI: Secure Boot mode-byte drift",
                            test_uefi_sb_mode_bytes_drifted, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI: Secure Boot enforcing predicate",
                            test_uefi_secureboot_enforcing_eval, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI: user mode cannot write the kernel's variables",
                            test_uefi_reserved_vars, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI: runtime available",
                            test_uefi_rt_available, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI: var_get SecureBoot",
                            test_uefi_var_get_secureboot, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI: var_u32 roundtrip",
                            test_uefi_var_u32_roundtrip, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI: var_get refuses an inflated success size",
                            test_uefi_var_get_inflated_size, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI: LoaderEntrySelected readback classification",
                            test_loader_readback_selected_classify, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI: LoaderInfo readback classification",
                            test_loader_readback_info_classify, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI: loader variables read back as boot_info records them",
                            test_loader_readback_live, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI: boot_info framebuffer",
                            test_boot_info_framebuffer, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI: boot_info HiDPI",
                            test_boot_info_hidpi, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI: SMBIOS UUID",
                            test_smbios_uuid, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI: Secure Boot state",
                            test_secureboot_state_consistency, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI: registry BIOS vendor",
                            test_registry_bios_vendor, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI: SecureBoot DB mirror",
                            test_secureboot_db_registry_mirror, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI: SecureBoot drift detection",
                            test_secureboot_drift_detection, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI: UKI initrd section size consistent",
                            test_uki_initrd_section_size_consistent, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI: UKI flag implies no disk initrd",
                            test_boot_flag_uki_implies_no_disk_initrd, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI: kernel file buffer placement",
                            test_kernel_buffer_span, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI: kernel file buffer overlap",
                            test_kernel_buffer_overlap, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI: kernel segment order",
                            test_kernel_segment_order, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI: kernel entry span",
                            test_kernel_entry_span, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI: kernel memory claim spans",
                            test_kernel_claim_spans, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI: kernel claim asks once a room",
                            test_kernel_claim_rooms, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI: page-table frames claimed a page at a time",
                            test_page_table_frames_claim, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI: UKI cmdline rejects disk-payload tokens",
                            test_uki_cmdline_rejects_initrd_token, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI: serial_source valid",
                            test_serial_source_valid, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI: serial_source matches port",
                            test_serial_source_matches_port, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI: serial_baud valid",
                            test_serial_baud_valid, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI: serial_port standard",
                            test_serial_port_standard, TEST_CAT_BOOT);
    test_suite_register_cat("ESRT: decode_status known mnemonics",
                            test_esrt_decode_status_known, TEST_CAT_BOOT);
    test_suite_register_cat("ESRT: decode_status reserved fallback",
                            test_esrt_decode_status_reserved, TEST_CAT_BOOT);
    test_suite_register_cat("ESRT: decode_type table",
                            test_esrt_decode_type_table, TEST_CAT_BOOT);
    test_suite_register_cat("ESRT: capsule helpers OOR idx -> 0",
                            test_esrt_capsule_helpers_oor_idx_returns_zero, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI: UKI flag in mask",
                            test_uki_flag_in_known_mask, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI: UKI flag distinct bit",
                            test_uki_flag_distinct_position, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI: UKI flag v10 ABI",
                            test_uki_flag_implies_v10_abi, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI: ESP integrity v11 ABI",
                            test_esp_integrity_v11_abi, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI: ESP size_mb consistency",
                            test_esp_size_mb_consistency, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI: ESP registry Uuid format",
                            test_esp_registry_uuid_format, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI: kernel32 exports sorted",
                            test_kernel32_exports_sorted, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI: Vars registry validity contract",
                            test_vars_registry_validity_contract, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI: NtQuerySystemInformation ACPI enum",
                            test_nt_query_system_information_acpi_enum, TEST_CAT_BOOT);
    /* MAT classification + inventory + RT property mismatch */
    test_suite_register_cat("UEFI: MAT classify GUARD",
                            test_mat_classify_guard, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI: MAT classify CODE",
                            test_mat_classify_code, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI: MAT classify DATA",
                            test_mat_classify_data, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI: MAT classify RODATA",
                            test_mat_classify_rodata, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI: MAT classify WX violation",
                            test_mat_classify_wx_violation, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI: mat_get_entry NULL guard",
                            test_mat_get_entry_null_guard, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI: mat_get_entry range guard",
                            test_mat_get_entry_range_guard, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI: mat_get_count <= cap",
                            test_mat_count_consistent, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI: rt_property_mismatches range",
                            test_rt_property_mismatches_nonneg, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI: supported bits imply callable",
                            test_rt_supported_implies_pointer_callable, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI: UKI cmdline media_role parser",
                            test_media_role_uki_cmdline, TEST_CAT_BOOT);
    test_suite_register_cat("UEFI: UKI cmdline media_role rejects garbage",
                            test_media_role_uki_cmdline_rejections, TEST_CAT_BOOT);
    /* Loader self-measurement primitives (measured-boot attribution) */
    test_suite_register_cat("Self-measure: sha256b matches kernel sha256",
                            test_sha256_boot_matches_kernel, TEST_CAT_BOOT);
    test_suite_register_cat("Self-measure: sha256b FIPS vectors",
                            test_sha256_boot_selftest_vectors, TEST_CAT_BOOT);
    test_suite_register_cat("Self-measure: sha256b chunked equals one-shot",
                            test_sha256_boot_streaming_equals_oneshot, TEST_CAT_BOOT);
    test_suite_register_cat("Self-measure: devpath single FILEPATH node",
                            test_dpfp_single_node_path, TEST_CAT_BOOT);
    test_suite_register_cat("Self-measure: devpath missing terminator",
                            test_dpfp_accepts_missing_terminator, TEST_CAT_BOOT);
    test_suite_register_cat("Self-measure: devpath joins nodes",
                            test_dpfp_joins_multiple_nodes, TEST_CAT_BOOT);
    test_suite_register_cat("Self-measure: devpath separator combinations",
                            test_dpfp_separator_combinations, TEST_CAT_BOOT);
    test_suite_register_cat("Self-measure: devpath embedded NUL refused",
                            test_dpfp_rejects_embedded_nul, TEST_CAT_BOOT);
    test_suite_register_cat("Self-measure: devpath malformed lengths refused",
                            test_dpfp_rejects_malformed_lengths, TEST_CAT_BOOT);
    test_suite_register_cat("Self-measure: devpath ambiguous shapes refused",
                            test_dpfp_rejects_ambiguous_shapes, TEST_CAT_BOOT);
    test_suite_register_cat("Self-measure: devpath output bound",
                            test_dpfp_bounds_output_buffer, TEST_CAT_BOOT);
    test_suite_register_cat("Self-measure: devpath bad arguments refused",
                            test_dpfp_rejects_bad_arguments, TEST_CAT_BOOT);
}

#endif /* KERNEL_TESTS */
