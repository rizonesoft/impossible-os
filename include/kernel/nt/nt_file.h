/* ============================================================================
 * nt_file.h -- NT file I/O constants for NtCreateFile / NtOpenFile
 *
 * CreateDisposition, CreateOptions, FileAttributes, and IOSB Information
 * values matching the Windows NT native API convention.
 * ============================================================================ */

#pragma once

/* ---- CreateDisposition (NtCreateFile a5) -------------------------------- */

#define FILE_SUPERSEDE      0   /* if exists: replace; if not: create */
#define FILE_OPEN           1   /* file must exist */
#define FILE_CREATE         2   /* file must NOT exist */
#define FILE_OPEN_IF        3   /* open if exists, create if not */
#define FILE_OVERWRITE      4   /* file must exist, truncate */
#define FILE_OVERWRITE_IF   5   /* truncate if exists, create if not */

/* ---- CreateOptions (NtCreateFile a6 low 16 bits) ------------------------ */

#define FILE_DIRECTORY_FILE             0x00000001
#define FILE_WRITE_THROUGH              0x00000002
#define FILE_SEQUENTIAL_ONLY            0x00000004
#define FILE_NO_INTERMEDIATE_BUFFERING  0x00000008
#define FILE_SYNCHRONOUS_IO_ALERT       0x00000010
#define FILE_SYNCHRONOUS_IO_NONALERT    0x00000020
#define FILE_NON_DIRECTORY_FILE         0x00000040
#define FILE_RANDOM_ACCESS              0x00000800
#define FILE_DELETE_ON_CLOSE            0x00001000

/* ---- FileAttributes ----------------------------------------------------- */

#define FILE_ATTRIBUTE_READONLY     0x00000001
#define FILE_ATTRIBUTE_HIDDEN       0x00000002
#define FILE_ATTRIBUTE_SYSTEM       0x00000004
#define FILE_ATTRIBUTE_DIRECTORY    0x00000010
#define FILE_ATTRIBUTE_ARCHIVE      0x00000020
#define FILE_ATTRIBUTE_NORMAL       0x00000080
#define FILE_ATTRIBUTE_TEMPORARY    0x00000100

/* ---- IoStatusBlock.Information values ----------------------------------- */

#define FILE_SUPERSEDED     0
#define FILE_OPENED         1
#define FILE_CREATED        2
#define FILE_OVERWRITTEN    3
#define FILE_EXISTS         4
#define FILE_DOES_NOT_EXIST 5

/* ---- FILE_INFORMATION_CLASS (NtQueryInformationFile / NtSetInformationFile) */

#define FileBasicInformation              4
#define FileStandardInformation           5
#define FileNameInformation               9
#define FileRenameInformation            10
#define FileDispositionInformation       13
#define FilePositionInformation          14
#define FileAllInformation               18
#define FileAllocationInformation        19
#define FileEndOfFileInformation         20
#define FileNetworkOpenInformation       34

/* ---- Directory enumeration info classes (NtQueryDirectoryFile) ---------- */

#define FileDirectoryInformation          1
#define FileBothDirectoryInformation      3
#define FileIdBothDirectoryInformation   37

/* ---- File information structures ---------------------------------------- */

#include "kernel/nt/filetime.h"
#include "kernel/nt/nt_types.h"   /* OBJECT_ATTRIBUTES for nt_file_oa_path */

typedef struct {
    FILETIME CreationTime;
    FILETIME LastAccessTime;
    FILETIME LastWriteTime;
    FILETIME ChangeTime;
    uint32_t FileAttributes;
    uint32_t _pad;
} FILE_BASIC_INFORMATION;

struct vfs_node;
NTSTATUS nt_file_apply_basic_info(struct vfs_node *node, const FILE_BASIC_INFORMATION *bi);
/* A VFS time (vfs_stat), Unix seconds as every filesystem records them, as the FILETIME a query
 * returns: 0 for a time the filesystem does not keep. */
FILETIME nt_file_vfs_time(uint32_t secs);

typedef struct {
    uint64_t AllocationSize;
    uint64_t EndOfFile;
    uint32_t NumberOfLinks;
    uint8_t  DeletePending;
    uint8_t  Directory;
    uint16_t _pad;
} FILE_STANDARD_INFORMATION;

typedef struct {
    uint32_t FileNameLength;     /* in bytes */
    uint16_t FileName[260];      /* UTF-16LE, not null-terminated */
} FILE_NAME_INFORMATION;

typedef struct {
    uint64_t CurrentByteOffset;
} FILE_POSITION_INFORMATION;

typedef struct {
    uint64_t EndOfFile;
} FILE_END_OF_FILE_INFORMATION;

typedef struct {
    uint64_t AllocationSize;
} FILE_ALLOCATION_INFORMATION;

typedef struct {
    uint8_t DeleteFile;
} FILE_DISPOSITION_INFORMATION;

typedef struct {
    uint8_t  ReplaceIfExists;
    uint8_t  _pad[7];
    uint64_t RootDirectory;      /* 0 = absolute path */
    uint32_t FileNameLength;     /* in bytes */
    uint16_t FileName[260];      /* UTF-16LE */
} FILE_RENAME_INFORMATION;

typedef struct {
    FILETIME CreationTime;
    FILETIME LastAccessTime;
    FILETIME LastWriteTime;
    FILETIME ChangeTime;
    uint64_t AllocationSize;
    uint64_t EndOfFile;
    uint32_t FileAttributes;
    uint32_t _pad;
} FILE_NETWORK_OPEN_INFORMATION;

/* ---- Directory enumeration structures ---------------------------------- */

/* Variable-length: FileName extends past the struct.
 * NextEntryOffset = 0 for the last entry in the buffer.
 * All entries are 8-byte aligned via NextEntryOffset padding. */

typedef struct {
    uint32_t NextEntryOffset;
    uint32_t FileIndex;
    FILETIME CreationTime;
    FILETIME LastAccessTime;
    FILETIME LastWriteTime;
    FILETIME ChangeTime;
    uint64_t EndOfFile;
    uint64_t AllocationSize;
    uint32_t FileAttributes;
    uint32_t FileNameLength;   /* bytes, not chars */
    uint16_t FileName[1];      /* variable length UTF-16LE */
} FILE_DIRECTORY_INFORMATION;

typedef struct {
    uint32_t NextEntryOffset;
    uint32_t FileIndex;
    FILETIME CreationTime;
    FILETIME LastAccessTime;
    FILETIME LastWriteTime;
    FILETIME ChangeTime;
    uint64_t EndOfFile;
    uint64_t AllocationSize;
    uint32_t FileAttributes;
    uint32_t FileNameLength;   /* bytes */
    uint32_t EaSize;           /* 0 -- no extended attributes */
    uint8_t  ShortNameLength;  /* bytes */
    uint8_t  _pad;
    uint16_t ShortName[12];    /* 8.3 alias, UTF-16LE */
    uint16_t FileName[1];      /* variable length */
} FILE_BOTH_DIR_INFORMATION;

typedef struct {
    uint32_t NextEntryOffset;
    uint32_t FileIndex;
    FILETIME CreationTime;
    FILETIME LastAccessTime;
    FILETIME LastWriteTime;
    FILETIME ChangeTime;
    uint64_t EndOfFile;
    uint64_t AllocationSize;
    uint32_t FileAttributes;
    uint32_t FileNameLength;   /* bytes */
    uint32_t EaSize;
    uint8_t  ShortNameLength;
    uint8_t  _pad;
    uint16_t ShortName[12];
    uint16_t _pad2;
    uint64_t FileId;           /* unique file identifier */
    uint16_t FileName[1];      /* variable length */
} FILE_ID_BOTH_DIR_INFORMATION;

/* Fixed-size portion (before FileName[]) for each struct. MUST be the byte
 * offset of FileName, NOT `sizeof - sizeof(uint16_t)`: the u64 members force
 * trailing struct padding after the u16 FileName[1], so `sizeof - 2` over-counts
 * by the pad (e.g. 70 vs the real 64) -- inflating entry_size, wasting buffer
 * space, and rejecting Windows-sized buffers with STATUS_BUFFER_OVERFLOW. */
#define FILE_DIR_INFO_FIXED_SIZE \
    __builtin_offsetof(FILE_DIRECTORY_INFORMATION, FileName)
#define FILE_BOTH_DIR_INFO_FIXED_SIZE \
    __builtin_offsetof(FILE_BOTH_DIR_INFORMATION, FileName)
#define FILE_ID_BOTH_DIR_INFO_FIXED_SIZE \
    __builtin_offsetof(FILE_ID_BOTH_DIR_INFORMATION, FileName)

/* Windows x64 ABI offset pins -- these structs are consumed by Win32
 * FindFirstFileW/FindNextFileW at fixed field offsets. */
_Static_assert(__builtin_offsetof(FILE_DIRECTORY_INFORMATION, FileName) == 64,
    "FILE_DIRECTORY_INFORMATION.FileName must be at ABI offset 64");
_Static_assert(__builtin_offsetof(FILE_BOTH_DIR_INFORMATION, ShortName) == 70,
    "FILE_BOTH_DIR_INFORMATION.ShortName must be at ABI offset 70");
_Static_assert(__builtin_offsetof(FILE_BOTH_DIR_INFORMATION, FileName) == 94,
    "FILE_BOTH_DIR_INFORMATION.FileName must be at ABI offset 94");
_Static_assert(__builtin_offsetof(FILE_ID_BOTH_DIR_INFORMATION, ShortName) == 70,
    "FILE_ID_BOTH_DIR_INFORMATION.ShortName must be at ABI offset 70");
_Static_assert(__builtin_offsetof(FILE_ID_BOTH_DIR_INFORMATION, FileId) == 96,
    "FILE_ID_BOTH_DIR_INFORMATION.FileId must be at ABI offset 96");
_Static_assert(__builtin_offsetof(FILE_ID_BOTH_DIR_INFORMATION, FileName) == 104,
    "FILE_ID_BOTH_DIR_INFORMATION.FileName must be at ABI offset 104");

/* ---- FS_INFORMATION_CLASS (NtQueryVolumeInformationFile) ---------------- */

#define FileFsVolumeInformation        1
#define FileFsSizeInformation          3
#define FileFsAttributeInformation     5
#define FileFsFullSizeInformation      7

/* FILE_FS_ATTRIBUTE_INFORMATION.FileSystemAttributes */
#define FILE_CASE_SENSITIVE_SEARCH     0x00000001u
#define FILE_CASE_PRESERVED_NAMES      0x00000002u
#define FILE_UNICODE_ON_DISK           0x00000004u
#define FILE_READ_ONLY_VOLUME          0x00080000u

typedef struct {
    uint64_t TotalAllocationUnits;
    uint64_t AvailableAllocationUnits;
    uint32_t SectorsPerAllocationUnit;
    uint32_t BytesPerSector;
} FILE_FS_SIZE_INFORMATION;

typedef struct {
    uint64_t TotalAllocationUnits;
    uint64_t CallerAvailableAllocationUnits;
    uint64_t ActualAvailableAllocationUnits;
    uint32_t SectorsPerAllocationUnit;
    uint32_t BytesPerSector;
} FILE_FS_FULL_SIZE_INFORMATION;
_Static_assert(sizeof(FILE_FS_FULL_SIZE_INFORMATION) == 32, "FILE_FS_FULL_SIZE_INFORMATION is 32 bytes");

typedef struct {
    FILETIME VolumeCreationTime;
    uint32_t VolumeSerialNumber;
    uint32_t VolumeLabelLength;
    uint8_t  SupportsObjects;
    uint8_t  _pad;               /* 1-byte gap: WCHAR VolumeLabel aligns to 18 */
    uint16_t VolumeLabel[32];    /* UTF-16LE */
} FILE_FS_VOLUME_INFORMATION;
/* Win11 ABI: VolumeLabel follows BOOLEAN SupportsObjects at offset 18
 * (BOOLEAN@16 + 1-byte align + WCHAR VolumeLabel[1]@18), NOT 20. Consumers
 * that walk the documented layout read the label from offset 18. */
_Static_assert(__builtin_offsetof(FILE_FS_VOLUME_INFORMATION, VolumeLabel) == 18,
    "FILE_FS_VOLUME_INFORMATION.VolumeLabel must match Win11 ABI offset 18");

typedef struct {
    uint32_t FileSystemAttributes;
    uint32_t MaximumComponentNameLength;
    uint32_t FileSystemNameLength;
    uint16_t FileSystemName[16]; /* UTF-16LE, e.g., "IXFS" */
} FILE_FS_ATTRIBUTE_INFORMATION;

/* ---- I/O Completion Port ------------------------------------------------ */

#include "kernel/sched/spinlock.h"

typedef struct {
    uint64_t KeyContext;
    uint64_t ApcContext;
    NTSTATUS IoStatus;
    uint32_t _pad;
    uint64_t IoStatusInformation;
} IO_COMPLETION_ENTRY;

#define IOCP_MAX_ENTRIES 64

typedef struct {
    IO_COMPLETION_ENTRY entries[IOCP_MAX_ENTRIES];
    uint32_t head;
    uint32_t tail;
    uint32_t count;
    uint32_t _pad_count;
    /* Added 2026-04-15 for ALPC: kernel-side ALPC sends now post
     * completion packets concurrently with user-side NtSet/Remove. The
     * previous single-threaded assumption does not hold once ALPC posts
     * asynchronously. */
    spinlock_t lock;
} IO_COMPLETION_PORT;

/* ---- Kernel-internal IOCP bridge (used by ALPC) --------------------
 *
 * io_completion_post: enqueue a completion packet from a kernel producer.
 * Validates the IOCP "handle" (idx + 0x10000) against the allocated pool,
 * takes the per-port lock, appends entry. Returns STATUS_SUCCESS on
 * enqueue, STATUS_INVALID_HANDLE for an unknown index, or
 * STATUS_INSUFFICIENT_RESOURCES when the ring is full.
 *
 * Callers (e.g. ALPC datagram/sync paths) should treat the result as a
 * best-effort notification: a failed post is not a message loss, because
 * the ALPC message remains on its normal MessageQueue.
 */
NTSTATUS io_completion_post(HANDLE iocp_handle, uint64_t key,
                            uint64_t apc, NTSTATUS status, uint64_t info);

/* Validate an IOCP handle without posting. Used by ALPC association
 * at registration time. Returns STATUS_SUCCESS if the handle is a live
 * IOCP index, STATUS_INVALID_HANDLE otherwise. */
NTSTATUS io_completion_validate_handle(HANDLE iocp_handle);

/* ---- DeviceIoControlFile method codes ----------------------------------- */

#define METHOD_BUFFERED    0
#define METHOD_IN_DIRECT   1
#define METHOD_OUT_DIRECT  2
#define METHOD_NEITHER     3

/* ---- Native argument checks of NtCreateFile / NtOpenFile ---------------- */

/* File-specific access rights (winnt.h values) */
#define FILE_READ_DATA              0x00000001
#define FILE_WRITE_DATA             0x00000002
#define FILE_APPEND_DATA            0x00000004

#define FILE_SHARE_READ             0x00000001
#define FILE_SHARE_WRITE            0x00000002
#define FILE_SHARE_DELETE           0x00000004
#define FILE_SHARE_VALID_FLAGS      0x00000007
#define FILE_ATTRIBUTE_VALID_FLAGS  0x00007FA7
#define FILE_MAXIMUM_DISPOSITION    FILE_OVERWRITE_IF
#define FILE_VALID_OPTION_FLAGS     0x00FFFFFF

/* ByteOffset values NtReadFile and NtWriteFile give a meaning (LARGE_INTEGER
 * with HighPart -1): the handle's position, and for a write the end of file. */
#define FILE_USE_FILE_POINTER_POSITION  0xFFFFFFFFFFFFFFFEULL
#define FILE_WRITE_TO_END_OF_FILE       0xFFFFFFFFFFFFFFFFULL

/* ---- The FileName expression of NtQueryDirectoryFile ---------------------
 * An expression matches names the way FsRtlIsNameInExpression does, without
 * regard to case: '*' any run, '?' one character, and the DOS forms '<' (any
 * run up to the name's last '.'), '>' (one character, or none at a '.' or the
 * end) and '"' (a '.', or nothing at the end). */
#define NT_DIR_EXPR_MAX   255u    /* characters, the longest name component */
#define DOS_STAR          '<'
#define DOS_QM            '>'
#define DOS_DOT           '"'

struct file_object;

/* 1 if the UTF-8 `name` is in `expr`, else 0. `expr` is UTF-16 units folded by
 * nls_upcase_char and ending in 0; the name is folded the same way, so '?'
 * matches one unit. A name longer than NT_DIR_EXPR_MAX units matches nothing. */
int nt_name_in_expression(const uint16_t *expr, const char *name);

/* A caller's FileName (a UNICODE_STRING*, 0 for none), captured before the
 * call takes its Event. Only memory the caller cannot give fails the capture;
 * a malformed or too-long name is kept as `defer`, reported only by a query
 * that would set the expression from it. */
typedef struct nt_dir_name {
    uint16_t wide[NT_DIR_EXPR_MAX];
    uint32_t bytes;       /* bytes of wide held */
    NTSTATUS defer;       /* a format error, for the query that converts it */
    uint8_t  present;     /* a FileName was passed */
} NT_DIR_NAME;

NTSTATUS nt_dir_name_capture(uint64_t user_name, NT_DIR_NAME *n);

/* The folded expression of a captured FileName into out[NT_DIR_EXPR_MAX + 1]
 * units ending in 0: "*" for none or an empty one, else its fold, or `defer`.
 * An embedded NUL or an unpaired surrogate is STATUS_OBJECT_NAME_INVALID. */
NTSTATUS nt_dir_name_expr(const NT_DIR_NAME *n, uint16_t *out);

/* The expression a directory handle filters with: the FileName of its first
 * query, kept for the life of the handle whatever later calls pass; a later
 * call's FileName is captured but never converted. `*expr` is the
 * folded expression ("*" for every name); `*first` is 1 when this call set it.
 * Called under the handle's directory query lock. */
NTSTATUS nt_dir_search_expr(struct file_object *fo, const NT_DIR_NAME *name,
                            const uint16_t **expr, int *first);

/* Capture and convert in one step: the expression goes to
 * out[NT_DIR_EXPR_MAX + 1]. */
NTSTATUS nt_dir_expr_from_user(uint64_t user_name, uint16_t *out);

/* The VFS open flags of a native CreateDisposition, DesiredAccess and
 * CreateOptions, and the pledge and unveil gate a user-mode open passes on
 * them (nt_syscall.c). */
struct task;
uint32_t nt_file_disposition_to_vfs(uint32_t disp, uint32_t access, uint32_t options);
NTSTATUS nt_file_open_gate(struct task *t, const char *path, uint32_t vfs_flags);
/* The UTF-8 drive path an OBJECT_ATTRIBUTES names (UTF-16 in, \??\ dropped),
 * shared by every native call that takes a file name; an empty name is
 * STATUS_OBJECT_NAME_NOT_FOUND. */
NTSTATUS nt_file_path_normalize(char *path);
NTSTATUS nt_file_oa_path(const OBJECT_ATTRIBUTES *uoa, char *out, uint32_t cap);

/* Registration for SSDT handlers (called from nt_syscall_register_ssdt) */
void nt_file_register_ssdt(void);
