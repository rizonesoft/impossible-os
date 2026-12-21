/* ============================================================================
 * registry.h -- Windows-Compatible Registry System
 *
 * Replaces the Codex system with a Win32-compatible hierarchical registry.
 * Uses the same API naming as Win32 (RegOpenKeyEx, RegSetValueEx, etc.),
 * the same root keys (HKEY_LOCAL_MACHINE, HKEY_CURRENT_USER, etc.), and
 * the same value types (REG_SZ, REG_DWORD, REG_BINARY, etc.).
 *
 * Storage: in-memory tree backed by two fixed-capacity, frame-backed pools
 * (512 keys, 1024 values) reached through the HHDM -- not static arrays, so
 * registry_init() requires a live PMM + direct map (see registry.c header).
 * Persistence: binary hive files with crash-safe journaling (future).
 *
 * Tree structure (examples):
 *   HKLM\System\Display\Width = 1280 (REG_DWORD)
 *   HKLM\System\Theme\DarkMode = 1 (REG_DWORD)
 *   HKCU\Shell\Prompt = "C:\>" (REG_SZ)
 *   HKLM\Hardware\CPU\Vendor = "GenuineIntel" (REG_SZ)
 * ============================================================================ */

#pragma once

#include "kernel/types.h"
#include "kernel/boot_init.h"   /* boot_result_t -- registry_init() propagates BOOT_FATAL */

/* ---- Value types (match Win32 constants) ---- */

#define REG_NONE           0   /* No defined value type           */
#define REG_SZ             1   /* Null-terminated string          */
#define REG_EXPAND_SZ      2   /* String with environment vars    */
#define REG_BINARY         3   /* Raw binary data                 */
#define REG_DWORD          4   /* 32-bit unsigned integer         */
#define REG_DWORD_BIG_ENDIAN 5 /* 32-bit big-endian (rare)       */
#define REG_LINK           6   /* Symbolic link (reserved)        */
#define REG_MULTI_SZ       7   /* Array of null-terminated strings */
#define REG_QWORD         11   /* 64-bit unsigned integer         */

/* ---- Limits ---- */

#define REG_MAX_KEY_NAME     255   /* Max key name length (chars)          */
#define REG_MAX_VALUE_NAME   255   /* Max value name length (chars)        */
#define REG_MAX_VALUE_SIZE   512   /* Max value data size (bytes)          */
#define REG_MAX_PATH         512   /* Max full path length (chars)         */
#define REG_CHILD_BUCKETS     16   /* Hash buckets per key for child lookup */

/* ---- Error codes (match Win32 subset) ---- */

#define ERROR_SUCCESS           0
#define ERROR_FILE_NOT_FOUND    2
#define ERROR_ACCESS_DENIED     5
#define ERROR_INVALID_HANDLE    6
#define ERROR_OUTOFMEMORY      14
#define ERROR_SHUTDOWN_IN_PROGRESS 1115   /* power off has begun the last save: nothing more is changed */
#define ERROR_NOT_READY        21   /* the volume the hives are on is not mounted */
#define ERROR_INVALID_PARAMETER 87
#define ERROR_UNSUPPORTED_TYPE 1630  /* RegGetValue: the value is there, of a type not asked for */
#define ERROR_MORE_DATA        234
#define ERROR_NO_MORE_ITEMS    259
#define ERROR_IO_PENDING       997   /* RegUnregisterNotify: off, but a call is still running */
#define ERROR_KEY_DELETED     1018
#define ERROR_KEY_HAS_CHILDREN 1020  /* NtDeleteKey on a key with keys below it */
#define ERROR_BADDB 1009               /* a hive file is missing or damaged */
#define ERROR_REGISTRY_IO_FAILED 1016  /* hive flush/save I/O failure */
#define ERROR_ALREADY_EXISTS   183   /* RegRenameKey: target name in use */
#define ERROR_PRIVILEGE_NOT_HELD 1314 /* RegSaveKey/RestoreKey: SeBackup/SeRestore not held */
#define ERROR_NOT_SUPPORTED      50   /* operation valid but not yet implemented for this object */
#define REG_FORCE_RESTORE      0x00000008  /* RegRestoreKey: wipe existing subtree first */

/* ---- Access rights (match Win32 subset) ---- */

#define KEY_READ           0x20019
#define KEY_WRITE          0x20006
#define KEY_ALL_ACCESS     0xF003F
#define KEY_QUERY_VALUE    0x0001
#define KEY_SET_VALUE      0x0002
#define KEY_CREATE_SUB_KEY 0x0004
#define KEY_ENUMERATE_SUB_KEYS 0x0008
#define KEY_NOTIFY         0x0010
#define KEY_CREATE_LINK    0x0020
#define DELETE             0x00010000   /* DELETE standard right (RegDeleteKey) */
#define MAXIMUM_ALLOWED    0x02000000   /* samDesired: grant the maximum the DACL permits */
#define REG_MAX_KEY_DEPTH  512          /* Max key path depth (backslash-separated levels) */
/* Recursion cap for the on-disk hive parser (walk_key, registry_hive_parse.c), which
 * runs on an 8 KiB kernel stack, also inside a watcher's callback: its frames hold
 * no name, and a hive that nests deeper is refused. Realistic paths are far shallower. */
#define HIVE_MAX_PARSE_DEPTH 12
/* GENERIC_* rights (mapped onto KEY_* by reg_effective_access); guarded so a
 * TU that also pulls acl.h / nt_types.h does not double-define. */
#ifndef GENERIC_READ
#define GENERIC_READ       0x80000000
#define GENERIC_WRITE      0x40000000
#define GENERIC_EXECUTE    0x20000000
#define GENERIC_ALL        0x10000000
#endif

/* ---- Security / key flags ---- */

#define REG_OPTION_NON_VOLATILE 0x00000000  /* RegCreateKeyEx dwOptions: persisted */
#define REG_OPTION_VOLATILE     0x00000001  /* RegCreateKeyEx dwOptions: RAM-only  */

#define REG_FLAG_VOLATILE       0x01   /* Key not persisted to disk           */
#define REG_FLAG_READONLY       0x02   /* Key is read-only                    */
#define REG_FLAG_HKCU_REDIRECT  0x08   /* HKCU: redirects to HKU\{user}       */
#define REG_FLAG_HKCR_MERGED    0x10   /* HKCR: merged HKLM+HKCU Classes view */
#define REG_FLAG_ALLOCATED      0x80   /* Pool slot is in use                 */

/* ---- Change-notification filters (Win32 RegNotifyChangeKeyValue) ---- */

#define REG_NOTIFY_CHANGE_NAME       0x01 /* sub-key create/delete       */
#define REG_NOTIFY_CHANGE_ATTRIBUTES 0x02 /* key metadata change         */
#define REG_NOTIFY_CHANGE_LAST_SET   0x04 /* value create/modify/delete  */
#define REG_NOTIFY_CHANGE_SECURITY   0x08 /* security descriptor change  */

/* ---- Registry value ---- */

typedef struct reg_value {
    char               name[REG_MAX_VALUE_NAME + 1];
    uint32_t           type;        /* REG_* type code               */
    uint8_t            data[REG_MAX_VALUE_SIZE];
    uint32_t           data_size;   /* Actual bytes used in data[]   */
    struct reg_value  *next;        /* Linked list within a key      */
    struct reg_key    *owner;       /* The key that holds it         */
    uint32_t           hash;        /* Of the key and the folded name */
    uint16_t           index_next;  /* Next in its index bucket: pool slot + 1 */
} reg_value_t;

/* ---- Registry key ---- */

struct reg_watcher;   /* forward decl -- change-notification watcher (below) */

typedef struct reg_key {
    char               name[REG_MAX_KEY_NAME + 1];
    struct reg_key    *parent;       /* Parent key (NULL for roots)  */
    struct reg_key    *children[REG_CHILD_BUCKETS]; /* FNV-1a hash buckets */
    struct reg_key    *hash_next;    /* Collision chain within bucket */
    uint32_t           name_hash;    /* Of the folded name; set where the key is linked */
    uint32_t           child_count;  /* Number of child keys         */
    reg_value_t       *values;       /* Linked list of values        */
    reg_value_t       *last_value;   /* Its end; NULL: not known     */
    uint32_t           value_count;  /* Number of values             */
    /* monotonic uptime_ns() at last mutation; converted to FILETIME at query time */
    uint64_t           last_write_time;
    uint32_t           flags;        /* REG_FLAG_* bits              */
    /* Self-relative SD blob; NOT owned (points at the static SeCreateDefaultSD
     * default) -- never freed. */
    const void        *security_descriptor;
    /* Head of the singly-linked list of change-notification watchers on this
     * key (threaded via reg_watcher_t.next; slots live in reg_watcher_pool). */
    struct reg_watcher *watchers;
} reg_key_t;

/* ---- Change-notification watcher ----
 *
 * A callback registered against a key (and optionally its subtree) that fires
 * when a matching mutation (name/value/attributes) occurs.  The Win32-facing
 * event/semaphore-driven RegNotifyChangeKeyValue + NtNotifyChangeKey path (with
 * KEY_NOTIFY enforcement + hEvent object references) lands with the registry
 * syscall work; this is the kernel-internal callback engine that subsystems
 * (theme, display) use.  key_path is the end of the path, as much of it as
 * REG_MAX_PATH holds: a longer one has lost its start. */
typedef void (*reg_notify_fn)(const char *key_path, uint32_t change_type,
                              const char *value_name,  /* NULL if not applicable */
                              void *ctx);

typedef struct reg_watcher {
    uint64_t            watcher_id;   /* monotonic 64-bit id (never reused; 0 invalid) */
    reg_key_t          *key;          /* key this watcher is attached to      */
    uint32_t            filter;       /* REG_NOTIFY_CHANGE_* bitmask          */
    int                 watch_subtree;
    reg_notify_fn       callback;
    void               *ctx;
    int                 active;       /* 0 once unregistered/torn down        */
    uint64_t            hit_count;    /* telemetry: total fires               */
    uint64_t            coalesce_ms;  /* min ms between fires (0 = off)       */
    uint64_t            last_fired_ms;/* last fire timestamp (ms)             */
    struct reg_watcher *next;         /* next watcher on the same key         */
} reg_watcher_t;

/* ---- HKEY handle ---- */

typedef struct {
    reg_key_t *key;         /* Pointer to the open key   */
    uint32_t   access;      /* Access mode (KEY_* bits)  */
} reg_handle_t;

/* HKEY is an opaque pointer to a handle.  Predefined handles use
 * sentinel addresses that registry_init() maps to root keys. */
typedef reg_handle_t *HKEY;

/* ---- Predefined root key handles ---- */

/* Sentinel addresses -- never dereferenced directly.  The API functions
 * detect these and map them to the corresponding root reg_key_t. */
#define HKEY_CLASSES_ROOT      ((HKEY)(uintptr_t)0x80000000)
#define HKEY_CURRENT_USER      ((HKEY)(uintptr_t)0x80000001)
#define HKEY_LOCAL_MACHINE     ((HKEY)(uintptr_t)0x80000002)
#define HKEY_USERS             ((HKEY)(uintptr_t)0x80000003)
#define HKEY_CURRENT_CONFIG    ((HKEY)(uintptr_t)0x80000005)

/* ---- Pool configuration ---- */

/* Slots are never used twice in a boot, and all that is saved is loaded again at the
 * next start, beside what that start makes itself. So while settings are saved, each
 * hive has room of its own (REG_KEYS_HIVE), with more for the defaults a start adds,
 * and what no hive saves has the rest: whichever copy of a hive a start loads, it fits
 * whatever the others hold and whatever the machine has. A hive's room fits in one
 * file (HIVE_MAX_DATA_SIZE). What the largest machine reports: 16 CPUs of 11 values,
 * 16 memory modules of 8, 16 updatable devices of 8 and 12, 64 firmware tables of 5. */
#define REG_HIVE_COUNT          3    /* SYSTEM, SOFTWARE, DEFAULT; HARDWARE is made anew each boot */
#define REG_KEYS_HIVE         512
#define REG_KEYS_DEFAULTS      32
#define REG_KEYS_UNSAVED      320
#define REG_VALUES_HIVE      1024
#define REG_VALUES_DEFAULTS   128
#define REG_VALUES_UNSAVED   1536
#define REG_KEY_POOL_SIZE    (REG_HIVE_COUNT * (REG_KEYS_HIVE + REG_KEYS_DEFAULTS) + REG_KEYS_UNSAVED)
#define REG_VALUE_POOL_SIZE  (REG_HIVE_COUNT * (REG_VALUES_HIVE + REG_VALUES_DEFAULTS) + REG_VALUES_UNSAVED)

/* ---- Lifecycle API ---- */

/* Initialize the registry: zero pools, create predefined root keys.
 * Must be called once during kernel boot. Returns BOOT_FATAL if the
 * predefined root keys cannot be allocated (registry unusable -> boot
 * recovery branch); BOOT_OK otherwise. */
boot_result_t registry_init(void);

/* ---- Internal: pool statistics (for debug logging) ---- */

uint32_t reg_keys_used(void);
uint32_t reg_values_used(void);

/* ---- Value type aliases ---- */

#define REG_DWORD_LITTLE_ENDIAN  REG_DWORD   /* Explicit alias (Win32) */

/* ---- Link key flag ---- */

#define REG_FLAG_LINK       0x04   /* Key is a symbolic link (REG_LINK) */

/* ---- Value type helpers ---- */

/* Return a human-readable name for a REG_* type code (e.g., "REG_SZ").
 * Returns "REG_UNKNOWN" for unrecognized types. */
const char *reg_type_name(uint32_t type);

/* Expand %VARIABLE% tokens in 'src' (REG_EXPAND_SZ semantics).
 * Looks up variables via the registry under HKLM\System\Environment.
 * Writes the expanded string to 'dst' (max 'dst_size' bytes).
 * Returns the number of bytes written (including null terminator),
 * or 0 on error / buffer too small ('dst' then holds the start of it). */
uint32_t reg_expand_sz(const char *src, char *dst, uint32_t dst_size);

/* ---- REG_MULTI_SZ helpers ----
 *
 * REG_MULTI_SZ encoding: each string is null-terminated, followed by
 * the next string. The entire sequence ends with a double null:
 *   "foo\0bar\0baz\0\0"
 */

/* Count the number of strings in a MULTI_SZ buffer.
 * 'data' must be double-null-terminated. */
uint32_t reg_multi_sz_count(const uint8_t *data, uint32_t data_size);

/* Get the Nth string (0-based) from a MULTI_SZ buffer.
 * Returns a pointer into 'data', or NULL if index out of range. */
const char *reg_multi_sz_get(const uint8_t *data, uint32_t data_size,
                              uint32_t index);

/* Pack an array of strings into MULTI_SZ format.
 * 'strings' is an array of 'count' null-terminated strings.
 * Writes packed data to 'out' (max 'out_size' bytes).
 * Returns total bytes written (including final double-null),
 * or 0 if buffer too small. */
uint32_t reg_multi_sz_pack(const char **strings, uint32_t count,
                            uint8_t *out, uint32_t out_size);

/* ---- HKCU / HKCR redirection ---- */

/* Set the current user name for HKCU → HKU\{user} redirection.
 * Must be called during user login. Max 255 chars. */
void reg_set_current_user(const char *username);

/* Populate factory-default values in the registry tree.
 * Maps old Codex paths to Win32-style paths under HKLM/HKU. */
void registry_populate_defaults(void);

/* ---- Handle pool ---- */

#define REG_HANDLE_POOL_SIZE  128   /* Max simultaneously open handles */

/* ---- Disposition constants (RegCreateKeyEx) ---- */

#define REG_CREATED_NEW_KEY      0x00000001
#define REG_OPENED_EXISTING_KEY  0x00000002

/* ---- Win32-Compatible Key Operations ---- */

/* Open a sub-key relative to hKey.  Walks backslash-separated path.
 * Follows REG_LINK keys transparently.
 * Returns ERROR_SUCCESS on success, ERROR_FILE_NOT_FOUND if not found. */
long RegOpenKeyEx(HKEY hKey, const char *lpSubKey, uint32_t ulOptions,
                  uint32_t samDesired, HKEY *phkResult);

/* Create or open a sub-key.  Creates intermediate keys as needed.
 * *lpdwDisposition set to REG_CREATED_NEW_KEY or REG_OPENED_EXISTING_KEY.
 * lpClass, lpSecurityAttributes, and dwReserved are ignored (Win32 compat). */
long RegCreateKeyEx(HKEY hKey, const char *lpSubKey, uint32_t dwReserved,
                    const char *lpClass, uint32_t dwOptions,
                    uint32_t samDesired, void *lpSecurityAttributes,
                    HKEY *phkResult, uint32_t *lpdwDisposition);

/* Close an open key handle.  Predefined handles (HKLM etc.) are no-ops. */
long RegCloseKey(HKEY hKey);

/* Delete a sub-key and all its values (key must have no child keys).
 * Returns ERROR_ACCESS_DENIED if child keys exist (use RegDeleteTree). */
long RegDeleteKey(HKEY hKey, const char *lpSubKey);

/* Recursively delete a sub-key and all its children + values. */
long RegDeleteTree(HKEY hKey, const char *lpSubKey);

/* Delete the key a handle is open on (NtDeleteKey). Needs DELETE. A key with
 * keys below it is ERROR_KEY_HAS_CHILDREN; a root or the root of a hive in the
 * table is ERROR_ACCESS_DENIED. Closes the handle when the key went. */
long reg_delete_key(HKEY hKey);

/* Take the key `path` names below `root` out of the tree, with everything below
 * it (NtUnloadKey). ERROR_ACCESS_DENIED for a root and for a hive in the table. */
long reg_unload_key(HKEY root, const char *path);

/* ---- Advanced key operations (Win32) ---- */

/* Recursively copy all sub-keys + values of hKeySrc\lpSubKey into hKeyDest.
 * Requires KEY_READ on source, KEY_WRITE on destination. */
long RegCopyTree(HKEY hKeySrc, const char *lpSubKey, HKEY hKeyDest);

/* Rename the sub-key lpSubKeyName names, or the handle's own key when it is NULL or
 * empty, in place. Needs DELETE. ERROR_ALREADY_EXISTS when another key beside it has
 * the name; ERROR_INVALID_PARAMETER for an empty or over-long name or one with a
 * '\\'; ERROR_ACCESS_DENIED for a root and for a key found by its fixed name. */
long RegRenameKey(HKEY hKey, const char *lpSubKeyName, const char *lpNewKeyName);

/* Serialize the sub-tree rooted at hKey to a standalone .hive file at lpFile.
 * Requires SeBackupPrivilege (fail-closed until TODO-15 SePrivilegeCheck lands). */
long RegSaveKey(HKEY hKey, const char *lpFile, void *lpSecurityAttributes);

/* Restore a .hive file into the sub-tree rooted at hKey.  REG_FORCE_RESTORE
 * (0x8) wipes the existing sub-tree first.  Requires SeRestorePrivilege
 * (fail-closed until TODO-15 SePrivilegeCheck lands). */
long RegRestoreKey(HKEY hKey, const char *lpFile, uint32_t dwFlags);

/* KCB (Key Control Block) LRU cache diagnostics: cumulative hit / miss counts
 * for the recently-accessed (parent, name) -> child resolution cache.  Used by
 * the unit test to assert the hot-key hit rate; either pointer may be NULL. */
void reg_kcb_get_stats(uint64_t *hits, uint64_t *misses);

/* ---- Change notifications (kernel-internal callback engine) ---- */

#define REG_WATCHER_POOL_SIZE 64   /* watchers there can be at once */

/* Register a change-notification callback on hKey (and its subtree if
 * watch_subtree).  filter is a REG_NOTIFY_CHANGE_* bitmask; coalesce_ms rate-
 * limits fires (0 = every change).  Returns a non-zero watcher id, or 0 on a
 * bad handle / exhausted 64-slot pool.  A call of the registry tells a watcher
 * once per kind of change (names, values), when the change is complete.  What
 * callbacks change goes into the call of a watcher whose turn in this round is still
 * to come; the others are told when all have returned, with no value name, in up to
 * three more rounds.  A callback has to return: it must not end its thread.
 * So only a thread changes the registry: an interrupt leaves it to a thread.
 * A CPU that runs no threads yet may do it in a deferred call, which is all it runs.
 * Kernel-internal: no KEY_NOTIFY check (the Win32 hKey path
 * enforces access). */
uint64_t reg_notify_register(HKEY hKey, uint32_t filter, int watch_subtree,
                             reg_notify_fn callback, void *ctx,
                             uint64_t coalesce_ms);

/* Take a watcher off and wait for a call of it that is running elsewhere: after
 * ERROR_SUCCESS or ERROR_FILE_NOT_FOUND (no such watcher, or its key was deleted)
 * the context may be freed. ERROR_IO_PENDING where the caller cannot wait (inside a
 * callback, raised IRQL, interrupts off): it is off, but a call still runs. */
long RegUnregisterNotify(uint64_t watcher_id);

/* Check if an HKEY is a predefined sentinel (HKLM, HKCU, etc.).
 * Returns 1 for predefined handles, 0 for user-allocated handles. */
int RegIsPredefinedKey(HKEY hKey);

/* ---- RegGetValue flags (RRF_*) ---- */

#define RRF_RT_REG_SZ        0x00000002   /* Accept REG_SZ results         */
#define RRF_RT_REG_EXPAND_SZ 0x00000004   /* Accept REG_EXPAND_SZ          */
#define RRF_RT_REG_BINARY    0x00000008   /* Accept REG_BINARY             */
#define RRF_RT_REG_DWORD     0x00000010   /* Accept REG_DWORD              */
#define RRF_RT_REG_QWORD     0x00000040   /* Accept REG_QWORD              */
#define RRF_RT_ANY           0x0000FFFF   /* Accept any type               */
#define RRF_NOEXPAND         0x10000000   /* Don't expand REG_EXPAND_SZ    */
/* One string, as it is stored, expanded or not. */
#define RRF_RT_STRING           (RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_NOEXPAND)

/* ---- Win32-Compatible Value Operations ---- */

/* Set or create a named value under hKey.
 * NULL/empty valueName = default "(Default)" value. */
long RegSetValueEx(HKEY hKey, const char *lpValueName, uint32_t Reserved,
                   uint32_t dwType, const uint8_t *lpData, uint32_t cbData);

/* Query a named value.  If buffer too small, sets *lpcbData to required
 * size and returns ERROR_MORE_DATA.  If lpData is NULL, just returns size. */
long RegQueryValueEx(HKEY hKey, const char *lpValueName, uint32_t *lpReserved,
                     uint32_t *lpType, uint8_t *lpData, uint32_t *lpcbData);

/* Convenience: open subKey + query value + optional REG_EXPAND_SZ expansion.
 * dwFlags: RRF_RT_* for type filtering, RRF_NOEXPAND to skip expansion. An expanded
 * value is a REG_SZ, so RRF_RT_REG_EXPAND_SZ needs RRF_NOEXPAND. A string is given with
 * its NUL and a REG_MULTI_SZ with both, also when the value was stored without.
 * ERROR_MORE_DATA leaves nothing to use in pvData: an expanded value is then empty. */
long RegGetValue(HKEY hKey, const char *lpSubKey, const char *lpValue,
                 uint32_t dwFlags, uint32_t *pdwType,
                 void *pvData, uint32_t *pcbData);

/* Delete a named value from hKey. */
long RegDeleteValue(HKEY hKey, const char *lpValueName);

/* ---- Values that belong together ----
 *
 * Each call is one hold of the registry: no other CPU sees, or makes, half of it.
 * The key is the one `subkey` names below hKey, or hKey itself when it is NULL. */

#define REG_SNAPSHOT_MAX 16u        /* keys in one reg_snapshot_values */
#define REG_PUT_MAX 16u             /* values in one reg_put_values */
#define REG_GET_MAX 16u             /* values in one reg_get_values */

typedef struct {
    const char *name;               /* NULL or empty: the unnamed value */
    uint32_t    type;
    const void *data;
    uint32_t    size;
    int         remove;             /* take the value out; none of that name is no error */
} reg_put_t;

/* Set and take out values of one key, which is made when it is missing and one is set:
 * all of them, or nothing when one is not valid or there is no room for all. One name twice is
 * ERROR_INVALID_PARAMETER. Watchers hear of it once per kind of change. */
long reg_put_values(HKEY hKey, const char *subkey, const reg_put_t *values, uint32_t n);

/* A REG_SZ, taken out where TEXT is NULL; and a REG_DWORD. Both point at what they are given. */
reg_put_t reg_put_string(const char *name, const char *text);
reg_put_t reg_put_dword(const char *name, const uint32_t *value);

typedef struct {
    const char *name;
    uint32_t    flags;              /* RRF_*, as for RegGetValue */
    void       *data;               /* NULL: only its type and size */
    uint32_t    size;               /* in: the room; out: what the value takes */
    uint32_t    type;               /* out */
    long        rc;                 /* out: what RegGetValue would have returned */
} reg_get_t;

/* Get values of one key. Fails, with no value looked at, only when the key cannot be
 * read or there are more than REG_GET_MAX; what is wrong with one request is that
 * one's result. */
long reg_get_values(HKEY hKey, const char *subkey, reg_get_t *values, uint32_t n);

typedef struct {
    HKEY        root;
    const char *path;
} reg_source_t;

/* One value in a snapshot. Its name follows, then its data, each with a NUL after it
 * that is in neither length. */
typedef struct {
    uint32_t length;                /* from this record to the next */
    uint32_t source;                /* index of its key */
    uint32_t type;
    uint32_t name_len;
    uint32_t size;
    uint32_t reserved;
} reg_record_t;

static inline const char *reg_record_name(const reg_record_t *r)
{
    return (const char *)(r + 1);
}

static inline const uint8_t *reg_record_data(const reg_record_t *r)
{
    return (const uint8_t *)(r + 1) + r->name_len + 1u;
}

/* Copy every value of several keys into BUF, which is aligned to 8. A key that is not
 * there, or cannot be read, has none. *needed is what they take; ERROR_MORE_DATA when
 * that is more than SIZE, and then BUF holds nothing to use. More than REG_SNAPSHOT_MAX
 * keys are ERROR_INVALID_PARAMETER. */
long reg_snapshot_values(const reg_source_t *sources, uint32_t n, void *buf, uint32_t size, uint32_t *needed);

/* A key as it stood at one moment. */
typedef struct {
    char     name[REG_MAX_KEY_NAME + 1];
    uint32_t sub_keys;
    uint32_t values;
    uint32_t max_subkey_len;    /* these three only when the longest were asked for */
    uint32_t max_value_name;
    uint32_t max_value_data;
    uint32_t sd_size;
    uint64_t last_write;        /* FILETIME */
} reg_key_info_t;

/* Describe the handle's key (KEY_QUERY_VALUE), or the child at `index` under the
 * right to list its parent (KEY_ENUMERATE_SUB_KEYS), so a handle that may only list
 * need not open the child. `longest` also walks the names and values below it. */
long reg_query_key(HKEY hKey, int longest, reg_key_info_t *out);
long reg_enum_key(HKEY hKey, uint32_t index, int longest, reg_key_info_t *out);

/* Check that an open HKEY was granted at least `required_mask` (KEY_* bits).
 * Predefined root sentinels have implicit full access.  Returns ERROR_SUCCESS
 * if granted, ERROR_ACCESS_DENIED otherwise, ERROR_INVALID_HANDLE for a NULL
 * or freed handle.  This is the KEY_* access-rights enforcement chokepoint;
 * every public RegXxx entry point calls it before acting. */
long reg_check_access(HKEY hKey, uint32_t required_mask);

/* Convert a stored monotonic last_write_time (uptime_ns at mutation) to a
 * Windows FILETIME (100-ns since 1601) at read time.  Returns 0 for a
 * never-written key or before the wall clock is sourced.  Used by RegQueryInfoKey
 * / RegEnumKeyEx and the NtQueryKey / NtEnumerateKey info-class handlers so the
 * LastWriteTime they report is a real FILETIME, not raw ticks. */
uint64_t reg_last_write_filetime(uint64_t stored_uptime_ns);

/* Force an immediate synchronous flush of the single hive containing hKey
 * (walks the parent chain to the hive root, saves that hive only).  Volatile
 * keys have no hive backing: returns ERROR_SUCCESS (no-op).  Returns
 * ERROR_INVALID_HANDLE for a bad handle, or a save-failure code on I/O error. */
long RegFlushKey(HKEY hKey);

/* ---- Win32-Compatible Enumeration ---- */

/* Enumerate child keys by 0-based index.
 * Returns key name, name size, and last write time.
 * Returns ERROR_NO_MORE_ITEMS when index >= child count. */
long RegEnumKeyEx(HKEY hKey, uint32_t dwIndex, char *lpName,
                  uint32_t *lpcchName, uint32_t *lpReserved,
                  char *lpClass, uint32_t *lpcchClass,
                  uint64_t *lpftLastWriteTime);

/* Enumerate values by 0-based index.
 * Returns value name, type, and data.
 * Returns ERROR_NO_MORE_ITEMS when index >= value count.
 * Returns ERROR_MORE_DATA if data buffer too small. */
long RegEnumValue(HKEY hKey, uint32_t dwIndex, char *lpValueName,
                  uint32_t *lpcchValueName, uint32_t *lpReserved,
                  uint32_t *lpType, uint8_t *lpData, uint32_t *lpcbData);

/* Query key metadata: sub-key count, value count, max name/data sizes,
 * and last write time.  Any output pointer may be NULL. */
long RegQueryInfoKey(HKEY hKey, char *lpClass, uint32_t *lpcchClass,
                     uint32_t *lpReserved, uint32_t *lpcSubKeys,
                     uint32_t *lpcbMaxSubKeyLen,
                     uint32_t *lpcbMaxClassLen,
                     uint32_t *lpcValues, uint32_t *lpcbMaxValueNameLen,
                     uint32_t *lpcbMaxValueLen, uint32_t *lpcbSecurityDescriptor,
                     uint64_t *lpftLastWriteTime);

/* ---- Typed Convenience Helpers ---- */

/* Read/write REG_DWORD (uint32_t) */
long RegGetDword(HKEY hKey, const char *lpValueName, uint32_t *pValue);
/* Set a value only where the key has none of that name, of whatever type. */
void reg_default_dword(HKEY hKey, const char *name, uint32_t value);
void reg_default_string(HKEY hKey, const char *name, const char *value);
long RegSetDword(HKEY hKey, const char *lpValueName, uint32_t dwValue);

/* Read/write REG_SZ (null-terminated string) */
long RegGetString(HKEY hKey, const char *lpValueName,
                  char *lpBuf, uint32_t cbBuf);
long RegSetString(HKEY hKey, const char *lpValueName, const char *lpString);

/* Read/write REG_QWORD (uint64_t) */
long RegGetQword(HKEY hKey, const char *lpValueName, uint64_t *pValue);
long RegSetQword(HKEY hKey, const char *lpValueName, uint64_t qwValue);

/* One-shot: open key, read value, close key.
 * Combines RegOpenKeyEx + RegQueryValueEx + RegCloseKey. */
long RegReadKeyValue(HKEY hRootKey, const char *lpPath,
                     const char *lpValueName, uint32_t *lpType,
                     uint8_t *lpData, uint32_t *lpcbData);

/* ---- Hive File Format ---- */

#define HIVE_MAGIC         0x48474552U   /* "REGH" in little-endian */
#define HIVE_VERSION       2             /* the one format; version 1 had no data_crc */
#define HIVE_HEADER_SIZE   4096
#define HIVE_ROOT_NAME_MAX 64

/* On-disk hive file header (4096 bytes, page-aligned) */
typedef struct __attribute__((packed)) {
    uint32_t magic;                          /* HIVE_MAGIC ("REGH") */
    uint32_t version;                        /* HIVE_VERSION */
    uint32_t checksum;                       /* CRC32 of header (with this field zeroed) */
    uint32_t data_crc;                       /* CRC32 of the payload */
    uint64_t timestamp;                      /* PIT ticks at save time */
    char     root_name[HIVE_ROOT_NAME_MAX];  /* Root key name (e.g. "SYSTEM") */
    uint32_t total_keys;                     /* Number of keys in file */
    uint32_t total_values;                   /* Number of values in file */
    uint32_t data_offset;                    /* Offset to first key record */
    uint32_t data_size;                      /* Total size of key+value data */
    uint64_t sequence;                       /* one more at each save; 0 in a file from before it */
    uint8_t  padding[HIVE_HEADER_SIZE - 112]; /* Pad to 4096 bytes */
} hive_header_t;
_Static_assert(sizeof(hive_header_t) == HIVE_HEADER_SIZE, "the hive header is one page");
_Static_assert(__builtin_offsetof(hive_header_t, data_crc) == 12 &&
                   __builtin_offsetof(hive_header_t, data_size) == 100 &&
                   __builtin_offsetof(hive_header_t, sequence) == 104,
               "the fields stay where they are on disk");

/* Largest payload a hive may declare (data_size): no save writes a longer one. */
#define HIVE_MAX_DATA_SIZE (1024u * 1024u)

/* A journal: this page, then the pages of the new hive file it lists, in that order.
 * Laid over the hive they were made against, they give the new one, which its own
 * checksums prove; a journal proves only its header. */
#define HIVE_PAGE_SIZE     4096u
#define HIVE_PAGES_MAX     (HIVE_MAX_DATA_SIZE / HIVE_PAGE_SIZE + 1u)
#define HIVE_LOG_MAGIC     0x4A474552U   /* "REGJ" in little-endian */
#define HIVE_LOG_VERSION   1u
/* What `installed` gets. Any value but 0 counts, and the checksum cannot cover a field that is
 * written later, so it takes every bit of it to go bad to make a journal pending again. */
#define HIVE_LOG_INSTALLED 0xFFFFFFFFu
/* The highest save number a save writes or a load ranks: a state is ranked by its number and one
 * more, and the rank above every number is the whole hive's. */
#define HIVE_SEQUENCE_MAX  (~0ull - 2u)
typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t checksum;                       /* CRC32 of this page, with this field and `installed` zeroed */
    uint32_t installed;                      /* 0 until the hive itself has the pages: see below */
    uint64_t sequence;                       /* the new hive's */
    uint32_t base_checksum;                  /* of the hive header it was made against */
    uint32_t image_len;                      /* header and payload of the new hive */
    uint32_t page_count;
    uint16_t page[HIVE_PAGES_MAX];           /* ascending, the header's page 0 always first */
    uint8_t  padding[HIVE_PAGE_SIZE - 36u - 2u * HIVE_PAGES_MAX];
} __attribute__((packed)) hive_log_header_t;
_Static_assert(sizeof(hive_log_header_t) == HIVE_PAGE_SIZE && HIVE_HEADER_SIZE == HIVE_PAGE_SIZE,
               "both headers are one page");
_Static_assert(__builtin_offsetof(hive_log_header_t, installed) == 12 &&
                   __builtin_offsetof(hive_log_header_t, page) == 36,
               "the fields stay where they are on disk");
/* A journal is written over an older one with its mark set. A disk writes a sector whole, so a
 * write cut short leaves the new sequence with the new mark (0), or the old one with the old. */
_Static_assert(__builtin_offsetof(hive_log_header_t, installed) / 512u ==
                       (__builtin_offsetof(hive_log_header_t, base_checksum) + 3u) / 512u &&
                   __builtin_offsetof(hive_log_header_t, magic) / 512u == 0,
               "a journal's mark is in one sector with its sequence");

/* registry_hive_parse.c: the one reader of the on-disk hive layout. */

/* Called for each key and value in file order. key() returns the handle that
 * the key's own values and children are passed (NULL rejects the file);
 * value() returns < 0 to reject. data is the value's bytes in the file, valid
 * only for the call. */
typedef struct hive_visitor {
    void *(*key)(void *ctx, void *parent, const char *name);
    int   (*value)(void *ctx, void *key, const char *name, uint32_t type,
                   const uint8_t *data, uint32_t size);
    void  *ctx;
} hive_visitor_t;

/* Whose hive a payload is: its root record's name, in OUT. 0, or -1 for none. */
int hive_payload_name(const uint8_t *data, uint32_t size, char out[REG_MAX_KEY_NAME + 1]);

/* Walk a payload. With vis == NULL nothing is called and nothing is written:
 * the validation pass. 0 = the records are well formed, every name and value
 * is in bounds, nesting is at most HIVE_MAX_PARSE_DEPTH, and they end exactly
 * at size. *keys_out and *values_out count the root key and every value. */
int hive_parse_payload(const uint8_t *data, uint32_t size, void *root,
                       const hive_visitor_t *vis, uint32_t *keys_out,
                       uint32_t *values_out);

/* The validation pass, also requiring the counts the header declared. */
int hive_validate_payload(const uint8_t *data, uint32_t size,
                          uint32_t expected_keys, uint32_t expected_values,
                          uint32_t *keys_out, uint32_t *values_out);

/* The validation pass, also refusing a key that holds two subkeys or two values of
 * one name, in any case. HASH has a place for each key and value expected. */
int hive_payload_names_once(const uint8_t *data, uint32_t size, uint32_t expected_keys, uint32_t expected_values,
                            uint64_t *hash);

/* Sort COUNT hashes, smallest first: how many places were moved. */
uint64_t hive_sort_hashes(uint64_t *hash, uint32_t count);

/* Magic, version, data offset and a data size in (0, HIVE_MAX_DATA_SIZE].
 * The CRC is checked by the caller, which holds a mutable copy. */
int hive_header_fields_ok(const hive_header_t *hdr);

/* Whether two names are one to the registry, whatever their case. */
int registry_same_name(const char *a, const char *b);

/* Whether a journal of HAVE bytes holds every page its header lists, and lists only
 * pages of its image. */
int hive_log_fields_ok(const hive_log_header_t *log, uint32_t have);

/* The image a journal (its fields checked) makes of BASE, of which HAVE bytes are there:
 * OUT is zeroed memory of the image's pages. */
void hive_log_lay(const hive_log_header_t *log, const uint8_t *base, uint32_t have, uint8_t *out);

/* Serialize a root key tree to a hive file on disk.
 * Returns 0 on success, -1 on error. Nothing is written when the tree is one
 * no load accepts, when the hive or a journal cannot be read, since either may
 * be the only whole copy, or when the disk holds the same already. A backup that
 * cannot be read gets another name. */
int hive_save(reg_key_t *root, const char *filepath);

/* Deserialize one hive file into an existing root key tree.
 * Returns number of values loaded, or -1 on error, or when a watcher told of the
 * load took the key away. On corrupt file: logs warning, returns -1 (caller uses defaults).
 * Marks no hive: the caller knows whether the tree now differs from its file. */
int hive_load(const char *filepath, reg_key_t *root);

/* Load a hive file into the key SUBKEY of ROOT, made when missing. The file is
 * read and proven first, so one that cannot be loaded (ERROR_BADDB, or
 * ERROR_OUTOFMEMORY when the pools cannot hold it) changes nothing. */
long hive_load_key(const char *filepath, HKEY root, const char *subkey);

/* Load the newest whole state of the hive at PATH (registry_hive_files.h); one there is
 * no room for is passed over. Leaves the copies as they are, but for one set aside.
 * Returns the number of values loaded, or -1 when no copy loads. *HELD is set when the
 * tree may be older than a copy that could not be read or had no room: saved, it would
 * replace the better copy. *STALE is set when the tree did not come from the hive itself,
 * which the next save puts right. *KEPT is the number of the set a file that fails to
 * read was kept in, else 0. *OLDER is set when the tree is older than a save known to have
 * finished: a copy it was in is damaged or had no room. */
int hive_load_best(const char *path, reg_key_t *root, uint8_t *held, uint8_t *stale, uint32_t *kept,
                   uint8_t *older);

/* A thread is dead: a callback it was in is over (sched.c). */
struct thread;
void registry_thread_gone(const struct thread *thr);

/* The frames of the key and value pools, both or neither (registry_init). */
typedef struct {
    void     *keys, *values;
    uintptr_t keys_phys, values_phys;
    uint64_t  keys_pages, values_pages;
} reg_pools_t;

typedef void *(*reg_frames_alloc_fn)(uint64_t bytes, uintptr_t *phys, uint64_t *pages);
typedef uint64_t (*reg_frames_free_fn)(uintptr_t phys, uint64_t pages);

int registry_make_pools(reg_pools_t *pools, uint64_t key_bytes, uint64_t value_bytes, reg_frames_alloc_fn alloc,
                        reg_frames_free_fn give_back);

/* Record a stop under HKLM\SYSTEM\LastBugCheck. For a caller about to halt: waits a
 * bounded time for the lock, tells nobody, logs nothing. */
void registry_record_stop(uint32_t code, const uint64_t params[4], uint64_t now_ns);

#ifdef KERNEL_TESTS
/* The child of a key by name, made when `make` is set; NULL when there is none. */
reg_key_t *registry_test_child(reg_key_t *parent, const char *name, int make);
/* Hold the registry lock, as a CPU stopped in the middle of a change does. */
uint64_t registry_test_lock(void);
void registry_test_unlock(uint64_t flags);
/* Record a call to a watcher as running on a thread, and take it off: whether it was
 * still there. `n` is below 3. */
void registry_test_run_add(uint32_t n, const struct thread *thr);
int registry_test_run_take(uint32_t n);
/* Names compared by value lookups since it was last asked. */
uint32_t registry_test_value_compares(void);
int hive_validate_payload_for_test(const uint8_t *data, uint32_t data_size,
                                   uint32_t expected_keys,
                                   uint32_t expected_values);
/* Replace hive IDX's pending-flush flag with VALUE and return the previous
 * flag, or -1 when the hive table is not wired yet.  Lets a test observe
 * which mutations mark their hive dirty and restore the flag afterwards. */
int registry_test_hive_dirty_swap(uint32_t idx, uint8_t value);
/* Wire (ON != 0) or unwire the hive table and return whether it was wired.
 * A test boot never wires it (its settings are not kept); a test that checks
 * dirty tracking wires it for its own duration and restores the old state.
 * Either way saving has not ended (registry_end_saving). */
int registry_test_hive_wire(int on);
/* Exchange whether the registry found no C: to load from. */
int registry_test_hives_unavailable_swap(int on);
/* One turn of the saving thread. */
int registry_test_flush_due(void);
/* As at the start of a boot, before any heap limit was set in the registry. */
void registry_test_heap_policy_forget(void);
/* Exchange hive IDX's held state (see hive_load_best) with VALUE. */
int registry_test_hive_held_swap(uint32_t idx, uint8_t value);
/* Exchange how much of the key or value pool is used; a test puts the old
 * figure back. */
uint32_t registry_test_key_pool_swap(uint32_t next);
uint32_t registry_test_value_pool_swap(uint32_t next);
/* How much of hive IDX's room is used, or with REG_HIVE_COUNT of what none saves. */
void registry_test_room_swap(uint32_t idx, uint32_t *keys, uint32_t *values);
/* Keys and values of an image compared with the tree for room since the last call. */
uint32_t registry_test_hive_compared(void);
/* The copy hive_load_best takes for the hive at PATH, its path in OUT[160]; NULL for none. */
const char *hive_source_for_test(const char *path, char *out);
/* The hive a load takes for PATH, up to CAP bytes of it: its length, or 0 for none. */
uint32_t registry_test_hive_bytes(const char *path, uint8_t *buf, uint32_t cap);
/* Whether the state a load of PATH takes is older than a save known to have finished; -1 for none. */
int registry_test_hive_older(const char *path);
/* Times a hive was marked, and hives marked and trees read for a save without the
 * lock that every change is made under, each since the last call. */
uint32_t registry_test_mark_count(void);
/* What the calling thread has the registry do, counted from _begin on. HIVE_READ: pages of a
 * hive's files read, a page once a read; PAGE_COMPARE: pages of a new hive compared with the old;
 * LOG_COMPARE: pages of a journal compared with the hive; READ_PAGES: pages a read of a file takes. */
enum reg_work { REG_WORK_CHILD_COMPARE, REG_WORK_MEASURE, REG_WORK_CRC, REG_WORK_HIVE_ROOT, REG_WORK_HIVE_DIR,
                REG_WORK_JOURNAL_PAGE, REG_WORK_HIVE_READ, REG_WORK_PAGE_COMPARE, REG_WORK_LOG_COMPARE,
                REG_WORK_READ_PAGES, REG_WORK_COUNT };
void registry_test_work_begin(void);
uint32_t registry_test_work_end(uint32_t out[REG_WORK_COUNT]);     /* all of it together */
uint32_t registry_test_name_hash(const char *name);
uint32_t registry_test_unlocked_marks(void);
/* 1 when the last stop record was written with interrupts on. */
uint32_t registry_test_stop_interruptible(void);
uint32_t registry_test_unlocked_reads(void);
/* 1 while a save of the hive at PATH runs. */
int registry_test_save_locked(const char *path);
/* Take (HOLD != 0) or release the save lock of the hive at PATH, as a save of
 * it would, and the threads waiting for it. */
void registry_test_save_hold(const char *path, int hold);
uint32_t registry_test_save_waiters(const char *path);
/* Exchange where hive IDX hangs (the variable holding its parent key) and its
 * file with the caller's: a test flushes a tree of its own to a RAM volume. */
void registry_test_hive_swap(uint32_t idx, reg_key_t ***parent, const char **path);
#endif

/* ---- Hive Disk Layout ---- */

#define REG_HIVE_DIR   "C:\\Impossible\\System\\Config\\Registry"

/* A hive's dirty mark: saved, changed since, or being saved. The last stays if
 * the saving thread ends before its save does, so it too means unsaved. */
#define HIVE_MARK_CLEAN   0u
#define HIVE_MARK_DIRTY   1u
#define HIVE_MARK_SAVING  2u

/* Save one hive and settle its dirty mark, under its save lock: 0, or -1 with
 * the mark set again. */
#define HIVE_SAVE_LOCKS      16u
uint32_t hive_save_lock_of(const char *path);
int hive_flush(reg_key_t *root, const char *filepath, uint8_t *dirty);

/* Start the thread that saves changed hives, every HIVE_SAVE_PERIOD_MS. A hive
 * whose save fails is tried again after registry_save_wait_ms() of the last
 * wait, twice as long each time up to the longest; the others do not wait for it.
 * Only once the scheduler is up: task_init() forgets every thread made before it.
 * Does nothing in a boot that keeps the registry in memory. */
#define HIVE_SAVE_PERIOD_MS      5000u
#define HIVE_SAVE_PERIOD_MAX_MS  300000u
#define REGISTRY_SAVER_STACK     16384u
#define HIVE_LAST_TRIES          3u         /* saves of one hive at shutdown, while they fail */
void registry_start_saver(void);
uint32_t registry_save_wait_ms(uint32_t last_ms);

/* The last save, before the volumes are closed. From its start every change of
 * the registry is refused with ERROR_SHUTDOWN_IN_PROGRESS, so each one accepted is
 * saved; it waits for a save that is running, and none starts after it.
 * Returns as registry_flush_checked(). */
int registry_end_saving(void);

/* Flush dirty hives with status reporting, after any save of a hive already
 * running: power off and restart rest on it.  Returns 0 on success, or the
 * number of hives whose save failed (>0), or -1 if the registry is not
 * ready to flush (no mount, not initialized).  Used by NtFlushKey to
 * propagate I/O errors to user mode. */
int registry_flush_checked(void);

/* True once the on-disk hive layer has engaged this boot (ready + hive table
 * initialized by the first save/load) -- a LATCH that stays true even if C:
 * later unmounts, because recoverable hive copies (main + journal + .bak) may
 * already exist. Deliberately NOT a current-mount test (that would re-open the
 * absorb path for disk-originated secrets after an unmount). Side-effect free:
 * unlike registry_flush_checked() it does NOT trigger a hive save. Used by
 * one-shot-secret consumers that must NOT absorb a value whose bytes could
 * survive in an on-disk recovery source. */
int registry_persistence_active(void);

/* Save all hives to disk unconditionally (for clean shutdown). */
void registry_save_all(void);

/* Load every hive file into the tree and switch saving on. Before the defaults,
 * which fill in what is missing. A missing file is skipped. With no C: there
 * is nothing to load or save, and RegFlushKey() says so from then on. */
void registry_load_hives(void);

/* HKLM\HARDWARE\RegistryRecovery: a value for each hive, by its name, whose files could
 * not all be read at this start. */
#define REG_RECOVERY_PATH  "HARDWARE\\RegistryRecovery"
#define REG_RECOVERY_OLDER 1u       /* settings may be older: a file was set aside */
#define REG_RECOVERY_HELD  2u       /* changes are not saved until a restart reads the hive */
int registry_boot_in_memory(int tests_in_image, int test, int debug);

/* Add one to the saved number of this boot and return it, or 0 when it could
 * not be written. Windows keeps it in the same value (BootId). */
uint32_t registry_count_boot(void);
