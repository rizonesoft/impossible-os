/* ============================================================================
 * test_nt_file_native.c -- the native signatures of the file services
 *
 * The native file services: NtReadFile, NtWriteFile, NtCreateFile, NtOpenFile,
 * NtQueryDirectoryFile, NtLockFile, NtUnlockFile and NtQueryDirectoryObject
 * take the arguments Windows gives them. Kernel-mode calls through
 * ssdt_dispatch_words; the ring-3 calls are in user/test/test_fileio.c.
 * ============================================================================ */

#include "kernel/types.h"
#include "kernel/test/test.h"
#include "kernel/nt/ssdt.h"
#include "kernel/nt/ntstatus.h"
#include "kernel/nt/nt_types.h"
#include "kernel/nt/nt_file.h"
#include "kernel/nt/nt_sync.h"
#include "kernel/nt/service_numbers.h"
#include "kernel/ob/ob.h"
#include "kernel/ob/ob_event.h"
#include "kernel/ob/ob_file.h"
#include "kernel/ob/peb.h"
#include "kernel/fs/vfs.h"
#include "kernel/sched/task.h"
#include "kernel/atomic.h"
#include "libc/string.h"

/* ---- The FileName expression -------------------------------------------- */

static void test_nt_name_in_expression(void)
{
    char longname[NT_DIR_EXPR_MAX + 2];
    uint32_t i;

    TEST_ASSERT_EQ(nt_name_in_expression("*", "anything.at.all"), 1, "* matches every name");
    TEST_ASSERT_EQ(nt_name_in_expression("*.TXT", "hello.txt"), 1, "*.TXT matches hello.txt, case aside");
    TEST_ASSERT_EQ(nt_name_in_expression("*.TXT", "hello.doc"), 0, "*.TXT does not match hello.doc");
    TEST_ASSERT_EQ(nt_name_in_expression("*.TXT", "txt"), 0, "nor a name with no dot");
    TEST_ASSERT_EQ(nt_name_in_expression("H?LLO.TXT", "hallo.txt"), 1, "? is one character");
    TEST_ASSERT_EQ(nt_name_in_expression("H?LLO.TXT", "hllo.txt"), 0, "and never none");
    TEST_ASSERT_EQ(nt_name_in_expression("README", "readme"), 1, "a name with no wildcard is itself");
    TEST_ASSERT_EQ(nt_name_in_expression("README", "readme.md"), 0, "and nothing longer");
    TEST_ASSERT_EQ(nt_name_in_expression("A*B*C", "aXXbYYc"), 1, "two stars");
    TEST_ASSERT_EQ(nt_name_in_expression("A*B*C", "aXXcYYb"), 0, "two stars in order");
    TEST_ASSERT_EQ(nt_name_in_expression("<.TXT", "a.b.txt"), 1, "< runs up to the last dot");
    TEST_ASSERT_EQ(nt_name_in_expression("<.TXT", "a.txt.b"), 0, "and not past it");
    TEST_ASSERT_EQ(nt_name_in_expression("<", "a.b"), 0, "< alone stops at a dot");
    TEST_ASSERT_EQ(nt_name_in_expression("<", "abc"), 1, "and takes a name with none");
    TEST_ASSERT_EQ(nt_name_in_expression(">>>", "ab"), 1, "> matches nothing at the end");
    TEST_ASSERT_EQ(nt_name_in_expression(">>>", "abcd"), 0, "and one character elsewhere");
    TEST_ASSERT_EQ(nt_name_in_expression("A>.TXT", "a.txt"), 1, "> matches nothing before a dot");
    TEST_ASSERT_EQ(nt_name_in_expression("ABC\"", "abc"), 1, "\" matches nothing at the end");
    TEST_ASSERT_EQ(nt_name_in_expression("ABC\"", "abc."), 1, "or a dot");
    TEST_ASSERT_EQ(nt_name_in_expression("ABC\"", "abcd"), 0, "and nothing else");

    for (i = 0; i <= NT_DIR_EXPR_MAX; i++)
        longname[i] = 'a';
    longname[NT_DIR_EXPR_MAX + 1] = '\0';
    TEST_ASSERT_EQ(nt_name_in_expression("*A", longname), 0, "a name past the component limit matches nothing");
    longname[NT_DIR_EXPR_MAX] = '\0';
    TEST_ASSERT_EQ(nt_name_in_expression("*A", longname), 1, "a name at the limit is matched");
    {
        /* A run of < over the longest dotless name: each row fills each
         * position once, and the answer is still a match. */
        char many[NT_DIR_EXPR_MAX + 1];
        for (i = 0; i < NT_DIR_EXPR_MAX; i++)
            many[i] = DOS_STAR;
        many[NT_DIR_EXPR_MAX] = '\0';
        TEST_ASSERT_EQ(nt_name_in_expression(many, longname), 1, "a full row of < matches a dotless name");
    }
}

static void test_nt_dir_expr_from_user(void)
{
    static uint16_t wide[] = { '*', '.', 't', 'x', 't' };
    static uint16_t bad[] = { 'a', 0x00E9 };
    UNICODE_STRING us = { .Length = sizeof(wide), .MaximumLength = sizeof(wide), .Buffer = wide };
    char out[NT_DIR_EXPR_MAX + 1];

    TEST_ASSERT_EQ((uint64_t)nt_dir_expr_from_user(0, out), (uint64_t)STATUS_SUCCESS, "no FileName");
    TEST_ASSERT(out[0] == '*' && out[1] == '\0', "is every name");
    TEST_ASSERT_EQ((uint64_t)nt_dir_expr_from_user((uint64_t)&us, out), (uint64_t)STATUS_SUCCESS, "a FileName");
    TEST_ASSERT(out[0] == '*' && out[2] == 'T' && out[4] == 'T' && out[5] == '\0', "is kept in upper case");
    us.Length = 3;
    TEST_ASSERT_EQ((uint64_t)nt_dir_expr_from_user((uint64_t)&us, out), (uint64_t)STATUS_OBJECT_NAME_INVALID,
                   "half a character is refused");
    us.Length = sizeof(wide);
    us.MaximumLength = 2;
    TEST_ASSERT_EQ((uint64_t)nt_dir_expr_from_user((uint64_t)&us, out), (uint64_t)STATUS_OBJECT_NAME_INVALID,
                   "a length past the capacity is refused");
    us.Buffer = bad;
    us.Length = us.MaximumLength = sizeof(bad);
    TEST_ASSERT_EQ((uint64_t)nt_dir_expr_from_user((uint64_t)&us, out), (uint64_t)STATUS_OBJECT_NAME_INVALID,
                   "a character past ASCII is refused, not folded");
}

/* ---- The Event of a native I/O call -------------------------------------- */

static int test_event_state(HANDLE eh)
{
    HANDLE_TABLE_ENTRY *e = ObpLookupHandle(&task_current()->handle_table, eh);
    return e && e->object ? atomic_read(&((EVENT_OBJECT *)e->object)->event.state) : -1;
}

static void test_nt_io_completion(void)
{
    HANDLE_TABLE *ht = &task_current()->handle_table;
    HANDLE eh = NtCreateEvent(ht, (const char *)0, EVENT_MANUAL_RESET, 1);
    HANDLE fh;
    NT_IO_COMPLETION c;
    const char *path = "C:\\Impossible\\test_s35_iocompl.txt";

    TEST_ASSERT(eh != INVALID_HANDLE_VALUE, "an event to complete with");
    if (eh == INVALID_HANDLE_VALUE)
        return;
    TEST_ASSERT_EQ((uint64_t)nt_io_completion_begin((uint64_t)eh, 0, &c), (uint64_t)STATUS_SUCCESS,
                   "an event handle is taken");
    TEST_ASSERT_EQ(test_event_state(eh), 0, "and cleared before the work");
    nt_io_completion_end(&c);
    TEST_ASSERT_EQ(test_event_state(eh), 1, "and set when it is done");
    TEST_ASSERT(c.event == (void *)0, "and let go");

    TEST_ASSERT_EQ((uint64_t)nt_io_completion_begin(0, 0, &c), (uint64_t)STATUS_SUCCESS, "no event is fine");
    nt_io_completion_end(&c);
    TEST_ASSERT_EQ((uint64_t)nt_io_completion_begin((uint64_t)eh, 0x1000, &c), (uint64_t)STATUS_NOT_SUPPORTED,
                   "a completion APC is refused");
    TEST_ASSERT_EQ(test_event_state(eh), 1, "before the event is touched");
    TEST_ASSERT_EQ((uint64_t)nt_io_completion_begin(0x7FFFFFF0u, 0, &c), (uint64_t)STATUS_INVALID_HANDLE,
                   "a handle that is not there is refused");

    if (vfs_create(path, VFS_FILE) == 0) {
        fh = ob_create_file_handle(path, VFS_O_READ);
        if (fh != INVALID_HANDLE_VALUE) {
            TEST_ASSERT_EQ((uint64_t)nt_io_completion_begin((uint64_t)fh, 0, &c),
                           (uint64_t)STATUS_OBJECT_TYPE_MISMATCH, "a file is not an event");
            NtClose(ht, fh);
        }
        vfs_unlink(path);
    }
    NtClose(ht, eh);
}

/* ---- NtReadFile / NtWriteFile ------------------------------------------- */

static FILE_OBJECT *test_file_object(HANDLE fh)
{
    HANDLE_TABLE_ENTRY *e = ObpLookupHandle(&task_current()->handle_table, fh);
    return e ? (FILE_OBJECT *)e->object : (FILE_OBJECT *)0;
}

static int32_t test_object_refs(HANDLE h)
{
    HANDLE_TABLE_ENTRY *e = ObpLookupHandle(&task_current()->handle_table, h);
    return e && e->object ? atomic_read(&OB_HEADER_FROM_BODY(e->object)->ref_count) : -1;
}

static void test_nt_read_write_native(void)
{
    HANDLE_TABLE *ht = &task_current()->handle_table;
    const char *path = "C:\\Impossible\\test_s35_rw.txt";
    HANDLE fh, eh;
    IO_STATUS_BLOCK iosb;
    uint64_t at = 2, zero = 0, past = 100, here = FILE_USE_FILE_POINTER_POSITION;
    uint64_t end = FILE_WRITE_TO_END_OF_FILE, too_far = 0x100000000ull;
    uint32_t key = 7;
    FILE_OBJECT *fo;
    char rb[8] = {0};

    if (vfs_create(path, VFS_FILE) != 0) {
        TEST_SKIP("vfs_create failed (C: not mounted?)");
        return;
    }
    fh = ob_create_file_handle(path, VFS_O_READ | VFS_O_WRITE);
    eh = NtCreateEvent(ht, (const char *)0, EVENT_MANUAL_RESET, 0);
    if (fh == INVALID_HANDLE_VALUE || eh == INVALID_HANDLE_VALUE) {
        TEST_SKIP("no file or event for the read/write test");
        if (fh != INVALID_HANDLE_VALUE)
            NtClose(ht, fh);
        if (eh != INVALID_HANDLE_VALUE)
            NtClose(ht, eh);
        vfs_unlink(path);
        return;
    }
    fo = test_file_object(fh);
    {
        const uint64_t w[SSDT_ARGC_MAX] = { (uint64_t)fh, (uint64_t)eh, 0, 0, (uint64_t)&iosb,
                                            (uint64_t)"ABCD", 4 };
        iosb.Status = -1;
        TEST_ASSERT_EQ((uint64_t)ssdt_dispatch_words(SSDT_NtWriteFile, w), (uint64_t)STATUS_SUCCESS,
                       "NtWriteFile takes its nine");
        TEST_ASSERT_EQ(iosb.Information, 4ull, "and says how much it wrote");
        TEST_ASSERT_EQ(test_event_state(eh), 1, "and sets its event");
    }
    {
        /* Put the handle inside the file, so an append that wrote at the
         * handle's position would land on "CD". */
        const uint64_t r[SSDT_ARGC_MAX] = { (uint64_t)fh, 0, 0, 0, (uint64_t)&iosb,
                                            (uint64_t)rb, 2, (uint64_t)&zero };
        TEST_ASSERT_EQ((uint64_t)ssdt_dispatch_words(SSDT_NtReadFile, r), (uint64_t)STATUS_SUCCESS,
                       "a read of the first two bytes");
        TEST_ASSERT_EQ(fo ? fo->offset : 0, 2ull, "leaves the handle at byte 2");
    }
    {
        const uint64_t w[SSDT_ARGC_MAX] = { (uint64_t)fh, 0, 0, 0, (uint64_t)&iosb,
                                            (uint64_t)"EF", 2, (uint64_t)&end };
        TEST_ASSERT_EQ((uint64_t)ssdt_dispatch_words(SSDT_NtWriteFile, w), (uint64_t)STATUS_SUCCESS,
                       "FILE_WRITE_TO_END_OF_FILE writes at the end, not at the handle");
        TEST_ASSERT_EQ(fo ? fo->offset : 0, 6ull, "and leaves the handle after what it wrote");
        TEST_ASSERT_EQ(fo && fo->vfs_node ? fo->vfs_node->size : 0, 6ull, "the file is six bytes");
    }
    {
        /* Key is the ninth: a pointer to a ULONG, read and kept for locks. */
        const uint64_t r[SSDT_ARGC_MAX] = { (uint64_t)fh, (uint64_t)eh, 0, 0, (uint64_t)&iosb,
                                            (uint64_t)rb, 6, (uint64_t)&at, (uint64_t)&key };
        memset(rb, 0, sizeof(rb));
        TEST_ASSERT_EQ((uint64_t)ssdt_dispatch_words(SSDT_NtReadFile, r), (uint64_t)STATUS_SUCCESS,
                       "NtReadFile takes its nine, a Key among them");
        TEST_ASSERT_EQ(iosb.Information, 4ull, "from byte 2 to the end");
        TEST_ASSERT(rb[0] == 'C' && rb[1] == 'D' && rb[2] == 'E' && rb[3] == 'F', "the appended bytes follow ABCD");
    }
    {
        /* A read past the end fails and leaves the handle where it was. */
        const uint64_t set[SSDT_ARGC_MAX] = { (uint64_t)fh, 0, 0, 0, (uint64_t)&iosb,
                                              (uint64_t)rb, 2, (uint64_t)&zero };
        const uint64_t r[SSDT_ARGC_MAX] = { (uint64_t)fh, 0, 0, 0, (uint64_t)&iosb,
                                            (uint64_t)rb, 6, (uint64_t)&past };
        const uint64_t again[SSDT_ARGC_MAX] = { (uint64_t)fh, 0, 0, 0, (uint64_t)&iosb,
                                                (uint64_t)rb, 6, (uint64_t)&here };
        (void)ssdt_dispatch_words(SSDT_NtReadFile, set);
        TEST_ASSERT_EQ((uint64_t)ssdt_dispatch_words(SSDT_NtReadFile, r), (uint64_t)STATUS_END_OF_FILE,
                       "a read at byte 100 of a six-byte file is the end");
        TEST_ASSERT_EQ(fo ? fo->offset : 0, 2ull, "and does not move the handle");
        memset(rb, 0, sizeof(rb));
        TEST_ASSERT_EQ((uint64_t)ssdt_dispatch_words(SSDT_NtReadFile, again), (uint64_t)STATUS_SUCCESS,
                       "FILE_USE_FILE_POINTER_POSITION then reads from byte 2");
        TEST_ASSERT(rb[0] == 'C' && rb[3] == 'F' && iosb.Information == 4, "CDEF");
        TEST_ASSERT_EQ((uint64_t)ssdt_dispatch_words(SSDT_NtReadFile, again), (uint64_t)STATUS_END_OF_FILE,
                       "and the next read from the handle is the end");
    }
    {
        /* A call that fails after taking its Event still sets it and lets it
         * go: the event is signalled and holds no extra reference. */
        const uint64_t r[SSDT_ARGC_MAX] = { (uint64_t)fh, (uint64_t)eh, 0, 0, (uint64_t)&iosb,
                                            (uint64_t)rb, 6, (uint64_t)&too_far };
        int32_t refs = test_object_refs(eh);
        TEST_ASSERT_EQ((uint64_t)ssdt_dispatch_words(SSDT_NtReadFile, r), (uint64_t)STATUS_INVALID_PARAMETER,
                       "a read past the 4 GiB VFS offset is refused after the event is taken");
        TEST_ASSERT_EQ(test_event_state(eh), 1, "and the event is set");
        TEST_ASSERT_EQ(test_object_refs(eh), refs, "with no reference left behind");
    }
    {
        const uint64_t r[SSDT_ARGC_MAX] = { (uint64_t)fh, (uint64_t)eh, 0x1000, 0, (uint64_t)&iosb,
                                            (uint64_t)rb, 6 };
        TEST_ASSERT_EQ((uint64_t)ssdt_dispatch_words(SSDT_NtReadFile, r), (uint64_t)STATUS_NOT_SUPPORTED,
                       "a completion APC is refused before the read");
    }
    NtClose(ht, eh);
    NtClose(ht, fh);
    vfs_unlink(path);
}

/* ---- Appends from two threads -------------------------------------------- */

#define TEST_APPEND_CHUNKS 32u
#define TEST_APPEND_CHUNK  8u

static HANDLE test_append_handle;
static volatile uint32_t test_append_failures;

static void test_append_worker(void *arg)
{
    char chunk[TEST_APPEND_CHUNK];
    uint64_t end = FILE_WRITE_TO_END_OF_FILE;
    IO_STATUS_BLOCK iosb;
    uint32_t i;

    memset(chunk, (int)(uintptr_t)arg, sizeof(chunk));
    for (i = 0; i < TEST_APPEND_CHUNKS; i++) {
        const uint64_t w[SSDT_ARGC_MAX] = { (uint64_t)test_append_handle, 0, 0, 0, (uint64_t)&iosb,
                                            (uint64_t)chunk, TEST_APPEND_CHUNK, (uint64_t)&end };
        if (ssdt_dispatch_words(SSDT_NtWriteFile, w) != STATUS_SUCCESS ||
            iosb.Information != TEST_APPEND_CHUNK)
            __atomic_fetch_add(&test_append_failures, 1u, __ATOMIC_RELAXED);
        yield();
    }
}

static void test_nt_write_append_concurrent(void)
{
    HANDLE_TABLE *ht = &task_current()->handle_table;
    const char *path = "C:\\Impossible\\test_s35_append.txt";
    static uint8_t back[2 * TEST_APPEND_CHUNKS * TEST_APPEND_CHUNK];
    uint32_t i, as = 0, bs = 0, torn = 0;
    int ta, tb;
    FILE_OBJECT *fo;

    if (vfs_create(path, VFS_FILE) != 0) {
        TEST_SKIP("vfs_create failed (C: not mounted?)");
        return;
    }
    test_append_handle = ob_create_file_handle(path, VFS_O_READ | VFS_O_WRITE);
    if (test_append_handle == INVALID_HANDLE_VALUE) {
        TEST_SKIP("no file for the append test");
        vfs_unlink(path);
        return;
    }
    test_append_failures = 0;
    ta = kthread_create(test_append_worker, (void *)(uintptr_t)'A', 0);
    tb = kthread_create(test_append_worker, (void *)(uintptr_t)'B', 0);
    TEST_ASSERT(ta >= 0 && tb >= 0, "two appending threads start");
    if (ta >= 0)
        thread_join((uint32_t)ta);
    if (tb >= 0)
        thread_join((uint32_t)tb);
    TEST_ASSERT_EQ(test_append_failures, 0u, "every append succeeds and writes its eight bytes");

    fo = test_file_object(test_append_handle);
    TEST_ASSERT_EQ(fo && fo->vfs_node ? fo->vfs_node->size : 0, (uint64_t)sizeof(back),
                   "no append landed on another's offset: the file holds all of them");
    memset(back, 0, sizeof(back));
    if (fo && fo->vfs_node)
        (void)vfs_read(fo->vfs_node, 0, sizeof(back), back);
    for (i = 0; i < sizeof(back); i += TEST_APPEND_CHUNK) {
        uint32_t k;
        for (k = 1; k < TEST_APPEND_CHUNK; k++)
            if (back[i + k] != back[i])
                torn++;
        if (back[i] == 'A')
            as++;
        else if (back[i] == 'B')
            bs++;
    }
    TEST_ASSERT(as == TEST_APPEND_CHUNKS && bs == TEST_APPEND_CHUNKS && torn == 0,
                "each thread's chunks are all there and none is torn");
    NtClose(ht, test_append_handle);
    vfs_unlink(path);
}

/* ---- NtCreateFile / NtOpenFile ------------------------------------------ */

static void test_nt_create_file_native(void)
{
    static uint16_t name_w[] = { 'C', ':', '\\', 'I', 'm', 'p', 'o', 's', 's', 'i', 'b', 'l', 'e' };
    UNICODE_STRING name = { .Length = sizeof(name_w), .MaximumLength = sizeof(name_w), .Buffer = name_w };
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    HANDLE h = 0;
    uint64_t neg = (uint64_t)-1;
    char ea[8] = {0};

    memset(&oa, 0, sizeof(oa));
    oa.Length = sizeof(oa);
    oa.ObjectName = &name;
    {
        const uint64_t w[SSDT_ARGC_MAX] = { (uint64_t)&h, GENERIC_READ, (uint64_t)&oa, (uint64_t)&iosb,
                                            0, 0, FILE_SHARE_READ | 0x8, FILE_OPEN };
        TEST_ASSERT_EQ((uint64_t)ssdt_dispatch_words(SSDT_NtCreateFile, w), (uint64_t)STATUS_INVALID_PARAMETER,
                       "a share bit that does not exist is refused");
    }
    {
        const uint64_t w[SSDT_ARGC_MAX] = { (uint64_t)&h, GENERIC_READ, (uint64_t)&oa, (uint64_t)&iosb,
                                            0, 0, 0, FILE_OVERWRITE_IF + 1 };
        TEST_ASSERT_EQ((uint64_t)ssdt_dispatch_words(SSDT_NtCreateFile, w), (uint64_t)STATUS_INVALID_PARAMETER,
                       "a disposition past FILE_OVERWRITE_IF is refused");
    }
    {
        const uint64_t w[SSDT_ARGC_MAX] = { (uint64_t)&h, GENERIC_READ, (uint64_t)&oa, (uint64_t)&iosb,
                                            (uint64_t)&neg, 0, 0, FILE_OPEN };
        TEST_ASSERT_EQ((uint64_t)ssdt_dispatch_words(SSDT_NtCreateFile, w), (uint64_t)STATUS_INVALID_PARAMETER,
                       "a negative allocation size is refused");
    }
    {
        const uint64_t w[SSDT_ARGC_MAX] = { (uint64_t)&h, GENERIC_READ, (uint64_t)&oa, (uint64_t)&iosb,
                                            0, 0, 0, FILE_OPEN, 0, (uint64_t)ea, sizeof(ea) };
        TEST_ASSERT_EQ((uint64_t)ssdt_dispatch_words(SSDT_NtCreateFile, w), (uint64_t)STATUS_EAS_NOT_SUPPORTED,
                       "an EA buffer is refused");
        TEST_ASSERT_EQ(h, (HANDLE)0, "and no handle is made");
    }
    TEST_ASSERT_EQ((uint64_t)ssdt_dispatch(SSDT_NtOpenFile, (uint64_t)&h, GENERIC_READ, (uint64_t)&oa,
                                           (uint64_t)&iosb, 0x10, 0),
                   (uint64_t)STATUS_INVALID_PARAMETER, "NtOpenFile takes six and checks its share mask");
}

/* ---- NtQueryDirectoryFile ----------------------------------------------- */

#define S35_DIR "C:\\Impossible\\test_s35_dir"

static void s35_ustr(UNICODE_STRING *us, uint16_t *buf, const char *s)
{
    uint16_t n = 0;
    while (s[n]) {
        buf[n] = (uint16_t)(uint8_t)s[n];
        n++;
    }
    us->Length = us->MaximumLength = (uint16_t)(n * 2);
    us->Buffer = buf;
}

/* One single-entry query; the name it returned goes to out (empty if none). */
static NTSTATUS s35_query_one(HANDLE dh, uint64_t name, int restart, char *out)
{
    static uint8_t buf[512];
    IO_STATUS_BLOCK iosb;
    const uint64_t w[SSDT_ARGC_MAX] = { (uint64_t)dh, 0, 0, 0, (uint64_t)&iosb, (uint64_t)buf, sizeof(buf),
                                        FileDirectoryInformation, 1, name, (uint64_t)restart };
    NTSTATUS st = ssdt_dispatch_words(SSDT_NtQueryDirectoryFile, w);
    out[0] = '\0';
    if (st == STATUS_SUCCESS) {
        FILE_DIRECTORY_INFORMATION *di = (FILE_DIRECTORY_INFORMATION *)buf;
        uint32_t i, n = di->FileNameLength / 2;
        for (i = 0; i < n && i < 15; i++)
            out[i] = (char)di->FileName[i];
        out[i] = '\0';
    }
    return st;
}

static int s35_is(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static void test_nt_query_directory_native(void)
{
    HANDLE_TABLE *ht = &task_current()->handle_table;
    uint16_t wtxt[8], wdoc[8], wnone[8];
    UNICODE_STRING txt, doc, none;
    char n1[16], n2[16], n3[16];
    HANDLE dh;

    s35_ustr(&txt, wtxt, "*.txt");
    s35_ustr(&doc, wdoc, "*.doc");
    s35_ustr(&none, wnone, "*.zip");
    if (vfs_create(S35_DIR, VFS_DIRECTORY) != 0 ||
        vfs_create(S35_DIR "\\a.txt", VFS_FILE) != 0 ||
        vfs_create(S35_DIR "\\b.txt", VFS_FILE) != 0 ||
        vfs_create(S35_DIR "\\c.doc", VFS_FILE) != 0) {
        TEST_SKIP("could not build the directory fixture");
        goto out;
    }

    dh = ob_create_file_handle(S35_DIR, VFS_O_READ);
    if (dh == INVALID_HANDLE_VALUE) {
        TEST_SKIP("could not open the directory");
        goto out;
    }
    TEST_ASSERT_EQ((uint64_t)s35_query_one(dh, (uint64_t)&txt, 0, n1), (uint64_t)STATUS_SUCCESS, "the first .txt");
    TEST_ASSERT_EQ((uint64_t)s35_query_one(dh, (uint64_t)&doc, 0, n2), (uint64_t)STATUS_SUCCESS,
                   "a later FileName is not read");
    TEST_ASSERT((s35_is(n1, "a.txt") && s35_is(n2, "b.txt")) || (s35_is(n1, "b.txt") && s35_is(n2, "a.txt")),
                "two single-entry queries give the two .txt files");
    TEST_ASSERT_EQ((uint64_t)s35_query_one(dh, 0, 0, n3), (uint64_t)STATUS_NO_MORE_FILES,
                   "and then no more files: c.doc is never listed");
    TEST_ASSERT_EQ((uint64_t)s35_query_one(dh, (uint64_t)&doc, 1, n3), (uint64_t)STATUS_SUCCESS,
                   "a restart keeps the first expression");
    TEST_ASSERT(s35_is(n3, n1), "and starts again from the first .txt");
    NtClose(ht, dh);

    {
        /* vfs_readdir_entry: an entry in the caller's storage, which another
         * enumeration of the volume does not change; the end; a refusal. */
        struct vfs_node *dn = vfs_open(S35_DIR, VFS_O_READ);
        struct vfs_node *root = vfs_get_drive_root('C');
        struct vfs_node *file = vfs_open(S35_DIR "\\a.txt", VFS_O_READ);
        struct vfs_dirent e0, other;
        char kept[VFS_MAX_NAME];
        if (dn && root) {
            TEST_ASSERT_EQ(vfs_readdir_entry(dn, 0, &e0), VFS_DIR_ENTRY, "the first entry of the fixture");
            memcpy(kept, e0.name, sizeof(kept));
            (void)vfs_readdir(root, 0);
            (void)vfs_readdir_entry(root, 1, &other);
            TEST_ASSERT(memcmp(kept, e0.name, sizeof(kept)) == 0,
                        "is the caller's: reading C:\\ afterwards leaves it as it was");
            TEST_ASSERT_EQ(vfs_readdir_entry(dn, 3, &e0), VFS_DIR_END, "three entries, then the end");
        }
        TEST_ASSERT_EQ(vfs_readdir_entry(file, 0, &e0), VFS_DIR_ERROR, "a file is not a directory to read");
        TEST_ASSERT_EQ(vfs_readdir_entry(dn, 0, (struct vfs_dirent *)0), VFS_DIR_ERROR, "nor is nowhere to put it");
        if (file)
            vfs_close(file);
        if (dn)
            vfs_close(dn);
    }

    dh = ob_create_file_handle(S35_DIR, VFS_O_READ);
    if (dh != INVALID_HANDLE_VALUE) {
        TEST_ASSERT_EQ((uint64_t)s35_query_one(dh, (uint64_t)&none, 0, n1), (uint64_t)STATUS_NO_SUCH_FILE,
                       "a first query that matches nothing finds no such file");
        TEST_ASSERT_EQ((uint64_t)s35_query_one(dh, 0, 0, n1), (uint64_t)STATUS_NO_MORE_FILES,
                       "and a later one no more files");
        NtClose(ht, dh);
    }
out:
    vfs_unlink(S35_DIR "\\a.txt");
    vfs_unlink(S35_DIR "\\b.txt");
    vfs_unlink(S35_DIR "\\c.doc");
    vfs_unlink(S35_DIR);
}

/* ---- NtLockFile / NtUnlockFile ------------------------------------------ */

static NTSTATUS s35_lock(HANDLE fh, uint64_t off, uint64_t len, int exclusive)
{
    IO_STATUS_BLOCK iosb;
    const uint64_t w[SSDT_ARGC_MAX] = { (uint64_t)fh, 0, 0, 0, (uint64_t)&iosb, (uint64_t)&off, (uint64_t)&len,
                                        0, 1, (uint64_t)exclusive };
    return ssdt_dispatch_words(SSDT_NtLockFile, w);
}

static NTSTATUS s35_unlock(HANDLE fh, uint64_t off, uint64_t len)
{
    IO_STATUS_BLOCK iosb;
    return ssdt_dispatch(SSDT_NtUnlockFile, (uint64_t)fh, (uint64_t)&iosb, (uint64_t)&off, (uint64_t)&len, 0, 0);
}

static void test_nt_lock_native(void)
{
    HANDLE_TABLE *ht = &task_current()->handle_table;
    const char *path = "C:\\Impossible\\test_s35_lock.txt";
    HANDLE fh;

    if (vfs_create(path, VFS_FILE) != 0) {
        TEST_SKIP("vfs_create failed (C: not mounted?)");
        return;
    }
    fh = ob_create_file_handle(path, VFS_O_READ | VFS_O_WRITE);
    if (fh == INVALID_HANDLE_VALUE) {
        vfs_unlink(path);
        TEST_SKIP("no file for the lock test");
        return;
    }
    TEST_ASSERT_EQ((uint64_t)s35_lock(fh, 0, 10, 0), (uint64_t)STATUS_SUCCESS, "a shared lock");
    TEST_ASSERT_EQ((uint64_t)s35_lock(fh, 5, 10, 0), (uint64_t)STATUS_SUCCESS, "beside another shared one");
    TEST_ASSERT_EQ((uint64_t)s35_lock(fh, 8, 1, 1), (uint64_t)STATUS_LOCK_NOT_GRANTED,
                   "an exclusive lock over them is not granted");
    TEST_ASSERT_EQ((uint64_t)s35_lock(fh, 100, (uint64_t)-1, 1), (uint64_t)STATUS_INVALID_PARAMETER,
                   "a negative length is refused");
    TEST_ASSERT_EQ((uint64_t)s35_unlock(fh, 0, 10), (uint64_t)STATUS_SUCCESS, "NtUnlockFile takes its five");
    TEST_ASSERT_EQ((uint64_t)s35_unlock(fh, 0, 10), (uint64_t)STATUS_RANGE_NOT_LOCKED, "once");
    TEST_ASSERT_EQ((uint64_t)s35_unlock(fh, 5, 10), (uint64_t)STATUS_SUCCESS, "and the other");
    TEST_ASSERT_EQ((uint64_t)s35_lock(fh, 8, 1, 1), (uint64_t)STATUS_SUCCESS, "then the exclusive one is");
    TEST_ASSERT_EQ((uint64_t)s35_lock(fh, 8, 1, 0), (uint64_t)STATUS_LOCK_NOT_GRANTED,
                   "and nothing else over it");
    TEST_ASSERT_EQ((uint64_t)s35_unlock(fh, 8, 1), (uint64_t)STATUS_SUCCESS, "until it goes");
    NtClose(ht, fh);
    vfs_unlink(path);
}

/* ---- NtQueryDirectoryObject -------------------------------------------- */

static int s35_strcmp(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return (int)(uint8_t)*a - (int)(uint8_t)*b;
}

static void test_nt_query_directory_object_native(void)
{
    HANDLE_TABLE *ht = &task_current()->handle_table;
    OBJECT_DIRECTORY_INFORMATION rows[2];
    char first[64];
    uint32_t ctx = 0, got = 0, i;
    HANDLE dh = INVALID_HANDLE_VALUE;
    NTSTATUS st;

    if (NtOpenDirectoryObject(ht, "\\", 0, &dh) != 0) {
        TEST_SKIP("no handle to the namespace root");
        return;
    }
    memset(rows, 0, sizeof(rows));
    {
        const uint64_t w[SSDT_ARGC_MAX] = { (uint64_t)dh, (uint64_t)rows, sizeof(rows), 1, 1,
                                            (uint64_t)&ctx, (uint64_t)&got };
        st = ssdt_dispatch_words(SSDT_NtQueryDirectoryObject, w);
    }
    TEST_ASSERT_EQ((uint64_t)st, (uint64_t)STATUS_SUCCESS, "NtQueryDirectoryObject takes its seven");
    TEST_ASSERT_EQ(got, 1u, "a single-entry query returns one row");
    TEST_ASSERT(rows[1].name[0] == '\0', "and leaves the second row alone");
    for (i = 0; i < sizeof(first); i++)
        first[i] = rows[0].name[i];
    {
        const uint64_t w[SSDT_ARGC_MAX] = { (uint64_t)dh, (uint64_t)rows, sizeof(rows), 1, 0,
                                            (uint64_t)&ctx, (uint64_t)&got };
        st = ssdt_dispatch_words(SSDT_NtQueryDirectoryObject, w);
    }
    TEST_ASSERT_EQ((uint64_t)st, (uint64_t)STATUS_SUCCESS, "a second single-entry query");
    TEST_ASSERT(first[0] != '\0' && s35_strcmp(first, rows[0].name) != 0, "returns the next entry, not the first");
    NtClose(ht, dh);
}

void test_register_nt_file_native(void)
{
    test_suite_register_cat("NT file: the FileName expression", test_nt_name_in_expression, TEST_CAT_FS);
    test_suite_register_cat("NT file: the FileName of a caller", test_nt_dir_expr_from_user, TEST_CAT_FS);
    test_suite_register_cat("NT file: the Event of a native call", test_nt_io_completion, TEST_CAT_FS);
    test_suite_register_cat("NT file: NtReadFile and NtWriteFile take nine", test_nt_read_write_native,
                            TEST_CAT_FS);
    test_suite_register_cat("NT file: appends from two threads never overlap", test_nt_write_append_concurrent,
                            TEST_CAT_FS);
    test_suite_register_cat("NT file: NtCreateFile takes eleven", test_nt_create_file_native, TEST_CAT_FS);
    test_suite_register_cat("NT file: NtQueryDirectoryFile keeps its expression", test_nt_query_directory_native,
                            TEST_CAT_FS);
    test_suite_register_cat("NT file: NtLockFile takes ten, NtUnlockFile five", test_nt_lock_native, TEST_CAT_FS);
    test_suite_register_cat("NT file: NtQueryDirectoryObject takes seven", test_nt_query_directory_object_native,
                            TEST_CAT_FS);
}
