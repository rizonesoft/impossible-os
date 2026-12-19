/* ============================================================================
 * nt_registry.c -- NT registry syscall SSDT handlers (core CRUD + advanced)
 *
 * Wires 20 NtXxx registry operations into the SSDT, translating NT
 * object-namespace paths (\Registry\Machine\...) into Win32 RegXxx calls
 * against the existing registry engine (registry.c).
 *
 * TODO-05 sections 14 (core CRUD) and 15 (advanced: flush/notify/save/
 * restore/hive load).
 * ============================================================================ */

#include "kernel/nt/nt_registry.h"
#include "kernel/nt/ssdt.h"
#include "kernel/nt/ntstatus.h"
#include "kernel/nt/zw.h"                 /* ssdt_previous_mode, SSDT_KERNEL_MODE */
#include "kernel/security/privileges.h"   /* SeSinglePrivilegeCheck, SeBackup/SeRestorePrivilege */
#include "kernel/nt/nt_types.h"
#include "kernel/nt/service_numbers.h"
#include "kernel/klog.h"
#include "kernel/mm/heap.h"
#include "kernel/sched/task.h"
#include "kernel/ob/ob.h"
#include "kernel/ob/ob_file.h"
#include "kernel/fs/vfs.h"
#include "registry.h"

/* ---- String helpers (freestanding) -------------------------------------- */

static uint32_t nt_reg_strlen(const char *s)
{
    uint32_t len = 0;
    if (!s) return 0;
    while (s[len]) len++;
    return len;
}

static void nt_reg_memcpy(void *dst, const void *src, uint32_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    uint32_t i;
    for (i = 0; i < n; i++)
        d[i] = s[i];
}

static void nt_reg_memset(void *dst, uint8_t val, uint32_t n)
{
    uint8_t *d = (uint8_t *)dst;
    uint32_t i;
    for (i = 0; i < n; i++)
        d[i] = val;
}

/* The largest reply a query builds: a full value record, its name and data. */
#define REG_REPLY_MAX \
    (sizeof(KEY_VALUE_FULL_INFORMATION) + REG_MAX_VALUE_NAME + 1 + REG_MAX_VALUE_SIZE)
_Static_assert(REG_MAX_KEY_NAME <= REG_MAX_VALUE_NAME && REG_MAX_KEY_NAME <= 255,
               "a key record must fit REG_REPLY_MAX");

/* Hand a query's reply to its caller: the length it needs, then, when the
 * caller's buffer holds it, the record built in `out`. */
static NTSTATUS reg_reply(void *buffer, uint32_t buf_len, uint32_t *result_len,
                          const void *out, uint32_t needed)
{
    NTSTATUS st = nt_put_u32(result_len, needed);

    if (!NT_SUCCESS(st))
        return st;
    if (buf_len < needed)
        return STATUS_BUFFER_TOO_SMALL;
    /* Windows probes the buffer for its length, so none where one fits is a fault. */
    return buffer ? nt_put(buffer, out, needed) : STATUS_ACCESS_VIOLATION;
}

/* Case-insensitive prefix match.  Returns 1 if 's' starts with 'prefix'. */
static int nt_reg_prefix(const char *s, const char *prefix)
{
    while (*prefix) {
        char a = *s, b = *prefix;
        if (a >= 'A' && a <= 'Z') a += 32;
        if (b >= 'A' && b <= 'Z') b += 32;
        if (a != b) return 0;
        s++;
        prefix++;
    }
    return 1;
}

/* ---- NT path -> HKEY + subpath translation ------------------------------ */

/* NT registry paths use the object namespace format:
 *   \Registry\Machine\SOFTWARE\...  -> HKEY_LOCAL_MACHINE, "SOFTWARE\..."
 *   \Registry\User\...              -> HKEY_USERS, "..."
 *   \Registry\Machine\...           -> HKEY_LOCAL_MACHINE, "..."
 *
 * Returns the root HKEY and sets *subpath to the remainder after the root
 * prefix.  Returns NULL on unrecognized paths. */
static HKEY nt_reg_resolve_path(const char *nt_path, const char **subpath)
{
    const char *p = nt_path;

    if (!p || *p != '\\')
        return (HKEY)0;

    /* Skip leading backslash */
    p++;

    /* Must start with "Registry\" */
    if (!nt_reg_prefix(p, "Registry\\"))
        return (HKEY)0;
    p += 9;  /* skip "Registry\" */

    /* Determine root key */
    if (nt_reg_prefix(p, "Machine\\")) {
        *subpath = p + 8;
        return HKEY_LOCAL_MACHINE;
    }
    if (nt_reg_prefix(p, "Machine") && p[7] == '\0') {
        /* Exact match with no trailing path. The trailing-NUL guard stops
         * `MachineXYZ` from prefix-aliasing to the HKLM root (a wrong-object
         * open/write/delete): the with-subpath form is handled above. */
        *subpath = "";
        return HKEY_LOCAL_MACHINE;
    }
    if (nt_reg_prefix(p, "User\\")) {
        *subpath = p + 5;
        return HKEY_USERS;
    }
    if (nt_reg_prefix(p, "User") && p[4] == '\0') {
        *subpath = "";
        return HKEY_USERS;
    }
    if (nt_reg_prefix(p, "CurrentConfig\\")) {
        *subpath = p + 14;
        return HKEY_CURRENT_CONFIG;
    }
    if (nt_reg_prefix(p, "CurrentConfig") && p[13] == '\0') {
        *subpath = "";
        return HKEY_CURRENT_CONFIG;
    }

    return (HKEY)0;
}

/* ---- Names and paths from a caller ---------------------------------------
 *
 * Copied before they are used: the registry reads a name with its lock held and
 * interrupts off, where a page of the caller's that is not there may not be
 * touched, and what was checked has to be what is used. */

#define REG_PATH_BYTES 2048u    /* the longest path a service takes, its NUL included */

/* The text at SRC, up to its NUL. Longer than CAP is STATUS_INVALID_PARAMETER, as the
 * registry says of a name past its limits. */
static NTSTATUS reg_get_text(char *dst, const char *src, uint32_t cap)
{
    uint32_t pos = 0;

    while (pos < cap) {
        /* Never past the end of a page: the text may end on the last one there is. */
        uint32_t n = 64u - (uint32_t)((uintptr_t)(src + pos) & 63u);
        NTSTATUS st;

        if (n > cap - pos)
            n = cap - pos;
        st = nt_get(dst + pos, src + pos, n);
        if (!NT_SUCCESS(st))
            return st;
        for (; n > 0; n--, pos++)
            if (dst[pos] == '\0')
                return STATUS_SUCCESS;
    }
    return STATUS_INVALID_PARAMETER;
}

/* A value or key name; "" when the caller gives none. */
static NTSTATUS reg_get_name(char name[REG_MAX_VALUE_NAME + 1], const UNICODE_STRING *from)
{
    UNICODE_STRING us;
    NTSTATUS st;

    name[0] = '\0';
    if (!from)
        return STATUS_SUCCESS;
    st = nt_get(&us, from, sizeof(us));
    if (!NT_SUCCESS(st) || !us.Buffer)
        return st;
    return reg_get_text(name, (const char *)us.Buffer, REG_MAX_VALUE_NAME + 1);
}

/* The path an OBJECT_ATTRIBUTES names, in memory the caller of this frees. */
static NTSTATUS reg_get_path(char **path, const OBJECT_ATTRIBUTES *from)
{
    OBJECT_ATTRIBUTES oa;
    UNICODE_STRING us;
    NTSTATUS st;

    *path = (char *)0;
    if (!from)
        return STATUS_INVALID_PARAMETER;
    st = nt_get(&oa, from, sizeof(oa));
    if (!NT_SUCCESS(st))
        return st;
    if (!oa.ObjectName)
        return STATUS_INVALID_PARAMETER;
    st = nt_get(&us, oa.ObjectName, sizeof(us));
    if (!NT_SUCCESS(st))
        return st;
    if (!us.Buffer)
        return STATUS_INVALID_PARAMETER;
    *path = (char *)kmalloc(REG_PATH_BYTES);
    if (!*path)
        return STATUS_NO_MEMORY;
    st = reg_get_text(*path, (const char *)us.Buffer, REG_PATH_BYTES);
    if (!NT_SUCCESS(st)) {
        kfree(*path);
        *path = (char *)0;
    }
    return st;
}

/* ---- Helper: convert Win32 error to NTSTATUS ---------------------------- */

static NTSTATUS reg_win32_to_nt(long err)
{
    switch (err) {
    case ERROR_SUCCESS:          return STATUS_SUCCESS;
    case ERROR_FILE_NOT_FOUND:   return STATUS_OBJECT_NAME_NOT_FOUND;
    case ERROR_ACCESS_DENIED:    return STATUS_ACCESS_DENIED;
    case ERROR_INVALID_HANDLE:   return STATUS_INVALID_HANDLE;
    case ERROR_OUTOFMEMORY:      return STATUS_NO_MEMORY;
    case ERROR_INVALID_PARAMETER:return STATUS_INVALID_PARAMETER;
    case ERROR_MORE_DATA:        return STATUS_BUFFER_TOO_SMALL;
    case ERROR_NO_MORE_ITEMS:    return STATUS_NO_MORE_ENTRIES;
    case ERROR_KEY_DELETED:      return STATUS_KEY_DELETED;
    case ERROR_KEY_HAS_CHILDREN: return STATUS_KEY_HAS_CHILDREN;
    case ERROR_BADDB:            return STATUS_REGISTRY_CORRUPT;
    case ERROR_REGISTRY_IO_FAILED: return STATUS_REGISTRY_IO_FAILED;
    case ERROR_NOT_READY:        return STATUS_DEVICE_NOT_READY;
    case ERROR_SHUTDOWN_IN_PROGRESS: return STATUS_SHUTDOWN_IN_PROGRESS;
    case ERROR_ALREADY_EXISTS:   return STATUS_OBJECT_NAME_COLLISION;
    case ERROR_PRIVILEGE_NOT_HELD: return STATUS_PRIVILEGE_NOT_HELD;
    default:                     return STATUS_UNSUCCESSFUL;
    }
}

/* ======================================================================== */
/* NtCreateKey (SSDT 0x0090)                                               */
/*                                                                          */
/* a1 = HANDLE* KeyHandle (out)                                            */
/* a2 = ACCESS_MASK DesiredAccess                                          */
/* a3 = OBJECT_ATTRIBUTES* ObjectAttributes                                */
/* a4 = uint32_t TitleIndex                                                */
/* a5 = UNICODE_STRING* Class (ignored)                                    */
/* a6 = uint32_t CreateOptions                                             */
/* a7 = uint32_t* Disposition (out, optional): created, or opened          */
/* ======================================================================== */

static NTSTATUS NtCreateKey_handler(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                                    uint64_t a5, uint64_t a6, uint64_t a7)
{
    HANDLE *out = (HANDLE *)a1;
    OBJECT_ATTRIBUTES *oa = (OBJECT_ATTRIBUTES *)a3;
    uint32_t create_options = (uint32_t)a6;
    uint32_t desired_access = (uint32_t)a2;
    char *path;
    const char *subpath;
    HKEY root, result_key;
    uint32_t disp = 0;
    NTSTATUS st;
    long rc;

    (void)a4; (void)a5;

    if (!out)
        return STATUS_INVALID_PARAMETER;

    st = a7 ? ProbeForWriteIfUser((void *)a7, sizeof(disp), sizeof(disp)) : STATUS_SUCCESS;
    if (!NT_SUCCESS(st))
        return st;
    st = reg_get_path(&path, oa);
    if (!NT_SUCCESS(st))
        return st;

    /* Grant the caller-requested DesiredAccess on the returned handle (not a
     * blanket KEY_ALL_ACCESS); per-operation checks enforce it thereafter. */
    root = nt_reg_resolve_path(path, &subpath);
    rc = !root ? ERROR_FILE_NOT_FOUND
               : RegCreateKeyEx(root, subpath, 0, (const char *)0,
                                create_options, desired_access, (void *)0,
                                &result_key, &disp);
    kfree(path);
    if (rc != ERROR_SUCCESS)
        return reg_win32_to_nt(rc);

    /* Return a pseudo-handle: cast HKEY to HANDLE.
     * The caller uses this handle in subsequent NtXxx registry calls. */
    *out = (HANDLE)(uintptr_t)result_key;

    (void)nt_put_u32((uint32_t *)a7, disp);   /* the key is there, told or not */
    return STATUS_SUCCESS;
}

/* ======================================================================== */
/* NtOpenKey (SSDT 0x0092)                                                 */
/*                                                                          */
/* a1 = HANDLE* KeyHandle (out)                                            */
/* a2 = ACCESS_MASK DesiredAccess                                          */
/* a3 = OBJECT_ATTRIBUTES* ObjectAttributes                                */
/* ======================================================================== */

static NTSTATUS NtOpenKey_handler(uint64_t a1, uint64_t a2, uint64_t a3)
{
    HANDLE *out = (HANDLE *)a1;
    OBJECT_ATTRIBUTES *oa = (OBJECT_ATTRIBUTES *)a3;
    char *path;
    const char *subpath;
    HKEY root, result_key;
    uint32_t desired_access = (uint32_t)a2;
    NTSTATUS st;
    long rc;

    if (!out)
        return STATUS_INVALID_PARAMETER;

    st = reg_get_path(&path, oa);
    if (!NT_SUCCESS(st))
        return st;

    /* Grant the caller-requested DesiredAccess on the returned handle. */
    root = nt_reg_resolve_path(path, &subpath);
    rc = root ? RegOpenKeyEx(root, subpath, 0, desired_access, &result_key) : ERROR_FILE_NOT_FOUND;
    kfree(path);
    if (rc != ERROR_SUCCESS)
        return reg_win32_to_nt(rc);

    *out = (HANDLE)(uintptr_t)result_key;
    return STATUS_SUCCESS;
}

/* ======================================================================== */
/* NtOpenKeyEx (SSDT 0x0094)                                               */
/*                                                                          */
/* a1 = HANDLE* KeyHandle (out)                                            */
/* a2 = ACCESS_MASK DesiredAccess                                          */
/* a3 = OBJECT_ATTRIBUTES* ObjectAttributes                                */
/* a4 = uint32_t OpenOptions                                               */
/* ======================================================================== */

static NTSTATUS NtOpenKeyEx_handler(uint64_t a1, uint64_t a2, uint64_t a3,
                                    uint64_t a4)
{
    /* OpenOptions adds REG_OPTION_OPEN_LINK support; for now, delegate
     * to the same NtOpenKey path (link following is handled by the path walk). */
    (void)a4;
    return NtOpenKey_handler(a1, a2, a3);
}

/* ======================================================================== */
/* NtDeleteKey (SSDT 0x0095)                                               */
/*                                                                          */
/* a1 = HANDLE KeyHandle                                                   */
/* ======================================================================== */

static NTSTATUS NtDeleteKey_handler(uint64_t a1)
{
    HKEY hkey = (HKEY)(uintptr_t)a1;

    if (!hkey)
        return STATUS_INVALID_HANDLE;

    /* Predefined handles (HKLM, HKCU, etc.) cannot be deleted */
    if (RegIsPredefinedKey(hkey))
        return STATUS_ACCESS_DENIED;

    /* The handle, its rights, the key's children and the delete in one step; the
     * handle goes with the key. */
    return reg_win32_to_nt(reg_delete_key(hkey));
}

/* ======================================================================== */
/* NtSetValueKey (SSDT 0x0096)                                             */
/*                                                                          */
/* a1 = HANDLE KeyHandle                                                   */
/* a2 = UNICODE_STRING* ValueName                                          */
/* a3 = uint32_t TitleIndex                                                */
/* a4 = uint32_t Type                                                      */
/* a5 = void* Data                                                         */
/* a6 = uint32_t DataSize                                                  */
/* ======================================================================== */

static NTSTATUS NtSetValueKey_handler(uint64_t a1, uint64_t a2, uint64_t a3,
                                      uint64_t a4, uint64_t a5, uint64_t a6)
{
    HKEY hkey = (HKEY)(uintptr_t)a1;
    UNICODE_STRING *vname = (UNICODE_STRING *)a2;
    uint32_t type = (uint32_t)a4;
    const uint8_t *data = (const uint8_t *)a5;
    uint32_t data_size = (uint32_t)a6;
    uint8_t value[REG_MAX_VALUE_SIZE];
    char name[REG_MAX_VALUE_NAME + 1];
    NTSTATUS st;
    long rc;

    (void)a3; /* TitleIndex */

    if (!hkey)
        return STATUS_INVALID_HANDLE;

    if (!data && data_size > 0)
        return STATUS_ACCESS_VIOLATION;
    st = reg_get_name(name, vname);
    if (!NT_SUCCESS(st))
        return st;
    /* An over-long value is refused before its data is read. */
    if (data && data_size <= sizeof(value)) {
        st = nt_get(value, data, data_size);
        if (!NT_SUCCESS(st))
            return st;
        data = value;
    }
    rc = RegSetValueEx(hkey, name, 0, type, data, data_size);
    return reg_win32_to_nt(rc);
}

/* ======================================================================== */
/* NtQueryValueKey (SSDT 0x0097)                                           */
/*                                                                          */
/* a1 = HANDLE KeyHandle                                                   */
/* a2 = UNICODE_STRING* ValueName                                          */
/* a3 = KEY_VALUE_INFORMATION_CLASS                                        */
/* a4 = void* KeyValueInformation (out buffer)                             */
/* a5 = uint32_t Length (buffer size)                                      */
/* a6 = uint32_t* ResultLength (out)                                       */
/* ======================================================================== */

static NTSTATUS NtQueryValueKey_handler(uint64_t a1, uint64_t a2, uint64_t a3,
                                        uint64_t a4, uint64_t a5, uint64_t a6)
{
    HKEY hkey = (HKEY)(uintptr_t)a1;
    UNICODE_STRING *vname = (UNICODE_STRING *)a2;
    KEY_VALUE_INFORMATION_CLASS info_class = (KEY_VALUE_INFORMATION_CLASS)a3;
    void *buffer = (void *)a4;
    uint32_t buf_len = (uint32_t)a5;
    uint32_t *result_len = (uint32_t *)a6;
    uint32_t type = 0;
    uint8_t data[REG_MAX_VALUE_SIZE];
    uint32_t data_size = REG_MAX_VALUE_SIZE;
    _Alignas(8) uint8_t out[REG_REPLY_MAX];
    char name[REG_MAX_VALUE_NAME + 1];
    uint32_t name_len;
    NTSTATUS st;
    long rc;

    if (!hkey)
        return STATUS_INVALID_HANDLE;

    st = reg_get_name(name, vname);
    if (!NT_SUCCESS(st))
        return st;
    name_len = nt_reg_strlen(name);

    /* Query the value via Win32 API */
    rc = RegQueryValueEx(hkey, name, (uint32_t *)0, &type,
                         info_class == KeyValueBasicInformation ? (uint8_t *)0 : data, &data_size);
    if (rc != ERROR_SUCCESS)
        return reg_win32_to_nt(rc);

    switch (info_class) {
    case KeyValueBasicInformation: {
        uint32_t needed = __builtin_offsetof(KEY_VALUE_BASIC_INFORMATION, Name) + name_len;
        {
            KEY_VALUE_BASIC_INFORMATION *info = (KEY_VALUE_BASIC_INFORMATION *)out;
            nt_reg_memset(out, 0, needed);
            info->TitleIndex = 0;
            info->Type = type;
            info->NameLength = name_len;
            if (name_len > 0)
                nt_reg_memcpy(info->Name, name, name_len);
        }
        return reg_reply(buffer, buf_len, result_len, out, needed);
    }
    case KeyValueFullInformation: {
        uint32_t needed = __builtin_offsetof(KEY_VALUE_FULL_INFORMATION, Name) + name_len + data_size;
        {
            KEY_VALUE_FULL_INFORMATION *info = (KEY_VALUE_FULL_INFORMATION *)out;
            nt_reg_memset(out, 0, needed);
            info->TitleIndex = 0;
            info->Type = type;
            info->NameLength = name_len;
            info->DataOffset = (uint32_t)(__builtin_offsetof(KEY_VALUE_FULL_INFORMATION, Name) + name_len);
            info->DataLength = data_size;
            if (name_len > 0)
                nt_reg_memcpy(info->Name, name, name_len);
            if (data_size > 0)
                nt_reg_memcpy(out + info->DataOffset, data, data_size);
        }
        return reg_reply(buffer, buf_len, result_len, out, needed);
    }
    case KeyValuePartialInformation: {
        uint32_t needed = __builtin_offsetof(KEY_VALUE_PARTIAL_INFORMATION, Data) + data_size;
        {
            KEY_VALUE_PARTIAL_INFORMATION *info = (KEY_VALUE_PARTIAL_INFORMATION *)out;
            nt_reg_memset(out, 0, needed);
            info->TitleIndex = 0;
            info->Type = type;
            info->DataLength = data_size;
            if (data_size > 0)
                nt_reg_memcpy(info->Data, data, data_size);
        }
        return reg_reply(buffer, buf_len, result_len, out, needed);
    }
    default:
        return STATUS_INVALID_PARAMETER;
    }
}

/* ======================================================================== */
/* NtDeleteValueKey (SSDT 0x0098)                                          */
/*                                                                          */
/* a1 = HANDLE KeyHandle                                                   */
/* a2 = UNICODE_STRING* ValueName                                          */
/* ======================================================================== */

static NTSTATUS NtDeleteValueKey_handler(uint64_t a1, uint64_t a2)
{
    HKEY hkey = (HKEY)(uintptr_t)a1;
    UNICODE_STRING *vname = (UNICODE_STRING *)a2;
    char name[REG_MAX_VALUE_NAME + 1];
    NTSTATUS st;

    if (!hkey)
        return STATUS_INVALID_HANDLE;

    st = reg_get_name(name, vname);
    return NT_SUCCESS(st) ? reg_win32_to_nt(RegDeleteValue(hkey, name)) : st;
}

/* ---- A key's record, for NtEnumerateKey and NtQueryKey ------------------- */

/* Only a full record that will be written needs the longest names, which walk every
 * child and value. */
static int reg_wants_longest(KEY_INFORMATION_CLASS info_class, const void *buffer, uint32_t buf_len)
{
    return info_class == KeyFullInformation && buffer && buf_len >= (uint32_t)sizeof(KEY_FULL_INFORMATION);
}

static NTSTATUS reg_key_reply(KEY_INFORMATION_CLASS info_class, const reg_key_info_t *key,
                              void *buffer, uint32_t buf_len, uint32_t *result_len)
{
    _Alignas(8) uint8_t out[REG_REPLY_MAX];
    uint32_t name_len = nt_reg_strlen(key->name);
    uint32_t needed;

    nt_reg_memset(out, 0, sizeof(KEY_FULL_INFORMATION));
    switch (info_class) {
    case KeyBasicInformation: {
        KEY_BASIC_INFORMATION *info = (KEY_BASIC_INFORMATION *)out;

        needed = __builtin_offsetof(KEY_BASIC_INFORMATION, Name) + name_len;
        info->LastWriteTime = key->last_write;
        info->NameLength = name_len;
        nt_reg_memcpy(info->Name, key->name, name_len);
        break;
    }
    case KeyNameInformation: {
        KEY_NAME_INFORMATION *info = (KEY_NAME_INFORMATION *)out;

        needed = __builtin_offsetof(KEY_NAME_INFORMATION, Name) + name_len;
        info->NameLength = name_len;
        nt_reg_memcpy(info->Name, key->name, name_len);
        break;
    }
    case KeyFullInformation: {
        KEY_FULL_INFORMATION *info = (KEY_FULL_INFORMATION *)out;

        needed = sizeof(KEY_FULL_INFORMATION);
        info->LastWriteTime = key->last_write;
        info->ClassOffset = (uint32_t)-1;  /* no class string */
        info->SubKeys = key->sub_keys;
        info->MaxNameLen = key->max_subkey_len;
        info->Values = key->values;
        info->MaxValueNameLen = key->max_value_name;
        info->MaxValueDataLen = key->max_value_data;
        break;
    }
    case KeyNodeInformation:
    default:
        return STATUS_INVALID_PARAMETER;
    }
    return reg_reply(buffer, buf_len, result_len, out, needed);
}

/* ======================================================================== */
/* NtEnumerateKey (SSDT 0x0099)                                            */
/*                                                                          */
/* a1 = HANDLE KeyHandle                                                   */
/* a2 = uint32_t Index                                                     */
/* a3 = KEY_INFORMATION_CLASS                                              */
/* a4 = void* KeyInformation (out buffer)                                  */
/* a5 = uint32_t Length (buffer size)                                      */
/* a6 = uint32_t* ResultLength (out)                                       */
/* ======================================================================== */

static NTSTATUS NtEnumerateKey_handler(uint64_t a1, uint64_t a2, uint64_t a3,
                                       uint64_t a4, uint64_t a5, uint64_t a6)
{
    HKEY hkey = (HKEY)(uintptr_t)a1;
    uint32_t index = (uint32_t)a2;
    KEY_INFORMATION_CLASS info_class = (KEY_INFORMATION_CLASS)a3;
    void *buffer = (void *)a4;
    uint32_t buf_len = (uint32_t)a5;
    uint32_t *result_len = (uint32_t *)a6;
    reg_key_info_t info;
    long rc;

    if (!hkey)
        return STATUS_INVALID_HANDLE;

    /* The child is described under the right to list its parent: opening it would fail
     * for a handle that may only list. */
    rc = reg_enum_key(hkey, index, reg_wants_longest(info_class, buffer, buf_len), &info);
    return rc == ERROR_SUCCESS ? reg_key_reply(info_class, &info, buffer, buf_len, result_len)
                               : reg_win32_to_nt(rc);
}

/* ======================================================================== */
/* NtEnumerateValueKey (SSDT 0x009A)                                       */
/*                                                                          */
/* a1 = HANDLE KeyHandle                                                   */
/* a2 = uint32_t Index                                                     */
/* a3 = KEY_VALUE_INFORMATION_CLASS                                        */
/* a4 = void* KeyValueInformation (out buffer)                             */
/* a5 = uint32_t Length (buffer size)                                      */
/* a6 = uint32_t* ResultLength (out)                                       */
/* ======================================================================== */

static NTSTATUS NtEnumerateValueKey_handler(uint64_t a1, uint64_t a2, uint64_t a3,
                                            uint64_t a4, uint64_t a5, uint64_t a6)
{
    HKEY hkey = (HKEY)(uintptr_t)a1;
    uint32_t index = (uint32_t)a2;
    KEY_VALUE_INFORMATION_CLASS info_class = (KEY_VALUE_INFORMATION_CLASS)a3;
    void *buffer = (void *)a4;
    uint32_t buf_len = (uint32_t)a5;
    uint32_t *result_len = (uint32_t *)a6;
    char vname[REG_MAX_VALUE_NAME + 1];
    uint32_t vname_size = REG_MAX_VALUE_NAME + 1;
    uint32_t type = 0;
    uint8_t data[REG_MAX_VALUE_SIZE];
    uint32_t data_size = REG_MAX_VALUE_SIZE;
    _Alignas(8) uint8_t out[REG_REPLY_MAX];
    long rc;
    uint32_t name_len;

    if (!hkey)
        return STATUS_INVALID_HANDLE;

    rc = RegEnumValue(hkey, index, vname, &vname_size,
                      (uint32_t *)0, &type, info_class == KeyValueBasicInformation ? (uint8_t *)0 : data,
                      &data_size);
    if (rc == ERROR_NO_MORE_ITEMS)
        return STATUS_NO_MORE_ENTRIES;
    if (rc != ERROR_SUCCESS)
        return reg_win32_to_nt(rc);

    name_len = nt_reg_strlen(vname);

    switch (info_class) {
    case KeyValueBasicInformation: {
        uint32_t needed = __builtin_offsetof(KEY_VALUE_BASIC_INFORMATION, Name) + name_len;
        {
            KEY_VALUE_BASIC_INFORMATION *info = (KEY_VALUE_BASIC_INFORMATION *)out;
            nt_reg_memset(out, 0, needed);
            info->TitleIndex = 0;
            info->Type = type;
            info->NameLength = name_len;
            if (name_len > 0)
                nt_reg_memcpy(info->Name, vname, name_len);
        }
        return reg_reply(buffer, buf_len, result_len, out, needed);
    }
    case KeyValueFullInformation: {
        uint32_t needed = __builtin_offsetof(KEY_VALUE_FULL_INFORMATION, Name) + name_len + data_size;
        {
            KEY_VALUE_FULL_INFORMATION *info = (KEY_VALUE_FULL_INFORMATION *)out;
            nt_reg_memset(out, 0, needed);
            info->TitleIndex = 0;
            info->Type = type;
            info->NameLength = name_len;
            info->DataOffset = (uint32_t)(__builtin_offsetof(KEY_VALUE_FULL_INFORMATION, Name) + name_len);
            info->DataLength = data_size;
            if (name_len > 0)
                nt_reg_memcpy(info->Name, vname, name_len);
            if (data_size > 0)
                nt_reg_memcpy(out + info->DataOffset, data, data_size);
        }
        return reg_reply(buffer, buf_len, result_len, out, needed);
    }
    case KeyValuePartialInformation: {
        uint32_t needed = __builtin_offsetof(KEY_VALUE_PARTIAL_INFORMATION, Data) + data_size;
        {
            KEY_VALUE_PARTIAL_INFORMATION *info = (KEY_VALUE_PARTIAL_INFORMATION *)out;
            nt_reg_memset(out, 0, needed);
            info->TitleIndex = 0;
            info->Type = type;
            info->DataLength = data_size;
            if (data_size > 0)
                nt_reg_memcpy(info->Data, data, data_size);
        }
        return reg_reply(buffer, buf_len, result_len, out, needed);
    }
    default:
        return STATUS_INVALID_PARAMETER;
    }
}

/* ======================================================================== */
/* NtQueryKey (SSDT 0x009B)                                                */
/*                                                                          */
/* a1 = HANDLE KeyHandle                                                   */
/* a2 = KEY_INFORMATION_CLASS                                              */
/* a3 = void* KeyInformation (out buffer)                                  */
/* a4 = uint32_t Length (buffer size)                                      */
/* a5 = uint32_t* ResultLength (out)                                       */
/* ======================================================================== */

static NTSTATUS NtQueryKey_handler(uint64_t a1, uint64_t a2, uint64_t a3,
                                   uint64_t a4, uint64_t a5)
{
    HKEY hkey = (HKEY)(uintptr_t)a1;
    KEY_INFORMATION_CLASS info_class = (KEY_INFORMATION_CLASS)a2;
    void *buffer = (void *)a3;
    uint32_t buf_len = (uint32_t)a4;
    uint32_t *result_len = (uint32_t *)a5;
    reg_key_info_t info;
    long rc;

    if (!hkey)
        return STATUS_INVALID_HANDLE;

    rc = reg_query_key(hkey, reg_wants_longest(info_class, buffer, buf_len), &info);
    return rc == ERROR_SUCCESS ? reg_key_reply(info_class, &info, buffer, buf_len, result_len)
                               : reg_win32_to_nt(rc);
}

/* ============================================================================
 * Advanced Registry Operations
 * ============================================================================ */

/* ======================================================================== */
/* NtFlushKey (SSDT 0x009C)                                                */
/*                                                                          */
/* a1 = HANDLE KeyHandle                                                   */
/*                                                                          */
/* Flushes dirty registry keys to their backing hive files. The parameter  */
/* selects a specific key's hive in Windows; our implementation flushes    */
/* all dirty hives (registry_flush iterates the hive table).               */
/* ======================================================================== */

static NTSTATUS NtFlushKey_handler(uint64_t a1)
{
    HKEY hkey = (HKEY)(uintptr_t)a1;
    long wrc;

    if (!hkey)
        return STATUS_INVALID_HANDLE;

    /* Per-hive flush: only the hive containing hkey is saved, so an unrelated
     * dirty hive's I/O error cannot fail this call. */
    wrc = RegFlushKey(hkey);
    /* Every failure is surfaced: with no C: nothing is kept, and a handle may
     * have been closed meanwhile. */
    return reg_win32_to_nt(wrc);
}

/* ======================================================================== */
/* NtNotifyChangeKey (SSDT 0x009D)                                         */
/*                                                                          */
/* Registry change notifications. Not implemented: requires async I/O      */
/* completion infrastructure and per-key watcher lists.                    */
/* -> XREF: 02-kernel-core/TODO-14-registry-completion.md (change notifs) */
/* ======================================================================== */

static NTSTATUS NtNotifyChangeKey_handler(void)
{
    /* SCOPE-GAP-ALLOWED: blocked on registry watcher infrastructure */
    return STATUS_NOT_IMPLEMENTED;
}

/* ======================================================================== */
/* NtRenameKey (SSDT 0x009F)                                               */
/*                                                                          */
/* a1 = HANDLE KeyHandle                                                   */
/* a2 = UNICODE_STRING* NewName                                            */
/* ======================================================================== */

static NTSTATUS NtRenameKey_handler(uint64_t a1, uint64_t a2)
{
    HKEY hkey = (HKEY)(uintptr_t)a1;
    UNICODE_STRING *nn = (UNICODE_STRING *)a2;
    char name[REG_MAX_VALUE_NAME + 1];
    NTSTATUS st;

    if (!hkey)
        return STATUS_INVALID_HANDLE;
    if (!nn)
        return STATUS_INVALID_PARAMETER;
    if (RegIsPredefinedKey(hkey))
        return STATUS_ACCESS_DENIED;

    st = reg_get_name(name, nn);
    return NT_SUCCESS(st) ? reg_win32_to_nt(RegRenameKey(hkey, (const char *)0, name)) : st;
}

/* ======================================================================== */
/* NtSaveKey (SSDT 0x00A0)                                                 */
/*                                                                          */
/* a1 = HANDLE KeyHandle                                                   */
/* a2 = HANDLE FileHandle                                                  */
/*                                                                          */
/* Serializes the key's subtree to the hive file backing FileHandle.       */
/* FileHandle must be an open handle to an empty file on a mounted drive.  */
/* ======================================================================== */

static NTSTATUS NtSaveKey_handler(uint64_t a1, uint64_t a2)
{
    HKEY hkey = (HKEY)(uintptr_t)a1;
    long rc;

    (void)a2;

    if (!hkey)
        return STATUS_INVALID_HANDLE;

    /* Subtree export is gated on SeBackupPrivilege (mirrors the Win32
     * RegSaveKey ordering). The FileHandle-to-path resolution + hive I/O body
     * is deferred to the registry save/restore completion work, so a caller
     * that passes the privilege gate gets STATUS_NOT_SUPPORTED, not a spurious
     * privilege denial. */
    rc = reg_check_access(hkey, KEY_READ);
    if (rc != ERROR_SUCCESS)
        return reg_win32_to_nt(rc);
    if (!SeSinglePrivilegeCheck(&SeBackupPrivilege, ssdt_previous_mode()))
        return STATUS_PRIVILEGE_NOT_HELD;
    return STATUS_NOT_SUPPORTED;   /* FileHandle->hive body deferred */
}

/* ======================================================================== */
/* NtRestoreKey (SSDT 0x00A2)                                              */
/*                                                                          */
/* a1 = HANDLE KeyHandle                                                   */
/* a2 = HANDLE FileHandle                                                  */
/* a3 = uint32_t Flags (REG_WHOLE_HIVE_VOLATILE, REG_NO_LAZY_FLUSH, etc.)  */
/*                                                                          */
/* Deserializes a hive file into the key subtree.                          */
/* ======================================================================== */

static NTSTATUS NtRestoreKey_handler(uint64_t a1, uint64_t a2, uint64_t a3)
{
    HKEY hkey = (HKEY)(uintptr_t)a1;
    long rc;

    (void)a2; (void)a3;

    if (!hkey)
        return STATUS_INVALID_HANDLE;

    /* Subtree import is gated on SeRestorePrivilege (mirrors the Win32
     * RegRestoreKey ordering). The FileHandle-to-path resolution + atomic
     * replace body is deferred to the registry save/restore completion work, so
     * a caller past the privilege gate gets STATUS_NOT_SUPPORTED. */
    rc = reg_check_access(hkey, KEY_WRITE);
    if (rc != ERROR_SUCCESS)
        return reg_win32_to_nt(rc);
    if (!SeSinglePrivilegeCheck(&SeRestorePrivilege, ssdt_previous_mode()))
        return STATUS_PRIVILEGE_NOT_HELD;
    return STATUS_NOT_SUPPORTED;   /* FileHandle->hive body deferred */
}

/* ======================================================================== */
/* NtLoadKey (SSDT 0x00A3)                                                 */
/*                                                                          */
/* a1 = OBJECT_ATTRIBUTES* TargetKey (registry mountpoint)                 */
/* a2 = OBJECT_ATTRIBUTES* SourceFile (hive file path)                     */
/* ======================================================================== */

static NTSTATUS NtLoadKey_handler(uint64_t a1, uint64_t a2)
{
    OBJECT_ATTRIBUTES *target_oa = (OBJECT_ATTRIBUTES *)a1;
    OBJECT_ATTRIBUTES *source_oa = (OBJECT_ATTRIBUTES *)a2;
    char *target, *source;
    const char *subpath, *file;
    NTSTATUS st;
    HKEY root;
    long rc;

    st = reg_get_path(&target, target_oa);
    if (!NT_SUCCESS(st))
        return st;
    st = reg_get_path(&source, source_oa);
    if (!NT_SUCCESS(st)) {
        kfree(target);
        return st;
    }

    /* Strip \??\ device namespace prefix from source path if present */
    file = nt_reg_prefix(source, "\\??\\") ? source + 4 : source;

    root = nt_reg_resolve_path(target, &subpath);
    rc = root ? hive_load_key(file, root, subpath) : ERROR_FILE_NOT_FOUND;
    kfree(source);
    kfree(target);
    return reg_win32_to_nt(rc);
}

/* ======================================================================== */
/* NtUnloadKey (SSDT 0x00A5)                                               */
/*                                                                          */
/* a1 = OBJECT_ATTRIBUTES* TargetKey                                       */
/* ======================================================================== */

static NTSTATUS NtUnloadKey_handler(uint64_t a1)
{
    OBJECT_ATTRIBUTES *oa = (OBJECT_ATTRIBUTES *)a1;
    const char *subpath;
    NTSTATUS st;
    char *path;
    HKEY root;
    long rc;

    st = reg_get_path(&path, oa);
    if (!NT_SUCCESS(st))
        return st;
    root = nt_reg_resolve_path(path, &subpath);
    /* Must specify a specific subkey; cannot unload a root */
    if (!root)
        rc = ERROR_FILE_NOT_FOUND;
    else
        rc = subpath[0] == '\0' ? ERROR_ACCESS_DENIED : reg_unload_key(root, subpath);
    kfree(path);
    return reg_win32_to_nt(rc);
}

/* ======================================================================== */
/* NtSaveKeyEx (0x00A1), NtLoadKeyEx (0x00A4), NtUnloadKeyEx (0x00A6)      */
/*                                                                          */
/* What the base call does, with the Windows parameter list. A parameter    */
/* that asks for what the base call does not do is refused, never ignored.  */
/* ======================================================================== */

/* a3 = Format: REG_STANDARD_FORMAT, REG_LATEST_FORMAT, REG_NO_COMPRESSION */
static NTSTATUS NtSaveKeyEx_handler(uint64_t a1, uint64_t a2, uint64_t a3)
{
    uint32_t format = (uint32_t)a3;

    if (format != 1 && format != 2 && format != 4)
        return STATUS_INVALID_PARAMETER;
    return NtSaveKey_handler(a1, a2);
}

/* a3 = Flags, a4 = TrustClassKey, a5 = Event, a6 = DesiredAccess,
 * a7 = RootHandle (out), a8 = Reserved */
static NTSTATUS NtLoadKeyEx_handler(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                                    uint64_t a5, uint64_t a6, uint64_t a7, uint64_t a8)
{
    (void)a6;   /* the access of a RootHandle */

    if ((uint32_t)a3 || a4 || a5 || a7 || a8)
        return STATUS_NOT_SUPPORTED;
    return NtLoadKey_handler(a1, a2);
}

/* a2 = Event, set when the hive has gone */
static NTSTATUS NtUnloadKeyEx_handler(uint64_t a1, uint64_t a2)
{
    if (a2)
        return STATUS_NOT_SUPPORTED;
    return NtUnloadKey_handler(a1);
}

/* ---- SSDT Registration -------------------------------------------------- */

void nt_registry_register_ssdt(void)
{
    /* Core CRUD */
    ssdt_register(SSDT_ENTRY(SSDT_NtCreateKey, NtCreateKey_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtOpenKey, NtOpenKey_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtOpenKeyEx, NtOpenKeyEx_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtDeleteKey, NtDeleteKey_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtSetValueKey, NtSetValueKey_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtQueryValueKey, NtQueryValueKey_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtDeleteValueKey, NtDeleteValueKey_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtEnumerateKey, NtEnumerateKey_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtEnumerateValueKey, NtEnumerateValueKey_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtQueryKey, NtQueryKey_handler));

    /* Advanced: flush / notify / rename / save / restore / hive load */
    ssdt_register(SSDT_ENTRY(SSDT_NtFlushKey, NtFlushKey_handler));
    ssdt_register(SSDT_ENTRY_UNBUILT(SSDT_NtNotifyChangeKey, NtNotifyChangeKey_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtRenameKey, NtRenameKey_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtSaveKey, NtSaveKey_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtSaveKeyEx, NtSaveKeyEx_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtRestoreKey, NtRestoreKey_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtLoadKey, NtLoadKey_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtLoadKeyEx, NtLoadKeyEx_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtUnloadKey, NtUnloadKey_handler));
    ssdt_register(SSDT_ENTRY(SSDT_NtUnloadKeyEx, NtUnloadKeyEx_handler));

    klog(LOG_INFO, "nt",
         "NT registry: 20 handlers registered (S14 core + S15 advanced)");
}
