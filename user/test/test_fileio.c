/* ============================================================================
 * test_fileio.c -- user-mode file I/O coverage binary
 *
 * Exercises the handle-based file-I/O surface from ring 3:
 *   sys_openfile  -- happy path + nonexistent-path error path
 *   sys_readhandle -- full content match (not just first-byte sniff)
 *   sys_closehandle -- followed by a post-close read that MUST fail
 *   sys_opendirobj + sys_querydirobj -- enumerate the OB root
 *
 * Scope vs: test_syscall.exe smoke-tests one [PASS] per syscall
 * along a representative happy path. pushes further -- it asserts
 *   (a) the read buffer EQUALS the canonical "Hello from Impossible OS!"
 *       payload (length + byte-for-byte), catching any partial-read or
 *       truncation regression that "starts with 'H'" would miss; and
 *   (b) sys_readhandle on a just-closed HANDLE returns -1, catching the
 *       failure mode where ob_close_handle drops the slot but some stale
 *       ref keeps the kernel file object reachable.
 *
 * Why this lives in its own binary instead of piggy-backing on
 * test_syscall.c:'s item "Open nonexistent file -> INVALID_HANDLE_VALUE"
 * is a deliberate NEGATIVE path test, and is already large. Keeping
 * it separate lets the launcher timeline show file-I/O regressions
 * distinct from general-syscall regressions.
 *
 * hello.txt content: the 25-byte literal "Hello from Impossible OS!"
 * (no trailing newline). Written by the Makefile `userland:` rule at
 * `echo -n "Hello from Impossible OS!" > $(SYSROOT)/hello.txt`, which
 * then ships to `C:\hello.txt` via the IXFS sysroot. If that literal
 * ever changes, update HELLO_EXPECTED + HELLO_EXPECTED_LEN below.
 * ============================================================================ */

#include "test.h"
#include "ntsys.h"
#include "abi_numbers.h"   /* SSDT_ numbers and their argument counts */

UTEST_DEFINE_STATE();

/* Access-mask mirror of the kernel's VFS_O_READ (0x01) +
 * VFS_O_WRITE (0x02) defined in include/kernel/fs/vfs.h. User-mode
 * code cannot include kernel headers, so the bits are duplicated
 * here with a compile-time check that they stay in sync with the
 * kernel -- ob_file.c:144 gates sys_readhandle on fo->access carrying
 * VFS_O_READ, and sys_openfile(path, 0) produces a handle that the
 * read path rejects with -1. Any future change to VFS_O_READ must
 * update this constant too (the kernel + user values are compared
 * in the syscall ABI header, not here -- this is the per-test
 * mirror so the probe's intent is explicit). A `U_OPEN_READ`
 * style zero-value token is deliberately avoided: "default" is
 * ambiguous now that access is enforced, and a zero mask is not
 * what any real caller wants. */
#define U_OPEN_READ   0x01u
#define U_OPEN_WRITE  0x02u

/* Directory objects go through ob_create_dir_handle / NtOpenDirectoryObject
 * rather than the VFS open path, so the access mask is opaque to the
 * read-gate check and 0 is still the current "no explicit rights"
 * value. Kept as a separate constant so a future SRM-aware dir-access
 * enforcement only touches this one line. */
#define U_DIR_ACCESS_DEFAULT 0u

/* Mirror of the Makefile userland-rule literal written to C:\hello.txt.
 * 25 bytes, no NUL, no newline. sizeof-1 shaves the compiler's implicit
 * NUL -- we want the literal byte count, not a string length that an
 * overzealous optimizer could confuse with strlen(). */
#define HELLO_EXPECTED     "Hello from Impossible OS!"
#define HELLO_EXPECTED_LEN (sizeof(HELLO_EXPECTED) - 1)

/* Bounded buffer for sys_readhandle. Sized to 2x the expected payload
 * so a silent regression that over-reads (returns > expected length)
 * still fits and is caught by the length check instead of corrupting
 * the stack frame. */
#define FILE_BUF_SIZE 64

/* Mirror of the kernel's OBJECT_DIRECTORY_INFORMATION row shape
 * (name[64] + type_name[32] = 96 bytes). Re-asserted here so
 * test_fileio.exe is self-sufficient: a kernel-side layout drift
 * surfaces in this binary alone, not only in test_syscall.exe. The
 * review Codex 2026-04-21 M2 caught the false-confidence risk of
 * relying on for layout guarantees this binary depends on. */
struct u_obj_dir_info {
    char name[64];
    char type_name[32];
};
_Static_assert(sizeof(struct u_obj_dir_info) == 96,
    "u_obj_dir_info mirrors kernel OBJECT_DIRECTORY_INFORMATION size");
_Static_assert(__builtin_offsetof(struct u_obj_dir_info, type_name) == 64,
    "u_obj_dir_info.type_name at offset 64 matches kernel layout");

#define U_CURRENT_PROCESS  0xFFFFFFFFFFFFFFFEULL
#define U_PAGE             0x1000ULL
#define U_TAIL_PAGES       17ULL   /* a 64 KiB transfer chunk and one page more */

/* Seventeen read-write pages whose last is PAGE_NOACCESS: a buffer that is
 * readable where it starts and not where it ends. 0 when it cannot be made. */
static unsigned long long noaccess_tail(void)
{
    unsigned long long base = 0, size = U_TAIL_PAGES * U_PAGE, start, len, old = 0, i;
    long long st = (long long)nt_syscall(SSDT_NtAllocateVirtualMemory, U_CURRENT_PROCESS, NT_ARG(&base), 0ULL,
                                         NT_ARG(&size), 0x3000ULL, 0x04ULL);

    if (st != 0 || base == 0)
        return 0;
    for (i = 0; i < (U_TAIL_PAGES - 1) * U_PAGE; i++)
        ((volatile unsigned char *)base)[i] = 'Q';
    start = base + (U_TAIL_PAGES - 1) * U_PAGE;
    len = U_PAGE;
    st = (long long)nt_syscall(SSDT_NtProtectVirtualMemory, U_CURRENT_PROCESS, NT_ARG(&start), NT_ARG(&len),
                               0x01ULL, NT_ARG(&old));
    return st == 0 ? base : 0;
}

/* 1 when the Event is still clear: a zero-timeout wait times out. */
static int event_clear(unsigned long long ev)
{
    long long poll = 0;
    long long st = (long long)nt_syscall(SSDT_NtWaitForSingleObject, ev, 0ULL, NT_ARG(&poll));

    return ((unsigned long long)st & 0xFFFFFFFFULL) == 0x102ULL;
}

/* The handle's current position (FilePositionInformation), or ~0 when the
 * query fails. */
static unsigned long long file_pos(unsigned long long h)
{
    unsigned long long blk[2] = { 0, 0 }, pos = ~0ULL;
    long long st = (long long)nt_syscall(SSDT_NtQueryInformationFile, h, NT_ARG(blk), NT_ARG(&pos), 8ULL, 14ULL);

    return st == 0 ? pos : ~0ULL;
}

int main(void)
{
    UTEST_BEGIN("test_fileio");

    /* ---- 1. Happy path: open + read + content match + close ------- *
     * Single unified sub-test. Each assertion is gated on the prior
     * one succeeding so a regression in sys_openfile produces ONE
     * FAIL (the open) instead of cascading through read + compare +
     * close with false failures. Same pattern the Codex adversarial
     * round required (M1). */
    HANDLE fh = sys_openfile("C:\\hello.txt", U_OPEN_READ);
    UTEST_ASSERT(fh != INVALID_HANDLE_VALUE,
                 "sys_openfile(\"C:\\\\hello.txt\") returns valid HANDLE");

    if (fh != INVALID_HANDLE_VALUE) {
        char buf[FILE_BUF_SIZE];

        /* Full-buffer read. hello.txt is 25 bytes; FILE_BUF_SIZE=64
         * so a healthy read returns exactly HELLO_EXPECTED_LEN. A
         * short read (N < 25) would indicate the file shrank or the
         * ob_file_read path truncated -- the exact-match assertion
         * catches it. */
        long nread = sys_readhandle(fh, buf, FILE_BUF_SIZE);
        UTEST_ASSERT(nread == (long)HELLO_EXPECTED_LEN,
                     "sys_readhandle returns 25 bytes (hello.txt length)");

        /* Byte-for-byte match. strncmp over the full expected length
         * so any single-byte drift (encoding flip, partial fragment,
         * BOM insertion, stale cached page from a different file) is
         * caught. Gated on the length check so we never read past
         * nread into uninitialized stack memory. */
        if (nread == (long)HELLO_EXPECTED_LEN) {
            int match = 1;
            size_t i;
            for (i = 0; i < HELLO_EXPECTED_LEN; i++) {
                if (buf[i] != HELLO_EXPECTED[i]) {
                    match = 0;
                    break;
                }
            }
            UTEST_ASSERT(match == 1,
                         "hello.txt content matches 'Hello from Impossible OS!'");
        }

        /* ---- 1b. The native NtReadFile: nine arguments from ring 3 -- *
         * (FileHandle, Event, ApcRoutine, ApcContext, IoStatusBlock,
         * Buffer, Length, ByteOffset*, Key). Bytes 6..9 of hello.txt are
         * "from"; the status block sits between two guard words that the
         * kernel must not touch. */
        {
            unsigned long long blk[4] = { 0x5A5A5A5A5A5A5A5AULL, 0xFFFFFFFFULL, 77ULL,
                                          0xA5A5A5A5A5A5A5A5ULL };
            unsigned long long off = 6, lock_len = 4;
            unsigned int key = 7;
            char nb[8] = { 0 };
            long long st = (long long)nt_syscall(SSDT_NtReadFile, NT_ARG(fh), 0ULL, 0ULL, 0ULL,
                                                 NT_ARG(&blk[1]), NT_ARG(nb), 4ULL, NT_ARG(&off),
                                                 NT_ARG(&key));
            UTEST_ASSERT(st == 0, "NtReadFile with nine arguments, a Key among them, succeeds from ring 3");
            UTEST_ASSERT((blk[1] & 0xFFFFFFFFULL) == 0 && blk[2] == 4,
                         "its status block says success and four bytes");
            UTEST_ASSERT(nb[0] == 'f' && nb[3] == 'm' && nb[4] == 0, "and the bytes are \"from\"");
            UTEST_ASSERT(blk[0] == 0x5A5A5A5A5A5A5A5AULL && blk[3] == 0xA5A5A5A5A5A5A5A5ULL,
                         "the words around the status block are untouched");

            blk[1] = 0xFFFFFFFFULL;
            blk[2] = 0x77ULL;
            st = (long long)nt_syscall(SSDT_NtLockFile, NT_ARG(fh), 0ULL, 0ULL, 0ULL, NT_ARG(&blk[1]),
                                       NT_ARG(&off), NT_ARG(&lock_len), 0ULL, 1ULL, 0ULL);
            UTEST_ASSERT(st == 0 && (blk[1] & 0xFFFFFFFFULL) == 0 && blk[2] == 0,
                         "NtLockFile with ten arguments takes a shared lock and says so, Information 0");
            UTEST_ASSERT(blk[0] == 0x5A5A5A5A5A5A5A5AULL && blk[3] == 0xA5A5A5A5A5A5A5A5ULL,
                         "and leaves the words around its status block alone");
            blk[1] = 0xFFFFFFFFULL;
            blk[2] = 0x77ULL;
            st = (long long)nt_syscall(SSDT_NtUnlockFile, NT_ARG(fh), NT_ARG(&blk[1]), NT_ARG(&off),
                                       NT_ARG(&lock_len), 0ULL);
            UTEST_ASSERT(st == 0 && (blk[1] & 0xFFFFFFFFULL) == 0 && blk[2] == 0,
                         "NtUnlockFile with five arguments releases it and says so, Information 0");
            UTEST_ASSERT(blk[0] == 0x5A5A5A5A5A5A5A5AULL && blk[3] == 0xA5A5A5A5A5A5A5A5ULL,
                         "and leaves the words around its status block alone");
            st = (long long)nt_syscall(SSDT_NtReadFile, NT_ARG(fh), 0ULL, 0ULL, 0ULL,
                                       NT_ARG(&blk[1]), NT_ARG(nb), 4ULL, NT_ARG(&off), 0x10ULL);
            UTEST_ASSERT(((unsigned long long)st & 0xFFFFFFFFULL) ==
                             (unsigned long long)(unsigned int)STATUS_ACCESS_VIOLATION,
                         "a Key pointer that is not the caller's fails the read");
            st = (long long)nt_syscall(SSDT_NtReadFile, NT_ARG(fh), 0ULL, 0x1000ULL, 0ULL,
                                       NT_ARG(&blk[1]), NT_ARG(nb), 4ULL, NT_ARG(&off), 0ULL);
            UTEST_ASSERT(((unsigned long long)st & 0xFFFFFFFFULL) == (unsigned long long)(unsigned int)STATUS_NOT_SUPPORTED,
                         "a completion APC is refused with STATUS_NOT_SUPPORTED");
        }

        /* ---- 1c. NtWriteFile and NtCreateFile from ring 3 ------------ */
        {
            unsigned long long wblk[4] = { 0x5A5A5A5A5A5A5A5AULL, 0xFFFFFFFFULL, 0ULL,
                                           0xA5A5A5A5A5A5A5A5ULL };
            static const char line[] = "test_fileio: NtWriteFile nine arguments\n";
            unsigned long long ea = 0, h = 0;
            long long st = (long long)nt_syscall(SSDT_NtWriteFile, (unsigned long long)STDOUT_FD, 0ULL, 0ULL,
                                                 0ULL, NT_ARG(&wblk[1]), NT_ARG(line), sizeof(line) - 1,
                                                 0ULL, 0ULL);
            UTEST_ASSERT(st == 0 && wblk[2] == sizeof(line) - 1,
                         "NtWriteFile with nine arguments writes the line to stdout");
            UTEST_ASSERT(wblk[0] == 0x5A5A5A5A5A5A5A5AULL && wblk[3] == 0xA5A5A5A5A5A5A5A5ULL,
                         "and leaves the words around its status block alone");
            st = (long long)nt_syscall(SSDT_NtCreateFile, NT_ARG(&h), 0x80000000ULL, 0ULL, NT_ARG(&wblk[1]),
                                       0ULL, 0ULL, 0ULL, 1ULL, 0ULL, NT_ARG(&ea), 8ULL);
            UTEST_ASSERT(((unsigned long long)st & 0xFFFFFFFFULL) ==
                             (unsigned long long)(unsigned int)STATUS_EAS_NOT_SUPPORTED && h == 0,
                         "NtCreateFile with eleven arguments refuses an EA buffer and makes no handle");
        }

        /* ---- 1c2. A file made, written, read and removed from ring 3 --- *
         * NtCreateFile (FILE_CREATE), NtWriteFile, NtReadFile, close and
         * NtDeleteFile, each with its outputs set to sentinels first and the
         * words around its status block checked after. */
        {
            static unsigned short cname[] = { 'C', ':', '\\', 's', '3', '5', 'u', '.', 't', 'x', 't' };
            static unsigned short dname[] = { 'C', ':', '\\', 's', '3', '5', 'u', '.', 't', 'x', 't' };
            struct { unsigned short len, max; unsigned int pad; unsigned long long buf; }
                cus = { sizeof(cname), sizeof(cname), 0, NT_ARG(cname) },
                dus = { sizeof(dname), sizeof(dname), 0, NT_ARG(dname) };
            struct { unsigned int len, pad; unsigned long long root, name; unsigned int attr, pad2;
                     unsigned long long sd, qos; }
                coa = { 48, 0, 0, NT_ARG(&cus), 0x40, 0, 0, 0 },
                doa = { 48, 0, 0, NT_ARG(&dus), 0x40, 0, 0, 0 };
            unsigned long long cblk[4] = { 0x5A5A5A5A5A5A5A5AULL, 0xFFFFFFFFULL, 0x77ULL,
                                           0xA5A5A5A5A5A5A5A5ULL };
            unsigned long long ch[3] = { 0x1111ULL, 0ULL, 0x2222ULL };
            unsigned long long zero = 0;
            char rb[8] = { 0 };
            long long st = (long long)nt_syscall(SSDT_NtCreateFile, NT_ARG(&ch[1]), 0xC0000000ULL, NT_ARG(&coa),
                                                 NT_ARG(&cblk[1]), 0ULL, 0ULL, 0ULL, 2ULL, 0ULL, 0ULL, 0ULL);
            UTEST_ASSERT(st == 0 && ch[1] != 0 && (cblk[1] & 0xFFFFFFFFULL) == 0 && cblk[2] == 2,
                         "NtCreateFile FILE_CREATE makes C:\\s35u.txt and says FILE_CREATED");
            UTEST_ASSERT(ch[0] == 0x1111ULL && ch[2] == 0x2222ULL && cblk[0] == 0x5A5A5A5A5A5A5A5AULL &&
                             cblk[3] == 0xA5A5A5A5A5A5A5A5ULL,
                         "and writes only its handle and status block");
            if (st == 0 && ch[1] != 0) {
                cblk[1] = 0xFFFFFFFFULL;
                cblk[2] = 0x77ULL;
                st = (long long)nt_syscall(SSDT_NtWriteFile, ch[1], 0ULL, 0ULL, 0ULL, NT_ARG(&cblk[1]),
                                           NT_ARG("abcde"), 5ULL, NT_ARG(&zero), 0ULL);
                UTEST_ASSERT(st == 0 && (cblk[1] & 0xFFFFFFFFULL) == 0 && cblk[2] == 5,
                             "NtWriteFile writes five bytes to the new file");
                cblk[1] = 0xFFFFFFFFULL;
                cblk[2] = 0x77ULL;
                st = (long long)nt_syscall(SSDT_NtReadFile, ch[1], 0ULL, 0ULL, 0ULL, NT_ARG(&cblk[1]),
                                           NT_ARG(rb), 5ULL, NT_ARG(&zero), 0ULL);
                UTEST_ASSERT(st == 0 && cblk[2] == 5 && rb[0] == 'a' && rb[4] == 'e' && rb[5] == 0,
                             "NtReadFile reads them back");
                UTEST_ASSERT(cblk[0] == 0x5A5A5A5A5A5A5A5AULL && cblk[3] == 0xA5A5A5A5A5A5A5A5ULL,
                             "and neither touches the words around the status block");
                {
                    /* An overwrite with no status block is refused before it
                     * opens or truncates anything: no handle, and the five
                     * bytes are still there. */
                    unsigned long long oh = 0x3333ULL, info[3] = { 0, 0, 0 };
                    st = (long long)nt_syscall(SSDT_NtCreateFile, NT_ARG(&oh), 0x40000000ULL, NT_ARG(&coa),
                                               0ULL, 0ULL, 0ULL, 0ULL, 4ULL, 0ULL, 0ULL, 0ULL);
                    UTEST_ASSERT(((unsigned long long)st & 0xFFFFFFFFULL) == 0xC0000005ULL && oh == 0x3333ULL,
                                 "FILE_OVERWRITE with no status block is refused and makes no handle");
                    rb[0] = 0;
                    st = (long long)nt_syscall(SSDT_NtReadFile, ch[1], 0ULL, 0ULL, 0ULL, NT_ARG(&cblk[1]),
                                               NT_ARG(rb), 5ULL, NT_ARG(&zero), 0ULL);
                    UTEST_ASSERT(st == 0 && cblk[2] == 5 && rb[0] == 'a' && rb[4] == 'e',
                                 "and the file still holds its five bytes");
                    st = (long long)nt_syscall(SSDT_NtQueryInformationFile, ch[1], 0ULL, NT_ARG(info),
                                               sizeof(info), 5ULL);
                    UTEST_ASSERT(((unsigned long long)st & 0xFFFFFFFFULL) == 0xC0000005ULL,
                                 "a query with no status block is refused too");
                }
                /* A status block the caller cannot write fails the call before
                 * a byte moves: the write used to land, and its status went nowhere. */
                st = (long long)nt_syscall(SSDT_NtWriteFile, ch[1], 0ULL, 0ULL, 0ULL, 0xFFFF800000001000ULL,
                                           NT_ARG("fghij"), 5ULL, NT_ARG(&zero), 0ULL);
                UTEST_ASSERT(((unsigned long long)st & 0xFFFFFFFFULL) == 0xC0000005ULL,
                             "NtWriteFile with a kernel status block is refused");
                st = (long long)nt_syscall(SSDT_NtReadFile, ch[1], 0ULL, 0ULL, 0ULL, 0xFFFF800000001000ULL,
                                           NT_ARG(rb), 5ULL, NT_ARG(&zero), 0ULL);
                UTEST_ASSERT(((unsigned long long)st & 0xFFFFFFFFULL) == 0xC0000005ULL,
                             "and so is NtReadFile");
                {
                    /* A buffer in kernel memory with a status block the caller
                     * can write: refused before the Event is taken or the
                     * status block written, and the file is unchanged. */
                    unsigned long long ev = 0, pos0 = file_pos(ch[1]);
                    st = (long long)nt_syscall(SSDT_NtCreateEvent, NT_ARG(&ev), 0x1F0003ULL, 0ULL, 0ULL, 0ULL);
                    UTEST_ASSERT(st == 0 && ev != 0 && pos0 != ~0ULL,
                                 "a clear notification Event is made, and the position read");
                    cblk[1] = 0xFFFFFFFFULL;
                    cblk[2] = 0x77ULL;
                    /* At the handle's position (no ByteOffset), so a refusal
                     * that moved it would show after each call. */
                    st = (long long)nt_syscall(SSDT_NtWriteFile, ch[1], ev, 0ULL, 0ULL, NT_ARG(&cblk[1]),
                                               0xFFFF800000001000ULL, 5ULL, 0ULL, 0ULL);
                    UTEST_ASSERT(((unsigned long long)st & 0xFFFFFFFFULL) == 0xC0000005ULL &&
                                     file_pos(ch[1]) == pos0,
                                 "NtWriteFile from a kernel buffer is refused, the position kept");
                    st = (long long)nt_syscall(SSDT_NtReadFile, ch[1], ev, 0ULL, 0ULL, NT_ARG(&cblk[1]),
                                               0xFFFF800000001000ULL, 5ULL, 0ULL, 0ULL);
                    UTEST_ASSERT(((unsigned long long)st & 0xFFFFFFFFULL) == 0xC0000005ULL &&
                                     file_pos(ch[1]) == pos0,
                                 "and NtReadFile into one");
                    UTEST_ASSERT(cblk[1] == 0xFFFFFFFFULL && cblk[2] == 0x77ULL,
                                 "neither writes the status block");
                    UTEST_ASSERT(event_clear(ev), "nor takes the Event, which stays clear");
                    {
                        /* Every bad piece of caller memory, one at a time, for
                         * each call that takes an Event: refused before it is
                         * taken, with nothing written and nothing moved. */
                        unsigned long long tail = noaccess_tail(), off = 0, one = 1;
                        unsigned long long bad = tail + (U_TAIL_PAGES - 1) * U_PAGE;
                        UTEST_ASSERT(tail != 0, "a buffer whose last page cannot be read is made");
                        if (tail) {
                            st = (long long)nt_syscall(SSDT_NtWriteFile, ch[1], ev, 0ULL, 0ULL, NT_ARG(&cblk[1]),
                                                       tail, U_TAIL_PAGES * U_PAGE, 0ULL, 0ULL);
                            UTEST_ASSERT(((unsigned long long)st & 0xFFFFFFFFULL) == 0xC0000005ULL &&
                                             event_clear(ev) && file_pos(ch[1]) == pos0,
                                         "a write whose source ends in an unreadable page is refused first");
                            st = (long long)nt_syscall(SSDT_NtWriteFile, ch[1], ev, 0ULL, 0ULL, NT_ARG(&cblk[1]),
                                                       bad, 5ULL, 0ULL, 0ULL);
                            UTEST_ASSERT(((unsigned long long)st & 0xFFFFFFFFULL) == 0xC0000005ULL &&
                                             event_clear(ev) && file_pos(ch[1]) == pos0,
                                         "and so is one whose source starts in it");
                            st = (long long)nt_syscall(SSDT_NtReadFile, ch[1], ev, 0ULL, 0ULL, NT_ARG(&cblk[1]),
                                                       tail, U_TAIL_PAGES * U_PAGE, 0ULL, 0ULL);
                            UTEST_ASSERT(((unsigned long long)st & 0xFFFFFFFFULL) == 0xC0000005ULL &&
                                             event_clear(ev) && file_pos(ch[1]) == pos0,
                                         "a read into it is refused first");
                        }
                        st = (long long)nt_syscall(SSDT_NtLockFile, ch[1], ev, 0ULL, 0ULL, 0ULL, NT_ARG(&off),
                                                   NT_ARG(&one), 0ULL, 1ULL, 1ULL);
                        UTEST_ASSERT(((unsigned long long)st & 0xFFFFFFFFULL) == 0xC0000005ULL && event_clear(ev),
                                     "a lock with no status block is refused first");
                        UTEST_ASSERT(cblk[1] == 0xFFFFFFFFULL && cblk[2] == 0x77ULL,
                                     "and none of them writes the status block");
                    }
                    if (ev)
                        (void)sys_closehandle((long)ev);
                }
                cblk[1] = 0xFFFFFFFFULL;
                cblk[2] = 0x77ULL;
                st = (long long)nt_syscall(SSDT_NtReadFile, ch[1], 0ULL, 0ULL, 0ULL, NT_ARG(&cblk[1]),
                                           NT_ARG(rb), 8ULL, NT_ARG(&zero), 0ULL);
                UTEST_ASSERT(st == 0 && cblk[2] == 5 && rb[0] == 'a' && rb[1] == 'b' && rb[2] == 'c' &&
                                 rb[3] == 'd' && rb[4] == 'e',
                             "and the file still holds its five bytes");
                {
                    /* A delete-on-close open into a handle slot the caller
                     * cannot write is refused by the probe, before anything
                     * opens: the file outlives its last handle below. A
                     * failure after the open is the kernel test "NT file: an
                     * undelivered delete-on-close open deletes nothing". */
                    st = (long long)nt_syscall(SSDT_NtCreateFile, 0xFFFF800000001000ULL, 0x80010000ULL,
                                               NT_ARG(&coa), NT_ARG(&cblk[1]), 0ULL, 0ULL, 7ULL, 1ULL,
                                               0x1000ULL, 0ULL, 0ULL);
                    UTEST_ASSERT(((unsigned long long)st & 0xFFFFFFFFULL) == 0xC0000005ULL,
                                 "a delete-on-close open into a kernel handle slot is refused");
                }
                UTEST_ASSERT(sys_closehandle((long)ch[1]) == 0, "the new file's handle closes");
                {
                    unsigned long long rh = 0;
                    st = (long long)nt_syscall(SSDT_NtCreateFile, NT_ARG(&rh), 0x80000000ULL, NT_ARG(&coa),
                                               NT_ARG(&cblk[1]), 0ULL, 0ULL, 7ULL, 1ULL, 0ULL, 0ULL, 0ULL);
                    UTEST_ASSERT(st == 0 && rh != 0, "so the file is still there after its last handle closed");
                    if (st == 0 && rh != 0)
                        (void)sys_closehandle((long)rh);
                }
                /* Nothing to move is still a request on a handle: a closed one
                 * is refused, a zero-length read or write included. */
                st = (long long)nt_syscall(SSDT_NtReadFile, ch[1], 0ULL, 0ULL, 0ULL, NT_ARG(&cblk[1]),
                                           NT_ARG(rb), 0ULL, 0ULL, 0ULL);
                UTEST_ASSERT(((unsigned long long)st & 0xFFFFFFFFULL) == 0xC0000008ULL,
                             "a zero-length read on the closed handle is refused");
                st = (long long)nt_syscall(SSDT_NtWriteFile, ch[1], 0ULL, 0ULL, 0ULL, NT_ARG(&cblk[1]),
                                           NT_ARG(rb), 0ULL, 0ULL, 0ULL);
                UTEST_ASSERT(((unsigned long long)st & 0xFFFFFFFFULL) == 0xC0000008ULL,
                             "and so is a zero-length write");
            }
            st = (long long)nt_syscall(SSDT_NtDeleteFile, NT_ARG(&doa));
            UTEST_ASSERT(st == 0, "NtDeleteFile removes it");
            st = (long long)nt_syscall(SSDT_NtDeleteFile, NT_ARG(&doa));
            UTEST_ASSERT(((unsigned long long)st & 0xFFFFFFFFULL) == 0xC0000034ULL,
                         "and a second delete finds no such name");
        }

        /* ---- 1d. NtOpenFile and NtQueryDirectoryFile from ring 3 ---- *
         * C:\ is opened as a directory with the native six, then listed with
         * the native eleven under the FileName HELLO.TXT: one entry, then the
         * end. FILE_DIRECTORY_INFORMATION keeps its name at byte 64. */
        {
            /* The open's ObjectName and the FileName are both UTF-16. */
            static unsigned short dir_w[] = { 'C', ':', '\\' };
            static unsigned short pat_w[] = { 'H', 'E', 'L', 'L', 'O', '.', 'T', 'X', 'T' };
            struct { unsigned short len, max; unsigned int pad; unsigned long long buf; }
                dir_us = { sizeof(dir_w), sizeof(dir_w), 0, NT_ARG(dir_w) },
                pat_us = { sizeof(pat_w), sizeof(pat_w), 0, NT_ARG(pat_w) };
            struct { unsigned int len, pad; unsigned long long root, name; unsigned int attr, pad2;
                     unsigned long long sd, qos; } oa = { 48, 0, 0, NT_ARG(&dir_us), 0x40, 0, 0, 0 };
            unsigned long long dblk[4] = { 0x5A5A5A5A5A5A5A5AULL, 0xFFFFFFFFULL, 0ULL,
                                           0xA5A5A5A5A5A5A5A5ULL };
            unsigned long long dh = 0, dhg[3] = { 0x1111ULL, 0ULL, 0x2222ULL };
            static unsigned char info[256];
            long long st = (long long)nt_syscall(SSDT_NtOpenFile, NT_ARG(&dhg[1]), 0x80000000ULL, NT_ARG(&oa),
                                                 NT_ARG(&dblk[1]), 1ULL, 1ULL);
            dh = dhg[1];
            UTEST_ASSERT(st == 0 && dh != 0, "NtOpenFile with six arguments opens C:\\ as a directory");
            UTEST_ASSERT((dblk[1] & 0xFFFFFFFFULL) == 0 && dblk[2] == 1ULL,
                         "and its status block says STATUS_SUCCESS and FILE_OPENED");
            UTEST_ASSERT(dblk[0] == 0x5A5A5A5A5A5A5A5AULL && dblk[3] == 0xA5A5A5A5A5A5A5A5ULL &&
                             dhg[0] == 0x1111ULL && dhg[2] == 0x2222ULL,
                         "writing only the handle and the status block");
            if (st == 0 && dh != 0) {
                unsigned int name_len, k, same = 1;
                unsigned long long ev = 0, tail = noaccess_tail();
                unsigned long long bad = tail + (U_TAIL_PAGES - 1) * U_PAGE;
                /* A malformed FileName (odd length) whose characters cannot
                 * be read: its memory is proved like any other. */
                struct { unsigned short len, max; unsigned int pad; unsigned long long buf; }
                    odd_us = { 3, 4, 0, bad };
                {
                    /* Queries refused for their caller memory, before the
                     * Event is taken and before the handle keeps a FileName
                     * or moves its cursor: the query below still finds the
                     * first entry under its own FileName. */
                    st = (long long)nt_syscall(SSDT_NtCreateEvent, NT_ARG(&ev), 0x1F0003ULL, 0ULL, 0ULL, 0ULL);
                    UTEST_ASSERT(st == 0 && ev != 0 && tail != 0, "an Event and an unreadable page for the queries");
                    if (ev && tail) {
                        dblk[1] = 0xFFFFFFFFULL;
                        dblk[2] = 0x77ULL;
                        st = (long long)nt_syscall(SSDT_NtQueryDirectoryFile, NT_ARG(dh), ev, 0ULL, 0ULL, 0ULL,
                                                   NT_ARG(info), sizeof(info), 1ULL, 1ULL, 0ULL, 0ULL);
                        UTEST_ASSERT(((unsigned long long)st & 0xFFFFFFFFULL) == 0xC0000005ULL && event_clear(ev),
                                     "a directory query with no status block is refused first");
                        st = (long long)nt_syscall(SSDT_NtQueryDirectoryFile, NT_ARG(dh), ev, 0ULL, 0ULL,
                                                   NT_ARG(&dblk[1]), bad, 256ULL, 1ULL, 1ULL, 0ULL, 0ULL);
                        UTEST_ASSERT(((unsigned long long)st & 0xFFFFFFFFULL) == 0xC0000005ULL && event_clear(ev),
                                     "and so is one whose output cannot be written");
                        st = (long long)nt_syscall(SSDT_NtQueryDirectoryFile, NT_ARG(dh), ev, 0ULL, 0ULL,
                                                   NT_ARG(&dblk[1]), NT_ARG(info), sizeof(info), 1ULL, 1ULL,
                                                   bad, 0ULL);
                        UTEST_ASSERT(((unsigned long long)st & 0xFFFFFFFFULL) == 0xC0000005ULL && event_clear(ev),
                                     "and one whose FileName cannot be read");
                        st = (long long)nt_syscall(SSDT_NtQueryDirectoryFile, NT_ARG(dh), ev, 0ULL, 0ULL,
                                                   NT_ARG(&dblk[1]), NT_ARG(info), sizeof(info), 1ULL, 1ULL,
                                                   NT_ARG(&odd_us), 0ULL);
                        UTEST_ASSERT(((unsigned long long)st & 0xFFFFFFFFULL) == 0xC0000005ULL && event_clear(ev),
                                     "and one whose odd-length FileName cannot be read");
                        UTEST_ASSERT(dblk[1] == 0xFFFFFFFFULL && dblk[2] == 0x77ULL,
                                     "none of them writes the status block");
                    }
                }
                st = (long long)nt_syscall(SSDT_NtQueryDirectoryFile, NT_ARG(dh), 0ULL, 0ULL, 0ULL,
                                           NT_ARG(&dblk[1]), NT_ARG(info), sizeof(info), 1ULL, 1ULL,
                                           NT_ARG(&pat_us), 0ULL);
                name_len = *(unsigned int *)(info + 60);
                for (k = 0; k < 9 && name_len == 18; k++)
                    if (((unsigned short *)(info + 64))[k] != (unsigned short)"hello.txt"[k] &&
                        ((unsigned short *)(info + 64))[k] != pat_w[k])
                        same = 0;
                UTEST_ASSERT(st == 0 && (dblk[1] & 0xFFFFFFFFULL) == 0 && dblk[2] == 64 + 18 && name_len == 18 &&
                                 same,
                             "NtQueryDirectoryFile with eleven arguments lists hello.txt under HELLO.TXT");
                UTEST_ASSERT(dblk[0] == 0x5A5A5A5A5A5A5A5AULL && dblk[3] == 0xA5A5A5A5A5A5A5A5ULL,
                             "and leaves the words around its status block alone");
                if (ev && tail) {
                    /* On an established search too: the FileName is never
                     * used, but its memory is still the caller's to prove. */
                    dblk[1] = 0xFFFFFFFFULL;
                    dblk[2] = 0x77ULL;
                    st = (long long)nt_syscall(SSDT_NtQueryDirectoryFile, NT_ARG(dh), ev, 0ULL, 0ULL,
                                               NT_ARG(&dblk[1]), NT_ARG(info), sizeof(info), 1ULL, 0ULL,
                                               NT_ARG(&odd_us), 1ULL);
                    UTEST_ASSERT(((unsigned long long)st & 0xFFFFFFFFULL) == 0xC0000005ULL && event_clear(ev) &&
                                     dblk[1] == 0xFFFFFFFFULL && dblk[2] == 0x77ULL,
                                 "a restart with an unreadable odd-length FileName is refused untouched");
                }
                if (ev)
                    (void)sys_closehandle((long)ev);
                st = (long long)nt_syscall(SSDT_NtQueryDirectoryFile, NT_ARG(dh), 0ULL, 0ULL, 0ULL,
                                           NT_ARG(&dblk[1]), NT_ARG(info), sizeof(info), 1ULL, 1ULL,
                                           0ULL, 0ULL);
                UTEST_ASSERT(((unsigned long long)st & 0xFFFFFFFFULL) == 0x80000006ULL,
                             "the next query keeps the first FileName and finds no more files");
                UTEST_ASSERT(sys_closehandle((long)dh) == 0, "the directory handle closes");
            }
        }

        /* Close the handle. Return code 0 is the only accepted success
         * per ob_close_handle (< 0 means bad handle or already closed). */
        UTEST_ASSERT(sys_closehandle(fh) == 0,
                     "sys_closehandle(file) returns 0");

        /* ---- 2. Post-close invalidity: read on closed handle fails ---- *
         * After ob_close_handle drops the slot, the HANDLE value is stale
         * and ob_reference_object_by_handle should reject it. If the
         * read path silently re-resolves a freed kernel object (or a
         * slot got reused without us noticing), this returns >= 0 and
         * surfaces the bug. -1 is the sole success.
         *
         * Fill buf with a sentinel byte pattern BEFORE the post-close
         * read so a failure that still writes to caller memory (stale
         * ref -> type-confused copy) is caught -- not just the return
         * value. Review Codex 2026-04-21 M1 required this hardening:
         * "after_close < 0" alone passes even if the kernel corrupts
         * user memory along the way. */
        const uint8_t SENTINEL = 0xA5u;
        {
            uint32_t i;
            for (i = 0; i < FILE_BUF_SIZE; i++)
                ((uint8_t *)buf)[i] = SENTINEL;
        }
        long after_close = sys_readhandle(fh, buf, FILE_BUF_SIZE);
        UTEST_ASSERT(after_close < 0,
                     "sys_readhandle on closed handle returns < 0");

        /* Buffer integrity: every byte must still be the sentinel.
         * A single differing byte proves the kernel wrote to caller
         * memory on the failure path -- a correctness bug regardless
         * of the return code. */
        {
            int clean = 1;
            uint32_t i;
            for (i = 0; i < FILE_BUF_SIZE; i++) {
                if (((uint8_t *)buf)[i] != SENTINEL) {
                    clean = 0;
                    break;
                }
            }
            UTEST_ASSERT(clean == 1,
                         "failed sys_readhandle leaves caller buffer unchanged");
        }
    }

    /* ---- 2b. Negative access coverage: write-only open rejects reads -- *
     * Codex review 2026-04-21 H1: the happy-path probe only proves
     * that bit 0x01 (U_OPEN_READ) opens hello.txt readably. Without
     * exercising the opposite mode, an access-gate regression that
     * accepts ANY non-zero mask (or flips VFS_O_WRITE into VFS_O_READ)
     * would still pass.
     *
     * Review Codex 2026-04-21 M2 tightened this further: the probe
     * MUST NOT silently degrade to a no-op if the open ever starts
     * failing. IXFS is read-write today and vfs_open accepts a
     * WRITE-only handle on any file, so the open is expected to
     * succeed unconditionally. If a future share-mode / ACL / policy
     * change makes write-only open fail, that MUST surface as a FAIL
     * here so the operator updates this fixture -- not as a silent
     * loss of read-reject coverage. The subsequent read-reject
     * assertion then proves ob_file.c:144's `!(fo->access & VFS_O_READ)`
     * branch is still honoured. */
    HANDLE wh = sys_openfile("C:\\hello.txt", U_OPEN_WRITE);
    UTEST_ASSERT(wh != INVALID_HANDLE_VALUE,
                 "sys_openfile(\"C:\\\\hello.txt\", WRITE-only) succeeds "
                 "(if this FAILs, update the test fixture -- open policy changed)");
    if (wh != INVALID_HANDLE_VALUE) {
        char wbuf[16];
        long wread = sys_readhandle(wh, wbuf, sizeof(wbuf));
        UTEST_ASSERT(wread < 0,
                     "sys_readhandle on WRITE-only handle returns < 0");
        UTEST_ASSERT(sys_closehandle(wh) == 0,
                     "sys_closehandle(write-only handle) returns 0");
    }

    /* ---- 3. Error path: open nonexistent file ---------------------- *
     * A path that cannot resolve in the VFS MUST come back as
     * INVALID_HANDLE_VALUE (-1). A regression where the OB layer
     * allocates a slot before the VFS lookup completes would return
     * a positive handle here -- the operator could then sys_readhandle
     * a zombie handle. "This_file_definitely_does_not_exist.bin" is
     * long enough to make a collision with any future sysroot literal
     * extremely unlikely. */
    HANDLE missing = sys_openfile("C:\\this_file_definitely_does_not_exist.bin",
                                  U_OPEN_READ);
    UTEST_ASSERT(missing == INVALID_HANDLE_VALUE,
                 "sys_openfile(nonexistent) returns INVALID_HANDLE_VALUE");

    /* ---- 3b. BlackBox round-trip: read X:\Diag\blackbox-marker.txt --- *
     * Proves the full FAT32 BlackBox stack works end-to-end from
     * user-mode: BPB validate (after dirty-mount fsck), partition
     * mount as X:\, walk_path through dir-cache, sys_openfile + read
     * across the VFS handle layer. Marker file is built into the
     * FAT32 image at make-system-disk time (Makefile mcopy line);
     * if any kernel layer regresses (the 0xF8 BPB validator bug
     * pattern fixed in commit d96b76fc, fat32 dir-cache walk_path
     * lookups, drive-letter routing, vfs_o_read on FAT32), this
     * probe fails first.
     *
     * Marker payload: literal 11 bytes "BlackBox-v1", no trailing
     * NUL or newline. Update both this constant AND the Makefile
     * `printf "BlackBox-v1"` line in lockstep -- the printf does
     * not emit a trailing newline, so the on-disk size is exactly
     * sizeof(MARKER_EXPECTED)-1. */
    #define MARKER_EXPECTED     "BlackBox-v1"
    #define MARKER_EXPECTED_LEN (sizeof(MARKER_EXPECTED) - 1)

    HANDLE mh = sys_openfile("X:\\Diag\\blackbox-marker.txt", U_OPEN_READ);
    UTEST_ASSERT(mh != INVALID_HANDLE_VALUE,
                 "sys_openfile(\"X:\\\\Diag\\\\blackbox-marker.txt\") returns valid HANDLE");

    if (mh != INVALID_HANDLE_VALUE) {
        char mbuf[32];
        long mread = sys_readhandle(mh, mbuf, sizeof(mbuf));
        UTEST_ASSERT(mread == (long)MARKER_EXPECTED_LEN,
                     "sys_readhandle returns 11 bytes (marker length)");

        if (mread == (long)MARKER_EXPECTED_LEN) {
            int match = 1;
            size_t i;
            for (i = 0; i < MARKER_EXPECTED_LEN; i++) {
                if (mbuf[i] != MARKER_EXPECTED[i]) {
                    match = 0;
                    break;
                }
            }
            UTEST_ASSERT(match == 1,
                         "marker content matches 'BlackBox-v1' (round-trip OK)");
        }

        UTEST_ASSERT(sys_closehandle(mh) == 0,
                     "sys_closehandle(marker) returns 0");
    }

    /* ---- 4. Directory-object enumeration --------------------------- *
     * "\\" is the OB namespace root. At boot-time the kernel populates
     * Device / KernelObjects / BaseNamedObjects / RPC Control, so a
     * healthy enumeration returns >= 1 entry and the first entry's
     * name is non-empty. Full ABI layout is asserted in's
     * test_syscall; this is a functional enumeration smoke test. */
    HANDLE dh = sys_opendirobj("\\", U_DIR_ACCESS_DEFAULT);
    UTEST_ASSERT(dh != INVALID_HANDLE_VALUE,
                 "sys_opendirobj(\"\\\\\") returns valid HANDLE");

    if (dh != INVALID_HANDLE_VALUE) {
        /* ---- 5b. The native NtQueryDirectoryObject: seven arguments --- *
         * (DirectoryHandle, Buffer, Length, ReturnSingleEntry, RestartScan,
         * Context*, ReturnLength*). Two single-entry queries walk two
         * different entries. */
        struct u_obj_dir_info one[2];
        /* Context and ReturnLength, each between guard words. */
        unsigned int og[6] = { 0xA1A1A1A1u, 0x77u, 0xB2B2B2B2u, 0xC3C3C3C3u, 0x77u, 0xD4D4D4D4u };
        char firstname[64];
        unsigned int k;
        long long qst;

        for (k = 0; k < sizeof(one); k++)
            ((char *)one)[k] = k < sizeof(one[0]) ? 0 : 0x5C;
        qst = (long long)nt_syscall(SSDT_NtQueryDirectoryObject, NT_ARG(dh), NT_ARG(one), sizeof(one), 1ULL,
                                    1ULL, NT_ARG(&og[1]), NT_ARG(&og[4]));
        UTEST_ASSERT(qst == 0 && og[4] == 1, "NtQueryDirectoryObject with seven arguments returns one row");
        UTEST_ASSERT(og[1] == 1, "and its Context names the next row");
        UTEST_ASSERT(og[0] == 0xA1A1A1A1u && og[2] == 0xB2B2B2B2u && og[3] == 0xC3C3C3C3u && og[5] == 0xD4D4D4D4u,
                     "writing only its Context and ReturnLength");
        {
            int row_kept = 1;
            for (k = 0; k < sizeof(one[1]); k++)
                if (((unsigned char *)&one[1])[k] != 0x5C)
                    row_kept = 0;
            UTEST_ASSERT(row_kept, "a single-entry query leaves every byte of the next row alone");
        }
        for (k = 0; k < sizeof(firstname); k++)
            firstname[k] = one[0].name[k];
        og[4] = 0x77u;
        for (k = 0; k < sizeof(one); k++)
            ((char *)one)[k] = k < sizeof(one[0]) ? 0 : 0x5C;
        qst = (long long)nt_syscall(SSDT_NtQueryDirectoryObject, NT_ARG(dh), NT_ARG(one), sizeof(one), 1ULL,
                                    0ULL, NT_ARG(&og[1]), NT_ARG(&og[4]));
        {
            int row_kept = 1;
            for (k = 0; k < sizeof(one[1]); k++)
                if (((unsigned char *)&one[1])[k] != 0x5C)
                    row_kept = 0;
            UTEST_ASSERT(row_kept, "the second query leaves every byte of the next row alone too");
        }
        UTEST_ASSERT(og[4] == 1 && og[1] == 2, "the next query returns one row and moves Context on");
        UTEST_ASSERT(og[0] == 0xA1A1A1A1u && og[2] == 0xB2B2B2B2u && og[3] == 0xC3C3C3C3u && og[5] == 0xD4D4D4D4u,
                     "again writing only its outputs");
        {
            int same = 1;
            for (k = 0; k < sizeof(firstname) && (firstname[k] || one[0].name[k]); k++) {
                if (firstname[k] != one[0].name[k]) {
                    same = 0;
                    break;
                }
            }
            UTEST_ASSERT(qst == 0 && firstname[0] != '\0' && one[0].name[0] != '\0' && !same,
                         "and the next single-entry query returns a different entry");
        }

        struct u_obj_dir_info dbuf[8];
        uint16_t ctx = 0;
        long dcount = sys_querydirobj(dh, dbuf, 8, &ctx);
        UTEST_ASSERT(dcount > 0,
                     "sys_querydirobj returns > 0 entries under OB root");

        /* Non-empty name check: a broken kernel that wrote at the
         * wrong struct offset would leave name[0] as '\0'. Gated on
         * dcount so we never peek into uninitialized dbuf. */
        if (dcount > 0) {
            UTEST_ASSERT(dbuf[0].name[0] != '\0',
                         "first OB root entry has non-empty name");
        }

        UTEST_ASSERT(sys_closehandle(dh) == 0,
                     "sys_closehandle(dir) returns 0");
    }

    /* ---- 1d2. Names in every script from ring 3 ------------------------ *
     * On X: (FAT32) a name in Cyrillic, Chinese and an emoji is created,
     * opened in the other case, listed under a Cyrillic expression, renamed
     * to another Cyrillic name through a DELETE handle, and deleted; on C:
     * (IXFS) the same name is created, listed, opened and deleted. Every
     * name crosses the native calls as UTF-16. */
    {
        struct u_us48 { unsigned short len, max; unsigned int pad; unsigned long long buf; };
        struct u_oa48 { unsigned int len, pad; unsigned long long root, name; unsigned int attr, pad2;
                        unsigned long long sd, qos; };
        static const unsigned short xname[] = u"X:\\\u0422\u0435\u0441\u0442\u4e2d\u6587\U0001F600.txt";
        static const unsigned short xupper[] = u"X:\\\u0422\u0415\u0421\u0422\u4e2d\u6587\U0001F600.TXT";
        static const unsigned short xnew[] = u"X:\\\u041d\u043e\u0432\u044b\u0439.txt";
        static const unsigned short cname48[] = u"C:\\\u0422\u0435\u0441\u0442\u4e2d\u6587\U0001F600.txt";
        static const unsigned short xroot[] = u"X:\\";
        static const unsigned short croot[] = u"C:\\";
        /* The whole name in lower case: no wildcard, so no other entry on X: can come first. */
        static const unsigned short pat_t[] = u"\u0442\u0435\u0441\u0442\u4e2d\u6587\U0001F600.txt";
        static const unsigned short newcomp[] = u"\u041d\u043e\u0432\u044b\u0439.txt";
        static unsigned char info48[512];
        static unsigned char ri[20 + sizeof(newcomp)];
        const unsigned int nunits = (unsigned int)(sizeof(xname) / 2 - 1);   /* without the NUL */
        struct u_us48 us_x = { (unsigned short)(nunits * 2), (unsigned short)(nunits * 2), 0, NT_ARG(xname) };
        struct u_us48 us_xu = { (unsigned short)(sizeof(xupper) - 2), (unsigned short)(sizeof(xupper) - 2), 0,
                                NT_ARG(xupper) };
        struct u_us48 us_xn = { (unsigned short)(sizeof(xnew) - 2), (unsigned short)(sizeof(xnew) - 2), 0,
                                NT_ARG(xnew) };
        struct u_us48 us_c = { (unsigned short)(sizeof(cname48) - 2), (unsigned short)(sizeof(cname48) - 2), 0,
                               NT_ARG(cname48) };
        struct u_us48 us_xr = { 6, 6, 0, NT_ARG(xroot) }, us_cr = { 6, 6, 0, NT_ARG(croot) };
        struct u_us48 us_pat = { (unsigned short)(sizeof(pat_t) - 2), (unsigned short)(sizeof(pat_t) - 2), 0,
                                 NT_ARG(pat_t) };
        struct u_oa48 oa_x = { 48, 0, 0, NT_ARG(&us_x), 0x40, 0, 0, 0 };
        struct u_oa48 oa_xu = { 48, 0, 0, NT_ARG(&us_xu), 0x40, 0, 0, 0 };
        struct u_oa48 oa_xn = { 48, 0, 0, NT_ARG(&us_xn), 0x40, 0, 0, 0 };
        struct u_oa48 oa_c = { 48, 0, 0, NT_ARG(&us_c), 0x40, 0, 0, 0 };
        struct u_oa48 oa_xr = { 48, 0, 0, NT_ARG(&us_xr), 0x40, 0, 0, 0 };
        struct u_oa48 oa_cr = { 48, 0, 0, NT_ARG(&us_cr), 0x40, 0, 0, 0 };
        unsigned long long iob[2] = { 0, 0 };
        unsigned long long h = 0, dh = 0;
        unsigned int k, same, name_len;
        int created = 0, renamed = 0;
        long long st;

        /* X: create, open in upper case, list, rename, delete. The create is
         * exclusive, and nothing below touches a name this test did not
         * create: X: is the persistent BlackBox volume. */
        st = (long long)nt_syscall(SSDT_NtCreateFile, NT_ARG(&h), 0xC0010000ULL, NT_ARG(&oa_x), NT_ARG(iob),
                                   0ULL, 0ULL, 7ULL, 2ULL, 0ULL, 0ULL, 0ULL);
        UTEST_ASSERT(st == 0 && h != 0, "a Cyrillic, Chinese and emoji name is created on X:");
        if (st == 0 && h) {
            created = 1;
            sys_closehandle((HANDLE)h);
            h = 0;
        }
        if (created) {
            st = (long long)nt_syscall(SSDT_NtCreateFile, NT_ARG(&h), 0x80000000ULL, NT_ARG(&oa_xu), NT_ARG(iob),
                                       0ULL, 0ULL, 7ULL, 1ULL, 0ULL, 0ULL, 0ULL);
            UTEST_ASSERT(st == 0 && h != 0, "and opens in upper case");
            if (h) {
                sys_closehandle((HANDLE)h);
                h = 0;
            }
            st = (long long)nt_syscall(SSDT_NtCreateFile, NT_ARG(&dh), 0x80000000ULL, NT_ARG(&oa_xr), NT_ARG(iob),
                                       0ULL, 0ULL, 7ULL, 1ULL, 1ULL, 0ULL, 0ULL);
            UTEST_ASSERT(st == 0 && dh != 0, "X:\\ opens as a directory");
            if (dh) {
                st = (long long)nt_syscall(SSDT_NtQueryDirectoryFile, NT_ARG(dh), 0ULL, 0ULL, 0ULL, NT_ARG(iob),
                                           NT_ARG(info48), sizeof(info48), 1ULL, 1ULL, NT_ARG(&us_pat), 1ULL);
                name_len = *(unsigned int *)(info48 + 60);
                same = name_len == (nunits - 3) * 2;
                for (k = 0; same && k < nunits - 3; k++)
                    if (((unsigned short *)(info48 + 64))[k] != xname[3 + k])
                        same = 0;
                UTEST_ASSERT(st == 0 && same, "a lower-case Cyrillic expression lists it by its own name");
                sys_closehandle((HANDLE)dh);
                dh = 0;
            }
            /* The destination is exclusive to this test too: a rename refused
             * because it exists leaves both names where they were. */
            st = (long long)nt_syscall(SSDT_NtCreateFile, NT_ARG(&h), 0x00010000ULL, NT_ARG(&oa_x), NT_ARG(iob),
                                       0ULL, 0ULL, 7ULL, 1ULL, 0ULL, 0ULL, 0ULL);
            UTEST_ASSERT(st == 0 && h != 0, "it opens with DELETE for a rename");
            if (h) {
                for (k = 0; k < sizeof(ri); k++)
                    ri[k] = 0;
                *(unsigned int *)(ri + 16) = (unsigned int)(sizeof(newcomp) - 2);
                for (k = 0; k < sizeof(newcomp) - 2; k++)
                    ri[20 + k] = ((const unsigned char *)newcomp)[k];
                st = (long long)nt_syscall(SSDT_NtSetInformationFile, NT_ARG(h), NT_ARG(iob), NT_ARG(ri),
                                           sizeof(ri), 10ULL);
                UTEST_ASSERT(st == 0, "and is renamed to another Cyrillic name");
                if (st == 0)
                    renamed = 1;
                sys_closehandle((HANDLE)h);
                h = 0;
            }
            if (renamed) {
                st = (long long)nt_syscall(SSDT_NtCreateFile, NT_ARG(&h), 0x80000000ULL, NT_ARG(&oa_x),
                                           NT_ARG(iob), 0ULL, 0ULL, 7ULL, 1ULL, 0ULL, 0ULL, 0ULL);
                UTEST_ASSERT(((unsigned long long)st & 0xFFFFFFFFULL) == 0xC0000034ULL, "the old name is gone");
                if (h) {
                    sys_closehandle((HANDLE)h);
                    h = 0;
                }
                st = (long long)nt_syscall(SSDT_NtDeleteFile, NT_ARG(&oa_xn));
                UTEST_ASSERT(st == 0, "and the new one is deleted");
            } else {
                st = (long long)nt_syscall(SSDT_NtDeleteFile, NT_ARG(&oa_x));
                UTEST_ASSERT(st == 0, "the file this test created is deleted by its first name");
            }
        }

        /* C: create, list, open, delete, again only a name created here. */
        created = 0;
        st = (long long)nt_syscall(SSDT_NtCreateFile, NT_ARG(&h), 0xC0010000ULL, NT_ARG(&oa_c), NT_ARG(iob),
                                   0ULL, 0ULL, 7ULL, 2ULL, 0ULL, 0ULL, 0ULL);
        UTEST_ASSERT(st == 0 && h != 0, "the same name is created on C:");
        if (st == 0 && h) {
            created = 1;
            sys_closehandle((HANDLE)h);
            h = 0;
        }
        if (created) {
            st = (long long)nt_syscall(SSDT_NtCreateFile, NT_ARG(&dh), 0x80000000ULL, NT_ARG(&oa_cr), NT_ARG(iob),
                                       0ULL, 0ULL, 7ULL, 1ULL, 1ULL, 0ULL, 0ULL);
            UTEST_ASSERT(st == 0 && dh != 0, "C:\\ opens as a directory");
            if (dh) {
                struct u_us48 us_exact = { (unsigned short)((nunits - 3) * 2), (unsigned short)((nunits - 3) * 2),
                                           0, NT_ARG(&cname48[3]) };
                for (k = 0; k < sizeof(info48); k++)
                    info48[k] = 0xCC;
                iob[0] = iob[1] = 0x5A5A5A5A5A5A5A5AULL;
                st = (long long)nt_syscall(SSDT_NtQueryDirectoryFile, NT_ARG(dh), 0ULL, 0ULL, 0ULL, NT_ARG(iob),
                                           NT_ARG(info48), sizeof(info48), 1ULL, 1ULL, NT_ARG(&us_exact), 1ULL);
                name_len = *(unsigned int *)(info48 + 60);
                same = name_len == (nunits - 3) * 2;
                for (k = 0; same && k < nunits - 3; k++)
                    if (((unsigned short *)(info48 + 64))[k] != cname48[3 + k])
                        same = 0;
                UTEST_ASSERT(st == 0 && same && iob[1] == 64ULL + (nunits - 3) * 2,
                             "C:\\ lists it under its exact name, every unit and the record length");
                sys_closehandle((HANDLE)dh);
                dh = 0;
            }
            st = (long long)nt_syscall(SSDT_NtCreateFile, NT_ARG(&h), 0x80000000ULL, NT_ARG(&oa_c), NT_ARG(iob),
                                       0ULL, 0ULL, 7ULL, 1ULL, 0ULL, 0ULL, 0ULL);
            UTEST_ASSERT(st == 0 && h != 0, "it opens on C:");
            if (h) {
                sys_closehandle((HANDLE)h);
                h = 0;
            }
            st = (long long)nt_syscall(SSDT_NtDeleteFile, NT_ARG(&oa_c));
            UTEST_ASSERT(st == 0, "and is deleted from C:");
        }
    }

    /* ---- 1e. A DELETE-only open through the ring-3 dispatch ------------ *
     * Last, because an unveil only narrows: with no pledge or unveil the file
     * opens for DELETE alone; after an unveil of C:\ without create the same
     * open is refused by the handler's gate before it looks the name up (the
     * file is already gone, so a refusal that came from the walk would read
     * not-found). The gate's pledge half, which ends the task, is tested in
     * the kernel suite: a forked child here would take a task slot later
     * binaries need (reaped slots are not reused yet). */
    {
        static unsigned short pname[] = { 'C', ':', '\\', 's', '4', '4', 'd', '.', 't', 'x', 't' };
        static unsigned short dname[] = { 'C', ':', '\\', 's', '4', '4', 'd', '.', 't', 'x', 't' };
        static unsigned short root_w[] = { 'C', ':', '\\' };
        static unsigned short rw_w[] = { 'r', 'w' };
        struct u_us { unsigned short len, max; unsigned int pad; unsigned long long buf; }
            pus = { sizeof(pname), sizeof(pname), 0, NT_ARG(pname) },
            dus = { sizeof(dname), sizeof(dname), 0, NT_ARG(dname) },
            rus = { sizeof(root_w), sizeof(root_w), 0, NT_ARG(root_w) },
            wus = { sizeof(rw_w), sizeof(rw_w), 0, NT_ARG(rw_w) };
        struct { unsigned int len, pad; unsigned long long root, name; unsigned int attr, pad2;
                 unsigned long long sd, qos; }
            poa = { 48, 0, 0, NT_ARG(&pus), 0x40, 0, 0, 0 },
            doa = { 48, 0, 0, NT_ARG(&dus), 0x40, 0, 0, 0 };
        unsigned long long iob[2] = { 0, 0 };
        unsigned long long h = 0;
        long long st;
        int created;

        /* FILE_CREATE, so the test only ever deletes a file it made itself:
         * a file of that name already there is left alone. */
        st = (long long)nt_syscall(SSDT_NtCreateFile, NT_ARG(&h), 0xC0000000ULL, NT_ARG(&poa), NT_ARG(iob),
                                   0ULL, 0ULL, 7ULL, 2ULL, 0ULL, 0ULL, 0ULL);
        created = st == 0 && h != 0;
        UTEST_ASSERT(created, "C:\\s44d.txt is created for the test");
        if (h)
            sys_closehandle((HANDLE)h);

        if (created) {
            h = 0;
            st = (long long)nt_syscall(SSDT_NtCreateFile, NT_ARG(&h), 0x00010000ULL, NT_ARG(&poa), NT_ARG(iob),
                                       0ULL, 0ULL, 7ULL, 1ULL, 0ULL, 0ULL, 0ULL);
            UTEST_ASSERT(st == 0 && h != 0, "a task with no pledge or unveil opens it for DELETE alone");
            if (h)
                sys_closehandle((HANDLE)h);
            st = (long long)nt_syscall(SSDT_NtDeleteFile, NT_ARG(&doa));
            UTEST_ASSERT(st == 0, "and the file is removed again");
        }

        st = (long long)nt_syscall(SSDT_NtUnveil, NT_ARG(&rus), NT_ARG(&wus));
        UTEST_ASSERT(st == 0, "C:\\ is unveiled for read and write only");
        h = 0x4444ULL;
        st = (long long)nt_syscall(SSDT_NtCreateFile, NT_ARG(&h), 0x00010000ULL, NT_ARG(&poa), NT_ARG(iob),
                                   0ULL, 0ULL, 7ULL, 1ULL, 0ULL, 0ULL, 0ULL);
        UTEST_ASSERT(((unsigned long long)st & 0xFFFFFFFFULL) == 0xC0000022ULL && h == 0x4444ULL,
                     "so the DELETE-only open is refused access by the gate, with no handle");
    }

    UTEST_END();
    return g_fail;
}
