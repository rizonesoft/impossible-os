/* ============================================================================
 * registry_hive_files.h -- the files a registry hive is kept in
 *
 * PATH        the hive: a header page, then its records
 * PATH.log1   two journals, written in turn: each holds all of the hive as
 * PATH.log2     one save made it
 * PATH.bak    from an earlier build only: the hive before its last save
 * PATH.unread which of these could not be read at the last start
 *
 * registry.c makes an image of the tree and puts one in it; what is on the disk
 * is this file's business. Callers hold the hive's save lock, or are the boot.
 * ============================================================================ */

#ifndef REGISTRY_HIVE_FILES_H
#define REGISTRY_HIVE_FILES_H

#include "registry.h"

/* What reading a copy says. Only a copy read to its end is ever NONE: one the
 * device, or memory, did not let us look at may be the newest, so it is never
 * written over and never taken as missing. */
#define HIVE_WHOLE      0       /* every check passed: the image holds its bytes */
#define HIVE_NONE      (-1)     /* not there, cut short, or damaged */
#define HIVE_UNREAD    (-2)     /* not known: the read failed, or this system does not take it */
#define HIVE_NO_MEMORY (-3)     /* not known, and no fault of the file: no memory, or it is in use */

typedef struct {
    uint8_t *buf;           /* the header page, then the payload */
    uint32_t pages;         /* of buf */
    uint32_t len;           /* header and payload, once checked */
    uint32_t have;          /* bytes of buf read from the file */
    uint64_t size;          /* of the file, as it opened */
    uint8_t  too_large;     /* read: not taken in, for more names than there is room for */
    uint8_t  borrowed;      /* buf is another's to free */
    uint8_t  opened;        /* the file was there: it opened, whatever became of the read */
} hive_image_t;

static inline hive_header_t *hive_image_header(const hive_image_t *img)
{
    return (hive_header_t *)img->buf;
}

/* Pages for LEN bytes, in the steps a hive's file grows by. */
#define HIVE_GROW_PAGES 4u
static inline uint32_t hive_pages_for(uint32_t len)
{
    uint32_t pages = (len + HIVE_PAGE_SIZE - 1u) / HIVE_PAGE_SIZE;

    return (pages + HIVE_GROW_PAGES - 1u) / HIVE_GROW_PAGES * HIVE_GROW_PAGES;
}

void hive_image_free(hive_image_t *img);

/* Whether LOG says the hive has its pages. The mark is four bytes of 0xFF and its absence four of
 * 0, so one byte that is wrong, on the disk or in one read, changes neither: it takes two. A sector
 * read wrong as a whole fails the journal's checksum. With two bytes of each, not marked: what loads
 * is then the last state there is. */
static inline int hive_log_marked(const hive_log_header_t *log)
{
    uint32_t i, set = 0;

    for (i = 0; i < 32u; i += 8u)
        set += ((log->installed >> i) & 0xFFu) != 0 ? 1u : 0u;
    return set >= 3u;
}

/* The checksum of a hive's header, as it is stored in it. */
uint32_t hive_header_sum(const hive_header_t *hdr);
uint32_t hive_log_sum(const hive_log_header_t *log);

#define HIVE_PATH_MAX 160u      /* a hive's path with the longest ending below */
int hive_path_fits(const char *path);

/* Read and prove one hive file; the image is the caller's to free only when WHOLE. */
int hive_read_file(const char *path, hive_image_t *img);

/* The files of one hive, as they are on the disk. */
enum hive_copy { HIVE_COPY_MAIN, HIVE_COPY_LOG1, HIVE_COPY_LOG2, HIVE_COPY_BAK,
                 HIVE_COPY_NEW,         /* a save's own, while it writes over files not proved to be spare */
                 HIVE_COPIES };

typedef struct {
    const char  *path;
    const char  *name;              /* the key the hive has to be of; NULL for any */
    hive_image_t at[HIVE_COPIES];   /* the bytes read */
    int          rc[HIVE_COPIES];   /* WHOLE here means read; a journal's also that its header is sound */
    int          main_rc;           /* what the hive itself is */
    uint32_t     newer;             /* the journal with the higher sequence number */
    uint32_t     tried;             /* a bit for each state hive_set_next has been through */
    uint64_t     done;              /* the highest save a journal's own header says was finished */
    uint8_t      is_main[HIVE_COPIES]; /* a complete journal that is, page for page, the hive (the same) */
    uint8_t      absent;            /* bit per copy: no file of that name */
    uint8_t      part;              /* bit per copy: only its first two pages are read (hive_set_body) */
    uint8_t      proved;            /* bit per copy: a damaged file hive_set_writable found to be ours */
    uint8_t      keep_as[HIVE_COPIES]; /* the .keptN a save gives this copy, found free before it writes */
    uint8_t      unsure;            /* something that may be newer is not known */
} hive_set_t;

/* Read the files of the hive at PATH. With KEPT, as a start does: a file whose read
 * failed at the last start too is set aside, *KEPT then being the number its new
 * name ends in, else 0; and what failed now is noted for the next start. */
void hive_set_read(hive_set_t *set, const char *path, const char *name, uint32_t *kept);
void hive_set_free(hive_set_t *set);

/* The next whole state of the hive, the newest first: 0 and IMG, or -1. *FROM is the file
 * it rests on: a journal when it took one; left as it was on -1. */
int hive_set_next(hive_set_t *set, hive_image_t *img, enum hive_copy *from);

/* Note in the newest journal that the hive has what it holds, or a later save: so a hive file
 * put back by hand is not undone. For a set whose hive is whole. 0; -1 when a mark could not be
 * written; -2, with nothing written and SET unsure, when a journal to be marked is another
 * system's or does not read (hive_set_writable). */
int hive_set_installed(hive_set_t *set);

/* Whether IMG, made of FROM, is older than a save known to have finished: one whose journal
 * says the hive has it, or one whose header the hive carries. 0 for the hive itself, so one put
 * back by hand is not called older. */
int hive_set_older(const hive_set_t *set, const hive_image_t *img, enum hive_copy from);

/* The path of one of the files, in OUT[HIVE_PATH_MAX]. */
void hive_copy_path(const char *path, enum hive_copy copy, char *out);

/* Put a whole image on the disk as the hive at PATH; gives it its sequence number. 0, or
 * -1 with the last whole state as it was. */
int hive_files_save(const char *path, const char *name, hive_image_t *img);

#ifdef KERNEL_TESTS
/* Once: the next save stops when its journal is on the disk, as a power cut would. */
void registry_test_hive_stop_after_journal(void);
/* Once: the next save that needs a file of its own finds no memory for it. */
void registry_test_hive_new_no_memory(void);
/* Of the reads of a hive file from now, the NTH gives a wrong byte at AT, or its last when it is
 * shorter; 0 for none. How many were left to go: 0 when the one set before happened. */
uint32_t registry_test_hive_misread(uint32_t nth, uint32_t at);
/* The time every save writes into its hive; 0 = the clock. */
void registry_test_hive_time(uint64_t t);
/* The read registry_test_hive_misread names gives, for its first 512 bytes, the SECTOR here and no
 * wrong byte: what the disk held before. NULL to end that. */
void registry_test_hive_misread_as(const uint8_t *sector);
/* Call FN with the path of each file whose rest a save or load is about to read, after its first page. */
void registry_test_hive_before_body(void (*fn)(const char *path));
/* Each file a hive read opens, once it has its length and before it reads: FN, NULL for none. */
void registry_test_hive_after_open(void (*fn)(const char *path));
void registry_test_hive_between_reads(void (*fn)(const char *path));
void registry_test_count_work(enum reg_work what);
#endif

#endif
