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
#include "kernel/nt/filetime.h"
#include "kernel/nt/nt_unicode.h"
#include "kernel/nt/nls.h"
#include "kernel/nt/nt_sync.h"
#include "kernel/nt/zw.h"
#include "kernel/nt/nt_syscall.h"
#include "kernel/nt/service_numbers.h"
#include "kernel/ob/ob.h"
#include "kernel/ob/ob_event.h"
#include "kernel/ob/ob_file.h"
#include "kernel/ob/peb.h"
#include "kernel/fs/vfs.h"
#include "kernel/nt/pledge.h"
#include "kernel/mm/heap.h"
#include "kernel/sched/task.h"
#include "kernel/atomic.h"
#include "libc/string.h"

/* A path as the counted UTF-16 name a native caller passes: converted into
 * w[VFS_MAX_NAME], which must outlive the UNICODE_STRING. */
static void s48_wname(UNICODE_STRING *us, uint16_t *w, const char *path)
{
    uint32_t len;
    int units;

    for (len = 0; path[len]; len++)
        ;
    units = nt_utf8_to_wname(path, len, w, VFS_MAX_NAME);
    if (units < 0)
        units = 0;
    us->Length = (uint16_t)(units * 2);
    us->MaximumLength = (uint16_t)(units * 2);
    us->_pad = 0;
    us->Buffer = w;
}

/* ---- The FileName expression -------------------------------------------- */

static void test_nt_name_in_expression(void)
{
    char longname[NT_DIR_EXPR_MAX + 2];
    uint32_t i;

    TEST_ASSERT_EQ(nt_name_in_expression(u"*", "anything.at.all"), 1, "* matches every name");
    {
        /* A loaded NLS table may fold U+0100 and above its own way; file names
         * fold by the compiled table, as FAT32 lookup does, so a name that
         * opens in another case is also found by a search in that case. */
        static uint16_t up[0x431];
        static nls_published_t tbl, before;
        const nls_published_t *prev, *boot;
        NT_DIR_NAME dn;
        uint16_t dx[NT_DIR_EXPR_MAX + 1];

        for (i = 0; i < 0x431u; i++)
            up[i] = (uint16_t)i;
        up[0x430] = 0x8430u;                    /* not U+0410, the compiled fold */
        memset(&tbl, 0, sizeof(tbl));
        tbl.upcase = up;
        tbl.upcase_count = 0x431u;
        /* A known table stands in for whatever was active, so the restore is
         * checked against something that is not the compiled fallback. */
        memset(&before, 0, sizeof(before));
        before.nls_version = 0x4E4C5331u;
        boot = nls_test_set_active(&before);
        prev = nls_test_set_active(&tbl);
        memset(&dn, 0, sizeof(dn));
        dn.present = 1;
        dn.bytes = 2;
        dn.wide[0] = 0x0430u;
        TEST_ASSERT_EQ((uint64_t)nt_dir_name_expr(&dn, dx), (uint64_t)STATUS_SUCCESS, "a Cyrillic expression");
        TEST_ASSERT_EQ((uint64_t)dx[0], 0x0410ull, "folds by the compiled table, not a loaded one");
        TEST_ASSERT_EQ(nt_name_in_expression(u"\u0410", "\320\260"), 1,
                       "and a lower-case Cyrillic name matches its upper-case expression");
        TEST_ASSERT_EQ((uint64_t)(uintptr_t)nls_test_set_active(prev), (uint64_t)(uintptr_t)&tbl,
                       "the test's table is the one taken off");
        TEST_ASSERT_EQ((uint64_t)(uintptr_t)nls_test_set_active(boot), (uint64_t)(uintptr_t)&before,
                       "and the table active before it is the one put back");
    }
    {
        /* A kept status that is not an error still fails the conversion. */
        NT_DIR_NAME dn;
        uint16_t dx[NT_DIR_EXPR_MAX + 1];

        memset(&dn, 0, sizeof(dn));
        dn.present = 1;
        dn.bytes = 2;
        dn.wide[0] = 'A';
        dn.defer = (NTSTATUS)0x00000103; /* STATUS_PENDING */
        TEST_ASSERT_EQ((uint64_t)nt_dir_name_expr(&dn, dx), (uint64_t)STATUS_OBJECT_NAME_INVALID,
                       "a kept success-class status is reported as a failure");
    }
    {
        /* A fixed-width expression (literals and '?') matches in one pass. */
        static uint16_t fx_expr[242];
        static char fx_name[242];
        uint32_t k;

        for (k = 0; k < 240u; k++) {
            fx_expr[k] = '?';
            fx_name[k] = (char)('a' + k % 26u);
        }
        fx_expr[240] = 'Z';
        fx_expr[241] = 0;
        fx_name[240] = 'z';
        fx_name[241] = '\0';
        TEST_ASSERT_EQ(nt_name_in_expression(fx_expr, fx_name), 1, "240 '?' and Z match a 241-character name ending z");
        fx_name[240] = 'y';
        TEST_ASSERT_EQ(nt_name_in_expression(fx_expr, fx_name), 0, "and not one ending y");
        fx_name[240] = '\0';
        TEST_ASSERT_EQ(nt_name_in_expression(fx_expr, fx_name), 0, "nor a name one character short");
        TEST_ASSERT_EQ(nt_name_in_expression(u"A?C.TXT", "abc.txt"), 1, "literals and '?' case aside");
        TEST_ASSERT_EQ(nt_name_in_expression(u"A?C.TXT", "abc.txtx"), 0, "a longer name does not match");
    }
    TEST_ASSERT_EQ(nt_name_in_expression(u"*.TXT", "hello.txt"), 1, "*.TXT matches hello.txt, case aside");
    TEST_ASSERT_EQ(nt_name_in_expression(u"*.TXT", "hello.doc"), 0, "*.TXT does not match hello.doc");
    TEST_ASSERT_EQ(nt_name_in_expression(u"*.TXT", "txt"), 0, "nor a name with no dot");
    TEST_ASSERT_EQ(nt_name_in_expression(u"H?LLO.TXT", "hallo.txt"), 1, "? is one character");
    TEST_ASSERT_EQ(nt_name_in_expression(u"H?LLO.TXT", "hllo.txt"), 0, "and never none");
    TEST_ASSERT_EQ(nt_name_in_expression(u"README", "readme"), 1, "a name with no wildcard is itself");
    TEST_ASSERT_EQ(nt_name_in_expression(u"README", "readme.md"), 0, "and nothing longer");
    TEST_ASSERT_EQ(nt_name_in_expression(u"A*B*C", "aXXbYYc"), 1, "two stars");
    TEST_ASSERT_EQ(nt_name_in_expression(u"A*B*C", "aXXcYYb"), 0, "two stars in order");
    TEST_ASSERT_EQ(nt_name_in_expression(u"<.TXT", "a.b.txt"), 1, "< runs up to the last dot");
    TEST_ASSERT_EQ(nt_name_in_expression(u"<.TXT", "a.txt.b"), 0, "and not past it");
    TEST_ASSERT_EQ(nt_name_in_expression(u"<", "a.b"), 0, "< alone stops at a dot");
    TEST_ASSERT_EQ(nt_name_in_expression(u"<", "abc"), 1, "and takes a name with none");
    TEST_ASSERT_EQ(nt_name_in_expression(u">>>", "ab"), 1, "> matches nothing at the end");
    TEST_ASSERT_EQ(nt_name_in_expression(u">>>", "abcd"), 0, "and one character elsewhere");
    TEST_ASSERT_EQ(nt_name_in_expression(u"A>.TXT", "a.txt"), 1, "> matches nothing before a dot");
    TEST_ASSERT_EQ(nt_name_in_expression(u"ABC\"", "abc"), 1, "\" matches nothing at the end");
    TEST_ASSERT_EQ(nt_name_in_expression(u"ABC\"", "abc."), 1, "or a dot");
    TEST_ASSERT_EQ(nt_name_in_expression(u"ABC\"", "abcd"), 0, "and nothing else");
    /* Names past ASCII: the name is UTF-8, the expression folded units, and
     * '?' is one unit, so a pair needs two. */
    TEST_ASSERT_EQ(nt_name_in_expression(u"\u00C9T\u00C9.TXT", "\xc3\xa9t\xc3\xa9.txt"), 1,
                   "an accented name matches its fold");
    TEST_ASSERT_EQ(nt_name_in_expression(u"\u041F*", "\xd0\xbf\xd1\x80\xd0\xb8"), 1,
                   "a Cyrillic name matches across case");
    TEST_ASSERT_EQ(nt_name_in_expression(u"?.TXT", "\xe4\xb8\xad.txt"), 1, "a Chinese character is one unit");
    TEST_ASSERT_EQ(nt_name_in_expression(u"?.TXT", "\xf0\x9f\x98\x80.txt"), 0,
                   "an emoji is two units, not one");
    TEST_ASSERT_EQ(nt_name_in_expression(u"??.TXT", "\xf0\x9f\x98\x80.txt"), 1, "and two '?' take it");

    for (i = 0; i <= NT_DIR_EXPR_MAX; i++)
        longname[i] = 'a';
    longname[NT_DIR_EXPR_MAX + 1] = '\0';
    TEST_ASSERT_EQ(nt_name_in_expression(u"*A", longname), 0, "a name past the component limit matches nothing");
    longname[NT_DIR_EXPR_MAX] = '\0';
    TEST_ASSERT_EQ(nt_name_in_expression(u"*A", longname), 1, "a name at the limit is matched");
    {
        /* A run of < over the longest dotless name: each row fills each
         * position once, and the answer is still a match. */
        uint16_t many[NT_DIR_EXPR_MAX + 1];
        for (i = 0; i < NT_DIR_EXPR_MAX; i++)
            many[i] = DOS_STAR;
        many[NT_DIR_EXPR_MAX] = 0;
        TEST_ASSERT_EQ(nt_name_in_expression(many, longname), 1, "a full row of < matches a dotless name");
    }
}

static void test_nt_dir_expr_from_user(void)
{
    static uint16_t wide[] = { '*', '.', 't', 'x', 't' };
    static uint16_t accent[] = { 'a', 0x00E9 };
    static uint16_t lone[] = { 'a', 0xD83D, 'b' };
    static uint16_t nul[] = { 'a', 0, 'b' };
    UNICODE_STRING us = { .Length = sizeof(wide), .MaximumLength = sizeof(wide), .Buffer = wide };
    uint16_t out[NT_DIR_EXPR_MAX + 1];

    TEST_ASSERT_EQ((uint64_t)nt_dir_expr_from_user(0, out), (uint64_t)STATUS_SUCCESS, "no FileName");
    TEST_ASSERT(out[0] == '*' && out[1] == 0, "is every name");
    TEST_ASSERT_EQ((uint64_t)nt_dir_expr_from_user((uint64_t)&us, out), (uint64_t)STATUS_SUCCESS, "a FileName");
    TEST_ASSERT(out[0] == '*' && out[2] == 'T' && out[4] == 'T' && out[5] == 0, "is kept in upper case");
    us.Length = 3;
    TEST_ASSERT_EQ((uint64_t)nt_dir_expr_from_user((uint64_t)&us, out), (uint64_t)STATUS_OBJECT_NAME_INVALID,
                   "half a character is refused");
    us.Length = sizeof(wide);
    us.MaximumLength = 2;
    TEST_ASSERT_EQ((uint64_t)nt_dir_expr_from_user((uint64_t)&us, out), (uint64_t)STATUS_OBJECT_NAME_INVALID,
                   "a length past the capacity is refused");
    us.Buffer = accent;
    us.Length = us.MaximumLength = sizeof(accent);
    TEST_ASSERT_EQ((uint64_t)nt_dir_expr_from_user((uint64_t)&us, out), (uint64_t)STATUS_SUCCESS,
                   "a character past ASCII is taken");
    TEST_ASSERT(out[0] == 'A' && out[1] == 0x00C9 && out[2] == 0, "and folded like ASCII");
    us.Buffer = lone;
    us.Length = us.MaximumLength = sizeof(lone);
    TEST_ASSERT_EQ((uint64_t)nt_dir_expr_from_user((uint64_t)&us, out), (uint64_t)STATUS_OBJECT_NAME_INVALID,
                   "an unpaired surrogate is refused");
    us.Buffer = nul;
    us.Length = us.MaximumLength = sizeof(nul);
    TEST_ASSERT_EQ((uint64_t)nt_dir_expr_from_user((uint64_t)&us, out), (uint64_t)STATUS_OBJECT_NAME_INVALID,
                   "an embedded NUL is refused");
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

/* ---- A caller's buffer outside its half ----------------------------------
 * A user-mode caller that names kernel memory as its buffer is refused with
 * STATUS_ACCESS_VIOLATION before a byte moves: the file, the handle position
 * and the kernel memory are as they were. The services copy through a kernel
 * buffer by previous mode, so no filesystem or pipe ever sees the pointer. */
static uint8_t test_kernel_bytes[16] = "kernel-private!";

static void test_nt_io_user_buffer_refused(void)
{
    HANDLE_TABLE *ht = &task_current()->handle_table;
    const char *path = "C:\\Impossible\\test_s35_av.txt";
    static const char dir_name[] = "C:\\Impossible\\test_s35_av_new.txt";
    IO_STATUS_BLOCK iosb;
    FILE_OBJECT *fo;
    HANDLE fh;
    uint32_t mode;
    NTSTATUS st;
    uint8_t snap[sizeof(test_kernel_bytes)];

    if (vfs_create(path, VFS_FILE) != 0) {
        TEST_SKIP("vfs_create failed (C: not mounted?)");
        return;
    }
    fh = ob_create_file_handle(path, VFS_O_READ | VFS_O_WRITE);
    if (fh == INVALID_HANDLE_VALUE) {
        TEST_SKIP("no file for the user-buffer test");
        vfs_unlink(path);
        return;
    }
    fo = test_file_object(fh);
    {
        const uint64_t w[SSDT_ARGC_MAX] = { (uint64_t)fh, 0, 0, 0, (uint64_t)&iosb,
                                            (uint64_t)"ABCD", 4 };
        TEST_ASSERT_EQ((uint64_t)ssdt_dispatch_words(SSDT_NtWriteFile, w), (uint64_t)STATUS_SUCCESS,
                       "a kernel caller writes four bytes");
    }
    memcpy(snap, test_kernel_bytes, sizeof(snap));
    mode = ssdt_previous_mode();
    ssdt_set_previous_mode(SSDT_USER_MODE);
    {
        /* Write FROM kernel memory: would disclose it into the file. */
        const uint64_t w[SSDT_ARGC_MAX] = { (uint64_t)fh, 0, 0, 0, 0,
                                            (uint64_t)test_kernel_bytes, sizeof(test_kernel_bytes) };
        st = ssdt_dispatch_words(SSDT_NtWriteFile, w);
    }
    ssdt_set_previous_mode(mode);
    TEST_ASSERT_EQ((uint64_t)st, (uint64_t)STATUS_ACCESS_VIOLATION,
                   "a user caller's write from a kernel address is refused");
    TEST_ASSERT_EQ(fo && fo->vfs_node ? fo->vfs_node->size : 0, 4ull, "and the file did not grow");
    TEST_ASSERT_EQ(fo ? fo->offset : 0, 4ull, "nor did the handle move");

    fo->offset = 0;
    ssdt_set_previous_mode(SSDT_USER_MODE);
    {
        /* Read INTO kernel memory: would overwrite it with file bytes. */
        const uint64_t r[SSDT_ARGC_MAX] = { (uint64_t)fh, 0, 0, 0, 0,
                                            (uint64_t)test_kernel_bytes, 4 };
        st = ssdt_dispatch_words(SSDT_NtReadFile, r);
    }
    ssdt_set_previous_mode(mode);
    TEST_ASSERT_EQ((uint64_t)st, (uint64_t)STATUS_ACCESS_VIOLATION,
                   "a user caller's read into a kernel address is refused");
    TEST_ASSERT(memcmp(snap, test_kernel_bytes, sizeof(snap)) == 0, "and the kernel bytes are untouched");
    TEST_ASSERT_EQ(fo ? fo->offset : 1, 0ull, "nor did the handle move");

    {
        /* A handle out-parameter in the kernel: nothing is created. */
        static const uint16_t dir_name_w[] = u"C:\\Impossible\\test_s35_av_new.txt";
        static const UNICODE_STRING kname = { .Length = sizeof(dir_name_w) - 2,
                                              .MaximumLength = sizeof(dir_name_w),
                                              .Buffer = (uint16_t *)(uintptr_t)dir_name_w };
        OBJECT_ATTRIBUTES koa;
        HANDLE kh = 0;
        memset(&koa, 0, sizeof(koa));
        koa.Length = sizeof(koa);
        koa.ObjectName = (UNICODE_STRING *)(uintptr_t)&kname;
        ssdt_set_previous_mode(SSDT_USER_MODE);
        {
            const uint64_t c[SSDT_ARGC_MAX] = { (uint64_t)&kh, GENERIC_WRITE, (uint64_t)&koa, 0,
                                                0, 0, 0, FILE_CREATE };
            st = ssdt_dispatch_words(SSDT_NtCreateFile, c);
        }
        ssdt_set_previous_mode(mode);
        TEST_ASSERT_EQ((uint64_t)st, (uint64_t)STATUS_ACCESS_VIOLATION,
                       "a user caller's NtCreateFile into a kernel handle slot is refused");
        TEST_ASSERT(kh == 0, "the slot is untouched");
        {
            struct vfs_node *n = vfs_open(dir_name, VFS_O_READ);
            TEST_ASSERT(n == (struct vfs_node *)0, "and no file was created");
            if (n) {
                vfs_close(n);
                vfs_unlink(dir_name);
            }
        }
    }
    {
        /* By-name services: attributes or an output in the kernel are
         * refused before the file is touched. */
        static const uint16_t wpath[] = { 'C', ':', '\\', 'I', 'm', 'p', 'o', 's', 's', 'i', 'b', 'l', 'e',
                                          '\\', 't', 'e', 's', 't', '_', 's', '3', '5', '_', 'a', 'v', '.',
                                          't', 'x', 't' };
        static UNICODE_STRING wname = { .Length = sizeof(wpath), .MaximumLength = sizeof(wpath),
                                        .Buffer = (uint16_t *)(uintptr_t)wpath };
        static OBJECT_ATTRIBUTES koa = { .Length = sizeof(OBJECT_ATTRIBUTES), .ObjectName = &wname };
        static FILE_BASIC_INFORMATION kbi;
        struct vfs_node *n;

        memset(&kbi, 0x5A, sizeof(kbi));
        ssdt_set_previous_mode(SSDT_USER_MODE);
        st = ssdt_dispatch(SSDT_NtQueryAttributesFile, (uint64_t)&koa, (uint64_t)&kbi, 0, 0, 0, 0);
        ssdt_set_previous_mode(mode);
        TEST_ASSERT_EQ((uint64_t)st, (uint64_t)STATUS_ACCESS_VIOLATION,
                       "a user caller's NtQueryAttributesFile with kernel attributes is refused");
        TEST_ASSERT_EQ(kbi.FileAttributes, 0x5A5A5A5Au, "and writes nothing");
        TEST_ASSERT_EQ((uint64_t)ssdt_dispatch(SSDT_NtQueryAttributesFile, (uint64_t)&koa, (uint64_t)&kbi, 0, 0, 0, 0),
                       (uint64_t)STATUS_SUCCESS, "the same call from the kernel reads the file");
        ssdt_set_previous_mode(SSDT_USER_MODE);
        st = ssdt_dispatch(SSDT_NtDeleteFile, (uint64_t)&koa, 0, 0, 0, 0, 0);
        ssdt_set_previous_mode(mode);
        TEST_ASSERT_EQ((uint64_t)st, (uint64_t)STATUS_ACCESS_VIOLATION,
                       "a user caller's NtDeleteFile with kernel attributes is refused");
        n = vfs_open(path, VFS_O_READ);
        TEST_ASSERT(n != (struct vfs_node *)0, "and the file is still there");
        if (n)
            vfs_close(n);
    }
    NtClose(ht, fh);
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

/* C: is IXFS and says so: its name and flags from the volume, its serial and
 * creation time from its superblock, and sizes that are the volume's own, so
 * a file written takes its blocks out of the free count. */
static void test_nt_volume_facts_of_c(void)
{
    static uint8_t vb[128];
    FILE_FS_VOLUME_INFORMATION *vi = (FILE_FS_VOLUME_INFORMATION *)vb;
    FILE_FS_SIZE_INFORMATION *si = (FILE_FS_SIZE_INFORMATION *)vb;
    FILE_FS_ATTRIBUTE_INFORMATION *ai = (FILE_FS_ATTRIBUTE_INFORMATION *)vb;
    HANDLE_TABLE *ht = &task_current()->handle_table;
    struct vfs_volume_info info;
    IO_STATUS_BLOCK iosb;
    HANDLE dh;

    dh = ob_create_file_handle("C:\\", VFS_O_READ);
    TEST_ASSERT(dh != INVALID_HANDLE_VALUE, "C: is mounted");
    if (dh == INVALID_HANDLE_VALUE)
        return;
    TEST_ASSERT_EQ(vfs_volume_info(vfs_get_drive_root('C'), &info, 0), 0, "C: answers");

    TEST_ASSERT_EQ((uint64_t)ssdt_dispatch(SSDT_NtQueryVolumeInformationFile, (uint64_t)dh, (uint64_t)&iosb,
                                           (uint64_t)vb, sizeof(vb), FileFsAttributeInformation, 0),
                   (uint64_t)STATUS_SUCCESS, "C:'s file system is read");
    TEST_ASSERT(ai->FileSystemNameLength == 8u && ai->FileSystemName[0] == 'I' && ai->FileSystemName[3] == 'S',
                "and it is IXFS");
    TEST_ASSERT_EQ(ai->FileSystemAttributes & ~(uint32_t)FILE_READ_ONLY_VOLUME,
                   (uint32_t)(FILE_CASE_PRESERVED_NAMES | FILE_UNICODE_ON_DISK),
                   "names keep their case and match without it");
    TEST_ASSERT_EQ(ai->MaximumComponentNameLength, 251u, "a name is 251 bytes at most");
    TEST_ASSERT_EQ(iosb.Information, (uint64_t)(__builtin_offsetof(FILE_FS_ATTRIBUTE_INFORMATION, FileSystemName) + 8u),
                   "the reply is the header and the name");
    __builtin_memset(vb, 0xAB, sizeof(vb));
    TEST_ASSERT_EQ((uint64_t)ssdt_dispatch(SSDT_NtQueryVolumeInformationFile, (uint64_t)dh, (uint64_t)&iosb,
                                           (uint64_t)vb,
                                           __builtin_offsetof(FILE_FS_ATTRIBUTE_INFORMATION, FileSystemName) + 4u,
                                           FileFsAttributeInformation, 0),
                   (uint64_t)STATUS_BUFFER_OVERFLOW, "a buffer short of the name is an overflow");
    TEST_ASSERT(ai->FileSystemNameLength == 4u && ai->FileSystemName[0] == 'I' && ai->FileSystemName[1] == 'X',
                "that names the part it wrote");
    TEST_ASSERT_EQ(iosb.Information, (uint64_t)(__builtin_offsetof(FILE_FS_ATTRIBUTE_INFORMATION, FileSystemName) + 4u),
                   "and replies with what fit");
    TEST_ASSERT_EQ(vb[__builtin_offsetof(FILE_FS_ATTRIBUTE_INFORMATION, FileSystemName) + 4u], 0xABu,
                   "and nothing past the buffer");

    TEST_ASSERT_EQ((uint64_t)ssdt_dispatch(SSDT_NtQueryVolumeInformationFile, (uint64_t)dh, (uint64_t)&iosb,
                                           (uint64_t)vb, sizeof(vb), FileFsVolumeInformation, 0),
                   (uint64_t)STATUS_SUCCESS, "C: is read");
    TEST_ASSERT_EQ(vi->VolumeSerialNumber, info.serial, "its serial is the superblock's");
    TEST_ASSERT_EQ(vi->VolumeCreationTime, filetime_from_unix_seconds_checked(info.created_unix),
                   "and so is its creation time");
    TEST_ASSERT(vi->VolumeLabelLength == 26u && vi->VolumeLabel[0] == 'I' && vi->VolumeLabel[12] == 'S',
                "its label is the one mkfs gave it");
    __builtin_memset(vb, 0xAB, sizeof(vb));
    TEST_ASSERT_EQ((uint64_t)ssdt_dispatch(SSDT_NtQueryVolumeInformationFile, (uint64_t)dh, (uint64_t)&iosb,
                                           (uint64_t)vb,
                                           __builtin_offsetof(FILE_FS_VOLUME_INFORMATION, VolumeLabel) + 6u,
                                           FileFsVolumeInformation, 0),
                   (uint64_t)STATUS_BUFFER_OVERFLOW, "a buffer short of the label is an overflow");
    TEST_ASSERT(vi->VolumeLabelLength == 26u && vi->VolumeLabel[0] == 'I' && vi->VolumeLabel[1] == 'm' &&
                    vi->VolumeLabel[2] == 'p',
                "that names the whole label's length, and writes its first three letters");
    TEST_ASSERT_EQ(iosb.Information, (uint64_t)(__builtin_offsetof(FILE_FS_VOLUME_INFORMATION, VolumeLabel) + 6u),
                   "and replies with what fit");
    TEST_ASSERT_EQ(vb[__builtin_offsetof(FILE_FS_VOLUME_INFORMATION, VolumeLabel) + 6u], 0xABu,
                   "and nothing past the buffer");

    TEST_ASSERT_EQ((uint64_t)ssdt_dispatch(SSDT_NtQueryVolumeInformationFile, (uint64_t)dh, (uint64_t)&iosb,
                                           (uint64_t)vb, sizeof(vb), FileFsSizeInformation, 0),
                   (uint64_t)STATUS_SUCCESS, "C:'s sizes are read");
    TEST_ASSERT(si->SectorsPerAllocationUnit * si->BytesPerSector == 4096u, "a unit is an IXFS block");
    TEST_ASSERT(si->AvailableAllocationUnits < si->TotalAllocationUnits && si->TotalAllocationUnits > 0,
                "fewer free blocks than blocks");
    TEST_ASSERT_EQ((uint64_t)ssdt_dispatch(SSDT_NtQueryVolumeInformationFile, (uint64_t)dh, (uint64_t)&iosb,
                                           (uint64_t)vb, sizeof(FILE_FS_FULL_SIZE_INFORMATION) - 1u,
                                           FileFsFullSizeInformation, 0),
                   (uint64_t)STATUS_INFO_LENGTH_MISMATCH, "a full-size buffer a byte short is a length mismatch");
    {
        FILE_FS_FULL_SIZE_INFORMATION *fi = (FILE_FS_FULL_SIZE_INFORMATION *)vb;
        uint64_t total = si->TotalAllocationUnits, avail = si->AvailableAllocationUnits;

        TEST_ASSERT_EQ((uint64_t)ssdt_dispatch(SSDT_NtQueryVolumeInformationFile, (uint64_t)dh, (uint64_t)&iosb,
                                               (uint64_t)vb, sizeof(vb), FileFsFullSizeInformation, 0),
                       (uint64_t)STATUS_SUCCESS, "C:'s full sizes are read");
        TEST_ASSERT(fi->TotalAllocationUnits == total && fi->ActualAvailableAllocationUnits == avail &&
                        fi->CallerAvailableAllocationUnits == avail,
                    "and agree with its sizes");
        TEST_ASSERT_EQ(iosb.Information, (uint64_t)sizeof(FILE_FS_FULL_SIZE_INFORMATION), "the whole record");
    }

    NtClose(ht, dh);
}

static void test_nt_query_directory_native(void)
{
    HANDLE_TABLE *ht = &task_current()->handle_table;
    uint16_t wtxt[8], wnone[8];
    static uint16_t wwide[3] = { '*', 0x00E9, 'x' };
    UNICODE_STRING txt, none, wide, odd;
    char n1[16], n2[16], n3[16];
    HANDLE dh;

    s35_ustr(&txt, wtxt, "*.txt");
    s35_ustr(&none, wnone, "*.zip");
    /* Later FileNames that could never set an expression: a non-ASCII one, and
     * one of an odd length. They are the caller's readable memory, so a later
     * query captures them, and it never converts them. */
    wide.Length = wide.MaximumLength = sizeof(wwide);
    wide.Buffer = wwide;
    odd.Length = 3;
    odd.MaximumLength = 4;
    odd.Buffer = wwide;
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
    TEST_ASSERT_EQ((uint64_t)s35_query_one(dh, (uint64_t)&wide, 0, n2), (uint64_t)STATUS_SUCCESS,
                   "a later non-ASCII FileName is not converted");
    TEST_ASSERT((s35_is(n1, "a.txt") && s35_is(n2, "b.txt")) || (s35_is(n1, "b.txt") && s35_is(n2, "a.txt")),
                "two single-entry queries give the two .txt files");
    TEST_ASSERT_EQ((uint64_t)s35_query_one(dh, 0, 0, n3), (uint64_t)STATUS_NO_MORE_FILES,
                   "and then no more files: c.doc is never listed");
    TEST_ASSERT_EQ((uint64_t)s35_query_one(dh, (uint64_t)&odd, 1, n3), (uint64_t)STATUS_SUCCESS,
                   "a restart with an odd-length FileName keeps the first expression");
    TEST_ASSERT(s35_is(n3, n1), "and starts again from the first .txt");
    NtClose(ht, dh);

    {
        /* vfs_readdir_entry: three entries, then the end; a refusal. */
        struct vfs_node *dn = vfs_open(S35_DIR, VFS_O_READ);
        struct vfs_node *file = vfs_open(S35_DIR "\\a.txt", VFS_O_READ);
        struct vfs_dirent e0;
        if (dn) {
            TEST_ASSERT_EQ(vfs_readdir_entry(dn, 0, &e0), VFS_DIR_ENTRY, "the first entry of the fixture");
            TEST_ASSERT_EQ(vfs_readdir_entry(dn, 2, &e0), VFS_DIR_ENTRY, "the third");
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

/* ---- Directory queries through two handles of one open --------------------
 * Duplicated handles share one file object and its directory position. Two
 * threads listing through their own handle and their own buffer must between
 * them see every entry exactly once: a position read and advanced outside the
 * per-object query lock would list one twice and skip another. */
#define S35_CONC_DIR   "C:\\Impossible\\test_s35_conc"
#define S35_CONC_FILES 6u

static HANDLE s35_conc_handle[2];
static char s35_conc_seen[2][S35_CONC_FILES + 2u][16];
static volatile uint32_t s35_conc_count[2];
static volatile uint32_t s35_conc_bad[2];

/* Held inside the query, after the position is read: the other thread gets
 * many turns here, so without the lock it would read the same position. */
static void s35_conc_pause(void)
{
    uint32_t k;

    for (k = 0; k < 8u; k++)
        yield();
}

static void s35_conc_worker(void *arg)
{
    uint32_t me = (uint32_t)(uintptr_t)arg;
    uint8_t buf[256];

    for (;;) {
        IO_STATUS_BLOCK iosb;
        const uint64_t w[SSDT_ARGC_MAX] = { (uint64_t)s35_conc_handle[me], 0, 0, 0, (uint64_t)&iosb,
                                            (uint64_t)buf, sizeof(buf), FileDirectoryInformation, 1, 0, 0 };
        NTSTATUS st = ssdt_dispatch_words(SSDT_NtQueryDirectoryFile, w);
        FILE_DIRECTORY_INFORMATION *di = (FILE_DIRECTORY_INFORMATION *)buf;
        uint32_t i, n;

        if (st == STATUS_NO_MORE_FILES || st == STATUS_NO_SUCH_FILE)
            return;
        if (st != STATUS_SUCCESS || s35_conc_count[me] >= S35_CONC_FILES + 2u) {
            s35_conc_bad[me]++;
            return;
        }
        n = di->FileNameLength / 2;
        for (i = 0; i < n && i < 15; i++)
            s35_conc_seen[me][s35_conc_count[me]][i] = (char)di->FileName[i];
        s35_conc_seen[me][s35_conc_count[me]][i] = '\0';
        s35_conc_count[me]++;
        yield();
    }
}

/* A delete-on-close open whose handle never reaches its caller deletes
 * nothing. A drive of the test's own: its root finds one file "F" and counts
 * the unlinks the VFS asks of it, so a deletion is seen whatever the system
 * drive's driver does. */
static struct vfs_node s43_root, s43_file;
static uint32_t s43_unlinks, s43_truncates, s43_rmdirs;
static int s43_truncate_fails;  /* the driver refuses every truncate */
static uint32_t s43_truncate_calls;
static int s43_read_only;       /* the driver's open refuses every changing open */
static struct vfs_node s43_dir;  /* "D", a directory */

static uint32_t s43_active_slots(void)
{
    uint32_t n = 0;

    for (uint32_t i = 0; i < VFS_MAX_HANDLES; i++)
        n += s43_file.open_handles[i].active;
    return n;
}

static uint32_t s43_open_calls;

static int s43_open(struct vfs_node *node, uint32_t flags)
{
    (void)node;
    s43_open_calls++;
    /* VFS_O_CREATE too: the driver must never be asked to create here */
    if (s43_read_only && (flags & (VFS_O_WRITE | VFS_O_APPEND | VFS_O_CREATE | VFS_O_TRUNC | VFS_O_DELETE |
                                   VFS_O_DELETE_ON_CLOSE)))
        return -VFS_OPEN_EROFS;
    return 0;
}
static uint32_t s43_share = 7;  /* the ShareAccess s43_create passes */
static int s43_hide_once;       /* the next lookup of "F" misses once */
static uint32_t s43_miss_mask;  /* lookup k of "F" (from 0) misses when bit k is set */
static uint32_t s43_lookup_n;
static struct vfs_node s43_new;  /* "N", once made */
static int s43_new_exists;

static int s43_truncate(struct vfs_node *node, uint64_t size)
{
    (void)node;
    (void)size;
    s43_truncate_calls++;
    if (s43_truncate_fails)
        return -1;
    s43_truncates++;
    return 0;
}

/* NtCreateFile on the test drive's file "F"; `deliver_fails` makes the copy
 * of its handle to the caller fail. */
static IO_STATUS_BLOCK s43_iosb;   /* the block of the last s43_create */

/* The driver's replace (a native overwrite's commit step): the truncate,
 * unless `s43_replace_denies` makes it refuse as a file that took hidden or
 * system since the open checked it. */
static int s43_replace_denies;
static uint32_t s43_replace_calls;

static int s43_replace(struct vfs_node *node, uint32_t attributes)
{
    (void)attributes;
    s43_replace_calls++;
    if (s43_replace_denies)
        return -VFS_OPEN_EACCES;
    return s43_truncate(node, 0);
}

static NTSTATUS s43_create(OBJECT_ATTRIBUTES *oa, uint32_t access, uint32_t disposition, uint32_t options,
                           int deliver_fails, HANDLE *out)
{
    IO_STATUS_BLOCK iosb;
    const uint64_t w[SSDT_ARGC_MAX] = { (uint64_t)out, access, (uint64_t)oa, (uint64_t)&iosb, 0, 0, s43_share,
                                        disposition, options };
    NTSTATUS st;

    memset(&iosb, 0, sizeof(iosb));
    iosb.Status = (NTSTATUS)0x5A5A5A5Au;     /* a sentinel the call must replace */
    iosb.Information = 0x5A5Au;
    nt_create_test_fail_delivery(deliver_fails);
    st = ssdt_dispatch_words(SSDT_NtCreateFile, w);
    nt_create_test_fail_delivery(0);
    s43_iosb = iosb;
    return st;
}

static uint32_t s43_walks_f;      /* lookups of "F" */

static struct vfs_node *s43_finddir(struct vfs_node *dir, const char *name)
{
    (void)dir;
    if (name[0] == 'F' && name[1] == '\0')
        s43_walks_f++;
    if (name[0] == 'D' && name[1] == '\0')
        return &s43_dir;
    if (name[0] == 'N' && name[1] == '\0')
        return s43_new_exists ? &s43_new : (struct vfs_node *)0;
    if (name[0] == 'F' && name[1] == '\0' && s43_miss_mask) {
        uint32_t k = s43_lookup_n++;

        if (k < 32 && (s43_miss_mask & (1u << k)))
            return (struct vfs_node *)0;
    }
    if (name[0] == 'F' && name[1] == '\0' && s43_hide_once) {
        s43_hide_once = 0;
        return (struct vfs_node *)0;
    }
    return (name[0] == 'F' && name[1] == '\0') ? &s43_file : (struct vfs_node *)0;
}

static uint32_t s43_creates;
static int s43_create_ok;        /* the create op makes "N" */
static int s43_create_ro;        /* the create op refuses as a read-only volume */

static int s43_create_op(struct vfs_node *dir, const char *name, uint8_t type)
{
    (void)dir;
    s43_creates++;
    if (s43_create_ro)
        return -VFS_OPEN_EROFS;
    if (!s43_create_ok || name[0] != 'N' || name[1] != '\0')
        return -1;
    s43_new_exists = 1;
    s43_new.type = type;            /* what the open asked to make */
    return 0;
}

static int s43_unlink_fails;

static int s43_unlink(struct vfs_node *dir, const char *name)
{
    (void)dir;
    (void)name;
    s43_unlinks++;
    return s43_unlink_fails ? -1 : 0;
}

static uint32_t s43_renames, s43_renames_open;

static int s43_rename(struct vfs_node *dir, const char *old_name, const char *new_name, uint32_t flags)
{
    (void)dir; (void)old_name; (void)new_name; (void)flags;
    s43_renames++;
    return 0;
}

static int s43_rename_open(struct vfs_node *node, const char *new_name, uint32_t flags)
{
    if (node == &s43_file && new_name[0] == 'G' && !new_name[1] && flags == 0)
        s43_renames_open++;
    return 0;
}

static int s43_rmdir(struct vfs_node *dir, const char *name)
{
    (void)dir;
    (void)name;
    s43_rmdirs++;
    return 0;
}

static void test_nt_create_failed_delivery_keeps_file(void)
{
    static struct vfs_ops ops, file_ops, dir_ops;
    static struct vfs_fs_driver drv;
    static char path[] = "?:\\F";
    static uint16_t path_w[VFS_MAX_NAME];
    static UNICODE_STRING name;
    OBJECT_ATTRIBUTES oa;
    HANDLE holder, kh = 0;
    struct vfs_node *raw;
    char letter = 0, c;
    uint32_t i, active;

    memset(&ops, 0, sizeof(ops));
    memset(&file_ops, 0, sizeof(file_ops));
    ops.finddir = s43_finddir;
    ops.unlink = s43_unlink;
    ops.rmdir = s43_rmdir;
    ops.create = s43_create_op;
    ops.rename = s43_rename;
    file_ops.truncate = s43_truncate;
    file_ops.replace = s43_replace;
    file_ops.open = s43_open;
    memset(&s43_dir, 0, sizeof(s43_dir));
    dir_ops = ops;
    dir_ops.open = s43_open;      /* the read-only policy reaches the directory */
    s43_dir.type = VFS_DIRECTORY;
    s43_dir.ops = &dir_ops;
    s43_dir.parent = &s43_root;
    s43_dir.name[0] = 'D';
    drv.name = "test-s43";
    drv.ops = &ops;
    drv.priv_data = (void *)0;
    memset(&s43_root, 0, sizeof(s43_root));
    memset(&s43_file, 0, sizeof(s43_file));
    s43_file.type = VFS_FILE;
    s43_file.ops = &file_ops;
    s43_file.parent = &s43_root;
    s43_file.name[0] = 'F';
    memset(&s43_new, 0, sizeof(s43_new));
    s43_new.type = VFS_FILE;
    s43_new.ops = &file_ops;
    s43_new.parent = &s43_root;
    s43_new.name[0] = 'N';
    s43_new_exists = 0;
    s43_create_ok = 0;
    s43_unlinks = 0;
    s43_truncates = 0;
    for (c = 'Z'; c > 'C' && !letter; c--)
        if (vfs_mount(c, &drv, &s43_root) == 0)
            letter = c;
    if (!letter) {
        TEST_SKIP("no free drive letter");
        return;
    }
    path[0] = letter;
    s48_wname(&name, path_w, path);
    holder = ob_create_file_handle(path, VFS_O_READ);
    TEST_ASSERT(holder != INVALID_HANDLE_VALUE, "the file opens");
    memset(&oa, 0, sizeof(oa));
    oa.Length = sizeof(oa);
    oa.ObjectName = &name;
    TEST_ASSERT_EQ((uint64_t)s43_create(&oa, GENERIC_READ | 0x00010000u, FILE_OPEN, FILE_DELETE_ON_CLOSE, 1, &kh),
                   (uint64_t)STATUS_ACCESS_VIOLATION, "a delete-on-close open whose handle cannot be delivered fails");
    TEST_ASSERT_EQ((uint64_t)s43_iosb.Status, (uint64_t)STATUS_ACCESS_VIOLATION,
                   "and its status block says so");
    TEST_ASSERT_EQ(s43_iosb.Information, 0u, "with no information");
    TEST_ASSERT_EQ(s43_file.delete_on_close, 0u, "and leaves the file not delete-pending");
    TEST_ASSERT_EQ((uint64_t)s43_create(&oa, GENERIC_WRITE, FILE_OVERWRITE, 0, 1, &kh),
                   (uint64_t)STATUS_ACCESS_VIOLATION, "an overwrite whose handle cannot be delivered fails");
    TEST_ASSERT_EQ(s43_truncates, 0u, "and truncates nothing");
    if (holder != INVALID_HANDLE_VALUE)
        NtClose(&task_current()->handle_table, holder);
    TEST_ASSERT_EQ(s43_unlinks, 0u, "and the file outlives its last handle");
    TEST_ASSERT_EQ(s43_file.ref_count, 0u, "every handle released the file");

    /* A delivered delete-on-close open makes the file delete-pending at once:
     * an ordinary open is refused, and the last close deletes it. */
    kh = 0;
    TEST_ASSERT_EQ((uint64_t)s43_create(&oa, GENERIC_READ | 0x00010000u, FILE_OPEN, FILE_DELETE_ON_CLOSE, 0, &kh),
                   (uint64_t)STATUS_SUCCESS, "a delete-on-close open succeeds");
    TEST_ASSERT_EQ(s43_file.delete_on_close, 1u, "and the file is delete-pending at once");
    TEST_ASSERT_NULL(vfs_open(path, VFS_O_READ), "so an ordinary open is refused");
    if (kh)
        NtClose(&task_current()->handle_table, kh);
    TEST_ASSERT_EQ(s43_unlinks, 1u, "and its close deletes the file");

    /* A native open that is made and then given up leaves a raw holder's
     * entry as it was: the holder's close frees every slot. */
    raw = vfs_open(path, VFS_O_READ);
    TEST_ASSERT_NOT_NULL(raw, "a raw reader opens");
    {
        FILE_OBJECT *fo;
        HANDLE wh = ob_file_open_uncommitted(path, VFS_O_WRITE, &fo, (int *)0, (int *)0);

        TEST_ASSERT(wh != INVALID_HANDLE_VALUE, "a native writer is made");
        if (wh != INVALID_HANDLE_VALUE) {
            (void)ObpFreeHandle(&task_current()->handle_table, wh);
            ObDereferenceObject(fo);
        }
    }
    if (raw)
        vfs_close(raw);
    active = 0;
    for (i = 0; i < VFS_MAX_HANDLES; i++)
        active += s43_file.open_handles[i].active;
    TEST_ASSERT_EQ(active, 0u, "and the raw reader's close leaves no slot behind");

    /* FILE_CREATE on a name that exists, while a writer's sharing refuses
     * readers: a collision, never an open of the existing file. */
    holder = ob_create_file_handle(path, VFS_O_WRITE | ((uint32_t)VFS_SHARE_WRITE << 8));
    TEST_ASSERT(holder != INVALID_HANDLE_VALUE, "a writer that shares only writing opens");
    kh = 0;
    TEST_ASSERT_EQ((uint64_t)s43_create(&oa, GENERIC_WRITE | DELETE, FILE_CREATE, FILE_DELETE_ON_CLOSE, 0, &kh),
                   (uint64_t)STATUS_OBJECT_NAME_COLLISION, "FILE_CREATE on the existing name collides");
    TEST_ASSERT_NULL(vfs_open(path, VFS_O_WRITE | VFS_O_CREATE | VFS_O_EXCL),
                     "and an exclusive create of it fails in the VFS too");
    TEST_ASSERT_EQ(s43_file.delete_on_close, 0u, "the existing file is not delete-pending");
    if (holder != INVALID_HANDLE_VALUE)
        NtClose(&task_current()->handle_table, holder);
    TEST_ASSERT_EQ(s43_unlinks, 1u, "and its last close deletes nothing");

    /* A raw close of an equal-access reader leaves a native reader's
     * restrictive slot alone: a writer is still refused. */
    holder = ob_create_file_handle(path, VFS_O_READ | ((uint32_t)VFS_SHARE_READ << 8));
    raw = vfs_open(path, VFS_O_READ);
    TEST_ASSERT(holder != INVALID_HANDLE_VALUE && raw, "a native and a raw reader open");
    if (raw)
        vfs_close(raw);
    raw = vfs_open(path, VFS_O_WRITE);
    TEST_ASSERT_NULL(raw, "a writer is refused while the native reader shares only reading");
    if (raw)
        vfs_close(raw);
    if (holder != INVALID_HANDLE_VALUE)
        NtClose(&task_current()->handle_table, holder);

    /* A rename through a handle goes to the driver as the open file, whose name may open
     * another; only a driver without that operation is asked by name. */
    holder = ob_create_file_handle(path, VFS_O_READ | VFS_O_WRITE | VFS_O_DELETE);
    for (i = 0; i < 2u; i++) {
        static FILE_RENAME_INFORMATION ri;
        IO_STATUS_BLOCK iosb;

        memset(&ri, 0, sizeof(ri));
        ri.FileNameLength = 2;
        ri.FileName[0] = 'G';
        s43_renames = s43_renames_open = 0;
        file_ops.rename_open = i == 0 ? s43_rename_open : (void *)0;
        TEST_ASSERT_EQ((uint64_t)ssdt_dispatch(SSDT_NtSetInformationFile, (uint64_t)holder, (uint64_t)&iosb,
                                               (uint64_t)&ri, sizeof(ri), FileRenameInformation, 0),
                       (uint64_t)STATUS_SUCCESS, "a rename through a handle");
        TEST_ASSERT_EQ(s43_renames_open, i == 0 ? 1u : 0u, "asks for the open file where it can");
        TEST_ASSERT_EQ(s43_renames, i == 0 ? 0u : 1u, "and by name only where it cannot");
    }
    if (holder != INVALID_HANDLE_VALUE)
        NtClose(&task_current()->handle_table, holder);

    /* Another handle's DeleteFile FALSE does not cancel a committed
     * delete-on-close open. */
    holder = ob_create_file_handle(path, VFS_O_READ | VFS_O_WRITE | VFS_O_DELETE);
    kh = 0;
    TEST_ASSERT_EQ((uint64_t)s43_create(&oa, GENERIC_READ | 0x00010000u, FILE_OPEN, FILE_DELETE_ON_CLOSE, 0, &kh),
                   (uint64_t)STATUS_SUCCESS, "a delete-on-close open succeeds beside a writer");
    {
        FILE_DISPOSITION_INFORMATION di;
        IO_STATUS_BLOCK iosb;

        memset(&di, 0, sizeof(di));
        di.DeleteFile = 0;
        TEST_ASSERT_EQ((uint64_t)ssdt_dispatch(SSDT_NtSetInformationFile, (uint64_t)holder, (uint64_t)&iosb,
                                               (uint64_t)&di, sizeof(di), FileDispositionInformation, 0),
                       (uint64_t)STATUS_SUCCESS, "the writer sets DeleteFile FALSE");
    }
    TEST_ASSERT_EQ(s43_file.delete_on_close, 1u, "and the file is still delete-pending");
    if (kh)
        NtClose(&task_current()->handle_table, kh);
    if (holder != INVALID_HANDLE_VALUE)
        NtClose(&task_current()->handle_table, holder);
    TEST_ASSERT_EQ(s43_unlinks, 2u, "so the last close deletes the file");

    /* A full handle table: the open is refused after the VFS open, and
     * nothing is truncated and no slot is left. */
    {
        HANDLE_TABLE *ht = &task_current()->handle_table;
        uint32_t limit = ht->handle_limit;

        NTSTATUS st;

        /* A held handle keeps the count above zero (a zero limit means none). */
        holder = ob_create_file_handle(path, VFS_O_READ | ((uint32_t)(VFS_SHARE_READ | VFS_SHARE_WRITE) << 8));
        s43_truncates = 0;
        ht->handle_limit = ht->count;
        kh = 0;
        st = s43_create(&oa, GENERIC_WRITE, FILE_OVERWRITE, 0, 0, &kh);
        ht->handle_limit = limit;
        TEST_ASSERT(st != STATUS_SUCCESS, "an overwrite with no handle to give fails");
        if (st == STATUS_SUCCESS && kh)
            NtClose(ht, kh);
        if (holder != INVALID_HANDLE_VALUE)
            NtClose(ht, holder);
        TEST_ASSERT_EQ(s43_truncates, 0u, "and truncates nothing");
        active = 0;
        for (i = 0; i < VFS_MAX_HANDLES; i++)
            active += s43_file.open_handles[i].active;
        TEST_ASSERT_EQ(active, 0u, "and leaves no slot behind");
    }
    /* An open that would fail creates nothing: truncating a new file needs
     * write access. */
    {
        char npath[] = "?:\\N";

        npath[0] = letter;
        s43_creates = 0;
        TEST_ASSERT_NULL(vfs_open(npath, VFS_O_READ | VFS_O_CREATE | VFS_O_TRUNC),
                         "a read-only create-and-truncate open fails");
        TEST_ASSERT_EQ(s43_creates, 0u, "and creates nothing");
    }

    /* The native ShareAccess is the open's reservation: a reader sharing
     * only reading refuses a writer, and one sharing nothing refuses a
     * second reader. */
    {
        HANDLE r1 = 0, r2 = 0;

        s43_share = FILE_SHARE_READ;
        TEST_ASSERT_EQ((uint64_t)s43_create(&oa, GENERIC_READ, FILE_OPEN, 0, 0, &r1), (uint64_t)STATUS_SUCCESS,
                       "a reader sharing only reading opens");
        s43_share = 7;
        TEST_ASSERT(s43_create(&oa, GENERIC_WRITE, FILE_OPEN, 0, 0, &r2) != STATUS_SUCCESS,
                    "and a writer is refused while it is open");
        TEST_ASSERT_EQ((uint64_t)s43_create(&oa, GENERIC_READ, FILE_OPEN, 0, 0, &r2), (uint64_t)STATUS_SUCCESS,
                       "while a second reader opens");
        if (r2)
            NtClose(&task_current()->handle_table, r2);
        if (r1)
            NtClose(&task_current()->handle_table, r1);
        r1 = r2 = 0;
        s43_share = 0;
        TEST_ASSERT_EQ((uint64_t)s43_create(&oa, GENERIC_READ, FILE_OPEN, 0, 0, &r1), (uint64_t)STATUS_SUCCESS,
                       "a reader sharing nothing opens");
        s43_share = 7;
        TEST_ASSERT(s43_create(&oa, GENERIC_READ, FILE_OPEN, 0, 0, &r2) != STATUS_SUCCESS,
                    "and a second reader is refused");
        if (r2)
            NtClose(&task_current()->handle_table, r2);
        if (r1)
            NtClose(&task_current()->handle_table, r1);
    }

    /* A reader that withholds FILE_SHARE_DELETE refuses an open that would
     * delete the file, so the file outlives both. */
    {
        HANDLE r1 = 0, d1 = 0;
        uint32_t before = s43_unlinks;

        s43_share = FILE_SHARE_READ;
        TEST_ASSERT_EQ((uint64_t)s43_create(&oa, GENERIC_READ, FILE_OPEN, 0, 0, &r1), (uint64_t)STATUS_SUCCESS,
                       "a reader withholding delete sharing opens");
        s43_share = 7;
        TEST_ASSERT(s43_create(&oa, GENERIC_READ | DELETE, FILE_OPEN, FILE_DELETE_ON_CLOSE, 0, &d1) != STATUS_SUCCESS,
                    "and a delete-on-close open is refused");
        if (d1)
            NtClose(&task_current()->handle_table, d1);
        if (r1)
            NtClose(&task_current()->handle_table, r1);
        TEST_ASSERT_EQ(s43_unlinks, before, "so the file is not deleted");
    }

    /* A DELETE-only open reserves deleting alone, so it opens beside a
     * handle that shares only deleting. GENERIC_ALL reads, writes and
     * deletes: its overwrite truncates, and a reader that will not share
     * writing is refused beside it. */
    {
        HANDLE d1 = 0, d2 = 0, ga = 0, r1 = 0;

        s43_share = FILE_SHARE_DELETE;
        TEST_ASSERT_EQ((uint64_t)s43_create(&oa, DELETE, FILE_OPEN, 0, 0, &d1), (uint64_t)STATUS_SUCCESS,
                       "a DELETE-only open sharing only deleting opens");
        TEST_ASSERT_EQ((uint64_t)s43_create(&oa, DELETE, FILE_OPEN, 0, 0, &d2), (uint64_t)STATUS_SUCCESS,
                       "and a second DELETE-only open opens beside it");
        if (d2)
            NtClose(&task_current()->handle_table, d2);
        if (d1)
            NtClose(&task_current()->handle_table, d1);
        s43_truncates = 0;
        s43_share = FILE_SHARE_READ;
        TEST_ASSERT_EQ((uint64_t)s43_create(&oa, GENERIC_ALL, FILE_OVERWRITE, 0, 0, &ga), (uint64_t)STATUS_SUCCESS,
                       "a GENERIC_ALL overwrite opens");
        TEST_ASSERT_EQ(s43_truncates, 1u, "and truncates the file");
        TEST_ASSERT(s43_create(&oa, GENERIC_READ, FILE_OPEN, 0, 0, &r1) != STATUS_SUCCESS,
                    "a reader that will not share writing is refused beside it");
        s43_share = 7;
        if (r1)
            NtClose(&task_current()->handle_table, r1);
        if (ga)
            NtClose(&task_current()->handle_table, ga);
    }

    /* A writer without the DELETE right cannot mark the file for deletion,
     * so a reader that shares writing but not deleting keeps it. An
     * append-only open neither truncates nor writes. Deleting needs the
     * create-path category of pledge and unveil. */
    {
        HANDLE r1 = 0, w1 = 0, a1 = 0;
        uint32_t before = s43_unlinks;
        FILE_DISPOSITION_INFORMATION di;
        IO_STATUS_BLOCK iosb;

        s43_share = FILE_SHARE_READ | FILE_SHARE_WRITE;
        TEST_ASSERT_EQ((uint64_t)s43_create(&oa, GENERIC_READ, FILE_OPEN, 0, 0, &r1), (uint64_t)STATUS_SUCCESS,
                       "a reader sharing writing but not deleting opens");
        s43_share = 7;
        TEST_ASSERT_EQ((uint64_t)s43_create(&oa, FILE_WRITE_DATA, FILE_OPEN, 0, 0, &w1), (uint64_t)STATUS_SUCCESS,
                       "a write-data writer opens beside it");
        memset(&di, 0, sizeof(di));
        di.DeleteFile = 1;
        TEST_ASSERT_EQ((uint64_t)ssdt_dispatch(SSDT_NtSetInformationFile, (uint64_t)w1, (uint64_t)&iosb,
                                               (uint64_t)&di, sizeof(di), FileDispositionInformation, 0),
                       (uint64_t)STATUS_ACCESS_DENIED, "and cannot mark the file for deletion");
        if (w1)
            NtClose(&task_current()->handle_table, w1);
        if (r1)
            NtClose(&task_current()->handle_table, r1);
        TEST_ASSERT_EQ(s43_unlinks, before, "so the file is not deleted");
        s43_truncates = 0;
        TEST_ASSERT(s43_create(&oa, FILE_APPEND_DATA, FILE_OVERWRITE, 0, 0, &a1) != STATUS_SUCCESS,
                    "an append-only overwrite is refused");
        if (a1)
            NtClose(&task_current()->handle_table, a1);
        TEST_ASSERT_EQ(s43_truncates, 0u, "and truncates nothing");
        /* Appending shares as writing, never as reading: it opens beside a
         * writer that shares only writing, in either order, and a reader
         * that will not share writing is refused beside it. */
        {
            HANDLE w = 0, ap = 0, rr = 0;

            s43_share = FILE_SHARE_WRITE;
            TEST_ASSERT_EQ((uint64_t)s43_create(&oa, FILE_WRITE_DATA, FILE_OPEN, 0, 0, &w),
                           (uint64_t)STATUS_SUCCESS, "a writer sharing only writing opens");
            TEST_ASSERT_EQ((uint64_t)s43_create(&oa, FILE_APPEND_DATA, FILE_OPEN, 0, 0, &ap),
                           (uint64_t)STATUS_SUCCESS, "and an appender sharing only writing opens beside it");
            if (w)
                NtClose(&task_current()->handle_table, w);
            w = 0;
            TEST_ASSERT_EQ((uint64_t)s43_create(&oa, FILE_WRITE_DATA, FILE_OPEN, 0, 0, &w),
                           (uint64_t)STATUS_SUCCESS, "and a writer opens beside the appender");
            if (w)
                NtClose(&task_current()->handle_table, w);
            s43_share = FILE_SHARE_READ;
            TEST_ASSERT(s43_create(&oa, GENERIC_READ, FILE_OPEN, 0, 0, &rr) != STATUS_SUCCESS,
                        "and with the appender alone, a reader that will not share writing is refused");
            s43_share = 7;
            if (rr)
                NtClose(&task_current()->handle_table, rr);
            if (ap)
                NtClose(&task_current()->handle_table, ap);
        }
        {
            /* A DELETE-only native open, through the flags and the gate
             * NtCreateFile uses: a stdio-only pledge refuses it, an unveil
             * without create refuses it, and an unveil with create opens. */
            static struct task gt;
            spinlock_t init = SPINLOCK_INIT;
            uint32_t df = nt_file_disposition_to_vfs(FILE_OPEN, DELETE, 0);

            memset(&gt, 0, sizeof(gt));
            gt.unveil_lock = init;
            TEST_ASSERT((df & VFS_O_DELETE) != 0, "a DELETE-only open carries the delete flag");
            TEST_ASSERT((pledge_file_categories(df) & PLEDGE_CPATH) != 0, "which needs cpath");
            gt.pledge_mask = PLEDGE_PLEDGED | PLEDGE_STDIO;
            TEST_ASSERT_EQ((uint64_t)nt_file_open_gate(&gt, "C:\\P\\F", df), (uint64_t)STATUS_PLEDGE_VIOLATION,
                           "a stdio-only pledge refuses it");
            if (thread_current())   /* the violation marks this thread for the SSDT tail */
                thread_current()->pledge_pending = 0;
            gt.pledge_mask = 0;
            gt.pledge_mask = PLEDGE_PLEDGED | PLEDGE_STDIO | PLEDGE_RPATH | PLEDGE_WPATH;
            TEST_ASSERT_EQ((uint64_t)nt_file_open_gate(&gt, "C:\\P\\F", df), (uint64_t)STATUS_PLEDGE_VIOLATION,
                           "so does a pledge of every path category but cpath");
            if (thread_current())
                thread_current()->pledge_pending = 0;
            gt.pledge_mask = 0;
            TEST_ASSERT_EQ((uint64_t)unveil_add(&gt, "C:\\P", UNVEIL_R | UNVEIL_W), (uint64_t)STATUS_SUCCESS,
                           "the read-write unveil is installed");
            TEST_ASSERT_EQ((uint64_t)nt_file_open_gate(&gt, "C:\\P\\F", df), (uint64_t)STATUS_ACCESS_DENIED,
                           "an unveil without create refuses it");
            pledge_unveil_teardown(&gt);
            memset(&gt, 0, sizeof(gt));
            gt.unveil_lock = init;
            gt.pledge_mask = PLEDGE_PLEDGED | PLEDGE_STDIO | PLEDGE_RPATH | PLEDGE_WPATH | PLEDGE_CPATH;
            TEST_ASSERT_EQ((uint64_t)unveil_add(&gt, "C:\\P", UNVEIL_R | UNVEIL_W | UNVEIL_C),
                           (uint64_t)STATUS_SUCCESS, "the create unveil is installed");
            TEST_ASSERT_EQ((uint64_t)nt_file_open_gate(&gt, "C:\\P\\F", df), (uint64_t)STATUS_SUCCESS,
                           "and a task allowed to delete there passes");
            pledge_unveil_teardown(&gt);
        }
    }

    /* A FILE_CREATE that makes its file and then has no handle to give
     * reports the shortage, not a collision. */
    {
        static char npath[] = "?:\\N";
        static uint16_t npath_w[VFS_MAX_NAME];
        static UNICODE_STRING nname;
        OBJECT_ATTRIBUTES noa;
        HANDLE_TABLE *ht = &task_current()->handle_table;
        uint32_t limit = ht->handle_limit;
        HANDLE hold, nh = 0;
        NTSTATUS st;

        npath[0] = letter;
        s48_wname(&nname, npath_w, npath);
        memset(&noa, 0, sizeof(noa));
        noa.Length = sizeof(noa);
        noa.ObjectName = &nname;
        hold = ob_create_file_handle(path, VFS_O_READ);
        s43_create_ok = 1;
        ht->handle_limit = ht->count;
        st = s43_create(&noa, GENERIC_WRITE, FILE_CREATE, 0, 0, &nh);
        ht->handle_limit = limit;
        s43_create_ok = 0;
        TEST_ASSERT_EQ((uint64_t)st, (uint64_t)STATUS_INSUFFICIENT_RESOURCES,
                       "a FILE_CREATE with no handle to give reports the shortage");
        if (st == STATUS_SUCCESS && nh)
            NtClose(ht, nh);
        if (hold != INVALID_HANDLE_VALUE)
            NtClose(ht, hold);
        s43_new_exists = 0;
    }

    /* A FILE_CREATE that loses to another creator after its lookup (the
     * driver's create fails, the name is there now) reports the collision. */
    s43_hide_once = 1;
    kh = 0;
    TEST_ASSERT_EQ((uint64_t)s43_create(&oa, GENERIC_WRITE, FILE_CREATE, 0, 0, &kh),
                   (uint64_t)STATUS_OBJECT_NAME_COLLISION, "a FILE_CREATE that loses the race collides");
    s43_hide_once = 0;
    if (kh)
        NtClose(&task_current()->handle_table, kh);

    /* A FILE_OPEN_IF that loses the same race opens the winner's file. */
    s43_hide_once = 1;
    kh = 0;
    TEST_ASSERT_EQ((uint64_t)s43_create(&oa, GENERIC_READ, FILE_OPEN_IF, 0, 0, &kh), (uint64_t)STATUS_SUCCESS,
                   "a FILE_OPEN_IF that loses the race opens the file");
    TEST_ASSERT_EQ(s43_iosb.Information, (uint64_t)FILE_OPENED, "as FILE_OPENED");
    s43_hide_once = 0;
    if (kh)
        NtClose(&task_current()->handle_table, kh);

    /* The VFS says why an open was refused, so a FILE_CREATE whose winner
     * is gone again by the time the error is reported still collides (the
     * walk misses, the look after the failed create finds the name, any
     * later lookup misses). */
    s43_lookup_n = 0;
    s43_miss_mask = ~2u;
    kh = 0;
    TEST_ASSERT_EQ((uint64_t)s43_create(&oa, GENERIC_WRITE, FILE_CREATE, 0, 0, &kh),
                   (uint64_t)STATUS_OBJECT_NAME_COLLISION, "a FILE_CREATE whose winner is gone again collides");
    s43_miss_mask = 0;
    if (kh)
        NtClose(&task_current()->handle_table, kh);
    /* A file the open's one lookup misses is not found. */
    s43_lookup_n = 0;
    s43_miss_mask = 1u;
    kh = 0;
    TEST_ASSERT_EQ((uint64_t)s43_create(&oa, GENERIC_READ, FILE_OPEN, 0, 0, &kh),
                   (uint64_t)STATUS_OBJECT_NAME_NOT_FOUND, "a file the open does not find is not found");
    s43_miss_mask = 0;
    TEST_ASSERT_EQ(s43_lookup_n, 1u, "after one lookup");
    TEST_ASSERT_EQ(s43_iosb.Information, (uint64_t)FILE_DOES_NOT_EXIST, "with FILE_DOES_NOT_EXIST");
    if (kh)
        NtClose(&task_current()->handle_table, kh);
    {
        HANDLE x1 = 0, x2 = 0, dc = 0;

        s43_share = 0;
        TEST_ASSERT_EQ((uint64_t)s43_create(&oa, GENERIC_READ, FILE_OPEN, 0, 0, &x1), (uint64_t)STATUS_SUCCESS,
                       "an exclusive reader opens");
        s43_share = 7;
        TEST_ASSERT_EQ((uint64_t)s43_create(&oa, GENERIC_READ, FILE_OPEN, 0, 0, &x2),
                       (uint64_t)STATUS_SHARING_VIOLATION, "and a second open is a sharing violation");
        if (x2)
            NtClose(&task_current()->handle_table, x2);
        if (x1)
            NtClose(&task_current()->handle_table, x1);
        x1 = x2 = 0;
        TEST_ASSERT_EQ((uint64_t)s43_create(&oa, GENERIC_READ | DELETE, FILE_OPEN, FILE_DELETE_ON_CLOSE, 0, &dc),
                       (uint64_t)STATUS_SUCCESS, "a delete-on-close open makes the file delete-pending");
        TEST_ASSERT_EQ((uint64_t)s43_create(&oa, GENERIC_READ, FILE_OPEN, 0, 0, &x1),
                       (uint64_t)STATUS_DELETE_PENDING, "and an ordinary open of it is delete-pending");
        if (x1)
            NtClose(&task_current()->handle_table, x1);
        x1 = 0;
        TEST_ASSERT_EQ((uint64_t)s43_create(&oa, GENERIC_READ | DELETE, FILE_OPEN, FILE_DELETE_ON_CLOSE, 0, &x1),
                       (uint64_t)STATUS_DELETE_PENDING, "so is a second delete-on-close open, however it shares");
        if (x1)
            NtClose(&task_current()->handle_table, x1);
        if (dc)
            NtClose(&task_current()->handle_table, dc);
    }

    /* An open with no file object to give, and an overwrite whose truncate
     * the driver refuses, each fail and leave the file as it was: no handle,
     * no truncate, no pending delete, and no share slot kept. */
    {
        HANDLE x1 = 0, ex = 0;

        ob_file_test_fail_alloc(1);
        TEST_ASSERT_EQ((uint64_t)s43_create(&oa, GENERIC_READ | DELETE, FILE_OPEN, FILE_DELETE_ON_CLOSE, 0, &x1),
                       (uint64_t)STATUS_INSUFFICIENT_RESOURCES, "an open with no file object fails");
        ob_file_test_fail_alloc(0);
        TEST_ASSERT_EQ(x1, (HANDLE)0, "and gives no handle");
        TEST_ASSERT_EQ((uint64_t)s43_iosb.Status, (uint64_t)STATUS_INSUFFICIENT_RESOURCES, "as its status block says");
        TEST_ASSERT(!s43_file.delete_on_close && !s43_file.delete_disposition, "and nothing is delete-pending");
        TEST_ASSERT_EQ(s43_file.ref_count, 0u, "and the file is not held");
        TEST_ASSERT_EQ(s43_active_slots(), 0u, "nor any share slot kept");
        if (x1)
            NtClose(&task_current()->handle_table, x1);
        x1 = 0;
        s43_truncates = 0;
        s43_truncate_calls = 0;
        s43_truncate_fails = 1;
        TEST_ASSERT_EQ((uint64_t)s43_create(&oa, GENERIC_WRITE, FILE_OVERWRITE, 0, 0, &x1),
                       (uint64_t)STATUS_UNSUCCESSFUL, "an overwrite the driver cannot truncate fails");
        s43_truncate_fails = 0;
        TEST_ASSERT_EQ(s43_truncate_calls, 1u, "at its one truncate");
        TEST_ASSERT_EQ((uint64_t)s43_iosb.Status, (uint64_t)STATUS_UNSUCCESSFUL, "as its status block says");
        TEST_ASSERT_EQ(x1, (HANDLE)0, "with no handle given");
        TEST_ASSERT_EQ(s43_truncates, 0u, "and nothing truncated");
        TEST_ASSERT_EQ(s43_file.ref_count, 0u, "and the file is not held");
        TEST_ASSERT_EQ(s43_active_slots(), 0u, "nor any share slot kept");
        if (x1)
            NtClose(&task_current()->handle_table, x1);
        /* A replace the driver refuses at commit (the file took hidden or
         * system after the open checked it) is STATUS_ACCESS_DENIED: the
         * handle already delivered is closed and cleared, nothing is cut, and
         * no share is left, so an exclusive open follows. */
        x1 = 0;
        s43_truncates = 0;
        s43_replace_calls = 0;
        s43_replace_denies = 1;
        TEST_ASSERT_EQ((uint64_t)s43_create(&oa, GENERIC_WRITE, FILE_OVERWRITE, 0, 0, &x1),
                       (uint64_t)STATUS_ACCESS_DENIED, "an overwrite the driver refuses at commit is access denied");
        s43_replace_denies = 0;
        TEST_ASSERT_EQ(s43_replace_calls, 1u, "at its one replace");
        TEST_ASSERT_EQ((uint64_t)s43_iosb.Status, (uint64_t)STATUS_ACCESS_DENIED, "as its status block says");
        TEST_ASSERT_EQ(x1, (HANDLE)0, "with the delivered handle cleared");
        TEST_ASSERT_EQ(s43_truncates, 0u, "and nothing truncated");
        TEST_ASSERT_EQ(s43_file.ref_count, 0u, "and the file is not held");
        TEST_ASSERT_EQ(s43_active_slots(), 0u, "nor any share slot kept");
        if (x1)
            NtClose(&task_current()->handle_table, x1);
        x1 = 0;
        s43_share = 0;
        TEST_ASSERT_EQ((uint64_t)s43_create(&oa, GENERIC_READ, FILE_OPEN, 0, 0, &x1), (uint64_t)STATUS_SUCCESS,
                       "so an open that shares nothing opens");
        s43_share = 7;
        if (x1)
            NtClose(&task_current()->handle_table, x1);
        /* A read-only volume refuses a changing open as write-protected,
         * keeping nothing; a read-only open still opens. */
        x1 = 0;
        s43_read_only = 1;
        TEST_ASSERT_EQ((uint64_t)s43_create(&oa, GENERIC_WRITE, FILE_OPEN, 0, 0, &x1),
                       (uint64_t)STATUS_MEDIA_WRITE_PROTECTED, "a write open of a read-only volume is write-protected");
        TEST_ASSERT_EQ((uint64_t)s43_iosb.Status, (uint64_t)STATUS_MEDIA_WRITE_PROTECTED, "as its status block says");
        TEST_ASSERT_EQ(s43_active_slots(), 0u, "and keeps no share slot");
        if (x1)
            NtClose(&task_current()->handle_table, x1);
        x1 = 0;
        TEST_ASSERT_EQ((uint64_t)s43_create(&oa, GENERIC_READ, FILE_OPEN, 0, 0, &x1), (uint64_t)STATUS_SUCCESS,
                       "while a read open of it opens");
        if (x1)
            NtClose(&task_current()->handle_table, x1);
        x1 = 0;
        TEST_ASSERT_EQ((uint64_t)s43_create(&oa, GENERIC_READ, FILE_OPEN_IF, 0, 0, &x1), (uint64_t)STATUS_SUCCESS,
                       "and so does FILE_OPEN_IF of the existing file");
        TEST_ASSERT_EQ(s43_iosb.Information, (uint64_t)FILE_OPENED, "as FILE_OPENED");
        s43_read_only = 0;
        if (x1)
            NtClose(&task_current()->handle_table, x1);
        /* A create the driver refuses as read-only is write-protected too. */
        {
            static char rpath[] = "?:\\N";
            static uint16_t rpath_w[VFS_MAX_NAME];
            static UNICODE_STRING rname;
            OBJECT_ATTRIBUTES roa = oa;

            rpath[0] = letter;
            s48_wname(&rname, rpath_w, rpath);
            roa.ObjectName = &rname;
            s43_new_exists = 0;
            x1 = 0;
            s43_create_ro = 1;
            TEST_ASSERT_EQ((uint64_t)s43_create(&roa, GENERIC_WRITE, FILE_CREATE, 0, 0, &x1),
                           (uint64_t)STATUS_MEDIA_WRITE_PROTECTED, "a create on a read-only volume is write-protected");
            s43_create_ro = 0;
            TEST_ASSERT_EQ((uint64_t)s43_iosb.Status, (uint64_t)STATUS_MEDIA_WRITE_PROTECTED,
                           "as its status block says");
        }
        if (x1)
            NtClose(&task_current()->handle_table, x1);
        s43_share = 0;
        TEST_ASSERT_EQ((uint64_t)s43_create(&oa, GENERIC_READ | GENERIC_WRITE | DELETE, FILE_OPEN, 0, 0, &ex),
                       (uint64_t)STATUS_SUCCESS, "and neither failed open kept a share slot");
        s43_share = 7;
        if (ex)
            NtClose(&task_current()->handle_table, ex);
    }

    /* Delete-on-close is a delete: without DELETE the parameters are
     * refused and the file is untouched. */
    kh = 0;
    TEST_ASSERT_EQ((uint64_t)s43_create(&oa, GENERIC_READ | GENERIC_WRITE, FILE_OPEN, FILE_DELETE_ON_CLOSE, 0, &kh),
                   (uint64_t)STATUS_INVALID_PARAMETER, "delete-on-close without DELETE is refused");
    TEST_ASSERT_EQ(kh, (HANDLE)0, "with no handle");
    TEST_ASSERT(!s43_file.delete_on_close && s43_file.ref_count == 0, "and the file is neither pending nor held");
    if (kh)
        NtClose(&task_current()->handle_table, kh);

    /* A supersede replaces the file as a delete: it needs no write access,
     * and a reader that does not share delete refuses it, the bytes kept. */
    {
        HANDLE rd = 0, sx = 0;

        s43_share = VFS_SHARE_READ | VFS_SHARE_WRITE;
        TEST_ASSERT_EQ((uint64_t)s43_create(&oa, GENERIC_READ, FILE_OPEN, 0, 0, &rd), (uint64_t)STATUS_SUCCESS,
                       "a reader that shares reading and writing, not deleting, opens");
        s43_share = 7;
        s43_truncate_calls = 0;
        TEST_ASSERT_EQ((uint64_t)s43_create(&oa, GENERIC_WRITE, FILE_SUPERSEDE, 0, 0, &sx),
                       (uint64_t)STATUS_SHARING_VIOLATION, "a supersede of it is a sharing violation");
        TEST_ASSERT_EQ(s43_truncate_calls, 0u, "and the file is not truncated");
        if (sx)
            NtClose(&task_current()->handle_table, sx);
        if (rd)
            NtClose(&task_current()->handle_table, rd);
        sx = 0;
        TEST_ASSERT_EQ((uint64_t)s43_create(&oa, GENERIC_READ, FILE_SUPERSEDE, 0, 0, &sx), (uint64_t)STATUS_SUCCESS,
                       "with no other open, a supersede needs no write access");
        TEST_ASSERT_EQ(s43_truncate_calls, 1u, "and replaces the file");
        TEST_ASSERT_EQ(s43_iosb.Information, (uint64_t)FILE_SUPERSEDED, "as FILE_SUPERSEDED");
        rd = 0;
        s43_share = VFS_SHARE_READ;
        TEST_ASSERT_EQ((uint64_t)s43_create(&oa, GENERIC_READ, FILE_OPEN, 0, 0, &rd), (uint64_t)STATUS_SUCCESS,
                       "the superseding reader holds no delete: a reader not sharing delete opens beside it");
        s43_share = 7;
        if (rd)
            NtClose(&task_current()->handle_table, rd);
        if (sx)
            NtClose(&task_current()->handle_table, sx);
        sx = rd = 0;
        TEST_ASSERT_EQ((uint64_t)s43_create(&oa, GENERIC_READ | DELETE, FILE_SUPERSEDE, 0, 0, &sx),
                       (uint64_t)STATUS_SUCCESS, "a supersede that asks for DELETE replaces the file");
        s43_share = VFS_SHARE_READ;
        TEST_ASSERT_EQ((uint64_t)s43_create(&oa, GENERIC_READ, FILE_OPEN, 0, 0, &rd),
                       (uint64_t)STATUS_SHARING_VIOLATION, "and keeps it: a reader not sharing delete is refused");
        s43_share = 7;
        if (rd)
            NtClose(&task_current()->handle_table, rd);
        if (sx)
            NtClose(&task_current()->handle_table, sx);
    }

    /* An open walks its path once: no lookup before the open. A replace of
     * a name the open creates has nothing to truncate. */
    {
        static char cpath[] = "?:\\N";
        static uint16_t cpath_w[VFS_MAX_NAME];
        static UNICODE_STRING cname;
        OBJECT_ATTRIBUTES coa = oa;
        static const uint32_t make[] = { FILE_SUPERSEDE, FILE_OVERWRITE_IF };
        HANDLE ch = 0;

        s43_walks_f = 0;
        TEST_ASSERT_EQ((uint64_t)s43_create(&oa, GENERIC_READ, FILE_OPEN, 0, 0, &ch), (uint64_t)STATUS_SUCCESS,
                       "an existing file opens");
        TEST_ASSERT_EQ(s43_walks_f, 1u, "with one lookup of its name");
        if (ch)
            NtClose(&task_current()->handle_table, ch);
        cpath[0] = letter;
        s48_wname(&cname, cpath_w, cpath);
        coa.ObjectName = &cname;
        for (i = 0; i < 2; i++) {
            ch = 0;
            s43_new_exists = 0;
            s43_create_ok = 1;
            s43_truncate_calls = 0;
            TEST_ASSERT_EQ((uint64_t)s43_create(&coa, GENERIC_WRITE, make[i], 0, 0, &ch), (uint64_t)STATUS_SUCCESS,
                           "a supersede or overwrite-if of a missing name creates it");
            s43_create_ok = 0;
            TEST_ASSERT_EQ(s43_iosb.Information, (uint64_t)FILE_CREATED, "as FILE_CREATED");
            TEST_ASSERT_EQ(s43_truncate_calls, 0u, "and truncates nothing it just made");
            if (ch)
                NtClose(&task_current()->handle_table, ch);
        }
        s43_new_exists = 0;
    }

    /* A directory is never overwritten or superseded: each such open of one
     * collides and keeps no hold on it; opening it still opens. */
    {
        static char dpath[] = "?:\\D";
        static uint16_t dpath_w[VFS_MAX_NAME];
        static UNICODE_STRING dname;
        OBJECT_ATTRIBUTES doa;
        static const uint32_t dispositions[] = { FILE_OVERWRITE, FILE_OVERWRITE_IF, FILE_SUPERSEDE };
        HANDLE dh;

        dpath[0] = letter;
        s48_wname(&dname, dpath_w, dpath);
        doa = oa;
        doa.ObjectName = &dname;
        s43_open_calls = 0;
        for (i = 0; i < 6; i++) {
            dh = 0;
            s43_read_only = i >= 3;   /* on a read-only volume too: a collision first */
            TEST_ASSERT_EQ((uint64_t)s43_create(&doa, GENERIC_WRITE, dispositions[i % 3], 0, 0, &dh),
                           (uint64_t)STATUS_OBJECT_NAME_COLLISION, "a directory is not overwritten or superseded");
            s43_read_only = 0;
            TEST_ASSERT_EQ(s43_iosb.Information, (uint64_t)FILE_EXISTS, "as FILE_EXISTS");
            TEST_ASSERT_EQ(dh, (HANDLE)0, "and gives no handle");
            TEST_ASSERT_EQ(s43_dir.ref_count, 0u, "nor keeps the directory held");
            if (dh)
                NtClose(&task_current()->handle_table, dh);
        }
        TEST_ASSERT_EQ(s43_open_calls, 0u, "before the driver's open policy is asked");
        dh = 0;
        TEST_ASSERT_EQ((uint64_t)s43_create(&doa, GENERIC_READ, FILE_OPEN, 0, 0, &dh), (uint64_t)STATUS_SUCCESS,
                       "while opening the directory opens");
        TEST_ASSERT_EQ(s43_open_calls, 1u, "through the driver's open");
        if (dh)
            NtClose(&task_current()->handle_table, dh);

        /* The object type asked for: a file is not a directory, a directory
         * is not a file, and a directory is only opened or created. */
        dh = 0;
        TEST_ASSERT_EQ((uint64_t)s43_create(&oa, GENERIC_READ, FILE_OPEN, FILE_DIRECTORY_FILE, 0, &dh),
                       (uint64_t)STATUS_NOT_A_DIRECTORY, "a directory open of a file is refused");
        TEST_ASSERT_EQ(dh, (HANDLE)0, "with no handle");
        TEST_ASSERT_EQ((uint64_t)s43_create(&doa, GENERIC_READ, FILE_OPEN, FILE_NON_DIRECTORY_FILE, 0, &dh),
                       (uint64_t)STATUS_FILE_IS_A_DIRECTORY, "a file open of a directory is refused");
        TEST_ASSERT_EQ(dh, (HANDLE)0, "with no handle");
        TEST_ASSERT_EQ(s43_dir.ref_count, 0u, "and holds nothing");
        TEST_ASSERT_EQ((uint64_t)s43_create(&doa, GENERIC_READ, FILE_OPEN, FILE_DIRECTORY_FILE, 0, &dh),
                       (uint64_t)STATUS_SUCCESS, "a directory open of a directory opens");
        if (dh)
            NtClose(&task_current()->handle_table, dh);
        dh = 0;
        TEST_ASSERT_EQ((uint64_t)s43_create(&oa, GENERIC_READ, FILE_OPEN, FILE_NON_DIRECTORY_FILE, 0, &dh),
                       (uint64_t)STATUS_SUCCESS, "a file open of a file opens");
        if (dh)
            NtClose(&task_current()->handle_table, dh);
        dh = 0;
        TEST_ASSERT_EQ((uint64_t)s43_create(&doa, GENERIC_READ, FILE_OPEN,
                                            FILE_DIRECTORY_FILE | FILE_NON_DIRECTORY_FILE, 0, &dh),
                       (uint64_t)STATUS_INVALID_PARAMETER, "both types at once are refused");
        TEST_ASSERT_EQ((uint64_t)s43_create(&doa, GENERIC_WRITE, FILE_OVERWRITE_IF, FILE_DIRECTORY_FILE, 0, &dh),
                       (uint64_t)STATUS_INVALID_PARAMETER, "and so is a directory overwrite");
        TEST_ASSERT_EQ(dh, (HANDLE)0, "with no handle");
        {
            /* NtOpenFile forwards its OpenOptions the same way. */
            IO_STATUS_BLOCK oiosb;
            static const struct { uint32_t opt; NTSTATUS st; } oc[] = {
                { FILE_DIRECTORY_FILE, STATUS_NOT_A_DIRECTORY },
                { FILE_NON_DIRECTORY_FILE, STATUS_FILE_IS_A_DIRECTORY },
                { FILE_DIRECTORY_FILE | FILE_NON_DIRECTORY_FILE, STATUS_INVALID_PARAMETER },
            };
            OBJECT_ATTRIBUTES *on[3] = { &oa, &doa, &doa };

            for (i = 0; i < 3; i++) {
                dh = 0;
                TEST_ASSERT_EQ((uint64_t)ssdt_dispatch(SSDT_NtOpenFile, (uint64_t)&dh, GENERIC_READ, (uint64_t)on[i],
                                                       (uint64_t)&oiosb, 7, oc[i].opt),
                               (uint64_t)oc[i].st, "NtOpenFile refuses the object type it was not asked for");
                TEST_ASSERT_EQ(dh, (HANDLE)0, "with no handle");
            }
            TEST_ASSERT(s43_file.ref_count == 0 && s43_dir.ref_count == 0, "and holds nothing");
            TEST_ASSERT_EQ((uint64_t)ssdt_dispatch(SSDT_NtOpenFile, (uint64_t)&dh, GENERIC_READ, (uint64_t)&doa,
                                                   (uint64_t)&oiosb, 7, FILE_DIRECTORY_FILE),
                           (uint64_t)STATUS_SUCCESS, "while NtOpenFile of the directory as one opens");
            if (dh)
                NtClose(&task_current()->handle_table, dh);
        }
        {
            /* Delete-on-close of a directory, through the native open and
             * its commit: the last close removes it with rmdir, not unlink. */
            uint32_t unl = s43_unlinks;

            s43_read_only = 0;
            s43_rmdirs = 0;
            dh = 0;
            TEST_ASSERT_EQ((uint64_t)s43_create(&doa, DELETE, FILE_OPEN, FILE_DIRECTORY_FILE | FILE_DELETE_ON_CLOSE,
                                                0, &dh),
                           (uint64_t)STATUS_SUCCESS, "a directory opens to be deleted on close");
            TEST_ASSERT_EQ(s43_rmdirs, 0u, "and stays while open");
            if (dh)
                NtClose(&task_current()->handle_table, dh);
            TEST_ASSERT_EQ(s43_rmdirs, 1u, "its last close removes it with rmdir");
            TEST_ASSERT_EQ(s43_unlinks, unl, "never with unlink");
        }
        {
            static char mpath[] = "?:\\N";
            static uint16_t mpath_w[VFS_MAX_NAME];
            static UNICODE_STRING mname;
            OBJECT_ATTRIBUTES moa = oa;

            mpath[0] = letter;
            s48_wname(&mname, mpath_w, mpath);
            moa.ObjectName = &mname;
            s43_new_exists = 0;
            s43_create_ok = 1;
            dh = 0;
            TEST_ASSERT_EQ((uint64_t)s43_create(&moa, GENERIC_READ, FILE_CREATE, FILE_DIRECTORY_FILE, 0, &dh),
                           (uint64_t)STATUS_SUCCESS, "a directory create makes a directory");
            s43_create_ok = 0;
            TEST_ASSERT_EQ(s43_new.type, (uint8_t)VFS_DIRECTORY, "of the directory type");
            TEST_ASSERT_EQ(s43_iosb.Information, (uint64_t)FILE_CREATED, "as FILE_CREATED");
            if (dh)
                NtClose(&task_current()->handle_table, dh);
            s43_new_exists = 0;
            s43_new.type = VFS_FILE;
        }
    }

    /* A delete the driver refuses at the last close is reported. */
    raw = vfs_open(path, VFS_O_READ | VFS_O_DELETE_ON_CLOSE);
    TEST_ASSERT_NOT_NULL(raw, "a delete-on-close open succeeds");
    s43_unlink_fails = 1;
    if (raw)
        TEST_ASSERT_EQ(vfs_close(raw), -1, "and a refused delete fails its close");
    s43_unlink_fails = 0;
    TEST_ASSERT_EQ(s43_file.delete_on_close, 0u, "the file stays, no longer delete-pending");
    (void)vfs_unmount(letter);
}

/* A batch the caller never received is not consumed: the cursor moved before
 * the copy to the caller, so a failed copy lost its entries for good. */
#define S35_DELIVER_DIR "C:\\Impossible\\test_s35_deliver"
static void test_nt_query_directory_failed_delivery(void)
{
    char n1[16], n2[16];
    HANDLE dh;
    int made_dir, made_a = 0, made_b = 0;

    /* Only what this run made is removed, so a failed setup leaves nothing. */
    made_dir = vfs_create(S35_DELIVER_DIR, VFS_DIRECTORY) == 0;
    if (made_dir)
        made_a = vfs_create(S35_DELIVER_DIR "\\a.txt", VFS_FILE) == 0;
    if (made_a)
        made_b = vfs_create(S35_DELIVER_DIR "\\b.txt", VFS_FILE) == 0;
    if (!made_b) {
        TEST_SKIP("could not build the directory fixture");
        goto out;
    }
    dh = ob_create_file_handle(S35_DELIVER_DIR, VFS_O_READ);
    if (dh == INVALID_HANDLE_VALUE) {
        TEST_SKIP("could not open the directory");
        goto out;
    }
    TEST_ASSERT_EQ((uint64_t)s35_query_one(dh, 0, 1, n1), (uint64_t)STATUS_SUCCESS, "the first entry is listed");
    nt_dir_query_test_fail_delivery();
    TEST_ASSERT_EQ((uint64_t)s35_query_one(dh, 0, 0, n2), (uint64_t)STATUS_ACCESS_VIOLATION,
                   "a query whose copy to the caller fails reports it");
    TEST_ASSERT_EQ((uint64_t)s35_query_one(dh, 0, 0, n2), (uint64_t)STATUS_SUCCESS, "the retry succeeds");
    TEST_ASSERT(!s35_is(n1, n2) && (s35_is(n2, "a.txt") || s35_is(n2, "b.txt")),
                "with the entry the failed copy did not deliver");
    NtClose(&task_current()->handle_table, dh);
out:
    /* Every removal is tried and checked: a fixture left behind would make
     * the next run skip. */
    if (made_a) {
        int rc = vfs_unlink(S35_DELIVER_DIR "\\a.txt");
        TEST_ASSERT_EQ(rc, 0, "a.txt is removed");
    }
    if (made_b) {
        int rc = vfs_unlink(S35_DELIVER_DIR "\\b.txt");
        TEST_ASSERT_EQ(rc, 0, "b.txt is removed");
    }
    if (made_dir) {
        int rc = vfs_unlink(S35_DELIVER_DIR);
        TEST_ASSERT_EQ(rc, 0, "the directory is removed");
    }
}

static void test_nt_query_directory_concurrent(void)
{
    HANDLE_TABLE *ht = &task_current()->handle_table;
    char path[64];
    uint32_t i, j, total, dupes = 0, missing = 0;
    int t0, t1;

    memset(s35_conc_seen, 0, sizeof(s35_conc_seen));
    s35_conc_count[0] = s35_conc_count[1] = 0;
    s35_conc_bad[0] = s35_conc_bad[1] = 0;
    s35_conc_handle[0] = s35_conc_handle[1] = INVALID_HANDLE_VALUE;
    if (vfs_create(S35_CONC_DIR, VFS_DIRECTORY) != 0) {
        TEST_SKIP("could not build the directory fixture");
        return;
    }
    for (i = 0; i < S35_CONC_FILES; i++) {
        memcpy(path, S35_CONC_DIR "\\f0.txt", sizeof(S35_CONC_DIR "\\f0.txt"));
        path[sizeof(S35_CONC_DIR "\\f") - 1u] = (char)('0' + i);
        (void)vfs_create(path, VFS_FILE);
    }
    s35_conc_handle[0] = ob_create_file_handle(S35_CONC_DIR, VFS_O_READ);
    if (s35_conc_handle[0] == INVALID_HANDLE_VALUE ||
        NtDuplicateObject(ht, s35_conc_handle[0], ht, &s35_conc_handle[1], 0, 0, DUPLICATE_SAME_ACCESS) != 0) {
        TEST_SKIP("could not open the directory twice");
        goto out;
    }
    nt_dir_query_test_pause(s35_conc_pause);
    t0 = kthread_create(s35_conc_worker, (void *)(uintptr_t)0, 0);
    t1 = kthread_create(s35_conc_worker, (void *)(uintptr_t)1, 0);
    TEST_ASSERT(t0 >= 0 && t1 >= 0, "two listing threads start");
    if (t0 >= 0)
        thread_join((uint32_t)t0);
    if (t1 >= 0)
        thread_join((uint32_t)t1);
    nt_dir_query_test_pause((void (*)(void))0);
    TEST_ASSERT_EQ(s35_conc_bad[0] + s35_conc_bad[1], 0u, "every query succeeds or ends the listing");
    total = s35_conc_count[0] + s35_conc_count[1];
    TEST_ASSERT_EQ(total, S35_CONC_FILES, "the two threads list every entry once between them");
    for (i = 0; i < S35_CONC_FILES; i++) {
        uint32_t hits = 0;
        char want[8] = "f0.txt";
        want[1] = (char)('0' + i);
        for (j = 0; j < s35_conc_count[0]; j++)
            hits += (uint32_t)s35_is(s35_conc_seen[0][j], want);
        for (j = 0; j < s35_conc_count[1]; j++)
            hits += (uint32_t)s35_is(s35_conc_seen[1][j], want);
        if (hits == 0)
            missing++;
        else if (hits > 1)
            dupes++;
    }
    TEST_ASSERT_EQ(dupes, 0u, "no entry is listed twice");
    TEST_ASSERT_EQ(missing, 0u, "and none is skipped");
out:
    if (s35_conc_handle[1] != INVALID_HANDLE_VALUE)
        NtClose(ht, s35_conc_handle[1]);
    if (s35_conc_handle[0] != INVALID_HANDLE_VALUE)
        NtClose(ht, s35_conc_handle[0]);
    for (i = 0; i < S35_CONC_FILES; i++) {
        memcpy(path, S35_CONC_DIR "\\f0.txt", sizeof(S35_CONC_DIR "\\f0.txt"));
        path[sizeof(S35_CONC_DIR "\\f") - 1u] = (char)('0' + i);
        vfs_unlink(path);
    }
    vfs_unlink(S35_CONC_DIR);
}

/* ---- One position for every handle of a file object ----------------------
 * Duplicated handles share their FILE_OBJECT and its position. Two threads
 * that write and then read through them, with no ByteOffset, each pause after
 * choosing the position: every record lands once, and is read once. */
#define S35_POS_FILE  "C:\\Impossible\\test_s35_pos.txt"
#define S35_POS_EACH  6u

static HANDLE s35_pos_handle[2];
static volatile uint32_t s35_pos_bad[2];
static uint8_t s35_pos_read[2][S35_POS_EACH * 2u][4];
static volatile uint32_t s35_pos_count[2];

static void s35_pos_writer(void *arg)
{
    uint32_t me = (uint32_t)(uintptr_t)arg;

    for (uint32_t i = 0; i < S35_POS_EACH; i++) {
        IO_STATUS_BLOCK iosb;
        uint8_t rec[4] = { 'w', (uint8_t)('0' + me), (uint8_t)('0' + i), '\n' };
        const uint64_t w[SSDT_ARGC_MAX] = { (uint64_t)s35_pos_handle[me], 0, 0, 0, (uint64_t)&iosb,
                                            (uint64_t)rec, sizeof(rec) };
        if (ssdt_dispatch_words(SSDT_NtWriteFile, w) != STATUS_SUCCESS || iosb.Information != 4)
            s35_pos_bad[me]++;
        yield();
    }
}

static void s35_pos_reader(void *arg)
{
    uint32_t me = (uint32_t)(uintptr_t)arg;

    for (;;) {
        IO_STATUS_BLOCK iosb;
        uint8_t rec[4];
        const uint64_t r[SSDT_ARGC_MAX] = { (uint64_t)s35_pos_handle[me], 0, 0, 0, (uint64_t)&iosb,
                                            (uint64_t)rec, sizeof(rec) };
        NTSTATUS st = ssdt_dispatch_words(SSDT_NtReadFile, r);

        if (st == STATUS_END_OF_FILE)
            return;
        if (st != STATUS_SUCCESS || iosb.Information != 4 || s35_pos_count[me] >= S35_POS_EACH * 2u) {
            s35_pos_bad[me]++;
            return;
        }
        memcpy(s35_pos_read[me][s35_pos_count[me]], rec, 4);
        s35_pos_count[me]++;
        yield();
    }
}

static void s35_pos_run(void (*fn)(void *))
{
    int t0 = kthread_create(fn, (void *)(uintptr_t)0, 0);
    int t1 = kthread_create(fn, (void *)(uintptr_t)1, 0);

    TEST_ASSERT(t0 >= 0 && t1 >= 0, "two threads start");
    if (t0 >= 0)
        thread_join((uint32_t)t0);
    if (t1 >= 0)
        thread_join((uint32_t)t1);
}

/* A directory of three files, A, B and C (100 bytes each), whose entry read
 * at one index or lookup of one name fails on demand. */
static struct vfs_node s35_fx_dir, s35_fx_kids[3];
static int s35_fx_bad_index = -1;
static char s35_fx_bad_name;
static int s35_fx_txt;                               /* names are "A.TXT" and so on */
static int s35_fx_long;                              /* names are "A" and s35_fx_tail */
static const char *s35_fx_tail = "-long-file-name.txt";

static uint32_t s35_fx_reads;

static int s35_fx_readdir(struct vfs_node *node, uint32_t index, struct vfs_dirent *out)
{
    (void)node;
    s35_fx_reads++;
    if ((int)index == s35_fx_bad_index)
        return VFS_DIR_ERROR;
    if (index >= 3)
        return VFS_DIR_END;
    memset(out, 0, sizeof(*out));
    out->name[0] = (char)('A' + index);
    if (s35_fx_txt)
        memcpy(out->name + 1, ".TXT", 5);
    else if (s35_fx_long)
        memcpy(out->name + 1, s35_fx_tail, strlen(s35_fx_tail) + 1u);
    out->type = VFS_FILE;
    return VFS_DIR_ENTRY;
}

static struct vfs_node *s35_fx_finddir(struct vfs_node *node, const char *name)
{
    (void)node;
    if (name[0] == s35_fx_bad_name || name[0] < 'A' || name[0] > 'C' ||
        (s35_fx_txt ? strcmp(name + 1, ".TXT") != 0
                    : s35_fx_long ? strcmp(name + 1, s35_fx_tail) != 0 : name[1] != 0))
        return (struct vfs_node *)0;
    return &s35_fx_kids[name[0] - 'A'];
}

static struct vfs_ops s35_fx_ops = { .finddir = s35_fx_finddir, .readdir_entry = s35_fx_readdir };
static struct vfs_ops s35_fx_alias_ops = { .finddir = s35_fx_finddir, .readdir_entry = s35_fx_readdir,
                                           .short_names = 1u };

/* The names a FileDirectoryInformation buffer holds, as one letter each. */
static uint32_t s35_fx_names(const uint8_t *buf, uint64_t info, char *out, uint64_t *sizes)
{
    uint32_t n = 0, off = 0, next;

    if (!info)
        return 0;
    do {
        out[n] = (char)*(const uint16_t *)(buf + off + 64);
        sizes[n++] = *(const uint64_t *)(buf + off + 40);
        next = *(const uint32_t *)(buf + off);
        off += next;
    } while (next && n < 3);
    return n;
}

/* A read failure in a directory listing is never made into a record: a failed
 * entry read or a failed lookup of an entry's metadata stops the batch before
 * that entry, the entries before it are returned, and the next call reports
 * the failure while it lasts and lists the entry once it clears. */
static void test_nt_dir_read_failures(void)
{
    FILE_OBJECT fo;
    static uint8_t buf[512];
    uint64_t info, sizes[3];
    char names[4];
    uint32_t i, n;
    int pass;

    memset(&s35_fx_dir, 0, sizeof(s35_fx_dir));
    s35_fx_dir.type = VFS_DIRECTORY;
    s35_fx_dir.ops = &s35_fx_ops;
    for (i = 0; i < 3; i++) {
        memset(&s35_fx_kids[i], 0, sizeof(s35_fx_kids[i]));
        s35_fx_kids[i].type = VFS_FILE;
        s35_fx_kids[i].size = 100;
    }
    for (pass = 0; pass < 2; pass++) {
        memset(&fo, 0, sizeof(fo));
        mutex_init(&fo.dir_lock, "nt_dir_query");
        fo.vfs_node = &s35_fx_dir;
        /* pass 0: the lookup of B fails; pass 1: the read of entry 1 does. */
        s35_fx_bad_name = pass == 0 ? 'B' : 0;
        s35_fx_bad_index = pass == 1 ? 1 : -1;
        TEST_ASSERT_EQ((uint64_t)nt_dir_query_test(&fo, &s35_fx_dir, buf, sizeof(buf), &info,
                                                   FileDirectoryInformation, 0),
                       (uint64_t)STATUS_SUCCESS, "a batch stopped by a read failure returns what came before it");
        n = s35_fx_names(buf, info, names, sizes);
        TEST_ASSERT(n == 1 && names[0] == 'A' && sizes[0] == 100, "only A, with its own size");
        TEST_ASSERT_EQ(fo.dir_enum_index, 1, "and the cursor stays on the entry that failed");
        TEST_ASSERT_EQ((uint64_t)nt_dir_query_test(&fo, &s35_fx_dir, buf, sizeof(buf), &info,
                                                   FileDirectoryInformation, 0),
                       (uint64_t)STATUS_IO_DEVICE_ERROR, "the next call reports the failure");
        TEST_ASSERT_EQ(fo.dir_enum_index, 1, "without consuming the entry");
        s35_fx_bad_name = 0;
        s35_fx_bad_index = -1;
        TEST_ASSERT_EQ((uint64_t)nt_dir_query_test(&fo, &s35_fx_dir, buf, sizeof(buf), &info,
                                                   FileDirectoryInformation, 0),
                       (uint64_t)STATUS_SUCCESS, "once it clears the listing goes on");
        n = s35_fx_names(buf, info, names, sizes);
        TEST_ASSERT(n == 2 && names[0] == 'B' && names[1] == 'C' && sizes[0] == 100 && sizes[1] == 100,
                    "with B and C, each listed once with its size");
        if (fo.search_expr)
            kfree(fo.search_expr);
    }
    /* A single-entry query whose first lookup fails reports it at once. */
    memset(&fo, 0, sizeof(fo));
    mutex_init(&fo.dir_lock, "nt_dir_query");
    fo.vfs_node = &s35_fx_dir;
    s35_fx_bad_name = 'A';
    TEST_ASSERT_EQ((uint64_t)nt_dir_query_test(&fo, &s35_fx_dir, buf, sizeof(buf), &info,
                                               FileDirectoryInformation, 1),
                   (uint64_t)STATUS_IO_DEVICE_ERROR, "a single query whose lookup fails reports it");
    TEST_ASSERT(fo.dir_enum_index == 0 && info == 0, "and lists nothing");
    s35_fx_bad_name = 0;
    if (fo.search_expr)
        kfree(fo.search_expr);
}

/* A batch whose buffer is full ends without reading the next entry: a full
 * buffer used to read and match every remaining entry first. */
static void test_nt_dir_full_batch_stops(void)
{
    FILE_OBJECT fo;
    static uint8_t buf[FILE_DIR_INFO_FIXED_SIZE + 2u];
    uint64_t info = 0, sizes[3];
    char names[4];

    memset(&s35_fx_dir, 0, sizeof(s35_fx_dir));
    s35_fx_dir.type = VFS_DIRECTORY;
    s35_fx_dir.ops = &s35_fx_ops;
    for (uint32_t i = 0; i < 3; i++) {
        memset(&s35_fx_kids[i], 0, sizeof(s35_fx_kids[i]));
        s35_fx_kids[i].type = VFS_FILE;
    }
    memset(&fo, 0, sizeof(fo));
    mutex_init(&fo.dir_lock, "nt_dir_query");
    fo.vfs_node = &s35_fx_dir;
    s35_fx_reads = 0;
    TEST_ASSERT_EQ((uint64_t)nt_dir_query_test(&fo, &s35_fx_dir, buf, sizeof(buf), &info,
                                               FileDirectoryInformation, 0),
                   (uint64_t)STATUS_SUCCESS, "a buffer that fits one record is filled");
    TEST_ASSERT(s35_fx_names(buf, info, names, sizes) == 1 && names[0] == 'A', "with A");
    TEST_ASSERT_EQ(s35_fx_reads, 1u, "and the next entry is not read");
    TEST_ASSERT_EQ(fo.dir_enum_index, 1u, "the cursor stands on B");
    if (fo.search_expr)
        kfree(fo.search_expr);

    /* Filtered by "*.TXT": 68 bytes are left after A.TXT, more than a one-letter
     * record needs and less than any matching name's (72). */
    {
        static uint8_t fbuf[80u + 68u];
        FILE_OBJECT ff;

        TEST_ASSERT_EQ(FILE_DIR_INFO_FIXED_SIZE, 64u, "a FileDirectoryInformation header is 64 bytes");
        memset(&ff, 0, sizeof(ff));
        mutex_init(&ff.dir_lock, "nt_dir_query");
        ff.vfs_node = &s35_fx_dir;
        ff.search_expr = (uint16_t *)kmalloc(sizeof(u"*.TXT"));
        if (!ff.search_expr) { TEST_SKIP("no memory for the expression"); return; }
        memcpy(ff.search_expr, u"*.TXT", sizeof(u"*.TXT"));
        s35_fx_txt = 1;
        s35_fx_reads = 0;
        TEST_ASSERT_EQ((uint64_t)nt_dir_query_test(&ff, &s35_fx_dir, fbuf, sizeof(fbuf), &info,
                                                   FileDirectoryInformation, 0),
                       (uint64_t)STATUS_SUCCESS, "a filtered batch fills what fits");
        TEST_ASSERT_EQ(s35_fx_reads, 1u, "and reads no entry a matching name could not follow");
        TEST_ASSERT_EQ(ff.dir_enum_index, 1u, "the cursor stands on the next entry");
        kfree(ff.search_expr);

        /* A*"TXT: the DOS dot before TXT must match the dot, so a match needs
         * 74 bytes and 72 are left after A.TXT. */
        {
            static uint8_t dbuf[80u + 72u];

            memset(&ff, 0, sizeof(ff));
            mutex_init(&ff.dir_lock, "nt_dir_query");
            ff.vfs_node = &s35_fx_dir;
            ff.search_expr = (uint16_t *)kmalloc(sizeof(u"A*\"TXT"));
            if (!ff.search_expr) { s35_fx_txt = 0; TEST_SKIP("no memory for the expression"); return; }
            memcpy(ff.search_expr, u"A*\"TXT", sizeof(u"A*\"TXT"));
            s35_fx_reads = 0;
            TEST_ASSERT_EQ((uint64_t)nt_dir_query_test(&ff, &s35_fx_dir, dbuf, sizeof(dbuf), &info,
                                                       FileDirectoryInformation, 0),
                           (uint64_t)STATUS_SUCCESS, "a DOS-dot batch fills what fits");
            TEST_ASSERT(s35_fx_names(dbuf, info, names, sizes) == 1 && names[0] == 'A', "with A.TXT");
            TEST_ASSERT_EQ(s35_fx_reads, 1u, "and reads no entry after it");
            TEST_ASSERT_EQ(ff.dir_enum_index, 1u, "the cursor stands on the next entry");
            kfree(ff.search_expr);
        }
        s35_fx_txt = 0;
    }

    /* On a volume with 8.3 aliases, an expression longer than any alias can
     * match only a long name, so it still bounds the batch: 70 bytes are left
     * after the 20-character match, room for a one-letter record (66) and
     * not for another match (104). */
    {
        static uint8_t lbuf[104u + 70u];
        static const uint16_t lexpr[] = u"A-LONG-FILE-NAME.TXT";
        FILE_OBJECT fl;

        s35_fx_dir.ops = &s35_fx_alias_ops;
        memset(&fl, 0, sizeof(fl));
        mutex_init(&fl.dir_lock, "nt_dir_query");
        fl.vfs_node = &s35_fx_dir;
        fl.search_expr = (uint16_t *)kmalloc(sizeof(lexpr));
        if (!fl.search_expr) { s35_fx_dir.ops = &s35_fx_ops; TEST_SKIP("no memory for the expression"); return; }
        memcpy(fl.search_expr, lexpr, sizeof(lexpr));
        s35_fx_long = 1;
        s35_fx_reads = 0;
        TEST_ASSERT_EQ((uint64_t)nt_dir_query_test(&fl, &s35_fx_dir, lbuf, sizeof(lbuf), &info,
                                                   FileDirectoryInformation, 0),
                       (uint64_t)STATUS_SUCCESS, "a long literal on an aliased volume finds its file");
        TEST_ASSERT_EQ(s35_fx_reads, 1u, "and reads no entry once no other match could fit");
        TEST_ASSERT_EQ(fl.dir_enum_index, 1u, "the cursor stands on the next entry");
        kfree(fl.search_expr);

        /* A ten-letter name with no dot is no 8.3 alias either, though no
         * longer than one: 70 bytes left after its 88-byte record hold a
         * one-letter record and not another match (84). */
        {
            static uint8_t sbuf[88u + 70u];
            static const uint16_t sexpr[] = u"ABCDEFGHIJ";

            s35_fx_tail = "BCDEFGHIJ";
            memset(&fl, 0, sizeof(fl));
            mutex_init(&fl.dir_lock, "nt_dir_query");
            fl.vfs_node = &s35_fx_dir;
            fl.search_expr = (uint16_t *)kmalloc(sizeof(sexpr));
            if (fl.search_expr) {
                memcpy(fl.search_expr, sexpr, sizeof(sexpr));
                s35_fx_reads = 0;
                TEST_ASSERT_EQ((uint64_t)nt_dir_query_test(&fl, &s35_fx_dir, sbuf, sizeof(sbuf), &info,
                                                           FileDirectoryInformation, 0),
                               (uint64_t)STATUS_SUCCESS, "a literal no alias could be finds its file");
                TEST_ASSERT_EQ(s35_fx_reads, 1u, "and reads no entry after it");
                kfree(fl.search_expr);
            } else {
                TEST_SKIP("no memory for the expression");
            }
            s35_fx_tail = "-long-file-name.txt";
        }

        /* "ABCDEFGH.TXT" has the 8.3 shape, so an alias could match it and
         * a one-letter record still bounds the batch: 70 bytes left after
         * its 88-byte record keep it reading. */
        {
            static uint8_t abuf[88u + 70u];
            static const uint16_t aexpr[] = u"ABCDEFGH.TXT";

            s35_fx_tail = "BCDEFGH.TXT";
            memset(&fl, 0, sizeof(fl));
            mutex_init(&fl.dir_lock, "nt_dir_query");
            fl.vfs_node = &s35_fx_dir;
            fl.search_expr = (uint16_t *)kmalloc(sizeof(aexpr));
            if (fl.search_expr) {
                memcpy(fl.search_expr, aexpr, sizeof(aexpr));
                s35_fx_reads = 0;
                TEST_ASSERT_EQ((uint64_t)nt_dir_query_test(&fl, &s35_fx_dir, abuf, sizeof(abuf), &info,
                                                           FileDirectoryInformation, 0),
                               (uint64_t)STATUS_SUCCESS, "an 8.3-shaped literal finds its file");
                TEST_ASSERT_EQ(s35_fx_reads, 4u, "and the batch goes on while an alias could still match");
                kfree(fl.search_expr);
            } else {
                TEST_SKIP("no memory for the expression");
            }
            s35_fx_tail = "-long-file-name.txt";
        }

        /* "A.BCDE" could be an alias read from a damaged entry (a raw base
         * of A.BCDE, no extension), so a one-letter record still bounds the
         * batch: 70 bytes left after its 80-byte record keep it reading. */
        {
            static uint8_t dbuf2[80u + 70u];
            static const uint16_t dexpr[] = u"A.BCDE";

            s35_fx_tail = ".BCDE";
            memset(&fl, 0, sizeof(fl));
            mutex_init(&fl.dir_lock, "nt_dir_query");
            fl.vfs_node = &s35_fx_dir;
            fl.search_expr = (uint16_t *)kmalloc(sizeof(dexpr));
            if (fl.search_expr) {
                memcpy(fl.search_expr, dexpr, sizeof(dexpr));
                s35_fx_reads = 0;
                TEST_ASSERT_EQ((uint64_t)nt_dir_query_test(&fl, &s35_fx_dir, dbuf2, sizeof(dbuf2), &info,
                                                           FileDirectoryInformation, 0),
                               (uint64_t)STATUS_SUCCESS, "a literal a damaged alias could be finds its file");
                TEST_ASSERT_EQ(s35_fx_reads, 4u, "and the batch goes on while a one-letter record fits");
                kfree(fl.search_expr);
            } else {
                TEST_SKIP("no memory for the expression");
            }
            s35_fx_tail = "-long-file-name.txt";
        }
        s35_fx_long = 0;
        s35_fx_dir.ops = &s35_fx_ops;
    }

    /* One record needs a buffer of one record, whatever the caller offers. */
    TEST_ASSERT_EQ(nt_dir_query_cap_test(0, 1), 256u, "the legacy class asks for one name");
    TEST_ASSERT_EQ(nt_dir_query_cap_test(FileIdBothDirectoryInformation, 1),
                   (uint64_t)FILE_ID_BOTH_DIR_INFO_FIXED_SIZE + 510u, "a single entry for the largest record");
    TEST_ASSERT_EQ(nt_dir_query_cap_test(FileDirectoryInformation, 0), ~(uint64_t)0,
                   "and a batch for the caller's buffer");
}

/* Queries through different FILE_OBJECTs never wait on each other: the query
 * lock was one of 32 chosen by address, so a slow listing held up every
 * object that hashed with it. Two objects that shared a lock that way are
 * used: one query is held inside its listing while the other runs. */
#define S35_IND_OBJS 33u
static FILE_OBJECT s35_ind_fo[S35_IND_OBJS];
static volatile uint32_t s35_ind_armed, s35_ind_paused, s35_ind_release;
static uint32_t s35_ind_slow;

static void s35_ind_pause(void)
{
    uint32_t k;

    if (!__atomic_exchange_n(&s35_ind_armed, 0u, __ATOMIC_ACQ_REL))
        return;
    __atomic_store_n(&s35_ind_paused, 1u, __ATOMIC_RELEASE);
    for (k = 0; k < 20000u && !__atomic_load_n(&s35_ind_release, __ATOMIC_ACQUIRE); k++)
        yield();
    __atomic_store_n(&s35_ind_paused, 0u, __ATOMIC_RELEASE);
}

static void s35_ind_worker(void *arg)
{
    static uint8_t b[256];
    uint64_t info;

    (void)arg;
    nt_dir_query_test(&s35_ind_fo[s35_ind_slow], &s35_fx_dir, b, sizeof(b), &info, FileDirectoryInformation, 0);
}

static void test_nt_dir_queries_independent(void)
{
    static uint8_t b[256];
    uint64_t info = 0;
    uint32_t i, j, fast = S35_IND_OBJS, still_paused;
    int t;

    memset(&s35_fx_dir, 0, sizeof(s35_fx_dir));
    s35_fx_dir.type = VFS_DIRECTORY;
    s35_fx_dir.ops = &s35_fx_ops;
    for (i = 0; i < S35_IND_OBJS; i++) {
        memset(&s35_ind_fo[i], 0, sizeof(s35_ind_fo[i]));
        mutex_init(&s35_ind_fo[i].dir_lock, "nt_dir_query");
        s35_ind_fo[i].vfs_node = &s35_fx_dir;
    }
    for (i = 0; i < S35_IND_OBJS && fast == S35_IND_OBJS; i++)
        for (j = i + 1; j < S35_IND_OBJS; j++) {
            uintptr_t a = (uintptr_t)&s35_ind_fo[i], c = (uintptr_t)&s35_ind_fo[j];
            if ((((a >> 4) ^ (a >> 12)) % 32u) == (((c >> 4) ^ (c >> 12)) % 32u)) {
                s35_ind_slow = i;
                fast = j;
                break;
            }
        }
    TEST_ASSERT(fast < S35_IND_OBJS, "two objects shared a query lock under the old address hash");
    if (fast == S35_IND_OBJS)
        return;
    s35_ind_paused = 0;
    s35_ind_release = 0;
    s35_ind_armed = 1;
    nt_dir_query_test_pause(s35_ind_pause);
    t = kthread_create(s35_ind_worker, (void *)0, 0);
    TEST_ASSERT(t >= 0, "the slow query starts");
    for (i = 0; i < 20000u && !__atomic_load_n(&s35_ind_paused, __ATOMIC_ACQUIRE); i++)
        yield();
    TEST_ASSERT_EQ(nt_dir_query_test(&s35_ind_fo[fast], &s35_fx_dir, b, sizeof(b), &info,
                                     FileDirectoryInformation, 0),
                   (uint64_t)STATUS_SUCCESS, "a query through the other object succeeds");
    still_paused = __atomic_load_n(&s35_ind_paused, __ATOMIC_ACQUIRE);
    __atomic_store_n(&s35_ind_release, 1u, __ATOMIC_RELEASE);
    if (t >= 0)
        thread_join((uint32_t)t);
    nt_dir_query_test_pause((void (*)(void))0);
    TEST_ASSERT_EQ(still_paused, 1u, "while the slow query is still inside its listing");
    for (i = 0; i < S35_IND_OBJS; i++)
        if (s35_ind_fo[i].search_expr) {
            kfree(s35_ind_fo[i].search_expr);
            s35_ind_fo[i].search_expr = (uint16_t *)0;
        }
}

static void test_nt_shared_position_concurrent(void)
{
    HANDLE_TABLE *ht = &task_current()->handle_table;
    FILE_OBJECT *fo;
    uint32_t w, i, j, missing = 0, dupes = 0;

    s35_pos_bad[0] = s35_pos_bad[1] = 0;
    s35_pos_count[0] = s35_pos_count[1] = 0;
    s35_pos_handle[0] = s35_pos_handle[1] = INVALID_HANDLE_VALUE;
    if (vfs_create(S35_POS_FILE, VFS_FILE) != 0) {
        TEST_SKIP("vfs_create failed (C: not mounted?)");
        return;
    }
    s35_pos_handle[0] = ob_create_file_handle(S35_POS_FILE, VFS_O_READ | VFS_O_WRITE);
    if (s35_pos_handle[0] == INVALID_HANDLE_VALUE ||
        NtDuplicateObject(ht, s35_pos_handle[0], ht, &s35_pos_handle[1], 0, 0, DUPLICATE_SAME_ACCESS) != 0) {
        TEST_SKIP("could not open the file twice");
        goto out;
    }
    fo = test_file_object(s35_pos_handle[0]);
    nt_file_io_test_pause(s35_conc_pause);
    s35_pos_run(s35_pos_writer);
    TEST_ASSERT_EQ(s35_pos_bad[0] + s35_pos_bad[1], 0u, "every write succeeds whole");
    TEST_ASSERT_EQ(fo && fo->vfs_node ? fo->vfs_node->size : 0, (uint64_t)S35_POS_EACH * 2u * 4u,
                   "and lands at its own position: no record overwrites another");
    if (fo)
        fo->offset = 0;
    s35_pos_run(s35_pos_reader);
    nt_file_io_test_pause((void (*)(void))0);
    TEST_ASSERT_EQ(s35_pos_bad[0] + s35_pos_bad[1], 0u, "every read returns one whole record");
    TEST_ASSERT_EQ(s35_pos_count[0] + s35_pos_count[1], S35_POS_EACH * 2u,
                   "the two readers read every record once between them");
    for (w = 0; w < 2u; w++) {
        for (i = 0; i < S35_POS_EACH; i++) {
            uint32_t hits = 0;
            for (uint32_t r = 0; r < 2u; r++)
                for (j = 0; j < s35_pos_count[r]; j++)
                    hits += (s35_pos_read[r][j][1] == (uint8_t)('0' + w) &&
                             s35_pos_read[r][j][2] == (uint8_t)('0' + i)) ? 1u : 0u;
            if (hits == 0)
                missing++;
            else if (hits > 1)
                dupes++;
        }
    }
    TEST_ASSERT_EQ(dupes, 0u, "no record is read twice");
    TEST_ASSERT_EQ(missing, 0u, "and none is lost");
out:
    nt_file_io_test_pause((void (*)(void))0);
    if (s35_pos_handle[1] != INVALID_HANDLE_VALUE)
        NtClose(ht, s35_pos_handle[1]);
    if (s35_pos_handle[0] != INVALID_HANDLE_VALUE)
        NtClose(ht, s35_pos_handle[0]);
    vfs_unlink(S35_POS_FILE);
}

/* ---- A failed lock or directory query completes its Event ----------------
 * The Event is cleared when the call takes it, so a call that then fails must
 * set it again and drop its reference, or a waiter on it never wakes. */
static void test_nt_failed_calls_complete_event(void)
{
    HANDLE_TABLE *ht = &task_current()->handle_table;
    const char *path = "C:\\Impossible\\test_s35_evfail.txt";
    uint16_t wnone[8];
    UNICODE_STRING none;
    HANDLE fh, dh, eh;
    int32_t refs;

    s35_ustr(&none, wnone, "*.zip");
    if (vfs_create(path, VFS_FILE) != 0) {
        TEST_SKIP("vfs_create failed (C: not mounted?)");
        return;
    }
    fh = ob_create_file_handle(path, VFS_O_READ | VFS_O_WRITE);
    dh = ob_create_file_handle("C:\\Impossible", VFS_O_READ);
    eh = NtCreateEvent(ht, (const char *)0, EVENT_MANUAL_RESET, 0);
    if (fh == INVALID_HANDLE_VALUE || dh == INVALID_HANDLE_VALUE || eh == INVALID_HANDLE_VALUE) {
        TEST_SKIP("no file, directory or event for the completion test");
        goto out;
    }
    refs = test_object_refs(eh);
    TEST_ASSERT_EQ((uint64_t)s35_lock(fh, 0, 10, 1), (uint64_t)STATUS_SUCCESS, "an exclusive lock");
    {
        IO_STATUS_BLOCK iosb;
        uint64_t off = 2, len = 2;
        const uint64_t w[SSDT_ARGC_MAX] = { (uint64_t)fh, (uint64_t)eh, 0, 0, (uint64_t)&iosb, (uint64_t)&off,
                                            (uint64_t)&len, 0, 1, 0 };
        iosb.Status = -1;
        TEST_ASSERT_EQ((uint64_t)ssdt_dispatch_words(SSDT_NtLockFile, w), (uint64_t)STATUS_LOCK_NOT_GRANTED,
                       "a lock over it fails after taking the Event");
        TEST_ASSERT_EQ(test_event_state(eh), 1, "and sets the Event");
        TEST_ASSERT_EQ((uint64_t)iosb.Status, (uint64_t)STATUS_LOCK_NOT_GRANTED, "with the status in its block");
        TEST_ASSERT_EQ(test_object_refs(eh), refs, "and no reference left behind");
    }
    (void)s35_unlock(fh, 0, 10);
    {
        HANDLE_TABLE_ENTRY *e = ObpLookupHandle(ht, eh);
        if (e && e->object)
            event_reset(&((EVENT_OBJECT *)e->object)->event);
    }
    {
        static uint8_t buf[256];
        IO_STATUS_BLOCK iosb;
        const uint64_t w[SSDT_ARGC_MAX] = { (uint64_t)dh, (uint64_t)eh, 0, 0, (uint64_t)&iosb, (uint64_t)buf,
                                            sizeof(buf), FileDirectoryInformation, 1, (uint64_t)&none, 0 };
        TEST_ASSERT_EQ(test_event_state(eh), 0, "the Event starts clear");
        TEST_ASSERT_EQ((uint64_t)ssdt_dispatch_words(SSDT_NtQueryDirectoryFile, w), (uint64_t)STATUS_NO_SUCH_FILE,
                       "a directory query that matches nothing fails after taking the Event");
        TEST_ASSERT_EQ(test_event_state(eh), 1, "and sets it");
        TEST_ASSERT_EQ(test_object_refs(eh), refs, "with no reference left behind");
    }
    {
        /* A call whose status block or buffer the caller cannot write is
         * refused before it takes the Event, as on Windows: the Event is left
         * as it was. It used to be cleared and then set. */
        HANDLE_TABLE_ENTRY *e = ObpLookupHandle(ht, eh);
        IO_STATUS_BLOCK kiosb;
        uint32_t mode = ssdt_previous_mode();
        NTSTATUS rst, wst;

        if (e && e->object)
            event_reset(&((EVENT_OBJECT *)e->object)->event);
        ssdt_set_previous_mode(SSDT_USER_MODE);
        {
            const uint64_t r[SSDT_ARGC_MAX] = { (uint64_t)fh, (uint64_t)eh, 0, 0, (uint64_t)&kiosb,
                                                (uint64_t)test_kernel_bytes, 4 };
            const uint64_t w[SSDT_ARGC_MAX] = { (uint64_t)fh, (uint64_t)eh, 0, 0, (uint64_t)&kiosb,
                                                (uint64_t)test_kernel_bytes, 4 };
            rst = ssdt_dispatch_words(SSDT_NtReadFile, r);
            wst = ssdt_dispatch_words(SSDT_NtWriteFile, w);
        }
        ssdt_set_previous_mode(mode);
        TEST_ASSERT_EQ((uint64_t)rst, (uint64_t)STATUS_ACCESS_VIOLATION, "a read into kernel memory is refused");
        TEST_ASSERT_EQ((uint64_t)wst, (uint64_t)STATUS_ACCESS_VIOLATION, "and so is a write from it");
        TEST_ASSERT_EQ(test_event_state(eh), 0, "and neither takes the Event");
        TEST_ASSERT_EQ(test_object_refs(eh), refs, "nor keeps a reference to it");
    }
    {
        /* No status block, or no buffer for a nonzero Length: refused before
         * the Event is taken, the file and the position left as they were.
         * A zero Length needs no buffer. */
        FILE_OBJECT *fo = test_file_object(fh);
        uint64_t size = fo && fo->vfs_node ? fo->vfs_node->size : 0, at = fo ? fo->offset : 0;
        IO_STATUS_BLOCK iosb;
        const uint64_t noblk[SSDT_ARGC_MAX] = { (uint64_t)fh, (uint64_t)eh, 0, 0, 0, (uint64_t)"wxyz", 4 };
        const uint64_t nobuf[SSDT_ARGC_MAX] = { (uint64_t)fh, (uint64_t)eh, 0, 0, (uint64_t)&iosb, 0, 4 };
        const uint64_t zero[SSDT_ARGC_MAX] = { (uint64_t)fh, 0, 0, 0, (uint64_t)&iosb, 0, 0 };

        TEST_ASSERT_EQ((uint64_t)ssdt_dispatch_words(SSDT_NtWriteFile, noblk), (uint64_t)STATUS_ACCESS_VIOLATION,
                       "a write with no status block is refused");
        TEST_ASSERT_EQ((uint64_t)ssdt_dispatch_words(SSDT_NtReadFile, noblk), (uint64_t)STATUS_ACCESS_VIOLATION,
                       "and so is a read");
        TEST_ASSERT_EQ((uint64_t)ssdt_dispatch_words(SSDT_NtWriteFile, nobuf), (uint64_t)STATUS_ACCESS_VIOLATION,
                       "a write of four bytes from no buffer is refused");
        TEST_ASSERT_EQ((uint64_t)ssdt_dispatch_words(SSDT_NtReadFile, nobuf), (uint64_t)STATUS_ACCESS_VIOLATION,
                       "and so is a read into none");
        TEST_ASSERT_EQ(test_event_state(eh), 0, "none of them takes the Event");
        TEST_ASSERT_EQ(fo && fo->vfs_node ? fo->vfs_node->size : 0, size, "the file keeps its size");
        TEST_ASSERT_EQ(fo ? fo->offset : 0, at, "and the handle its position");
        iosb.Information = 77;
        TEST_ASSERT_EQ((uint64_t)ssdt_dispatch_words(SSDT_NtWriteFile, zero), (uint64_t)STATUS_SUCCESS,
                       "a zero-length write needs no buffer");
        TEST_ASSERT_EQ(iosb.Information, 0ull, "and reports no bytes");
        {
            /* Nothing to move is still a request on a handle: one that is not
             * a file is refused, a zero-length read or write included. */
            const uint64_t notfile[SSDT_ARGC_MAX] = { (uint64_t)eh, 0, 0, 0, (uint64_t)&iosb, 0, 0 };

            TEST_ASSERT_EQ((uint64_t)ssdt_dispatch_words(SSDT_NtWriteFile, notfile), (uint64_t)STATUS_INVALID_HANDLE,
                           "a zero-length write on an Event handle is refused");
            TEST_ASSERT_EQ((uint64_t)ssdt_dispatch_words(SSDT_NtReadFile, notfile), (uint64_t)STATUS_INVALID_HANDLE,
                           "and so is a zero-length read");
        }
    }
out:
    if (eh != INVALID_HANDLE_VALUE)
        NtClose(ht, eh);
    if (dh != INVALID_HANDLE_VALUE)
        NtClose(ht, dh);
    if (fh != INVALID_HANDLE_VALUE)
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

static int test_stat_refused(struct vfs_node *node, struct vfs_stat *st)
{
    (void)node;
    (void)st;
    return -1;
}

/* A metadata query whose filesystem stat fails (a device error, a volume
 * lock it cannot take) fails with that error: the node's raw fields are what
 * a writer may be changing, so they are not an answer. */
static void test_nt_query_stat_failure_fails(void)
{
    HANDLE_TABLE *ht = &task_current()->handle_table;
    const char *path = "C:\\Impossible\\test_s17_stat.txt";
    FILE_STANDARD_INFORMATION si;
    IO_STATUS_BLOCK iosb;
    static struct vfs_ops failing;
    struct vfs_ops *saved;
    FILE_OBJECT *fo;
    HANDLE fh;

    if (vfs_create(path, VFS_FILE) != 0) {
        TEST_SKIP("vfs_create failed (C: not mounted?)");
        return;
    }
    fh = ob_create_file_handle(path, VFS_O_READ);
    fo = fh == INVALID_HANDLE_VALUE ? (FILE_OBJECT *)0 : test_file_object(fh);
    if (!fo || !fo->vfs_node || !fo->vfs_node->ops || !fo->vfs_node->ops->stat) {
        TEST_SKIP("no file with a stat op for the query test");
        if (fh != INVALID_HANDLE_VALUE)
            NtClose(ht, fh);
        vfs_unlink(path);
        return;
    }
    saved = fo->vfs_node->ops;
    failing = *saved;
    failing.stat = test_stat_refused;
    fo->vfs_node->ops = &failing;
    {
        const uint64_t q[SSDT_ARGC_MAX] = { (uint64_t)fh, (uint64_t)&iosb, (uint64_t)&si, sizeof(si),
                                            FileStandardInformation };
        TEST_ASSERT_EQ((uint64_t)ssdt_dispatch_words(SSDT_NtQueryInformationFile, q),
                       (uint64_t)STATUS_IO_DEVICE_ERROR, "a refused stat fails the query");
        fo->vfs_node->ops = saved;
        TEST_ASSERT_EQ((uint64_t)ssdt_dispatch_words(SSDT_NtQueryInformationFile, q),
                       (uint64_t)STATUS_SUCCESS, "and a stat that answers serves it");
        TEST_ASSERT_EQ((uint64_t)si.EndOfFile, 0ull, "with the file's size");
    }
    NtClose(ht, fh);
    vfs_unlink(path);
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
    test_suite_register_cat("NT file: the volume facts of C:", test_nt_volume_facts_of_c, TEST_CAT_FS);
    test_suite_register_cat("NT file: the FileName of a caller", test_nt_dir_expr_from_user, TEST_CAT_FS);
    test_suite_register_cat("NT file: the Event of a native call", test_nt_io_completion, TEST_CAT_FS);
    test_suite_register_cat("NT file: a listing the caller never received is not consumed",
                            test_nt_query_directory_failed_delivery, TEST_CAT_FS);
    test_suite_register_cat("NT file: an undelivered delete-on-close open deletes nothing",
                            test_nt_create_failed_delivery_keeps_file, TEST_CAT_FS);
    test_suite_register_cat("NT file: a full directory batch stops", test_nt_dir_full_batch_stops, TEST_CAT_FS);
    test_suite_register_cat("NT file: directory queries on different objects are independent",
                            test_nt_dir_queries_independent, TEST_CAT_FS);
    test_suite_register_cat("NT file: a directory read failure is never a record", test_nt_dir_read_failures,
                            TEST_CAT_FS);
    test_suite_register_cat("NT file: NtReadFile and NtWriteFile take nine", test_nt_read_write_native,
                            TEST_CAT_FS);
    test_suite_register_cat("NT file: appends from two threads never overlap", test_nt_write_append_concurrent,
                            TEST_CAT_FS);
    test_suite_register_cat("NT file: NtCreateFile takes eleven", test_nt_create_file_native, TEST_CAT_FS);
    test_suite_register_cat("NT file: a user caller's kernel buffer is refused", test_nt_io_user_buffer_refused,
                            TEST_CAT_FS);
    test_suite_register_cat("NT file: NtQueryDirectoryFile keeps its expression", test_nt_query_directory_native,
                            TEST_CAT_FS);
    test_suite_register_cat("NT file: NtLockFile takes ten, NtUnlockFile five", test_nt_lock_native, TEST_CAT_FS);
    test_suite_register_cat("NT file: two handles of one directory list it once", test_nt_query_directory_concurrent,
                            TEST_CAT_FS);
    test_suite_register_cat("NT file: two handles of one file share one position",
                            test_nt_shared_position_concurrent, TEST_CAT_FS);
    test_suite_register_cat("NT file: a failed lock or query completes its Event", test_nt_failed_calls_complete_event,
                            TEST_CAT_FS);
    test_suite_register_cat("NT file: NtQueryDirectoryObject takes seven", test_nt_query_directory_object_native,
                            TEST_CAT_FS);
    test_suite_register_cat("NT file: a query whose stat fails reports it", test_nt_query_stat_failure_fails,
                            TEST_CAT_FS);
}
