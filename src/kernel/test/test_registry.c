/* ============================================================================
 * test_registry.c -- Win32-style Registry unit tests
 * ============================================================================ */

#ifdef KERNEL_TESTS

#include "kernel/test/test.h"
#include "libc/string.h"
#include "registry.h"
#include "kernel/types.h"
#include "kernel/mm/pmm.h"
#include "kernel/klog.h"

/* Test: set and get a REG_DWORD value */
static void test_registry_dword(void)
{
    HKEY hKey;
    long rc = RegOpenKeyEx(HKEY_LOCAL_MACHINE, "Software\\Test", 0, 0, &hKey);
    if (rc != 0) {
        /* Key doesn't exist -- create it */
        rc = RegCreateKeyEx(HKEY_LOCAL_MACHINE, "Software\\Test", 0, NULL, 0, 0, NULL, &hKey, NULL);
        TEST_ASSERT(rc == 0, "RegCreateKeyEx succeeds");
        if (rc != 0) return;
    }

    /* Set a DWORD value */
    uint32_t val = 42;
    rc = RegSetValueEx(hKey, "TestDword", 0, REG_DWORD,
                       (const uint8_t *)&val, sizeof(val));
    TEST_ASSERT(rc == 0, "RegSetValueEx DWORD succeeds");

    /* Read it back */
    uint32_t out = 0;
    uint32_t out_size = sizeof(out);
    rc = RegGetValue(hKey, NULL, "TestDword", RRF_RT_REG_DWORD, NULL,
                     &out, &out_size);
    TEST_ASSERT(rc == 0, "RegGetValue DWORD succeeds");
    TEST_ASSERT(out == 42, "RegGetValue DWORD returns correct value");

    /* Clean up */
    RegDeleteKey(hKey, "TestDword");
    RegCloseKey(hKey);
}

/* Test: set and get a REG_SZ string value */
static void test_registry_string(void)
{
    HKEY hKey;
    long rc = RegCreateKeyEx(HKEY_LOCAL_MACHINE, "Software\\Test", 0, NULL, 0, 0, NULL, &hKey, NULL);
    if (rc != 0) {
        TEST_ASSERT(0, "RegCreateKeyEx for string test");
        return;
    }

    const char *str = "hello";
    rc = RegSetValueEx(hKey, "TestString", 0, REG_SZ,
                       (const uint8_t *)str, 6);  /* includes NUL */
    TEST_ASSERT(rc == 0, "RegSetValueEx REG_SZ succeeds");

    char buf[32];
    uint32_t buf_size = sizeof(buf);
    rc = RegGetValue(hKey, NULL, "TestString", RRF_RT_REG_SZ, NULL,
                     buf, &buf_size);
    TEST_ASSERT(rc == 0, "RegGetValue REG_SZ succeeds");
    TEST_ASSERT(buf[0] == 'h' && buf[4] == 'o', "RegGetValue REG_SZ returns correct string");

    /* Clean up */
    RegDeleteKey(hKey, "TestString");
    RegCloseKey(hKey);
}

/* ============================================================================
 * NT-level SSDT registry tests
 * Test the NtXxx handlers via ssdt_dispatch with proper OBJECT_ATTRIBUTES.
 * ============================================================================ */

#include "kernel/nt/ssdt.h"
#include "kernel/nt/zw.h"        /* ssdt_previous_mode / ssdt_set_previous_mode, SSDT_USER_MODE */
#include "kernel/sched/task.h"   /* task_current -- force UserMode/no-token for the privilege-denied path */
#include "kernel/nt/ntstatus.h"
#include "kernel/nt/nt_types.h"
#include "kernel/nt/service_numbers.h"
#include "kernel/nt/nt_registry.h"

/* Helper: build OBJECT_ATTRIBUTES + UNICODE_STRING for an NT registry path */
static void build_oa(OBJECT_ATTRIBUTES *oa, UNICODE_STRING *us, const char *path)
{
    us->Buffer = (uint16_t *)(uintptr_t)path;  /* ASCII stored as pointer */
    us->Length = 0;
    us->MaximumLength = 0;
    /* Count length */
    {
        const char *p = path;
        while (*p) { us->Length++; p++; }
        us->MaximumLength = us->Length + 1;
    }
    oa->Length = sizeof(OBJECT_ATTRIBUTES);
    oa->RootDirectory = INVALID_HANDLE_VALUE;
    oa->ObjectName = us;
    oa->Attributes = OBJ_CASE_INSENSITIVE;
    oa->_pad1 = 0;
    oa->_pad2 = 0;
    oa->SecurityDescriptor = (void *)0;
    oa->SecurityQualityOfService = (void *)0;
}

static NTSTATUS create_key(HANDLE *out, OBJECT_ATTRIBUTES *oa)
{
    uint64_t words[SSDT_ARGC_MAX] = { (uint64_t)(uintptr_t)out, KEY_ALL_ACCESS, (uint64_t)(uintptr_t)oa };

    return ssdt_dispatch_words(SSDT_NtCreateKey, words);
}

/* Test: NtCreateKey creates a key under \Registry\Machine\Software */
static void test_nt_create_key(void)
{
    OBJECT_ATTRIBUTES oa;
    UNICODE_STRING us;
    HANDLE key_handle = INVALID_HANDLE_VALUE;
    HANDLE again = INVALID_HANDLE_VALUE;
    uint32_t disp = 0;
    uint64_t words[SSDT_ARGC_MAX] = {0};
    NTSTATUS status;

    build_oa(&oa, &us, "\\Registry\\Machine\\Software\\NtTest");

    words[0] = (uint64_t)(uintptr_t)&key_handle;
    words[1] = KEY_ALL_ACCESS;
    words[2] = (uint64_t)(uintptr_t)&oa;
    words[6] = (uint64_t)(uintptr_t)&disp;
    status = ssdt_dispatch_words(SSDT_NtCreateKey, words);
    TEST_ASSERT(NT_SUCCESS(status), "NtCreateKey returns STATUS_SUCCESS");
    TEST_ASSERT(key_handle != INVALID_HANDLE_VALUE, "NtCreateKey returns valid handle");

    TEST_ASSERT_EQ(disp, REG_CREATED_NEW_KEY, "the seventh argument says the key is new");

    words[0] = (uint64_t)(uintptr_t)&again;
    status = ssdt_dispatch_words(SSDT_NtCreateKey, words);
    TEST_ASSERT(NT_SUCCESS(status), "NtCreateKey opens a key that is there");
    TEST_ASSERT_EQ(disp, REG_OPENED_EXISTING_KEY, "and says so");
    if (again != INVALID_HANDLE_VALUE)
        ssdt_dispatch(SSDT_NtClose, (uint64_t)(uintptr_t)again, 0, 0, 0, 0, 0);

    /* Clean up: delete the key via NtDeleteKey */
    if (key_handle != INVALID_HANDLE_VALUE) {
        ssdt_dispatch(SSDT_NtDeleteKey,
                      (uint64_t)(uintptr_t)key_handle,
                      0, 0, 0, 0, 0);
    }
}

/* Test: NtOpenKey opens an existing key */
static void test_nt_open_key(void)
{
    OBJECT_ATTRIBUTES oa;
    UNICODE_STRING us;
    HANDLE key_handle = INVALID_HANDLE_VALUE;
    NTSTATUS status;

    /* Software key should exist (created by registry_init) */
    build_oa(&oa, &us, "\\Registry\\Machine\\SOFTWARE");

    status = ssdt_dispatch(SSDT_NtOpenKey,
                           (uint64_t)(uintptr_t)&key_handle,
                           (uint64_t)KEY_ALL_ACCESS,
                           (uint64_t)(uintptr_t)&oa,
                           0, 0, 0);

    TEST_ASSERT(NT_SUCCESS(status), "NtOpenKey returns STATUS_SUCCESS for SOFTWARE");
    TEST_ASSERT(key_handle != INVALID_HANDLE_VALUE, "NtOpenKey returns valid handle");
}

/* Test: NtOpenKey fails for non-existent key */
static void test_nt_open_key_not_found(void)
{
    OBJECT_ATTRIBUTES oa;
    UNICODE_STRING us;
    HANDLE key_handle = INVALID_HANDLE_VALUE;
    NTSTATUS status;

    build_oa(&oa, &us, "\\Registry\\Machine\\NonExistentKey12345");

    status = ssdt_dispatch(SSDT_NtOpenKey,
                           (uint64_t)(uintptr_t)&key_handle,
                           (uint64_t)KEY_ALL_ACCESS,
                           (uint64_t)(uintptr_t)&oa,
                           0, 0, 0);

    TEST_ASSERT(status == STATUS_OBJECT_NAME_NOT_FOUND,
                "NtOpenKey returns STATUS_OBJECT_NAME_NOT_FOUND for missing key");
}

/* Test: NtSetValueKey + NtQueryValueKey round-trip */
static void test_nt_set_query_value(void)
{
    OBJECT_ATTRIBUTES oa;
    UNICODE_STRING us;
    UNICODE_STRING vname_us;
    HANDLE key_handle = INVALID_HANDLE_VALUE;
    NTSTATUS status;
    uint32_t test_val = 0xDEADBEEF;
    uint8_t query_buf[64];
    uint32_t result_len = 0;

    /* Create a test key */
    build_oa(&oa, &us, "\\Registry\\Machine\\Software\\NtValueTest");
    status = create_key(&key_handle, &oa);
    TEST_ASSERT(NT_SUCCESS(status), "NtCreateKey for value test");
    if (!NT_SUCCESS(status)) return;

    /* Set a DWORD value */
    vname_us.Buffer = (uint16_t *)(uintptr_t)"TestVal";
    vname_us.Length = 7;
    vname_us.MaximumLength = 8;

    status = ssdt_dispatch(SSDT_NtSetValueKey,
                           (uint64_t)(uintptr_t)key_handle,
                           (uint64_t)(uintptr_t)&vname_us,
                           0,
                           (uint64_t)REG_DWORD,
                           (uint64_t)(uintptr_t)&test_val,
                           (uint64_t)sizeof(test_val));
    TEST_ASSERT(NT_SUCCESS(status), "NtSetValueKey DWORD succeeds");

    /* Query it back using KeyValuePartialInformation */
    status = ssdt_dispatch(SSDT_NtQueryValueKey,
                           (uint64_t)(uintptr_t)key_handle,
                           (uint64_t)(uintptr_t)&vname_us,
                           (uint64_t)KeyValuePartialInformation,
                           (uint64_t)(uintptr_t)query_buf,
                           (uint64_t)sizeof(query_buf),
                           (uint64_t)(uintptr_t)&result_len);
    TEST_ASSERT(NT_SUCCESS(status), "NtQueryValueKey succeeds");

    if (NT_SUCCESS(status)) {
        KEY_VALUE_PARTIAL_INFORMATION *info = (KEY_VALUE_PARTIAL_INFORMATION *)query_buf;
        TEST_ASSERT_EQ(info->Type, REG_DWORD, "NtQueryValueKey returns REG_DWORD");
        TEST_ASSERT_EQ(info->DataLength, sizeof(uint32_t), "NtQueryValueKey data length is 4");
        if (info->DataLength == sizeof(uint32_t)) {
            uint32_t *val = (uint32_t *)info->Data;
            TEST_ASSERT_EQ(*val, 0xDEADBEEF, "NtQueryValueKey round-trip value matches");
        }
    }

    /* Delete value */
    ssdt_dispatch(SSDT_NtDeleteValueKey,
                  (uint64_t)(uintptr_t)key_handle,
                  (uint64_t)(uintptr_t)&vname_us,
                  0, 0, 0, 0);

    /* Delete key */
    ssdt_dispatch(SSDT_NtDeleteKey,
                  (uint64_t)(uintptr_t)key_handle,
                  0, 0, 0, 0, 0);
}

/* Test: NtEnumerateKey iterates subkeys correctly */
static void test_nt_enumerate_key(void)
{
    OBJECT_ATTRIBUTES oa;
    UNICODE_STRING us;
    HANDLE parent_handle = INVALID_HANDLE_VALUE;
    HANDLE child1 = INVALID_HANDLE_VALUE;
    HANDLE child2 = INVALID_HANDLE_VALUE;
    NTSTATUS status;
    uint8_t enum_buf[256];
    uint32_t result_len = 0;
    uint32_t found = 0;

    /* Create parent key */
    build_oa(&oa, &us, "\\Registry\\Machine\\Software\\NtEnumTest");
    status = create_key(&parent_handle, &oa);
    TEST_ASSERT(NT_SUCCESS(status), "NtCreateKey parent for enum test");
    if (!NT_SUCCESS(status)) return;

    /* Create two child keys */
    build_oa(&oa, &us, "\\Registry\\Machine\\Software\\NtEnumTest\\ChildA");
    create_key(&child1, &oa);

    build_oa(&oa, &us, "\\Registry\\Machine\\Software\\NtEnumTest\\ChildB");
    create_key(&child2, &oa);

    /* Enumerate index 0 */
    status = ssdt_dispatch(SSDT_NtEnumerateKey,
                           (uint64_t)(uintptr_t)parent_handle,
                           0,
                           (uint64_t)KeyBasicInformation,
                           (uint64_t)(uintptr_t)enum_buf,
                           (uint64_t)sizeof(enum_buf),
                           (uint64_t)(uintptr_t)&result_len);
    if (NT_SUCCESS(status)) found++;

    /* Enumerate index 1 */
    status = ssdt_dispatch(SSDT_NtEnumerateKey,
                           (uint64_t)(uintptr_t)parent_handle,
                           1,
                           (uint64_t)KeyBasicInformation,
                           (uint64_t)(uintptr_t)enum_buf,
                           (uint64_t)sizeof(enum_buf),
                           (uint64_t)(uintptr_t)&result_len);
    if (NT_SUCCESS(status)) found++;

    /* Enumerate index 2 should fail */
    status = ssdt_dispatch(SSDT_NtEnumerateKey,
                           (uint64_t)(uintptr_t)parent_handle,
                           2,
                           (uint64_t)KeyBasicInformation,
                           (uint64_t)(uintptr_t)enum_buf,
                           (uint64_t)sizeof(enum_buf),
                           (uint64_t)(uintptr_t)&result_len);
    TEST_ASSERT(status == STATUS_NO_MORE_ENTRIES,
                "NtEnumerateKey index 2 returns STATUS_NO_MORE_ENTRIES");

    TEST_ASSERT_EQ(found, 2, "NtEnumerateKey found 2 subkeys");

    /* A full record with no room says its length, and one with room is written. */
    result_len = 0;
    status = ssdt_dispatch(SSDT_NtEnumerateKey, (uint64_t)(uintptr_t)parent_handle, 0,
                           (uint64_t)KeyFullInformation, 0, 0, (uint64_t)(uintptr_t)&result_len);
    TEST_ASSERT_EQ((uint32_t)status, (uint32_t)STATUS_BUFFER_TOO_SMALL, "NtEnumerateKey full with no room");
    TEST_ASSERT_EQ(result_len, (uint32_t)sizeof(KEY_FULL_INFORMATION), "says the full record's length");
    status = ssdt_dispatch(SSDT_NtEnumerateKey, (uint64_t)(uintptr_t)parent_handle, 0,
                           (uint64_t)KeyFullInformation, (uint64_t)(uintptr_t)enum_buf,
                           (uint64_t)sizeof(enum_buf), (uint64_t)(uintptr_t)&result_len);
    TEST_ASSERT(NT_SUCCESS(status), "NtEnumerateKey full with room succeeds");

    /* Clean up: delete children then parent */
    if (child1 != INVALID_HANDLE_VALUE)
        ssdt_dispatch(SSDT_NtDeleteKey, (uint64_t)(uintptr_t)child1, 0, 0, 0, 0, 0);
    if (child2 != INVALID_HANDLE_VALUE)
        ssdt_dispatch(SSDT_NtDeleteKey, (uint64_t)(uintptr_t)child2, 0, 0, 0, 0, 0);
    ssdt_dispatch(SSDT_NtDeleteKey, (uint64_t)(uintptr_t)parent_handle, 0, 0, 0, 0, 0);
}

/* Test: NtQueryKey returns key metadata */
static void test_nt_query_key(void)
{
    OBJECT_ATTRIBUTES oa;
    UNICODE_STRING us;
    HANDLE key_handle = INVALID_HANDLE_VALUE;
    NTSTATUS status;
    uint8_t buf[128];
    uint32_t result_len = 0;

    /* Open SOFTWARE which has known subkeys (Classes, etc.) */
    build_oa(&oa, &us, "\\Registry\\Machine\\SOFTWARE");
    status = ssdt_dispatch(SSDT_NtOpenKey,
                           (uint64_t)(uintptr_t)&key_handle,
                           (uint64_t)KEY_ALL_ACCESS,
                           (uint64_t)(uintptr_t)&oa, 0, 0, 0);
    TEST_ASSERT(NT_SUCCESS(status), "NtOpenKey for query test");
    if (!NT_SUCCESS(status)) return;

    /* Query key full information */
    status = ssdt_dispatch(SSDT_NtQueryKey,
                           (uint64_t)(uintptr_t)key_handle,
                           (uint64_t)KeyFullInformation,
                           (uint64_t)(uintptr_t)buf,
                           (uint64_t)sizeof(buf),
                           (uint64_t)(uintptr_t)&result_len,
                           0);
    TEST_ASSERT(NT_SUCCESS(status), "NtQueryKey(KeyFullInformation) succeeds");

    if (NT_SUCCESS(status)) {
        KEY_FULL_INFORMATION *info = (KEY_FULL_INFORMATION *)buf;
        /* SOFTWARE should have at least Classes as a subkey */
        TEST_ASSERT(info->SubKeys >= 1, "NtQueryKey reports at least 1 subkey");
    }

    /* Room for the record and nowhere to put it is no success. */
    status = ssdt_dispatch(SSDT_NtQueryKey, (uint64_t)(uintptr_t)key_handle, (uint64_t)KeyFullInformation,
                           0, (uint64_t)sizeof(buf), (uint64_t)(uintptr_t)&result_len, 0);
    TEST_ASSERT_EQ((uint32_t)status, (uint32_t)STATUS_ACCESS_VIOLATION, "NtQueryKey with no buffer fails");
    /* No buffer and no room asks how long the record is. */
    result_len = 0;
    status = ssdt_dispatch(SSDT_NtQueryKey, (uint64_t)(uintptr_t)key_handle, (uint64_t)KeyFullInformation,
                           0, 0, (uint64_t)(uintptr_t)&result_len, 0);
    TEST_ASSERT_EQ((uint32_t)status, (uint32_t)STATUS_BUFFER_TOO_SMALL, "NtQueryKey with no room asks for room");
    TEST_ASSERT_EQ(result_len, (uint32_t)sizeof(KEY_FULL_INFORMATION), "and says how long the record is");
}

/* Test: SSDT slots are registered (not stubs) */
static void test_nt_registry_ssdt_registered(void)
{
    const SSDT_TABLE *tbl = ssdt_get_table(SSDT_TABLE_MAIN);
    TEST_ASSERT(tbl != (const SSDT_TABLE *)0, "SSDT main table exists");
    if (!tbl) return;

    /* Verify all 10 registry slots are not the default stub */
    extern int snprintf(char *buf, size_t size, const char *fmt, ...);
    static const struct { uint32_t svc; const char *name; } slots[] = {
        { SSDT_NtCreateKey,        "NtCreateKey" },
        { SSDT_NtOpenKey,          "NtOpenKey" },
        { SSDT_NtOpenKeyEx,        "NtOpenKeyEx" },
        { SSDT_NtDeleteKey,        "NtDeleteKey" },
        { SSDT_NtSetValueKey,      "NtSetValueKey" },
        { SSDT_NtQueryValueKey,    "NtQueryValueKey" },
        { SSDT_NtDeleteValueKey,   "NtDeleteValueKey" },
        { SSDT_NtEnumerateKey,     "NtEnumerateKey" },
        { SSDT_NtEnumerateValueKey,"NtEnumerateValueKey" },
        { SSDT_NtQueryKey,         "NtQueryKey" },
    };
    uint32_t i;
    char msg[96];
    for (i = 0; i < sizeof(slots) / sizeof(slots[0]); i++) {
        uint32_t idx = slots[i].svc & 0xFFF;
        snprintf(msg, sizeof(msg), "%s (0x%x) registered",
                 slots[i].name, (uint64_t)slots[i].svc);
        TEST_ASSERT(tbl->handlers[idx] != ssdt_stub_not_implemented, msg);
    }
}

/* ============================================================================
 * Advanced registry tests (flush, rename, unload, SSDT registration)
 * ============================================================================ */

/* Test: NtFlushKey accepts a valid handle and returns success */
static void test_nt_flush_key(void)
{
    OBJECT_ATTRIBUTES oa;
    UNICODE_STRING us;
    HANDLE key_handle = INVALID_HANDLE_VALUE;
    NTSTATUS status;

    /* Create a test key with a value so there's something dirty */
    build_oa(&oa, &us, "\\Registry\\Machine\\Software\\NtFlushTest");
    status = create_key(&key_handle, &oa);
    TEST_ASSERT(NT_SUCCESS(status), "NtCreateKey for flush test");
    if (!NT_SUCCESS(status)) return;

    /* NtFlushKey should succeed */
    status = ssdt_dispatch(SSDT_NtFlushKey,
                           (uint64_t)(uintptr_t)key_handle, 0, 0, 0, 0, 0);
    TEST_ASSERT(NT_SUCCESS(status), "NtFlushKey returns STATUS_SUCCESS");

    /* NtFlushKey with NULL handle should fail */
    status = ssdt_dispatch(SSDT_NtFlushKey, 0, 0, 0, 0, 0, 0);
    TEST_ASSERT(status == STATUS_INVALID_HANDLE,
                "NtFlushKey rejects NULL handle");

    /* Clean up */
    ssdt_dispatch(SSDT_NtDeleteKey, (uint64_t)(uintptr_t)key_handle,
                  0, 0, 0, 0, 0);
}

/* Test: NtRenameKey changes a key's name and keeps it addressable */
static void test_nt_rename_key(void)
{
    OBJECT_ATTRIBUTES oa;
    UNICODE_STRING us;
    UNICODE_STRING new_name_us;
    HANDLE key_handle = INVALID_HANDLE_VALUE;
    HANDLE verify_handle = INVALID_HANDLE_VALUE;
    NTSTATUS status;
    const char *new_name = "Renamed";

    /* Create key with original name */
    build_oa(&oa, &us, "\\Registry\\Machine\\Software\\NtRenameTest");
    status = create_key(&key_handle, &oa);
    TEST_ASSERT(NT_SUCCESS(status), "NtCreateKey for rename test");
    if (!NT_SUCCESS(status)) return;

    /* Rename it */
    new_name_us.Buffer = (uint16_t *)(uintptr_t)new_name;
    new_name_us.Length = 7;
    new_name_us.MaximumLength = 8;
    status = ssdt_dispatch(SSDT_NtRenameKey,
                           (uint64_t)(uintptr_t)key_handle,
                           (uint64_t)(uintptr_t)&new_name_us,
                           0, 0, 0, 0);
    TEST_ASSERT(NT_SUCCESS(status), "NtRenameKey succeeds");

    /* Verify new name is reachable */
    build_oa(&oa, &us, "\\Registry\\Machine\\Software\\Renamed");
    status = ssdt_dispatch(SSDT_NtOpenKey,
                           (uint64_t)(uintptr_t)&verify_handle,
                           (uint64_t)KEY_ALL_ACCESS,
                           (uint64_t)(uintptr_t)&oa, 0, 0, 0);
    TEST_ASSERT(NT_SUCCESS(status), "Renamed key reachable by new name");

    /* Verify old name is NOT reachable */
    {
        HANDLE dead = INVALID_HANDLE_VALUE;
        OBJECT_ATTRIBUTES oa2;
        UNICODE_STRING us2;
        build_oa(&oa2, &us2, "\\Registry\\Machine\\Software\\NtRenameTest");
        status = ssdt_dispatch(SSDT_NtOpenKey,
                               (uint64_t)(uintptr_t)&dead,
                               (uint64_t)KEY_ALL_ACCESS,
                               (uint64_t)(uintptr_t)&oa2, 0, 0, 0);
        TEST_ASSERT(status == STATUS_OBJECT_NAME_NOT_FOUND,
                    "Old name no longer resolves after rename");
    }

    /* Clean up: delete the renamed key */
    if (verify_handle != INVALID_HANDLE_VALUE)
        ssdt_dispatch(SSDT_NtDeleteKey, (uint64_t)(uintptr_t)verify_handle,
                      0, 0, 0, 0, 0);
}

/* Test: NtNotifyChangeKey returns STATUS_NOT_IMPLEMENTED (blocked on watcher roadmap) */
static void test_nt_notify_change_key_pending(void)
{
    NTSTATUS status = ssdt_dispatch(SSDT_NtNotifyChangeKey,
                                    0, 0, 0, 0, 0, 0);
    TEST_PENDING(status == STATUS_NOT_IMPLEMENTED,
                 "NtNotifyChangeKey: no change-notification engine yet");
}

/* Test: NtUnloadKey rejects a root key and unknown paths */
static void test_nt_unload_key_invalid(void)
{
    OBJECT_ATTRIBUTES oa;
    UNICODE_STRING us;
    NTSTATUS status;

    /* Unloading a root directly returns ACCESS_DENIED */
    build_oa(&oa, &us, "\\Registry\\Machine");
    status = ssdt_dispatch(SSDT_NtUnloadKey,
                           (uint64_t)(uintptr_t)&oa, 0, 0, 0, 0, 0);
    TEST_ASSERT(status == STATUS_ACCESS_DENIED,
                "NtUnloadKey rejects bare root (no subpath)");

    /* Unknown path returns OBJECT_NAME_NOT_FOUND */
    build_oa(&oa, &us, "\\Registry\\Machine\\NoSuchHive12345");
    status = ssdt_dispatch(SSDT_NtUnloadKey,
                           (uint64_t)(uintptr_t)&oa, 0, 0, 0, 0, 0);
    TEST_ASSERT(status == STATUS_OBJECT_NAME_NOT_FOUND,
                "NtUnloadKey rejects unknown key");
}

/* Test: all 10 advanced SSDT slots are registered (not stubs) */
static void test_nt_registry_advanced_registered(void)
{
    const SSDT_TABLE *tbl = ssdt_get_table(SSDT_TABLE_MAIN);
    extern int snprintf(char *buf, size_t size, const char *fmt, ...);
    static const struct { uint32_t svc; const char *name; } slots[] = {
        { SSDT_NtFlushKey,        "NtFlushKey" },
        { SSDT_NtNotifyChangeKey, "NtNotifyChangeKey" },
        { SSDT_NtRenameKey,       "NtRenameKey" },
        { SSDT_NtSaveKey,         "NtSaveKey" },
        { SSDT_NtSaveKeyEx,       "NtSaveKeyEx" },
        { SSDT_NtRestoreKey,      "NtRestoreKey" },
        { SSDT_NtLoadKey,         "NtLoadKey" },
        { SSDT_NtLoadKeyEx,       "NtLoadKeyEx" },
        { SSDT_NtUnloadKey,       "NtUnloadKey" },
        { SSDT_NtUnloadKeyEx,     "NtUnloadKeyEx" },
    };
    uint32_t i;
    char msg[96];
    TEST_ASSERT(tbl != (const SSDT_TABLE *)0, "SSDT main table exists");
    if (!tbl) return;
    for (i = 0; i < sizeof(slots) / sizeof(slots[0]); i++) {
        uint32_t idx = slots[i].svc & 0xFFF;
        snprintf(msg, sizeof(msg), "%s (0x%x) registered",
                 slots[i].name, (uint64_t)slots[i].svc);
        TEST_ASSERT(tbl->handlers[idx] != ssdt_stub_not_implemented, msg);
    }
}

/* Registry key lookup folds through the compiled invariant authority, so a
 * Latin-1 case pair (caf-e-acute vs CAF-E-acute) hashes into the same bucket and
 * matches -- not just ASCII A-Z. Guards the reg_fnv1a + reg_stricmp retrofit. */
static void test_registry_latin1_casefold(void)
{
    HKEY hKey = 0, hOpen = 0;
    long rc = RegCreateKeyEx(HKEY_LOCAL_MACHINE, "Software\\caf\xE9", 0, NULL, 0, 0,
                             NULL, &hKey, NULL);
    TEST_ASSERT(rc == 0, "create Software\\caf<e-acute>");
    /* Open with the UPPERCASE Latin-1 variant: the canonical fold must resolve
     * the same key (0xE9 e-acute folds to 0xC9 E-acute). */
    rc = RegOpenKeyEx(HKEY_LOCAL_MACHINE, "Software\\CAF\xC9", 0, 0, &hOpen);
    TEST_ASSERT(rc == 0, "open Software\\CAF<E-acute> resolves the same key");
    if (hOpen) RegCloseKey(hOpen);
    if (hKey) RegCloseKey(hKey);

    /* UTF-8, by character: a Cyrillic letter, and one whose two cases differ in length. */
    hKey = hOpen = 0;
    rc = RegCreateKeyEx(HKEY_LOCAL_MACHINE, "Software\\\xD0\xB6\xE2\xB1\xA5", 0, NULL, 0, 0, NULL, &hKey, NULL);
    TEST_ASSERT(rc == 0, "create a key in Cyrillic");
    rc = RegOpenKeyEx(HKEY_LOCAL_MACHINE, "Software\\\xD0\x96\xC8\xBA", 0, 0, &hOpen);
    TEST_ASSERT(rc == 0, "its capitals open the same key");
    if (hOpen) RegCloseKey(hOpen);
    if (hKey) RegCloseKey(hKey);
}

/* Registration */
/* Section 1: KEY_* access-rights enforcement -- a KEY_READ handle may query
 * but not set/delete; a full handle may do both. */
static void test_registry_access_enforcement(void)
{
    HKEY hk;
    long rc;
    uint32_t val = 1, out = 0, cb;

    rc = RegCreateKeyEx(HKEY_LOCAL_MACHINE, "Software\\AccessTest", 0, NULL, 0,
                        KEY_ALL_ACCESS, NULL, &hk, NULL);
    TEST_ASSERT(rc == ERROR_SUCCESS, "create AccessTest (full access)");
    if (rc != ERROR_SUCCESS) return;
    rc = RegSetValueEx(hk, "V", 0, REG_DWORD, (const uint8_t *)&val, sizeof(val));
    TEST_ASSERT(rc == ERROR_SUCCESS, "full handle can set value");
    rc = RegSetValueEx(hk, "V", 0, REG_BINARY, NULL, sizeof(val));
    TEST_ASSERT(rc == ERROR_INVALID_PARAMETER, "a value without its data is refused");
    rc = RegGetValue(hk, NULL, "V", RRF_RT_REG_DWORD, NULL, &out, (cb = sizeof(out), &cb));
    TEST_ASSERT(rc == ERROR_SUCCESS && out == 1, "and the old value stands");
    out = 0;
    RegCloseKey(hk);

    /* Reopen read-only: query allowed, set/delete denied. */
    rc = RegOpenKeyEx(HKEY_LOCAL_MACHINE, "Software\\AccessTest", 0, KEY_READ, &hk);
    TEST_ASSERT(rc == ERROR_SUCCESS, "open AccessTest KEY_READ");
    if (rc != ERROR_SUCCESS) return;

    cb = sizeof(out);
    rc = RegQueryValueEx(hk, "V", NULL, NULL, (uint8_t *)&out, &cb);
    TEST_ASSERT(rc == ERROR_SUCCESS, "KEY_READ handle can query");
    TEST_ASSERT(out == 1, "queried value correct");

    val = 2;
    rc = RegSetValueEx(hk, "V", 0, REG_DWORD, (const uint8_t *)&val, sizeof(val));
    TEST_ASSERT(rc == ERROR_ACCESS_DENIED, "KEY_READ handle cannot set value");

    rc = RegDeleteValue(hk, "V");
    TEST_ASSERT(rc == ERROR_ACCESS_DENIED, "KEY_READ handle cannot delete value");

    /* RegDeleteTree from a read-only handle is denied before any deletion. */
    rc = RegDeleteTree(hk, "AnySub");
    TEST_ASSERT(rc == ERROR_ACCESS_DENIED, "KEY_READ handle cannot RegDeleteTree");

    /* No escalation: reopening the same key with KEY_ALL_ACCESS from a
     * KEY_READ handle yields a handle still capped to KEY_READ. */
    {
        HKEY hk2;
        uint32_t d = 3;
        rc = RegOpenKeyEx(hk, NULL, 0, KEY_ALL_ACCESS, &hk2);
        TEST_ASSERT(rc == ERROR_SUCCESS, "reopen from read-only handle");
        if (rc == ERROR_SUCCESS) {
            rc = RegSetValueEx(hk2, "V", 0, REG_DWORD, (const uint8_t *)&d, sizeof(d));
            TEST_ASSERT(rc == ERROR_ACCESS_DENIED,
                        "reopened handle capped to KEY_READ (no escalation)");
            RegCloseKey(hk2);
        }
    }
    RegCloseKey(hk);

    /* RegFlushKey requires KEY_QUERY_VALUE: a create-only handle is denied
     * before any persistence I/O (deterministic regardless of C: mount). */
    {
        HKEY hk3;
        rc = RegOpenKeyEx(HKEY_LOCAL_MACHINE, "Software\\AccessTest", 0,
                          KEY_CREATE_SUB_KEY, &hk3);
        if (rc == ERROR_SUCCESS) {
            rc = RegFlushKey(hk3);
            TEST_ASSERT(rc == ERROR_ACCESS_DENIED,
                        "RegFlushKey denied without KEY_QUERY_VALUE");
            RegCloseKey(hk3);
        }
    }

    /* GENERIC_READ maps to KEY_READ: the handle can query but not set. */
    {
        HKEY hk4;
        uint32_t d = 9;
        rc = RegOpenKeyEx(HKEY_LOCAL_MACHINE, "Software\\AccessTest", 0,
                          GENERIC_READ, &hk4);
        if (rc == ERROR_SUCCESS) {
            uint32_t out = 0, cb = sizeof(out);
            rc = RegQueryValueEx(hk4, "V", NULL, NULL, (uint8_t *)&out, &cb);
            TEST_ASSERT(rc == ERROR_SUCCESS, "GENERIC_READ handle can query");
            rc = RegSetValueEx(hk4, "V", 0, REG_DWORD, (const uint8_t *)&d, sizeof(d));
            TEST_ASSERT(rc == ERROR_ACCESS_DENIED, "GENERIC_READ handle cannot set");
            RegCloseKey(hk4);
        }
    }

    RegDeleteKey(HKEY_LOCAL_MACHINE, "Software\\AccessTest");
}

/* Section 1: API limits -- a key-name component over REG_MAX_KEY_NAME (255)
 * is rejected; 255 chars is accepted. */
static void test_registry_api_limits(void)
{
    HKEY hk;
    long rc;
    char name[300];
    uint32_t i;

    for (i = 0; i < 257; i++) name[i] = 'A';
    name[257] = '\0';
    rc = RegCreateKeyEx(HKEY_LOCAL_MACHINE, name, 0, NULL, 0, KEY_ALL_ACCESS,
                        NULL, &hk, NULL);
    TEST_ASSERT(rc == ERROR_INVALID_PARAMETER, "256+ char key name rejected (create)");

    /* Same limit enforced on the open path (not just create). */
    rc = RegOpenKeyEx(HKEY_LOCAL_MACHINE, name, 0, KEY_READ, &hk);
    TEST_ASSERT(rc == ERROR_INVALID_PARAMETER, "256+ char key name rejected (open)");

    name[255] = '\0';
    rc = RegCreateKeyEx(HKEY_LOCAL_MACHINE, name, 0, NULL, 0, KEY_ALL_ACCESS,
                        NULL, &hk, NULL);
    TEST_ASSERT(rc == ERROR_SUCCESS, "255-char key name accepted");
    if (rc == ERROR_SUCCESS) {
        RegCloseKey(hk);
        RegDeleteKey(HKEY_LOCAL_MACHINE, name);
    }
}

/* Section 1: reg_check_access chokepoint -- predefined roots grant implicit
 * full access; a NULL handle is invalid. */
static void test_reg_check_access_basic(void)
{
    TEST_ASSERT(reg_check_access(HKEY_LOCAL_MACHINE, KEY_ALL_ACCESS) == ERROR_SUCCESS,
                "predefined handle grants full access");
    TEST_ASSERT(reg_check_access((HKEY)0, KEY_QUERY_VALUE) == ERROR_INVALID_HANDLE,
                "NULL handle is invalid");
}

/* Section 2: RegCopyTree copies values + sub-keys recursively. */
static void test_registry_copytree(void)
{
    HKEY hsrc, hdst, hverify;
    long rc;
    uint32_t val = 77, out = 0, cb;

    rc = RegCreateKeyEx(HKEY_LOCAL_MACHINE, "Software\\CopySrc", 0, NULL, 0,
                        KEY_ALL_ACCESS, NULL, &hsrc, NULL);
    TEST_ASSERT(rc == ERROR_SUCCESS, "create CopySrc");
    if (rc != ERROR_SUCCESS) return;
    RegSetValueEx(hsrc, "SV", 0, REG_DWORD, (const uint8_t *)&val, sizeof(val));
    {
        HKEY hsub;
        if (RegCreateKeyEx(hsrc, "Child", 0, NULL, 0, KEY_ALL_ACCESS, NULL,
                           &hsub, NULL) == ERROR_SUCCESS)
            RegCloseKey(hsub);
    }

    rc = RegCreateKeyEx(HKEY_LOCAL_MACHINE, "Software\\CopyDst", 0, NULL, 0,
                        KEY_ALL_ACCESS, NULL, &hdst, NULL);
    TEST_ASSERT(rc == ERROR_SUCCESS, "create CopyDst");

    rc = RegCopyTree(hsrc, NULL, hdst);
    TEST_ASSERT(rc == ERROR_SUCCESS, "RegCopyTree src->dst");

    cb = sizeof(out);
    rc = RegQueryValueEx(hdst, "SV", NULL, NULL, (uint8_t *)&out, &cb);
    TEST_ASSERT(rc == ERROR_SUCCESS && out == 77, "copied value present");

    rc = RegOpenKeyEx(hdst, "Child", 0, KEY_READ, &hverify);
    TEST_ASSERT(rc == ERROR_SUCCESS, "copied subkey present");
    if (rc == ERROR_SUCCESS) RegCloseKey(hverify);

    /* Copying into a descendant of the source is rejected (no self-amplify). */
    {
        HKEY hdesc;
        if (RegOpenKeyEx(hsrc, "Child", 0, KEY_ALL_ACCESS, &hdesc) == ERROR_SUCCESS) {
            rc = RegCopyTree(hsrc, NULL, hdesc);
            TEST_ASSERT(rc == ERROR_INVALID_PARAMETER, "copy into own descendant rejected");
            RegCloseKey(hdesc);
        }
    }

    /* Copying a subtree into one of its ANCESTORS is rejected: a name collision
     * on the ancestor->source path would otherwise alias a source node. */
    {
        HKEY hanc, hleaf;
        if (RegCreateKeyEx(HKEY_LOCAL_MACHINE, "Software\\Anc\\Mid\\Leaf", 0, NULL,
                           0, KEY_ALL_ACCESS, NULL, &hleaf, NULL) == ERROR_SUCCESS) {
            if (RegOpenKeyEx(HKEY_LOCAL_MACHINE, "Software\\Anc", 0, KEY_ALL_ACCESS,
                             &hanc) == ERROR_SUCCESS) {
                rc = RegCopyTree(hleaf, NULL, hanc);
                TEST_ASSERT(rc == ERROR_INVALID_PARAMETER, "copy into own ancestor rejected");
                RegCloseKey(hanc);
            }
            RegCloseKey(hleaf);
        }
        RegDeleteTree(HKEY_LOCAL_MACHINE, "Software\\Anc");
    }

    RegCloseKey(hsrc);
    RegCloseKey(hdst);
    RegDeleteTree(HKEY_LOCAL_MACHINE, "Software\\CopySrc");
    RegDeleteTree(HKEY_LOCAL_MACHINE, "Software\\CopyDst");
}

/* Section 2: RegRenameKey (in-place) + ERROR_ALREADY_EXISTS collision. */
static void test_registry_rename(void)
{
    HKEY hk, hv;
    long rc;
    uint32_t val = 55, out = 0, cb;

    rc = RegCreateKeyEx(HKEY_LOCAL_MACHINE, "Software\\RenOld", 0, NULL, 0,
                        KEY_ALL_ACCESS, NULL, &hk, NULL);
    TEST_ASSERT(rc == ERROR_SUCCESS, "create RenOld");
    if (rc != ERROR_SUCCESS) return;
    RegSetValueEx(hk, "RV", 0, REG_DWORD, (const uint8_t *)&val, sizeof(val));
    RegCloseKey(hk);

    rc = RegRenameKey(HKEY_LOCAL_MACHINE, "Software\\RenOld", "RenNew");
    TEST_ASSERT(rc == ERROR_SUCCESS, "RegRenameKey RenOld->RenNew");

    rc = RegOpenKeyEx(HKEY_LOCAL_MACHINE, "Software\\RenOld", 0, KEY_READ, &hv);
    TEST_ASSERT(rc == ERROR_FILE_NOT_FOUND, "old name gone after rename");
    rc = RegOpenKeyEx(HKEY_LOCAL_MACHINE, "Software\\RenNew", 0, KEY_READ, &hv);
    TEST_ASSERT(rc == ERROR_SUCCESS, "new name present after rename");
    if (rc == ERROR_SUCCESS) {
        cb = sizeof(out);
        rc = RegQueryValueEx(hv, "RV", NULL, NULL, (uint8_t *)&out, &cb);
        TEST_ASSERT(rc == ERROR_SUCCESS && out == 55, "renamed key retains value");
        RegCloseKey(hv);
    }

    {
        HKEY hd;
        if (RegCreateKeyEx(HKEY_LOCAL_MACHINE, "Software\\RenDup", 0, NULL, 0,
                           KEY_ALL_ACCESS, NULL, &hd, NULL) == ERROR_SUCCESS)
            RegCloseKey(hd);
    }
    rc = RegRenameKey(HKEY_LOCAL_MACHINE, "Software\\RenNew", "RenDup");
    TEST_ASSERT(rc == ERROR_ALREADY_EXISTS, "rename to existing name -> ALREADY_EXISTS");

    /* Renaming a key to its own current name is a no-op success, not a collision. */
    rc = RegRenameKey(HKEY_LOCAL_MACHINE, "Software\\RenNew", "RenNew");
    TEST_ASSERT(rc == ERROR_SUCCESS, "same-name rename is a no-op success");

    RegDeleteKey(HKEY_LOCAL_MACHINE, "Software\\RenNew");
    RegDeleteKey(HKEY_LOCAL_MACHINE, "Software\\RenDup");
}

/* Section 2: REG_OPTION_VOLATILE create + RegFlushKey no-op success. */
static void test_registry_volatile(void)
{
    HKEY hvol, hperm, hre;
    long rc;

    rc = RegCreateKeyEx(HKEY_LOCAL_MACHINE, "Software\\VolKey", 0, NULL,
                        REG_OPTION_VOLATILE, KEY_ALL_ACCESS, NULL, &hvol, NULL);
    TEST_ASSERT(rc == ERROR_SUCCESS, "create volatile key");
    if (rc != ERROR_SUCCESS) return;

    /* RegFlushKey on a volatile key is a no-op success (no hive backing). */
    rc = RegFlushKey(hvol);
    TEST_ASSERT(rc == ERROR_SUCCESS, "RegFlushKey(volatile) -> success no-op");

    /* A non-volatile sibling created without the flag is persistent; both are
     * openable while the volatile one lives in RAM. */
    rc = RegCreateKeyEx(HKEY_LOCAL_MACHINE, "Software\\PermKey", 0, NULL,
                        REG_OPTION_NON_VOLATILE, KEY_ALL_ACCESS, NULL, &hperm, NULL);
    TEST_ASSERT(rc == ERROR_SUCCESS, "create persistent sibling");

    rc = RegOpenKeyEx(HKEY_LOCAL_MACHINE, "Software\\VolKey", 0, KEY_READ, &hre);
    TEST_ASSERT(rc == ERROR_SUCCESS, "volatile key openable this boot");
    if (rc == ERROR_SUCCESS) RegCloseKey(hre);

    RegCloseKey(hvol);
    RegCloseKey(hperm);
    RegDeleteKey(HKEY_LOCAL_MACHINE, "Software\\VolKey");
    RegDeleteKey(HKEY_LOCAL_MACHINE, "Software\\PermKey");
    /* Reboot-absence of the volatile key is a bare-metal serial-log check
     * (hive round-trip needs a mounted C: volume); excluded is verified in
     * hive_count / hive_serialize_key by construction (REG_FLAG_VOLATILE). */
}

/* Section 2: RegSaveKey / RegRestoreKey fail closed and distinguish a missing
 * privilege (ERROR_PRIVILEGE_NOT_HELD) from a handle-access failure. */
static void test_registry_save_restore_failclosed(void)
{
    HKEY hfull, hnoacc;
    long rc;

    rc = RegCreateKeyEx(HKEY_LOCAL_MACHINE, "Software\\SaveMe", 0, NULL, 0,
                        KEY_ALL_ACCESS, NULL, &hfull, NULL);
    TEST_ASSERT(rc == ERROR_SUCCESS, "create SaveMe");
    if (rc != ERROR_SUCCESS) return;

    /* Full-access handle: fails on the SePrivilegeCheck gate, NOT on access.
     * The gate bypasses for a KernelMode caller (tests default to KernelMode),
     * so force UserMode with no effective token -- SeSinglePrivilegeCheck then
     * fails closed (no SeBackup/SeRestore held). Mode + token are restored. */
    {
        uint32_t saved_mode = ssdt_previous_mode();
        void    *saved_token = task_current()->token;

        task_current()->token = (void *)0;      /* no effective token */
        ssdt_set_previous_mode(SSDT_USER_MODE);

        rc = RegSaveKey(hfull, "C:\\save.hive", NULL);
        TEST_ASSERT(rc == ERROR_PRIVILEGE_NOT_HELD,
                    "RegSaveKey UserMode no SeBackup -> PRIVILEGE_NOT_HELD");
        rc = RegRestoreKey(hfull, "C:\\save.hive", 0);
        TEST_ASSERT(rc == ERROR_PRIVILEGE_NOT_HELD,
                    "RegRestoreKey UserMode no SeRestore -> PRIVILEGE_NOT_HELD");

        ssdt_set_previous_mode(saved_mode);
        task_current()->token = saved_token;
    }

    /* Read-only handle: RegRestoreKey needs KEY_WRITE, so the access-mask
     * branch fires first -> ACCESS_DENIED, distinct from the privilege path. */
    rc = RegOpenKeyEx(HKEY_LOCAL_MACHINE, "Software\\SaveMe", 0, KEY_READ, &hnoacc);
    TEST_ASSERT(rc == ERROR_SUCCESS, "reopen SaveMe read-only");
    if (rc == ERROR_SUCCESS) {
        rc = RegRestoreKey(hnoacc, "C:\\save.hive", 0);
        TEST_ASSERT(rc == ERROR_ACCESS_DENIED,
                    "RegRestoreKey w/o KEY_WRITE -> ACCESS_DENIED (mask branch)");
        RegCloseKey(hnoacc);
    }

    RegCloseKey(hfull);
    RegDeleteKey(HKEY_LOCAL_MACHINE, "Software\\SaveMe");
}

/* Section 2: KCB cache -- a close/reopen tight loop must resolve via the cache
 * on > 90% of hops after warmup. */
static void test_registry_kcb_hitrate(void)
{
    HKEY hbase, hk;
    long rc;
    uint64_t h0 = 0, m0 = 0, h1 = 0, m1 = 0, hits, misses;
    int i;

    /* Open a stable base handle, then repeatedly open/close a single-component
     * child under it -- the hot HKLM\SYSTEM\Display-style pattern. */
    rc = RegCreateKeyEx(HKEY_LOCAL_MACHINE, "Software\\KcbBase", 0, NULL, 0,
                        KEY_ALL_ACCESS, NULL, &hbase, NULL);
    TEST_ASSERT(rc == ERROR_SUCCESS, "create KcbBase");
    if (rc != ERROR_SUCCESS) return;
    if (RegCreateKeyEx(hbase, "Hot", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &hk, NULL)
        == ERROR_SUCCESS)
        RegCloseKey(hk);

    /* Warm the cache once so the first cold miss is not counted. */
    if (RegOpenKeyEx(hbase, "Hot", 0, KEY_READ, &hk) == ERROR_SUCCESS)
        RegCloseKey(hk);

    reg_kcb_get_stats(&h0, &m0);
    for (i = 0; i < 1000; i++) {
        if (RegOpenKeyEx(hbase, "Hot", 0, KEY_READ, &hk) == ERROR_SUCCESS)
            RegCloseKey(hk);
    }
    reg_kcb_get_stats(&h1, &m1);

    hits   = h1 - h0;
    misses = m1 - m0;
    TEST_ASSERT(hits + misses >= 1000, "KCB counters advanced over the loop");
    /* > 90% hit rate: hits*10 > (hits+misses)*9. */
    TEST_ASSERT(hits * 10 > (hits + misses) * 9,
                "KCB hot-key hit rate exceeds 90%");

    RegCloseKey(hbase);
    RegDeleteTree(HKEY_LOCAL_MACHINE, "Software\\KcbBase");
}

/* Section 2: RegRenameKey rejects a new name containing a path separator (a
 * literal '\' would corrupt the namespace -- unreachable/undeletable by name). */
static void test_registry_rename_separator(void)
{
    HKEY hk;
    long rc;

    rc = RegCreateKeyEx(HKEY_LOCAL_MACHINE, "Software\\SepRen", 0, NULL, 0,
                        KEY_ALL_ACCESS, NULL, &hk, NULL);
    TEST_ASSERT(rc == ERROR_SUCCESS, "create SepRen");
    if (rc == ERROR_SUCCESS) RegCloseKey(hk);

    rc = RegRenameKey(HKEY_LOCAL_MACHINE, "Software\\SepRen", "Bad\\Name");
    TEST_ASSERT(rc == ERROR_INVALID_PARAMETER, "rename to name with '\\' rejected");

    /* A hive root (direct child of HKLM such as SYSTEM/SOFTWARE) cannot be
     * renamed -- the hive table maps it by fixed name. */
    rc = RegRenameKey(HKEY_LOCAL_MACHINE, "SYSTEM", "SYSTEM_RENAMED");
    TEST_ASSERT(rc == ERROR_ACCESS_DENIED, "rename of hive root SYSTEM rejected");

    /* The HKCR backing key HKLM\SOFTWARE\Classes cannot be renamed either --
     * reg_hkcr_locked finds it by name, so a rename would break HKCR. */
    rc = RegRenameKey(HKEY_LOCAL_MACHINE, "SOFTWARE\\Classes", "Classes2");
    TEST_ASSERT(rc == ERROR_ACCESS_DENIED, "rename of HKLM\\SOFTWARE\\Classes rejected");
    {
        /* HKCR still resolves after the rejected rename. */
        HKEY hcr;
        rc = RegCreateKeyEx(HKEY_CLASSES_ROOT, "SepRenHkcrProbe", 0, NULL, 0,
                            KEY_ALL_ACCESS, NULL, &hcr, NULL);
        TEST_ASSERT(rc == ERROR_SUCCESS, "HKCR still resolves after Classes rename attempt");
        if (rc == ERROR_SUCCESS) RegCloseKey(hcr);
        RegDeleteTree(HKEY_CLASSES_ROOT, "SepRenHkcrProbe");
    }

    RegDeleteKey(HKEY_LOCAL_MACHINE, "Software\\SepRen");
}

/* Section 2: NtRenameKey reports a sibling-name collision as a collision
 * (STATUS_OBJECT_NAME_COLLISION), not STATUS_ACCESS_DENIED. */
static void test_nt_rename_key_collision(void)
{
    OBJECT_ATTRIBUTES oa;
    UNICODE_STRING us;
    UNICODE_STRING new_name_us;
    HANDLE ha = INVALID_HANDLE_VALUE, hb = INVALID_HANDLE_VALUE;
    NTSTATUS status;
    const char *new_name = "NtRenColB";

    build_oa(&oa, &us, "\\Registry\\Machine\\Software\\NtRenColA");
    status = create_key(&ha, &oa);
    TEST_ASSERT(NT_SUCCESS(status), "NtCreateKey A");
    if (!NT_SUCCESS(status)) return;

    build_oa(&oa, &us, "\\Registry\\Machine\\Software\\NtRenColB");
    status = create_key(&hb, &oa);
    TEST_ASSERT(NT_SUCCESS(status), "NtCreateKey B");

    /* Rename A -> "NtRenColB": a different sibling already holds that name. */
    new_name_us.Buffer = (uint16_t *)(uintptr_t)new_name;
    new_name_us.Length = 9;
    new_name_us.MaximumLength = 10;
    status = ssdt_dispatch(SSDT_NtRenameKey, (uint64_t)(uintptr_t)ha,
                           (uint64_t)(uintptr_t)&new_name_us, 0, 0, 0, 0);
    TEST_ASSERT(status == STATUS_OBJECT_NAME_COLLISION,
                "NtRenameKey sibling collision -> OBJECT_NAME_COLLISION");

    if (ha != INVALID_HANDLE_VALUE)
        ssdt_dispatch(SSDT_NtDeleteKey, (uint64_t)(uintptr_t)ha, 0, 0, 0, 0, 0);
    if (hb != INVALID_HANDLE_VALUE)
        ssdt_dispatch(SSDT_NtDeleteKey, (uint64_t)(uintptr_t)hb, 0, 0, 0, 0, 0);
}

/* ---- Section 3: change-notification callback engine ---- */

static uint32_t s_notify_fires;
static uint32_t s_notify_last_change;
static char     s_notify_last_value[64];

static void notify_test_cb(const char *key_path, uint32_t change_type,
                           const char *value_name, void *ctx)
{
    (void)key_path; (void)ctx;
    s_notify_fires++;
    s_notify_last_change = change_type;
    s_notify_last_value[0] = '\0';
    if (value_name) {
        uint32_t i = 0;
        while (value_name[i] && i < sizeof(s_notify_last_value) - 1) {
            s_notify_last_value[i] = value_name[i];
            i++;
        }
        s_notify_last_value[i] = '\0';
    }
}

static int notify_streq(const char *a, const char *b)
{
    uint32_t i = 0;
    while (a[i] && b[i]) { if (a[i] != b[i]) return 0; i++; }
    return a[i] == b[i];
}

/* Basic value-change notification + value_name delivery + unregister. */
static void test_registry_notify_basic(void)
{
    HKEY hk;
    uint64_t id; uint32_t val = 1920;
    long rc;

    rc = RegCreateKeyEx(HKEY_LOCAL_MACHINE, "Software\\NotifyBasic", 0, NULL, 0,
                        KEY_ALL_ACCESS, NULL, &hk, NULL);
    TEST_ASSERT(rc == ERROR_SUCCESS, "create NotifyBasic");
    if (rc != ERROR_SUCCESS) return;

    s_notify_fires = 0;
    id = reg_notify_register(hk, REG_NOTIFY_CHANGE_LAST_SET, 0, notify_test_cb, NULL, 0);
    TEST_ASSERT(id != 0, "reg_notify_register returns a valid id");

    RegSetValueEx(hk, "Width", 0, REG_DWORD, (const uint8_t *)&val, sizeof(val));
    TEST_ASSERT(s_notify_fires == 1, "LAST_SET watcher fired once on RegSetValueEx");
    TEST_ASSERT(s_notify_last_change == REG_NOTIFY_CHANGE_LAST_SET, "change_type is LAST_SET");
    TEST_ASSERT(notify_streq(s_notify_last_value, "Width"), "value_name delivered as Width");

    /* A NAME-only filter must NOT fire on a value change. */
    rc = RegUnregisterNotify(id);
    TEST_ASSERT(rc == ERROR_SUCCESS, "RegUnregisterNotify succeeds");
    s_notify_fires = 0;
    RegSetValueEx(hk, "Width", 0, REG_DWORD, (const uint8_t *)&val, sizeof(val));
    TEST_ASSERT(s_notify_fires == 0, "no fire after unregister");

    RegCloseKey(hk);
    RegDeleteTree(HKEY_LOCAL_MACHINE, "Software\\NotifyBasic");
}

/* Subtree vs non-subtree scope. */
static void test_registry_notify_subtree(void)
{
    HKEY hpar, hchild;
    uint64_t idsub, idflat; uint32_t val = 7;

    if (RegCreateKeyEx(HKEY_LOCAL_MACHINE, "Software\\NotifyPar", 0, NULL, 0,
                       KEY_ALL_ACCESS, NULL, &hpar, NULL) != ERROR_SUCCESS)
        return;
    if (RegCreateKeyEx(hpar, "Child", 0, NULL, 0, KEY_ALL_ACCESS, NULL,
                       &hchild, NULL) != ERROR_SUCCESS) { RegCloseKey(hpar); return; }

    idsub  = reg_notify_register(hpar, REG_NOTIFY_CHANGE_LAST_SET, 1, notify_test_cb, NULL, 0);
    /* A second, non-subtree watcher on the parent must not fire for a child change. */
    idflat = reg_notify_register(hpar, REG_NOTIFY_CHANGE_LAST_SET, 0, notify_test_cb, NULL, 0);
    TEST_ASSERT(idsub != 0 && idflat != 0, "both watchers registered");

    s_notify_fires = 0;
    RegSetValueEx(hchild, "V", 0, REG_DWORD, (const uint8_t *)&val, sizeof(val));
    TEST_ASSERT(s_notify_fires == 1, "only the subtree watcher fires for a child change");

    RegUnregisterNotify(idsub);
    RegUnregisterNotify(idflat);
    RegCloseKey(hchild);
    RegCloseKey(hpar);
    RegDeleteTree(HKEY_LOCAL_MACHINE, "Software\\NotifyPar");
}

/* Coalescing suppresses a rapid second fire within the window. */
static void test_registry_notify_coalesce(void)
{
    HKEY hk;
    uint64_t id; uint32_t val = 0;

    if (RegCreateKeyEx(HKEY_LOCAL_MACHINE, "Software\\NotifyCoal", 0, NULL, 0,
                       KEY_ALL_ACCESS, NULL, &hk, NULL) != ERROR_SUCCESS)
        return;
    /* Very large window so the two back-to-back writes land in one window. */
    id = reg_notify_register(hk, REG_NOTIFY_CHANGE_LAST_SET, 0, notify_test_cb, NULL,
                             1000000000ULL);
    TEST_ASSERT(id != 0, "coalescing watcher registered");
    s_notify_fires = 0;
    RegSetValueEx(hk, "A", 0, REG_DWORD, (const uint8_t *)&val, sizeof(val));
    RegSetValueEx(hk, "A", 0, REG_DWORD, (const uint8_t *)&val, sizeof(val));
    TEST_ASSERT(s_notify_fires == 1, "coalesced: two rapid writes fire once");

    RegUnregisterNotify(id);
    RegCloseKey(hk);
    RegDeleteTree(HKEY_LOCAL_MACHINE, "Software\\NotifyCoal");
}

/* NAME notification on sub-key create/delete; cleanup on delete leaves no fire. */
static void test_registry_notify_name(void)
{
    HKEY hpar, hchild;
    uint64_t id;

    if (RegCreateKeyEx(HKEY_LOCAL_MACHINE, "Software\\NotifyName", 0, NULL, 0,
                       KEY_ALL_ACCESS, NULL, &hpar, NULL) != ERROR_SUCCESS)
        return;
    id = reg_notify_register(hpar, REG_NOTIFY_CHANGE_NAME, 0, notify_test_cb, NULL, 0);
    TEST_ASSERT(id != 0, "NAME watcher registered");

    s_notify_fires = 0;
    if (RegCreateKeyEx(hpar, "Sub", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &hchild, NULL)
        == ERROR_SUCCESS)
        RegCloseKey(hchild);
    TEST_ASSERT(s_notify_fires == 1, "NAME watcher fires on sub-key create");
    TEST_ASSERT(s_notify_last_change == REG_NOTIFY_CHANGE_NAME, "change_type is NAME");

    s_notify_fires = 0;
    RegDeleteKey(hpar, "Sub");
    TEST_ASSERT(s_notify_fires == 1, "NAME watcher fires on sub-key delete");

    RegUnregisterNotify(id);
    RegCloseKey(hpar);
    RegDeleteTree(HKEY_LOCAL_MACHINE, "Software\\NotifyName");
}

/* Deleting the watched key tears down its watchers (no fire, no stale slot). */
static void test_registry_notify_cleanup_on_delete(void)
{
    HKEY hpar, hk;
    uint64_t id; uint32_t val = 1;

    if (RegCreateKeyEx(HKEY_LOCAL_MACHINE, "Software\\NotifyDel", 0, NULL, 0,
                       KEY_ALL_ACCESS, NULL, &hpar, NULL) != ERROR_SUCCESS)
        return;
    if (RegCreateKeyEx(hpar, "Victim", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &hk, NULL)
        != ERROR_SUCCESS) { RegCloseKey(hpar); return; }

    id = reg_notify_register(hk, REG_NOTIFY_CHANGE_LAST_SET, 0, notify_test_cb, NULL, 0);
    TEST_ASSERT(id != 0, "victim watcher registered");
    RegCloseKey(hk);

    RegDeleteKey(hpar, "Victim");
    /* The watcher was torn down by the delete; unregister now reports not-found. */
    TEST_ASSERT(RegUnregisterNotify(id) == ERROR_FILE_NOT_FOUND,
                "watcher slot freed by key delete");

    RegCloseKey(hpar);
    RegDeleteTree(HKEY_LOCAL_MACHINE, "Software\\NotifyDel");
    (void)val;
}

/* Deep-path notification: a deep key must build its callback path iteratively
 * (no per-level recursion) without exhausting the kernel stack. */
static void test_registry_notify_deep_path(void)
{
    HKEY hk;
    uint64_t id; uint32_t val = 3;
    /* ~40 components -- a recursive path builder would risk the kernel stack. */
    const char *deep =
        "Software\\d0\\d1\\d2\\d3\\d4\\d5\\d6\\d7\\d8\\d9\\d10\\d11\\d12\\d13"
        "\\d14\\d15\\d16\\d17\\d18\\d19\\d20\\d21\\d22\\d23\\d24\\d25\\d26\\d27"
        "\\d28\\d29\\d30\\d31\\d32\\d33\\d34\\d35\\d36\\d37\\d38";

    if (RegCreateKeyEx(HKEY_LOCAL_MACHINE, deep, 0, NULL, 0, KEY_ALL_ACCESS,
                       NULL, &hk, NULL) != ERROR_SUCCESS)
        return;
    id = reg_notify_register(hk, REG_NOTIFY_CHANGE_LAST_SET, 0, notify_test_cb, NULL, 0);
    TEST_ASSERT(id != 0, "deep-key watcher registered");
    s_notify_fires = 0;
    RegSetValueEx(hk, "V", 0, REG_DWORD, (const uint8_t *)&val, sizeof(val));
    TEST_ASSERT(s_notify_fires == 1, "deep-path notification fires without stack overflow");

    RegUnregisterNotify(id);
    RegCloseKey(hk);
    RegDeleteTree(HKEY_LOCAL_MACHINE, "Software\\d0");
}

static char s_notify_path[REG_MAX_PATH];

static void notify_path_cb(const char *key_path, uint32_t change_type, const char *value_name, void *ctx)
{
    (void)change_type; (void)value_name; (void)ctx;
    strncpy(s_notify_path, key_path, sizeof(s_notify_path) - 1u);
}

/* A path longer than REG_MAX_PATH is told by its end, which is all that fits. */
static void test_registry_notify_long_path(void)
{
    static char path[4 + 2 * (REG_MAX_KEY_NAME + 1) + 2];
    uint32_t n, val = 1, i;
    HKEY hk = (HKEY)0;
    uint64_t id;

    __builtin_memcpy(path, "Top\\", 4);
    for (i = 4; i < 4u + 2u * (REG_MAX_KEY_NAME + 1u); i++)
        path[i] = 'p';
    path[4u + REG_MAX_KEY_NAME] = path[i - 1u] = '\\';
    path[i] = 'z';
    path[3u + REG_MAX_KEY_NAME] = 'q';
    TEST_ASSERT_EQ(RegCreateKeyEx(HKEY_LOCAL_MACHINE, path, 0, NULL, 0, KEY_ALL_ACCESS, NULL, &hk, NULL),
                   ERROR_SUCCESS, "two names of full length, and one of one letter");
    id = reg_notify_register(hk, REG_NOTIFY_CHANGE_LAST_SET, 0, notify_path_cb, NULL, 0);
    (void)RegSetValueEx(hk, "V", 0, REG_DWORD, (const uint8_t *)&val, sizeof(val));
    n = (uint32_t)strlen(s_notify_path);
    TEST_ASSERT_EQ(n, REG_MAX_PATH - 1u, "the path told is as long as there is room for");
    TEST_ASSERT(n && strcmp(s_notify_path, path + strlen(path) - n) == 0, "and is the end of the key's");
    (void)RegUnregisterNotify(id);
    (void)RegCloseKey(hk);
    (void)RegDeleteTree(HKEY_LOCAL_MACHINE, "Top");
}

/* Re-entrant callback that writes the watched key -- must terminate (bounded by
 * REG_NOTIFY_MAX_ROUNDS), and is never called inside itself. */
static HKEY  s_reentrant_key;
static void notify_reentrant_cb(const char *key_path, uint32_t change_type,
                                const char *value_name, void *ctx)
{
    uint32_t v = 1;
    (void)key_path; (void)change_type; (void)value_name; (void)ctx;
    s_notify_fires++;
    /* Told in the next round. */
    RegSetValueEx(s_reentrant_key, "R", 0, REG_DWORD, (const uint8_t *)&v, sizeof(v));
}

static void test_registry_notify_reentrant(void)
{
    HKEY hk;
    uint64_t id; uint32_t val = 1;

    if (RegCreateKeyEx(HKEY_LOCAL_MACHINE, "Software\\NotifyReent", 0, NULL, 0,
                       KEY_ALL_ACCESS, NULL, &hk, NULL) != ERROR_SUCCESS)
        return;
    s_reentrant_key = hk;
    id = reg_notify_register(hk, REG_NOTIFY_CHANGE_LAST_SET, 0, notify_reentrant_cb, NULL, 0);
    TEST_ASSERT(id != 0, "reentrant watcher registered");
    s_notify_fires = 0;
    RegSetValueEx(hk, "R", 0, REG_DWORD, (const uint8_t *)&val, sizeof(val));
    TEST_ASSERT_EQ(s_notify_fires, 4, "a callback that always writes is called in four rounds");

    RegUnregisterNotify(id);
    RegCloseKey(hk);
    RegDeleteTree(HKEY_LOCAL_MACHINE, "Software\\NotifyReent");
}

/* Multi-component create: a NAME watcher on an EXISTING parent must see the
 * first new component created directly under it (not only the deepest parent). */
static void test_registry_notify_multicomponent(void)
{
    HKEY hpar, hk;
    uint64_t id;

    if (RegCreateKeyEx(HKEY_LOCAL_MACHINE, "Software\\NotifyMC", 0, NULL, 0,
                       KEY_ALL_ACCESS, NULL, &hpar, NULL) != ERROR_SUCCESS)
        return;
    id = reg_notify_register(hpar, REG_NOTIFY_CHANGE_NAME, 0, notify_test_cb, NULL, 0);
    TEST_ASSERT(id != 0, "multi-component NAME watcher registered");
    s_notify_fires = 0;
    /* Creates A (under NotifyMC), then B under A, then C under B. */
    if (RegCreateKeyEx(hpar, "A\\B\\C", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &hk, NULL)
        == ERROR_SUCCESS)
        RegCloseKey(hk);
    TEST_ASSERT(s_notify_fires >= 1,
                "parent NAME watcher sees the first new component of a deep create");

    RegUnregisterNotify(id);
    RegCloseKey(hpar);
    RegDeleteTree(HKEY_LOCAL_MACHINE, "Software\\NotifyMC");
}

/* RegDeleteTree (recursive delete API) must fire NAME on the affected parent. */
static void test_registry_notify_deletetree(void)
{
    HKEY hpar, hk;
    uint64_t idsub, idflat;

    if (RegCreateKeyEx(HKEY_LOCAL_MACHINE, "Software\\NotifyDT", 0, NULL, 0,
                       KEY_ALL_ACCESS, NULL, &hpar, NULL) != ERROR_SUCCESS)
        return;
    if (RegCreateKeyEx(hpar, "Sub\\Leaf", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &hk, NULL)
        == ERROR_SUCCESS)
        RegCloseKey(hk);

    /* Subtree watcher on the parent sees a RegDeleteTree(parent, "Sub"). */
    idsub = reg_notify_register(hpar, REG_NOTIFY_CHANGE_NAME, 1, notify_test_cb, NULL, 0);
    TEST_ASSERT(idsub != 0, "deletetree subtree watcher registered");
    s_notify_fires = 0;
    RegDeleteTree(hpar, "Sub");
    TEST_ASSERT(s_notify_fires >= 1, "RegDeleteTree(parent, subkey) fires NAME");
    RegUnregisterNotify(idsub);

    /* Non-subtree watcher on the parent sees a RegDeleteTree(parent, NULL) clear. */
    if (RegCreateKeyEx(hpar, "C1", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &hk, NULL)
        == ERROR_SUCCESS)
        RegCloseKey(hk);
    idflat = reg_notify_register(hpar, REG_NOTIFY_CHANGE_NAME, 0, notify_test_cb, NULL, 0);
    s_notify_fires = 0;
    RegDeleteTree(hpar, NULL);
    TEST_ASSERT(s_notify_fires >= 1, "RegDeleteTree(parent, NULL) fires NAME on the clear");
    RegUnregisterNotify(idflat);

    RegCloseKey(hpar);
    RegDeleteTree(HKEY_LOCAL_MACHINE, "Software\\NotifyDT");
}

/* Rename fires NAME on the parent. */
static void test_registry_notify_rename(void)
{
    HKEY hpar, hk;
    uint64_t id;

    if (RegCreateKeyEx(HKEY_LOCAL_MACHINE, "Software\\NotifyRen", 0, NULL, 0,
                       KEY_ALL_ACCESS, NULL, &hpar, NULL) != ERROR_SUCCESS)
        return;
    if (RegCreateKeyEx(hpar, "Old", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &hk, NULL)
        == ERROR_SUCCESS)
        RegCloseKey(hk);
    id = reg_notify_register(hpar, REG_NOTIFY_CHANGE_NAME, 0, notify_test_cb, NULL, 0);
    TEST_ASSERT(id != 0, "rename NAME watcher registered");
    s_notify_fires = 0;
    RegRenameKey(hpar, "Old", "New");
    TEST_ASSERT(s_notify_fires >= 1, "RegRenameKey fires NAME on the parent");

    RegUnregisterNotify(id);
    RegCloseKey(hpar);
    RegDeleteTree(HKEY_LOCAL_MACHINE, "Software\\NotifyRen");
}

/* A callback that unregisters the next watcher AND re-registers a replacement on
 * the same key (pool-slot reuse) must not corrupt the walk or spin. */
static uint64_t s_mutation_victim;
static HKEY     s_mutation_key;
static uint64_t s_mutation_readd;
static void notify_mutation_cb(const char *key_path, uint32_t change_type,
                               const char *value_name, void *ctx)
{
    (void)key_path; (void)change_type; (void)value_name; (void)ctx;
    s_notify_fires++;
    if (s_mutation_victim) {
        /* Unregister the later sibling, then re-register on the SAME key -- the
         * new watcher reuses the freed pool slot but gets a new watcher_id. */
        RegUnregisterNotify(s_mutation_victim);
        s_mutation_victim = 0;
        s_mutation_readd = reg_notify_register(s_mutation_key, REG_NOTIFY_CHANGE_LAST_SET,
                                               0, notify_test_cb, NULL, 0);
    }
}

static void test_registry_notify_callback_mutation(void)
{
    HKEY hk;
    uint64_t idvictim, idmut; uint32_t val = 1;

    if (RegCreateKeyEx(HKEY_LOCAL_MACHINE, "Software\\NotifyMut", 0, NULL, 0,
                       KEY_ALL_ACCESS, NULL, &hk, NULL) != ERROR_SUCCESS)
        return;
    /* Register the victim FIRST, the mutating watcher SECOND: head-insertion
     * makes the mutating watcher fire first and remove/replace the victim. */
    idvictim = reg_notify_register(hk, REG_NOTIFY_CHANGE_LAST_SET, 0, notify_test_cb, NULL, 0);
    idmut    = reg_notify_register(hk, REG_NOTIFY_CHANGE_LAST_SET, 0, notify_mutation_cb, NULL, 0);
    TEST_ASSERT(idvictim != 0 && idmut != 0, "mutation-test watchers registered");
    s_mutation_victim = idvictim;
    s_mutation_key    = hk;
    s_mutation_readd  = 0;
    s_notify_fires    = 0;
    RegSetValueEx(hk, "V", 0, REG_DWORD, (const uint8_t *)&val, sizeof(val));
    /* Exactly one fire: only the mutating watcher runs; the removed victim never
     * fires, and the same-key replacement (new id) is NOT followed/fired during
     * this dispatch -- the walk stops safely at the reused slot. */
    TEST_ASSERT(s_notify_fires == 1,
                "callback unregister+same-key re-register fires once, no wrong/duplicate watcher");

    if (s_mutation_readd) RegUnregisterNotify(s_mutation_readd);
    RegUnregisterNotify(idmut);
    RegCloseKey(hk);
    RegDeleteTree(HKEY_LOCAL_MACHINE, "Software\\NotifyMut");
}

/* RegDeleteTree(parent, NULL) on a value-only base fires LAST_SET. */
static void test_registry_notify_deletetree_values(void)
{
    HKEY hk;
    uint64_t id; uint32_t val = 9;

    if (RegCreateKeyEx(HKEY_LOCAL_MACHINE, "Software\\NotifyDTV", 0, NULL, 0,
                       KEY_ALL_ACCESS, NULL, &hk, NULL) != ERROR_SUCCESS)
        return;
    RegSetValueEx(hk, "OnlyVal", 0, REG_DWORD, (const uint8_t *)&val, sizeof(val));
    id = reg_notify_register(hk, REG_NOTIFY_CHANGE_LAST_SET, 0, notify_test_cb, NULL, 0);
    TEST_ASSERT(id != 0, "value-clear watcher registered");
    s_notify_fires = 0;
    RegDeleteTree(hk, NULL);   /* clears the value-only base */
    TEST_ASSERT(s_notify_fires >= 1, "RegDeleteTree(NULL) value-only clear fires LAST_SET");

    RegUnregisterNotify(id);
    RegCloseKey(hk);
    RegDeleteTree(HKEY_LOCAL_MACHINE, "Software\\NotifyDTV");
}

/* Each watcher hears once of each kind of change a call made, wherever below it that
 * was: a copy into a key that was there, and a clear that takes keys and values. */
static void test_registry_notify_every_change(void)
{
    static const uint8_t one = 1;
    HKEY base = (HKEY)0, k = (HKEY)0;
    uint64_t name, set, in;

    (void)RegCreateKeyEx(HKEY_LOCAL_MACHINE, "Software\\NotifyAll\\Src\\Kid", 0, NULL, 0, KEY_ALL_ACCESS,
                         NULL, &k, NULL);
    (void)RegSetValueEx(k, "V", 0, REG_BINARY, &one, 1);
    (void)RegCloseKey(k);
    (void)RegCreateKeyEx(HKEY_LOCAL_MACHINE, "Software\\NotifyAll\\Dst\\Kid", 0, NULL, 0, KEY_ALL_ACCESS,
                         NULL, &k, NULL);
    in = reg_notify_register(k, REG_NOTIFY_CHANGE_LAST_SET, 0, notify_test_cb, NULL, 0);
    (void)RegCloseKey(k);
    TEST_ASSERT_EQ(RegOpenKeyEx(HKEY_LOCAL_MACHINE, "Software\\NotifyAll\\Dst", 0, KEY_ALL_ACCESS, &base),
                   ERROR_SUCCESS, "a key to copy into");
    s_notify_fires = 0;
    TEST_ASSERT_EQ(RegCopyTree(HKEY_LOCAL_MACHINE, "Software\\NotifyAll\\Src", base), ERROR_SUCCESS,
                   "a tree is copied");
    TEST_ASSERT_EQ(s_notify_fires, 1, "a watcher of a key below that was there hears of its value");
    (void)RegUnregisterNotify(in);

    name = reg_notify_register(base, REG_NOTIFY_CHANGE_NAME, 0, notify_test_cb, NULL, 0);
    (void)RegSetValueEx(base, "V", 0, REG_BINARY, &one, 1);
    s_notify_fires = 0;
    TEST_ASSERT_EQ(RegDeleteTree(base, NULL), ERROR_SUCCESS, "the key is cleared");
    TEST_ASSERT_EQ(s_notify_fires, 1, "a watcher of names hears of it");
    (void)RegUnregisterNotify(name);
    (void)RegCreateKeyEx(base, "Kid", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, NULL);
    (void)RegCloseKey(k);
    (void)RegSetValueEx(base, "V", 0, REG_BINARY, &one, 1);
    set = reg_notify_register(base, REG_NOTIFY_CHANGE_LAST_SET, 0, notify_test_cb, NULL, 0);
    s_notify_fires = 0;
    (void)RegDeleteTree(base, NULL);
    TEST_ASSERT_EQ(s_notify_fires, 1, "and so does one of values");
    (void)RegUnregisterNotify(set);
    (void)RegCloseKey(base);
    (void)RegDeleteTree(HKEY_LOCAL_MACHINE, "Software\\NotifyAll");
}

/* A value is found through the index: one name compared for each, however many the
 * key holds and however alike their names begin. */
static const char *many_value_name(uint32_t n)
{
    static char name[] = "AValueWhoseNameBeginsLikeEveryOther000";
    uint32_t at;

    for (at = sizeof(name) - 2u; at > sizeof(name) - 5u; at--, n /= 10u)
        name[at] = (char)('0' + n % 10u);
    return name;
}

#define MANY_VALUES 200u

/* How many of the values are not as they should be: there with their number, or gone
 * where `every` divides the number. */
static uint32_t many_values_wrong(HKEY k, uint32_t every)
{
    uint32_t n, wrong = 0;

    for (n = 0; n < MANY_VALUES; n++) {
        uint32_t got = 0, size = sizeof(got), type;
        long rc = RegQueryValueEx(k, many_value_name(n), NULL, &type, (uint8_t *)&got, &size);

        wrong += every && n % every == 0 ? rc != ERROR_FILE_NOT_FOUND : rc != ERROR_SUCCESS || got != n;
    }
    return wrong;
}

static void test_registry_value_index(void)
{
    uint32_t mark = reg_values_used(), n, wrong = 0, left = 0;
    HKEY k = (HKEY)0;

    if (RegCreateKeyEx(HKEY_LOCAL_MACHINE, "Software\\ManyValues", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, NULL) !=
        ERROR_SUCCESS) {
        TEST_ASSERT(0, "a key");
        return;
    }
    (void)registry_test_value_compares();
    for (n = 0; n < MANY_VALUES; n++)
        wrong += RegSetValueEx(k, many_value_name(n), 0, REG_DWORD, (const uint8_t *)&n, 4) != ERROR_SUCCESS;
    TEST_ASSERT_EQ(wrong, 0u, "two hundred values are set");
    TEST_ASSERT(registry_test_value_compares() <= MANY_VALUES + 8u, "comparing few");
    TEST_ASSERT_EQ(many_values_wrong(k, 0), 0u, "every value is found");
    TEST_ASSERT(registry_test_value_compares() <= MANY_VALUES + 8u, "comparing one name each");
    TEST_ASSERT_EQ(RegDeleteValue(k, "avaluewhosenamebeginslikeeveryother000"), ERROR_SUCCESS, "one goes, in any case");
    for (n = 3; n < MANY_VALUES; n += 3u)
        wrong += RegDeleteValue(k, many_value_name(n)) != ERROR_SUCCESS;
    TEST_ASSERT_EQ(wrong, 0u, "and every third");
    TEST_ASSERT_EQ(many_values_wrong(k, 3u), 0u, "those are gone, and every other is still found");
    for (; left < MANY_VALUES; left++) {
        char name[64];
        uint32_t len = sizeof(name);

        if (RegEnumValue(k, left, name, &len, NULL, NULL, NULL, NULL) != ERROR_SUCCESS)
            break;
    }
    TEST_ASSERT_EQ(left, MANY_VALUES - (MANY_VALUES + 2u) / 3u, "and listed");
    for (n = 0; n < MANY_VALUES; n += 3u)
        wrong += RegSetValueEx(k, many_value_name(n), 0, REG_DWORD, (const uint8_t *)&n, 4) != ERROR_SUCCESS;
    TEST_ASSERT(wrong == 0 && many_values_wrong(k, 0) == 0, "and all are there again when they are set again");
    (void)RegCloseKey(k);
    (void)RegDeleteTree(HKEY_LOCAL_MACHINE, "Software\\ManyValues");
    (void)registry_test_value_pool_swap(mark);
}

/* A string is given with its end, or both of a list's, however it was stored: what is
 * stored, and the size it is given with as a string and as a list. */
static void test_registry_string_ends(void)
{
    static const struct { const char *data; uint32_t len, string, list; } form[] = {
        { "", 0, 1, 2 },           { "\0", 1, 1, 2 },       { "\0\0", 2, 2, 2 },
        { "A", 1, 2, 3 },          { "A\0", 2, 2, 3 },      { "A\0\0", 3, 3, 3 },
        { "A\0B", 3, 4, 5 },       { "A\0B\0", 4, 4, 5 },   { "A\0B\0\0", 5, 5, 5 },
        { (const char *)0, REG_MAX_VALUE_SIZE, REG_MAX_VALUE_SIZE + 1u, REG_MAX_VALUE_SIZE + 2u },
    };
    static const uint32_t types[] = { REG_SZ, REG_EXPAND_SZ, REG_MULTI_SZ };
    static char full[REG_MAX_VALUE_SIZE], want[REG_MAX_VALUE_SIZE + 8u], got[REG_MAX_VALUE_SIZE + 8u];
    HKEY k = (HKEY)0;
    uint32_t f, t, room;

    __builtin_memset(full, 'f', sizeof(full));
    (void)RegCreateKeyEx(HKEY_LOCAL_MACHINE, "Software\\Ends", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, NULL);
    for (f = 0; f < sizeof(form) / sizeof(form[0]); f++) {
        const char *data = form[f].data ? form[f].data : full;

        for (t = 0; t < 3u; t++) {
            uint32_t need = types[t] == REG_MULTI_SZ ? form[f].list : form[f].string, size = 0, type = 0, wrong = 0;

            (void)RegSetValueEx(k, "V", 0, types[t], (const uint8_t *)data, form[f].len);
            wrong += RegGetValue(k, NULL, "V", RRF_NOEXPAND, &type, NULL, &size) != ERROR_SUCCESS || size != need ||
                     type != types[t];
            for (room = need - 1u; room <= need + 1u; room++) {
                int fits = room >= need;

                /* What it must hold after: the value and its ends, or what it held. */
                __builtin_memset(want, 'x', sizeof(want));
                __builtin_memset(got, 'x', sizeof(got));
                if (fits) {
                    __builtin_memset(want, 0, need);
                    __builtin_memcpy(want, data, form[f].len);
                }
                size = room;
                wrong += RegGetValue(k, NULL, "V", RRF_NOEXPAND, &type, got, &size) !=
                             (fits ? ERROR_SUCCESS : ERROR_MORE_DATA) ||
                         size != need || __builtin_memcmp(got, want, sizeof(got)) != 0;
                if (types[t] == REG_MULTI_SZ || room == 0)
                    continue;
                __builtin_memset(got, 'x', sizeof(got));
                if (!fits)
                    want[0] = '\0';
                wrong += RegGetString(k, "V", got, room) != (fits ? ERROR_SUCCESS : ERROR_MORE_DATA) ||
                         __builtin_memcmp(got, want, sizeof(got)) != 0;
            }
            TEST_ASSERT_EQ(wrong, 0u, "given whole with its ends, or not at all");
        }
    }
    /* Expanded, it is the text to its first NUL, and a REG_SZ whatever the room. */
    for (f = 0; f < 3u; f++) {
        uint32_t wrong = 0;

        (void)RegSetValueEx(k, "V", 0, REG_EXPAND_SZ, (const uint8_t *)"ABC\0D", f == 2u ? 5u : 3u + f);
        for (room = 0; room <= 5u; room++) {
            uint32_t size = room, type = 0;

            __builtin_memset(got, 'x', 6);
            wrong += RegGetValue(k, NULL, "V", RRF_RT_REG_SZ, &type, room ? got : NULL, &size) !=
                         (room == 0 || room >= 4u ? ERROR_SUCCESS : ERROR_MORE_DATA) ||
                     type != REG_SZ || size != 4u || got[4] != 'x' || got[5] != 'x' ||
                     (room == 0 ? got[0] != 'x' : room >= 4u ? __builtin_memcmp(got, "ABC", 4) != 0 : got[0] != 0) ||
                     (room < 4u && got[room] != 'x');
        }
        TEST_ASSERT_EQ(wrong, 0u, "expanded it has one type and one size");
    }
    (void)RegCloseKey(k);
    (void)RegDeleteTree(HKEY_LOCAL_MACHINE, "Software\\Ends");
}

/* A level for a log source is read whole, or not taken. */
static void test_registry_log_levels(void)
{
    const char *const levels = "SYSTEM\\Logs\\Levels";
    HKEY k = (HKEY)0;

    if (klog_has_override("blk")) {
        TEST_SKIP("a level is set for this source");
        return;
    }
    (void)RegCreateKeyEx(HKEY_LOCAL_MACHINE, levels, 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, NULL);
    (void)RegSetValueEx(k, "blk", 0, REG_SZ, (const uint8_t *)"ERROR", 5);
    klog_load_levels_from_registry();
    TEST_ASSERT(klog_has_override("blk") && klog_get_level("blk") == LOG_ERROR, "a level stored with no end is taken");
    klog_remove_override("blk");
    (void)RegSetValueEx(k, "blk", 0, REG_SZ, (const uint8_t *)"ERRORERRORERRORE", 16);
    klog_load_levels_from_registry();
    TEST_ASSERT(!klog_has_override("blk"), "one that does not fit is not");
    klog_remove_override("blk");
    (void)RegDeleteValue(k, "blk");
    (void)RegCloseKey(k);
}

/* A string is given whole or not at all. */
static void test_registry_whole_strings(void)
{
    static char big[2048];
    char four[4] = { 'x', 'x', 'x', 'x' }, five[5];
    const char *const env = "System\\Environment";
    uint32_t size, type = 0, n, wrong = 0;
    HKEY k = (HKEY)0, e = (HKEY)0;
    char sixty[61];

    (void)RegCreateKeyEx(HKEY_LOCAL_MACHINE, "Software\\Whole", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, NULL);
    (void)RegCreateKeyEx(HKEY_LOCAL_MACHINE, env, 0, NULL, 0, KEY_ALL_ACCESS, NULL, &e, NULL);
    TEST_ASSERT(k != (HKEY)0 && e != (HKEY)0, "two keys");
    (void)RegSetValueEx(k, "Bare", 0, REG_SZ, (const uint8_t *)"ABCD", 4);
    (void)RegSetValueEx(k, "Ended", 0, REG_SZ, (const uint8_t *)"ABC", 4);
    TEST_ASSERT_EQ(RegGetString(k, "Bare", four, sizeof(four)), ERROR_MORE_DATA,
                   "four letters and no end do not fit in four bytes");
    TEST_ASSERT_EQ(four[0], '\0', "and no part of them is given");
    TEST_ASSERT(RegGetString(k, "Bare", five, sizeof(five)) == ERROR_SUCCESS && notify_streq(five, "ABCD"),
                "in five they do");
    TEST_ASSERT(RegGetString(k, "Ended", four, sizeof(four)) == ERROR_SUCCESS && notify_streq(four, "ABC"),
                "and three with their end fit in four");

    __builtin_memset(sixty, 'e', sizeof(sixty) - 1u);
    sixty[sizeof(sixty) - 1u] = '\0';
    (void)RegSetString(e, "RsSixty", sixty);
    __builtin_memset(big, 0, sizeof(big));
    for (n = 0; n < 20u; n++)
        __builtin_memcpy(big + n * 9u, "%RsSixty%", 9);
    (void)RegSetValueEx(k, "Grows", 0, REG_EXPAND_SZ, (const uint8_t *)big, 181u);
    size = 0;
    TEST_ASSERT_EQ(RegGetValue(k, NULL, "Grows", RRF_RT_ANY, &type, NULL, &size), ERROR_SUCCESS, "a size is asked");
    TEST_ASSERT_EQ(size, 1201u, "and is that of the whole expansion");
    size = 1200u;
    TEST_ASSERT_EQ(RegGetValue(k, NULL, "Grows", RRF_RT_ANY, &type, big, &size), ERROR_MORE_DATA,
                   "a byte less is too small");
    TEST_ASSERT_EQ(size, 1201u, "and the size is told");
    size = sizeof(big);
    TEST_ASSERT_EQ(RegGetValue(k, NULL, "Grows", RRF_RT_ANY, &type, big, &size), ERROR_SUCCESS, "and it is given");
    for (n = 0; n < 1200u; n++)
        wrong += big[n] != 'e';
    TEST_ASSERT(wrong == 0 && big[1200] == '\0' && size == 1201u && type == REG_SZ, "whole");

    /* Values of the full size, with no NUL: the text is all of them. */
    __builtin_memset(big, 'f', REG_MAX_VALUE_SIZE);
    (void)RegSetValueEx(e, "RsFull", 0, REG_SZ, (const uint8_t *)big, REG_MAX_VALUE_SIZE);
    (void)RegSetValueEx(k, "Full", 0, REG_SZ, (const uint8_t *)big, REG_MAX_VALUE_SIZE);
    __builtin_memset(big, 'g', REG_MAX_VALUE_SIZE);
    __builtin_memcpy(big, "%RsFull%", 8);
    (void)RegSetValueEx(k, "Open", 0, REG_EXPAND_SZ, (const uint8_t *)big, REG_MAX_VALUE_SIZE);
    size = 0;
    n = 2u * REG_MAX_VALUE_SIZE - 8u;
    TEST_ASSERT(RegGetValue(k, NULL, "Open", RRF_RT_ANY, &type, NULL, &size) == ERROR_SUCCESS && size == n + 1u,
                "one with no end is expanded, with a variable that has none");
    size = n;
    TEST_ASSERT(RegGetValue(k, NULL, "Open", RRF_RT_ANY, &type, big, &size) == ERROR_MORE_DATA && size == n + 1u,
                "a byte less is too small");
    TEST_ASSERT(RegGetValue(k, NULL, "Open", RRF_RT_ANY, &type, big, &size) == ERROR_SUCCESS && type == REG_SZ &&
                    big[0] == 'f' && big[REG_MAX_VALUE_SIZE - 1u] == 'f' && big[REG_MAX_VALUE_SIZE] == 'g' &&
                    big[n - 1u] == 'g' && big[n] == '\0', "and it is given whole, with an end");
    size = REG_MAX_VALUE_SIZE;
    TEST_ASSERT(RegGetValue(k, NULL, "Full", RRF_RT_REG_SZ, &type, big, &size) == ERROR_MORE_DATA &&
                    size == REG_MAX_VALUE_SIZE + 1u, "a string stored with no end asks room for one");
    TEST_ASSERT(RegGetValue(k, NULL, "Full", RRF_RT_REG_SZ, &type, big, &size) == ERROR_SUCCESS &&
                    big[REG_MAX_VALUE_SIZE - 1u] == 'f' && big[REG_MAX_VALUE_SIZE] == '\0', "and is given with it");

    size = sizeof(big);
    TEST_ASSERT(RegGetValue(k, NULL, "Grows", RRF_NOEXPAND, &type, big, &size) == ERROR_SUCCESS &&
                    type == REG_EXPAND_SZ && size == 181u && big[0] == '%', "not expanding alone asks for no type");
    TEST_ASSERT_EQ(RegGetValue(k, NULL, "Grows", RRF_RT_REG_EXPAND_SZ | RRF_NOEXPAND, &type, NULL, &size),
                   ERROR_SUCCESS, "with its own type it is given");
    TEST_ASSERT_EQ(RegGetValue(k, NULL, "Grows", RRF_RT_REG_EXPAND_SZ, &type, NULL, &size), ERROR_INVALID_PARAMETER,
                   "expanded it is never of its own type");
    TEST_ASSERT_EQ(RegGetValue(k, NULL, "Grows", RRF_RT_REG_SZ, &type, NULL, NULL), ERROR_SUCCESS, "only its type");
    TEST_ASSERT_EQ(type, REG_SZ, "which is the one it would be given as");
    TEST_ASSERT_EQ(RegGetValue(k, NULL, "Grows", RRF_RT_ANY, &type, big, NULL), ERROR_INVALID_PARAMETER,
                   "a buffer of no size is refused");
    size = sizeof(big);
    TEST_ASSERT_EQ(RegGetValue(k, NULL, "Grows", RRF_RT_REG_SZ | RRF_NOEXPAND, &type, NULL, &size),
                   ERROR_UNSUPPORTED_TYPE, "but is no plain string unless it is expanded");
    (void)RegDeleteValue(e, "RsFull");
    TEST_ASSERT_EQ(reg_expand_sz("%RsSixty%", big, 60u), 0u, "an expansion that does not fit is none");
    TEST_ASSERT_EQ(reg_expand_sz("%RsSixty%", big, 61u), 61u, "and one that does is its length");
    (void)RegDeleteValue(e, "RsSixty");
    (void)RegCloseKey(e);
    (void)RegCloseKey(k);
    (void)RegDeleteTree(HKEY_LOCAL_MACHINE, "Software\\Whole");
}

static uint32_t stop_record_value(const char *name)
{
    uint32_t v = 0, size = sizeof(v), type = 0;

    (void)RegReadKeyValue(HKEY_LOCAL_MACHINE, "SYSTEM\\LastBugCheck", name, &type, (uint8_t *)&v, &size);
    return v;
}

/* What stopped the system is recorded, and a lock that is never let go does not stop
 * the stop screen: the record is left out. */
static void test_registry_stop_record(void)
{
    const uint64_t params[4] = { 0x11u, 0x22u, 0x33u, 0x144444444ULL };
    uint64_t flags;
    uint32_t v = 0;

    flags = local_irq_save();
    registry_record_stop(0xABCDu, params, 1u);
    v = (uint32_t)irqs_enabled();
    local_irq_restore(flags);
    TEST_ASSERT_EQ(v, 0u, "a caller with interrupts off keeps them off");
    registry_record_stop(0xABCDu, params, 1u);
    TEST_ASSERT(stop_record_value("Code") == 0xABCDu &&
                    stop_record_value("Param1") == 0x11u &&
                    stop_record_value("Param4") == 0x44444444u,
                "the code and its parameters are kept");
    TEST_ASSERT_EQ(registry_test_stop_interruptible(), 0u, "written with interrupts off");
    TEST_ASSERT(irqs_enabled(), "which are on again after");
    flags = registry_test_lock();
    registry_record_stop(0xFFFFu, params, 1u);
    registry_test_unlock(flags);
    v = stop_record_value("Code");
    TEST_ASSERT_EQ(v, 0xABCDu, "with the lock held it writes nothing, and comes back");
    (void)RegDeleteTree(HKEY_LOCAL_MACHINE, "SYSTEM\\LastBugCheck");
}

/* The NT services work on the key a handle is open on: its name and counts in one
 * answer, a predefined key by its real name, and no delete of one with keys below. */
static void test_nt_key_by_handle(void)
{
    uint8_t buf[sizeof(KEY_BASIC_INFORMATION) + 64u];
    KEY_BASIC_INFORMATION *info = (KEY_BASIC_INFORMATION *)buf;
    uint32_t len = 0;
    static char longer[REG_MAX_VALUE_NAME + 2];
    UNICODE_STRING us = {0};
    HKEY k = (HKEY)0, kid = (HKEY)0, next[2] = { (HKEY)0, (HKEY)0 };

    TEST_ASSERT_EQ((uint32_t)ssdt_dispatch(SSDT_NtQueryKey, (uint64_t)(uintptr_t)HKEY_CLASSES_ROOT, KeyBasicInformation,
                                           (uint64_t)(uintptr_t)buf, sizeof(buf), (uint64_t)(uintptr_t)&len, 0),
                   (uint32_t)STATUS_SUCCESS, "HKCR is asked its name");
    TEST_ASSERT(info->NameLength == 7u && ((const char *)info->Name)[0] == 'C', "which is Classes");
    (void)RegCreateKeyEx(HKEY_LOCAL_MACHINE, "Software\\ByHandle\\Kid", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &kid, NULL);
    (void)RegOpenKeyEx(HKEY_LOCAL_MACHINE, "Software\\ByHandle", 0, KEY_ALL_ACCESS, &k);
    TEST_ASSERT_EQ((uint32_t)ssdt_dispatch(SSDT_NtDeleteKey, (uint64_t)(uintptr_t)k, 0, 0, 0, 0, 0),
                   (uint32_t)STATUS_KEY_HAS_CHILDREN, "a key with one below it is not deleted");
    __builtin_memset(longer, 'L', sizeof(longer));
    longer[sizeof(longer) - 1u] = '\0';
    us.Buffer = (uint16_t *)(uintptr_t)longer;
    TEST_ASSERT_EQ((uint32_t)ssdt_dispatch(SSDT_NtRenameKey, (uint64_t)(uintptr_t)kid, (uint64_t)(uintptr_t)&us,
                                           0, 0, 0, 0),
                   (uint32_t)STATUS_INVALID_PARAMETER, "a name too long is refused, not cut short");
    TEST_ASSERT_EQ((uint32_t)ssdt_dispatch(SSDT_NtDeleteKey, (uint64_t)(uintptr_t)kid, 0, 0, 0, 0, 0),
                   (uint32_t)STATUS_SUCCESS, "one without is");
    TEST_ASSERT_EQ((uint32_t)ssdt_dispatch(SSDT_NtDeleteKey, (uint64_t)(uintptr_t)k, 0, 0, 0, 0, 0),
                   (uint32_t)STATUS_SUCCESS, "and then the first");
    TEST_ASSERT_EQ((uint32_t)ssdt_dispatch(SSDT_NtDeleteKey, (uint64_t)(uintptr_t)k, 0, 0, 0, 0, 0),
                   (uint32_t)STATUS_INVALID_HANDLE, "its handle gone with it");
    (void)RegOpenKeyEx(HKEY_LOCAL_MACHINE, "Software", 0, KEY_READ, &next[0]);
    (void)RegOpenKeyEx(HKEY_LOCAL_MACHINE, "Software", 0, KEY_READ, &next[1]);
    TEST_ASSERT(next[0] == kid && next[1] == k, "and the next two keys opened get the two slots");
    (void)RegCloseKey(next[0]);
    (void)RegCloseKey(next[1]);
}

static void hive_test_put_u16(uint8_t *buf, uint32_t *pos, uint16_t v)
{
    buf[(*pos)++] = (uint8_t)(v & 0xFF);
    buf[(*pos)++] = (uint8_t)((v >> 8) & 0xFF);
}

static void hive_test_put_u32(uint8_t *buf, uint32_t *pos, uint32_t v)
{
    buf[(*pos)++] = (uint8_t)(v & 0xFF);
    buf[(*pos)++] = (uint8_t)((v >> 8) & 0xFF);
    buf[(*pos)++] = (uint8_t)((v >> 16) & 0xFF);
    buf[(*pos)++] = (uint8_t)((v >> 24) & 0xFF);
}

static void hive_test_put_bytes(uint8_t *buf, uint32_t *pos,
                                const uint8_t *src, uint32_t len)
{
    uint32_t i;
    for (i = 0; i < len; i++)
        buf[(*pos)++] = src[i];
}

static void hive_test_put_name(uint8_t *buf, uint32_t *pos, const char *name)
{
    uint16_t len = 0;
    while (name[len])
        len++;
    hive_test_put_u16(buf, pos, len);
    hive_test_put_bytes(buf, pos, (const uint8_t *)name, len);
}

static void hive_test_put_dword_value(uint8_t *buf, uint32_t *pos,
                                      const char *name, uint32_t value)
{
    hive_test_put_name(buf, pos, name);
    hive_test_put_u32(buf, pos, REG_DWORD);
    hive_test_put_u32(buf, pos, sizeof(value));
    hive_test_put_bytes(buf, pos, (const uint8_t *)&value, sizeof(value));
}

static uint32_t hive_test_valid_payload(uint8_t *buf)
{
    uint32_t pos = 0;

    hive_test_put_name(buf, &pos, "SYSTEM");
    hive_test_put_u16(buf, &pos, 1);  /* root values */
    hive_test_put_u16(buf, &pos, 1);  /* root children */
    hive_test_put_dword_value(buf, &pos, "RootValue", 0x12345678);

    hive_test_put_name(buf, &pos, "Child");
    hive_test_put_u16(buf, &pos, 1);  /* child values */
    hive_test_put_u16(buf, &pos, 0);  /* child children */
    hive_test_put_dword_value(buf, &pos, "ChildValue", 0x90ABCDEF);

    return pos;
}

static uint32_t hive_test_deep_payload(uint8_t *buf, uint32_t child_keys)
{
    uint32_t pos = 0;
    uint32_t i;

    hive_test_put_name(buf, &pos, "SYSTEM");
    hive_test_put_u16(buf, &pos, 0);
    hive_test_put_u16(buf, &pos, child_keys ? 1 : 0);

    for (i = 0; i < child_keys; i++) {
        hive_test_put_name(buf, &pos, "A");
        hive_test_put_u16(buf, &pos, 0);
        hive_test_put_u16(buf, &pos, (i + 1 < child_keys) ? 1 : 0);
    }

    return pos;
}

/* The names of a hive file are sorted to find doubles: no order of them is a slow one. */
static void test_registry_hive_hash_sort(void)
{
    static uint64_t hash[1024];
    uint64_t steps;
    uint32_t order, i, wrong;

    for (order = 0; order < 4u; order++) {
        for (i = 0; i < 1024u; i++)
            hash[i] = order == 0 ? i : order == 1u ? 1023u - i : order == 2u ? i % 7u : i * 0x9E3779B97F4A7C15ULL;
        steps = hive_sort_hashes(hash, 1024u);
        for (i = 1, wrong = 0; i < 1024u; i++)
            wrong += hash[i] < hash[i - 1u];
        TEST_ASSERT_EQ(wrong, 0u, "sorted, smallest first");
        TEST_ASSERT(steps <= 1024u * 11u, "in at most the depth of the heap for each");
    }
    TEST_ASSERT_EQ(hive_sort_hashes(hash, 0), 0u, "nothing to sort");
    TEST_ASSERT_EQ(hive_sort_hashes(hash, 1u), 0u, "nor in one");
}

/* Only a boot that can run the kernel tests keeps its settings in memory. */
static void test_registry_boot_in_memory(void)
{
    TEST_ASSERT_EQ(registry_boot_in_memory(1, 1, 0), 1, "an image with the tests, test=1");
    TEST_ASSERT_EQ(registry_boot_in_memory(1, 0, 1), 1, "debug=1 runs them too");
    TEST_ASSERT_EQ(registry_boot_in_memory(1, 0, 0), 0, "an ordinary boot keeps settings");
    TEST_ASSERT_EQ(registry_boot_in_memory(0, 0, 1), 0, "so does debug=1 in an image without tests");
    TEST_ASSERT_EQ(registry_boot_in_memory(0, 1, 0), 0, "and test=1");
}

static void test_registry_hive_payload_validation(void)
{
    uint8_t buf[160];
    uint32_t len;
    int rc;

    len = hive_test_valid_payload(buf);
    rc = hive_validate_payload_for_test(buf, len, 2, 2);
    TEST_ASSERT(rc == 0, "hive payload validator accepts exact valid payload");

    buf[len] = 0xA5;
    rc = hive_validate_payload_for_test(buf, len + 1, 2, 2);
    TEST_ASSERT(rc != 0, "hive payload validator rejects trailing bytes");

    rc = hive_validate_payload_for_test(buf, len, 2, 3);
    TEST_ASSERT(rc != 0, "hive payload validator rejects value-count mismatch");
}

static void test_registry_hive_payload_oversized_value(void)
{
    uint8_t buf[64];
    uint32_t pos = 0;
    int rc;

    hive_test_put_name(buf, &pos, "SYSTEM");
    hive_test_put_u16(buf, &pos, 1);
    hive_test_put_u16(buf, &pos, 0);
    hive_test_put_name(buf, &pos, "TooLarge");
    hive_test_put_u32(buf, &pos, REG_BINARY);
    hive_test_put_u32(buf, &pos, REG_MAX_VALUE_SIZE + 1);

    rc = hive_validate_payload_for_test(buf, pos, 1, 1);
    TEST_ASSERT(rc != 0, "hive payload validator rejects oversized value");
}

static void test_registry_hive_payload_depth_limit(void)
{
    /* Page-backed for the test's life, not .bss: the kernel image sits at its
     * ceiling below the user base until the higher-half relocation. */
    uintptr_t buf_phys = 0;
    uint64_t buf_pages = 0;
    uint8_t *buf = (uint8_t *)pmm_alloc_pages_hhdm(4096, &buf_phys, &buf_pages);
    uint32_t len;
    int rc;

    TEST_ASSERT_NOT_NULL(buf, "a page for the deep payload");
    if (!buf)
        return;

    /* A chain exactly at the parse recursion cap is accepted. */
    len = hive_test_deep_payload(buf, HIVE_MAX_PARSE_DEPTH);
    rc = hive_validate_payload_for_test(buf, len, HIVE_MAX_PARSE_DEPTH + 1, 0);
    TEST_ASSERT(rc == 0, "hive validator accepts a chain at the parse depth cap");

    /* One level past the cap is rejected (fail-closed, no stack overflow). */
    len = hive_test_deep_payload(buf, HIVE_MAX_PARSE_DEPTH + 1);
    rc = hive_validate_payload_for_test(buf, len, HIVE_MAX_PARSE_DEPTH + 2, 0);
    TEST_ASSERT(rc != 0, "hive validator rejects a chain past the parse depth cap");
    pmm_free_contiguous(buf_phys, buf_pages);
}

/* The hive parser must ACCEPT exactly-max (REG_MAX_KEY_NAME /
 * REG_MAX_VALUE_NAME = 255-char) names that the on-disk writer can legally
 * emit, and reject only names longer than the max. */
static void test_registry_hive_payload_max_name(void)
{
    static uint8_t buf[1024];
    char maxname[REG_MAX_KEY_NAME + 1];
    char overname[REG_MAX_KEY_NAME + 2];
    uint32_t pos = 0;
    int rc, i;

    for (i = 0; i < REG_MAX_KEY_NAME; i++) maxname[i] = 'K';
    maxname[REG_MAX_KEY_NAME] = '\0';

    /* root SYSTEM: 0 values, 1 child; child has a 255-char name + one value
     * whose name is also 255 chars. */
    hive_test_put_name(buf, &pos, "SYSTEM");
    hive_test_put_u16(buf, &pos, 0);   /* root values  */
    hive_test_put_u16(buf, &pos, 1);   /* root children */
    hive_test_put_name(buf, &pos, maxname);
    hive_test_put_u16(buf, &pos, 1);   /* child values  */
    hive_test_put_u16(buf, &pos, 0);   /* child children */
    hive_test_put_dword_value(buf, &pos, maxname, 0x11223344);

    rc = hive_validate_payload_for_test(buf, pos, 2, 1);
    TEST_ASSERT(rc == 0, "hive validator accepts exactly-max (255) key + value names");

    /* A 256-char (over-max) name is still rejected. */
    for (i = 0; i < REG_MAX_KEY_NAME + 1; i++) overname[i] = 'K';
    overname[REG_MAX_KEY_NAME + 1] = '\0';
    pos = 0;
    hive_test_put_name(buf, &pos, "SYSTEM");
    hive_test_put_u16(buf, &pos, 0);
    hive_test_put_u16(buf, &pos, 1);
    hive_test_put_name(buf, &pos, overname);
    hive_test_put_u16(buf, &pos, 0);
    hive_test_put_u16(buf, &pos, 0);

    rc = hive_validate_payload_for_test(buf, pos, 2, 0);
    TEST_ASSERT(rc != 0, "hive validator rejects over-max (256) key name");

    /* The payload ROOT record also carries a full key name (up to 255); a hive
     * rooted at a max-length key name must round-trip, not be capped at the
     * header root_name[64] quick-id size. */
    pos = 0;
    hive_test_put_name(buf, &pos, maxname);   /* 255-char root name */
    hive_test_put_u16(buf, &pos, 0);          /* root values   */
    hive_test_put_u16(buf, &pos, 0);          /* root children */

    rc = hive_validate_payload_for_test(buf, pos, 1, 0);
    TEST_ASSERT(rc == 0, "hive validator accepts a 255-char root key name");
}

/* A key with no name, or a name with a zero byte in it, is one the registry
 * cannot hold: the file is refused before any of it is in the tree. */
static void test_registry_hive_payload_bad_name(void)
{
    static uint8_t buf[128];
    uint32_t pass;

    for (pass = 0; pass < 7u; pass++) {
        const uint32_t values = pass == 3u ? 1u : 0u;
        uint32_t pos = 0, at;
        int rc;

        hive_test_put_name(buf, &pos, pass == 5u ? "" : pass == 6u ? "SYS\\EM" : "SYSTEM");
        hive_test_put_u16(buf, &pos, 0);
        hive_test_put_u16(buf, &pos, 1);
        at = pos + 2u;
        hive_test_put_name(buf, &pos, pass == 1u ? "" : pass == 4u ? "Ch\\ld" : "Child");
        hive_test_put_u16(buf, &pos, (uint16_t)values);
        hive_test_put_u16(buf, &pos, 0);
        if (values) {
            at = pos + 2u;
            hive_test_put_dword_value(buf, &pos, "Value", 7u);
        }
        if (pass == 2u || pass == 3u)
            buf[at + 2u] = 0;
        rc = hive_validate_payload_for_test(buf, pos, 2, values);
        TEST_ASSERT_EQ(rc == 0, pass == 0, pass == 0 ? "a named key loads" : pass == 1u ? "one with no name does not"
                       : pass == 2u ? "nor one cut by a zero byte" : pass == 3u ? "nor a value whose name is"
                       : pass == 4u ? "nor one with a separator in its name"
                       : "nor a root key with such a name");
    }
}

/* A value name longer than the registry holds is refused: cut to fit, it would
 * become a second value under another's name. */
static void test_registry_value_name_too_long(void)
{
    char name[REG_MAX_VALUE_NAME + 2];
    uint32_t data = 1u, count = 0, i;
    HKEY k = (HKEY)0;

    for (i = 0; i <= REG_MAX_VALUE_NAME; i++)
        name[i] = 'V';
    name[REG_MAX_VALUE_NAME + 1u] = '\0';
    if (RegCreateKeyEx(HKEY_LOCAL_MACHINE, "SOFTWARE\\LongName", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, NULL) !=
        ERROR_SUCCESS) {
        TEST_ASSERT(0, "a key is made");
        return;
    }
    TEST_ASSERT_EQ(RegSetValueEx(k, name + 1, 0, REG_DWORD, (const uint8_t *)&data, 4u), ERROR_SUCCESS,
                   "255 characters fit");
    TEST_ASSERT_EQ(RegSetValueEx(k, name, 0, REG_DWORD, (const uint8_t *)&data, 4u), ERROR_INVALID_PARAMETER,
                   "256 do not");
    count = k->key->value_count;
    TEST_ASSERT_EQ(count, 1u, "and make no second value");
    (void)RegCloseKey(k);
    (void)RegDeleteTree(HKEY_LOCAL_MACHINE, "SOFTWARE\\LongName");
}

/* hive_parse_payload with a visitor: a key the visitor cannot create or a
 * value it cannot store fails the load and stops the walk there, so a hive
 * is never reported loaded with part of it missing. Pure: no live registry. */
static uint32_t s_hv_keys, s_hv_values, s_hv_fail_key, s_hv_fail_value;
static void *hv_key(void *ctx, void *parent, const char *name)
{
    (void)ctx; (void)name;
    if (++s_hv_keys == s_hv_fail_key) return (void *)0;
    return parent;
}
static int hv_value(void *ctx, void *key, const char *name, uint32_t type,
                    const uint8_t *data, uint32_t size)
{
    (void)ctx; (void)key; (void)name; (void)type; (void)data; (void)size;
    return (++s_hv_values == s_hv_fail_value) ? -1 : 0;
}

static void test_registry_hive_visitor_failure(void)
{
    /* root "R": 1 value, 2 children; "A" (1 value), "B" (1 value). */
    static const uint8_t p[] = {
        1, 0, 'R', 1, 0, 2, 0,
        1, 0, 'v', 4, 0, 0, 0, 1, 0, 0, 0, 'x',
        1, 0, 'A', 1, 0, 0, 0,
        1, 0, 'w', 4, 0, 0, 0, 1, 0, 0, 0, 'y',
        1, 0, 'B', 1, 0, 0, 0,
        1, 0, 'u', 4, 0, 0, 0, 1, 0, 0, 0, 'z',
    };
    static uint8_t root;
    hive_visitor_t vis = { hv_key, hv_value, (void *)0 };
    uint32_t k, v;

    s_hv_keys = s_hv_values = 0; s_hv_fail_key = s_hv_fail_value = 0;
    TEST_ASSERT_EQ(hive_parse_payload(p, sizeof(p), &root, &vis, &k, &v), 0, "the payload loads");
    TEST_ASSERT_EQ(k, 3, "three keys counted");
    TEST_ASSERT_EQ(v, 3, "three values counted");
    TEST_ASSERT_EQ(s_hv_keys, 2, "the visitor creates the two child keys");
    TEST_ASSERT_EQ(s_hv_values, 3, "and stores three values");

    s_hv_keys = s_hv_values = 0; s_hv_fail_key = 1; s_hv_fail_value = 0;
    TEST_ASSERT_EQ(hive_parse_payload(p, sizeof(p), &root, &vis, &k, &v), -1,
                   "a key the visitor cannot create fails the load");
    TEST_ASSERT_EQ(s_hv_values, 1, "no value after the failed key is stored");
    TEST_ASSERT_EQ(s_hv_keys, 1, "and no later sibling is created");

    s_hv_keys = s_hv_values = 0; s_hv_fail_key = 0; s_hv_fail_value = 2;
    TEST_ASSERT_EQ(hive_parse_payload(p, sizeof(p), &root, &vis, &k, &v), -1,
                   "a value the visitor cannot store fails the load");
    TEST_ASSERT_EQ(s_hv_keys, 1, "no key after the failed value is created");
    TEST_ASSERT_EQ(s_hv_values, 2, "and no later value is stored");

    TEST_ASSERT_EQ(hive_parse_payload(p, sizeof(p) - 1, (void *)0, (const hive_visitor_t *)0,
                                      &k, &v), -1, "a truncated payload is refused");
}

/* A delete leaves the hive different from its saved copy, so the delete must
 * mark the hive dirty or the next boot reloads what was deleted.  Watches the
 * SYSTEM hive's pending-flush flag through each delete path and restores it. */
static void test_registry_delete_marks_hive_dirty(void)
{
    HKEY base = (HKEY)0;
    HKEY leaf = (HKEY)0;
    uint32_t disp = 0;
    int wired = registry_test_hive_wire(1);
    int saved = registry_test_hive_dirty_swap(0, 0);

    if (saved < 0) {
        if (!wired)
            (void)registry_test_hive_wire(0);
        TEST_ASSERT(0, "the hive table wires for the test");
        return;
    }
    if (RegCreateKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\DirtyDeleteTest\\Leaf", 0, (const char *)0,
                       REG_OPTION_NON_VOLATILE, KEY_ALL_ACCESS, (void *)0, &leaf, &disp) != ERROR_SUCCESS) {
        (void)registry_test_hive_dirty_swap(0, (uint8_t)saved);
        if (!wired)
            (void)registry_test_hive_wire(0);
        TEST_ASSERT(0, "create SYSTEM\\DirtyDeleteTest\\Leaf");
        return;
    }
    (void)RegSetDword(leaf, "V", 7);
    RegCloseKey(leaf);

    (void)registry_test_hive_dirty_swap(0, 0);
    TEST_ASSERT_EQ((uint64_t)(int64_t)RegDeleteKey(HKEY_LOCAL_MACHINE, "SYSTEM\\DirtyDeleteTest\\Leaf"),
                   (uint64_t)ERROR_SUCCESS, "RegDeleteKey of a SYSTEM key succeeds");
    TEST_ASSERT_EQ((uint64_t)registry_test_hive_dirty_swap(0, 0), (uint64_t)1,
                   "RegDeleteKey marks the SYSTEM hive dirty");

    (void)RegCreateKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\DirtyDeleteTest\\Child", 0, (const char *)0,
                         REG_OPTION_NON_VOLATILE, KEY_ALL_ACCESS, (void *)0, &leaf, &disp);
    if (leaf)
        RegCloseKey(leaf);
    (void)RegOpenKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\DirtyDeleteTest", 0, KEY_ALL_ACCESS, &base);
    if (base)
        (void)RegSetDword(base, "W", 9);
    (void)registry_test_hive_dirty_swap(0, 0);
    TEST_ASSERT_EQ((uint64_t)(int64_t)RegDeleteTree(base, (const char *)0), (uint64_t)ERROR_SUCCESS,
                   "RegDeleteTree clears the SYSTEM key's subtree");
    TEST_ASSERT_EQ((uint64_t)registry_test_hive_dirty_swap(0, 0), (uint64_t)1,
                   "clearing a subtree marks the SYSTEM hive dirty");
    if (base)
        RegCloseKey(base);

    TEST_ASSERT_EQ((uint64_t)(int64_t)RegDeleteTree(HKEY_LOCAL_MACHINE, "SYSTEM\\DirtyDeleteTest"),
                   (uint64_t)ERROR_SUCCESS, "RegDeleteTree removes the SYSTEM key");
    TEST_ASSERT_EQ((uint64_t)registry_test_hive_dirty_swap(0, (uint8_t)saved), (uint64_t)1,
                   "deleting a key tree marks the SYSTEM hive dirty");
    if (!wired)
        (void)registry_test_hive_wire(0);
}

/* Filling in the defaults leaves what is there alone, a value of another type
 * too, and stores no heap limit nobody asked for. */
static void test_registry_defaults_fill_gaps(void)
{
    HKEY theme = (HKEY)0, mem = (HKEY)0;
    uint32_t dark = 0, was = 0, size;
    int limit;

    (void)RegCreateKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\Theme", 0, (const char *)0, 0, KEY_ALL_ACCESS, (void *)0,
                         &theme, (uint32_t *)0);
    (void)RegCreateKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\Memory", 0, (const char *)0, 0, KEY_ALL_ACCESS, (void *)0,
                         &mem, (uint32_t *)0);
    TEST_ASSERT_EQ(RegGetDword(theme, "DarkMode", &was), ERROR_SUCCESS, "the theme has a default");
    limit = RegQueryValueEx(mem, "HeapMaxMiB", (uint32_t *)0, (uint32_t *)0, (uint8_t *)0, &size) == ERROR_SUCCESS;
    TEST_ASSERT_EQ(RegSetDword(theme, "DarkMode", was ^ 1u), ERROR_SUCCESS, "which is changed");
    TEST_ASSERT_EQ(RegSetDword(theme, "Font", 7u), ERROR_SUCCESS, "as is one to another type");
    TEST_ASSERT_EQ(RegDeleteValue(theme, "FontSize"), ERROR_SUCCESS, "and one is gone");
    registry_populate_defaults();
    TEST_ASSERT(RegGetDword(theme, "DarkMode", &dark) == ERROR_SUCCESS && dark == (was ^ 1u), "the change stays");
    TEST_ASSERT(RegGetDword(theme, "Font", &dark) == ERROR_SUCCESS && dark == 7u, "of whatever type");
    TEST_ASSERT(RegGetDword(theme, "FontSize", &dark) == ERROR_SUCCESS && dark == 12u, "what is missing comes back");
    TEST_ASSERT(limit || RegQueryValueEx(mem, "HeapMaxMiB", (uint32_t *)0, (uint32_t *)0, (uint8_t *)0, &size) ==
                             ERROR_FILE_NOT_FOUND, "and no heap limit is stored");
    (void)RegSetDword(theme, "DarkMode", was);
    (void)RegSetString(theme, "Font", "Selawik");
    RegCloseKey(theme);
    RegCloseKey(mem);
}

/* Each boot has the number after the last one; and with no C: to save to, a
 * flush says so. */
static void test_registry_boot_number(void)
{
    uint32_t first = registry_count_boot();
    HKEY key = (HKEY)0;
    int was;

    TEST_ASSERT(first != 0u && registry_count_boot() == first + 1u, "the next boot's number is one more");
    TEST_ASSERT_EQ(RegOpenKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM", 0, KEY_READ, &key), ERROR_SUCCESS, "a saved key");
    was = registry_test_hives_unavailable_swap(1);
    TEST_ASSERT_EQ(RegFlushKey(key), ERROR_NOT_READY, "is not reported saved with no volume");
    TEST_ASSERT_EQ(ssdt_dispatch(SSDT_NtFlushKey, (uint64_t)(uintptr_t)key, 0, 0, 0, 0, 0), STATUS_DEVICE_NOT_READY,
                   "nor by the system call");
    (void)registry_test_hives_unavailable_swap(was);
    RegCloseKey(key);
}

/* ---- Values that belong together ---- */

#define TG_KEY "Software\\Together"

static uint32_t s_tg_names, s_tg_sets, s_tg_named;

static void tg_heard(const char *key_path, uint32_t change_type, const char *value_name, void *ctx)
{
    (void)key_path; (void)ctx;
    s_tg_names += change_type == REG_NOTIFY_CHANGE_NAME;
    s_tg_sets += change_type == REG_NOTIFY_CHANGE_LAST_SET;
    s_tg_named += value_name != NULL;
}

/* How many of the values A and B of `at` are there. */
static uint32_t tg_count(const char *at)
{
    reg_get_t got[2] = { { .name = "A", .flags = RRF_RT_ANY }, { .name = "B", .flags = RRF_RT_ANY } };

    if (reg_get_values(HKEY_LOCAL_MACHINE, at, got, 2u) != ERROR_SUCCESS)
        return 0;
    return (uint32_t)(got[0].rc == ERROR_SUCCESS) + (uint32_t)(got[1].rc == ERROR_SUCCESS);
}

/* Refused for want of room, a batch leaves the slots, the values and its watchers alone. */
static long tg_put_in(HKEY k, const char *subkey, const reg_put_t *put, uint32_t n, uint32_t keys, uint32_t values)
{
    uint32_t had_keys = registry_test_key_pool_swap(REG_KEY_POOL_SIZE - keys);
    uint32_t had_values = registry_test_value_pool_swap(REG_VALUE_POOL_SIZE - values);
    uint32_t heard = s_tg_names + s_tg_sets;
    long rc = reg_put_values(k, subkey, put, n);

    values -= REG_VALUE_POOL_SIZE - registry_test_value_pool_swap(had_values);
    keys -= REG_KEY_POOL_SIZE - registry_test_key_pool_swap(had_keys);
    if (rc != ERROR_SUCCESS)
        TEST_ASSERT(!keys && !values && s_tg_names + s_tg_sets == heard, "refused, it takes no slot and tells nobody");
    return rc;
}

static void test_registry_put_values(void)
{
    uint32_t seven = 7;
    reg_put_t put[3] = { reg_put_string("A", "one"), reg_put_dword("B", &seven), reg_put_string("C", NULL) };
    static char big[REG_MAX_VALUE_SIZE + 1u];
    static reg_get_t many[REG_GET_MAX + 1u];
    char text[8] = "";
    reg_get_t got[3] = { { .name = "a", .flags = RRF_RT_REG_SZ, .data = text, .size = sizeof(text) },
                         { .name = "B", .flags = RRF_RT_REG_SZ },
                         { .name = "C", .flags = RRF_RT_ANY } };
    uint32_t number = 0;
    reg_get_t mixed[3] = { { .name = "C", .rc = -1, .flags = RRF_RT_ANY },
                           { .name = "A", .rc = -1, .flags = RRF_RT_REG_EXPAND_SZ },
                           { .name = "B", .rc = -1, .flags = RRF_RT_ANY, .data = &number, .size = sizeof(number) } };
    HKEY k = (HKEY)0;
    uint64_t id;

    (void)RegDeleteTree(HKEY_LOCAL_MACHINE, TG_KEY);
    (void)RegCreateKeyEx(HKEY_LOCAL_MACHINE, TG_KEY, 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, NULL);
    id = reg_notify_register(k, REG_NOTIFY_CHANGE_NAME | REG_NOTIFY_CHANGE_LAST_SET, 1, tg_heard, NULL, 0);
    s_tg_names = s_tg_sets = s_tg_named = 0;

    /* What is refused leaves no key, no value and nothing to hear. */
    put[2] = reg_put_string("a", "two");
    TEST_ASSERT_EQ(reg_put_values(k, "New", put, 3u), ERROR_INVALID_PARAMETER, "one name twice, in any case");
    put[2] = (reg_put_t){ .name = "C", .type = REG_BINARY, .data = big, .size = REG_MAX_VALUE_SIZE + 1u };
    TEST_ASSERT_EQ(reg_put_values(k, "New", put, 3u), ERROR_INVALID_PARAMETER, "a last value that is too large");
    TEST_ASSERT_EQ(reg_put_values(k, "New", put, 0u), ERROR_INVALID_PARAMETER, "none at all");
    TEST_ASSERT_EQ(tg_put_in(k, "New", put, 2u, 4u, 1u), ERROR_OUTOFMEMORY, "room for one value of two");
    TEST_ASSERT_EQ(tg_put_in(k, "New", put, 2u, 0, 4u), ERROR_OUTOFMEMORY, "no room for the key");
    TEST_ASSERT(RegOpenKeyEx(k, "New", 0, KEY_READ, &(HKEY){ 0 }) != ERROR_SUCCESS, "and the key was not made");
    TEST_ASSERT_EQ(s_tg_names + s_tg_sets, 0u, "nobody heard of it");

    put[2] = reg_put_string("C", NULL);
    TEST_ASSERT_EQ(reg_put_values(k, "Gone", &put[2], 1u), ERROR_SUCCESS, "a value taken out of no key");
    TEST_ASSERT(RegOpenKeyEx(k, "Gone", 0, KEY_READ, &(HKEY){ 0 }) != ERROR_SUCCESS, "which makes none");

    TEST_ASSERT_EQ(reg_put_values(k, "New", put, 3u), ERROR_SUCCESS, "a key made with its values");
    TEST_ASSERT_EQ(tg_count(TG_KEY "\\New"), 2u, "both are there");
    TEST_ASSERT(s_tg_names == 1u && s_tg_sets == 1u && s_tg_named == 0, "heard of once a kind, no value named");
    TEST_ASSERT_EQ(reg_get_values(k, "New", got, 3u), ERROR_SUCCESS, "read in one step");
    TEST_ASSERT_EQ(reg_get_values(k, "New", many, REG_GET_MAX), ERROR_SUCCESS, "as many as there may be");
    TEST_ASSERT_EQ(reg_get_values(k, "New", many, REG_GET_MAX + 1u), ERROR_INVALID_PARAMETER, "and no more");
    TEST_ASSERT(got[0].rc == ERROR_SUCCESS && got[0].size == 4u && strcmp(text, "one") == 0, "the first is given");
    TEST_ASSERT(got[1].rc == ERROR_UNSUPPORTED_TYPE && got[2].rc == ERROR_FILE_NOT_FOUND,
                "one of another type and one that is not there each say so");
    TEST_ASSERT(reg_get_values(k, "New", mixed, 3u) == ERROR_SUCCESS && mixed[0].rc == ERROR_FILE_NOT_FOUND &&
                    mixed[1].rc == ERROR_INVALID_PARAMETER, "and so does one asked for wrongly");
    TEST_ASSERT(mixed[2].rc == ERROR_SUCCESS && mixed[2].type == REG_DWORD && mixed[2].size == 4u && number == 7u,
                "the one after it is given");

    /* Values there already take no room, and one of them goes. */
    put[0] = reg_put_string("A", "six");
    put[1] = reg_put_string("b", NULL);
    put[2] = reg_put_string("D", "new");
    TEST_ASSERT_EQ(tg_put_in(k, "New", put, 3u, 0, 0), ERROR_OUTOFMEMORY, "one that is new has no room");
    got[0].size = sizeof(text);
    TEST_ASSERT(tg_count(TG_KEY "\\New") == 2u && reg_get_values(k, "New", got, 1u) == ERROR_SUCCESS &&
                    strcmp(text, "one") == 0, "and the two before it are as they were");
    TEST_ASSERT_EQ(tg_put_in(k, "New", put, 2u, 0, 0), ERROR_SUCCESS, "one written over and one taken out");
    got[0].size = sizeof(text);
    TEST_ASSERT(tg_count(TG_KEY "\\New") == 1u && reg_get_values(k, "New", got, 1u) == ERROR_SUCCESS &&
                    strcmp(text, "six") == 0, "as asked");
    TEST_ASSERT(s_tg_names == 1u && s_tg_sets == 2u, "heard of as one change");
    TEST_ASSERT_EQ(reg_put_values(k, "New", put, 1u), ERROR_SUCCESS, "a single one");
    TEST_ASSERT_EQ(s_tg_named, 1u, "is named");

    (void)RegUnregisterNotify(id);
    (void)RegCloseKey(k);
    (void)RegOpenKeyEx(HKEY_LOCAL_MACHINE, TG_KEY, 0, KEY_READ, &k);
    TEST_ASSERT_EQ(reg_put_values(k, "New", put, 1u), ERROR_ACCESS_DENIED, "a handle that may only read");
    (void)RegCloseKey(k);
    (void)RegOpenKeyEx(HKEY_LOCAL_MACHINE, TG_KEY, 0, KEY_SET_VALUE, &k);
    TEST_ASSERT_EQ(reg_put_values(k, "Other", put, 1u), ERROR_ACCESS_DENIED, "one that may make no keys");
    TEST_ASSERT_EQ(reg_put_values(k, "New", put, 1u), ERROR_SUCCESS, "it may write where there is a key");
    (void)RegCloseKey(k);
    (void)RegDeleteTree(HKEY_LOCAL_MACHINE, TG_KEY);
}

static void test_registry_snapshot_values(void)
{
    static _Alignas(8) uint8_t buf[256];
    const reg_source_t from[3] = { { HKEY_LOCAL_MACHINE, TG_KEY }, { HKEY_LOCAL_MACHINE, TG_KEY "\\None" },
                                   { HKEY_LOCAL_MACHINE, TG_KEY "\\Sub" } };
    const reg_put_t one[1] = { { .name = "A", .type = REG_SZ, .data = "xy", .size = 2u } };
    reg_source_t many[REG_SNAPSHOT_MAX + 1u];
    uint32_t seven = 7, need = 0, again = 0, room, i, wrong = 0;
    const reg_put_t two[1] = { reg_put_dword("Bee", &seven) };
    const reg_record_t *r = (const reg_record_t *)buf;

    (void)reg_put_values(HKEY_LOCAL_MACHINE, TG_KEY, one, 1u);
    (void)reg_put_values(HKEY_LOCAL_MACHINE, TG_KEY "\\Sub", two, 1u);
    TEST_ASSERT_EQ(reg_snapshot_values(from, 3u, NULL, 0, &need), ERROR_MORE_DATA, "no room");
    TEST_ASSERT_EQ(need, 32u + 40u, "tells the size: 24 for a record, name and data with an end each, by eights");
    for (room = 0; room < 72u; room++) {
        __builtin_memset(buf, 'z', sizeof(buf));
        wrong += reg_snapshot_values(from, 3u, buf, room, &again) != ERROR_MORE_DATA || again != 72u;
        for (i = room < 32u ? 0 : 32u; i < sizeof(buf); i++)
            wrong += buf[i] != 'z';
    }
    TEST_ASSERT_EQ(wrong, 0u, "with less it tells the same, and a record that does not fit whole is not begun");
    for (i = 0; i <= REG_SNAPSHOT_MAX; i++)
        many[i] = from[1];
    TEST_ASSERT_EQ(reg_snapshot_values(many, REG_SNAPSHOT_MAX + 1u, buf, 0, &again), ERROR_INVALID_PARAMETER,
                   "more keys than one call takes");
    TEST_ASSERT_EQ(reg_snapshot_values(from, 3u, buf, need, &again), ERROR_SUCCESS, "and that much is enough");
    TEST_ASSERT(r->source == 0 && r->type == REG_SZ && r->name_len == 1u && r->size == 2u &&
                    strcmp(reg_record_name(r), "A") == 0 && strcmp((const char *)reg_record_data(r), "xy") == 0,
                "a string stored with no end has one after it");
    r = (const reg_record_t *)(buf + r->length);
    TEST_ASSERT(r->source == 2u && r->type == REG_DWORD && r->size == 4u && strcmp(reg_record_name(r), "Bee") == 0 &&
                    __builtin_memcmp(reg_record_data(r), &seven, 4) == 0 &&
                    (const uint8_t *)r + r->length == buf + need,
                "a key that is not there has none, and the next one's follow");
    (void)RegDeleteTree(HKEY_LOCAL_MACHINE, TG_KEY);
}

/* Frames for the pools, from an allocator that has `left` runs. */
static uint32_t s_frames_left, s_frames_given, s_frames_back;

static void *frames_alloc(uint64_t bytes, uintptr_t *phys, uint64_t *pages)
{
    if (s_frames_left == 0)
        return NULL;
    s_frames_left--;
    s_frames_given++;
    *phys = 0x1000u * s_frames_given;
    *pages = bytes;
    return &s_frames_given;
}

static uint64_t frames_back(uintptr_t phys, uint64_t pages)
{
    s_frames_back += phys == 0x1000u && pages == 10u;
    return pages;
}

static void test_registry_make_pools(void)
{
    reg_pools_t pools;
    uint32_t left;

    for (left = 0; left < 2u; left++) {
        s_frames_left = left;
        s_frames_given = s_frames_back = 0;
        pools.keys = pools.values = &pools;
        TEST_ASSERT_EQ(registry_make_pools(&pools, 10u, 20u, frames_alloc, frames_back), 0, "not both: neither");
        TEST_ASSERT_EQ(s_frames_back, left, "the first one's frames are given back");
        TEST_ASSERT(!pools.keys && !pools.values && !pools.keys_phys && !pools.keys_pages, "and nothing is told");
    }
    s_frames_left = 2;
    s_frames_given = s_frames_back = 0;
    TEST_ASSERT_EQ(registry_make_pools(&pools, 10u, 20u, frames_alloc, frames_back), 1, "both");
    TEST_ASSERT(pools.keys_phys == 0x1000u && pools.keys_pages == 10u && pools.values_phys == 0x2000u &&
                    pools.values_pages == 20u && s_frames_back == 0, "each with its own frames");
}

/* One value's record in one room: 1 when it is what the caller was promised. `size` is
 * that of the whole record. */
static int record_is(HKEY k, int enumerate, uint32_t info, const char *name, const uint8_t *data, uint32_t n,
                     uint32_t room)
{
    static uint8_t buf[20u + REG_MAX_VALUE_NAME + REG_MAX_VALUE_SIZE + 8u];
    const KEY_VALUE_BASIC_INFORMATION *basic = (const KEY_VALUE_BASIC_INFORMATION *)buf;
    const KEY_VALUE_FULL_INFORMATION *full = (const KEY_VALUE_FULL_INFORMATION *)buf;
    const KEY_VALUE_PARTIAL_INFORMATION *part = (const KEY_VALUE_PARTIAL_INFORMATION *)buf;
    uint32_t len = (uint32_t)strlen(name), told = 0;
    uint32_t size = info == KeyValueBasicInformation ? 12u + len : info == KeyValueFullInformation ? 20u + len + n
                                                                                                     : 12u + n;
    UNICODE_STRING us = { .Length = (uint16_t)len, .MaximumLength = (uint16_t)(len + 1u),
                          .Buffer = (uint16_t *)(uintptr_t)name };
    NTSTATUS st;

    if (room >= 10000u)
        room = size + room - 10001u;        /* 10000: one short; 10001: exact; 10002: one more */
    __builtin_memset(buf, 'z', sizeof(buf));
    st = ssdt_dispatch(enumerate ? SSDT_NtEnumerateValueKey : SSDT_NtQueryValueKey, (uint64_t)(uintptr_t)k,
                       enumerate ? 0 : (uint64_t)(uintptr_t)&us, info, room ? (uint64_t)(uintptr_t)buf : 0, room,
                       (uint64_t)(uintptr_t)&told);
    if (told != size)
        return 0;
    if (room < size)
        return st == STATUS_BUFFER_TOO_SMALL && buf[0] == 'z';
    if (st != STATUS_SUCCESS || buf[size] != 'z' || basic->TitleIndex != 0 || basic->Type != REG_BINARY)
        return 0;
    if (info == KeyValueBasicInformation)
        return basic->NameLength == len && __builtin_memcmp(basic->Name, name, len) == 0;
    if (info == KeyValuePartialInformation)
        return part->DataLength == n && __builtin_memcmp(part->Data, data, n) == 0;
    return full->NameLength == len && __builtin_memcmp(full->Name, name, len) == 0 && full->DataLength == n &&
           full->DataOffset == 20u + len && __builtin_memcmp(buf + full->DataOffset, data, n) == 0;
}

/* A value's record, for both calls, in every class and many rooms: the length told is
 * that of the whole record, and it is given when it fits. */
static void test_nt_value_record_rooms(void)
{
    static char name[REG_MAX_VALUE_NAME + 1u];
    static uint8_t data[REG_MAX_VALUE_SIZE];
    static const uint32_t names[3] = { 0, 4u, REG_MAX_VALUE_NAME }, sizes[3] = { 0, 6u, REG_MAX_VALUE_SIZE };
    static const uint32_t rooms[] = { 0, 1u, 11u, 12u, 13u, 19u, 20u, 21u, 10000u, 10001u, 10002u };
    uint32_t at, info, room, i, wrong[3] = { 0 };
    HKEY k = (HKEY)0;

    for (i = 0; i < sizeof(data); i++)
        data[i] = (uint8_t)(i * 7u + i / 256u);
    (void)RegCreateKeyEx(HKEY_LOCAL_MACHINE, TG_KEY, 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, NULL);
    for (at = 0; at < 9u; at++) {
        uint32_t n = sizes[at % 3u];

        __builtin_memset(name, 'n', names[at / 3u]);
        name[names[at / 3u]] = '\0';
        TEST_ASSERT_EQ(RegSetValueEx(k, name, 0, REG_BINARY, data, n), ERROR_SUCCESS, "a value");
        for (info = 0; info < 3u; info++)
            for (room = 0; room < sizeof(rooms) / sizeof(rooms[0]); room++)
                for (i = 0; i < 2u; i++)
                    wrong[info] += !record_is(k, (int)i, info, name, data, n, rooms[room]);
        if (at % 3u == 2u)
            (void)RegDeleteValue(k, name);
    }
    TEST_ASSERT_EQ(wrong[KeyValueBasicInformation], 0u, "its name");
    TEST_ASSERT_EQ(wrong[KeyValueFullInformation], 0u, "its name and data");
    TEST_ASSERT_EQ(wrong[KeyValuePartialInformation], 0u, "its data");
    (void)RegCloseKey(k);
    (void)RegDeleteTree(HKEY_LOCAL_MACHINE, TG_KEY);
}

void test_register_registry(void)
{
    test_suite_register_cat("Registry: values put in one step", test_registry_put_values, TEST_CAT_ABI);
    test_suite_register_cat("Registry: a snapshot of several keys", test_registry_snapshot_values, TEST_CAT_ABI);
    test_suite_register_cat("Registry: both pools or neither", test_registry_make_pools, TEST_CAT_ABI);
    test_suite_register_cat("Registry: a value's record in every room", test_nt_value_record_rooms, TEST_CAT_ABI);
    test_suite_register_cat("Registry: defaults fill gaps", test_registry_defaults_fill_gaps, TEST_CAT_ABI);
    test_suite_register_cat("Registry: boot number", test_registry_boot_number, TEST_CAT_ABI);
    test_suite_register_cat("Registry: hive visitor failure stops the load",
                            test_registry_hive_visitor_failure, TEST_CAT_ABI);
    test_suite_register_cat("Registry: CopyTree", test_registry_copytree, TEST_CAT_ABI);
    test_suite_register_cat("Registry: RenameKey", test_registry_rename, TEST_CAT_ABI);
    test_suite_register_cat("Registry: RenameKey separator", test_registry_rename_separator, TEST_CAT_ABI);
    test_suite_register_cat("Registry: NtRenameKey collision", test_nt_rename_key_collision, TEST_CAT_ABI);
    test_suite_register_cat("Registry: volatile keys", test_registry_volatile, TEST_CAT_ABI);
    test_suite_register_cat("Registry: save/restore fail-closed", test_registry_save_restore_failclosed, TEST_CAT_ABI);
    test_suite_register_cat("Registry: KCB hit rate", test_registry_kcb_hitrate, TEST_CAT_ABI);
    test_suite_register_cat("Registry: notify basic", test_registry_notify_basic, TEST_CAT_ABI);
    test_suite_register_cat("Registry: notify subtree", test_registry_notify_subtree, TEST_CAT_ABI);
    test_suite_register_cat("Registry: notify coalesce", test_registry_notify_coalesce, TEST_CAT_ABI);
    test_suite_register_cat("Registry: notify name", test_registry_notify_name, TEST_CAT_ABI);
    test_suite_register_cat("Registry: notify cleanup on delete", test_registry_notify_cleanup_on_delete, TEST_CAT_ABI);
    test_suite_register_cat("Registry: notify deep path", test_registry_notify_deep_path, TEST_CAT_ABI);
    test_suite_register_cat("Registry: notify long path", test_registry_notify_long_path, TEST_CAT_ABI);
    test_suite_register_cat("Registry: notify reentrant", test_registry_notify_reentrant, TEST_CAT_ABI);
    test_suite_register_cat("Registry: notify multi-component", test_registry_notify_multicomponent, TEST_CAT_ABI);
    test_suite_register_cat("Registry: notify deletetree", test_registry_notify_deletetree, TEST_CAT_ABI);
    test_suite_register_cat("Registry: notify rename", test_registry_notify_rename, TEST_CAT_ABI);
    test_suite_register_cat("Registry: notify callback mutation", test_registry_notify_callback_mutation, TEST_CAT_ABI);
    test_suite_register_cat("Registry: notify deletetree values", test_registry_notify_deletetree_values, TEST_CAT_ABI);
    test_suite_register_cat("Registry: notify every change", test_registry_notify_every_change, TEST_CAT_ABI);
    test_suite_register_cat("Registry: a string is given whole", test_registry_whole_strings, TEST_CAT_ABI);
    test_suite_register_cat("Registry: a string is given with its ends", test_registry_string_ends, TEST_CAT_ABI);
    test_suite_register_cat("Registry: levels for log sources", test_registry_log_levels, TEST_CAT_ABI);
    test_suite_register_cat("Registry: values are found by an index", test_registry_value_index, TEST_CAT_ABI);
    test_suite_register_cat("Registry: the stop screen's record", test_registry_stop_record, TEST_CAT_ABI);
    test_suite_register_cat("Registry: NT services by handle", test_nt_key_by_handle, TEST_CAT_ABI);
    test_suite_register_cat("Registry: access enforcement", test_registry_access_enforcement, TEST_CAT_ABI);
    test_suite_register_cat("Registry: API limits", test_registry_api_limits, TEST_CAT_ABI);
    test_suite_register_cat("Registry: reg_check_access", test_reg_check_access_basic, TEST_CAT_ABI);
    test_suite_register_cat("Registry: Latin-1 casefold", test_registry_latin1_casefold, TEST_CAT_ABI);
    test_suite_register_cat("Registry: DWORD", test_registry_dword, TEST_CAT_ABI);
    test_suite_register_cat("Registry: string", test_registry_string, TEST_CAT_ABI);
    test_suite_register_cat("Registry: NtCreateKey", test_nt_create_key, TEST_CAT_ABI);
    test_suite_register_cat("Registry: NtOpenKey", test_nt_open_key, TEST_CAT_ABI);
    test_suite_register_cat("Registry: NtOpenKey not found", test_nt_open_key_not_found, TEST_CAT_ABI);
    test_suite_register_cat("Registry: NtSetValueKey+NtQueryValueKey", test_nt_set_query_value, TEST_CAT_ABI);
    test_suite_register_cat("Registry: NtEnumerateKey", test_nt_enumerate_key, TEST_CAT_ABI);
    test_suite_register_cat("Registry: NtQueryKey", test_nt_query_key, TEST_CAT_ABI);
    test_suite_register_cat("Registry: SSDT slots registered", test_nt_registry_ssdt_registered, TEST_CAT_ABI);
    test_suite_register_cat("Registry: NtFlushKey", test_nt_flush_key, TEST_CAT_ABI);
    test_suite_register_cat("Registry: NtRenameKey", test_nt_rename_key, TEST_CAT_ABI);
    test_suite_register_cat("Registry: NtNotifyChangeKey pending", test_nt_notify_change_key_pending, TEST_CAT_ABI);
    test_suite_register_cat("Registry: NtUnloadKey invalid", test_nt_unload_key_invalid, TEST_CAT_ABI);
    test_suite_register_cat("Registry: advanced SSDT registered", test_nt_registry_advanced_registered, TEST_CAT_ABI);
    test_suite_register_cat("Registry: the names of a hive sort", test_registry_hive_hash_sort, TEST_CAT_ABI);
    test_suite_register_cat("Registry: which boots keep settings", test_registry_boot_in_memory, TEST_CAT_ABI);
    test_suite_register_cat("Registry: hive payload validation", test_registry_hive_payload_validation, TEST_CAT_ABI);
    test_suite_register_cat("Registry: hive oversized value rejected",
                            test_registry_hive_payload_oversized_value,
                            TEST_CAT_ABI);
    test_suite_register_cat("Registry: hive payload depth limit",
                            test_registry_hive_payload_depth_limit,
                            TEST_CAT_ABI);
    test_suite_register_cat("Registry: hive max-length names",
                            test_registry_hive_payload_max_name,
                            TEST_CAT_ABI);
    test_suite_register_cat("Hive: key names the registry cannot hold",
                            test_registry_hive_payload_bad_name, TEST_CAT_ABI);
    test_suite_register_cat("Registry: value name too long",
                            test_registry_value_name_too_long, TEST_CAT_ABI);
    test_suite_register_cat("Registry: a delete marks its hive dirty",
                            test_registry_delete_marks_hive_dirty,
                            TEST_CAT_ABI);
}

#endif /* KERNEL_TESTS */
