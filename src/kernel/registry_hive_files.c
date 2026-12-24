/* ============================================================================
 * registry_hive_files.c -- how a hive is kept on the disk, and found again
 *
 * A save writes all of the hive to a journal and has the device hold it, then writes
 * the pages of the hive that change, its header last. It does so at once only when the
 * hive and a journal are both proved to hold the last state, or the file `.new` does and
 * what is newer than it reads twice alike as no state: whatever is written over, one of
 * them still does. Beside anything else it first writes all of the new state to a
 * file of its own, `.new`, and has the device hold it: nothing it writes over after that
 * can cost a state, whatever a read said of it. No save writes the backup; one an earlier
 * build wrote is still read, and a save that writes tries to delete it.
 *
 * A load makes a state of a journal, laid over the hive or the backup when an earlier
 * build wrote only some pages, and takes it only when the hive's own checksums prove
 * it. So a journal is never believed by itself, and none has to be cleared: one that
 * is cut short, or belongs to another hive file, makes nothing that is whole.
 * ============================================================================ */

#include "registry_hive_files.h"
#include "kernel/fs/vfs.h"
#include "kernel/kchecksum.h"
#include "kernel/klog.h"
#include "kernel/mm/heap.h"
#include "kernel/mm/pmm.h"

static const char *const s_suffix[HIVE_COPIES] = { "", ".log1", ".log2", ".bak", ".new" };

/* What a save's own file is called until all of it is on the device: no load reads it. */
#define HIVE_PART_SUFFIX ".new.part"

#define HIVE_NOTE_SUFFIX ".unread"
#define HIVE_KEPT_SUFFIX ".kept0"
#define HIVE_KEPT_MAX    9u
/* hive_set_writable: a file that proves nothing, neither ours nor another's, which is given
 * another name (hive_keep) before its name is written: kept, never written over or deleted. */
#define HIVE_ASIDE       1
#define HIVE_LONGEST_SUFFIX (sizeof(".log1" HIVE_KEPT_SUFFIX) - 1u)

#ifdef KERNEL_TESTS
static uint8_t s_stop_after_journal;

void registry_test_hive_stop_after_journal(void)
{
    s_stop_after_journal = 1;
}

static uint8_t s_new_no_memory;

void registry_test_hive_new_no_memory(void)
{
    s_new_no_memory = 1;
}

static uint32_t s_misread_in, s_misread_at;
static const uint8_t *s_misread_as;

void registry_test_hive_misread_as(const uint8_t *sector)
{
    s_misread_as = sector;
}

uint32_t registry_test_hive_misread(uint32_t nth, uint32_t at)
{
    const uint32_t left = s_misread_in;

    s_misread_in = nth;
    s_misread_at = at;
    return left;
}

static void (*s_before_body)(const char *path);
static void (*s_after_open)(const char *path);
static void (*s_between_reads)(const char *path);

void registry_test_hive_before_body(void (*fn)(const char *path))
{
    s_before_body = fn;
}

void registry_test_hive_after_open(void (*fn)(const char *path))
{
    s_after_open = fn;
}

void registry_test_hive_between_reads(void (*fn)(const char *path))
{
    s_between_reads = fn;
}
#define HIVE_WORK(what) registry_test_count_work(what)

/* Each page a read of a file reaches that an earlier read of it in the same image did not. */
static void hive_work_pages(uint32_t before, uint32_t after)
{
    uint32_t p;

    for (p = (before + HIVE_PAGE_SIZE - 1u) / HIVE_PAGE_SIZE; p < (after + HIVE_PAGE_SIZE - 1u) / HIVE_PAGE_SIZE; p++)
        HIVE_WORK(REG_WORK_HIVE_READ);
}
#define HIVE_WORK_PAGES(before, after) hive_work_pages(before, after)
#else
#define HIVE_WORK(what) ((void)0)
#define HIVE_WORK_PAGES(before, after) ((void)0)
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

/* The Nth name for keeping COPY. */
static void hive_kept_path(const char *path, enum hive_copy copy, uint32_t n, char *out)
{
    char base[HIVE_PATH_MAX];

    hive_copy_path(path, copy, base);
    hive_path_with(base, HIVE_KEPT_SUFFIX, out);
    out[hive_strlen(out) - 1u] = (char)('0' + n);
}

/* ---- Opens ---- */

/* An open file with the share slot it has: a program may have the same file open, and a
 * close that does not say which slot would give back the other's. */
typedef struct {
    struct vfs_node *node;
    int slot;
} hive_file_t;

/* 0; HIVE_NO_MEMORY when it is another's open of the file that refuses this one; else -1. */
static int hive_open(hive_file_t *f, const char *path, uint32_t flags)
{
    int err = 0;

    f->node = vfs_open_node(path, flags, &f->slot, &err, (int *)0);
    if (f->node)
        return 0;
    return err == VFS_OPEN_ESHARE || err == VFS_OPEN_ENOSLOT || err == VFS_OPEN_EDELETE ? HIVE_NO_MEMORY : -1;
}

static void hive_close(hive_file_t *f)
{
    (void)vfs_close_slot(f->node, f->slot);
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

uint32_t hive_log_sum(const hive_log_header_t *log)
{
    static const uint32_t magic = HIVE_LOG_MAGIC;
    static const uint64_t zero = 0;     /* the checksum and `installed` */
    const uint32_t at = (uint32_t)__builtin_offsetof(hive_log_header_t, checksum);
    uint32_t sum = hive_crc32(&magic, 4u);

    sum = kcrc32_cont(sum, (const uint8_t *)log + 4u, at - 4u);
    sum = kcrc32_cont(sum, &zero, 8u);
    return kcrc32_cont(sum, (const uint8_t *)log + at + 8u, HIVE_PAGE_SIZE - at - 8u);
}

/* Whether the fields of a journal header, its sum already proved, say it is another system's:
 * of a newer format, or of a hive larger than this system reads. */
static int hive_log_for_other(const hive_log_header_t *log)
{
    return log->version > HIVE_LOG_VERSION || log->image_len > HIVE_HEADER_SIZE + HIVE_MAX_DATA_SIZE ||
           log->page_count > HIVE_PAGES_MAX;
}

/* Whether the fields of a hive header, its sum already proved, say it is another system's: of a
 * newer format, larger than this system reads, or with more than its pools hold. */
static int hive_header_for_other(const hive_header_t *hdr)
{
    return hdr->version > HIVE_VERSION || hdr->data_size > HIVE_MAX_DATA_SIZE ||
           hdr->total_keys > REG_KEY_POOL_SIZE || hdr->total_values > REG_VALUE_POOL_SIZE;
}

/* Whether HDR proves itself a hive this system has to leave as it is. */
static int hive_header_is_other(const hive_header_t *hdr)
{
    return hdr->magic == HIVE_MAGIC && hive_header_for_other(hdr) && hive_header_sum(hdr) == hdr->checksum;
}

/* A file this system has to leave as it is, and with it every file of its hive (Q180): a hive of a
 * newer format, larger than it reads, or with more than its pools hold; a journal of a newer
 * format or of a larger hive; or a file whose first page is no hive and whose second page holds
 * such a hive, as a journal's entry does, whatever the header around it says. Only a header whose
 * sum proves it says so: one that does not is damage, not another system's file. A file whose
 * first page is a hive's header, and proves it, is judged by that alone: a hive's later pages are
 * its data. One that only begins as a hive does may be a journal with a byte changed. */
static int hive_not_ours(const hive_image_t *img)
{
    const hive_log_header_t *log = (const hive_log_header_t *)img->buf;

    if (!img->buf || img->have < HIVE_PAGE_SIZE)
        return 0;
    if (hive_header_is_other(hive_image_header(img)) ||
        (log->magic == HIVE_LOG_MAGIC && hive_log_for_other(log) && hive_log_sum(log) == log->checksum))
        return 1;
    return img->have >= 2u * HIVE_PAGE_SIZE &&
           hive_header_is_other((const hive_header_t *)(img->buf + HIVE_PAGE_SIZE)) &&
           !(log->magic == HIVE_MAGIC && hive_header_sum(hive_image_header(img)) == hive_image_header(img)->checksum);
}

/* How much of a file its first page says it uses; 0 when that page is not sound. The rest
 * is room to grow in, or is left of a longer journal. */
static uint32_t hive_used(const uint8_t *page)
{
    const hive_header_t *hdr = (const hive_header_t *)page;
    const hive_log_header_t *log = (const hive_log_header_t *)page;

    if (hdr->magic == HIVE_MAGIC && hive_header_sum(hdr) == hdr->checksum && hdr->data_size <= HIVE_MAX_DATA_SIZE)
        return HIVE_HEADER_SIZE + hdr->data_size;
    if (log->magic == HIVE_LOG_MAGIC && hive_log_sum(log) == log->checksum && log->page_count <= HIVE_PAGES_MAX)
        return (1u + log->page_count) * HIVE_PAGE_SIZE;
    return 0;
}

/* How much of a journal whose first page is PAGE and whose sound header says it is USED bytes
 * long holds its bytes: all of it but what lies past the hive's end in its last page, which a
 * save writes as zeros. */
static uint32_t hive_log_meaningful(const uint8_t *page, uint32_t used)
{
    const hive_log_header_t *log = (const hive_log_header_t *)page;
    uint32_t last;

    if (used == 0 || log->magic != HIVE_LOG_MAGIC || log->page_count == 0 || log->image_len <= HIVE_HEADER_SIZE ||
        log->image_len > HIVE_HEADER_SIZE + HIVE_MAX_DATA_SIZE)
        return used;
    last = log->page[log->page_count - 1u];
    if (last != (log->image_len - 1u) / HIVE_PAGE_SIZE)
        return used;
    return used - HIVE_PAGE_SIZE + (log->image_len - last * HIVE_PAGE_SIZE);
}

/* Read up to LEN bytes of F behind what IMG has, STEP at a time. The last read's result:
 * a read may stop early, and one of no bytes is the end. The file does not note it: a save writes
 * nothing, not that time either, before every read it needs has passed. */
static int hive_read_on(struct vfs_node *f, hive_image_t *img, uint32_t len, uint32_t step)
{
    int n = 1;

    while (img->have < len && n > 0) {
        n = vfs_read_quiet(f, img->have, step < len - img->have ? step : len - img->have, img->buf + img->have);
        if (n > 0) {
            HIVE_WORK_PAGES(img->have, img->have + (uint32_t)n);
            img->have += (uint32_t)n;
        }
    }
    return n;
}

/* The length of IMG's file, as far as a hive's 32-bit lengths go. */
static uint32_t hive_size32(const hive_image_t *img)
{
    return img->size > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)img->size;
}

/* Allocations refused so far. A file system says only that a read failed; when this has gone
 * up meanwhile, the file is not to blame. */
static uint64_t hive_refused(void)
{
    return heap_get_failures() + pmm_run_failures();
}

#define HIVE_READ_USED 0        /* as far as its proved header says it is in use, and to UPTO */
#define HIVE_READ_HEAD 1        /* its first two pages: a journal's header and its hive's */
#define HIVE_READ_ALL  2        /* to UPTO, or its end, and a page that does not read is a read that fails */

/* One read of the file at PATH, for hive_read_bytes alone: nothing is decided from it. */
static int hive_read_once(const char *path, hive_image_t *img, int mode, uint32_t upto)
{
    const uint64_t refused = hive_refused();
    uint32_t cap = 2u * HIVE_PAGE_SIZE + HIVE_MAX_DATA_SIZE, used = 0;
    int journal = 0, eof;
    uint8_t *head;
    hive_file_t f;
    int n;

    hive_image_clear(img);
    n = hive_open(&f, path, VFS_O_READ);
    if (n != 0)
        return hive_refused() == refused && n != HIVE_NO_MEMORY ? HIVE_UNREAD : HIVE_NO_MEMORY;
    img->opened = 1;
    img->size = f.node->size;
    if (cap > img->size)
        cap = (uint32_t)img->size;
    if (mode == HIVE_READ_ALL && upto != 0 &&
        ((uint64_t)upto + HIVE_PAGE_SIZE - 1u) / HIVE_PAGE_SIZE * HIVE_PAGE_SIZE < cap)
        cap = (uint32_t)(((uint64_t)upto + HIVE_PAGE_SIZE - 1u) / HIVE_PAGE_SIZE * HIVE_PAGE_SIZE);  /* no further */
    if (mode == HIVE_READ_HEAD && cap > 2u * HIVE_PAGE_SIZE)
        cap = 2u * HIVE_PAGE_SIZE;  /* the header, and the page a journal's hive begins in */
    if (cap < HIVE_PAGE_SIZE) {
        hive_close(&f);
        return HIVE_NONE;       /* no header: cut short when it was made */
    }
#ifdef KERNEL_TESTS
    if (s_after_open)
        s_after_open(path);         /* another changes the file while this one has it open */
#endif
    /* The first page, read once into a page of its own, says what the file is and how far it is
     * in use; the run for the rest is taken once that is known. A length bounds the read only
     * once its header's checksum proves it: a damaged header must not cut off pages a recovery
     * would use. The header is summed for this only when its length would leave part of the file
     * unread. An earlier build's entry of some pages may need a hive's pages past its length:
     * hive_set_reach reads them then. */
    head = (uint8_t *)kmalloc(HIVE_PAGE_SIZE);
    if (!head) {
        hive_close(&f);
        return HIVE_NO_MEMORY;
    }
    img->buf = head;
    n = hive_read_on(f.node, img, HIVE_PAGE_SIZE, HIVE_PAGE_SIZE);
    if (img->have >= HIVE_PAGE_SIZE) {
        const hive_header_t *hdr = (const hive_header_t *)img->buf;
        const hive_log_header_t *first = (const hive_log_header_t *)img->buf;
        uint32_t claim = 0;

        journal = first->magic == HIVE_LOG_MAGIC;
        if (journal && first->page_count <= HIVE_PAGES_MAX)
            claim = (first->page_count + 1u) * HIVE_PAGE_SIZE;
        else if (!journal && hdr->data_size <= HIVE_MAX_DATA_SIZE)
            claim = (HIVE_HEADER_SIZE + hdr->data_size + HIVE_PAGE_SIZE - 1u) / HIVE_PAGE_SIZE * HIVE_PAGE_SIZE;
        if (mode == HIVE_READ_USED && claim != 0 && claim < cap) {
            claim = hive_used(img->buf);
            /* Whose a file is that is no hive by its first page, its second may tell (hive_not_ours),
             * also when that first page claims no other. */
            if (claim != 0 && claim < 2u * HIVE_PAGE_SIZE && hdr->magic != HIVE_MAGIC)
                claim = 2u * HIVE_PAGE_SIZE;
            if (claim != 0 && claim < upto)
                claim = upto;
            claim = (claim + HIVE_PAGE_SIZE - 1u) / HIVE_PAGE_SIZE * HIVE_PAGE_SIZE;
            if (claim != 0 && claim < cap)
                cap = claim;
        }
    }
    img->pages = (cap + HIVE_PAGE_SIZE - 1u) / HIVE_PAGE_SIZE;
    img->buf = (uint8_t *)pmm_alloc_run(img->pages);
    if (img->buf)
        __builtin_memcpy(img->buf, head, img->have);
    kfree(head);
    if (!img->buf) {
        img->pages = 0;
        img->have = 0;
        hive_close(&f);
        return HIVE_NO_MEMORY;
    }
#ifdef KERNEL_TESTS
    for (used = 0; used < img->pages; used++)
        HIVE_WORK(REG_WORK_READ_PAGES);
    used = 0;
#endif
    if (n >= 0)
        n = hive_read_on(f.node, img, cap, cap);
    eof = n >= 0 && img->have < cap;    /* it ended before the length it had when it opened */
    if (n < 0 && mode != HIVE_READ_ALL) {   /* a bad place that is not in use does no harm */
        if (img->have < HIVE_PAGE_SIZE)
            (void)hive_read_on(f.node, img, HIVE_PAGE_SIZE, HIVE_PAGE_SIZE);
        if (img->have >= HIVE_PAGE_SIZE && cap >= 2u * HIVE_PAGE_SIZE)  /* it may tell whose the file is */
            (void)hive_read_on(f.node, img, 2u * HIVE_PAGE_SIZE, HIVE_PAGE_SIZE);
        if (img->have >= HIVE_PAGE_SIZE)
            used = hive_used(img->buf);
        /* A journal of no pages is not read until the page that tells whose it is has been. */
        if (used != 0 && used < 2u * HIVE_PAGE_SIZE && ((const hive_header_t *)img->buf)->magic != HIVE_MAGIC)
            used = 2u * HIVE_PAGE_SIZE;
        if (used > cap)
            used = cap;
        (void)hive_read_on(f.node, img, used, HIVE_PAGE_SIZE);
        const uint32_t mean = journal && used != 0 && img->have < used ? hive_log_meaningful(img->buf, used) : 0;

        if (mean != 0 && mean <= img->have + HIVE_PAGE_SIZE) {
            img->have -= img->have % HIVE_PAGE_SIZE;    /* the last page again, only its own bytes */
            (void)hive_read_on(f.node, img, mean, HIVE_PAGE_SIZE);
            if (img->have >= mean) {
                __builtin_memset(img->buf + img->have, 0, used - img->have);
                img->have = used;
            }
        }
        if ((used != 0 && img->have >= used) || hive_not_ours(img))
            n = 0;                  /* of a file that is not ours the header says enough */
    }
    if (eof)
        n = -1;                     /* not the file it was: unread, never one too short to be one */
    hive_close(&f);
#ifdef KERNEL_TESTS
    for (used = 0; journal && used < img->have; used += HIVE_PAGE_SIZE)
        HIVE_WORK(REG_WORK_JOURNAL_PAGE);
#else
    (void)journal;
#endif
    __builtin_memset(img->buf + img->have, 0, (uint64_t)img->pages * HIVE_PAGE_SIZE - img->have);
#ifdef KERNEL_TESTS
    if (img->have != 0 && s_misread_in != 0 && --s_misread_in == 0) {
        if (s_misread_as && img->have >= 512u)
            __builtin_memcpy(img->buf, s_misread_as, 512u);
        else
            img->buf[s_misread_at < img->have ? s_misread_at : img->have - 1u] ^= 0x5Au;
    }
#endif
    if (n >= 0 && img->have >= HIVE_PAGE_SIZE)
        return HIVE_WHOLE;
    if (n >= 0 || img->have < HIVE_PAGE_SIZE) {
        hive_image_free(img);
        if (n >= 0)
            return HIVE_NONE;
    }
    /* What could not all be read keeps its first page: a header that proves itself still says
     * which save it is of. */
    return hive_refused() == refused ? HIVE_UNREAD : HIVE_NO_MEMORY;
}

#define HIVE_READS_MAX 4u       /* one that went wrong costs at most two more than the two always made */

/* Read the file at PATH as MODE says, as much of it as the longest one can hold: WHOLE when its
 * bytes are in IMG, with nothing said about them. One that does not open is UNREAD, whatever
 * the reason, but for want of memory or while another has it open.
 *
 * This is the one reader of a hive's files, and everything a start or a save decides comes from
 * it, so it answers only with what two reads in a row gave alike, in length and in every byte: a
 * read that went wrong once, by a byte or by a whole sector that was right before, decides
 * nothing. A file that keeps reading differently is UNREAD, which holds the hive. */
static int hive_read_bytes(const char *path, hive_image_t *img, int mode, uint32_t upto)
{
    hive_image_t again;
    int rc = hive_read_once(path, img, mode, upto), next;
    uint32_t reads;

    for (reads = 1; reads < HIVE_READS_MAX && (rc == HIVE_WHOLE || rc == HIVE_NONE); reads++) {
#ifdef KERNEL_TESTS
        if (s_between_reads)
            s_between_reads(path);
#endif
        next = hive_read_once(path, &again, mode, upto);
        again.opened |= img->opened;    /* once seen, it was there: hive_set_read */
        if (next == rc && !again.buf == !img->buf && again.size == img->size && again.have == img->have &&
            (!img->buf || __builtin_memcmp(again.buf, img->buf, img->have) == 0)) {
            hive_image_free(&again);
            return rc;
        }
        hive_image_free(img);
        *img = again;               /* the later one, to be confirmed in its turn */
        rc = next;
    }
    return rc == HIVE_WHOLE || rc == HIVE_NONE ? HIVE_UNREAD : rc;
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
    /* Told by its header alone, before any field is judged as damage: passed over, and kept for
     * the system it is of (Q180). */
    if (hdr->version > HIVE_VERSION) {
        klog(LOG_WARN, "hive", "'%s' is of hive version %u, newer than this system reads", path,
             (uint64_t)hdr->version);
        return HIVE_UNREAD;
    }
    if (hive_header_for_other(hdr)) {
        klog(LOG_WARN, "hive", "'%s' holds %u bytes, %u keys and %u values, more than this system has room for",
             path, (uint64_t)hdr->data_size, (uint64_t)hdr->total_keys, (uint64_t)hdr->total_values);
        img->too_large = 1;
        return HIVE_UNREAD;
    }
    if (!hive_header_fields_ok(hdr))
        return HIVE_NONE;
    if (hdr->data_size > img->have - HIVE_HEADER_SIZE)
        return HIVE_NONE;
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
    int rc = hive_read_bytes(path, img, HIVE_READ_USED, 0);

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
static int hive_open_write(hive_file_t *f, const char *path, uint32_t len)
{
    vfs_create(path, 1);
    if (hive_open(f, path, VFS_O_WRITE) == 0) {
        if (f->node->size == 0 || ((uint64_t)len + HIVE_PAGE_SIZE - 1u) / HIVE_PAGE_SIZE <=
                                      ((uint64_t)f->node->size + HIVE_PAGE_SIZE - 1u) / HIVE_PAGE_SIZE)
            return 0;
        hive_close(f);
    }
    if (vfs_unlink(path) == 0)
        vfs_create(path, 1);
    return hive_open(f, path, VFS_O_WRITE);
}

/* Write all of the file at PATH and have the device hold it. */
static int hive_write_file(const char *path, const void *buf, uint32_t len)
{
    hive_file_t f;
    int rc;

    if (hive_open_write(&f, path, len) != 0)
        return -1;
    rc = hive_write_at(f.node, 0, len, buf);
    if (rc == 0)
        rc = vfs_flush(f.node);
    hive_close(&f);
    return rc == 0 ? 0 : -1;
}

/* Write the header page of a hive at F, once the device holds the rest: a hive whose header
 * proves itself then has every page that header was written with. */
static int hive_write_header(hive_file_t *f, const uint8_t *page)
{
    int rc = vfs_flush(f->node);

    if (rc == 0)
        rc = hive_write_at(f->node, 0, HIVE_PAGE_SIZE, page);
    if (rc == 0)
        rc = vfs_flush(f->node);
    return rc;
}

/* What a copy holds may still be only in the device's cache, when the flush after it was
 * written failed: nothing that rests on it is written over before a flush has succeeded. */
static int hive_settle(const char *path, enum hive_copy copy)
{
    char at[HIVE_PATH_MAX];
    hive_file_t f;
    int rc;

    hive_copy_path(path, copy, at);
    if (hive_open(&f, at, VFS_O_WRITE) != 0)
        return -1;
    rc = vfs_flush(f.node);
    hive_close(&f);
    return rc == 0 ? 0 : -1;
}

static uint32_t hive_pages_of(const hive_image_t *img)
{
    return (img->len + HIVE_PAGE_SIZE - 1u) / HIVE_PAGE_SIZE;
}

/* Whether page P of IMG is also the one read from a file, in the bytes its hive holds: what lies
 * past the end of a hive is no part of it, and need not have read. */
static int hive_page_same(const hive_image_t *img, const hive_image_t *file, uint32_t p)
{
    const uint32_t off = p * HIVE_PAGE_SIZE;
    const uint32_t n = img->len - off < HIVE_PAGE_SIZE ? img->len - off : HIVE_PAGE_SIZE;

    HIVE_WORK(REG_WORK_PAGE_COMPARE);
    return file->buf && file->have >= off + n && __builtin_memcmp(img->buf + off, file->buf + off, n) == 0;
}

/* Mark in SAME[] each page of IMG the hive read into MAIN has already, comparing each page once;
 * the header, which every save writes, is never the same. Whether MAIN holds the keys and
 * values of IMG: then a save has nothing to write. */
static int hive_compare(hive_image_t *img, const hive_image_t *main, uint8_t *same)
{
    const uint32_t pages = hive_pages_of(img);
    int equal = main->len == img->len && hive_image_header(main)->data_crc == hive_image_header(img)->data_crc;
    uint32_t p;

    __builtin_memset(img->buf + img->len, 0, (uint64_t)img->pages * HIVE_PAGE_SIZE - img->len);
    same[0] = 0;
    for (p = 1u; p < pages; p++) {
        same[p] = (uint8_t)hive_page_same(img, main, p);
        if (!same[p])
            equal = 0;
    }
    return equal;
}

/* Make the file at PATH hold IMG and have the device hold it: the pages in which it
 * differs from FILE, which is what was read of it, or all of it when it has to grow. SAME,
 * unless NULL, says that of each page already. */
static int hive_write_over(const char *path, const hive_image_t *img, const hive_image_t *file,
                           const uint8_t *same)
{
    const uint32_t pages = hive_pages_of(img);
    uint32_t p, end, wrote = 0;
    hive_file_t f;
    int rc = 0;

    if (!file->buf || file->size < pages * HIVE_PAGE_SIZE) {
        static const uint8_t none[HIVE_PAGE_SIZE];
        const uint32_t len = (hive_pages_for(img->len) < img->pages ? hive_pages_for(img->len) : img->pages) *
                             HIVE_PAGE_SIZE;

        if (hive_open_write(&f, path, len) != 0)
            return -1;
        rc = hive_write_at(f.node, 0, HIVE_PAGE_SIZE, none);     /* no header until the rest is there */
        if (rc == 0 && len > HIVE_PAGE_SIZE)
            rc = hive_write_at(f.node, HIVE_PAGE_SIZE, len - HIVE_PAGE_SIZE, img->buf + HIVE_PAGE_SIZE);
        if (rc == 0)
            rc = hive_write_header(&f, img->buf);
        hive_close(&f);
        return rc == 0 ? 0 : -1;
    }
    if (hive_open(&f, path, VFS_O_WRITE) != 0)
        return -1;
    for (p = 1u; p < pages && rc == 0; p = end + 1u) {     /* page END is known the same */
        end = p;
        if (same ? same[p] : hive_page_same(img, file, p))
            continue;
        end = p + 1u;
        while (end < pages && !(same ? same[end] : hive_page_same(img, file, end)))
            end++;
        rc = hive_write_at(f.node, p * HIVE_PAGE_SIZE, (end - p) * HIVE_PAGE_SIZE, img->buf + p * HIVE_PAGE_SIZE);
        wrote = 1;
    }
    if (rc == 0 && (same ? !same[0] : !hive_page_same(img, file, 0)))
        rc = hive_write_header(&f, img->buf);
    else if (rc == 0 && wrote)
        rc = vfs_flush(f.node);
    hive_close(&f);
    return rc == 0 ? 0 : -1;
}

/* Write the journal at LOG, its pages behind its header, in one write so that the file is
 * in one piece. Whatever part of it a crash leaves: the header proves itself, and the
 * checksums and the number of the hive it makes prove the pages (hive_lay). */
static int hive_write_log(const char *path, hive_log_header_t *log)
{
    const uint32_t len = (1u + log->page_count) * HIVE_PAGE_SIZE;
    hive_file_t f;
    int rc;

    if (hive_open_write(&f, path, len) != 0)
        return -1;
    log->checksum = hive_log_sum(log);
    rc = hive_write_at(f.node, 0, len, log);
    if (rc == 0)
        rc = vfs_flush(f.node);
    hive_close(&f);
    return rc == 0 ? 0 : -1;
}

/* ---- A file that cannot be read ---- */

#define HIVE_NOTE_MAGIC 0x55474552U     /* "REGU" in little-endian */
typedef struct {
    uint32_t magic;
    uint32_t files;         /* not read at the last start: a bit for each enum hive_copy */
    uint32_t checksum;      /* CRC32 of the two above */
} hive_note_t;

static uint32_t hive_note_sum(const hive_note_t *note)
{
    return kcrc32(note, (uint32_t)__builtin_offsetof(hive_note_t, checksum));
}

/* What one read of the note says: hive_note_read. */
static int hive_note_read_once(const char *path, hive_note_t *note)
{
    hive_file_t f;
    int n = -1;

    __builtin_memset(note, 0, sizeof(*note));
    if (hive_open(&f, path, VFS_O_READ) != 0)
        return vfs_name_state(path) == VFS_NAME_ABSENT ? 0 : -1;
    n = vfs_read_quiet(f.node, 0, sizeof(*note), (uint8_t *)note);
    hive_close(&f);
    if (n == (int)sizeof(*note) && note->magic == HIVE_NOTE_MAGIC &&
        note->checksum == hive_note_sum(note))
        return 0;
    __builtin_memset(note, 0, sizeof(*note));
    return -1;
}

/* What the last start noted, in NOTE: 0, or -1 with nothing in it when a note is there that
 * does not say. A file gets another name on the strength of it, so it answers only with what two
 * reads in a row gave alike, as hive_read_bytes does. */
static int hive_note_read(const char *path, hive_note_t *note)
{
    hive_note_t before;
    int rc = hive_note_read_once(path, note), was;
    uint32_t reads;

    for (reads = 1; reads < HIVE_READS_MAX; reads++) {
        before = *note;
        was = rc;
        rc = hive_note_read_once(path, note);
        if (rc == was && __builtin_memcmp(&before, note, sizeof(before)) == 0)
            return rc;
    }
    __builtin_memset(note, 0, sizeof(*note));
    return -1;
}

/* A note of no files is written too, and then deleted: a delete alone may not be on the
 * device at a crash. */
static int hive_note_write(const char *path, hive_note_t *note)
{
    int rc;

    note->magic = HIVE_NOTE_MAGIC;
    note->checksum = hive_note_sum(note);
    rc = hive_write_file(path, note, sizeof(*note));
    if (note->files == 0)
        rc &= vfs_unlink(path);
    if (rc != 0)
        klog(LOG_WARN, "hive", "'%s' could not be written", path);
    return rc;
}

/* The number of the first free name to keep file COPY of the hive at PATH under. 0 when all are
 * taken or the folder fails. */
static uint32_t hive_keep_name(const char *path, enum hive_copy copy)
{
    char to[HIVE_PATH_MAX];
    int state = VFS_NAME_PRESENT;
    uint32_t n = 0;

    while (state == VFS_NAME_PRESENT && ++n <= HIVE_KEPT_MAX) {
        hive_kept_path(path, copy, n, to);
        state = vfs_name_state(to);
    }
    if (state == VFS_NAME_ABSENT)
        return n;
    hive_copy_path(path, copy, to);
    klog(LOG_ERROR, "hive", "'%s' has to be kept, and there is no other name for it", to);
    return 0;
}

/* Give file COPY of the hive at PATH the name of number N, for a person to look at: N. 0, with
 * the file where it was, when N is 0 or the folder fails. */
static uint32_t hive_keep(const char *path, enum hive_copy copy, uint32_t n)
{
    char from[HIVE_PATH_MAX], to[HIVE_PATH_MAX];

    if (n == 0)
        return 0;
    hive_kept_path(path, copy, n, to);
    hive_copy_path(path, copy, from);
    if (vfs_rename(from, to) != 0) {
        klog(LOG_ERROR, "hive", "'%s' has to be kept, and could not get another name", from);
        return 0;
    }
    klog(LOG_WARN, "hive", "'%s' is kept as '%s'", from, to);
    return n;
}

static uint32_t hive_unread_files(const hive_set_t *set)
{
    uint32_t c, files = 0;

    for (c = 0; c < HIVE_COPIES; c++)
        if (set->rc[c] == HIVE_UNREAD)
            files |= 1u << c;
    return files;
}

/* A file that cannot be read, now and at the last start, gets another name, so that the hive
 * can be saved again: the number of the last one's, or 0. Each is renamed on its own, in one
 * step: no other file is needed to make sense of it, because one that is lost costs no save
 * that was finished. */
static uint32_t hive_keep_unread(hive_set_t *set)
{
    const uint64_t refused = hive_refused();
    char path[HIVE_PATH_MAX];
    hive_note_t note;
    uint32_t c, last, kept = 0;
    int noted;

    hive_path_with(set->path, HIVE_NOTE_SUFFIX, path);
    noted = hive_note_read(path, &note);
    if (noted != 0 && hive_refused() != refused)
        return 0;                   /* no memory to read it: it stays for the next start */
    last = note.files;
    for (c = 0; c < HIVE_COPIES; c++) {
        uint32_t n = 0;

        if (set->rc[c] == HIVE_UNREAD && (last & (1u << c)))
            n = hive_keep(set->path, (enum hive_copy)c, hive_keep_name(set->path, (enum hive_copy)c));
        if (n != 0) {
            set->rc[c] = HIVE_NONE;
            kept = n;
        }
    }
    note.files = hive_unread_files(set);
    if (note.files != last || noted != 0)
        (void)hive_note_write(path, &note);
    return kept;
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

/* Whether LOG holds every page of its hive, so what it makes does not depend on the file under
 * it; an entry of some pages, from an earlier build, needs the hive under it. */
static int hive_log_complete(const hive_log_header_t *log)
{
    return log->page_count == (log->image_len + HIVE_PAGE_SIZE - 1u) / HIVE_PAGE_SIZE;
}

/* Whether the backup is one no save deletes: not read, for want of memory or a program having it
 * open too, or not for this system. */
static int hive_bak_kept(const hive_set_t *set)
{
    return set->rc[HIVE_COPY_BAK] == HIVE_UNREAD || set->rc[HIVE_COPY_BAK] == HIVE_NO_MEMORY ||
           hive_not_ours(&set->at[HIVE_COPY_BAK]);
}

/* The number of the save the journal read into IMG is of, its header proving itself: its first
 * page is kept when a page behind it does not read, which takes nothing from what the header
 * says. 0 for none, or for a number no save writes. */
static uint64_t hive_log_number(const hive_image_t *img, int rc)
{
    const hive_log_header_t *log = (const hive_log_header_t *)img->buf;

    if (!log || img->have < HIVE_PAGE_SIZE || log->sequence > HIVE_SEQUENCE_MAX)
        return 0;
    if (rc != HIVE_WHOLE && (log->magic != HIVE_LOG_MAGIC || hive_log_sum(log) != log->checksum))
        return 0;                           /* a whole one's header is proved already */
    return log->sequence;
}

/* Whether HDR is a hive header this system wrote: its magic, its sum, and fields it reads. */
static int hive_header_ours(const hive_header_t *hdr)
{
    return hdr->magic == HIVE_MAGIC && hive_header_sum(hdr) == hdr->checksum && !hive_header_for_other(hdr) &&
           hive_header_fields_ok(hdr);
}

/* The reader's verdict, at a save, on a file of the set whose own header proves nothing (rc NONE)
 * and that is not another system's (hive_not_ours, which holds the hive): a journal a crash tore,
 * or a file no one can say whose. By the pages read of it, alike in two reads (hive_read_bytes):
 * - a hive this system made in the page its hive would be in (a torn journal of ours), or an
 *   empty file: PROVED, and a save may write over it;
 * - anything else proves nothing: a save gives a journal another name before its first write
 *   (hive_set_save_writable) and leaves a backup where it is, so nothing in it is lost. */
static void hive_set_damaged(hive_set_t *set, uint32_t c)
{
    const uint32_t at = c == HIVE_COPY_BAK ? 0 : HIVE_PAGE_SIZE;
    const hive_image_t *was = &set->at[c];

    if (was->buf ? was->have >= at + HIVE_PAGE_SIZE && hive_header_ours((const hive_header_t *)(was->buf + at))
                 : was->size == 0)
        set->proved |= (uint8_t)(1u << c);
}

/* The number the journal C goes by among the two: 0 for one no save writes, which never stands
 * before a journal that is one. */
static uint64_t hive_log_order(const hive_set_t *set, uint32_t c)
{
    const uint64_t sequence = hive_set_sequence(set, c);

    return sequence <= HIVE_SEQUENCE_MAX ? sequence : 0;
}

/* The number of the save journal C of SET says was finished, 0 for none. */
static uint64_t hive_set_done(const hive_set_t *set, uint32_t c)
{
    const uint64_t number = hive_log_number(&set->at[c], set->rc[c]);

    return number != 0 && hive_log_marked((const hive_log_header_t *)set->at[c].buf) ? number : 0;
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
        /* A save reads the body of a journal or backup only when it comes to need it; a start
         * reads all, so that a file that does not read at two starts is set aside. */
        const int mode = !kept && c != HIVE_COPY_MAIN ? HIVE_READ_HEAD : HIVE_READ_USED;

        set->rc[c] = hive_read_bytes(at, &set->at[c], mode, 0);
        if (set->rc[c] == HIVE_UNREAD || set->rc[c] == HIVE_NO_MEMORY) {
            const uint64_t refused = hive_refused();
            const int state = vfs_name_state(at);

            /* One that opened and went away since is not a file that was never there. */
            if (state == VFS_NAME_ABSENT && !set->at[c].opened) {
                set->rc[c] = HIVE_NONE;
                set->absent |= 1u << c;
            } else if (state == VFS_NAME_PRESENT && !set->at[c].opened) {
                /* It did not open, and is there: the listing that hid it was read wrong. */
                set->rc[c] = hive_read_bytes(at, &set->at[c], mode, 0);
            } else if (state == VFS_NAME_UNKNOWN && hive_refused() != refused) {
                set->rc[c] = HIVE_NO_MEMORY;    /* the folder was not read for want of memory */
            }
        }
        if (!kept && c != HIVE_COPY_MAIN && set->rc[c] == HIVE_WHOLE)
            set->part |= 1u << c;
    }
    if (kept)
        *kept = hive_keep_unread(set);
    for (c = 0; c < HIVE_COPIES; c++)       /* one rule, at a save and at a start, whatever name it has */
        if (set->rc[c] == HIVE_WHOLE && hive_not_ours(&set->at[c]))
            set->rc[c] = HIVE_UNREAD;   /* another system's, at any header: the hive is held */
    for (c = HIVE_COPY_LOG1; c < HIVE_COPIES; c++) {
        const hive_log_header_t *log = c == HIVE_COPY_BAK ? (hive_log_header_t *)0 : hive_set_log(set, c);

        if (log && (log->magic != HIVE_LOG_MAGIC || hive_log_sum(log) != log->checksum))
            set->rc[c] = HIVE_NONE;
        else if (log && !hive_log_fields_ok(log, set->part & (1u << c) ? hive_size32(&set->at[c]) : set->at[c].have))
            set->rc[c] = HIVE_NONE;     /* of a first page alone, the length of the file */
        else if (log && c == HIVE_COPY_NEW && !hive_log_complete(log))
            set->rc[c] = HIVE_NONE;     /* no save writes such a one */
    }
    for (c = HIVE_COPY_LOG1; c < HIVE_COPIES && !kept; c++)    /* a save writes over or beside it */
        if (set->rc[c] == HIVE_NONE && !(set->absent & (1u << c)))
            hive_set_damaged(set, c);
    set->newer = hive_log_order(set, HIVE_COPY_LOG1) > hive_log_order(set, HIVE_COPY_LOG2) ? HIVE_COPY_LOG1
                                                                                         : HIVE_COPY_LOG2;
    set->main_rc = set->rc[HIVE_COPY_MAIN];
    if (set->main_rc == HIVE_WHOLE)
        set->main_rc = hive_check(&set->at[HIVE_COPY_MAIN], path, name, 0);
    for (c = HIVE_COPY_LOG1; c <= HIVE_COPY_LOG2; c++) {
        const uint64_t done = hive_set_done(set, c);

        if (done > set->done)
            set->done = done;
    }
    for (c = 0; c < HIVE_COPIES; c++)       /* a backup not read may be newer than every other copy */
        if (set->rc[c] == HIVE_UNREAD || set->rc[c] == HIVE_NO_MEMORY)
            set->unsure = 1;
    if (set->main_rc == HIVE_UNREAD || set->main_rc == HIVE_NO_MEMORY)
        set->unsure = 1;
    /* A hive that is whole is never older than its backup, which no save writes; any other may be. */
    if (set->main_rc != HIVE_WHOLE && hive_bak_kept(set))
        set->unsure = 1;
}

/* Note in the journal COPY, and in its header LOG, that the hive file has what it holds, or a
 * later save. The whole page is written, from LOG, which this save made or two reads gave alike:
 * a write of the mark alone has the file system read the rest of its sector, and one read gone
 * wrong would then be written back over the journal. */
static int hive_log_installed(const char *hive, uint32_t copy, hive_log_header_t *log)
{
    char path[HIVE_PATH_MAX];
    hive_file_t f;
    int rc;

    hive_copy_path(hive, (enum hive_copy)copy, path);
    if (hive_open(&f, path, VFS_O_WRITE) != 0)
        return -1;
    log->installed = HIVE_LOG_INSTALLED;        /* outside its sum */
    rc = hive_write_at(f.node, 0, HIVE_PAGE_SIZE, log);
    if (rc == 0)
        rc = vfs_flush(f.node);
    hive_close(&f);
    if (rc != 0)
        log->installed = 0;
    return rc == 0 ? 0 : -1;
}

static int hive_set_writable(hive_set_t *set, uint32_t c);

int hive_set_installed(hive_set_t *set)
{
    const uint64_t done = hive_image_header(&set->at[HIVE_COPY_MAIN])->sequence;
    uint32_t i, copy;
    int rc = 0;

    /* A mark is a write: every journal to be marked is asked of the rule before any mark goes on
     * (Q180). One another system's, or that cannot be read, holds the hive: -2, not a failure a
     * later try may finish. A set held for a copy that did not read marks nothing either: a held
     * hive's files are all left as they are. */
    if (set->unsure)
        return -2;
    for (i = 0, copy = set->newer; i < 2u; i++, copy = (uint32_t)(HIVE_COPY_LOG1 + HIVE_COPY_LOG2) - copy) {
        const hive_log_header_t *log = hive_set_log(set, copy);

        if (log && !hive_log_marked(log) && log->sequence <= done && hive_set_writable(set, copy) != 0) {
            set->unsure = 1;
            return -2;
        }
    }
    /* The newest first: while it has no mark, the one before may be what is loaded. */
    for (i = 0, copy = set->newer; i < 2u && rc == 0; i++, copy = (uint32_t)(HIVE_COPY_LOG1 + HIVE_COPY_LOG2) - copy) {
        hive_log_header_t *log = (hive_log_header_t *)hive_set_log(set, copy);

        if (log && !hive_log_marked(log) && log->sequence <= done)
            rc = hive_log_installed(set->path, copy, log);
    }
    return rc;
}

void hive_set_free(hive_set_t *set)
{
    uint32_t c;

    for (c = 0; c < HIVE_COPIES; c++)
        hive_image_free(&set->at[c]);
}

/* Read the rest of copy C of SET, of which only the first page is read: WHOLE, or UNREAD or
 * NO_MEMORY, which leave SET unsure. A file whose first page read and proved itself before is
 * not known to be the same file once that page differs, it is gone or shorter, or its entry no
 * longer fits it: UNREAD, never NONE, which would let a save write over or delete it. */
static int hive_set_body(hive_set_t *set, uint32_t c)
{
    char at[HIVE_PATH_MAX];
    hive_image_t img;
    int rc;

    if (!(set->part & (1u << c)))
        return set->rc[c];
    set->part &= (uint8_t)~(1u << c);
    hive_copy_path(set->path, (enum hive_copy)c, at);
#ifdef KERNEL_TESTS
    if (s_before_body)
        s_before_body(at);          /* another changes the file between the two reads */
#endif
    /* as far as it was read before, also where its header claims less */
    rc = hive_read_bytes(at, &img, HIVE_READ_USED, set->at[c].have);
    if (rc == HIVE_NONE || (rc == HIVE_WHOLE && (img.size != set->at[c].size || img.have < set->at[c].have ||
                                                 __builtin_memcmp(img.buf, set->at[c].buf, set->at[c].have) != 0)))
        rc = HIVE_UNREAD;           /* every page first read, the two a set's reader takes, alike */
    if (rc == HIVE_WHOLE && c != HIVE_COPY_BAK &&
        !hive_log_fields_ok((const hive_log_header_t *)img.buf, img.have))
        rc = HIVE_UNREAD;
    hive_image_free(&set->at[c]);
    if (rc == HIVE_WHOLE)
        set->at[c] = img;
    else
        hive_image_free(&img);
    set->rc[c] = rc;
    if (rc == HIVE_UNREAD || rc == HIVE_NO_MEMORY)
        set->unsure = 1;
    return rc;
}

/* Have copy C of SET read to its end, as an entry of some pages LOG makes over it needs: one an
 * earlier build made may take pages past the length its hive has now. WHOLE, or UNREAD or
 * NO_MEMORY, which leave SET unsure: the file is not the one read before. */
static int hive_set_reach(hive_set_t *set, uint32_t c, const hive_log_header_t *log)
{
    hive_image_t *was = &set->at[c];
    char at[HIVE_PATH_MAX];
    hive_image_t img;
    int rc;

    if (was->have >= log->image_len || was->have >= was->size)
        return HIVE_WHOLE;
    hive_copy_path(set->path, (enum hive_copy)c, at);
    rc = hive_read_bytes(at, &img, HIVE_READ_ALL, log->image_len);
    if (rc == HIVE_NONE || (rc == HIVE_WHOLE && (img.size != was->size || img.have < was->have ||
                                                 __builtin_memcmp(img.buf, was->buf, was->have) != 0)))
        rc = HIVE_UNREAD;
    if (rc == HIVE_WHOLE) {
        img.len = was->len;
        img.too_large = was->too_large;
        hive_image_free(was);
        *was = img;
    } else {
        hive_image_free(&img);
        set->unsure = 1;
    }
    return rc;
}

/* IMG becomes what journal LOG makes of the file read into BASE, and proves whole. */
static int hive_lay(const hive_set_t *set, const hive_log_header_t *log, const hive_image_t *base, hive_image_t *img)
{
    int rc;

    img->pages = hive_pages_for(log->image_len);
    img->buf = (uint8_t *)pmm_alloc_run(img->pages);
    if (!img->buf)
        return HIVE_NO_MEMORY;
    /* A complete journal writes every page of the hive: the base under it would all be covered. */
    if (!hive_log_complete(log) || (uint32_t)log->page_count < img->pages) {
        __builtin_memset(img->buf, 0, (uint64_t)img->pages * HIVE_PAGE_SIZE);
        hive_log_lay(log, base->buf, base->buf ? base->have : 0, img->buf);
    } else {
        hive_log_lay(log, (const uint8_t *)0, 0, img->buf);
    }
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

/* What a whole hive can be made of. Before a hive that is whole, the file a save made of its own
 * and did not finish with; over it, a journal that was made
 * against that very hive and never reached it; then the hive. The older journal too, but only
 * while the newest is such a one: a save that was cut short in its journal leaves the hive at
 * the one before, while any other newest journal says the older one was done with. Else the
 * state with the highest number that proves whole: a journal over the damaged hive or over
 * the backup, or the backup as it is; a journal that holds all of its hive makes it over a
 * missing backup too, and so does the file a save makes of its own. A save writes all of
 * its state to a journal before it touches the hive, so one of them or the hive holds it.
 * A backup and an entry of only some pages come from an earlier build and still count. */
static const struct {
    uint8_t log;        /* 0 for none, 1 for the newer one, 2 for the other, 3 for a save's own file */
    uint8_t base;       /* enum hive_copy */
    int8_t  whole;      /* the hive has to be whole, 1, or not, 0; -1 for either */
} s_states[] = {
    { 3, HIVE_COPY_MAIN, 1 }, { 1, HIVE_COPY_MAIN, 1 }, { 2, HIVE_COPY_MAIN, 1 }, { 0, HIVE_COPY_MAIN, 1 },
    { 3, HIVE_COPY_MAIN, 0 }, { 1, HIVE_COPY_MAIN, 0 },
    { 1, HIVE_COPY_BAK, -1 }, { 2, HIVE_COPY_MAIN, 0 }, { 2, HIVE_COPY_BAK, -1 }, { 0, HIVE_COPY_BAK, -1 },
};
#define HIVE_STATES (sizeof(s_states) / sizeof(s_states[0]))
#define HIVE_STATE_PENDING 1u   /* the newest journal over the whole hive it was made against; the other is next */

/* The journal a state names by 1, 2 or 3. */
static uint32_t hive_nth_log(const hive_set_t *set, uint32_t nth)
{
    if (nth == 3u)
        return HIVE_COPY_NEW;
    return nth == 2u ? (uint32_t)(HIVE_COPY_LOG1 + HIVE_COPY_LOG2) - set->newer : set->newer;
}

/* Whether the NTH journal was made against the hive there is, and is not known to have reached it. */
static int hive_log_pending(const hive_set_t *set, uint32_t nth)
{
    const hive_log_header_t *log = hive_set_log(set, hive_nth_log(set, nth));

    /* No save writes a higher number, and hive_state_rank never picks such a journal. */
    return log && !hive_log_marked(log) && log->sequence <= HIVE_SEQUENCE_MAX &&
           log->base_checksum == hive_image_header(&set->at[HIVE_COPY_MAIN])->checksum;
}

/* Whether the file a save made of its own holds a later state than the hive, and no journal says
 * that save, or a later one, was finished: the save was cut short, and may have written over the
 * journal the last state was in. One that could only not be deleted is passed over. A save that
 * rested on it and was cut in turn left a journal with a higher number: each such journal, the
 * newer and the other, is tried first. */
static int hive_new_pending(const hive_set_t *set)
{
    const uint64_t sequence = hive_set_sequence(set, HIVE_COPY_NEW);
    uint32_t nth;

    for (nth = 1u; nth <= 2u && hive_log_pending(set, nth); nth++)
        if (hive_set_sequence(set, hive_nth_log(set, nth)) > sequence &&
            !(set->tried & (1u << (HIVE_STATE_PENDING + nth - 1u))))
            return 0;

    return sequence > set->done && sequence > hive_image_header(&set->at[HIVE_COPY_MAIN])->sequence;
}

/* How new state I says it is: above any other when it starts from a whole hive, 0 when it
 * cannot be made. */
static uint64_t hive_state_rank(const hive_set_t *set, uint32_t i)
{
    const hive_log_header_t *log = hive_set_log(set, hive_nth_log(set, s_states[i].log));
    const hive_header_t *bak = hive_image_header(&set->at[HIVE_COPY_BAK]);
    const int whole = set->main_rc == HIVE_WHOLE;

    if ((s_states[i].whole >= 0 && s_states[i].whole != whole) || (s_states[i].log && !log))
        return 0;
    if (s_states[i].log && log->sequence > HIVE_SEQUENCE_MAX)
        return 0;                   /* no save writes it, and one more would reach the rank of a whole hive */
    if (s_states[i].whole == 1 && s_states[i].log == 3u)
        return hive_new_pending(set) ? ~0ull : 0;
    if (s_states[i].whole == 1)
        return !s_states[i].log || (hive_log_pending(set, 1u) && hive_log_pending(set, s_states[i].log)) ? ~0ull : 0;
    if (s_states[i].log)
        return log->sequence + 1u;
    if (set->rc[HIVE_COPY_BAK] != HIVE_WHOLE)
        return 0;
    return hive_header_sum(bak) == bak->checksum && bak->sequence <= HIVE_SEQUENCE_MAX ? bak->sequence + 1u : 1u;
}

int hive_set_next(hive_set_t *set, hive_image_t *img, enum hive_copy *from)
{
    char path[HIVE_PATH_MAX];

    for (;;) {
        const hive_log_header_t *log;
        uint32_t i, pick = HIVE_STATES, base;
        uint64_t best = 0;
        int rc;

        for (i = 0; i < HIVE_STATES; i++) {
            const uint64_t rank = set->tried & (1u << i) ? 0 : hive_state_rank(set, i);

            if (rank > best) {
                best = rank;
                pick = i;
            }
        }
        if (pick == HIVE_STATES)
            return -1;
        set->tried |= 1u << pick;
        base = s_states[pick].base;
        rc = s_states[pick].log ? hive_set_body(set, hive_nth_log(set, s_states[pick].log)) : HIVE_WHOLE;
        if (rc == HIVE_WHOLE && base == HIVE_COPY_BAK && (set->part & (1u << base))) {
            rc = hive_set_body(set, base);  /* a journal of all its pages lays over none as well */
            if (rc == HIVE_NONE)
                rc = s_states[pick].log ? HIVE_WHOLE : HIVE_NONE;
        }
        if (rc != HIVE_WHOLE)
            continue;       /* what turns out not whole makes nothing; else the set is unsure */
        log = s_states[pick].log ? hive_set_log(set, hive_nth_log(set, s_states[pick].log)) : (hive_log_header_t *)0;
        const enum hive_copy rests = (enum hive_copy)(log ? hive_nth_log(set, s_states[pick].log) : base);

        hive_image_clear(img);
        if (log && !hive_log_complete(log) && set->rc[base] == HIVE_WHOLE &&
            hive_set_reach(set, base, log) != HIVE_WHOLE)
            continue;       /* unsure now */
        if (log) {
            rc = hive_lay(set, log, &set->at[base], img);
        } else {
            *img = set->at[base];
            img->borrowed = 1;
            hive_copy_path(set->path, rests, path);
            rc = base == HIVE_COPY_BAK ? hive_check(img, path, set->name, 0) : HIVE_WHOLE;
        }
        if (rc == HIVE_NO_MEMORY || rc == HIVE_UNREAD) {
            set->unsure = 1;
        } else if (log && hive_log_complete(log)) {     /* over another file it makes the same */
            for (i = 0; i < HIVE_STATES; i++)
                if (s_states[i].log == s_states[pick].log)
                    set->tried |= 1u << i;
        }
        if (rc == HIVE_WHOLE) {
            *from = rests;      /* never of a state that was not taken: a save acts on it */
            return 0;
        }
    }
}

int hive_set_older(const hive_set_t *set, const hive_image_t *img, enum hive_copy from)
{
    const hive_header_t *hdr = hive_image_header(&set->at[HIVE_COPY_MAIN]);
    uint64_t done = set->done;      /* a journal's pages need not be there, nor read */

    if (from == HIVE_COPY_MAIN || !img->buf)
        return 0;
    if (hdr && hdr->sequence > done &&
        (set->main_rc == HIVE_WHOLE ||      /* its header is proved already */
         (hdr->magic == HIVE_MAGIC && hdr->version <= HIVE_VERSION && hive_header_sum(hdr) == hdr->checksum)))
        done = hdr->sequence;
    return hive_image_header(img)->sequence < done;
}

/* ---- Saving ---- */

/* Put every page of IMG in LOG: the journal alone makes it, whatever becomes of the other files. */
static void hive_log_pages(hive_log_header_t *log, const hive_image_t *img)
{
    const uint32_t pages = hive_pages_of(img);
    uint32_t p;

    for (p = 0; p < pages; p++) {
        log->page[log->page_count++] = (uint16_t)p;
        __builtin_memcpy((uint8_t *)log + log->page_count * HIVE_PAGE_SIZE, img->buf + p * HIVE_PAGE_SIZE,
                         HIVE_PAGE_SIZE);
    }
}

/* The highest number any sound copy in SET has. */
static uint64_t hive_last_sequence(const hive_set_t *set)
{
    static const uint8_t hives[] = { HIVE_COPY_MAIN, HIVE_COPY_BAK };
    static const uint8_t logs[] = { HIVE_COPY_LOG1, HIVE_COPY_LOG2, HIVE_COPY_NEW };
    uint64_t last = 0;
    uint32_t i;

    for (i = 0; i < 3u; i++)                /* a number no save writes counts: nothing is above it */
        if (hive_set_sequence(set, logs[i]) > last)
            last = hive_set_sequence(set, logs[i]);
    for (i = 0; i < 2u; i++) {
        const hive_header_t *hdr = hive_image_header(&set->at[hives[i]]);

        if (hdr && hdr->magic == HIVE_MAGIC && hdr->version <= HIVE_VERSION && hdr->sequence > last &&
            hive_header_sum(hdr) == hdr->checksum)  /* one past the last number leaves none to save */
            last = hdr->sequence;
    }
    return last;
}

/* The journal a save beside SET writes: never the one the state FROM was made of, nor the one
 * proved to hold what the hive does; else the older. */
static uint32_t hive_save_target(const hive_set_t *set, enum hive_copy from)
{
    const uint32_t newer = set->newer, older = (uint32_t)(HIVE_COPY_LOG1 + HIVE_COPY_LOG2) - newer;

    if (from == HIVE_COPY_LOG1 || from == HIVE_COPY_LOG2)
        return (uint32_t)(HIVE_COPY_LOG1 + HIVE_COPY_LOG2) - from;
    return set->is_main[older] ? newer : older;
}

/* Whether the complete journal C of SET holds, page for page, the whole hive SET read, under the
 * number of the hive within it: a journal whose header says another save does not lay. */
static int hive_log_is_main(const hive_set_t *set, uint32_t c)
{
    const hive_log_header_t *log = hive_set_log(set, c);

    if (!log || (set->part & (1u << c)) || !hive_log_complete(log) || set->main_rc != HIVE_WHOLE ||
        log->sequence != hive_image_header(&set->at[HIVE_COPY_MAIN])->sequence ||
        set->at[HIVE_COPY_MAIN].len != log->image_len)
        return 0;
#ifdef KERNEL_TESTS
    for (uint32_t p = 0; p < log->page_count; p++)
        HIVE_WORK(REG_WORK_LOG_COMPARE);
#endif
    return __builtin_memcmp(set->at[c].buf + HIVE_PAGE_SIZE, set->at[HIVE_COPY_MAIN].buf, log->image_len) == 0;
}

/* Note in SET which journal holds, page for page, the hive: the newer, else the older. One whose
 * number is not the hive's is not read for it. 0, or HIVE_NO_MEMORY or HIVE_UNREAD. */
static int hive_set_twin(hive_set_t *set)
{
    const uint32_t older = (uint32_t)(HIVE_COPY_LOG1 + HIVE_COPY_LOG2) - set->newer;
    uint32_t c;

    set->is_main[HIVE_COPY_LOG1] = set->is_main[HIVE_COPY_LOG2] = 0;
    if (set->main_rc != HIVE_WHOLE)
        return 0;
    for (c = set->newer; ; c = older) {
        const hive_log_header_t *log = hive_set_log(set, c);

        if (log && hive_log_complete(log) &&
            log->sequence == hive_image_header(&set->at[HIVE_COPY_MAIN])->sequence) {
            const int rc = hive_set_body(set, c);

            if (rc != HIVE_WHOLE)
                return rc;
            set->is_main[c] = (uint8_t)hive_log_is_main(set, c);
        }
        if (c == older || set->is_main[c])
            return 0;
    }
}

/* Whether a save from FROM may write over files of SET at once. Only what was proved counts, and
 * never that a file seemed to hold nothing, which one wrong read can say of the only copy of the
 * last state (Q182): the hive and a journal both hold it, and no other copy has a higher number; or
 * the file a save made of its own does, once each journal with a higher number is read to its end
 * and makes no state (hive_set_save_writable); or there is no file at all. Else the save makes such a file
 * first (hive_write_new). */
static int hive_set_safe(const hive_set_t *set, int found, enum hive_copy from)
{
    if (!found)
        return set->absent == (1u << HIVE_COPIES) - 1u;
    return from == HIVE_COPY_NEW ||
           (from == HIVE_COPY_MAIN && (set->is_main[HIVE_COPY_LOG1] || set->is_main[HIVE_COPY_LOG2]) &&
            hive_last_sequence(set) == hive_image_header(&set->at[HIVE_COPY_MAIN])->sequence);
}

/* Whether the newer journal holds, page for page, the whole hive in SET: then a save of that
 * state has nothing to write, and without the hive that journal is what loads. Its number alone
 * proves nothing: a hive put back from another system may have the same one. */
static int hive_set_kept_twice(const hive_set_t *set)
{
    return set->is_main[set->newer];    /* hive_set_twin compared it */
}

/* The one rule for what a save or a start may write over, mark or delete (Q180): file C of SET
 * may be changed when there is no such file, or when this save holds all of it and its reader
 * judged it either this system's or no one's (damage that proves nothing). One read alone never
 * says so: hive_read_bytes answers only with what two gave alike.
 * A file that did not read, or that changed between its first pages and the rest, or whose header proves it is
 * another system's, or that holds a hive which is, is refused: -1. Every write of the hive's
 * files is asked of this first. */
static int hive_set_writable(hive_set_t *set, uint32_t c)
{
    const uint32_t at = c == HIVE_COPY_BAK ? 0 : HIVE_PAGE_SIZE;  /* a journal's hive is its entry's first page */
    const hive_header_t *hdr;

    if (set->absent & (1u << c))
        return 0;
    /* The hive itself is read whole and judged by hive_check, another system's being UNREAD. One
     * that proves nothing is this system's write cut short: a save writes it only after a journal
     * holding every page of the same state is on the device, which recovery reads. */
    if (c == HIVE_COPY_MAIN)
        return set->main_rc == HIVE_NONE || set->main_rc == HIVE_WHOLE ? 0 : -1;
    if (set->rc[c] == HIVE_NONE)    /* the reader's verdict on a file whose header proves nothing */
        return set->proved & (1u << c) ? 0 : HIVE_ASIDE;
    if (set->rc[c] != HIVE_WHOLE || hive_set_body(set, c) != HIVE_WHOLE)
        return -1;
    if (set->at[c].have < at + HIVE_PAGE_SIZE)
        return at ? -1 : 0;
    hdr = (const hive_header_t *)(set->at[c].buf + at);
    if (hive_header_is_other(hdr))
        return -1;
    if (c == HIVE_COPY_BAK && !hive_header_ours(hdr))
        return HIVE_ASIDE;          /* a backup this system cannot prove it wrote is never deleted */
    return 0;
}

/* Whether each journal with a higher number than SET's `.new` was read to its end before it was
 * taken for no state: 0, or -1. An entry of some pages, from an earlier build, makes a state only
 * with the hive or the backup under it, so that backup is read to its end too. */
static int hive_set_newer_read(hive_set_t *set)
{
    int bases = 0;
    uint32_t c;

    for (c = HIVE_COPY_LOG1; c <= HIVE_COPY_LOG2; c++) {
        if (set->rc[c] != HIVE_WHOLE || hive_set_sequence(set, c) <= hive_set_sequence(set, HIVE_COPY_NEW))
            continue;
        if (hive_set_body(set, c) != HIVE_WHOLE)
            return -1;
        bases |= !hive_log_complete(hive_set_log(set, c));
    }
    return bases && set->rc[HIVE_COPY_BAK] == HIVE_WHOLE && hive_set_body(set, HIVE_COPY_BAK) != HIVE_WHOLE ? -1 : 0;
}

/* Whether every file a save from FROM writes or marks passes hive_set_writable, and each it has to
 * keep has a free name to go to: 0, or -1. The save has written nothing yet. */
static int hive_set_save_writable(hive_set_t *set, enum hive_copy from)
{
    const uint32_t to = hive_save_target(set, from);
    const uint32_t other = (uint32_t)(HIVE_COPY_LOG1 + HIVE_COPY_LOG2) - to;
    const hive_log_header_t *before = hive_set_log(set, other);

    if (hive_set_writable(set, HIVE_COPY_MAIN) != 0 || hive_set_writable(set, to) < 0)
        return -1;
    if (before && !hive_log_marked(before) && hive_set_writable(set, other) != 0)
        return -1;
    /* A save writes nothing in the backup and at most deletes it, once all else is done. One it
     * cannot prove its own stays where it is: an entry of some pages may rest on it still. */
    if (!hive_bak_kept(set) && hive_set_writable(set, HIVE_COPY_BAK) < 0)
        return -1;
    /* The file an earlier save made of its own is written over by nothing while the state rests on
     * it. Else it is replaced, its name free for a moment. */
    if (from == HIVE_COPY_NEW ? hive_set_newer_read(set) != 0 : hive_set_writable(set, HIVE_COPY_NEW) < 0)
        return -1;
    if (hive_set_writable(set, to) == HIVE_ASIDE &&
        !(set->keep_as[to] = (uint8_t)hive_keep_name(set->path, (enum hive_copy)to)))
        return -1;
    if (hive_set_writable(set, HIVE_COPY_NEW) == HIVE_ASIDE &&
        !(set->keep_as[HIVE_COPY_NEW] = (uint8_t)hive_keep_name(set->path, HIVE_COPY_NEW)))
        return -1;
    return 0;
}

/* File C of SET, whose name the save is about to use, gets another name when it proves nothing:
 * it is kept, byte for byte, for whoever can read it (Q180), under the name hive_set_save_writable
 * found free. Called only once every read of the save is done, so that one a read refuses leaves
 * every file its name. 0, or -1. */
static int hive_set_aside(hive_set_t *set, uint32_t c)
{
    if (hive_set_writable(set, c) != HIVE_ASIDE)
        return 0;
    if (!hive_keep(set->path, (enum hive_copy)c, set->keep_as[c]))
        return -1;
    set->absent |= (uint8_t)(1u << c);
    return 0;
}

/* Put LOG, which holds all of a hive, in a file of its own beside those of SET, and have the
 * device hold it: written under a name no load reads, read back, and only then given the name one
 * does, so a file of that name was whole when it got it. No other file of SET is touched. */
static int hive_write_new(hive_set_t *set, hive_log_header_t *log)
{
    const uint32_t len = (1u + log->page_count) * HIVE_PAGE_SIZE;
    char part[HIVE_PATH_MAX], path[HIVE_PATH_MAX];
    hive_image_t back;
    int rc;

    hive_path_with(set->path, HIVE_PART_SUFFIX, part);
    hive_copy_path(set->path, HIVE_COPY_NEW, path);
#ifdef KERNEL_TESTS
    if (s_new_no_memory) {
        s_new_no_memory = 0;
        return -1;
    }
#endif
    rc = hive_write_log(part, log);
    if (rc == 0) {
        rc = hive_read_bytes(part, &back, HIVE_READ_ALL, len) == HIVE_WHOLE && back.have >= len &&
             __builtin_memcmp(back.buf, log, len) == 0 ? 0 : -1;
        hive_image_free(&back);
    }
    if (rc == 0)
        rc = hive_set_aside(set, HIVE_COPY_NEW);
    if (rc == 0 && !(set->absent & (1u << HIVE_COPY_NEW)))
        rc = vfs_unlink(path) == 0 ? 0 : -1;
    if (rc == 0)
        rc = vfs_rename(part, path) == 0 ? 0 : -1;
    else
        (void)vfs_unlink(part);
    if (rc == 0)
        rc = hive_settle(set->path, HIVE_COPY_NEW);
    if (rc != 0)
        klog(LOG_ERROR, "hive", "'%s' could not be written, and nothing else was", path);
    return rc;
}

/* Finish the save the main hive of SET holds, by the marks of its journals: 0, or -1, said. */
static int hive_set_mark(hive_set_t *set)
{
    if (hive_set_installed(set) == 0)
        return 0;
    klog(LOG_ERROR, "hive", "The last save of '%s' cannot be finished; not saved", set->path);
    return -1;
}

/* Write IMG over the files of SET, whose last whole state rests on FROM. LOG has room for a
 * journal of all of IMG; SAME, unless NULL, says which pages of IMG the hive has already; SAFE is
 * what hive_set_safe said. Unless it is safe, IMG is first made durable in a file of its own.
 * Then a journal gets all of IMG, and the device holds it before the hive is written. So a cut
 * and the loss of any one file leave the last state a save finished, or a newer one. */
static int hive_set_save(hive_set_t *set, hive_image_t *img, enum hive_copy from, hive_log_header_t *log,
                         const uint8_t *same, int safe)
{
    hive_header_t *hdr = hive_image_header(img);
    const uint32_t to = hive_save_target(set, from);
    const uint32_t other = (uint32_t)(HIVE_COPY_LOG1 + HIVE_COPY_LOG2) - to;
    hive_log_header_t *before = (hive_log_header_t *)hive_set_log(set, other);
    const uint64_t last = hive_last_sequence(set);
    char path[HIVE_PATH_MAX];

    if (last >= HIVE_SEQUENCE_MAX) {
        klog(LOG_ERROR, "hive", "'%s' has no save number left; not saved", set->path);
        return -1;
    }
    hdr->sequence = last + 1u;
    hdr->checksum = hive_header_sum(hdr);
    __builtin_memset(img->buf + img->len, 0, (uint64_t)img->pages * HIVE_PAGE_SIZE - img->len);

    __builtin_memset(log, 0, sizeof(*log));
    log->magic = HIVE_LOG_MAGIC;
    log->version = HIVE_LOG_VERSION;
    log->sequence = hdr->sequence;
    log->base_checksum = set->at[HIVE_COPY_MAIN].buf ? hive_image_header(&set->at[HIVE_COPY_MAIN])->checksum : 0;
    log->image_len = img->len;
    hive_log_pages(log, img);
    /* SAME is there when the main hive is the last state: its journals' marks go on after the new
     * file, so a save that cannot make that file has changed none of the others. */
    if (!safe && (hive_write_new(set, log) != 0 || (same && hive_set_mark(set) != 0)))
        return -1;
    if (hive_set_aside(set, to) != 0 || (safe && hive_set_aside(set, HIVE_COPY_NEW) != 0))
        return -1;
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
    if (hive_write_over(set->path, img, &set->at[HIVE_COPY_MAIN], same) != 0) {
        klog(LOG_ERROR, "hive", "Write failed for '%s'", set->path);
        return -1;
    }
    if (hive_log_installed(set->path, to, log) != 0 ||
        (before && !hive_log_marked(before) && hive_log_installed(set->path, other, before) != 0)) {
        klog(LOG_ERROR, "hive", "'%s' is written, its journal not finished", set->path);
        return -1;
    }
    hive_copy_path(set->path, HIVE_COPY_BAK, path);
    if (!hive_bak_kept(set) && !(set->absent & (1u << HIVE_COPY_BAK)) && hive_set_writable(set, HIVE_COPY_BAK) == 0)
        (void)vfs_unlink(path);     /* one an earlier build wrote, proved ours: an older state only */
    /* The hive and a journal hold this state now. One that stays has no higher number than they. */
    hive_copy_path(set->path, HIVE_COPY_NEW, path);
    if ((!safe || !(set->absent & (1u << HIVE_COPY_NEW))) && vfs_unlink(path) != 0)
        klog(LOG_WARN, "hive", "'%s' is no longer needed, and could not be deleted", path);
    return 0;
}

/* One save: the journal's room is taken only once the save knows it writes. */
static int hive_save_once(const char *path, const char *name, hive_image_t *img)
{
    uint8_t same[HIVE_PAGES_MAX];
    enum hive_copy from = HIVE_COPY_MAIN;
    const uint32_t room = 1u + hive_pages_of(img);
    hive_log_header_t *log = (hive_log_header_t *)0;
    hive_image_t old;
    hive_set_t set;
    uint32_t c;
    int rc = 0, found, saved = 0;

    hive_set_read(&set, path, name, (uint32_t *)0);
    found = hive_set_next(&set, &old, &from) == 0;
    if (!found)
        hive_image_clear(&old);
    if (set.unsure) {
        klog(LOG_ERROR, "hive", "'%s' or a journal of it cannot be read; not saved", path);
        rc = -1;
    } else {
        for (c = 0; c < HIVE_COPIES && found && rc == 0; c++)
            if (set.rc[c] == HIVE_WHOLE && (c == HIVE_COPY_MAIN || from != HIVE_COPY_MAIN))
                rc = hive_settle(path, (enum hive_copy)c);
        if (rc < 0)
            klog(LOG_ERROR, "hive", "The last save of '%s' cannot be finished; not saved", path);
        if (rc == 0) {
            const int twin = hive_set_twin(&set);

            if (twin == HIVE_NO_MEMORY)
                klog(LOG_ERROR, "hive", "No memory to check the journals of '%s'; not saved", path);
            else if (twin != 0)
                klog(LOG_ERROR, "hive", "A journal of '%s' cannot be read; not saved", path);
            rc = twin != 0 ? -1 : 0;
        }
        if (rc == 0 && found && from == HIVE_COPY_MAIN)
            saved = hive_compare(img, &old, same) && hive_set_kept_twice(&set);
        /* The backup a save deletes is read first: one that does not read is kept, and so held. */
        if (rc == 0 && !saved && set.rc[HIVE_COPY_BAK] == HIVE_WHOLE && !hive_bak_kept(&set)) {
            const int bak = hive_set_body(&set, HIVE_COPY_BAK);

            if (bak == HIVE_UNREAD || bak == HIVE_NO_MEMORY) {
                klog(LOG_ERROR, "hive", "'%s' or a journal of it cannot be read; not saved", path);
                rc = -1;
            }
        }
        /* The mark goes on only once every read the save needs is done: a read that fails then
         * has written nothing. */
        /* The mark is a write too: every file the save changes is asked of the rule before it. */
        /* A save number and the journal's room are had before the mark, which is a write. */
        if (rc == 0 && !saved && hive_last_sequence(&set) >= HIVE_SEQUENCE_MAX) {
            klog(LOG_ERROR, "hive", "'%s' has no save number left; not saved", path);
            rc = -1;
        }
        if (rc == 0 && !saved && !(log = (hive_log_header_t *)pmm_alloc_run(room)))
            rc = -1;
        if (rc == 0 && !saved && hive_set_save_writable(&set, from) != 0) {
            klog(LOG_ERROR, "hive", "A file of '%s' is another system's or cannot be read; not saved", path);
            rc = -1;
        }
        const int safe = rc == 0 && hive_set_safe(&set, found, from);

        if (rc == 0 && found && from == HIVE_COPY_MAIN && (saved || safe))
            rc = hive_set_mark(&set);
        if (rc == 0 && !saved)
            rc = hive_set_save(&set, img, from, log, found && from == HIVE_COPY_MAIN ? same : (uint8_t *)0, safe);
        if (log)
            pmm_free_run(log, room);
    }
    if (found)
        hive_image_free(&old);
    hive_set_free(&set);
    return rc;
}

int hive_files_save(const char *path, const char *name, hive_image_t *img)
{
    return hive_save_once(path, name, img) == 0 ? 0 : -1;
}
