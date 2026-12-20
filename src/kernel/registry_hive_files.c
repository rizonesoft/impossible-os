/* ============================================================================
 * registry_hive_files.c -- how a hive is kept on the disk, and found again
 *
 * A save writes the pages that change to a journal, then to the backup, then to
 * the hive, each on the device before the next is touched. The two journals take
 * turns, so the last whole state is still there while the next one is written.
 *
 * A load lays a journal's pages over the hive, or over the backup, and takes what
 * comes out only when the hive's own checksums prove it. So a journal is never
 * believed by itself, and none has to be cleared: one that is cut short, or belongs
 * to another hive file, makes nothing that is whole.
 * ============================================================================ */

#include "registry_hive_files.h"
#include "kernel/fs/vfs.h"
#include "kernel/kchecksum.h"
#include "kernel/klog.h"
#include "kernel/mm/pmm.h"

static const char *const s_suffix[HIVE_COPIES] = { "", ".log1", ".log2", ".bak" };

#define HIVE_NOTE_SUFFIX ".unread"
#define HIVE_KEPT_SUFFIX ".kept0"
#define HIVE_KEPT_MAX    9u
#define HIVE_LONGEST_SUFFIX (sizeof(".log1" HIVE_KEPT_SUFFIX) - 1u)

#ifdef KERNEL_TESTS
static uint8_t s_stop_after_journal;

void registry_test_hive_stop_after_journal(void)
{
    s_stop_after_journal = 1;
}
#define HIVE_WORK(what) registry_test_count_work(what)
#else
#define HIVE_WORK(what) ((void)0)
#endif

static uint32_t hive_crc32(const void *data, uint32_t len)
{
    HIVE_WORK(REG_WORK_CRC);
    return kcrc32(data, len);
}

/* ---- Names ---- */

static uint32_t hive_strlen(const char *s)
{
    uint32_t n = 0;

    while (s[n])
        n++;
    return n;
}

int hive_path_fits(const char *path)
{
    return hive_strlen(path) + HIVE_LONGEST_SUFFIX < HIVE_PATH_MAX;
}

/* PATH with SUFFIX on its end, in OUT[HIVE_PATH_MAX]: every caller's path fits. */
static void hive_path_with(const char *path, const char *suffix, char *out)
{
    uint32_t n = hive_strlen(path), m = hive_strlen(suffix);

    __builtin_memcpy(out, path, n);
    __builtin_memcpy(out + n, suffix, m + 1u);
}

void hive_copy_path(const char *path, enum hive_copy copy, char *out)
{
    hive_path_with(path, s_suffix[copy], out);
}

/* The name COPY is kept under in set N. */
static void hive_kept_path(const char *path, enum hive_copy copy, uint32_t n, char *out)
{
    char base[HIVE_PATH_MAX];

    hive_copy_path(path, copy, base);
    hive_path_with(base, HIVE_KEPT_SUFFIX, out);
    out[hive_strlen(out) - 1u] = (char)('0' + n);
}

/* ---- Images ---- */

void hive_image_free(hive_image_t *img)
{
    if (img->buf && !img->borrowed)
        pmm_free_run(img->buf, img->pages);
    img->buf = (uint8_t *)0;
}

static void hive_image_clear(hive_image_t *img)
{
    __builtin_memset(img, 0, sizeof(*img));
}

uint32_t hive_header_sum(const hive_header_t *hdr)
{
    static const uint32_t zero = 0;
    const uint8_t *p = (const uint8_t *)hdr;
    const uint32_t at = (uint32_t)__builtin_offsetof(hive_header_t, checksum);
    uint32_t sum;

    HIVE_WORK(REG_WORK_CRC);
    sum = kcrc32(p, at);
    sum = kcrc32_cont(sum, &zero, 4u);
    return kcrc32_cont(sum, p + at + 4u, HIVE_HEADER_SIZE - at - 4u);
}

static uint32_t hive_log_sum(const hive_log_header_t *log)
{
    static const uint32_t magic = HIVE_LOG_MAGIC;
    static const uint64_t zero = 0;     /* the checksum and `installed` */
    const uint32_t at = (uint32_t)__builtin_offsetof(hive_log_header_t, checksum);
    uint32_t sum = hive_crc32(&magic, 4u);

    sum = kcrc32_cont(sum, (const uint8_t *)log + 4u, at - 4u);
    sum = kcrc32_cont(sum, &zero, 8u);
    return kcrc32_cont(sum, (const uint8_t *)log + at + 8u, HIVE_PAGE_SIZE - at - 8u);
}

/* Read the file at PATH, as much of it as the longest one can hold: WHOLE when its
 * bytes are in IMG, with nothing said about them. One that does not open is UNREAD,
 * whatever the reason. */
static int hive_read_bytes(const char *path, hive_image_t *img)
{
    struct vfs_node *f = vfs_open(path, VFS_O_READ);
    uint32_t cap = 2u * HIVE_PAGE_SIZE + HIVE_MAX_DATA_SIZE;
    int n = 0;

    hive_image_clear(img);
    if (!f)
        return HIVE_UNREAD;
    img->size = f->size > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)f->size;
    if (cap > img->size)
        cap = img->size;
    if (cap < HIVE_PAGE_SIZE) {
        vfs_close(f);
        return HIVE_NONE;       /* no header: cut short when it was made */
    }
    img->pages = (cap + HIVE_PAGE_SIZE - 1u) / HIVE_PAGE_SIZE;
    img->buf = (uint8_t *)pmm_alloc_run(img->pages);
    if (!img->buf) {
        vfs_close(f);
        return HIVE_NO_MEMORY;
    }
    while (img->have < cap) {       /* a read may stop early; one of no bytes is the end */
        n = vfs_read(f, img->have, cap - img->have, img->buf + img->have);
        if (n <= 0)
            break;
        img->have += (uint32_t)n;
    }
    vfs_close(f);
    __builtin_memset(img->buf + img->have, 0, (uint64_t)img->pages * HIVE_PAGE_SIZE - img->have);
    if (n >= 0 && img->have >= HIVE_PAGE_SIZE)
        return HIVE_WHOLE;
    hive_image_free(img);
    return n < 0 ? HIVE_UNREAD : HIVE_NONE;
}

/* Whether the bytes of IMG are a whole hive, of the key NAME unless that is NULL. PATH is
 * for the log. A state LAID from a journal may well not be one: no damage is logged. */
static int hive_check(hive_image_t *img, const char *path, const char *name, int laid)
{
    const hive_header_t *hdr = hive_image_header(img);
    const uint8_t *data = img->buf + HIVE_HEADER_SIZE;
    char has[REG_MAX_KEY_NAME + 1];
    uint32_t pages;
    uint64_t *hash;
    int rc;

    if (hdr->magic == 0)
        return HIVE_NONE;
    if (hdr->magic != HIVE_MAGIC || hive_header_sum(hdr) != hdr->checksum) {
        if (!laid)
            klog(LOG_WARN, "hive", "'%s' is not a hive, or its header is damaged", path);
        return HIVE_NONE;
    }
    if (hdr->version > HIVE_VERSION) {
        klog(LOG_WARN, "hive", "'%s' is of hive version %u, newer than this system reads", path,
             (uint64_t)hdr->version);
        return HIVE_UNREAD;
    }
    if (!hive_header_fields_ok(hdr) || hdr->data_size > img->have - HIVE_HEADER_SIZE)
        return HIVE_NONE;
    /* Told by its header alone: passed over, and kept for a system with the room. */
    if (hdr->total_keys > REG_KEY_POOL_SIZE || hdr->total_values > REG_VALUE_POOL_SIZE) {
        klog(LOG_WARN, "hive", "'%s' holds %u keys and %u values, more than this system has room for",
             path, (uint64_t)hdr->total_keys, (uint64_t)hdr->total_values);
        img->too_large = 1;
        return HIVE_UNREAD;
    }
    if (hive_crc32(data, hdr->data_size) != hdr->data_crc) {
        if (!laid)
            klog(LOG_WARN, "hive", "The contents of '%s' are damaged", path);
        return HIVE_NONE;
    }
    /* Its records are sound, and no key holds one name twice, of which a load would make
     * one. No save writes such a double, but a file someone gives may hold one. */
    _Static_assert(PMM_FRAME_SIZE == 512u * sizeof(uint64_t), "a page holds 512 names");
    pages = (hdr->total_keys + hdr->total_values) / 512u + 1u;
    hash = (uint64_t *)pmm_alloc_run(pages);
    if (!hash)
        return HIVE_NO_MEMORY;
    rc = hive_payload_names_once(data, hdr->data_size, hdr->total_keys, hdr->total_values, hash);
    pmm_free_run(hash, pages);
    if (rc != 0) {
        klog(LOG_WARN, "hive", "The records of '%s' are damaged", path);
        return HIVE_NONE;
    }
    if (name && (hive_payload_name(data, hdr->data_size, has) != 0 || !registry_same_name(has, name))) {
        klog(LOG_ERROR, "hive", "'%s' holds the hive of another key", path);
        return HIVE_NONE;
    }
    img->len = HIVE_HEADER_SIZE + hdr->data_size;
    return HIVE_WHOLE;
}

int hive_read_file(const char *path, hive_image_t *img)
{
    int rc = hive_read_bytes(path, img);

    if (rc == HIVE_WHOLE)
        rc = hive_check(img, path, (const char *)0, 0);
    if (rc != HIVE_WHOLE)
        hive_image_free(img);
    return rc;
}

/* ---- Writing ---- */

/* Write LEN bytes at OFF of F: 0, or -1. */
static int hive_write_at(struct vfs_node *f, uint32_t off, uint32_t len, const void *buf)
{
    return vfs_write(f, off, len, (const uint8_t *)buf) == (int)len ? 0 : -1;
}

/* Open PATH to be written over with LEN bytes, making it when it is not there. A crash
 * can leave a name with no file behind it, which opens nothing and refuses a create:
 * it is deleted first. So is a file that would have to grow: the files of a hive grow in
 * turn, each a block between the others', until the file system can map no more pieces;
 * made anew it is in one. Only called while PATH's data is whole elsewhere. */
static struct vfs_node *hive_open_write(const char *path, uint32_t len)
{
    struct vfs_node *f;

    vfs_create(path, 1);
    f = vfs_open(path, VFS_O_WRITE);
    if (f && (f->size == 0 || ((uint64_t)len + HIVE_PAGE_SIZE - 1u) / HIVE_PAGE_SIZE <=
                                  ((uint64_t)f->size + HIVE_PAGE_SIZE - 1u) / HIVE_PAGE_SIZE))
        return f;
    if (f)
        vfs_close(f);
    if (vfs_unlink(path) == 0)
        vfs_create(path, 1);
    return vfs_open(path, VFS_O_WRITE);
}

/* Write all of the file at PATH and have the device hold it. */
static int hive_write_file(const char *path, const void *buf, uint32_t len)
{
    struct vfs_node *f = hive_open_write(path, len);
    int rc;

    if (!f)
        return -1;
    rc = hive_write_at(f, 0, len, buf);
    if (rc == 0)
        rc = vfs_flush(f);
    vfs_close(f);
    return rc == 0 ? 0 : -1;
}

/* What a copy holds may still be only in the device's cache, when the flush after it was
 * written failed: nothing that rests on it is written over before a flush has succeeded. */
static int hive_settle(const char *path, enum hive_copy copy)
{
    char at[HIVE_PATH_MAX];
    struct vfs_node *f;
    int rc;

    hive_copy_path(path, copy, at);
    f = vfs_open(at, VFS_O_WRITE);
    if (!f)
        return -1;
    rc = vfs_flush(f);
    vfs_close(f);
    return rc == 0 ? 0 : -1;
}

static uint32_t hive_pages_of(const hive_image_t *img)
{
    return (img->len + HIVE_PAGE_SIZE - 1u) / HIVE_PAGE_SIZE;
}

/* Whether page P of IMG is also the one read from a file. */
static int hive_page_same(const hive_image_t *img, const hive_image_t *file, uint32_t p)
{
    const uint32_t off = p * HIVE_PAGE_SIZE;

    return file->buf && file->have >= off + HIVE_PAGE_SIZE &&
           __builtin_memcmp(img->buf + off, file->buf + off, HIVE_PAGE_SIZE) == 0;
}

/* Make the file at PATH hold IMG and have the device hold it: the pages in which it
 * differs from FILE, which is what was read of it, or all of it when it has to grow. */
static int hive_write_over(const char *path, const hive_image_t *img, const hive_image_t *file)
{
    const uint32_t pages = hive_pages_of(img);
    uint32_t p, end, wrote = 0;
    struct vfs_node *f;
    int rc = 0;

    if (!file->buf || file->size < pages * HIVE_PAGE_SIZE) {
        end = hive_pages_for(img->len);
        return hive_write_file(path, img->buf, (end < img->pages ? end : img->pages) * HIVE_PAGE_SIZE);
    }
    f = vfs_open(path, VFS_O_WRITE);
    if (!f)
        return -1;
    for (p = 0; p < pages && rc == 0; p = end) {
        end = p + 1u;
        if (hive_page_same(img, file, p))
            continue;
        while (end < pages && !hive_page_same(img, file, end))
            end++;
        rc = hive_write_at(f, p * HIVE_PAGE_SIZE, (end - p) * HIVE_PAGE_SIZE, img->buf + p * HIVE_PAGE_SIZE);
        wrote = 1;
    }
    if (rc == 0 && wrote)
        rc = vfs_flush(f);
    vfs_close(f);
    return rc == 0 ? 0 : -1;
}

/* Write the journal at LOG, its pages behind its header, in one write so that the file is
 * in one piece. Whatever part of it a crash leaves: the header proves itself, and the
 * checksums and the number of the hive it makes prove the pages (hive_lay). */
static int hive_write_log(const char *path, hive_log_header_t *log)
{
    const uint32_t len = (1u + log->page_count) * HIVE_PAGE_SIZE;
    struct vfs_node *f = hive_open_write(path, len);
    int rc;

    if (!f)
        return -1;
    log->checksum = hive_log_sum(log);
    rc = hive_write_at(f, 0, len, log);
    if (rc == 0)
        rc = vfs_flush(f);
    vfs_close(f);
    return rc == 0 ? 0 : -1;
}

/* Say in a journal that the hive has its pages, so that it never goes over a hive file put
 * back by hand. Until the device has it the journal would only make the same hive again. */
static void hive_log_installed(const char *path)
{
    const uint32_t yes = 1u;
    struct vfs_node *f = vfs_open(path, VFS_O_WRITE);

    if (!f)
        return;
    (void)hive_write_at(f, (uint32_t)__builtin_offsetof(hive_log_header_t, installed), 4u, &yes);
    vfs_close(f);
}

/* ---- A file that cannot be read ---- */

#define HIVE_NOTE_MAGIC 0x55474552U     /* "REGU" in little-endian */
typedef struct {
    uint32_t magic;
    uint32_t files;         /* a bit for each enum hive_copy */
    uint32_t checksum;      /* CRC32 of the two above */
} hive_note_t;

/* The files that could not be read at the last start: none when that is not known. */
static uint32_t hive_note_read(const char *path)
{
    struct vfs_node *f = vfs_open(path, VFS_O_READ);
    hive_note_t note;
    int n;

    if (!f)
        return 0;
    n = vfs_read(f, 0, sizeof(note), (uint8_t *)&note);
    vfs_close(f);
    return n == (int)sizeof(note) && note.magic == HIVE_NOTE_MAGIC && note.checksum == kcrc32(&note, 8u) ? note.files
                                                                                                         : 0;
}

static void hive_note_write(const char *path, uint32_t files)
{
    hive_note_t note = { HIVE_NOTE_MAGIC, files, 0 };

    note.checksum = kcrc32(&note, 8u);
    if (files ? hive_write_file(path, &note, sizeof(note)) : vfs_unlink(path))
        klog(LOG_WARN, "hive", "'%s' could not be written", path);
}

/* Keep the files of SET under new names, those in FILES by renaming them: the number the
 * names end in, or 0 when that failed. The others are copied first, because a file
 * that reads again some day may make sense only with them. */
static uint32_t hive_set_aside(const hive_set_t *set, uint32_t files)
{
    char from[HIVE_PATH_MAX], to[HIVE_PATH_MAX];
    uint32_t n, c;

    for (n = 1u; n <= HIVE_KEPT_MAX; n++) {
        for (c = 0; c < HIVE_COPIES; c++) {
            hive_kept_path(set->path, (enum hive_copy)c, n, to);
            if (vfs_name_state(to) != VFS_NAME_ABSENT)
                break;
        }
        if (c == HIVE_COPIES)
            break;
    }
    if (n > HIVE_KEPT_MAX)
        return 0;
    for (c = 0; c < HIVE_COPIES; c++) {
        hive_kept_path(set->path, (enum hive_copy)c, n, to);
        if (!set->at[c].buf || hive_write_file(to, set->at[c].buf, set->at[c].have) == 0)
            continue;
        for (;; c--) {          /* part of a set is of no use: leave the number free */
            hive_kept_path(set->path, (enum hive_copy)c, n, to);
            if (set->at[c].buf)
                (void)vfs_unlink(to);
            if (c == 0)
                return 0;
        }
    }
    for (c = 0; c < HIVE_COPIES; c++) {
        if (!(files & (1u << c)))
            continue;
        hive_copy_path(set->path, (enum hive_copy)c, from);
        hive_kept_path(set->path, (enum hive_copy)c, n, to);
        if (vfs_rename(from, to) != 0)
            return 0;
        klog(LOG_ERROR, "hive", "'%s' could not be read at two starts; kept as '%s'", from, to);
    }
    return n;
}

static uint32_t hive_keep_unread(hive_set_t *set)
{
    char path[HIVE_PATH_MAX];
    uint32_t c, again, last, now = 0, n = 0;

    for (c = 0; c < HIVE_COPIES; c++)
        if (set->rc[c] == HIVE_UNREAD)
            now |= 1u << c;
    hive_path_with(set->path, HIVE_NOTE_SUFFIX, path);
    last = hive_note_read(path);
    again = now & last;
    if (again)
        n = hive_set_aside(set, again);
    if (n) {
        for (c = 0; c < HIVE_COPIES; c++)
            if (again & (1u << c))
                set->rc[c] = HIVE_NONE;
        now &= ~again;
    }
    if (now != last)
        hive_note_write(path, now);
    return n;
}

/* ---- The states a hive can be in ---- */

static const hive_log_header_t *hive_set_log(const hive_set_t *set, uint32_t copy)
{
    return set->rc[copy] == HIVE_WHOLE ? (const hive_log_header_t *)set->at[copy].buf : (const hive_log_header_t *)0;
}

static uint64_t hive_set_sequence(const hive_set_t *set, uint32_t copy)
{
    const hive_log_header_t *log = hive_set_log(set, copy);

    return log ? log->sequence : 0;
}

void hive_set_read(hive_set_t *set, const char *path, const char *name, uint32_t *kept)
{
    char at[HIVE_PATH_MAX];
    uint32_t c;

    __builtin_memset(set, 0, sizeof(*set));
    set->path = path;
    set->name = name;
    for (c = 0; c < HIVE_COPIES; c++) {
        hive_copy_path(path, (enum hive_copy)c, at);
        set->rc[c] = hive_read_bytes(at, &set->at[c]);
        if (set->rc[c] == HIVE_UNREAD && vfs_name_state(at) == VFS_NAME_ABSENT)
            set->rc[c] = HIVE_NONE;
    }
    if (kept)
        *kept = hive_keep_unread(set);
    for (c = HIVE_COPY_LOG1; c <= HIVE_COPY_LOG2; c++) {
        const hive_log_header_t *log = hive_set_log(set, c);

        if (log && (log->magic != HIVE_LOG_MAGIC || hive_log_sum(log) != log->checksum))
            set->rc[c] = HIVE_NONE;
        else if (log && log->version > HIVE_LOG_VERSION)
            set->rc[c] = HIVE_UNREAD;
        else if (log && !hive_log_fields_ok(log, set->at[c].have))
            set->rc[c] = HIVE_NONE;
    }
    set->newer = hive_set_sequence(set, HIVE_COPY_LOG1) > hive_set_sequence(set, HIVE_COPY_LOG2) ? HIVE_COPY_LOG1
                                                                                               : HIVE_COPY_LOG2;
    set->main_rc = set->rc[HIVE_COPY_MAIN];
    if (set->main_rc == HIVE_WHOLE)
        set->main_rc = hive_check(&set->at[HIVE_COPY_MAIN], path, name, 0);
    for (c = HIVE_COPY_MAIN; c <= HIVE_COPY_LOG2; c++)
        if (set->rc[c] == HIVE_UNREAD)
            set->unsure = 1;
    for (c = 0; c < HIVE_COPIES; c++)
        if (set->rc[c] == HIVE_NO_MEMORY)
            set->unsure = 1;
    if (set->main_rc == HIVE_UNREAD || set->main_rc == HIVE_NO_MEMORY)
        set->unsure = 1;
    set->bak_unsure = set->rc[HIVE_COPY_BAK] == HIVE_UNREAD;
}

void hive_set_free(hive_set_t *set)
{
    uint32_t c;

    for (c = 0; c < HIVE_COPIES; c++)
        hive_image_free(&set->at[c]);
}

/* IMG becomes what journal LOG makes of the file read into BASE, and proves whole. */
static int hive_lay(const hive_set_t *set, uint32_t copy, const hive_image_t *base, hive_image_t *img)
{
    const hive_log_header_t *log = hive_set_log(set, copy);
    int rc;

    img->pages = hive_pages_for(log->image_len);
    img->buf = (uint8_t *)pmm_alloc_run(img->pages);
    if (!img->buf)
        return HIVE_NO_MEMORY;
    __builtin_memset(img->buf, 0, (uint64_t)img->pages * HIVE_PAGE_SIZE);
    hive_log_lay(log, base->buf, base->buf ? base->have : 0, img->buf);
    img->have = img->pages * HIVE_PAGE_SIZE;
    rc = hive_check(img, set->path, set->name, 1);
    /* A crash can leave the new header over the pages of the entry before it, and those
     * may prove whole as well: they carry that entry's number. */
    if (rc == HIVE_WHOLE && hive_image_header(img)->sequence != log->sequence)
        rc = HIVE_NONE;
    if (rc != HIVE_WHOLE)
        hive_image_free(img);
    return rc;
}

/* Over a hive that is whole, only a journal that was made against it and never reached
 * it; then the hive; over a damaged hive, or the backup, whatever proves whole; then
 * the backup as it is. */
static const struct {
    uint8_t journal;    /* 0 for none, 1 for the newer one, 2 for the other */
    uint8_t base;       /* enum hive_copy */
    int8_t  whole;      /* the hive has to be whole, 1, or not, 0; -1 for either */
} s_states[] = {
    { 1, HIVE_COPY_MAIN, 1 }, { 2, HIVE_COPY_MAIN, 1 }, { 0, HIVE_COPY_MAIN, 1 },
    { 1, HIVE_COPY_MAIN, 0 }, { 1, HIVE_COPY_BAK, -1 }, { 2, HIVE_COPY_MAIN, 0 },
    { 2, HIVE_COPY_BAK, -1 }, { 0, HIVE_COPY_BAK, -1 },
};

int hive_set_next(hive_set_t *set, hive_image_t *img, enum hive_copy *from)
{
    const int whole = set->main_rc == HIVE_WHOLE;
    char path[HIVE_PATH_MAX];

    while (set->step < sizeof(s_states) / sizeof(s_states[0])) {
        const uint32_t step = set->step++, base = s_states[step].base;
        const uint32_t copy = s_states[step].journal == 2u ? (uint32_t)(HIVE_COPY_LOG1 + HIVE_COPY_LOG2) - set->newer
                                                           : set->newer;
        const hive_log_header_t *log = s_states[step].journal ? hive_set_log(set, copy) : (hive_log_header_t *)0;
        int rc = HIVE_WHOLE;

        if ((s_states[step].whole >= 0 && s_states[step].whole != whole) || (s_states[step].journal && !log))
            continue;
        if (log && s_states[step].whole == 1 &&
            (log->installed || log->base_checksum != hive_image_header(&set->at[base])->checksum))
            continue;
        hive_image_clear(img);
        *from = log ? (enum hive_copy)copy : (enum hive_copy)base;
        if (log) {
            rc = hive_lay(set, copy, &set->at[base], img);
        } else if (set->rc[base] != HIVE_WHOLE) {
            continue;
        } else {
            *img = set->at[base];
            img->borrowed = 1;
            hive_copy_path(set->path, *from, path);
            if (base == HIVE_COPY_BAK)
                rc = hive_check(img, path, set->name, 0);
        }
        if (rc == HIVE_WHOLE)
            return 0;
        /* With a backup that cannot be read this journal may make a newer state than any left. */
        if (rc == HIVE_NO_MEMORY || (log && (rc == HIVE_UNREAD || set->rc[base] == HIVE_UNREAD)))
            set->unsure = 1;
        else if (rc == HIVE_UNREAD)
            set->bak_unsure = 1;
    }
    return -1;
}

/* ---- Saving ---- */

/* Put in LOG the pages of IMG that the hive on the disk, or OLD, the last whole state, does not
 * have. Both, because the journal may be laid over either: over a hive that is
 * damaged, and over the backup, which gets OLD. All of them when the hive is made anew. */
static void hive_log_pages(hive_log_header_t *log, const hive_image_t *img, const hive_image_t *main,
                           const hive_image_t *old)
{
    const uint32_t pages = hive_pages_of(img);
    const int anew = !main->buf || main->size < pages * HIVE_PAGE_SIZE;
    uint32_t p;

    for (p = 0; p < pages; p++) {
        if (p != 0 && !anew && hive_page_same(img, main, p) &&
            (!old->buf || (p < hive_pages_of(old) && hive_page_same(img, old, p))))
            continue;
        log->page[log->page_count++] = (uint16_t)p;
        __builtin_memcpy((uint8_t *)log + log->page_count * HIVE_PAGE_SIZE, img->buf + p * HIVE_PAGE_SIZE,
                         HIVE_PAGE_SIZE);
    }
}

/* Put the last whole state in the backup; not over one that cannot be read. The save goes
 * on without it: its journal is on the device. */
static void hive_back_up(const hive_set_t *set, const hive_image_t *old)
{
    char path[HIVE_PATH_MAX];

    hive_copy_path(set->path, HIVE_COPY_BAK, path);
    if (set->rc[HIVE_COPY_BAK] == HIVE_UNREAD)
        klog(LOG_WARN, "hive", "Backup '%s' kept as it is", path);
    else if (hive_write_over(path, old, &set->at[HIVE_COPY_BAK]) != 0)
        klog(LOG_WARN, "hive", "Backup '%s' could not be written", path);
}

/* Write IMG over the files of SET, of which OLD, resting on FROM, is the last whole state
 * (no buffer: there is none). LOG has room for a journal of all of IMG. */
static int hive_set_save(hive_set_t *set, hive_image_t *img, const hive_image_t *old, enum hive_copy from,
                         hive_log_header_t *log)
{
    hive_header_t *hdr = hive_image_header(img);
    const int journal = from == HIVE_COPY_LOG1 || from == HIVE_COPY_LOG2;
    const uint32_t older = (uint32_t)(HIVE_COPY_LOG1 + HIVE_COPY_LOG2) - set->newer;
    const uint32_t to = journal ? (uint32_t)(HIVE_COPY_LOG1 + HIVE_COPY_LOG2) - from : older;
    char path[HIVE_PATH_MAX];
    uint64_t sequence = hive_set_sequence(set, set->newer);

    if (old->buf && hive_image_header(old)->sequence > sequence)
        sequence = hive_image_header(old)->sequence;
    hdr->sequence = sequence + 1u;
    hdr->checksum = hive_header_sum(hdr);
    __builtin_memset(img->buf + img->len, 0, (uint64_t)img->pages * HIVE_PAGE_SIZE - img->len);

    __builtin_memset(log, 0, sizeof(*log));
    log->magic = HIVE_LOG_MAGIC;
    log->version = HIVE_LOG_VERSION;
    log->sequence = hdr->sequence;
    log->base_checksum = set->at[HIVE_COPY_MAIN].buf ? hive_image_header(&set->at[HIVE_COPY_MAIN])->checksum : 0;
    log->image_len = img->len;
    hive_log_pages(log, img, &set->at[HIVE_COPY_MAIN], old);
    hive_copy_path(set->path, (enum hive_copy)to, path);
    if (hive_write_log(path, log) != 0) {
        klog(LOG_ERROR, "hive", "Journal write failed for '%s'", path);
        return -1;
    }
#ifdef KERNEL_TESTS
    if (s_stop_after_journal) {
        s_stop_after_journal = 0;
        return -1;
    }
#endif
    if (old->buf && from != HIVE_COPY_BAK)
        hive_back_up(set, old);
    if (hive_write_over(set->path, img, &set->at[HIVE_COPY_MAIN]) != 0) {
        klog(LOG_ERROR, "hive", "Write failed for '%s'", set->path);
        return -1;
    }
    hive_log_installed(path);
    return 0;
}

/* Whether the disk holds the keys and values of IMG already: there is nothing to write. */
static int hive_is_saved(const hive_image_t *img, const hive_image_t *main)
{
    return main->len == img->len && hive_image_header(main)->data_crc == hive_image_header(img)->data_crc &&
           __builtin_memcmp(main->buf + HIVE_HEADER_SIZE, img->buf + HIVE_HEADER_SIZE,
                            img->len - HIVE_HEADER_SIZE) == 0;
}

int hive_files_save(const char *path, const char *name, hive_image_t *img)
{
    const uint32_t room = 1u + hive_pages_of(img);
    hive_log_header_t *log = (hive_log_header_t *)pmm_alloc_run(room);
    enum hive_copy from = HIVE_COPY_MAIN;
    hive_image_t old;
    hive_set_t set;
    uint32_t c;
    int rc = -1, found;

    if (!log)
        return -1;
    hive_set_read(&set, path, name, (uint32_t *)0);
    found = hive_set_next(&set, &old, &from) == 0;
    if (!found)
        hive_image_clear(&old);
    if (set.unsure) {
        klog(LOG_ERROR, "hive", "'%s' or a journal of it cannot be read; not saved", path);
    } else {
        rc = 0;
        for (c = 0; c < HIVE_COPIES && found && rc == 0; c++)
            if (set.rc[c] == HIVE_WHOLE && (c == HIVE_COPY_MAIN || c == from || from != HIVE_COPY_MAIN))
                rc = hive_settle(path, (enum hive_copy)c);
        if (rc != 0)
            klog(LOG_ERROR, "hive", "The last save of '%s' cannot be finished; not saved", path);
        else if (!found || from != HIVE_COPY_MAIN || !hive_is_saved(img, &old))
            rc = hive_set_save(&set, img, &old, from, log);
    }
    if (found)
        hive_image_free(&old);
    hive_set_free(&set);
    pmm_free_run(log, room);
    return rc;
}
