/* ============================================================================
 * grow_table.h -- an append-only table that grows with memory, not a ceiling
 *
 * Storage is two levels of pointers over fixed-size chunks, allocated as
 * indices are reached and never moved or freed, so a pointer to an entry
 * stays valid for the life of the table. The index space (GROW_TABLE_MAX,
 * 262,144 entries) is far past any machine's devices; what bounds the table
 * in practice is memory, as it is for Windows' and Linux's device lists.
 *
 * Concurrency: the owner serialises writers with its own lock. Because a
 * spinlock must not be held across an allocation, a writer first calls
 * grow_table_prepare() unlocked, then grow_table_install() under its lock,
 * then grow_table_release() unlocked to free what a racing writer made
 * unnecessary. Readers call grow_table_at() only for indices below a count
 * the owner published with a release store after install.
 * ============================================================================ */

#ifndef KERNEL_GROW_TABLE_H
#define KERNEL_GROW_TABLE_H

#include "kernel/types.h"

#define GROW_TABLE_CHUNK 16u    /* entries per chunk */
#define GROW_TABLE_DIR   256u   /* chunk pointers per directory page (2 KiB) */
#define GROW_TABLE_TOP   64u    /* directory pages */
#define GROW_TABLE_MAX   (GROW_TABLE_CHUNK * GROW_TABLE_DIR * GROW_TABLE_TOP)

struct grow_table {
    uint32_t elem_size;                 /* bytes per entry; 16 entries fit 4 KiB */
    void   **top[GROW_TABLE_TOP];       /* directory pages of chunk pointers */
};

/* Storage a writer allocated outside its lock for one index. */
struct grow_table_prep {
    void **dir;
    void  *chunk;
};

#define GROW_TABLE_INIT(type) { sizeof(type), { 0 } }

/* Allocate, unlocked, whatever index i still lacks. Returns -1 when i is past
 * GROW_TABLE_MAX, the entry is too large for a chunk, or memory ran out. */
int  grow_table_prepare(struct grow_table *t, uint32_t i, struct grow_table_prep *p);
/* Under the owner's lock: make index i backed, using p's storage where it is
 * missing. Returns -1 when it is still missing (prepare failed or raced). */
int  grow_table_install(struct grow_table *t, uint32_t i, struct grow_table_prep *p);
/* Unlocked: free what install did not use. */
void grow_table_release(struct grow_table_prep *p);
/* The entry at an installed index (zeroed when first backed). */
void *grow_table_at(const struct grow_table *t, uint32_t i);
/* Free every chunk and directory page. The owner guarantees no reader or
 * writer remains (a registry torn down, or a test's own table). */
void grow_table_destroy(struct grow_table *t);

#endif /* KERNEL_GROW_TABLE_H */
