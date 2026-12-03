/* ============================================================================
 * grow_table.c -- append-only two-level table (see grow_table.h)
 * ============================================================================ */

#include "kernel/grow_table.h"
#include "kernel/mm/heap.h"

#define GT_PER_DIR (GROW_TABLE_CHUNK * GROW_TABLE_DIR)

int grow_table_prepare(struct grow_table *t, uint32_t i, struct grow_table_prep *p)
{
    void **dir;

    p->dir = (void **)0;
    p->chunk = (void *)0;
    if (!t || i >= GROW_TABLE_MAX || t->elem_size == 0 ||
        t->elem_size > 4096u / GROW_TABLE_CHUNK)
        return -1;
    dir = __atomic_load_n(&t->top[i / GT_PER_DIR], __ATOMIC_ACQUIRE);
    if (!dir) {
        p->dir = (void **)kmalloc_zeroed(GROW_TABLE_DIR * sizeof(void *));
        if (!p->dir)
            return -1;
    } else if (__atomic_load_n(&dir[(i % GT_PER_DIR) / GROW_TABLE_CHUNK], __ATOMIC_ACQUIRE)) {
        return 0;
    }
    p->chunk = kmalloc_zeroed(GROW_TABLE_CHUNK * t->elem_size);
    if (!p->chunk) {
        grow_table_release(p);
        return -1;
    }
    return 0;
}

int grow_table_install(struct grow_table *t, uint32_t i, struct grow_table_prep *p)
{
    void **dir;
    uint32_t c;

    if (!t || i >= GROW_TABLE_MAX)
        return -1;
    dir = t->top[i / GT_PER_DIR];
    if (!dir) {
        if (!p->dir)
            return -1;
        dir = p->dir;
        p->dir = (void **)0;
        __atomic_store_n(&t->top[i / GT_PER_DIR], dir, __ATOMIC_RELEASE);
    }
    c = (i % GT_PER_DIR) / GROW_TABLE_CHUNK;
    if (!dir[c]) {
        if (!p->chunk)
            return -1;
        __atomic_store_n(&dir[c], p->chunk, __ATOMIC_RELEASE);
        p->chunk = (void *)0;
    }
    return 0;
}

void grow_table_release(struct grow_table_prep *p)
{
    if (p->dir)
        kfree(p->dir);
    if (p->chunk)
        kfree(p->chunk);
    p->dir = (void **)0;
    p->chunk = (void *)0;
}

void *grow_table_at(const struct grow_table *t, uint32_t i)
{
    void **dir;
    uint8_t *chunk;

    if (i >= GROW_TABLE_MAX)
        return (void *)0;
    dir = __atomic_load_n(&t->top[i / GT_PER_DIR], __ATOMIC_ACQUIRE);
    if (!dir)
        return (void *)0;
    chunk = (uint8_t *)__atomic_load_n(&dir[(i % GT_PER_DIR) / GROW_TABLE_CHUNK],
                                       __ATOMIC_ACQUIRE);
    if (!chunk)
        return (void *)0;
    return chunk + (uint64_t)(i % GROW_TABLE_CHUNK) * t->elem_size;
}

void grow_table_destroy(struct grow_table *t)
{
    uint32_t a, b;

    for (a = 0; a < GROW_TABLE_TOP; a++) {
        void **dir = t->top[a];

        if (!dir)
            continue;
        for (b = 0; b < GROW_TABLE_DIR; b++)
            if (dir[b])
                kfree(dir[b]);
        kfree(dir);
        t->top[a] = (void **)0;
    }
}
