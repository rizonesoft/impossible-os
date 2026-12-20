/* ============================================================================
 * registry.c -- Windows-Compatible Registry System: Core Data Structures
 *
 * Fixed-capacity pool allocators, FNV-1a hashing for child key lookup, and
 * predefined root key initialization.
 *
 * Memory: all nodes come from two fixed-capacity pools carved out of
 * contiguous physical frames and reached through their HHDM aliases (they are
 * NOT static arrays -- at ~228 KiB and ~784 KiB they are far past the 4 KiB
 * kmalloc bar, and as BSS they were the kernel image's two largest static
 * consumers). The index-bump allocator on top is unchanged: indexing the pool
 * pointer is identical to indexing the old array.
 *
 * INIT-ORDER PREREQUISITE: because the pools are frame-backed, registry_init()
 * REQUIRES a live PMM + direct map. It is called from phase 2, long after
 * pmm_init in phase 0. This header previously claimed the registry was "usable
 * very early in boot, before the heap is fully initialized" -- that is no
 * longer true, and moving registry_init earlier on the strength of it would
 * fail the boot. Before the pools exist, every entry point resolves through a
 * NULL root key and refuses; reg_alloc_key/reg_alloc_value also NULL-check.
 *
 * Pool sizes:
 *   - 512 keys   (~228 KiB with 16-bucket hash per key)
 *   - 1024 values (~784 KiB with 512-byte data buffers)
 * ============================================================================ */

#include "kernel/timer.h"
#include "registry.h"
#include "kernel/mm/heap.h"
#include "kernel/sched/spinlock.h"
#include "kernel/sched/mutex.h"
#include "kernel/sched/event.h"
#include "kernel/sched/sched.h"
#include "kernel/time/mono_clock.h"
#include "kernel/mm/pmm.h"          /* frame-backed key/value pools via the HHDM */
#include "kernel/nt/nls_cp.h"
#include "kernel/nt/nls_locale.h"
#include "kernel/nt/nls_cp.h"      /* nls_name_fold_next: the compiled fold over UTF-8 */
#include "kernel/security/default_sds.h" /* SeCreateDefaultSD -- registry-key default DACL */
#include "kernel/security/privileges.h"  /* SeSinglePrivilegeCheck, SeBackup/SeRestorePrivilege */
#include "kernel/nt/zw.h"                 /* ssdt_previous_mode */
#include "kernel/time/wall_clock.h"      /* KeQuerySystemTime -- LastWriteTime FILETIME conversion */
#include "kernel/kchecksum.h"
#include "kernel/fs/vfs.h"
#include "kernel/bugcheck.h"
#include "kernel/sched/spinlock.h"
#include "kernel/klog.h"
#include "kernel/boot_info.h"
#include "kernel/smbios.h"
#include "kernel/uefi_runtime.h"
#include "kernel/smp.h"
#include "kernel/sched/irql.h"
#include "kernel/sched/task.h"            /* thread_current -- who runs a callback; the saving thread */

/* ---- String helpers ---- */

static uint32_t reg_strlen(const char *s)
{
    uint32_t len = 0;
    while (s[len]) len++;
    return len;
}

static void reg_strcpy(char *dst, const char *src, uint32_t max)
{
    uint32_t i;
    for (i = 0; i < max - 1 && src[i]; i++)
        dst[i] = src[i];
    dst[i] = '\0';
}

static void reg_memset(void *dst, uint8_t val, uint32_t n)
{
    __builtin_memset(dst, val, n);
}

static void reg_memcpy(void *dst, const void *src, uint32_t n)
{
    __builtin_memcpy(dst, src, n);
}
/* ---- Key/value pools ----
 *
 * Frame-backed, reached through their HHDM aliases -- NOT static arrays. At
 * REG_KEY_POOL_SIZE keys and REG_VALUE_POOL_SIZE values these are ~870 KiB and
 * ~3.8 MiB, far past the 4 KiB kmalloc bar, and as BSS they were the kernel
 * image's two largest static consumers (CLAUDE.md: pmm_alloc_contiguous() for
 * anything larger than 4 KiB). Both are NULL until registry_init() allocates
 * them; every pool access is downstream of the NULL-root gate in
 * reg_resolve_predefined(), which rejects work before registry_init() has run.
 * The pool-index allocator on top is unchanged -- reg_key_pool[i] indexes a
 * pointer exactly as it indexed an array. */
static reg_key_t   *reg_key_pool;
static uint32_t     reg_key_pool_next = 0;
static uintptr_t    reg_key_pool_phys;
static uint64_t     reg_key_pool_pages;

static reg_value_t *reg_value_pool;
static uint32_t     reg_value_pool_next = 0;
static uintptr_t    reg_value_pool_phys;
static uint64_t     reg_value_pool_pages;

/* ---- Root key pointers ---- */

static reg_key_t   *reg_root_hklm;    /* HKEY_LOCAL_MACHINE  */
static reg_key_t   *reg_root_hkcu;    /* HKEY_CURRENT_USER   */
static reg_key_t   *reg_root_hkcr;    /* HKEY_CLASSES_ROOT   */
static reg_key_t   *reg_root_hku;     /* HKEY_USERS          */
static reg_key_t   *reg_root_hkcc;    /* HKEY_CURRENT_CONFIG */

/* ---- The registry lock ----
 *
 * One lock guards everything in this file that can change: the key tree and the
 * values, the handle slots, the path cache, the watchers and their runs, the
 * current user's name, the hive table's marks and the two pools. A public
 * function takes it once, does all its work in a static _locked body, and lets
 * go; a _locked body never takes it again.
 *
 * Taken with interrupts off, because an interrupt may read a setting. A change is
 * made by a thread, never in an interrupt: it calls watchers. Nothing is done under
 * the lock that waits: no file or disk access, no page allocation, no log line, no
 * callback. Only the heap's own lock is ever taken inside it (heap_set_max_mib_gen).
 * A save lock (s_hive_save_locks) is taken before it, never after.
 *
 * The panic policy is published under it too; the readers in panic.c take no
 * lock and load it atomically. */
static spinlock_t reg_lock = SPINLOCK_INIT;

/* Keys in use when the pool passed 90%, until the line about it is logged. */
static uint32_t reg_pool_warn;
static uint32_t reg_pool_warn_of;

/* The time a stop is recorded under, 0 otherwise: the clock may take a lock of its
 * own, which a CPU stopped for good may hold. Guarded by reg_lock. */
static uint64_t reg_stop_time;

static uint64_t reg_now(void)
{
    return reg_stop_time ? reg_stop_time : uptime_ns();
}

static uint64_t reg_enter(void)
{
    uint64_t flags;

    spin_lock_irqsave(&reg_lock, &flags);
    return flags;
}

static void reg_leave(uint64_t flags)
{
    uint32_t warn = reg_pool_warn, of = reg_pool_warn_of;

    reg_pool_warn = 0;
    spin_unlock_irqrestore(&reg_lock, flags);
    if (warn)
        klog(LOG_WARN, "reg", "key pool at 90%% (%u/%u)", (uint64_t)warn, (uint64_t)of);
}

/* ---- What a change has to tell ----
 *
 * A change notes, while it holds the lock, which watchers it concerns and the key
 * each is told about. The callbacks run once the lock is free: a watcher hears of
 * one call once per kind, however many keys the call touched.
 *
 * From the hold that makes the change until the last callback has returned, the record
 * is on the list reg_runs. A bit in it always means the watcher that was noted: one
 * that is taken off takes its bits out of every record. */
enum { REG_TELL_NAME, REG_TELL_LAST_SET, REG_TELL_KINDS };

typedef struct reg_changes {
    struct reg_changes *next;
    const void *owner;                                     /* whose stack it is on (reg_runner());
                                                            * NULL: not on the list  */
    uint64_t calling;                                      /* the watcher that is called now,
                                                            * 0 between calls        */
    uint64_t now[REG_TELL_KINDS];                          /* watcher slots still to call */
    uint64_t then[REG_TELL_KINDS];                         /* and those of the next round */
    uint16_t key[REG_TELL_KINDS][REG_WATCHER_POOL_SIZE];   /* the key each is told of;
                                                            * set only with its bit  */
    uint64_t joined[REG_TELL_KINDS];                       /* of `now`: told of a later change
                                                            * too, so of no one value */
    uint32_t round;                                        /* of REG_NOTIFY_MAX_ROUNDS */
} reg_changes_t;

static void reg_note(reg_changes_t *ch, reg_key_t *key, uint32_t kind);
static void reg_leave_tell(uint64_t flags, reg_changes_t *ch, const char *value_name);

static void reg_changes_init(reg_changes_t *ch)
{
    ch->owner = (const void *)0;
    ch->calling = 0;
    for (uint32_t kind = 0; kind < REG_TELL_KINDS; kind++)
        ch->now[kind] = ch->then[kind] = ch->joined[kind] = 0;
    ch->round = 1;
}

static uint8_t      registry_ready = 0;

/* Dirty marks (defined with the hive table). A change marks every hive that holds
 * the key, under the lock the change is made under, so a save that takes the mark
 * has the change or leaves the mark. A delete marks before the unlink, while the
 * way up still exists. */
static uint32_t hive_mask_of(const reg_key_t *key);
static void hive_mark_mask(uint32_t mask);

static void reg_mark_dirty_locked(const reg_key_t *key)
{
    hive_mark_mask(hive_mask_of(key));
}
/* Nonzero when a key is the root of a hive in the table, or the parent of one.
 * Such a root is never deleted or unloaded: its hive could not be saved again.
 * A hive loaded elsewhere is not in the table and can be. */
static int hive_is_root(const reg_key_t *key);
static int hive_is_parent(const reg_key_t *key);

/* ---- FNV-1a hash (32-bit) ---- */

/* Used for O(1) child key lookup within a parent's hash buckets.
 * Case-insensitive: registry keys are case-preserving but
 * case-insensitive (matching Windows behavior). */

static uint32_t reg_fnv1a(const char *name)
{
    uint32_t hash = 0x811C9DC5;  /* FNV offset basis */
    const uint32_t prime = 0x01000193;  /* FNV prime */
    const char *p = name;
    uint32_t c;

    /* Case-insensitive over the characters reg_stricmp compares (the compiled
     * invariant fold, never the disk NLS table). Insert and lookup both hash through
     * here, so buckets stay consistent; collisions are resolved by reg_stricmp. */
    while ((c = nls_name_fold_next(&p)) != 0) {
        hash ^= c;
        hash *= prime;
    }
    return hash;
}

#ifdef KERNEL_TESTS
static const struct thread *s_work_thread;
static uint32_t s_work[REG_WORK_COUNT];

static void reg_work(enum reg_work what)
{
    const struct thread *t = __atomic_load_n(&s_work_thread, __ATOMIC_RELAXED);

    if (t && t == thread_current())
        s_work[what]++;
}

void registry_test_work_begin(void)
{
    reg_memset(s_work, 0, sizeof(s_work));
    __atomic_store_n(&s_work_thread, thread_current(), __ATOMIC_RELAXED);
}

uint32_t registry_test_work_end(uint32_t out[REG_WORK_COUNT])
{
    uint32_t i, all = 0;

    __atomic_store_n(&s_work_thread, (const struct thread *)0, __ATOMIC_RELAXED);
    for (i = 0; i < REG_WORK_COUNT; i++)
        all += out[i] = s_work[i];
    return all;
}

uint32_t registry_test_name_hash(const char *name)
{
    return reg_fnv1a(name);
}
#define REG_WORK(what) reg_work(what)
#else
#define REG_WORK(what) ((void)0)
#endif

/* ---- Pool allocators ---- */

/* Forward declare -- defined in value type helpers section below */
static int reg_stricmp(const char *a, const char *b);

/* Nonzero when `key` points at a slot the key pool has handed out. A handle's
 * value comes from a caller, so this is asked before anything is read through it. */
static int reg_key_in_pool(const reg_key_t *key)
{
    uintptr_t base = (uintptr_t)reg_key_pool;
    uintptr_t at = (uintptr_t)key;

    return base != 0 && at >= base &&
           at - base < (uintptr_t)REG_KEY_POOL_SIZE * sizeof(reg_key_t) &&
           (at - base) % sizeof(reg_key_t) == 0;
}

/* Set once this boot's hives, defaults and number are in, when persistence is on. */
static uint8_t s_defaults_in;
static uint8_t hive_table_inited;

/* Whether KEY, or one above it, is gone after this boot. */
static int reg_is_volatile_locked(const reg_key_t *key)
{
    for (; key; key = key->parent)
        if (key->flags & REG_FLAG_VOLATILE)
            return 1;
    return 0;
}

/* Each hive has room of its own in the pools, by its number in the table; the last is
 * for what no hive saves, and for everything while persistence is off. The state
 * of a key says its room, and for one that a fact is in, which of those it is: so the
 * state of a key below it is known before either is there. Guarded by reg_lock, like
 * the pools. */
#define REG_ROOMS        (REG_HIVE_COUNT + 1u)
#define REG_ROOM_UNSAVED REG_HIVE_COUNT

typedef struct {
    uint32_t keys[REG_ROOMS];
    uint32_t values[REG_ROOMS];
} reg_rooms_t;

static reg_rooms_t s_reg_used;

/* The state of a key NAME: in PARENT, and in a key of STATE that is not there yet. */
static uint32_t reg_new_state_locked(const reg_key_t *parent, const char *name);
static uint32_t reg_state_below(uint32_t state, const char *name);

static uint32_t reg_room_of(uint32_t state)
{
    return state % REG_ROOMS;
}

static uint32_t reg_key_state_locked(const reg_key_t *key)
{
    return key->flags & REG_FLAG_VOLATILE ? REG_ROOM_UNSAVED : reg_new_state_locked(key->parent, key->name);
}

static uint32_t reg_min(uint32_t a, uint32_t b)
{
    return a < b ? a : b;
}

static uint32_t reg_keys_limit(uint32_t room)
{
    if (!hive_table_inited)
        return REG_KEY_POOL_SIZE;
    return room == REG_ROOM_UNSAVED ? REG_KEYS_UNSAVED : REG_KEYS_HIVE + (s_defaults_in ? 0u : REG_KEYS_DEFAULTS);
}

static uint32_t reg_values_limit(uint32_t room)
{
    if (!hive_table_inited)
        return REG_VALUE_POOL_SIZE;
    return room == REG_ROOM_UNSAVED ? REG_VALUES_UNSAVED : REG_VALUES_HIVE + (s_defaults_in ? 0u : REG_VALUES_DEFAULTS);
}

static uint32_t reg_keys_left(uint32_t room)
{
    uint32_t limit = reg_keys_limit(room), used = s_reg_used.keys[room], slots = REG_KEY_POOL_SIZE - reg_key_pool_next;

    return hive_table_inited ? reg_min(limit > used ? limit - used : 0u, slots) : slots;
}

static uint32_t reg_values_left(uint32_t room)
{
    uint32_t limit = reg_values_limit(room), used = s_reg_used.values[room];
    uint32_t slots = REG_VALUE_POOL_SIZE - reg_value_pool_next;

    return hive_table_inited ? reg_min(limit > used ? limit - used : 0u, slots) : slots;
}

static void reg_rooms_left(reg_rooms_t *left)
{
    uint32_t i;

    for (i = 0; i < REG_ROOMS; i++) {
        left->keys[i] = reg_keys_left(i);
        left->values[i] = reg_values_left(i);
    }
}

/* Take N slots for STATE out of LEFT, the keys or the values of a reg_rooms_t: 0 if
 * there are not as many. */
static int reg_take_room(uint32_t left[REG_ROOMS], uint32_t state, uint32_t n)
{
    if (left[reg_room_of(state)] < n)
        return 0;
    left[reg_room_of(state)] -= n;
    return 1;
}

static reg_key_t *reg_alloc_key(const char *name, uint32_t room)
{
    reg_key_t *k;

    /* The pool is frame-backed, so it is NULL until registry_init() has run. */
    if (!reg_key_pool || reg_keys_left(room) == 0)
        return (reg_key_t *)0;

    /* reg_leave() logs this: nothing is written to the serial line under the lock. */
    if (++s_reg_used.keys[room] == reg_keys_limit(room) * 9u / 10u) {
        reg_pool_warn_of = reg_keys_limit(room);
        reg_pool_warn = s_reg_used.keys[room];
    }
    k = &reg_key_pool[reg_key_pool_next++];
    reg_memset(k, 0, sizeof(reg_key_t));
    reg_strcpy(k->name, name, REG_MAX_KEY_NAME + 1);

    /* Default DACL: SY+BA=Full, BU=Read (static self-relative blob, NOT owned,
     * never freed).  Forward-looking storage for SeAccessCheck (TODO-15 s5);
     * tolerates NULL if the security subsystem has not initialized yet. */
    k->security_descriptor = SeCreateDefaultSD(SE_SD_TYPE_REGISTRY_KEY);
    k->flags = REG_FLAG_ALLOCATED;
    return k;
}

/* ---- Value index ----
 *
 * Every value hangs in one table hashed by its key and its folded name, so a set or
 * a query does not walk a key's values. The per-key list keeps the order that
 * RegEnumValue and a save read. An entry is a pool index plus one; 0 ends a chain. */

#define REG_VALUE_INDEX_SIZE 1024u

_Static_assert(REG_VALUE_POOL_SIZE < 0xFFFF, "a value index entry is 16 bits");
_Static_assert((REG_VALUE_INDEX_SIZE & (REG_VALUE_INDEX_SIZE - 1u)) == 0, "the value index size is a power of two");

static uint16_t reg_value_index[REG_VALUE_INDEX_SIZE];

#ifdef KERNEL_TESTS
static uint32_t s_test_value_compares;

/* Value names compared since the last call. */
uint32_t registry_test_value_compares(void)
{
    return __atomic_exchange_n(&s_test_value_compares, 0u, __ATOMIC_RELAXED);
}
#endif

static uint32_t reg_value_hash(const reg_key_t *key, const char *name)
{
    return reg_fnv1a(name) ^ (uint32_t)(((uintptr_t)key / sizeof(reg_key_t)) * 0x9E3779B1u);
}

static reg_value_t *reg_find_value(const reg_key_t *key, const char *name)
{
    uint32_t hash = reg_value_hash(key, name);
    uint16_t at = reg_value_index[hash & (REG_VALUE_INDEX_SIZE - 1u)];

    while (at) {
        reg_value_t *v = &reg_value_pool[at - 1u];

        if (v->owner == key && v->hash == hash) {
#ifdef KERNEL_TESTS
            __atomic_fetch_add(&s_test_value_compares, 1u, __ATOMIC_RELAXED);
#endif
            if (reg_stricmp(v->name, name) == 0)
                return v;
        }
        at = v->index_next;
    }
    return (reg_value_t *)0;
}

/* A new value at the head of the key's list, with no data yet. NULL: pool is full. */
static reg_value_t *reg_add_value(reg_key_t *key, const char *name, uint32_t type)
{
    reg_value_t *v;
    uint16_t *head;
    uint32_t room = reg_room_of(reg_key_state_locked(key));

    if (!reg_value_pool || reg_values_left(room) == 0)
        return (reg_value_t *)0;
    s_reg_used.values[room]++;

    v = &reg_value_pool[reg_value_pool_next++];
    reg_memset(v, 0, sizeof(reg_value_t));
    reg_strcpy(v->name, name, REG_MAX_VALUE_NAME + 1);
    v->type = type;
    v->owner = key;
    v->hash = reg_value_hash(key, v->name);
    head = &reg_value_index[v->hash & (REG_VALUE_INDEX_SIZE - 1u)];
    v->index_next = *head;
    *head = (uint16_t)(v - reg_value_pool + 1);
    v->next = key->values;
    key->values = v;
    key->value_count++;
    return v;
}

/* Take a value out of the index; the caller takes it off its key's list. */
static void reg_unindex_value(reg_value_t *v)
{
    uint16_t me = (uint16_t)(v - reg_value_pool + 1);
    uint16_t *at = &reg_value_index[v->hash & (REG_VALUE_INDEX_SIZE - 1u)];

    while (*at && *at != me)
        at = &reg_value_pool[*at - 1u].index_next;
    if (*at)
        *at = v->index_next;
    v->index_next = 0;
    v->owner = (reg_key_t *)0;
}

/* ---- Predefined handle resolution ---- */

static reg_key_t *reg_hkcu_locked(void);
static reg_key_t *reg_hkcr_locked(void);

/* The key a predefined handle stands for, NULL when `hkey` is not one (or when the
 * registry is not up). HKCU and HKCR are the keys they redirect to. */
static reg_key_t *reg_predefined_locked(HKEY hkey)
{
    if (hkey == HKEY_LOCAL_MACHINE)  return reg_root_hklm;
    if (hkey == HKEY_CURRENT_USER)   return reg_hkcu_locked();
    if (hkey == HKEY_CLASSES_ROOT)   return reg_hkcr_locked();
    if (hkey == HKEY_USERS)          return reg_root_hku;
    if (hkey == HKEY_CURRENT_CONFIG) return reg_root_hkcc;
    return (reg_key_t *)0;
}

/* ---- Child key management ---- */

static void reg_add_child(reg_key_t *parent, reg_key_t *child)
{
    uint32_t b;

    child->name_hash = reg_fnv1a(child->name);
    b = child->name_hash & (REG_CHILD_BUCKETS - 1);
    child->hash_next = parent->children[b];
    parent->children[b] = child;
    child->parent = parent;
    parent->child_count++;
}

static reg_key_t *reg_find_child(const reg_key_t *parent, const char *name)
{
    const uint32_t hash = reg_fnv1a(name);
    reg_key_t *c = parent->children[hash & (REG_CHILD_BUCKETS - 1)];

    /* A load looks up each of hundreds of names in one hold: the hash says no first. */
    for (; c; c = c->hash_next) {
        if (c->name_hash != hash)
            continue;
        REG_WORK(REG_WORK_CHILD_COMPARE);
        if (reg_stricmp(c->name, name) == 0)
            break;
    }
    return c;
}

/* A delete clears the name of every key it takes out, the deepest too, so a key of
 * the pool that still has its name is in the tree. A key outside the pool never is. */
static int reg_key_is_detached_locked(const reg_key_t *key)
{
    return !key || !reg_key_in_pool(key) || key->name[0] == '\0';
}

/* Under HKLM: what each boot finds out anew about the machine. Volatile whoever
 * makes them and whenever, so no hive holds them and a start never shows what
 * an earlier one found. Everything below them is as volatile. */
static const char *const s_fact_keys[] = {
    "HARDWARE",
    "SYSTEM\\Boot\\Device", "SYSTEM\\Boot\\Decision", "SYSTEM\\Boot\\Firmware", "SYSTEM\\Boot\\Trust",
    "SYSTEM\\Boot\\Entropy\\Diagnostics", "SYSTEM\\SecureBoot",
    "SOFTWARE\\Impossible\\FirmwareAdvisor",
};

/* Whether a key NAME in PARENT is at the first END characters of PATH, under HKLM. */
static int reg_is_at_locked(const reg_key_t *parent, const char *name, const char *path, uint32_t end)
{
    for (;;) {
        char part[REG_MAX_KEY_NAME + 1];
        uint32_t at = end, i;

        while (at > 0 && path[at - 1u] != '\\')
            at--;
        for (i = 0; at + i < end; i++)
            part[i] = path[at + i];
        part[i] = '\0';
        if (reg_stricmp(name, part) != 0 || !parent)
            return 0;
        if (at == 0)
            return parent == reg_root_hklm;
        end = at - 1u;
        name = parent->name;
        parent = parent->parent;
    }
}

/* Every key that one of those is in, which is saved like any other. */
static const char *const s_above_facts[] = {
    "SYSTEM", "SYSTEM\\Boot", "SYSTEM\\Boot\\Entropy", "SOFTWARE", "SOFTWARE\\Impossible",
};

#define REG_FACTS  (sizeof(s_fact_keys) / sizeof(s_fact_keys[0]))
#define REG_ABOVE  (sizeof(s_above_facts) / sizeof(s_above_facts[0]))
#define REG_STATES (REG_ROOMS * (1u + REG_ABOVE))

/* Whether a key NAME in PARENT is one of the facts. */
static int reg_is_fact_locked(const reg_key_t *parent, const char *name)
{
    uint32_t i;

    for (i = 0; i < REG_FACTS; i++)
        if (reg_is_at_locked(parent, name, s_fact_keys[i], (uint32_t)reg_strlen(s_fact_keys[i])))
            return 1;
    return 0;
}

/* Which of the keys above a fact a key NAME in PARENT is, from 1; 0 for none. */
static uint32_t reg_above_fact_locked(const reg_key_t *parent, const char *name)
{
    uint32_t i;

    for (i = 0; i < REG_ABOVE; i++)
        if (reg_is_at_locked(parent, name, s_above_facts[i], (uint32_t)reg_strlen(s_above_facts[i])))
            return i + 1u;
    return 0;
}

/* Whether PATH is NAME, in the key at ABOVE. */
static int reg_path_is_below(const char *path, const char *above, const char *name)
{
    while (*above && *above == *path) {
        above++;
        path++;
    }
    return !*above && *path == '\\' && reg_stricmp(path + 1, name) == 0;
}

static uint32_t reg_state_below(uint32_t state, const char *name)
{
    const char *above;
    uint32_t i;

    if (state < REG_ROOMS)
        return state;
    above = s_above_facts[state / REG_ROOMS - 1u];
    for (i = 0; i < REG_FACTS; i++)
        if (reg_path_is_below(s_fact_keys[i], above, name))
            return REG_ROOM_UNSAVED;
    for (i = 0; i < REG_ABOVE; i++)
        if (reg_path_is_below(s_above_facts[i], above, name))
            return reg_room_of(state) + REG_ROOMS * (i + 1u);
    return reg_room_of(state);
}

/* How deep KEY is in the hive that saves it, whose root is 0; -1 if none does. */
static int hive_depth_of(const reg_key_t *key)
{
    int depth = 0;

    if (!hive_mask_of(key))
        return -1;
    for (; key->parent->parent; key = key->parent)
        depth++;
    return depth;
}

/* Whether LEVELS of keys may go below KEY: a hive that nests deeper than its
 * reader goes could not be saved, for one key. */
static int hive_takes_levels(const reg_key_t *key, uint32_t levels)
{
    int depth = hive_depth_of(key);

    return depth < 0 || (uint32_t)depth + levels <= HIVE_MAX_PARSE_DEPTH;
}

/* The child named `name`, made when there is none. *created says which. NULL when the
 * parent is gone or the pool is full. */
static reg_key_t *reg_make_child_locked(reg_changes_t *ch, reg_key_t *parent, const char *name,
                                        uint32_t new_flags, int *created)
{
    reg_key_t *child;
    uint32_t room;

    *created = 0;
    if (reg_key_is_detached_locked(parent))
        return (reg_key_t *)0;
    child = reg_find_child(parent, name);
    if (child)
        return child;
    if (reg_is_fact_locked(parent, name))
        new_flags |= REG_FLAG_VOLATILE;
    room = new_flags & REG_FLAG_VOLATILE ? REG_ROOM_UNSAVED : reg_room_of(reg_new_state_locked(parent, name));
    if (room != REG_ROOM_UNSAVED && !hive_takes_levels(parent, 1u))
        return (reg_key_t *)0;
    child = reg_alloc_key(name, room);
    if (!child)
        return (reg_key_t *)0;
    child->flags |= new_flags;
    child->last_write_time = reg_now();
    reg_add_child(parent, child);
    parent->last_write_time = child->last_write_time;
    reg_note(ch, parent, REG_TELL_NAME);
    *created = 1;
    return child;
}
/* ---- HKCU / HKCR redirection ---- */

static char reg_current_user[REG_MAX_KEY_NAME + 1] = "Default";

/* HKCU is HKU\{current user}. The key is made again when someone deleted it, and
 * nobody is told: a lookup is not a change anyone asked for. */
static reg_key_t *reg_hkcu_locked(void)
{
    int created;

    if (!reg_root_hku)
        return (reg_key_t *)0;
    return reg_make_child_locked((reg_changes_t *)0, reg_root_hku, reg_current_user, 0, &created);
}

/* HKCR is HKLM\SOFTWARE\Classes; NULL when there is none. */
static reg_key_t *reg_hkcr_locked(void)
{
    reg_key_t *sw = reg_root_hklm ? reg_find_child(reg_root_hklm, "SOFTWARE") : (reg_key_t *)0;

    return sw ? reg_find_child(sw, "Classes") : (reg_key_t *)0;
}

/* Name the user HKCU belongs to from now on, and make the key. One hold, so no
 * lookup meets half a name. An empty name changes nothing. */
void reg_set_current_user(const char *username)
{
    uint64_t flags;

    if (!username || username[0] == '\0')
        return;
    flags = reg_enter();
    reg_strcpy(reg_current_user, username, REG_MAX_KEY_NAME + 1);
    (void)reg_hkcu_locked();
    reg_leave(flags);
}

/* ---- Initialization ---- */

static long reg_make_path_locked(reg_changes_t *ch, reg_key_t *start, const char *path, uint32_t final_flags,
                                 reg_key_t **out, reg_key_t **first_made);

/* The frames of both pools, or of neither: the first is given back when there are none
 * for the second, and *pools is then empty. */
int registry_make_pools(reg_pools_t *pools, uint64_t key_bytes, uint64_t value_bytes, reg_frames_alloc_fn alloc,
                        reg_frames_free_fn give_back)
{
    reg_memset(pools, 0, sizeof(*pools));
    pools->keys = alloc(key_bytes, &pools->keys_phys, &pools->keys_pages);
    if (!pools->keys)
        return 0;
    pools->values = alloc(value_bytes, &pools->values_phys, &pools->values_pages);
    if (pools->values)
        return 1;
    (void)give_back(pools->keys_phys, pools->keys_pages);
    reg_memset(pools, 0, sizeof(*pools));
    return 0;
}

boot_result_t registry_init(void)
{
    reg_key_t *sw, *fact, *made;
    uint64_t flags;
    uint32_t i;
    int created, roots;

    /* Back the key/value pools with frames reached through the HHDM. PMM is up
     * long before this (pmm_init runs in phase 0; registry_init is called from
     * phase 2). The PMM serializes its own bitmap, so the call is SMP-safe.
     * Allocation failure is fatal: without pools there is no tree to serve, so
     * the caller branches to boot recovery on BOOT_FATAL.
     *
     * The pools are zeroed through LOCALS and published LAST: pmm_alloc_pages_hhdm
     * does not zero, so assigning the global first would briefly expose a pool of
     * stale frame contents. Unreachable today (nothing reaches a pool before the
     * root keys exist, and x86 is TSO), but this file is arch-neutral and the
     * planned ARM64 port has no such store ordering.
     *
     * NOTE: the byte counts are explicit. These are pointers now, so
     * sizeof(reg_key_pool) would silently collapse to the size of a pointer
     * and zero only the first 8 bytes of the pool. */
    const uint32_t key_bytes =
        (uint32_t)((uint64_t)REG_KEY_POOL_SIZE * sizeof(reg_key_t));
    const uint32_t value_bytes =
        (uint32_t)((uint64_t)REG_VALUE_POOL_SIZE * sizeof(reg_value_t));

    if (!reg_key_pool) {
        reg_pools_t pools;

        if (!registry_make_pools(&pools, key_bytes, value_bytes, pmm_alloc_pages_hhdm, pmm_free_contiguous)) {
            klog(LOG_ERROR, "registry", "Registry: failed to allocate the key and value pools");
            return BOOT_FATAL;
        }
        reg_memset(pools.keys, 0, key_bytes);
        reg_memset(pools.values, 0, value_bytes);
        reg_key_pool_phys    = pools.keys_phys;
        reg_key_pool_pages   = pools.keys_pages;
        reg_value_pool_phys  = pools.values_phys;
        reg_value_pool_pages = pools.values_pages;
        reg_value_pool = (reg_value_t *)pools.values;
        reg_key_pool = (reg_key_t *)pools.keys;
    } else {
        reg_memset(reg_key_pool, 0, key_bytes);
        reg_memset(reg_value_pool, 0, value_bytes);
    }

    flags = reg_enter();
    reg_key_pool_next = 0;
    reg_value_pool_next = 0;
    reg_memset(&s_reg_used, 0, sizeof(s_reg_used));
    reg_memset(reg_value_index, 0, sizeof(reg_value_index));

    /* Create the five predefined root keys */
    reg_root_hklm = reg_alloc_key("HKEY_LOCAL_MACHINE", REG_ROOM_UNSAVED);
    reg_root_hkcu = reg_alloc_key("HKEY_CURRENT_USER", REG_ROOM_UNSAVED);
    reg_root_hkcr = reg_alloc_key("HKEY_CLASSES_ROOT", REG_ROOM_UNSAVED);
    reg_root_hku  = reg_alloc_key("HKEY_USERS", REG_ROOM_UNSAVED);
    reg_root_hkcc = reg_alloc_key("HKEY_CURRENT_CONFIG", REG_ROOM_UNSAVED);
    roots = reg_root_hklm && reg_root_hkcu && reg_root_hkcr && reg_root_hku && reg_root_hkcc;
    if (roots) {
        reg_root_hkcu->flags |= REG_FLAG_HKCU_REDIRECT;
        reg_root_hkcr->flags |= REG_FLAG_HKCR_MERGED;

        /* HKLM\SOFTWARE\Classes is what HKCR shows; HKU\Default what HKCU does. */
        (void)reg_make_child_locked((reg_changes_t *)0, reg_root_hklm, "SYSTEM", 0, &created);
        sw = reg_make_child_locked((reg_changes_t *)0, reg_root_hklm, "SOFTWARE", 0, &created);
        if (sw)
            (void)reg_make_child_locked((reg_changes_t *)0, sw, "Classes", 0, &created);
        for (i = 0; i < sizeof(s_fact_keys) / sizeof(s_fact_keys[0]); i++)
            (void)reg_make_path_locked((reg_changes_t *)0, reg_root_hklm, s_fact_keys[i], 0,
                                       &fact, &made);
        reg_strcpy(reg_current_user, "Default", REG_MAX_KEY_NAME + 1);
        (void)reg_hkcu_locked();
    }
    reg_leave(flags);
    if (!roots) {
        klog(LOG_ERROR, "registry", "Registry: failed to allocate root keys");
        /* No root keys -> registry is unusable; not a reduced-capability
         * state, so BOOT_FATAL (caller branches to boot recovery). */
        return BOOT_FATAL;
    }
    registry_ready = 1;

    klog(LOG_DEBUG, "registry",
         "Registry initialized (pool: %u/%u keys, %u/%u values)",
         (uint64_t)reg_keys_used(), (uint64_t)REG_KEY_POOL_SIZE,
         (uint64_t)reg_values_used(), (uint64_t)REG_VALUE_POOL_SIZE);

    return BOOT_OK;
}

/* ---- Pool statistics ---- */

uint32_t reg_keys_used(void)
{
    uint64_t flags = reg_enter();
    uint32_t used = reg_key_pool_next;

    reg_leave(flags);
    return used;
}

uint32_t reg_values_used(void)
{
    uint64_t flags = reg_enter();
    uint32_t used = reg_value_pool_next;

    reg_leave(flags);
    return used;
}

/* ============================================================================
 * Value Type Helpers
 * ============================================================================ */

/* ---- Type name for debug/display ---- */

const char *reg_type_name(uint32_t type)
{
    switch (type) {
        case REG_NONE:             return "REG_NONE";
        case REG_SZ:               return "REG_SZ";
        case REG_EXPAND_SZ:        return "REG_EXPAND_SZ";
        case REG_BINARY:           return "REG_BINARY";
        case REG_DWORD:            return "REG_DWORD";
        case REG_DWORD_BIG_ENDIAN: return "REG_DWORD_BIG_ENDIAN";
        case REG_LINK:             return "REG_LINK";
        case REG_MULTI_SZ:         return "REG_MULTI_SZ";
        case REG_QWORD:            return "REG_QWORD";
        default:                   return "REG_UNKNOWN";
    }
}

/* ---- REG_EXPAND_SZ expansion ---- */

/* Case-insensitive compare for variable names */
static int reg_stricmp(const char *a, const char *b)
{
    /* Case-insensitive by character via the compiled invariant fold, never the disk
     * NLS table. Original casing is preserved in the stored key; only the compare
     * folds. */
    for (;;) {
        uint32_t ca = nls_name_fold_next(&a);
        uint32_t cb = nls_name_fold_next(&b);

        if (ca != cb || ca == 0)
            return (int)ca - (int)cb;
    }
}

/* The text of a string value, NULL when nothing ends it: a value of the full size
 * may hold no NUL. A shorter one always has one after it (reg_put_value_locked). */
static const char *reg_value_text(const reg_value_t *v)
{
    uint32_t i;

    for (i = 0; i < REG_MAX_VALUE_SIZE; i++)
        if (v->data[i] == '\0')
            return (const char *)v->data;
    return (const char *)0;
}

/* How many bytes of a string value are its text: up to its NUL, or all of them. */
static uint32_t reg_text_len(const reg_value_t *v)
{
    uint32_t n = 0;

    while (n < v->data_size && v->data[n] != '\0')
        n++;
    return n;
}

static reg_key_t *reg_env_key(void)
{
    reg_key_t *key = reg_root_hklm ? reg_find_child(reg_root_hklm, "System") : (reg_key_t *)0;

    return key ? reg_find_child(key, "Environment") : (reg_key_t *)0;
}

/* Put N bytes at AT, as far as they fit before a NUL; returns where the next ones go. */
static uint32_t reg_put_text(char *dst, uint32_t dst_size, uint32_t at, const void *src, uint32_t n)
{
    if (at + 1 < dst_size)
        reg_memcpy(dst + at, src, n < dst_size - 1 - at ? n : dst_size - 1 - at);
    return at + n;
}

/* The bytes the whole expansion takes, its NUL included, with the variables of
 * HKLM\System\Environment. Writes what fits in dst_size, always ended; a size of 0
 * only measures. */
static uint32_t reg_expand_sz_locked(const char *src, uint32_t src_len, char *dst, uint32_t dst_size)
{
    uint32_t di = 0;
    const char *p = src;
    const char *const stop = src + src_len;
    const reg_key_t *env = (const reg_key_t *)0;
    int env_known = 0;

    while (p < stop) {
        const char *end = p + 1;
        const reg_value_t *var = (const reg_value_t *)0;

        while (end < stop && *end != '%')
            end++;
        if (*p == '%') {
            /* A name longer than a value's can be no variable: it stays as written. */
            if (end < stop && end > p + 1 && end - (p + 1) <= REG_MAX_VALUE_NAME) {
                char var_name[REG_MAX_VALUE_NAME + 1];
                uint32_t n = (uint32_t)(end - (p + 1));

                reg_memcpy(var_name, p + 1, n);
                var_name[n] = '\0';
                if (!env_known)
                    env = reg_env_key();
                env_known = 1;
                var = env ? reg_find_value(env, var_name) : (const reg_value_t *)0;
                if (var && var->type != REG_SZ && var->type != REG_EXPAND_SZ)
                    var = (const reg_value_t *)0;
            }
            if (end < stop && end > p + 1)
                end++;
            else
                end = p + 1;        /* no name, or no closing %: one character */
        }
        di = var ? reg_put_text(dst, dst_size, di, var->data, reg_text_len(var))
                 : reg_put_text(dst, dst_size, di, p, (uint32_t)(end - p));
        p = end;
    }
    if (dst_size)
        dst[di < dst_size ? di : dst_size - 1] = '\0';
    return di + 1;
}

uint32_t reg_expand_sz(const char *src, char *dst, uint32_t dst_size)
{
    uint64_t flags;
    uint32_t n;

    if (!src || !dst || dst_size == 0)
        return 0;
    flags = reg_enter();
    n = reg_expand_sz_locked(src, reg_strlen(src), dst, dst_size);
    reg_leave(flags);
    return n <= dst_size ? n : 0;
}

/* ---- REG_MULTI_SZ helpers ---- */

uint32_t reg_multi_sz_count(const uint8_t *data, uint32_t data_size)
{
    uint32_t count = 0;
    uint32_t i = 0;

    if (!data || data_size == 0)
        return 0;

    while (i < data_size) {
        if (data[i] == '\0') {
            /* Check for double-null (end of MULTI_SZ) */
            if (i + 1 >= data_size || data[i + 1] == '\0')
                break;
            count++;
            i++;
        } else {
            i++;
        }
    }
    /* Count the last string (before the double-null) */
    if (i > 0 && data[0] != '\0')
        count++;
    return count;
}

uint32_t reg_multi_sz_get_idx; /* suppress -Wunused warnings via linkage */

const char *reg_multi_sz_get(const uint8_t *data, uint32_t data_size,
                              uint32_t index)
{
    uint32_t cur = 0;
    uint32_t i = 0;

    if (!data || data_size == 0)
        return (const char *)0;

    while (i < data_size) {
        if (cur == index)
            return (const char *)&data[i];

        /* Skip past current string */
        while (i < data_size && data[i] != '\0')
            i++;
        i++;  /* skip the null terminator */

        /* Double-null = end */
        if (i >= data_size || data[i] == '\0')
            break;
        cur++;
    }
    return (const char *)0;
}

uint32_t reg_multi_sz_pack(const char **strings, uint32_t count,
                            uint8_t *out, uint32_t out_size)
{
    uint32_t pos = 0;
    uint32_t i;

    if (!strings || !out || out_size == 0)
        return 0;

    for (i = 0; i < count; i++) {
        const char *s = strings[i];
        if (!s) continue;

        /* Copy string including null terminator */
        while (*s) {
            if (pos >= out_size - 2)  /* need room for final double-null */
                return 0;
            out[pos++] = (uint8_t)*s++;
        }
        if (pos >= out_size - 1)
            return 0;
        out[pos++] = '\0';  /* null terminator for this string */
    }

    /* Final null for double-null termination */
    if (pos >= out_size)
        return 0;
    out[pos++] = '\0';

    return pos;
}

/* ---- REG_LINK helpers ---- */

/* Where a link key points: its unnamed REG_LINK value. NULL: not a link. */
static const char *reg_link_target(const reg_key_t *key)
{
    const reg_value_t *v;

    if (!(key->flags & REG_FLAG_LINK))
        return (const char *)0;
    v = reg_find_value(key, "");
    return v && v->type == REG_LINK ? reg_value_text(v) : (const char *)0;
}

/* ============================================================================
 * Win32-Compatible Key Operations
 * ============================================================================ */

/* ---- Handle pool ---- */

static reg_handle_t reg_handle_pool[REG_HANDLE_POOL_SIZE];
static uint8_t      reg_handle_used[REG_HANDLE_POOL_SIZE];

#ifdef KERNEL_TESTS
static unsigned unguarded_releases;

unsigned reg_test_unguarded_releases(void)
{
    return __atomic_load_n(&unguarded_releases, __ATOMIC_RELAXED);
}

static unsigned interruptible_claims;

unsigned reg_test_interruptible_claims(void)
{
    return __atomic_load_n(&interruptible_claims, __ATOMIC_RELAXED);
}
static void observe_handle_transition(unsigned *unguarded)
{
    if (irqs_enabled() || !spin_is_locked(&reg_lock))
        __atomic_fetch_add(unguarded, 1, __ATOMIC_RELAXED);
}
#endif

/* A handle on `key`, NULL when every slot is taken. */
static HKEY reg_alloc_handle(reg_key_t *key, uint32_t access)
{
    for (uint32_t i = 0; i < REG_HANDLE_POOL_SIZE; i++) {
        if (!reg_handle_used[i]) {
#ifdef KERNEL_TESTS
            observe_handle_transition(&interruptible_claims);
#endif
            reg_handle_pool[i].key = key;
            reg_handle_pool[i].access = access;
            reg_handle_used[i] = 1;
            return &reg_handle_pool[i];
        }
    }
    return (HKEY)0;
}

static int reg_handle_room(void)
{
    for (uint32_t i = 0; i < REG_HANDLE_POOL_SIZE; i++)
        if (!reg_handle_used[i])
            return 1;
    return 0;
}

/* The slot of an open handle, -1 for anything else. The value comes from a caller,
 * so it is compared as a number before anything is read through it. */
static int reg_handle_slot(HKEY hkey)
{
    uintptr_t off = (uintptr_t)hkey - (uintptr_t)reg_handle_pool;

    if (off >= sizeof(reg_handle_pool) || off % sizeof(reg_handle_pool[0]) != 0)
        return -1;
    off /= sizeof(reg_handle_pool[0]);
    return reg_handle_used[off] ? (int)off : -1;
}

/* ---- Predefined handle check ---- */

static int reg_is_predefined(HKEY hkey)
{
    uintptr_t v = (uintptr_t)hkey;
    return (v >= 0x80000000UL && v <= 0x80000005UL);
}

int RegIsPredefinedKey(HKEY hKey)
{
    return reg_is_predefined(hKey);
}

/* ---- KEY_* access-rights enforcement ----
 *
 * Every public RegXxx function turns its handle into a key here, and is told at the
 * same time whether the handle carries the rights the operation needs: both answers
 * hold for as long as the lock does. The granted mask is recorded on the handle when
 * it is opened; SeAccessCheck is currently stubbed always-grant (TODO-15 s5 not yet
 * built), so it equals what the caller asked for. Once SeAccessCheck lands, the open
 * path will narrow the mask against the key's DACL and this check stays unchanged.
 *
 * Predefined roots (HKLM/HKCU/...) carry full access: boot code and kernel subsystems
 * address them directly. A handle on a deleted or unloaded key is refused. */
/* Set under reg_lock when the last save begins. */
static uint8_t s_reg_closed;

static long reg_handle_key_locked(HKEY hKey, uint32_t required_mask, reg_key_t **key)
{
    reg_key_t *k;
    int slot;

    *key = (reg_key_t *)0;
    if (s_reg_closed && (required_mask & (KEY_SET_VALUE | KEY_CREATE_SUB_KEY | DELETE)))
        return ERROR_SHUTDOWN_IN_PROGRESS;
    if (reg_is_predefined(hKey)) {
        *key = reg_predefined_locked(hKey);
        return *key ? ERROR_SUCCESS : ERROR_INVALID_HANDLE;
    }
    slot = reg_handle_slot(hKey);
    if (slot < 0)
        return ERROR_INVALID_HANDLE;
    k = reg_handle_pool[slot].key;
    if (!k || k->name[0] == '\0')
        return ERROR_INVALID_HANDLE;
    if ((reg_handle_pool[slot].access & required_mask) != required_mask)
        return ERROR_ACCESS_DENIED;
    *key = k;
    return ERROR_SUCCESS;
}

long reg_check_access(HKEY hKey, uint32_t required_mask)
{
    uint64_t flags = reg_enter();
    reg_key_t *key;
    long rc = reg_handle_key_locked(hKey, required_mask, &key);

    reg_leave(flags);
    return rc;
}

/* ---- KCB (Key Control Block) LRU cache ----
 *
 * Remembers which child a name led to under which parent, so a key opened and
 * closed in a loop is found without hashing its name. A delete and an unload purge
 * the keys they take out, under the lock, so an entry in use is true.
 * Filled on every hop a walk resolves, and a closed key goes to the front. */
#define REG_KCB_CACHE_SIZE 32

typedef struct {
    reg_key_t *parent;
    reg_key_t *child;
    uint64_t   lru;          /* last-access stamp (0 = empty) */
} reg_kcb_entry_t;

static reg_kcb_entry_t reg_kcb_cache[REG_KCB_CACHE_SIZE];
static uint64_t        reg_kcb_clock  = 0;   /* monotonic LRU stamp source    */
static uint64_t        reg_kcb_hits   = 0;
static uint64_t        reg_kcb_misses = 0;

static reg_key_t *reg_kcb_lookup(const reg_key_t *parent, const char *name)
{
    for (uint32_t i = 0; i < REG_KCB_CACHE_SIZE; i++) {
        reg_kcb_entry_t *e = &reg_kcb_cache[i];

        if (e->lru != 0 && e->parent == parent && reg_stricmp(e->child->name, name) == 0) {
            e->lru = ++reg_kcb_clock;
            return e->child;
        }
    }
    return (reg_key_t *)0;
}

/* Put (parent, child) at the front, in the place of the least recently used. */
static void reg_kcb_insert(reg_key_t *parent, reg_key_t *child)
{
    reg_kcb_entry_t *victim = &reg_kcb_cache[0];

    if (!parent)
        return;
    for (uint32_t i = 0; i < REG_KCB_CACHE_SIZE; i++) {
        reg_kcb_entry_t *e = &reg_kcb_cache[i];

        if (e->lru != 0 && e->child == child) {
            victim = e;
            break;
        }
        if (e->lru < victim->lru)
            victim = e;
    }
    victim->parent = parent;
    victim->child  = child;
    victim->lru    = ++reg_kcb_clock;
}

/* Drop every entry that has `key` as parent or child. */
static void reg_kcb_purge_key(const reg_key_t *key)
{
    for (uint32_t i = 0; i < REG_KCB_CACHE_SIZE; i++) {
        reg_kcb_entry_t *e = &reg_kcb_cache[i];

        if (e->child == key || e->parent == key)
            e->lru = 0;
    }
}

/* Test/diagnostic accessor: current cumulative KCB hit / miss counts. */
void reg_kcb_get_stats(uint64_t *hits, uint64_t *misses)
{
    uint64_t flags = reg_enter();

    if (hits)   *hits   = reg_kcb_hits;
    if (misses) *misses = reg_kcb_misses;
    reg_leave(flags);
}

/* ---- Path walker ---- */

/* How many links one path may go through, a link to a link included. */
#define REG_MAX_LINK_HOPS 4u

/* The path component a walk is at. Guarded by reg_lock, and used up before a link is
 * followed, so a walk inside a walk may have it. */
static char reg_component[REG_MAX_KEY_NAME + 1];

/* Copy the component `p` starts with into reg_component and return its length.
 * 0: the component is longer than a key name can be, and names nothing. */
static uint32_t reg_take_component(const char *p)
{
    uint32_t n = 0;

    while (p[n] && p[n] != '\\') {
        if (n == REG_MAX_KEY_NAME)
            return 0;
        reg_component[n] = p[n];
        n++;
    }
    reg_component[n] = '\0';
    return n;
}

static const char *reg_skip_slashes(const char *p)
{
    while (*p == '\\')
        p++;
    return p;
}

/* Walk a backslash-separated path down from `start`, through the links it meets, to
 * the deepest key that exists. *rest is what is left of the path from there: empty
 * when the whole path exists. NULL when a component is too long to name a key, or a
 * link leads nowhere. An empty path is `start` itself, link or not. */
static reg_key_t *reg_walk_hops(reg_key_t *start, const char *path, const char **rest, uint32_t *hops)
{
    reg_key_t *cur = start;
    const char *p = reg_skip_slashes(path);
    int moved = 0;

    for (;;) {
        const char *target = reg_link_target(cur);
        reg_key_t *child;
        uint32_t n;

        if (target && (*p || moved)) {
            /* A link is an absolute path below HKLM. */
            if (*hops == 0)
                return (reg_key_t *)0;
            --*hops;
            cur = reg_walk_hops(reg_root_hklm, target, rest, hops);
            if (!cur || **rest)
                return (reg_key_t *)0;
        }
        if (!*p)
            break;
        n = reg_take_component(p);
        if (n == 0)
            return (reg_key_t *)0;
        child = reg_kcb_lookup(cur, reg_component);
        if (child) {
            reg_kcb_hits++;
        } else {
            reg_kcb_misses++;
            child = reg_find_child(cur, reg_component);
            if (!child)
                break;
            reg_kcb_insert(cur, child);
        }
        cur = child;
        moved = 1;
        p = reg_skip_slashes(p + n);
    }
    *rest = p;
    return cur;
}

static reg_key_t *reg_walk(reg_key_t *start, const char *path, const char **rest)
{
    uint32_t hops = REG_MAX_LINK_HOPS;

    return reg_walk_hops(start, path, rest, &hops);
}

/* The key a path names below `start`, NULL when there is none. */
static reg_key_t *reg_find_path(reg_key_t *start, const char *path)
{
    const char *rest = "";
    reg_key_t *key = path ? reg_walk(start, path, &rest) : start;

    return key && !*rest ? key : (reg_key_t *)0;
}

/* Whether the keys of PATH, the first of which is not in KEY, can all be made: takes
 * the room of each out of LEFT. *state is that of the last, volatile with LAST_VOLATILE. */
static long reg_path_fits_locked(const reg_key_t *key, const char *path, int last_volatile, reg_rooms_t *left,
                                 uint32_t *state)
{
    int depth = hive_depth_of(key), first = 1;
    long rc = ERROR_SUCCESS;

    for (; *path; first = 0) {
        uint32_t n = reg_take_component(path);

        if (n == 0)
            return ERROR_INVALID_PARAMETER;
        path = reg_skip_slashes(path + n);
        *state = first ? reg_new_state_locked(key, reg_component) : reg_state_below(*state, reg_component);
        if (last_volatile && !*path)
            *state = REG_ROOM_UNSAVED;
        if (*state != REG_ROOM_UNSAVED && ++depth > (int)HIVE_MAX_PARSE_DEPTH)
            return ERROR_INVALID_PARAMETER;
        if (!reg_take_room(left->keys, *state, 1u))
            rc = ERROR_OUTOFMEMORY;
    }
    return rc;
}

/* Make every key of `path` that is missing below `start`: all of them, or none when
 * the pool has no room. Only the last one gets `final_flags`. Marks the hive dirty
 * once, and notes one new name per parent. *first_made is the topmost key made, NULL
 * when the whole path was there. */
static long reg_make_path_locked(reg_changes_t *ch, reg_key_t *start, const char *path, uint32_t final_flags,
                                 reg_key_t **out, reg_key_t **first_made)
{
    const char *rest = "", *p;
    reg_key_t *cur = path ? reg_walk(start, path, &rest) : start;
    uint32_t state = 0;
    reg_rooms_t left;
    long rc;

    *out = (reg_key_t *)0;
    *first_made = (reg_key_t *)0;
    if (!cur)
        return ERROR_FILE_NOT_FOUND;
    if (*rest) {
        reg_rooms_left(&left);
        rc = reg_path_fits_locked(cur, rest, (final_flags & REG_FLAG_VOLATILE) != 0, &left, &state);
        if (rc != ERROR_SUCCESS)
            return rc;
    }
    for (p = rest; *p; ) {
        uint32_t n = reg_take_component(p);
        reg_key_t *child;
        int created;

        p = reg_skip_slashes(p + n);
        child = reg_make_child_locked(ch, cur, reg_component, *p ? 0u : final_flags, &created);
        if (!child)
            return ERROR_KEY_DELETED;      /* `start` is not in the tree */
        if (!*first_made)
            *first_made = child;
        reg_kcb_insert(cur, child);
        cur = child;
    }
    if (*first_made)
        reg_mark_dirty_locked(*first_made);
    *out = cur;
    return ERROR_SUCCESS;
}

/* ---- Change-notification engine (kernel-internal callback watchers) ----
 *
 * A fixed pool of watchers, each linked onto its key's `watchers` list. A change
 * notes the watchers it concerns while it holds the lock (reg_note) and calls them
 * once the lock is free (reg_leave_tell), so a callback may use the registry.
 *
 * The records of the changes being told (reg_changes_t, reg_runs) say whether a watcher
 * taken off is still at work elsewhere, so its owner does not free what the callback
 * reads, and whether a change is made inside a callback. Such a change is added to the
 * record around it and told in its next round, all that a round changed together:
 * callbacks never nest, and watchers that write what they watch cost a round, not a
 * call each for every call.
 *
 * The Win32-facing event/semaphore RegNotifyChangeKeyValue + NtNotifyChangeKey
 * path (KEY_NOTIFY enforcement + referenced hEvent objects + synchronous
 * completion status) lands with the registry syscall work; this is the
 * callback engine kernel subsystems register against directly. */
#define REG_NOTIFY_MAX_ROUNDS 4u        /* of one change and what its watchers change; what
                                         * the last round changes is told to nobody */

static reg_watcher_t reg_watcher_pool[REG_WATCHER_POOL_SIZE];
static uint64_t      reg_watcher_next_id = 1;   /* 64-bit: never wraps/reuses; 0 invalid */
static uint32_t      reg_watchers_live;         /* slots in use */
static uint8_t       reg_watcher_order[REG_WATCHER_POOL_SIZE];  /* those slots, the oldest first */
static reg_changes_t *reg_runs;                 /* changes being told, on their stacks */
static DEFINE_EVENT(reg_never, EVENT_MANUAL_RESET, 0);     /* never set: a wait on it is a blocked pause */

static int reg_can_sleep(void)
{
    return smp_cpu_id() == 0 && irqs_enabled() && KeGetCurrentIrql() < DISPATCH_LEVEL &&
           smp_this_cpu()->isr_depth == 0 && thread_current() != (struct thread *)0;
}

/* Who makes a change and calls its watchers: the thread, or the CPU where it runs no
 * threads (thread_current() is the boot CPU's). */
static const void *reg_runner(void)
{
    const struct thread *t = smp_cpu_id() == 0 ? thread_current() : (const struct thread *)0;

    return t ? (const void *)t : (const void *)smp_this_cpu();
}

/* Add the changes of FROM, made inside a callback of TO's, to TO's next round. A watcher
 * TO has yet to call hears of both at once, of the key it was noted for first. */
static void reg_changes_add(reg_changes_t *to, const reg_changes_t *from)
{
    for (uint32_t kind = 0; kind < REG_TELL_KINDS; kind++) {
        uint64_t more = from->now[kind] & ~(to->now[kind] | to->then[kind]);

        to->joined[kind] |= from->now[kind] & to->now[kind];
        to->then[kind] |= more;
        for (; more; more &= more - 1) {
            uint32_t slot = (uint32_t)__builtin_ctzll(more);

            to->key[kind][slot] = from->key[kind][slot];
        }
    }
}

/* What the last round changed is told to nobody. */
static int reg_next_round(reg_changes_t *ch)
{
    if (!(ch->then[REG_TELL_NAME] | ch->then[REG_TELL_LAST_SET]) || ch->round >= REG_NOTIFY_MAX_ROUNDS)
        return 0;
    for (uint32_t kind = 0; kind < REG_TELL_KINDS; kind++) {
        ch->now[kind] = ch->then[kind];
        ch->then[kind] = 0;
    }
    ch->round++;
    return 1;
}

/* A thread that another one ends inside a callback never returns from it, and its stack,
 * which holds the record, goes: the call is over, and what was still to tell with it.
 * A callback itself has to return (reg_notify_register). */
void registry_thread_gone(const struct thread *thr)
{
    uint64_t flags = reg_enter();
    reg_changes_t **at = &reg_runs;

    while (*at) {
        if ((*at)->owner == (const void *)thr)
            *at = (*at)->next;
        else
            at = &(*at)->next;
    }
    reg_leave(flags);
}

static void reg_note(reg_changes_t *ch, reg_key_t *key, uint32_t kind)
{
    static const uint32_t filter[REG_TELL_KINDS] = {
        [REG_TELL_NAME] = REG_NOTIFY_CHANGE_NAME,
        [REG_TELL_LAST_SET] = REG_NOTIFY_CHANGE_LAST_SET,
    };

    if (!ch || !reg_watchers_live || !reg_key_in_pool(key))
        return;
    for (const reg_key_t *level = key; level; level = level->parent) {
        for (const reg_watcher_t *w = level->watchers; w; w = w->next) {
            uint32_t slot = (uint32_t)(w - reg_watcher_pool);

            if ((w->filter & filter[kind]) == 0 || (level != key && !w->watch_subtree) ||
                (ch->now[kind] & (1ULL << slot)))
                continue;
            ch->now[kind] |= 1ULL << slot;
            ch->key[kind][slot] = (uint16_t)(key - reg_key_pool);
        }
    }
}

/* The root-to-leaf backslash path of `key`, built in buf from its end walking up: where
 * it starts. A path that does not fit loses its start. */
static const char *reg_build_key_path(const reg_key_t *key, char *buf, uint32_t size)
{
    uint32_t pos = size;

    buf[--pos] = '\0';
    for (const reg_key_t *k = key; k; k = k->parent) {
        uint32_t nlen = reg_strlen(k->name);

        uint32_t take = nlen < pos ? nlen : pos;

        pos -= take;
        reg_memcpy(buf + pos, k->name + nlen - take, take);
        if (k->parent) {               /* separator precedes every non-root level */
            if (pos == 0)
                break;
            buf[--pos] = '\\';
        }
    }
    return buf + pos;
}

/* Call the watchers of one kind, the newest first. Entered with the lock, which is free
 * during each call: a watcher taken off meanwhile has no bit left when its turn comes. */
static void reg_tell_kind(reg_changes_t *ch, uint32_t kind, const char *value_name, char path[REG_MAX_PATH],
                          uint64_t *flags)
{
    uint8_t slots[REG_WATCHER_POOL_SIZE];
    uint32_t n = 0;
    uint64_t now_ms;

    if (!ch->now[kind])
        return;
    for (uint32_t i = reg_watchers_live; i-- > 0; )
        if (ch->now[kind] & (1ULL << reg_watcher_order[i]))
            slots[n++] = reg_watcher_order[i];
    for (uint32_t i = 0; i < n; i++) {
        uint64_t bit = 1ULL << slots[i];
        reg_watcher_t *w = &reg_watcher_pool[slots[i]];
        const reg_key_t *key = &reg_key_pool[ch->key[kind][slots[i]]];
        reg_notify_fn callback = w->callback;
        void *ctx = w->ctx;
        const char *one, *where = "";      /* deleted since: there is no path to give */

        if (!(ch->now[kind] & bit))
            continue;
        ch->now[kind] &= ~bit;
        now_ms = uptime_ns() / 1000000ULL;
        if (w->coalesce_ms > 0 && w->last_fired_ms != 0 && now_ms - w->last_fired_ms < w->coalesce_ms)
            continue;
        w->last_fired_ms = now_ms;
        w->hit_count++;
        if (key->name[0])
            where = reg_build_key_path(key, path, REG_MAX_PATH);
        ch->calling = w->watcher_id;
        one = ch->round == 1 && !(ch->joined[kind] & bit) ? value_name : (const char *)0;
        reg_leave(*flags);

        callback(where, kind == REG_TELL_NAME ? REG_NOTIFY_CHANGE_NAME : REG_NOTIFY_CHANGE_LAST_SET,
                 one, ctx);

        *flags = reg_enter();
        ch->calling = 0;
    }
}

/* The changes are all noted: from here on, in the same hold, the record is on the list.
 * Made inside a callback, they are added to the record around it, and none are left. */
static void reg_changes_close_locked(reg_changes_t *ch)
{
    const void *me;

    if (!(ch->now[REG_TELL_NAME] | ch->now[REG_TELL_LAST_SET]))
        return;
    me = reg_runner();
    for (reg_changes_t *r = reg_runs; r; r = r->next) {
        if (r->owner != me)
            continue;
        reg_changes_add(r, ch);
        reg_changes_init(ch);
        return;
    }
    ch->owner = me;
    ch->next = reg_runs;
    reg_runs = ch;
}

/* Call the watchers closed changes concern, without the lock, and then those of what
 * they changed. A thread may be ended in a callback and never come back, so the caller
 * holds nothing it has to give back. `value_name` is the one value that changed, NULL
 * when there is no single one, as for what a callback changed. */
static __attribute__((noinline)) void reg_tell_changes(reg_changes_t *ch, const char *value_name)
{
    char path[REG_MAX_PATH];
    reg_changes_t **at;
    uint64_t flags;

    if (!ch->owner)
        return;
    flags = reg_enter();
    do {
        reg_tell_kind(ch, REG_TELL_NAME, (const char *)0, path, &flags);
        reg_tell_kind(ch, REG_TELL_LAST_SET, value_name, path, &flags);
    } while (reg_next_round(ch));
    for (at = &reg_runs; *at != ch; at = &(*at)->next)
        ;
    *at = ch->next;
    ch->owner = (const void *)0;
    reg_leave(flags);
}

static void reg_leave_tell(uint64_t flags, reg_changes_t *ch, const char *value_name)
{
    reg_changes_close_locked(ch);
    reg_leave(flags);
    reg_tell_changes(ch, value_name);
}

uint64_t reg_notify_register(HKEY hKey, uint32_t filter, int watch_subtree,
                             reg_notify_fn callback, void *ctx,
                             uint64_t coalesce_ms)
{
    uint64_t flags, id = 0;
    reg_key_t *key;

    if (!callback || filter == 0)
        return 0;
    flags = reg_enter();
    if (reg_handle_key_locked(hKey, 0, &key) == ERROR_SUCCESS) {
        for (uint32_t i = 0; i < REG_WATCHER_POOL_SIZE; i++) {
            reg_watcher_t *w = &reg_watcher_pool[i];

            if (w->active)
                continue;
            id = reg_watcher_next_id++;
            w->watcher_id    = id;
            w->key           = key;
            w->filter        = filter;
            w->watch_subtree = watch_subtree;
            w->callback      = callback;
            w->ctx           = ctx;
            w->hit_count     = 0;
            w->coalesce_ms   = coalesce_ms;
            w->last_fired_ms = 0;
            w->active        = 1;
            w->next          = key->watchers;
            key->watchers    = w;
            reg_watcher_order[reg_watchers_live++] = (uint8_t)i;
            break;
        }
    }
    reg_leave(flags);
    return id;
}

/* What is still to be told to it goes with it: its slot may have a new watcher by then. */
static void reg_watcher_retire(reg_watcher_t *w)
{
    uint32_t slot = (uint32_t)(w - reg_watcher_pool), at = 0;

    for (uint32_t kind = 0; kind < REG_TELL_KINDS; kind++) {
        for (reg_changes_t *r = reg_runs; r; r = r->next) {
            r->now[kind] &= ~(1ULL << slot);
            r->then[kind] &= ~(1ULL << slot);
        }
    }
    w->active = 0;
    w->key    = (reg_key_t *)0;
    w->next   = (reg_watcher_t *)0;
    while (reg_watcher_order[at] != slot)
        at++;
    reg_watchers_live--;
    __builtin_memmove(&reg_watcher_order[at], &reg_watcher_order[at + 1], reg_watchers_live - at);
}

/* Take a watcher off. Once this returns ERROR_SUCCESS or ERROR_FILE_NOT_FOUND, nobody
 * is inside its callback, and the caller may free the context. It waits for that.
 * Where it cannot (from a callback, this one included, at raised IRQL, with interrupts
 * off) it returns ERROR_IO_PENDING: the watcher is off and is called no more, but one
 * call is still running. Asking again, from outside a callback, waits for that one. */
long RegUnregisterNotify(uint64_t watcher_id)
{
    long rc = ERROR_FILE_NOT_FOUND;
    uint64_t flags;

    if (watcher_id == 0)
        return ERROR_INVALID_PARAMETER;
    flags = reg_enter();
    for (uint32_t i = 0; i < REG_WATCHER_POOL_SIZE; i++) {
        reg_watcher_t *w = &reg_watcher_pool[i];

        if (w->active && w->watcher_id == watcher_id) {
            reg_watcher_t **pp = &w->key->watchers;

            while (*pp != w)
                pp = &(*pp)->next;
            *pp = w->next;
            reg_watcher_retire(w);
            rc = ERROR_SUCCESS;
            break;
        }
    }
    for (;;) {
        const void *me = reg_runner();
        int busy = 0, nested = 0;

        for (const reg_changes_t *r = reg_runs; r; r = r->next) {
            nested |= r->owner == me;
            busy |= r->calling == watcher_id;
        }
        reg_leave(flags);
        if (!busy)
            return rc;
        if (nested || !reg_can_sleep())
            return ERROR_IO_PENDING;
        /* Blocked, not only asleep: the call may be another thread's of this CPU, of a
         * lower priority, or at a time when the scheduler does not preempt (boot). */
        (void)event_wait_timeout(&reg_never, 1u);
        flags = reg_enter();
    }
}

/* Take every watcher off a key that is going. A call already running goes on. */
static void reg_notify_unregister_all(reg_key_t *key)
{
    while (key->watchers) {
        reg_watcher_t *w = key->watchers;

        key->watchers = w->next;
        reg_watcher_retire(w);
    }
}
/* Convert a stored monotonic `last_write_time` (uptime_ns at mutation) to a
 * Windows FILETIME (100-ns intervals since 1601-01-01) at READ time.  Uses the
 * current wall-clock anchor minus the monotonic delta since the event; this
 * avoids the boot-order hazard where registry keys are populated before
 * wall_clock is sourced (mutation-time KeQuerySystemTime would read 0 there).
 * Returns 0 for never-written keys or before the wall clock is sourced. */
uint64_t reg_last_write_filetime(uint64_t stored_uptime_ns)
{
    uint64_t now_ns, delta_100ns;
    uint64_t now_ft;

    if (stored_uptime_ns == 0)
        return 0;
    if (!wall_clock_time_sourced())
        return 0;

    now_ft = (uint64_t)KeQuerySystemTime();
    now_ns = uptime_ns();

    /* Monotonic clock should never go backwards; clamp if it appears to. */
    if (now_ns <= stored_uptime_ns)
        return now_ft;

    delta_100ns = (now_ns - stored_uptime_ns) / 100u;
    if (delta_100ns > now_ft)   /* event predates the FILETIME epoch anchor */
        return 0;
    return now_ft - delta_100ns;
}

/* SeAccessCheck stub: grant what the caller requested.  MAXIMUM_ALLOWED maps
 * to full access.  A samDesired of 0 maps to full access as well: it is the
 * legacy "RegCreateKey without Ex" request that many kernel callers use to mean
 * "give me a working handle", and treating it as no-access would break them.
 * Non-zero restrictive masks (e.g. KEY_READ) are honored as-is, so a read-only
 * handle cannot write.  When TODO-15 s5 SeAccessCheck lands, the open path will
 * narrow the granted mask against the key DACL; the mask returned here is what
 * reg_check_access enforces per operation. */
static uint32_t reg_effective_access(uint32_t sam_desired)
{
    uint32_t out = sam_desired;

    /* Map GENERIC_* rights onto the registry-key GENERIC_MAPPING so a caller
     * requesting GENERIC_READ/WRITE/ALL gets usable specific KEY_* bits rather
     * than a zero-rights handle (KEY_EXECUTE == KEY_READ). */
    if (sam_desired & GENERIC_READ)    out |= KEY_READ;
    if (sam_desired & GENERIC_WRITE)   out |= KEY_WRITE;
    if (sam_desired & GENERIC_EXECUTE) out |= KEY_READ;
    if (sam_desired & GENERIC_ALL)     out |= KEY_ALL_ACCESS;
    out &= ~(GENERIC_READ | GENERIC_WRITE | GENERIC_EXECUTE | GENERIC_ALL);

    /* samDesired 0 (legacy "RegCreateKey" full request) and MAXIMUM_ALLOWED
     * both map to full access while SeAccessCheck is stubbed. */
    if (out == 0 || (sam_desired & MAXIMUM_ALLOWED))
        return KEY_ALL_ACCESS;
    return out;
}

/* Anti-escalation cap: until SeAccessCheck evaluates the key DACL at open time,
 * a handle opened FROM another handle cannot gain rights the source handle did
 * not already hold, so a KEY_READ handle cannot reopen the same subtree as
 * KEY_ALL_ACCESS and then write.  Predefined roots grant full access. */
static uint32_t reg_source_access(HKEY source)
{
    int slot = reg_handle_slot(source);

    return slot < 0 ? KEY_ALL_ACCESS : reg_handle_pool[slot].access;
}

/* Reject a subkey path whose depth exceeds REG_MAX_KEY_DEPTH levels or whose
 * any single component exceeds REG_MAX_KEY_NAME chars.  Returns ERROR_SUCCESS
 * or ERROR_INVALID_PARAMETER (API limits: key name max, path depth max). */
static long reg_validate_path_limits(const char *path)
{
    uint32_t depth = 0, comp = 0;
    const char *p;

    if (!path) return ERROR_SUCCESS;

    for (p = path; *p; p++) {
        if (*p == '\\') {
            if (comp > 0) depth++;
            comp = 0;
            continue;
        }
        comp++;
        if (comp > REG_MAX_KEY_NAME)
            return ERROR_INVALID_PARAMETER;
    }
    if (comp > 0) depth++;
    if (depth > REG_MAX_KEY_DEPTH)
        return ERROR_INVALID_PARAMETER;
    return ERROR_SUCCESS;
}

/* ---- RegOpenKeyEx ---- */

long RegOpenKeyEx(HKEY hKey, const char *lpSubKey, uint32_t ulOptions,
                  uint32_t samDesired, HKEY *phkResult)
{
    reg_key_t *key;
    uint64_t flags;
    long rc;

    (void)ulOptions;

    if (!phkResult)
        return ERROR_INVALID_PARAMETER;
    *phkResult = (HKEY)0;
    rc = reg_validate_path_limits(lpSubKey);
    if (rc != ERROR_SUCCESS)
        return rc;

    flags = reg_enter();
    rc = reg_handle_key_locked(hKey, 0, &key);
    if (rc == ERROR_SUCCESS) {
        key = reg_find_path(key, lpSubKey);
        if (!key) {
            rc = ERROR_FILE_NOT_FOUND;
        } else {
            /* SeAccessCheck stub grants the requested mask, capped to the source
             * handle's own grant (anti-escalation); recorded on the handle and
             * enforced per operation by reg_handle_key_locked. */
            *phkResult = reg_alloc_handle(key, reg_effective_access(samDesired) & reg_source_access(hKey));
            if (!*phkResult)
                rc = ERROR_OUTOFMEMORY;
        }
    }
    reg_leave(flags);
    return rc;
}

/* ---- RegCreateKeyEx ---- */

static long reg_create_locked(reg_changes_t *ch, HKEY hKey, const char *path, uint32_t options,
                              uint32_t sam, HKEY *out, int *made_last)
{
    reg_key_t *base, *key, *made = (reg_key_t *)0;
    const char *rest = "";
    long rc = reg_handle_key_locked(hKey, 0, &base);

    if (rc != ERROR_SUCCESS)
        return rc;
    rc = reg_validate_path_limits(path);
    if (rc != ERROR_SUCCESS)
        return rc;

    key = path ? reg_walk(base, path, &rest) : base;
    if (!key)
        return ERROR_FILE_NOT_FOUND;
    if (*rest) {
        /* Making a key needs KEY_CREATE_SUB_KEY on the parent handle; opening one that
         * exists does not. Nothing is made without a handle to give back. */
        rc = reg_handle_key_locked(hKey, KEY_CREATE_SUB_KEY, &base);
        if (rc != ERROR_SUCCESS)
            return rc;
        if (!reg_handle_room())
            return ERROR_OUTOFMEMORY;
        rc = reg_make_path_locked(ch, key, rest, (options & REG_OPTION_VOLATILE) ? REG_FLAG_VOLATILE : 0u,
                                  &key, &made);
        if (rc != ERROR_SUCCESS)
            return rc;
    }
    *made_last = made != (reg_key_t *)0;
    *out = reg_alloc_handle(key, reg_effective_access(sam) & reg_source_access(hKey));
    return *out ? ERROR_SUCCESS : ERROR_OUTOFMEMORY;
}

long RegCreateKeyEx(HKEY hKey, const char *lpSubKey, uint32_t dwReserved,
                    const char *lpClass, uint32_t dwOptions,
                    uint32_t samDesired, void *lpSecurityAttributes,
                    HKEY *phkResult, uint32_t *lpdwDisposition)
{
    reg_changes_t ch;
    uint64_t flags;
    HKEY handle = (HKEY)0;
    int made = 0;
    long rc;

    (void)dwReserved;
    (void)lpClass;
    (void)lpSecurityAttributes;

    if (!phkResult)
        return ERROR_INVALID_PARAMETER;
    *phkResult = (HKEY)0;

    reg_changes_init(&ch);
    flags = reg_enter();
    rc = reg_create_locked(&ch, hKey, lpSubKey, dwOptions, samDesired, &handle, &made);
    reg_leave_tell(flags, &ch, (const char *)0);
    if (rc != ERROR_SUCCESS)
        return rc;
    *phkResult = handle;
    if (lpdwDisposition)
        *lpdwDisposition = made ? REG_CREATED_NEW_KEY : REG_OPENED_EXISTING_KEY;
    return ERROR_SUCCESS;
}

/* ---- RegCloseKey ---- */

/* Close any handle, and do nothing for a value that is not an open one. */
static void reg_close_locked(HKEY hKey)
{
    int slot = reg_handle_slot(hKey);
    reg_key_t *key;

    if (slot < 0)
        return;
    key = reg_handle_pool[slot].key;
    reg_handle_pool[slot].key = (reg_key_t *)0;
    reg_handle_pool[slot].access = 0;
    reg_handle_used[slot] = 0;
#ifdef KERNEL_TESTS
    observe_handle_transition(&unguarded_releases);
#endif
    /* A key that is closed is often opened again: keep it at the front. */
    if (key && key->name[0])
        reg_kcb_insert(key->parent, key);
}

long RegCloseKey(HKEY hKey)
{
    uint64_t flags = reg_enter();

    reg_close_locked(hKey);
    reg_leave(flags);
    return ERROR_SUCCESS;
}
/* ---- Key deletion helpers ---- */

/* Take a child out of its parent's hash buckets. */
static void reg_remove_child(reg_key_t *parent, reg_key_t *child)
{
    reg_key_t **pp = &parent->children[child->name_hash & (REG_CHILD_BUCKETS - 1)];

    while (*pp && *pp != child)
        pp = &(*pp)->hash_next;
    if (!*pp)
        return;
    *pp = child->hash_next;
    child->hash_next = (reg_key_t *)0;
    child->parent = (reg_key_t *)0;
    parent->child_count--;
}

static int reg_key_is_memory_locked(const reg_key_t *key)
{
    return key && key->parent && key->parent->parent == reg_root_hklm &&
           reg_stricmp(key->parent->name, "SYSTEM") == 0 &&
           reg_stricmp(key->name, "Memory") == 0;
}

/* True when `key` is HKLM\SYSTEM\CrashControl or HKLM\SYSTEM\Recovery. */
static int reg_key_is_panic_leaf_locked(const reg_key_t *key)
{
    return key && key->parent && key->parent->parent == reg_root_hklm &&
           reg_stricmp(key->parent->name, "SYSTEM") == 0 &&
           (reg_stricmp(key->name, "CrashControl") == 0 ||
            reg_stricmp(key->name, "Recovery") == 0);
}

/* True when `key` is HKLM, HKLM\SYSTEM, HKLM\SYSTEM\CrashControl,
 * HKLM\SYSTEM\Recovery, or HKLM\SYSTEM\Memory. Caller MUST hold reg_lock. */
static int reg_key_affects_panic_policy_locked(const reg_key_t *key)
{
    if (!key || !reg_root_hklm)
        return 0;
    if (key == reg_root_hklm)
        return 1;
    if (key->parent == reg_root_hklm &&
        reg_stricmp(key->name, "SYSTEM") == 0)
        return 1;
    return reg_key_is_panic_leaf_locked(key) || reg_key_is_memory_locked(key);
}

/* A value whose change can move a published policy: the two panic values
 * and HKLM\SYSTEM\Memory\HeapMaxMiB. */
static int reg_value_affects_policy(const char *vname)
{
    return reg_stricmp(vname, "CrashOnCtrlScroll") == 0 ||
           reg_stricmp(vname, "AutoRestart") == 0 ||
           reg_stricmp(vname, "HeapMaxMiB") == 0;
}

/* The heap cap follows HKLM\SYSTEM\Memory\HeapMaxMiB as the tree holds it,
 * whatever mutation moved it (a value set or delete, a rename or delete of
 * Memory or an ancestor). Published under reg_lock, so it is
 * serialized with every mutation and enforced before any watcher is
 * notified; lock order is registry then heap. A missing or malformed value
 * means the default when it takes the place of one that was in force; without
 * one the heap keeps its own cap, or that of the boot command line. Only a changed
 * value is published, so an unrelated policy write never resets the cap. */
static uint32_t s_heap_policy_mib;
static int      s_heap_policy_bound;       /* the cap is the one the tree holds */
static uint64_t s_heap_max_cfg_gen;

/* Publish heap policy from an already-resolved HeapMaxMiB value (NULL when
 * deleted/absent). Avoids re-walking HKLM\SYSTEM\Memory on direct writes. */
static void reg_publish_heap_policy_value_locked(const reg_value_t *v)
{
    uint32_t mib = HEAP_DEFAULT_MAX_MIB_VALUE;
    int bound = v && v->type == REG_DWORD && v->data_size == sizeof(uint32_t);

    if (bound)
        reg_memcpy(&mib, v->data, sizeof(uint32_t));
    if (bound == s_heap_policy_bound && (!bound || mib == s_heap_policy_mib))
        return;
    s_heap_policy_bound = bound;
    s_heap_policy_mib = mib;
    (void)heap_set_max_mib_gen(mib, ++s_heap_max_cfg_gen);
}

static void reg_publish_heap_policy_locked(void)
{
    reg_key_t *sys, *mem;
    reg_value_t *v;

    sys = reg_root_hklm ? reg_find_child(reg_root_hklm, "SYSTEM") : (reg_key_t *)0;
    mem = sys ? reg_find_child(sys, "Memory") : (reg_key_t *)0;
    v = mem ? reg_find_value(mem, "HeapMaxMiB") : (reg_value_t *)0;
    reg_publish_heap_policy_value_locked(v);
}

/* Publish only the panic policy (CrashOnCtrlScroll + AutoRestart), skipping
 * the HKLM\SYSTEM\Memory scan for panic-only writes. */
static void reg_publish_panic_only_policy_locked(void)
{
    reg_key_t *sys, *cc, *rec;
    reg_value_t *v;
    uint32_t val = 0;

    if (!reg_root_hklm) {
        bugcheck_set_crash_on_ctrl_scroll(0);
        bugcheck_set_auto_restart_secs(BUGCHECK_DEFAULT_RESTART_SECS);
        return;
    }
    sys = reg_find_child(reg_root_hklm, "SYSTEM");
    cc = sys ? reg_find_child(sys, "CrashControl") : (reg_key_t *)0;
    v = cc ? reg_find_value(cc, "CrashOnCtrlScroll") : (reg_value_t *)0;
    if (v && v->type == REG_DWORD && v->data_size == sizeof(uint32_t)) {
        reg_memcpy(&val, v->data, sizeof(uint32_t));
        bugcheck_set_crash_on_ctrl_scroll(val != 0 ? 1u : 0u);
    } else {
        bugcheck_set_crash_on_ctrl_scroll(0);
    }

    rec = sys ? reg_find_child(sys, "Recovery") : (reg_key_t *)0;
    v = rec ? reg_find_value(rec, "AutoRestart") : (reg_value_t *)0;
    if (v && v->type == REG_DWORD && v->data_size == sizeof(uint32_t)) {
        reg_memcpy(&val, v->data, sizeof(uint32_t));
        bugcheck_set_auto_restart_secs((int32_t)val);
    } else {
        bugcheck_set_auto_restart_secs(BUGCHECK_DEFAULT_RESTART_SECS);
    }
}

static void reg_publish_panic_policy_locked(void)
{
    reg_publish_heap_policy_locked();
    reg_publish_panic_only_policy_locked();
}
static void reg_drop_values(reg_key_t *key)
{
    while (key->values) {
        reg_value_t *v = key->values;

        key->values = v->next;
        reg_unindex_value(v);
        v->name[0] = '\0';
        v->next = (reg_value_t *)0;
    }
    key->value_count = 0;
}

/* Pool indices of the keys a delete or a copy still has to visit. Every key is put
 * here once, so it never overflows. Guarded by reg_lock. */
static uint16_t reg_worklist[REG_KEY_POOL_SIZE];

/* Put the children of `key` on the worklist and return its new length. */
static uint32_t reg_push_children(const reg_key_t *key, uint32_t sp)
{
    for (uint32_t b = 0; b < REG_CHILD_BUCKETS; b++)
        for (const reg_key_t *c = key->children[b]; c; c = c->hash_next)
            reg_worklist[sp++] = (uint16_t)(c - reg_key_pool);
    return sp;
}

/* Take a key and everything below it out of the tree, in the caller's one hold: each
 * loses its name, values, watchers and cache entries, so a handle still open on any of
 * them is refused from here on. What the parent has to show for it is the caller's:
 * reg_lost_names_locked(). Returns whether the panic policy may have changed. */
static int reg_take_tree_out_locked(reg_key_t *key)
{
    int affects = reg_key_affects_panic_policy_locked(key);
    uint32_t sp = 0;

    reg_remove_child(key->parent, key);
    reg_worklist[sp++] = (uint16_t)(key - reg_key_pool);
    while (sp > 0) {
        reg_key_t *cur = &reg_key_pool[reg_worklist[--sp]];

        sp = reg_push_children(cur, sp);
        reg_memset(cur->children, 0, sizeof(cur->children));
        cur->child_count = 0;
        reg_drop_values(cur);
        reg_kcb_purge_key(cur);
        reg_notify_unregister_all(cur);
        cur->parent = (reg_key_t *)0;
        cur->hash_next = (reg_key_t *)0;
        cur->name[0] = '\0';
        cur->flags = 0;
    }
    return affects;
}

/* Keys below `parent` went, one or all: published, stamped and noted once. */
static void reg_lost_names_locked(reg_changes_t *ch, reg_key_t *parent, int affects)
{
    parent->last_write_time = uptime_ns();
    if (affects)
        reg_publish_panic_policy_locked();
    reg_note(ch, parent, REG_TELL_NAME);
}

static void reg_remove_tree_locked(reg_changes_t *ch, reg_key_t *key)
{
    reg_key_t *parent = key->parent;

    reg_mark_dirty_locked(key);        /* while the way up still exists */
    reg_lost_names_locked(ch, parent, reg_take_tree_out_locked(key));
}

/* ---- RegDeleteKey ---- */

/* A root and the root of a hive in the table stay; so does a key that has children. */
static long reg_delete_key_locked(reg_changes_t *ch, reg_key_t *key)
{
    if (!key->parent || key->child_count > 0 || hive_is_root(key))
        return ERROR_ACCESS_DENIED;
    reg_remove_tree_locked(ch, key);
    return ERROR_SUCCESS;
}

long RegDeleteKey(HKEY hKey, const char *lpSubKey)
{
    reg_changes_t ch;
    reg_key_t *key;
    uint64_t flags;
    long rc;

    reg_changes_init(&ch);
    flags = reg_enter();
    rc = reg_handle_key_locked(hKey, DELETE, &key);
    if (rc == ERROR_SUCCESS)
        rc = !lpSubKey || lpSubKey[0] == '\0' ? ERROR_INVALID_PARAMETER : reg_validate_path_limits(lpSubKey);
    if (rc == ERROR_SUCCESS) {
        key = reg_find_path(key, lpSubKey);
        rc = key ? reg_delete_key_locked(&ch, key) : ERROR_FILE_NOT_FOUND;
    }
    reg_leave_tell(flags, &ch, (const char *)0);
    return rc;
}

long reg_delete_key(HKEY hKey)
{
    reg_changes_t ch;
    reg_key_t *key;
    uint64_t flags;
    long rc;

    reg_changes_init(&ch);
    flags = reg_enter();
    rc = reg_handle_key_locked(hKey, DELETE, &key);
    if (rc == ERROR_SUCCESS && key->child_count > 0)
        rc = ERROR_KEY_HAS_CHILDREN;
    if (rc == ERROR_SUCCESS)
        rc = reg_delete_key_locked(&ch, key);
    if (rc == ERROR_SUCCESS)
        reg_close_locked(hKey);
    reg_leave_tell(flags, &ch, (const char *)0);
    return rc;
}

/* ---- RegRenameKey ---- */

/* True for structural keys that other subsystems resolve by fixed name/pointer
 * and therefore must never be renamed: the hive roots (SYSTEM/SOFTWARE/HARDWARE
 * under HKLM, Default under HKU -- the hive table maps them by fixed name), and
 * the HKLM\SOFTWARE\Classes backing key (reg_hkcr_locked finds it by name, so
 * renaming it would make every HKCR operation return an invalid handle). */
static int reg_is_structural_key(const reg_key_t *key)
{
    return key->parent == reg_root_hklm || key->parent == reg_root_hku || key == reg_hkcr_locked();
}

static long reg_rename_locked(reg_changes_t *ch, reg_key_t *key, const char *new_name)
{
    reg_key_t *parent = key->parent, *existing;
    uint32_t len = 0, room;
    int affects;

    if (!parent || reg_is_structural_key(key))
        return ERROR_ACCESS_DENIED;

    /* One component: a '\\' would be stored as it is but read back as a separator, and
     * the key could not be reached by the name it is listed under. */
    while (new_name[len] && new_name[len] != '\\' && len <= REG_MAX_KEY_NAME)
        len++;
    if (len == 0 || len > REG_MAX_KEY_NAME || new_name[len])
        return ERROR_INVALID_PARAMETER;

    existing = reg_find_child(parent, new_name);
    if (existing && existing != key)
        return ERROR_ALREADY_EXISTS;

    /* What is in it would be a fact at the next start, and left out. */
    if (!existing && !reg_is_volatile_locked(key) &&
        (reg_is_fact_locked(parent, new_name) || reg_above_fact_locked(parent, new_name)))
        return ERROR_ACCESS_DENIED;

    /* The next start may make the old name again, beside what is saved of this one. A
     * hive with room left has enough for all that a start makes; a full one has not. */
    room = reg_room_of(reg_key_state_locked(key));
    if (!existing && room != REG_ROOM_UNSAVED && (reg_keys_left(room) == 0 || reg_values_left(room) == 0))
        return ERROR_OUTOFMEMORY;

    affects = reg_key_affects_panic_policy_locked(key);
    reg_remove_child(parent, key);
    reg_strcpy(key->name, new_name, REG_MAX_KEY_NAME + 1);
    reg_add_child(parent, key);
    if (affects || reg_key_affects_panic_policy_locked(key))
        reg_publish_panic_policy_locked();
    parent->last_write_time = uptime_ns();
    key->last_write_time = parent->last_write_time;
    reg_mark_dirty_locked(key);
    reg_note(ch, parent, REG_TELL_NAME);
    return ERROR_SUCCESS;
}

/* Rename the key `lpSubKeyName` names below the handle; without one, the handle's own. */
long RegRenameKey(HKEY hKey, const char *lpSubKeyName, const char *lpNewKeyName)
{
    reg_changes_t ch;
    reg_key_t *key;
    uint64_t flags;
    long rc;

    if (!lpNewKeyName)
        return ERROR_INVALID_PARAMETER;
    reg_changes_init(&ch);
    flags = reg_enter();
    rc = reg_handle_key_locked(hKey, DELETE, &key);   /* the old name goes */
    if (rc == ERROR_SUCCESS)
        rc = reg_validate_path_limits(lpSubKeyName);
    if (rc == ERROR_SUCCESS) {
        key = reg_find_path(key, lpSubKeyName);
        rc = key ? reg_rename_locked(&ch, key, lpNewKeyName) : ERROR_FILE_NOT_FOUND;
    }
    reg_leave_tell(flags, &ch, (const char *)0);
    return rc;
}

/* ---- Unload ---- */

/* Take a loaded hive out of the tree: the key `path` names below `root`, with all that
 * is below it. The root of a hive in the table cannot be unloaded. */
long reg_unload_key(HKEY root, const char *path)
{
    reg_changes_t ch;
    reg_key_t *key;
    uint64_t flags;
    long rc;

    reg_changes_init(&ch);
    flags = reg_enter();
    rc = s_reg_closed ? ERROR_SHUTDOWN_IN_PROGRESS : reg_handle_key_locked(root, 0, &key);
    if (rc == ERROR_SUCCESS)
        rc = reg_validate_path_limits(path);
    if (rc == ERROR_SUCCESS) {
        key = reg_find_path(key, path);
        if (!key)
            rc = ERROR_FILE_NOT_FOUND;
        else if (!key->parent || hive_is_root(key))
            rc = ERROR_ACCESS_DENIED;
        else
            reg_remove_tree_locked(&ch, key);
    }
    reg_leave_tell(flags, &ch, (const char *)0);
    return rc;
}

/* ---- RegDeleteTree ---- */

/* Empty a key: everything below it and its values go, the key stays. */
static long reg_clear_locked(reg_changes_t *ch, reg_key_t *key)
{
    if (hive_is_parent(key))
        return ERROR_ACCESS_DENIED;
    if (key->child_count > 0) {
        int affects = 0;

        reg_mark_dirty_locked(key);
        for (uint32_t b = 0; b < REG_CHILD_BUCKETS; b++)
            while (key->children[b])
                affects |= reg_take_tree_out_locked(key->children[b]);
        reg_lost_names_locked(ch, key, affects);
    }
    if (key->values) {
        reg_drop_values(key);
        key->last_write_time = uptime_ns();
        reg_mark_dirty_locked(key);
        if (reg_key_affects_panic_policy_locked(key))
            reg_publish_panic_policy_locked();
        reg_note(ch, key, REG_TELL_LAST_SET);
    }
    return ERROR_SUCCESS;
}

long RegDeleteTree(HKEY hKey, const char *lpSubKey)
{
    reg_changes_t ch;
    reg_key_t *key;
    uint64_t flags;
    long rc;

    reg_changes_init(&ch);
    flags = reg_enter();
    rc = reg_handle_key_locked(hKey, DELETE, &key);
    if (rc == ERROR_SUCCESS)
        rc = reg_validate_path_limits(lpSubKey);
    if (rc == ERROR_SUCCESS) {
        if (!lpSubKey || lpSubKey[0] == '\0') {
            rc = reg_clear_locked(&ch, key);
        } else {
            key = reg_find_path(key, lpSubKey);
            if (!key)
                rc = ERROR_FILE_NOT_FOUND;
            else if (!key->parent || hive_is_root(key))
                rc = ERROR_ACCESS_DENIED;
            else
                reg_remove_tree_locked(&ch, key);
        }
    }
    reg_leave_tell(flags, &ch, (const char *)0);
    return rc;
}

/* ============================================================================
 * Win32-Compatible Value Operations
 * ============================================================================ */

/* ---- RegSetValueEx ---- */

/* Set a value, made when the key has none of that name (NULL or empty: the unnamed
 * one). Publishes a policy the value carries and notes the change. The hive is the
 * caller's to mark: one read from the disk at start-up is not a change to save. */
static long reg_store_value_locked(reg_changes_t *ch, reg_key_t *key, const char *name, uint32_t type,
                                 const uint8_t *data, uint32_t size)
{
    reg_value_t *v;

    if (size > REG_MAX_VALUE_SIZE || (!data && size > 0))
        return ERROR_INVALID_PARAMETER;
    if (!name)
        name = "";
    if (reg_strlen(name) > REG_MAX_VALUE_NAME)
        return ERROR_INVALID_PARAMETER;     /* cut short, it would be a second value of another's name */
    if (reg_key_is_detached_locked(key))
        return ERROR_INVALID_HANDLE;

    v = reg_find_value(key, name);
    if (!v)
        v = reg_add_value(key, name, type);
    if (!v)
        return ERROR_OUTOFMEMORY;
    v->type = type;
    v->data_size = size;
    if (size > 0)
        reg_memcpy(v->data, data, size);
    if (size < REG_MAX_VALUE_SIZE)
        v->data[size] = '\0';               /* what a longer value left is no part of this text */

    if (reg_stricmp(name, "HeapMaxMiB") == 0) {
        if (reg_key_is_memory_locked(key))
            reg_publish_heap_policy_value_locked(v);
    } else if (reg_key_is_panic_leaf_locked(key) && reg_value_affects_policy(name)) {
        reg_publish_panic_only_policy_locked();
    }
    key->last_write_time = reg_now();
    reg_note(ch, key, REG_TELL_LAST_SET);
    return ERROR_SUCCESS;
}

static long reg_put_value_locked(reg_changes_t *ch, reg_key_t *key, const char *name, uint32_t type,
                                 const uint8_t *data, uint32_t size)
{
    long rc = reg_store_value_locked(ch, key, name, type, data, size);

    if (rc == ERROR_SUCCESS)
        reg_mark_dirty_locked(key);
    return rc;
}

long RegSetValueEx(HKEY hKey, const char *lpValueName, uint32_t Reserved,
                   uint32_t dwType, const uint8_t *lpData, uint32_t cbData)
{
    reg_changes_t ch;
    reg_key_t *key;
    uint64_t flags;
    long rc;

    (void)Reserved;

    reg_changes_init(&ch);
    flags = reg_enter();
    rc = reg_handle_key_locked(hKey, KEY_SET_VALUE, &key);
    if (rc == ERROR_SUCCESS)
        rc = reg_put_value_locked(&ch, key, lpValueName, dwType, lpData, cbData);
    reg_leave_tell(flags, &ch, lpValueName);
    return rc;
}

/* ---- The stop screen's record ----
 *
 * What stopped the system, kept in HKLM\SYSTEM\LastBugCheck for the next boot. The
 * caller is about to halt, with the other CPUs stopped or stopping, and one of them, or
 * this CPU itself, may hold the lock: so it waits a bounded time and then does without.
 * Nothing is logged, nobody is told, and no clock is read. */

#define REG_STOP_TRIES 1000000u   /* far longer than any holder, well under a second */

#ifdef KERNEL_TESTS
static uint32_t s_stop_interruptible;   /* the last record was written with interrupts on */

uint32_t registry_test_stop_interruptible(void)
{
    return s_stop_interruptible;
}
#endif

void registry_record_stop(uint32_t code, const uint64_t params[4], uint64_t now_ns)
{
    static const char *const names[] = { "Param1", "Param2", "Param3", "Param4" };
    reg_key_t *key, *made;
    uint32_t tries = 0;
    /* Off for the whole hold: an interrupt here may use the registry, and would wait
     * for this lock for ever. */
    uint64_t flags = local_irq_save();

    while (!spin_trylock(&reg_lock)) {
        if (++tries == REG_STOP_TRIES) {
            local_irq_restore(flags);
            return;
        }
        __asm__ volatile ("pause");
    }
#ifdef KERNEL_TESTS
    s_stop_interruptible = (uint32_t)irqs_enabled();
#endif
    reg_stop_time = now_ns ? now_ns : 1u;
    if (reg_make_path_locked((reg_changes_t *)0, reg_root_hklm, "SYSTEM\\LastBugCheck", 0, &key, &made) ==
        ERROR_SUCCESS) {
        (void)reg_put_value_locked((reg_changes_t *)0, key, "Code", REG_DWORD, (const uint8_t *)&code, 4);
        for (uint32_t i = 0; i < 4; i++) {
            uint32_t low = (uint32_t)params[i];

            (void)reg_put_value_locked((reg_changes_t *)0, key, names[i], REG_DWORD, (const uint8_t *)&low, 4);
        }
    }
    reg_stop_time = 0;
    spin_tryunlock(&reg_lock);
    local_irq_restore(flags);
}

/* ---- RegCopyTree ----
 *
 * One hold from the first key to the last: the source is copied as it stood at one
 * moment, nobody sees half a copy, and the room is there before the first key is
 * made. A watcher hears of the whole copy once. */

/* Where each key on the worklist is copied to. Guarded by reg_lock. */
static uint16_t reg_copy_to[REG_KEY_POOL_SIZE];
static uint8_t  reg_copy_state[REG_KEY_POOL_SIZE];
#define REG_COPY_NEW 0xFFFFu        /* to a key that is not there yet */
_Static_assert(REG_KEY_POOL_SIZE < REG_COPY_NEW, "a worklist entry is 16 bits");

static int reg_is_at_or_below(const reg_key_t *key, const reg_key_t *top)
{
    while (key && key != top)
        key = key->parent;
    return key != (reg_key_t *)0;
}

static long reg_copy_locked(reg_changes_t *ch, reg_key_t *src, reg_key_t *dst, uint32_t *nkeys, uint32_t *nvals)
{
    reg_rooms_t left;
    uint32_t sp;
    long rc;

    /* Neither may hold the other: a copy into its own source never ends, and one into
     * an ancestor of the source may write into the tree it is reading. */
    if (reg_is_at_or_below(dst, src) || reg_is_at_or_below(src, dst))
        return ERROR_INVALID_PARAMETER;

    /* Pool slots are not given back, so a copy that would run out, or go deeper than a
     * hive is read, makes nothing: the same walk as below, on what is there now. */
    reg_rooms_left(&left);
    *nvals = *nkeys = 0;
    reg_worklist[0] = (uint16_t)(src - reg_key_pool);
    reg_copy_to[0] = (uint16_t)(dst - reg_key_pool);
    reg_copy_state[0] = (uint8_t)reg_key_state_locked(dst);
    for (sp = 1; sp > 0; ) {
        const reg_key_t *from = &reg_key_pool[reg_worklist[--sp]], *up;
        const reg_key_t *to = reg_copy_to[sp] == REG_COPY_NEW ? (reg_key_t *)0 : &reg_key_pool[reg_copy_to[sp]];
        uint32_t state = reg_copy_state[sp], end = reg_push_children(from, sp);

        for (const reg_value_t *v = from->values; v; v = v->next, (*nvals)++)
            if (!(to && reg_find_value(to, v->name)) && !reg_take_room(left.values, state, 1u))
                return ERROR_OUTOFMEMORY;
        for (; sp < end; sp++, (*nkeys)++) {
            const reg_key_t *kid = &reg_key_pool[reg_worklist[sp]];
            const reg_key_t *have = to ? reg_find_child(to, kid->name) : (reg_key_t *)0;
            uint32_t its = have ? reg_key_state_locked(have) : to ? reg_new_state_locked(to, kid->name)
                                     : reg_state_below(state, kid->name);
            int depth = dst->parent ? hive_depth_of(dst) : -1;     /* a hive's root is one below HKLM or HKU */

            if (!have && !reg_take_room(left.keys, its, 1u))
                return ERROR_OUTOFMEMORY;
            for (up = kid; up != src; up = up->parent)
                depth++;
            if (its != REG_ROOM_UNSAVED && depth > (int)HIVE_MAX_PARSE_DEPTH)
                return ERROR_INVALID_PARAMETER;
            reg_copy_to[sp] = have ? (uint16_t)(have - reg_key_pool) : REG_COPY_NEW;
            reg_copy_state[sp] = (uint8_t)its;
        }
    }

    sp = 0;
    reg_worklist[sp] = (uint16_t)(src - reg_key_pool);
    reg_copy_to[sp++] = (uint16_t)(dst - reg_key_pool);
    while (sp > 0) {
        const reg_key_t *from = &reg_key_pool[reg_worklist[--sp]];
        reg_key_t *to = &reg_key_pool[reg_copy_to[sp]];
        uint32_t end = reg_push_children(from, sp);

        for (const reg_value_t *v = from->values; v; v = v->next) {
            rc = reg_put_value_locked(ch, to, v->name, v->type, v->data, v->data_size);
            if (rc != ERROR_SUCCESS)
                return rc;
        }
        for (; sp < end; sp++) {
            int created;
            reg_key_t *child = reg_make_child_locked(ch, to, reg_key_pool[reg_worklist[sp]].name, 0, &created);

            if (!child)
                return ERROR_OUTOFMEMORY;
            child->last_write_time = uptime_ns();
            reg_mark_dirty_locked(child);  /* below a root, each child may be in a hive of its own */
            reg_copy_to[sp] = (uint16_t)(child - reg_key_pool);
        }
    }
    dst->last_write_time = uptime_ns();
    reg_mark_dirty_locked(dst);
    return ERROR_SUCCESS;
}

long RegCopyTree(HKEY hKeySrc, const char *lpSubKey, HKEY hKeyDest)
{
    uint32_t nkeys = 0, nvals = 0;
    reg_key_t *src, *dst;
    reg_changes_t ch;
    uint64_t flags;
    long rc;

    reg_changes_init(&ch);
    flags = reg_enter();
    rc = reg_handle_key_locked(hKeySrc, KEY_READ, &src);
    if (rc == ERROR_SUCCESS)
        rc = reg_handle_key_locked(hKeyDest, KEY_WRITE, &dst);
    if (rc == ERROR_SUCCESS)
        rc = reg_validate_path_limits(lpSubKey);
    if (rc == ERROR_SUCCESS) {
        src = reg_find_path(src, lpSubKey);
        rc = src ? reg_copy_locked(&ch, src, dst, &nkeys, &nvals) : ERROR_FILE_NOT_FOUND;
    }
    reg_leave_tell(flags, &ch, (const char *)0);
    if (rc == ERROR_SUCCESS)
        klog(LOG_DEBUG, "registry", "CopyTree: %u keys, %u values", (uint64_t)nkeys, (uint64_t)nvals);
    return rc;
}
/* ---- RegSaveKey / RegRestoreKey (privilege-gated subtree export/import) ----
 *
 * Now that SePrivilegeCheck exists, these are gated on SeBackupPrivilege /
 * SeRestorePrivilege (a KernelMode/Zw caller is trusted; a UserMode caller must
 * hold the enabled privilege). Once past the gate they drive the existing
 * hive_save/hive_load subtree serializers directly (path-based). */
long RegSaveKey(HKEY hKey, const char *lpFile, void *lpSecurityAttributes)
{
    long rc;
    (void)lpSecurityAttributes;

    rc = reg_check_access(hKey, KEY_READ);
    if (rc != ERROR_SUCCESS)
        return rc;
    if (!lpFile)
        return ERROR_INVALID_PARAMETER;
    if (!SeSinglePrivilegeCheck(&SeBackupPrivilege, ssdt_previous_mode()))
        return ERROR_PRIVILEGE_NOT_HELD;        /* SeBackupPrivilege required */

    /* SePrivilegeCheck (the gate this section owns) now guards subtree export.
     * The hive_save BODY is deferred together with RegRestoreKey's: driving
     * hive_save off a caller-owned lpFile needs a probe/copy of the path into a
     * bounded kernel buffer (a UserMode caller could fault, or race the length
     * check so the journal ".log"/".bak" paths differ from the final target),
     * which is marshaling infrastructure owned by the registry save/restore
     * completion work. Fail closed rather than key file I/O off a mutable
     * caller pointer. */
    return ERROR_NOT_SUPPORTED;
}

long RegRestoreKey(HKEY hKey, const char *lpFile, uint32_t dwFlags)
{
    long rc;
    (void)dwFlags;

    rc = reg_check_access(hKey, KEY_WRITE);
    if (rc != ERROR_SUCCESS)
        return rc;
    if (!lpFile)
        return ERROR_INVALID_PARAMETER;
    if (!SeSinglePrivilegeCheck(&SeRestorePrivilege, ssdt_previous_mode()))
        return ERROR_PRIVILEGE_NOT_HELD;        /* SeRestorePrivilege required */

    /* SePrivilegeCheck (the gate this section owns) now guards restore. The
     * restore BODY is deliberately NOT shipped here: a correct RegRestoreKey
     * REPLACES the subtree (Windows semantics -- entries absent from the hive
     * must be removed), which requires staging the hive into a scratch tree,
     * validating it, then atomically swapping so a load/apply failure preserves
     * the original subtree. A plain hive_load merges (stale keys survive, a
     * rollback/recovery integrity failure) and a pre-clear risks irreversible
     * data loss on a bad hive; both are wrong. Fail closed until the scratch-
     * tree atomic-replace infrastructure lands in the registry save/restore
     * completion work rather than report a false success. */
    return ERROR_NOT_SUPPORTED;
}

/* ---- RegQueryValueEx ---- */

/* Hand a value out: its type, its size, and its data when there is room for all of it. */
static long reg_give_value_locked(const reg_value_t *v, uint32_t *type, uint8_t *data, uint32_t *size)
{
    long rc = ERROR_SUCCESS;

    if (type)
        *type = v->type;
    if (data && size && *size < v->data_size)
        rc = ERROR_MORE_DATA;
    else if (data)
        reg_memcpy(data, v->data, v->data_size);
    if (size)
        *size = v->data_size;
    return rc;
}

/* The key `path` names below a handle, to read its values. */
static long reg_locate_key_locked(HKEY hKey, const char *path, reg_key_t **key)
{
    long rc = reg_handle_key_locked(hKey, KEY_QUERY_VALUE, key);

    if (rc == ERROR_SUCCESS)
        rc = reg_validate_path_limits(path);
    if (rc != ERROR_SUCCESS)
        return rc;
    *key = reg_find_path(*key, path);
    return *key ? ERROR_SUCCESS : ERROR_FILE_NOT_FOUND;
}

long RegReadKeyValue(HKEY hRootKey, const char *lpPath,
                     const char *lpValueName, uint32_t *lpType,
                     uint8_t *lpData, uint32_t *lpcbData)
{
    uint64_t flags = reg_enter();
    const reg_value_t *v;
    reg_key_t *key;
    long rc = reg_locate_key_locked(hRootKey, lpPath, &key);

    if (rc == ERROR_SUCCESS) {
        v = reg_find_value(key, lpValueName ? lpValueName : "");
        rc = v ? reg_give_value_locked(v, lpType, lpData, lpcbData) : ERROR_FILE_NOT_FOUND;
    }
    reg_leave(flags);
    return rc;
}

long RegQueryValueEx(HKEY hKey, const char *lpValueName,
                     uint32_t *lpReserved,
                     uint32_t *lpType, uint8_t *lpData,
                     uint32_t *lpcbData)
{
    (void)lpReserved;
    return RegReadKeyValue(hKey, (const char *)0, lpValueName, lpType, lpData, lpcbData);
}

/* ---- RegGetValue ---- */

/* Whether the flags ask for a value of this type, the one the caller is given. */
static int reg_type_wanted(uint32_t type, uint32_t flags)
{
    uint32_t want = flags & RRF_RT_ANY;

    if (want == 0 || want == RRF_RT_ANY)
        return 1;
    switch (type) {
    case REG_SZ:        return (want & RRF_RT_REG_SZ) != 0;
    case REG_EXPAND_SZ: return (want & RRF_RT_REG_EXPAND_SZ) != 0;
    case REG_BINARY:    return (want & RRF_RT_REG_BINARY) != 0;
    case REG_DWORD:     return (want & RRF_RT_REG_DWORD) != 0;
    case REG_QWORD:     return (want & RRF_RT_REG_QWORD) != 0;
    default:            return 0;
    }
}

/* How many NULs a string value lacks at its end: a string needs one, a list two. */
static uint32_t reg_missing_ends(const reg_value_t *v)
{
    uint32_t need = v->type == REG_MULTI_SZ ? 2u : v->type == REG_SZ || v->type == REG_EXPAND_SZ;
    uint32_t n = 0;

    while (n < need && n < v->data_size && v->data[v->data_size - 1u - n] == '\0')
        n++;
    return need - n;
}

/* Give one value as RegGetValue does: V says what is wanted and where it goes, and is
 * told its type, its whole length and how it went. */
static void reg_get_one_locked(const reg_value_t *v, reg_get_t *g)
{
    uint8_t *out = (uint8_t *)g->data;
    int expand = v->type == REG_EXPAND_SZ && !(g->flags & RRF_NOEXPAND);
    uint32_t type = expand ? REG_SZ : v->type, room = out ? g->size : 0u;

    if (!reg_type_wanted(type, g->flags)) {
        g->rc = ERROR_UNSUPPORTED_TYPE;
        return;
    }
    g->type = type;
    if (expand) {
        /* One walk writes and measures. What was cut short is no text to use. */
        g->size = reg_expand_sz_locked((const char *)v->data, reg_text_len(v), (char *)out, room);
        if (room && room < g->size)
            out[0] = '\0';
    } else {
        g->size = v->data_size + reg_missing_ends(v);
        if (out && room >= g->size) {
            reg_memcpy(out, v->data, v->data_size);
            reg_memset(out + v->data_size, 0, g->size - v->data_size);
        }
    }
    g->rc = out && room < g->size ? ERROR_MORE_DATA : ERROR_SUCCESS;
}

/* What is expanded is a REG_SZ, so REG_EXPAND_SZ is asked for unexpanded. */
static int reg_get_flags_ok(uint32_t flags)
{
    uint32_t want = flags & RRF_RT_ANY;

    return !(want & RRF_RT_REG_EXPAND_SZ) || want == RRF_RT_ANY || (flags & RRF_NOEXPAND);
}

long reg_get_values(HKEY hKey, const char *subkey, reg_get_t *values, uint32_t n)
{
    const reg_value_t *v;
    uint64_t flags;
    reg_key_t *key;
    uint32_t i;
    long rc;

    if (n > REG_GET_MAX)
        return ERROR_INVALID_PARAMETER;
    flags = reg_enter();
    rc = reg_locate_key_locked(hKey, subkey, &key);
    for (i = 0; i < n && rc == ERROR_SUCCESS; i++) {
        if (!reg_get_flags_ok(values[i].flags)) {
            values[i].rc = ERROR_INVALID_PARAMETER;
            continue;
        }
        v = reg_find_value(key, values[i].name ? values[i].name : "");
        if (v)
            reg_get_one_locked(v, &values[i]);
        else
            values[i].rc = ERROR_FILE_NOT_FOUND;
    }
    reg_leave(flags);
    return rc;
}

long RegGetValue(HKEY hKey, const char *lpSubKey, const char *lpValue,
                 uint32_t dwFlags, uint32_t *pdwType,
                 void *pvData, uint32_t *pcbData)
{
    reg_get_t one = { .name = lpValue, .flags = dwFlags, .data = pvData, .size = pvData && pcbData ? *pcbData : 0u };
    long rc;

    if ((pvData && !pcbData) || !reg_get_flags_ok(dwFlags))
        return ERROR_INVALID_PARAMETER;
    rc = reg_get_values(hKey, lpSubKey, &one, 1u);
    if (rc == ERROR_SUCCESS)
        rc = one.rc;
    if (rc == ERROR_SUCCESS || rc == ERROR_MORE_DATA) {
        if (pdwType)
            *pdwType = one.type;
        if (pcbData)
            *pcbData = one.size;
    }
    return rc;
}

/* ---- All the values of several keys ---- */

/* The length of a record. Every value of as many keys as one call takes fits in 32 bits. */
#define REG_RECORD_LEN(name_len, size) ((uint32_t)(sizeof(reg_record_t) + (name_len) + 1u + (size) + 1u + 7u) & ~7u)
_Static_assert((uint64_t)REG_SNAPSHOT_MAX * REG_VALUE_POOL_SIZE *
               REG_RECORD_LEN(REG_MAX_VALUE_NAME, REG_MAX_VALUE_SIZE) < 0xFFFFFFFFull, "a snapshot's size wraps");

long reg_snapshot_values(const reg_source_t *sources, uint32_t n, void *buf, uint32_t size, uint32_t *needed)
{
    uint32_t at = 0;
    uint64_t flags;

    *needed = 0;
    if (n > REG_SNAPSHOT_MAX)
        return ERROR_INVALID_PARAMETER;
    flags = reg_enter();
    for (uint32_t i = 0; i < n; i++) {
        reg_key_t *key;

        if (reg_locate_key_locked(sources[i].root, sources[i].path, &key) != ERROR_SUCCESS)
            continue;
        for (const reg_value_t *v = key->values; v; v = v->next) {
            uint32_t name_len = reg_strlen(v->name);
            uint32_t len = REG_RECORD_LEN(name_len, v->data_size);

            if (at + len <= size) {
                reg_record_t *r = (reg_record_t *)((uint8_t *)buf + at);
                uint8_t *data = (uint8_t *)(r + 1) + name_len + 1u;

                r->length = len;
                r->source = i;
                r->type = v->type;
                r->name_len = name_len;
                r->size = v->data_size;
                reg_memcpy(r + 1, v->name, name_len + 1u);
                reg_memcpy(data, v->data, v->data_size);
                data[v->data_size] = '\0';
            }
            at += len;
        }
    }
    reg_leave(flags);
    *needed = at;
    return at > size ? ERROR_MORE_DATA : ERROR_SUCCESS;
}

/* ---- RegDeleteValue ---- */

static long reg_delete_value_locked(reg_changes_t *ch, reg_key_t *key, const char *name)
{
    reg_value_t *v = reg_find_value(key, name);
    reg_value_t **pp = &key->values;

    if (!v)
        return ERROR_FILE_NOT_FOUND;
    while (*pp != v)
        pp = &(*pp)->next;
    *pp = v->next;
    key->value_count--;
    reg_unindex_value(v);
    v->name[0] = '\0';
    v->next = (reg_value_t *)0;

    if (reg_stricmp(name, "HeapMaxMiB") == 0) {
        if (reg_key_is_memory_locked(key))
            reg_publish_heap_policy_value_locked((const reg_value_t *)0);
    } else if (reg_key_is_panic_leaf_locked(key) && reg_value_affects_policy(name)) {
        reg_publish_panic_only_policy_locked();
    }
    key->last_write_time = uptime_ns();
    reg_mark_dirty_locked(key);
    reg_note(ch, key, REG_TELL_LAST_SET);
    return ERROR_SUCCESS;
}

long RegDeleteValue(HKEY hKey, const char *lpValueName)
{
    reg_changes_t ch;
    reg_key_t *key;
    uint64_t flags;
    long rc;

    reg_changes_init(&ch);
    flags = reg_enter();
    rc = reg_handle_key_locked(hKey, KEY_SET_VALUE, &key);
    if (rc == ERROR_SUCCESS)
        rc = reg_delete_value_locked(&ch, key, lpValueName ? lpValueName : "");
    reg_leave_tell(flags, &ch, lpValueName);
    return rc;
}

/* ---- Several values of one key ---- */

/* Whether all of VALUES can be put in a key: nothing has changed when the answer is no. */
static long reg_puts_fit(const reg_put_t *values, uint32_t n)
{
    if (n == 0 || n > REG_PUT_MAX)
        return ERROR_INVALID_PARAMETER;
    for (uint32_t i = 0; i < n; i++) {
        const char *name = values[i].name ? values[i].name : "";

        if (reg_strlen(name) > REG_MAX_VALUE_NAME || values[i].size > REG_MAX_VALUE_SIZE ||
            (!values[i].data && values[i].size > 0))
            return ERROR_INVALID_PARAMETER;
        for (uint32_t j = 0; j < i; j++)
            if (reg_stricmp(name, values[j].name ? values[j].name : "") == 0)
                return ERROR_INVALID_PARAMETER;
    }
    return ERROR_SUCCESS;
}

static long reg_put_values_locked(reg_changes_t *ch, HKEY hKey, const char *subkey, const reg_put_t *values,
                                  uint32_t n)
{
    const char *rest = "";
    reg_key_t *base, *key, *made;
    reg_rooms_t left;
    uint32_t state, sets = 0, i;
    long rc = reg_handle_key_locked(hKey, KEY_SET_VALUE, &base);

    if (rc == ERROR_SUCCESS)
        rc = reg_validate_path_limits(subkey);
    if (rc != ERROR_SUCCESS)
        return rc;
    key = subkey ? reg_walk(base, subkey, &rest) : base;
    if (!key)
        return ERROR_FILE_NOT_FOUND;
    if (reg_key_is_detached_locked(key))
        return ERROR_INVALID_HANDLE;

    /* Slots are not given back, so what does not fit whole is not begun. */
    for (i = 0; i < n; i++)
        sets += !values[i].remove && (*rest || !reg_find_value(key, values[i].name ? values[i].name : ""));
    reg_rooms_left(&left);
    state = reg_key_state_locked(key);
    if (*rest) {
        if (sets == 0)
            return ERROR_SUCCESS;           /* nothing to take out of a key that is not there */
        rc = reg_handle_key_locked(hKey, KEY_CREATE_SUB_KEY, &base);
        if (rc == ERROR_SUCCESS)
            rc = reg_path_fits_locked(key, rest, 0, &left, &state);
        if (rc != ERROR_SUCCESS)
            return rc;
    }
    if (!reg_take_room(left.values, state, sets))
        return ERROR_OUTOFMEMORY;

    rc = reg_make_path_locked(ch, key, rest, 0, &key, &made);
    for (i = 0; i < n && rc == ERROR_SUCCESS; i++) {
        const char *name = values[i].name ? values[i].name : "";

        if (!values[i].remove)
            rc = reg_put_value_locked(ch, key, name, values[i].type, (const uint8_t *)values[i].data,
                                      values[i].size);
        else
            (void)reg_delete_value_locked(ch, key, name);   /* none of that name is no error */
    }
    return rc;
}

long reg_put_values(HKEY hKey, const char *subkey, const reg_put_t *values, uint32_t n)
{
    reg_changes_t ch;
    uint64_t flags;
    long rc = reg_puts_fit(values, n);

    if (rc != ERROR_SUCCESS)
        return rc;
    reg_changes_init(&ch);
    flags = reg_enter();
    rc = reg_put_values_locked(&ch, hKey, subkey, values, n);
    reg_leave_tell(flags, &ch, n == 1u ? values[0].name : (const char *)0);
    return rc;
}

reg_put_t reg_put_string(const char *name, const char *text)
{
    reg_put_t put = { .name = name, .type = REG_SZ, .data = text, .remove = !text };

    put.size = text ? reg_strlen(text) + 1u : 0u;
    return put;
}

reg_put_t reg_put_dword(const char *name, const uint32_t *value)
{
    return (reg_put_t){ .name = name, .type = REG_DWORD, .data = value, .size = 4u };
}

/* ============================================================================
 * Win32-Compatible Enumeration
 * ============================================================================ */

static const reg_key_t *reg_child_at(const reg_key_t *key, uint32_t index)
{
    if (index >= key->child_count)
        return (const reg_key_t *)0;
    for (uint32_t b = 0; b < REG_CHILD_BUCKETS; b++)
        for (const reg_key_t *c = key->children[b]; c; c = c->hash_next)
            if (index-- == 0)
                return c;
    return (const reg_key_t *)0;
}

static const reg_value_t *reg_value_at(const reg_key_t *key, uint32_t index)
{
    const reg_value_t *v = index < key->value_count ? key->values : (const reg_value_t *)0;

    while (v && index-- > 0)
        v = v->next;
    return v;
}

/* Hand a name out: the length without its NUL, or the room it needs when it does not fit. */
static long reg_give_name(const char *name, char *buf, uint32_t *cch)
{
    uint32_t len = reg_strlen(name);

    if (!buf || !cch)
        return ERROR_SUCCESS;
    if (*cch <= len) {
        *cch = len + 1;
        return ERROR_MORE_DATA;
    }
    reg_memcpy(buf, name, len + 1);
    *cch = len;
    return ERROR_SUCCESS;
}

/* ---- RegEnumKeyEx ---- */

long RegEnumKeyEx(HKEY hKey, uint32_t dwIndex, char *lpName,
                  uint32_t *lpcchName, uint32_t *lpReserved,
                  char *lpClass, uint32_t *lpcchClass,
                  uint64_t *lpftLastWriteTime)
{
    const reg_key_t *child;
    uint64_t written = 0;
    reg_key_t *key;
    uint64_t flags;
    long rc;

    (void)lpReserved;
    (void)lpClass;
    (void)lpcchClass;

    flags = reg_enter();
    rc = reg_handle_key_locked(hKey, KEY_ENUMERATE_SUB_KEYS, &key);
    if (rc == ERROR_SUCCESS) {
        child = reg_child_at(key, dwIndex);
        rc = child ? reg_give_name(child->name, lpName, lpcchName) : ERROR_NO_MORE_ITEMS;
        if (child)
            written = child->last_write_time;
    }
    reg_leave(flags);
    if (rc == ERROR_SUCCESS && lpftLastWriteTime)
        *lpftLastWriteTime = reg_last_write_filetime(written);
    return rc;
}

/* ---- RegEnumValue ---- */

long RegEnumValue(HKEY hKey, uint32_t dwIndex, char *lpValueName,
                  uint32_t *lpcchValueName, uint32_t *lpReserved,
                  uint32_t *lpType, uint8_t *lpData, uint32_t *lpcbData)
{
    const reg_value_t *v;
    reg_key_t *key;
    uint64_t flags;
    long rc;

    (void)lpReserved;

    flags = reg_enter();
    rc = reg_handle_key_locked(hKey, KEY_QUERY_VALUE, &key);
    if (rc == ERROR_SUCCESS) {
        v = reg_value_at(key, dwIndex);
        rc = v ? reg_give_name(v->name, lpValueName, lpcchValueName) : ERROR_NO_MORE_ITEMS;
        if (rc == ERROR_SUCCESS)
            rc = reg_give_value_locked(v, lpType, lpcbData ? lpData : (uint8_t *)0, lpcbData);
    }
    reg_leave(flags);
    return rc;
}

/* ---- RegQueryInfoKey ---- */

/* Everything a query may ask of one key, as it stood at one moment. The longest names
 * cost a walk over the children and the values, so they are found only when asked for.
 * last_write is the stored time: reg_info_finish() turns it into a FILETIME later. */
static void reg_describe_locked(const reg_key_t *key, int longest, reg_key_info_t *out)
{
    reg_memcpy(out->name, key->name, reg_strlen(key->name) + 1);
    out->sub_keys = key->child_count;
    out->values = key->value_count;
    out->max_subkey_len = 0;
    out->max_value_name = 0;
    out->max_value_data = 0;
    out->sd_size = key->security_descriptor ? 1 : 0;
    out->last_write = key->last_write_time;
    if (!longest)
        return;
    for (uint32_t b = 0; b < REG_CHILD_BUCKETS; b++) {
        for (const reg_key_t *c = key->children[b]; c; c = c->hash_next) {
            uint32_t len = reg_strlen(c->name);

            if (len > out->max_subkey_len)
                out->max_subkey_len = len;
        }
    }
    for (const reg_value_t *v = key->values; v; v = v->next) {
        uint32_t len = reg_strlen(v->name);

        if (len > out->max_value_name)
            out->max_value_name = len;
        if (v->data_size > out->max_value_data)
            out->max_value_data = v->data_size;
    }
}

static void reg_info_finish(reg_key_info_t *out)
{
    out->last_write = reg_last_write_filetime(out->last_write);
    if (out->sd_size)
        out->sd_size = SeGetDefaultSDSize(SE_SD_TYPE_REGISTRY_KEY);
}

/* A key's own description: KEY_QUERY_VALUE, like RegQueryInfoKey. */
long reg_query_key(HKEY hKey, int longest, reg_key_info_t *out)
{
    uint64_t flags = reg_enter();
    reg_key_t *key;
    long rc = reg_handle_key_locked(hKey, KEY_QUERY_VALUE, &key);

    if (rc == ERROR_SUCCESS)
        reg_describe_locked(key, longest, out);
    reg_leave(flags);
    if (rc == ERROR_SUCCESS)
        reg_info_finish(out);
    return rc;
}

/* The description of child number `index`, under the right to list the parent's keys:
 * a handle that may only list does not have to open the child to say what it holds. */
long reg_enum_key(HKEY hKey, uint32_t index, int longest, reg_key_info_t *out)
{
    uint64_t flags = reg_enter();
    const reg_key_t *child = (const reg_key_t *)0;
    reg_key_t *key;
    long rc = reg_handle_key_locked(hKey, KEY_ENUMERATE_SUB_KEYS, &key);

    if (rc == ERROR_SUCCESS) {
        child = reg_child_at(key, index);
        if (child)
            reg_describe_locked(child, longest, out);
        else
            rc = ERROR_NO_MORE_ITEMS;
    }
    reg_leave(flags);
    if (rc == ERROR_SUCCESS)
        reg_info_finish(out);
    return rc;
}

long RegQueryInfoKey(HKEY hKey, char *lpClass, uint32_t *lpcchClass,
                     uint32_t *lpReserved, uint32_t *lpcSubKeys,
                     uint32_t *lpcbMaxSubKeyLen,
                     uint32_t *lpcbMaxClassLen,
                     uint32_t *lpcValues, uint32_t *lpcbMaxValueNameLen,
                     uint32_t *lpcbMaxValueLen, uint32_t *lpcbSecurityDescriptor,
                     uint64_t *lpftLastWriteTime)
{
    reg_key_info_t info;
    long rc;

    (void)lpClass;
    (void)lpcchClass;
    (void)lpReserved;
    (void)lpcbMaxClassLen;

    rc = reg_query_key(hKey, lpcbMaxSubKeyLen || lpcbMaxValueNameLen || lpcbMaxValueLen, &info);
    if (rc != ERROR_SUCCESS)
        return rc;
    if (lpcSubKeys)             *lpcSubKeys = info.sub_keys;
    if (lpcValues)              *lpcValues = info.values;
    if (lpcbMaxSubKeyLen)       *lpcbMaxSubKeyLen = info.max_subkey_len;
    if (lpcbMaxValueNameLen)    *lpcbMaxValueNameLen = info.max_value_name;
    if (lpcbMaxValueLen)        *lpcbMaxValueLen = info.max_value_data;
    if (lpcbSecurityDescriptor) *lpcbSecurityDescriptor = info.sd_size;
    if (lpftLastWriteTime)      *lpftLastWriteTime = info.last_write;
    return ERROR_SUCCESS;
}
/* ============================================================================
 * Typed Convenience Helpers
 * ============================================================================ */

/* ---- REG_DWORD ---- */

long RegGetDword(HKEY hKey, const char *lpValueName, uint32_t *pValue)
{
    uint32_t type = 0;
    uint32_t size = sizeof(uint32_t);
    uint32_t local = 0;
    long rc;

    if (!pValue)
        return ERROR_INVALID_PARAMETER;

    /* Read into a zero-initialized local, not *pValue, so a malformed value never
     * modifies the caller's output on failure. A REG_DWORD shorter than 4 bytes
     * (partial copy) is rejected via the exact-size check; an oversized value
     * makes RegQueryValueEx return ERROR_MORE_DATA (rc != SUCCESS). *pValue is
     * assigned only on a clean exact-size REG_DWORD read. */
    rc = RegQueryValueEx(hKey, lpValueName, (uint32_t *)0, &type,
                         (uint8_t *)&local, &size);
    if (rc != ERROR_SUCCESS)
        return rc;
    if (type != REG_DWORD || size != sizeof(uint32_t))
        return ERROR_FILE_NOT_FOUND;
    *pValue = local;
    return ERROR_SUCCESS;
}

/* Set a value that HKEY has none of, of any type: looked up and set in one hold, so a
 * value someone else sets meanwhile stays. */
static void reg_default_value(HKEY hKey, const char *name, uint32_t type, const uint8_t *data, uint32_t size)
{
    reg_changes_t ch;
    reg_key_t *key;
    uint64_t flags;
    long rc;

    reg_changes_init(&ch);
    flags = reg_enter();
    rc = reg_handle_key_locked(hKey, KEY_SET_VALUE, &key);
    if (rc == ERROR_SUCCESS && !reg_find_value(key, name))
        rc = reg_put_value_locked(&ch, key, name, type, data, size);
    reg_leave_tell(flags, &ch, name);
    if (rc != ERROR_SUCCESS)
        klog(LOG_ERROR, "registry", "The default '%s' was not set (error %u)", name, (uint64_t)rc);
}

void reg_default_dword(HKEY hKey, const char *name, uint32_t value)
{
    reg_default_value(hKey, name, REG_DWORD, (const uint8_t *)&value, sizeof(value));
}

void reg_default_string(HKEY hKey, const char *name, const char *value)
{
    reg_default_value(hKey, name, REG_SZ, (const uint8_t *)value, (uint32_t)reg_strlen(value) + 1u);
}

long RegSetDword(HKEY hKey, const char *lpValueName, uint32_t dwValue)
{
    return RegSetValueEx(hKey, lpValueName, 0, REG_DWORD,
                         (const uint8_t *)&dwValue, sizeof(uint32_t));
}

/* ---- REG_SZ ---- */

/* The string value as C text: whole and ended within the buffer, also when the stored
 * value has no NUL of its own. ERROR_MORE_DATA, and an empty string, when that NUL
 * has no room. */
long RegGetString(HKEY hKey, const char *lpValueName,
                  char *lpBuf, uint32_t cbBuf)
{
    uint32_t size = cbBuf;
    long rc;

    if (!lpBuf || cbBuf == 0)
        return ERROR_INVALID_PARAMETER;
    rc = RegGetValue(hKey, (const char *)0, lpValueName, RRF_RT_STRING, (uint32_t *)0, lpBuf, &size);
    if (rc == ERROR_MORE_DATA)
        lpBuf[0] = '\0';
    return rc;
}

long RegSetString(HKEY hKey, const char *lpValueName, const char *lpString)
{
    uint32_t len;

    if (!lpString)
        return ERROR_INVALID_PARAMETER;

    len = reg_strlen(lpString) + 1;  /* include null terminator */
    return RegSetValueEx(hKey, lpValueName, 0, REG_SZ,
                         (const uint8_t *)lpString, len);
}

/* ---- REG_QWORD ---- */

long RegGetQword(HKEY hKey, const char *lpValueName, uint64_t *pValue)
{
    uint32_t type = 0;
    uint32_t size = sizeof(uint64_t);
    long rc;

    if (!pValue)
        return ERROR_INVALID_PARAMETER;

    rc = RegQueryValueEx(hKey, lpValueName, (uint32_t *)0, &type,
                         (uint8_t *)pValue, &size);
    if (rc != ERROR_SUCCESS)
        return rc;
    if (type != REG_QWORD)
        return ERROR_FILE_NOT_FOUND;
    return ERROR_SUCCESS;
}

long RegSetQword(HKEY hKey, const char *lpValueName, uint64_t qwValue)
{
    return RegSetValueEx(hKey, lpValueName, 0, REG_QWORD,
                         (const uint8_t *)&qwValue, sizeof(uint64_t));
}

/* ============================================================================
 * Populate Factory Defaults (Win32 paths)
 * ============================================================================ */

/* CPUID helper */
static void reg_cpuid(uint32_t leaf, uint32_t *eax, uint32_t *ebx,
                      uint32_t *ecx, uint32_t *edx)
{
    __asm__ volatile ("cpuid"
        : "=a"(*eax), "=b"(*ebx), "=c"(*ecx), "=d"(*edx)
        : "a"(leaf));
}

/* External: framebuffer dimensions */
extern uint32_t fb_get_width(void);
extern uint32_t fb_get_height(void);

/* External: PMM stats */
extern uint64_t pmm_get_total_frames(void);
extern uint64_t pmm_get_free_frames(void);

void registry_populate_defaults(void)
{
    HKEY hKey = (HKEY)0;
    uint32_t disp;
    uint32_t count = 0;

    if (!registry_ready) return;

    /* --- HKLM\SYSTEM\Display --- */
    if (RegCreateKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\Display", 0,
                       (const char *)0, 0, KEY_ALL_ACCESS, (void *)0,
                       &hKey, &disp) == ERROR_SUCCESS) {
        reg_default_dword(hKey, "DPI",    96);
        reg_default_dword(hKey, "Scale",  100);
        RegCloseKey(hKey);
        count += 2;
    }

    /* --- HKLM\SYSTEM\Theme --- */
    if (RegCreateKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\Theme", 0,
                       (const char *)0, 0, KEY_ALL_ACCESS, (void *)0,
                       &hKey, &disp) == ERROR_SUCCESS) {
        reg_default_string(hKey, "AccentColor",  "#0078D4");
        reg_default_dword(hKey, "DarkMode",       1);
        reg_default_string(hKey, "Font",         "Selawik");
        reg_default_dword(hKey, "FontSize",      12);
        reg_default_dword(hKey, "CornerRadius",  8);
        reg_default_string(hKey, "Wallpaper",    "C:\\Impossible\\Web\\Wallpaper\\default.jpg");
        reg_default_string(hKey, "WallpaperMode", "stretch");
        reg_default_dword(hKey, "EnableAnimations", 1);
        RegCloseKey(hKey);
        count += 8;
    }

    /* --- HKLM\SYSTEM\PowerControl --- */
    /* The button-action policy the ACPI fixed-event dispatcher reads once at
     * init (include/kernel/acpi.h, ACPI_BTN_REG_PATH). Seeded here because a
     * policy surface whose key never exists is not configurable at all: every
     * boot took the "no key" branch and the documented values could not be set
     * by anyone. 3 = shut down, 1 = sleep, matching the Windows encoding. */
    if (RegCreateKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\PowerControl", 0,
                       (const char *)0, 0, KEY_ALL_ACCESS, (void *)0,
                       &hKey, &disp) == ERROR_SUCCESS) {
        reg_default_dword(hKey, "PowerButtonAction", 3);
        reg_default_dword(hKey, "SleepButtonAction", 1);
        RegCloseKey(hKey);
        count += 2;
    }

    /* --- HKLM\SYSTEM\Shell --- */
    if (RegCreateKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\Shell", 0,
                       (const char *)0, 0, KEY_ALL_ACCESS, (void *)0,
                       &hKey, &disp) == ERROR_SUCCESS) {
        reg_default_dword(hKey, "TaskbarHeight",    48);
        reg_default_string(hKey, "TaskbarPosition", "bottom");
        reg_default_dword(hKey, "ShowClock",         1);
        reg_default_dword(hKey, "ShowStartButton",   1);
        RegCloseKey(hKey);
        count += 4;
    }

    /* --- HKLM\SYSTEM\Network --- */
    if (RegCreateKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\Network", 0,
                       (const char *)0, 0, KEY_ALL_ACCESS, (void *)0,
                       &hKey, &disp) == ERROR_SUCCESS) {
        reg_default_string(hKey, "Hostname", "IMPOSSIBLE-PC");
        reg_default_dword(hKey, "DHCP",      1);
        reg_default_string(hKey, "DNS",      "8.8.8.8");
        RegCloseKey(hKey);
        count += 3;
    }

    /* --- HKLM\SYSTEM\DateTime --- */
    if (RegCreateKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\DateTime", 0,
                       (const char *)0, 0, KEY_ALL_ACCESS, (void *)0,
                       &hKey, &disp) == ERROR_SUCCESS) {
        reg_default_dword(hKey, "Use24Hour",       0);
        reg_default_string(hKey, "DateFormat",    "MM/DD/YYYY");
        reg_default_dword(hKey, "TimezoneOffsetMin", 0);
        reg_default_string(hKey, "TimezoneName",  "UTC");
        reg_default_dword(hKey, "NTPEnabled",      1);
        RegCloseKey(hKey);
        count += 5;
    }

    /* --- HKLM\SYSTEM\Recovery --- */
    if (RegCreateKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\Recovery", 0,
                       (const char *)0, 0, KEY_ALL_ACCESS, (void *)0,
                       &hKey, &disp) == ERROR_SUCCESS) {
        reg_default_dword(hKey, "AutoRestart", 30);
        RegCloseKey(hKey);
        count += 1;
    }

    /* --- HKLM\SYSTEM\Memory --- */
    if (RegCreateKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\Memory", 0,
                       (const char *)0, 0, KEY_ALL_ACCESS, (void *)0,
                       &hKey, &disp) == ERROR_SUCCESS) {
        reg_default_dword(hKey, "SwapSlots", 64);
        RegCloseKey(hKey);
        count += 1;
    }

    /* --- HKLM\SYSTEM\Nls: system ANSI/OEM code page policy (GetACP/GetOEMCP) --- */
    nls_cp_register_defaults();

    /* --- HKLM\SYSTEM\Nls: locale policy (system/user locale + UI language) --- */
    nls_locale_register_defaults();

    /* --- HKLM\HARDWARE\CPU --- */
    if (RegCreateKeyEx(HKEY_LOCAL_MACHINE, "HARDWARE\\CPU", 0,
                       (const char *)0, 0, KEY_ALL_ACCESS, (void *)0,
                       &hKey, &disp) == ERROR_SUCCESS) {
        {
            char vendor[13];
            uint32_t eax, ebx, ecx, edx;
            reg_cpuid(0, &eax, &ebx, &ecx, &edx);
            {
                uint32_t r[3] = { ebx, edx, ecx };
                uint32_t b;
                for (b = 0; b < 12u; b++)
                    vendor[b] = (char)(r[b / 4u] >> (8u * (b % 4u)));
            }
            vendor[12] = '\0';
            RegSetString(hKey, "Vendor", vendor);
        }
        {
            char brand[49];
            uint32_t leaf, idx = 0;
            uint32_t eax, ebx, ecx, edx;
            for (leaf = 0x80000002; leaf <= 0x80000004; leaf++) {
                reg_cpuid(leaf, &eax, &ebx, &ecx, &edx);
                {
                    uint32_t *b32 = (uint32_t *)&brand[idx];
                    b32[0] = eax; b32[1] = ebx;
                    b32[2] = ecx; b32[3] = edx;
                }
                idx += 16;
            }
            brand[48] = '\0';
            {
                const char *p = brand;
                while (*p == ' ') p++;
                RegSetString(hKey, "Model", p);
            }
        }
        /* Count feeds NUMBER_OF_PROCESSORS in the default environment block. */
        {
            extern uint32_t smp_cpu_count(void);
            uint32_t ncpu = smp_cpu_count();
            RegSetDword(hKey, "Count", ncpu ? ncpu : 1u);
        }
        RegCloseKey(hKey);
        count += 3;
    }

    /* --- HKLM\HARDWARE\Memory --- */
    if (RegCreateKeyEx(HKEY_LOCAL_MACHINE, "HARDWARE\\Memory", 0,
                       (const char *)0, 0, KEY_ALL_ACCESS, (void *)0,
                       &hKey, &disp) == ERROR_SUCCESS) {
        uint64_t total_mb = (pmm_get_total_frames() * 4096) / (1024 * 1024);
        uint64_t free_mb  = (pmm_get_free_frames()  * 4096) / (1024 * 1024);
        RegSetQword(hKey, "TotalMB", total_mb);
        RegSetQword(hKey, "FreeMB",  free_mb);
        RegCloseKey(hKey);
        count += 2;
    }

    /* --- HKLM\HARDWARE\Display: the screen this boot found --- */
    if (RegCreateKeyEx(HKEY_LOCAL_MACHINE, "HARDWARE\\Display", 0,
                       (const char *)0, 0, KEY_ALL_ACCESS, (void *)0,
                       &hKey, &disp) == ERROR_SUCCESS) {
        RegSetDword(hKey, "Width",  fb_get_width());
        RegSetDword(hKey, "Height", fb_get_height());
        RegCloseKey(hKey);
        count += 2;
    }

    /* --- HKU\Default --- */
    if (RegCreateKeyEx(HKEY_USERS, "Default", 0,
                       (const char *)0, 0, KEY_ALL_ACCESS, (void *)0,
                       &hKey, &disp) == ERROR_SUCCESS) {
        reg_default_string(hKey, "HomeDir", "C:\\Users\\Default");
        reg_default_string(hKey, "Shell",   "C:\\cmd.exe");
        RegCloseKey(hKey);
        count += 2;
    }

    if (RegCreateKeyEx(HKEY_USERS, "Default\\Shell", 0,
                       (const char *)0, 0, KEY_ALL_ACCESS, (void *)0,
                       &hKey, &disp) == ERROR_SUCCESS) {
        reg_default_string(hKey, "Prompt", "C:\\>");
        RegCloseKey(hKey);
        count += 1;
    }

    if (RegCreateKeyEx(HKEY_USERS, "Default\\Desktop", 0,
                       (const char *)0, 0, KEY_ALL_ACCESS, (void *)0,
                       &hKey, &disp) == ERROR_SUCCESS) {
        reg_default_string(hKey, "Wallpaper", "C:\\Impossible\\Web\\Wallpaper\\default.jpg");
        RegCloseKey(hKey);
        count += 1;
    }

    /* --- HKLM\SYSTEM\ComputerName\ActiveComputerName ---
     * Source for the COMPUTERNAME environment variable (env_init_defaults). */
    if (RegCreateKeyEx(HKEY_LOCAL_MACHINE,
                       "SYSTEM\\ComputerName\\ActiveComputerName", 0,
                       (const char *)0, 0, KEY_ALL_ACCESS, (void *)0,
                       &hKey, &disp) == ERROR_SUCCESS) {
        reg_default_string(hKey, "ComputerName", "IMPOSSIBLE-PC");
        RegCloseKey(hKey);
        count += 1;
    }

    /* --- HKLM\SYSTEM\CurrentControlSet\Control\Session Manager\Environment ---
     * Machine-wide system environment variables. env_init_defaults() enumerates
     * this key and overlays each value onto the synthesised base. ComSpec is the
     * canonical example of a system var not synthesised elsewhere. */
    if (RegCreateKeyEx(HKEY_LOCAL_MACHINE,
                       "SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Environment",
                       0, (const char *)0, 0, KEY_ALL_ACCESS, (void *)0,
                       &hKey, &disp) == ERROR_SUCCESS) {
        reg_default_string(hKey, "ComSpec",                "C:\\cmd.exe");
        reg_default_string(hKey, "OS",                     "Impossible_OS");
        reg_default_string(hKey, "PROCESSOR_ARCHITECTURE", "AMD64");
        reg_default_string(hKey, "windir",                 "C:\\Impossible");
        RegCloseKey(hKey);
        count += 4;
    }

    klog(LOG_DEBUG, "registry", "Registry defaults populated (%u values)",
           (uint64_t)count);

    /* Populate SMBIOS hardware keys now that the registry tree is ready */
    smbios_populate_registry();

    /* Populate Secure Boot state key (HKLM\SYSTEM\SecureBoot\State) */
    uefi_secureboot_populate_registry();

    /* Populate UEFI variable quota (HKLM\SYSTEM\SecureBoot\Vars) --
     * surfaces QueryVariableInfo() results for the Win32
     * GetFirmwareEnvironmentVariable / kernel32 facade. */
    uefi_runtime_populate_vars_registry();

    /*: Populate boot device provenance (HKLM\SYSTEM\Boot\Device\*) */
    boot_device_populate_registry();

    /* Populate per-CPU register audit (HKLM\HARDWARE\CPU\%u\Registers) from the
     * snapshots captured during SMP bringup (TODO-09-boot S9). Local extern to
     * keep this arch-neutral file free of cpu_security.h (arch header). */
    {
        extern void cpu_audit_populate_registry(void);
        cpu_audit_populate_registry();
    }

    /* Populate firmware platform classification (HKLM\SYSTEM\Boot\Firmware\*) */
    {
        extern void firmware_platform_populate_registry(void);
        firmware_platform_populate_registry();
    }

    /* Mirror ESRT firmware inventory (HKLM\HARDWARE\Firmware\ESRT\*).
     * Idempotent: clears the subtree before writing, so removed firmware
     * components do not leak across reboots. */
    {
        extern void esrt_populate_registry(void);
        esrt_populate_registry();
    }

    /* Mirror the generic firmware-table catalog (HKLM\HARDWARE\Firmware\
     * Tables\*) per the wire format pinned at docs/boot/firmware-
     * tables-schema.md.  Idempotent like the ESRT mirror; sibling
     * subtree (different parent path), so the two mirrors do not
     * stomp each other. */
    {
        extern void firmware_tables_populate_registry(void);
        firmware_tables_populate_registry();
    }

    /* Populate boot decision record (HKLM\SYSTEM\Boot\Decision\*) */
    boot_decision_populate_registry();
}

/* ============================================================================
 * Hive File Format -- Disk Persistence
 *
 * Each root tree (SYSTEM, HARDWARE, etc.) is stored as a separate .hive file.
 * Format: [4096-byte header] [key/value records in depth-first order]
 *
 * Key record:   [name_len:u16][name:N][value_count:u16][child_count:u16]
 * Value record: [name_len:u16][name:N][type:u32][data_size:u32][data:N]
 *
 * Uses PMM for the serialization buffer (can be > 4 KiB).
 * ============================================================================ */

/* PMM contiguous allocation comes from kernel/mm/pmm.h (included above). The
 * hand-rolled externs that used to sit here declared pmm_alloc_contiguous()
 * with a uint32_t page count while the real definition takes uint64_t -- a
 * silent prototype mismatch that only surfaced once the real header was
 * included. Never re-add a local extern for it. */

/* External: PIT ticks for timestamp */


/* VFS flags shorthand */
#define HIVE_VFS_O_READ  VFS_O_READ
#define HIVE_VFS_O_WRITE VFS_O_WRITE

/* ---- CRC32 (IEEE) -- delegates to the shared kcrc32 (byte-identical to the
 * former bitwise loop; ~crc == crc ^ 0xFFFFFFFF), so existing hive checksums
 * still validate. ---- */

static uint32_t hive_crc32(const uint8_t *data, uint32_t len)
{
    REG_WORK(REG_WORK_CRC);
    return kcrc32(data, len);
}

/* ---- Serialization buffer helpers ---- */

typedef struct {
    uint8_t *buf;
    uint32_t pos;
    uint32_t cap;
    uint32_t keys, values;  /* written so far */
} hive_buf_t;

static int hive_buf_write_u16(hive_buf_t *b, uint16_t v)
{
    if (!b || b->pos > b->cap || 2 > b->cap - b->pos) return -1;
    b->buf[b->pos++] = (uint8_t)(v & 0xFF);
    b->buf[b->pos++] = (uint8_t)((v >> 8) & 0xFF);
    return 0;
}

static int hive_buf_write_u32(hive_buf_t *b, uint32_t v)
{
    if (!b || b->pos > b->cap || 4 > b->cap - b->pos) return -1;
    b->buf[b->pos++] = (uint8_t)(v & 0xFF);
    b->buf[b->pos++] = (uint8_t)((v >>  8) & 0xFF);
    b->buf[b->pos++] = (uint8_t)((v >> 16) & 0xFF);
    b->buf[b->pos++] = (uint8_t)((v >> 24) & 0xFF);
    return 0;
}

static int hive_buf_write_bytes(hive_buf_t *b, const uint8_t *data, uint32_t len)
{
    if (!b || (!data && len != 0)) return -1;
    if (b->pos > b->cap || len > b->cap - b->pos) return -1;
    __builtin_memcpy(b->buf + b->pos, data, len);
    b->pos += len;
    return 0;
}

/* ---- Depth-first serialization ---- */

/* Add the keys, the values and the payload bytes of a subtree: 0, or -1 when
 * it nests deeper than a load reads, which also bounds this and the walk that
 * writes it on the kernel stack. The root is depth 0. */
static int hive_measure(const reg_key_t *key, uint32_t depth, uint32_t *nkeys, uint32_t *nvals, uint32_t *bytes)
{
    uint32_t b;
    const reg_value_t *v;

    if (depth > HIVE_MAX_PARSE_DEPTH)
        return -1;
    if (depth == 0)
        REG_WORK(REG_WORK_MEASURE);
    (*nkeys)++;
    *bytes += 6u + (uint32_t)reg_strlen(key->name);

    for (v = key->values; v; v = v->next) {
        (*nvals)++;
        *bytes += 10u + (uint32_t)reg_strlen(v->name) + v->data_size;
    }

    for (b = 0; b < REG_CHILD_BUCKETS; b++) {
        const reg_key_t *c;

        /* Volatile subtrees are RAM-only: left out here as they are from the
         * payload hive_serialize_key writes. */
        for (c = key->children[b]; c; c = c->hash_next)
            if (!(c->flags & REG_FLAG_VOLATILE) && hive_measure(c, depth + 1u, nkeys, nvals, bytes) != 0)
                return -1;
    }
    return 0;
}

/* Serialize one key and its values, then recurse into children: 0, or -1 when
 * it does not fit or nests too deep, which hive_measure then tells apart. */
static int hive_serialize_key(hive_buf_t *buf, const reg_key_t *key, uint32_t depth)
{
    uint16_t name_len = (uint16_t)reg_strlen(key->name);
    uint16_t val_count = (uint16_t)key->value_count;
    uint16_t child_count = 0;
    reg_value_t *v;
    uint32_t b, count_at;

    if (depth > HIVE_MAX_PARSE_DEPTH)
        return -1;
    buf->keys++;

    /* Write key record: [name_len][name][value_count][child_count] */
    if (hive_buf_write_u16(buf, name_len) < 0) return -1;
    if (hive_buf_write_bytes(buf, (const uint8_t *)key->name, name_len) < 0) return -1;
    if (hive_buf_write_u16(buf, val_count) < 0) return -1;
    count_at = buf->pos;
    if (hive_buf_write_u16(buf, 0) < 0) return -1;      /* written over below */

    /* Write values: [name_len][name][type][data_size][data] */
    for (v = key->values; v; v = v->next) {
        uint16_t vname_len = (uint16_t)reg_strlen(v->name);
        buf->values++;
        if (hive_buf_write_u16(buf, vname_len) < 0) return -1;
        if (hive_buf_write_bytes(buf, (const uint8_t *)v->name, vname_len) < 0) return -1;
        if (hive_buf_write_u32(buf, v->type) < 0) return -1;
        if (hive_buf_write_u32(buf, v->data_size) < 0) return -1;
        if (v->data_size > 0) {
            if (hive_buf_write_bytes(buf, v->data, v->data_size) < 0) return -1;
        }
    }

    /* Recurse into non-volatile children (depth-first across all hash buckets) */
    for (b = 0; b < REG_CHILD_BUCKETS; b++) {
        reg_key_t *c = key->children[b];
        while (c) {
            if (!(c->flags & REG_FLAG_VOLATILE)) {
                if (hive_serialize_key(buf, c, depth + 1u) < 0) return -1;
                child_count++;
            }
            c = c->hash_next;
        }
    }

    /* Volatile keys are RAM-only: a count with them in it would have a load walk
     * past the payload. */
    buf->buf[count_at] = (uint8_t)(child_count & 0xFF);
    buf->buf[count_at + 1u] = (uint8_t)(child_count >> 8);
    return 0;
}

/* ---- String helpers for journal paths ---- */

static void hive_str_append(char *dst, uint32_t cap,
                            const char *base, const char *suffix)
{
    uint32_t i = 0, j;
    for (j = 0; base[j] && i < cap - 1; j++)
        dst[i++] = base[j];
    for (j = 0; suffix[j] && i < cap - 1; j++)
        dst[i++] = suffix[j];
    dst[i] = '\0';
}

/* ---- Hive file helpers: each copy is on the device before another is touched ---- */

/* Write LEN bytes at the start of F and have the device hold them: 0, or -1. */
static int hive_write_through(struct vfs_node *f, uint32_t len, const uint8_t *buf)
{
    if (vfs_write(f, 0, len, buf) != (int)len)
        return -1;
    return vfs_flush(f) == 0 ? 0 : -1;
}

/* ---- One copy of a hive, read and checked ---- */

/* What reading a copy says. Only a copy read to its end is ever NONE: one the
 * device, or memory, did not let us look at may be the newest, so it is never
 * written over and never taken as missing. */
#define HIVE_WHOLE   0      /* every check passed: the image holds its bytes */
#define HIVE_NONE   (-1)    /* not there, cut short, or damaged */
#define HIVE_UNREAD (-2)    /* not known */

typedef struct {
    uint8_t *buf;           /* the header page, then the payload */
    uint32_t pages;
    uint32_t len;           /* header and payload */
    uint8_t  too_large;     /* read: not taken in, for more names than there is room for */
} hive_image_t;

static hive_header_t *hive_image_header(const hive_image_t *img)
{
    return (hive_header_t *)img->buf;
}

static void hive_image_free(hive_image_t *img)
{
    if (img->buf)
        pmm_free_run(img->buf, img->pages);
    img->buf = (uint8_t *)0;
}

/* Read LEN bytes at OFF: a read may stop early, and only one of no bytes is
 * the file's end. */
static int hive_read_all(struct vfs_node *f, uint32_t off, uint32_t len, uint8_t *buf)
{
    uint32_t done = 0;

    while (done < len) {
        int n = vfs_read(f, off + done, len - done, buf + done);

        if (n < 0)
            return HIVE_UNREAD;
        if (n == 0)
            return HIVE_NONE;
        done += (uint32_t)n;
    }
    return HIVE_WHOLE;
}

static int hive_read_header(struct vfs_node *f, const char *path, hive_header_t *hdr)
{
    uint32_t saved, computed;
    int rc = hive_read_all(f, 0, HIVE_HEADER_SIZE, (uint8_t *)hdr);

    if (rc != HIVE_WHOLE)
        return rc;
    if (hdr->magic == 0)
        return HIVE_NONE;       /* a retired journal, or one whose writing was cut short */
    if (hdr->magic != HIVE_MAGIC) {
        klog(LOG_WARN, "hive", "Bad magic in '%s': 0x%x (expected REGH)", path, (uint64_t)hdr->magic);
        return HIVE_NONE;
    }
    saved = hdr->checksum;
    hdr->checksum = 0;
    computed = hive_crc32((const uint8_t *)hdr, HIVE_HEADER_SIZE);
    hdr->checksum = saved;
    if (computed != saved) {
        klog(LOG_WARN, "hive", "CRC32 mismatch in '%s': file=0x%x computed=0x%x", path, (uint64_t)saved,
             (uint64_t)computed);
        return HIVE_NONE;
    }
    if (hdr->version > HIVE_VERSION) {
        klog(LOG_WARN, "hive", "'%s' is of hive version %u, newer than this system reads", path,
             (uint64_t)hdr->version);
        return HIVE_UNREAD;
    }
    return hive_header_fields_ok(hdr) ? HIVE_WHOLE : HIVE_NONE;
}

/* Whether a load would take the records of an image. */
static int hive_records_ok(const hive_image_t *img)
{
    const hive_header_t *hdr = hive_image_header(img);

    return hive_validate_payload(img->buf + HIVE_HEADER_SIZE, hdr->data_size, hdr->total_keys, hdr->total_values,
                                 (uint32_t *)0, (uint32_t *)0) == 0;
}

/* An image of no more names than a load has room for: its sum is right, its records are
 * sound, and no key holds one name twice, of which a load would make one. No save
 * writes such a double, but a file someone gives may hold one. */
static int hive_check_payload(const hive_image_t *img)
{
    const hive_header_t *hdr = hive_image_header(img);
    const uint8_t *data = img->buf + HIVE_HEADER_SIZE;
    const uint32_t pages = (hdr->total_keys + hdr->total_values) / 512u + 1u;
    uint64_t *hash;
    int rc;

    _Static_assert(PMM_FRAME_SIZE == 512u * sizeof(uint64_t), "a page holds 512 names");
    if (hive_crc32(data, hdr->data_size) != hdr->data_crc)
        return HIVE_NONE;
    hash = (uint64_t *)pmm_alloc_run(pages);
    if (!hash)
        return HIVE_UNREAD;
    rc = hive_payload_names_once(data, hdr->data_size, hdr->total_keys, hdr->total_values, hash);
    pmm_free_run(hash, pages);
    return rc == 0 ? HIVE_WHOLE : HIVE_NONE;
}

/* Read the file at PATH; one that does not open is UNREAD, whatever the reason.
 * The image is the caller's to free only when WHOLE. */
static int hive_read_file(const char *path, hive_image_t *img)
{
    struct vfs_node *f = vfs_open(path, HIVE_VFS_O_READ);
    hive_header_t *hdr;
    int rc = HIVE_UNREAD;

    img->buf = (uint8_t *)0;
    img->too_large = 0;
    if (!f)
        return HIVE_UNREAD;
    hdr = (hive_header_t *)pmm_alloc_run(1);
    if (hdr)
        rc = hive_read_header(f, path, hdr);
    /* Told by its header alone: passed over, and kept for a system with the room. */
    if (rc == HIVE_WHOLE && (hdr->total_keys > REG_KEY_POOL_SIZE || hdr->total_values > REG_VALUE_POOL_SIZE)) {
        klog(LOG_WARN, "hive", "'%s' holds %u keys and %u values, more than this system has room for", path,
             (uint64_t)hdr->total_keys, (uint64_t)hdr->total_values);
        img->too_large = 1;
        rc = HIVE_UNREAD;
    }
    if (rc == HIVE_WHOLE) {
        img->len = HIVE_HEADER_SIZE + hdr->data_size;
        img->pages = (img->len + (uint32_t)PMM_FRAME_SIZE - 1u) / (uint32_t)PMM_FRAME_SIZE;
        img->buf = (uint8_t *)pmm_alloc_run(img->pages);
        rc = HIVE_UNREAD;
        if (img->buf) {
            __builtin_memcpy(img->buf, hdr, HIVE_HEADER_SIZE);
            rc = hive_read_all(f, HIVE_HEADER_SIZE, hdr->data_size, img->buf + HIVE_HEADER_SIZE);
        }
        if (rc == HIVE_WHOLE)
            rc = hive_check_payload(img);
        if (rc == HIVE_NONE)
            klog(LOG_WARN, "hive", "The contents of '%s' are damaged", path);
        if (rc != HIVE_WHOLE)
            hive_image_free(img);
    }
    if (hdr)
        pmm_free_run(hdr, 1);
    vfs_close(f);
    return rc;
}

/* Read the copy at PATH, for a caller that acts on one that is not there: only
 * a name proven missing is NONE, at the cost of asking its folder again. */
static const char *hive_name_at(const char *path);

static int hive_read_image(const char *path, hive_image_t *img)
{
    int rc = hive_read_file(path, img);
    const char *name = hive_name_at(path);
    char has[REG_MAX_KEY_NAME + 1];

    if (rc == HIVE_WHOLE && name &&
        (hive_payload_name(img->buf + HIVE_HEADER_SIZE, hive_image_header(img)->data_size, has) != 0 ||
         reg_stricmp(has, name) != 0)) {
        klog(LOG_ERROR, "hive", "'%s' holds the hive of another key", path);
        hive_image_free(img);
        return HIVE_NONE;
    }
    return rc == HIVE_UNREAD && vfs_name_state(path) == VFS_NAME_ABSENT ? HIVE_NONE : rc;
}

#define HIVE_FILE_BLOCK 4096u    /* a file grows by blocks of this size, or larger ones */

static uint64_t hive_file_blocks(uint64_t bytes)
{
    return (bytes + HIVE_FILE_BLOCK - 1u) / HIVE_FILE_BLOCK;
}

/* Open PATH to be written over with LEN bytes, making it when it is not there. A crash
 * can leave a name with no file behind it, which opens nothing and refuses a create:
 * it is deleted first. So is a file that would have to grow: a hive, its journal and
 * its backup grow in turn, each a block between the others', until the file system
 * can map no more pieces; made anew it is in one. Only called while another whole copy
 * of PATH's data exists. */
static struct vfs_node *hive_open_write(const char *path, uint32_t len)
{
    struct vfs_node *f;

    vfs_create(path, 1);
    f = vfs_open(path, HIVE_VFS_O_WRITE);
    if (f && (f->size == 0 || hive_file_blocks(len) <= hive_file_blocks(f->size)))
        return f;
    if (f)
        vfs_close(f);
    if (vfs_unlink(path) == 0)
        vfs_create(path, 1);
    return vfs_open(path, HIVE_VFS_O_WRITE);
}

/* Write an image over the copy at PATH and have the device hold it. */
static int hive_write_image(const char *path, const hive_image_t *img)
{
    struct vfs_node *f = hive_open_write(path, img->len);
    int rc;

    if (!f)
        return -1;
    rc = hive_write_through(f, img->len, img->buf);
    vfs_close(f);
    return rc;
}

/* A whole copy read back may still be only in the device's cache, when the
 * flush after it was written failed: nothing that rests on it is written over
 * before a flush has succeeded. */
static int hive_settle(const char *path)
{
    struct vfs_node *f = vfs_open(path, HIVE_VFS_O_WRITE);
    int rc;

    if (!f)
        return -1;
    rc = vfs_flush(f);
    vfs_close(f);
    return rc == 0 ? 0 : -1;
}

/* ---- Retire a journal by zeroing its magic; the file stays for the next save ---- */

static int hive_invalidate_log(const char *log_path)
{
    uint32_t zero = 0;
    struct vfs_node *f = vfs_open(log_path, HIVE_VFS_O_WRITE);
    int rc;

    if (!f)
        return -1;
    rc = hive_write_through(f, 4, (const uint8_t *)&zero);
    vfs_close(f);
    return rc;
}

/* ---- hive_save (journal-safe) ---- */

/* One save of a hive at a time: two would share its journal, and one would
 * retire it while the other is part way through the hive. Each of the hives
 * has a lock of its own, so a save waiting for the device holds up no other. */
static mutex_t s_hive_save_locks[HIVE_SAVE_LOCKS] = { [0 ... HIVE_SAVE_LOCKS - 1u] = MUTEX_INIT("hive_save") };

/* The lock of the hive at `path`: names are equal whatever their case, so
 * one file always takes one lock. */
uint32_t hive_save_lock_of(const char *path)
{
    uint32_t h = 0x811C9DC5u;

    for (; *path; path++) {
        uint8_t c = (uint8_t)*path;

        if (c >= 'A' && c <= 'Z')
            c = (uint8_t)(c + 32u);
        h = (h ^ c) * 0x01000193u;
    }
    return (h ^ (h >> 16)) % HIVE_SAVE_LOCKS;
}

#ifdef KERNEL_TESTS
static uint32_t s_unlocked_reads;

uint32_t registry_test_unlocked_reads(void)
{
    return __atomic_exchange_n(&s_unlocked_reads, 0u, __ATOMIC_SEQ_CST);
}
#endif

/* The tree at ROOT as a hive file, into IMG: 0, or -1 with nothing to free.
 * Read in one hold of the lock every change is made under, so no value is half
 * old and half new; the copy is at most HIVE_MAX_DATA_SIZE bytes, and the
 * memory is found, and the device written, with the lock free. The first hold
 * only sizes the tree; the next writes it, or sizes it again when it has grown. */
static int hive_snapshot(const reg_key_t *root, const char *filepath, hive_image_t *img)
{
    char name[HIVE_ROOT_NAME_MAX];
    uint32_t keys, values, bytes, tries, i;
    uint64_t flags;
    hive_header_t *hdr;
    hive_buf_t ser = {0};
    int rc = -1, written = 0;

    img->buf = (uint8_t *)0;
    img->pages = 0;
    for (tries = 0; tries < 4u; tries++) {
        keys = values = bytes = 0;
        ser.pos = ser.keys = ser.values = 0;
        flags = reg_enter();
        if (!root->name[0]) {      /* deleted since it was looked up: an empty tree is not its last state */
            reg_leave(flags);
            hive_image_free(img);
            return -1;
        }
        if (img->buf) {
            ser.buf = img->buf + HIVE_HEADER_SIZE;
            ser.cap = img->pages * (uint32_t)PMM_FRAME_SIZE - HIVE_HEADER_SIZE;
            if (ser.cap > HIVE_MAX_DATA_SIZE)
                ser.cap = HIVE_MAX_DATA_SIZE;
            written = hive_serialize_key(&ser, root, 0) == 0;
#ifdef KERNEL_TESTS
            if (!spin_is_locked(&reg_lock))
                s_unlocked_reads++;
#endif
        }
        rc = written ? 0 : hive_measure(root, 0, &keys, &values, &bytes);
        for (i = 0; i < HIVE_ROOT_NAME_MAX - 1 && root->name[i]; i++)
            name[i] = root->name[i];
        for (; i < HIVE_ROOT_NAME_MAX; i++)     /* nothing of the name an earlier try saw */
            name[i] = '\0';
        reg_leave(flags);
        if (rc != 0 || bytes > HIVE_MAX_DATA_SIZE) {
            klog(LOG_ERROR, "hive", "'%s' not saved: %s; the last copy is kept", filepath,
                 rc != 0 ? "its keys nest deeper than a load reads" : "it is larger than a load reads");
            hive_image_free(img);
            return -1;
        }
        if (written)
            break;
        hive_image_free(img);
        img->pages = (HIVE_HEADER_SIZE + bytes) / (uint32_t)PMM_FRAME_SIZE + 1u;
        img->buf = (uint8_t *)pmm_alloc_run(img->pages);
        if (!img->buf) {
            klog(LOG_ERROR, "hive", "Failed to alloc %u pages for hive save", (uint64_t)img->pages);
            return -1;
        }
    }
    if (!written) {
        hive_image_free(img);
        return -1;
    }

    __builtin_memset(img->buf, 0, HIVE_HEADER_SIZE);
    hdr = hive_image_header(img);
    hdr->magic        = HIVE_MAGIC;
    hdr->version      = HIVE_VERSION;
    hdr->timestamp    = uptime_ns();
    hdr->total_keys   = ser.keys;
    hdr->total_values = ser.values;
    hdr->data_offset  = HIVE_HEADER_SIZE;
    hdr->data_size    = ser.pos;
    hdr->data_crc     = hive_crc32(img->buf + HIVE_HEADER_SIZE, ser.pos);
    __builtin_memcpy(hdr->root_name, name, sizeof(name));
    hdr->checksum = hive_crc32(img->buf, HIVE_HEADER_SIZE);
    img->len = HIVE_HEADER_SIZE + ser.pos;

    /* What a load would say of it, before it replaces what one accepts. */
    if (!hive_header_fields_ok(hdr) || !hive_records_ok(img)) {
        klog(LOG_ERROR, "hive", "'%s' not saved: no load would take the tree; the last copy is kept", filepath);
        hive_image_free(img);
        return -1;
    }
    return 0;
}

/* Finish or drop the journal at LOG_PATH before a save writes its own there.
 * OLD is the hive as it is on the disk after it, or empty when that is not
 * whole. -1, with nothing lost, when the hive or the journal cannot be read,
 * or a whole journal, then the only such copy, cannot be put in the hive. */
static int hive_settle_old(const char *filepath, const char *log_path, hive_image_t *old)
{
    hive_image_t log;
    int log_rc, rc = 0;
    int old_rc = hive_read_image(filepath, old);

    if (old_rc == HIVE_UNREAD) {
        klog(LOG_ERROR, "hive", "'%s' cannot be read; not saved over", filepath);
        return -1;
    }
    log_rc = hive_read_image(log_path, &log);
    if (log_rc == HIVE_UNREAD) {
        klog(LOG_ERROR, "hive", "Journal '%s' cannot be read; not saved", log_path);
        rc = -1;
    } else if (log_rc == HIVE_WHOLE) {
        klog(LOG_WARN, "hive", "Recovering from journal: %s", log_path);
        hive_image_free(old);
        *old = log;                     /* what the hive now holds */
        if (hive_settle(log_path) != 0 || hive_write_image(filepath, old) != 0) {
            klog(LOG_ERROR, "hive", "Journal '%s' cannot be finished; not saved", log_path);
            rc = -1;
        }
    }
    if (rc != 0)
        hive_image_free(old);
    return rc;
}

/* Put the old hive, proven whole, in the backup; not over a backup that cannot
 * be read. The save goes on without it: its journal is on the device. */
static void hive_back_up(const char *bak_path, const hive_image_t *old)
{
    hive_image_t bak;
    int rc = hive_read_image(bak_path, &bak);

    hive_image_free(&bak);
    if (rc == HIVE_UNREAD)
        klog(LOG_WARN, "hive", "Backup '%s' kept as it is", bak_path);
    else if (hive_write_image(bak_path, old) != 0)
        klog(LOG_WARN, "hive", "Backup '%s' could not be written", bak_path);
}

/* Write the journal: the magic goes last, so one that validates is whole. */
static int hive_write_log(const char *log_path, hive_image_t *img)
{
    struct vfs_node *f = hive_open_write(log_path, img->len);
    int rc;

    if (!f)
        return -1;
    hive_image_header(img)->magic = 0;
    rc = hive_write_through(f, img->len, img->buf);
    hive_image_header(img)->magic = HIVE_MAGIC;
    if (rc == 0)
        rc = hive_write_through(f, HIVE_HEADER_SIZE, img->buf);
    vfs_close(f);
    return rc;
}

#define HIVE_KEY_PATH_MAX 2048u  /* the path of a key a hive is loaded into */
#define HIVE_PATH_MAX 160u      /* a hive's path with ".log" or ".bak" on its end */

/* Cut short, the journal's path would be the hive's own. */
static int hive_path_fits(const char *filepath)
{
    return reg_strlen(filepath) + sizeof(".log") <= HIVE_PATH_MAX;
}

/* A copy is written over only when another, proven whole, is on the device:
 * the journal while the hive holds the last save, the backup and the hive
 * while the journal holds this one. */
static int hive_save_locked(reg_key_t *root, const char *filepath)
{
    hive_image_t img, old;
    char log_path[HIVE_PATH_MAX];
    char bak_path[HIVE_PATH_MAX];
    int rc;

    if (!root || !filepath || !hive_path_fits(filepath)) return -1;
    if (!vfs_is_mounted(filepath[0])) return -1;

    hive_str_append(log_path, sizeof(log_path), filepath, ".log");
    hive_str_append(bak_path, sizeof(bak_path), filepath, ".bak");

    if (hive_snapshot(root, filepath, &img) != 0)
        return -1;
    if (hive_settle_old(filepath, log_path, &old) != 0) {
        hive_image_free(&img);
        return -1;
    }

    rc = hive_write_log(log_path, &img);
    if (rc != 0) {
        klog(LOG_ERROR, "hive", "Journal write failed for '%s'", log_path);
    } else {
        if (old.buf)
            hive_back_up(bak_path, &old);
        rc = hive_write_image(filepath, &img);
        if (rc != 0)
            klog(LOG_ERROR, "hive", "Write failed for '%s'", filepath);
        else
            (void)hive_invalidate_log(log_path);   /* still whole: the next load takes the same bytes */
    }
    if (rc == 0)
        klog(LOG_DEBUG, "hive", "Saved '%s': %u keys, %u values (%u bytes)", filepath,
             (uint64_t)hive_image_header(&img)->total_keys, (uint64_t)hive_image_header(&img)->total_values,
             (uint64_t)img.len);
    hive_image_free(&old);
    hive_image_free(&img);
    return rc;
}

int hive_save(reg_key_t *root, const char *filepath)
{
    mutex_t *lock = &s_hive_save_locks[hive_save_lock_of(filepath)];
    int rc;

    mutex_lock(lock);
    rc = hive_save_locked(root, filepath);
    mutex_unlock(lock);
    return rc;
}

#ifdef KERNEL_TESTS
int registry_test_save_locked(const char *path)
{
    return mutex_is_locked(&s_hive_save_locks[hive_save_lock_of(path)]);
}

void registry_test_save_hold(const char *path, int hold)
{
    mutex_t *lock = &s_hive_save_locks[hive_save_lock_of(path)];

    if (hold)
        mutex_lock(lock);
    else
        mutex_unlock(lock);
}

uint32_t registry_test_save_waiters(const char *path)
{
    return __atomic_load_n(&s_hive_save_locks[hive_save_lock_of(path)].num_waiters, __ATOMIC_SEQ_CST);
}
#endif

/* ---- Journal recovery ---- */

/* ---- Deserialization ----
 * The record layout is read only by registry_hive_parse.c. Loading walks the
 * payload a second time, after validation, with this visitor building the
 * tree. The walk is one hold of reg_lock. */

typedef struct hive_applied {
    reg_changes_t *ch;          /* who hears of it, each change at its own key; may be NULL */
    uint32_t       values;      /* put in the tree so far */
    int            facts;       /* volatile keys take what the image says of them */
} hive_applied_t;

/* What a start's own hive says of a volatile key is old: this boot's key stands as
 * it is. A hive someone loads says what they want in it. */
static int hive_leaves_out(int facts, const reg_key_t *key)
{
    return !facts && (key->flags & REG_FLAG_VOLATILE);
}

static void *hive_apply_key(void *ctx, void *parent, const char *name)
{
    hive_applied_t *applied = (hive_applied_t *)ctx;
    int created;

    if (hive_leaves_out(applied->facts, (reg_key_t *)parent))
        return parent;
    return reg_make_child_locked(applied->ch, (reg_key_t *)parent, name, 0, &created);
}

static int hive_apply_value(void *ctx, void *key, const char *vname,
                            uint32_t vtype, const uint8_t *data, uint32_t size)
{
    hive_applied_t *applied = (hive_applied_t *)ctx;

    if (hive_leaves_out(applied->facts, (reg_key_t *)key))
        return 0;
    if (reg_store_value_locked(applied->ch, (reg_key_t *)key, vname, vtype, data, size) != ERROR_SUCCESS)
        return -1;
    applied->values++;
    return 0;
}

#ifdef KERNEL_TESTS
int hive_validate_payload_for_test(const uint8_t *data, uint32_t data_size,
                                   uint32_t expected_keys,
                                   uint32_t expected_values)
{
    return hive_validate_payload(data, data_size, expected_keys,
                                 expected_values, (uint32_t *)0,
                                 (uint32_t *)0);
}
#endif

/* ---- Which copy to load ---- */

/* In the order they are tried: a journal holds the newest save. */
enum hive_copy { HIVE_COPY_LOG, HIVE_COPY_MAIN, HIVE_COPY_BAK, HIVE_COPIES };
static const char *const hive_suffix[HIVE_COPIES] = { ".log", "", ".bak" };

/* The best whole copy of the hive at FILEPATH from *WHICH on, read into IMG, and
 * which it is: 0, or -1 when none is whole. *UNREAD when one before it could not be
 * read. Writes nothing: the next save finishes a journal and replaces a damaged hive. */
static int hive_pick(const char *filepath, hive_image_t *img, uint32_t *which, uint8_t *unread)
{
    char path[HIVE_PATH_MAX];
    int rc;

    if (!hive_path_fits(filepath))
        return -1;
    for (; *which < HIVE_COPIES; ++*which) {
        hive_str_append(path, sizeof(path), filepath, hive_suffix[*which]);
        rc = hive_read_image(path, img);
        if (rc == HIVE_WHOLE) {
            if (*which == HIVE_COPY_LOG)
                klog(LOG_WARN, "hive", "Loading the journal of a save that was cut short: %s", path);
            else if (*which == HIVE_COPY_BAK)
                klog(LOG_WARN, "hive", "Main hive missing or damaged, using backup: %s", path);
            return 0;
        }
        if (rc == HIVE_UNREAD)
            *unread = 1;
    }
    return -1;
}

#ifdef KERNEL_TESTS
const char *hive_source_for_test(const char *path, char *out)
{
    uint32_t which = HIVE_COPY_LOG;
    hive_image_t img;
    uint8_t unread;

    if (hive_pick(path, &img, &which, &unread) != 0)
        return (const char *)0;
    hive_image_free(&img);
    hive_str_append(out, 160, path, hive_suffix[which]);
    return out;
}
#endif

/* ---- hive_load ---- */

/* What loading an image takes, counted on what is there now; it stops at the first key
 * or value with no room, or the first key deeper than a hive is read. A place in
 * `missing` stands for a key that is not there: its state, and how deep it is in its
 * hive, 0 where none saves it. Nothing is below one. */
typedef struct {
    reg_rooms_t left;
    int         facts;                      /* as in hive_applied_t */
    int         deep;                       /* stopped for the depth */
    uint8_t     missing[REG_STATES][HIVE_MAX_PARSE_DEPTH + 1u];
    uint8_t     left_out;                   /* stands for a missing key hive_leaves_out() is true of */
} hive_room_t;

static int hive_is_missing(const hive_room_t *room, const void *key)
{
    return (uintptr_t)key - (uintptr_t)room->missing < sizeof(room->missing);
}

/* The state of a key that is in the tree or stands for one that is not. */
static uint32_t hive_state_of(const hive_room_t *room, const void *key)
{
    if (!hive_is_missing(room, key))
        return reg_key_state_locked((const reg_key_t *)key);
    return (uint32_t)(((uintptr_t)key - (uintptr_t)room->missing) / sizeof(room->missing[0]));
}

static void *hive_missing_key(hive_room_t *room, uint32_t state, int depth)
{
    if (state == REG_ROOM_UNSAVED)
        depth = 0;
    room->deep = depth > (int)HIVE_MAX_PARSE_DEPTH;
    return room->deep ? (void *)0 : &room->missing[state][depth];
}

#ifdef KERNEL_TESTS
static uint32_t hive_test_compared;

uint32_t registry_test_hive_compared(void)
{
    return __atomic_exchange_n(&hive_test_compared, 0u, __ATOMIC_SEQ_CST);
}
#endif

static void *hive_count_key(void *ctx, void *parent, const char *name)
{
    hive_room_t *room = (hive_room_t *)ctx;
    int missing = hive_is_missing(room, parent), depth;
    reg_key_t *have;
    uint32_t state;

    if (parent == &room->left_out || (!missing && hive_leaves_out(room->facts, (reg_key_t *)parent)))
        return parent;
    have = missing ? (reg_key_t *)0 : reg_find_child((reg_key_t *)parent, name);

#ifdef KERNEL_TESTS
    (void)__atomic_fetch_add(&hive_test_compared, 1u, __ATOMIC_RELAXED);
#endif
    if (have)
        return have;
    state = missing ? reg_state_below(hive_state_of(room, parent), name)
                    : reg_new_state_locked((reg_key_t *)parent, name);
    depth = missing ? (int)(((uintptr_t)parent - (uintptr_t)room->missing) % sizeof(room->missing[0]))
                    : hive_depth_of((reg_key_t *)parent);
    if (!reg_take_room(room->left.keys, state, 1u))
        return (void *)0;
    if (!room->facts && (missing ? state != hive_state_of(room, parent) && state == REG_ROOM_UNSAVED
                                 : reg_is_fact_locked((reg_key_t *)parent, name)))
        return &room->left_out;             /* made volatile, and nothing put in it */
    return hive_missing_key(room, state, depth + 1);
}

static int hive_count_value(void *ctx, void *key, const char *vname,
                            uint32_t vtype, const uint8_t *data, uint32_t size)
{
    hive_room_t *room = (hive_room_t *)ctx;

    (void)vtype;
    (void)data;
    (void)size;
#ifdef KERNEL_TESTS
    (void)__atomic_fetch_add(&hive_test_compared, 1u, __ATOMIC_RELAXED);
#endif
    if (key == &room->left_out)
        return 0;
    if (!hive_is_missing(room, key) &&
        (hive_leaves_out(room->facts, (const reg_key_t *)key) || reg_find_value((const reg_key_t *)key, vname)))
        return 0;
    return reg_take_room(room->left.values, hive_state_of(room, key), 1u) ? 0 : -1;
}

/* Whether an image can be loaded, with the room in LEFT, into the key of STATE that is
 * MISSING levels below KEY: into KEY itself when that is 0. The walk is the one that applies the
 * image, so what it lets through is loaded whole. An image larger than the pools is
 * not walked: this runs with interrupts off. */
static long hive_image_fits_locked(const hive_image_t *img, reg_key_t *key, uint32_t state, uint32_t missing,
                                   const reg_rooms_t *left, int facts)
{
    const hive_header_t *hdr = hive_image_header(img);
    hive_room_t room = { .left = *left, .facts = facts };
    hive_visitor_t vis = { hive_count_key, hive_count_value, &room };
    void *root = key;

    if (hdr->total_keys > REG_KEY_POOL_SIZE || hdr->total_values > REG_VALUE_POOL_SIZE)
        return ERROR_OUTOFMEMORY;
    if (missing)
        root = hive_missing_key(&room, state, hive_depth_of(key) + (int)missing);
    if (root && hive_parse_payload(img->buf + HIVE_HEADER_SIZE, hdr->data_size, root, &vis,
                                   (uint32_t *)0, (uint32_t *)0) == 0)
        return ERROR_SUCCESS;
    return room.deep ? ERROR_INVALID_PARAMETER : ERROR_OUTOFMEMORY;
}

/* Put an image's keys and values in the tree at ROOT: the values, or -1. The
 * caller has checked, in the same hold, that there is room. */
static int hive_apply_image_locked(reg_changes_t *ch, const hive_image_t *img, reg_key_t *root, int facts)
{
    const hive_header_t *hdr = hive_image_header(img);
    hive_applied_t applied = { ch, 0, facts };
    uint32_t keys, values;
    hive_visitor_t vis = { hive_apply_key, hive_apply_value, &applied };

    if (hive_parse_payload(img->buf + HIVE_HEADER_SIZE, hdr->data_size, root, &vis, &keys, &values) < 0)
        return -1;
    return (int)applied.values;
}

static void hive_log_load(const hive_image_t *img, const char *filepath, int room, int loaded)
{
    const hive_header_t *hdr = hive_image_header(img);

    if (!room)
        klog(LOG_WARN, "hive", "'%s' holds %u keys and %u values, more than the "
             "registry pools have left; not loaded", filepath,
             (uint64_t)hdr->total_keys, (uint64_t)hdr->total_values);
    else if (loaded < 0)
        klog(LOG_WARN, "hive", "'%s' is whole but its key takes no changes; not loaded", filepath);
    else
        klog(LOG_DEBUG, "hive", "Loaded '%s': %u keys, %u values", filepath,
             (uint64_t)hdr->total_keys, (uint64_t)loaded);
}

/* Whether a load's target is gone: a watcher told of the load may have unloaded it. */
static int hive_target_gone(const reg_key_t *key)
{
    uint64_t flags = reg_enter();
    int gone = reg_key_is_detached_locked(key);

    reg_leave(flags);
    return gone;
}

/* All of an image, or none of it, in one hold, and then the image is given back. */
static int hive_load_image(hive_image_t *img, const char *filepath, reg_key_t *root)
{
    reg_changes_t ch;
    reg_rooms_t left;
    uint64_t flags;
    int room, loaded, facts;

    reg_changes_init(&ch);
    flags = reg_enter();
    facts = reg_is_volatile_locked(root);
    reg_rooms_left(&left);
    room = hive_image_fits_locked(img, root, reg_key_state_locked(root), 0, &left, facts) == ERROR_SUCCESS;
    loaded = room ? hive_apply_image_locked(&ch, img, root, facts) : -1;
    reg_changes_close_locked(&ch);
    reg_leave(flags);
    hive_log_load(img, filepath, room, loaded);
    hive_image_free(img);
    reg_tell_changes(&ch, (const char *)0);
    return hive_target_gone(root) ? -1 : loaded;
}

int hive_load(const char *filepath, reg_key_t *root)
{
    hive_image_t img;

    if (!filepath || !root) return -1;
    if (!vfs_is_mounted(filepath[0])) return -1;
    if (hive_read_file(filepath, &img) != HIVE_WHOLE)
        return -1;
    return hive_load_image(&img, filepath, root);
}

/* Where a load goes: the last key there is of those PATH names below ROOT, and how
 * many are missing. *state is that of the key itself, and LEFT the room there is once
 * the path is made. Refuses what the target alone refuses. */
static long hive_load_target_locked(HKEY root, const char *path, reg_key_t **base, reg_key_t **key,
                                    uint32_t *missing, uint32_t *state, reg_rooms_t *left)
{
    const char *rest = "";
    long fits;
    long rc = s_reg_closed ? ERROR_SHUTDOWN_IN_PROGRESS : reg_handle_key_locked(root, 0, base);

    *missing = 0;
    if (rc != ERROR_SUCCESS)
        return rc;
    *key = reg_walk(*base, path, &rest);
    if (!*key)
        return ERROR_FILE_NOT_FOUND;
    reg_rooms_left(left);
    *state = reg_key_state_locked(*key);
    fits = reg_path_fits_locked(*key, rest, 0, left, state);
    if (fits == ERROR_INVALID_PARAMETER)
        return fits;
    for (; *rest; ++*missing)
        rest = reg_skip_slashes(rest + reg_take_component(rest));
    if (*missing == 0)
        return ERROR_SUCCESS;
    rc = reg_handle_key_locked(root, KEY_CREATE_SUB_KEY, base);
    return rc == ERROR_SUCCESS ? fits : rc;
}

/* Load a hive into the key `path` names: *target, with its changes closed in `ch` for
 * the caller to tell. */
static long hive_load_key_at(const char *filepath, HKEY root, const char *path, reg_changes_t *ch,
                             reg_key_t **target)
{
    reg_key_t *base, *key = (reg_key_t *)0, *made = (reg_key_t *)0;
    int room = 1, loaded = -1;
    uint32_t missing, state;
    reg_rooms_t left;
    hive_image_t img;
    const char *p;
    uint64_t flags;
    long rc;

    /* Every part of the path has a name. A walk ends at an empty one, at a key
     * above the one asked for, and a root key is not one hive's to load over. */
    for (p = path; *p; p++)
        if (*p == '\\' && (p == path || p[1] == '\\' || p[1] == '\0'))
            return ERROR_INVALID_PARAMETER;
    if (p == path || reg_validate_path_limits(path) != ERROR_SUCCESS)
        return ERROR_INVALID_PARAMETER;
    /* What the target alone refuses is refused before the file is read. */
    flags = reg_enter();
    rc = hive_load_target_locked(root, path, &base, &key, &missing, &state, &left);
    reg_leave(flags);
    if (rc != ERROR_SUCCESS)
        return rc;
    if (!vfs_is_mounted(filepath[0]))
        return ERROR_BADDB;
    if (hive_read_file(filepath, &img) != HIVE_WHOLE)
        return img.too_large ? ERROR_OUTOFMEMORY : ERROR_BADDB;

    /* The tree may have changed while the file was read, so all of it is looked up
     * again, and from here to the last value it is one hold: a reader sees the key as
     * it was or with all of the hive in it. Made and filled without a handle, so a
     * full handle table stops no load. */
    flags = reg_enter();
    rc = hive_load_target_locked(root, path, &base, &key, &missing, &state, &left);
    if (rc == ERROR_SUCCESS) {
        rc = hive_image_fits_locked(&img, key, state, missing, &left, 1);
        room = rc != ERROR_OUTOFMEMORY;
    }
    if (rc == ERROR_SUCCESS)
        rc = reg_make_path_locked(ch, base, path, 0, &key, &made);
    if (rc == ERROR_SUCCESS) {
        loaded = hive_apply_image_locked(ch, &img, key, 1);
        rc = loaded < 0 ? ERROR_OUTOFMEMORY : ERROR_SUCCESS;
        reg_mark_dirty_locked(key);       /* loaded into a hive, its keys are that hive's to save */
    }
    reg_changes_close_locked(ch);
    reg_leave(flags);
    if (!room || rc == ERROR_SUCCESS)
        hive_log_load(&img, filepath, room, loaded);
    hive_image_free(&img);
    *target = key;
    return rc;
}

long hive_load_key(const char *filepath, HKEY root, const char *subkey)
{
    reg_key_t *key = (reg_key_t *)0;
    reg_changes_t ch;
    char *path;
    uint32_t i = 0;
    long rc = ERROR_INVALID_PARAMETER;

    if (!filepath || !subkey)
        return ERROR_INVALID_PARAMETER;
    /* A copy: the caller's may change while the file is read, and the path
     * checked is the one loaded into. */
    path = (char *)kmalloc(HIVE_KEY_PATH_MAX);
    if (!path)
        return ERROR_OUTOFMEMORY;
    reg_changes_init(&ch);
    while (i < HIVE_KEY_PATH_MAX && (path[i] = subkey[i]) != '\0')
        i++;
    if (i < HIVE_KEY_PATH_MAX)
        rc = hive_load_key_at(filepath, root, path, &ch, &key);
    kfree(path);
    reg_tell_changes(&ch, (const char *)0);
    return rc == ERROR_SUCCESS && hive_target_gone(key) ? ERROR_KEY_DELETED : rc;
}

int hive_load_best(const char *path, reg_key_t *root, uint8_t *held, uint8_t *stale)
{
    char copy[HIVE_PATH_MAX];
    uint32_t which;
    hive_image_t img;
    int rc = -1;

    *held = *stale = 0;
    /* Only the load knows whether a whole copy has room; if not, the next may. */
    for (which = HIVE_COPY_LOG; rc < 0 && hive_pick(path, &img, &which, held) == 0; which++) {
        hive_str_append(copy, sizeof(copy), path, hive_suffix[which]);
        rc = hive_load_image(&img, copy, root);
        if (rc < 0)
            *held = 1;
        *stale = which != HIVE_COPY_MAIN;
        /* A journal is not put over a hive that cannot be read. Asked only now, so
         * that no copy is read twice. */
        if (rc >= 0 && which == HIVE_COPY_LOG) {
            if (hive_read_image(path, &img) == HIVE_UNREAD)
                *held = 1;
            hive_image_free(&img);
        }
    }
    if (*held)
        klog(LOG_ERROR, "hive", "'%s' was not loaded whole: its changes are not saved until a restart loads it",
             path);
    return rc;
}

/* ============================================================================
 * Hive File Disk Layout
 *
 * Each HKLM sub-tree and HKU\Default gets its own .hive file under
 * C:\Impossible\System\Config\Registry\
 *
 * Dirty flags are set by RegSetValueEx / RegDeleteValue and cleared
 * after a successful hive_save.
 * ============================================================================ */

/* Hive descriptor: maps a root sub-key to a file path + dirty flag */
typedef struct {
    const char *path;        /* Hive file path on disk */
    reg_key_t **root_ptr;    /* Pointer to the root sub-key pointer */
    const char *sub_name;    /* Sub-key name under its parent */
    reg_key_t **parent_ptr;  /* Parent root key pointer */
    uint8_t     dirty;       /* HIVE_MARK_* */
    uint8_t     held;        /* the tree may be older than a copy on the disk: never saved */
    uint8_t     ended;       /* saved for the last time: the storage is being shut down */
    uint32_t    wait_ms;     /* after a save that failed, the saving thread tries again */
    uint64_t    due_ns;      /* only then; 0 if the last one did not fail */
} hive_desc_t;

static hive_desc_t hive_table[REG_HIVE_COUNT] = {
    { .path = REG_HIVE_DIR "\\SYSTEM.hive",   .sub_name = "SYSTEM",   .parent_ptr = &reg_root_hklm },
    { .path = REG_HIVE_DIR "\\SOFTWARE.hive", .sub_name = "SOFTWARE", .parent_ptr = &reg_root_hklm },
    { .path = REG_HIVE_DIR "\\DEFAULT.hive",  .sub_name = "Default",  .parent_ptr = &reg_root_hku },
};

/* The key whose hive PATH, its journal or its backup holds; NULL when it is
 * none of the table's. */
static const char *hive_name_at(const char *path)
{
    char main[HIVE_PATH_MAX];
    size_t len = reg_strlen(path);
    uint32_t i;

    if (len >= sizeof(main))
        return (const char *)0;
    if (len > 4u && (reg_stricmp(path + len - 4u, ".log") == 0 || reg_stricmp(path + len - 4u, ".bak") == 0))
        len -= 4u;
    __builtin_memcpy(main, path, len);
    main[len] = '\0';
    for (i = 0; i < REG_HIVE_COUNT; i++)
        if (reg_stricmp(hive_table[i].path, main) == 0)
            return hive_table[i].sub_name;
    return (const char *)0;
}

/* Set once persistence is on: nothing is marked or saved before. */
static uint8_t hive_table_inited = 0;

static uint32_t reg_new_state_locked(const reg_key_t *parent, const char *name)
{
    const reg_key_t *top = parent;
    const char *top_name = name;
    uint32_t i;

    if (!hive_table_inited || !parent || reg_is_volatile_locked(parent) || reg_is_fact_locked(parent, name))
        return REG_ROOM_UNSAVED;
    for (; top->parent; top = top->parent)
        top_name = top->name;
    for (i = 0; i < REG_HIVE_COUNT; i++)
        if (top == *hive_table[i].parent_ptr && reg_stricmp(top_name, hive_table[i].sub_name) == 0)
            return i + REG_ROOMS * reg_above_fact_locked(parent, name);
    return REG_ROOM_UNSAVED;
}

/* Set when there was no C: to load from: settings last until the restart. */
static uint8_t s_hives_unavailable = 0;

/* Set when the last save begins: the saving thread stops. */
static event_t s_saving_ended = EVENT_INIT("registry_end", EVENT_MANUAL_RESET, 0);

/* Count each key and value there is in the room of the hive that saves it: those of
 * before persistence was on are saved like any other. A key taken out has no name. */
static void reg_count_rooms_locked(void)
{
    uint32_t i, room;

    reg_memset(&s_reg_used, 0, sizeof(s_reg_used));
    for (i = 0; i < reg_key_pool_next; i++) {
        const reg_key_t *key = &reg_key_pool[i];

        if (reg_key_is_detached_locked(key))
            continue;
        room = reg_room_of(reg_key_state_locked(key));
        s_reg_used.keys[room]++;
        s_reg_used.values[room] += key->value_count;
    }
}

static void hive_table_init(void)
{
    uint64_t flags = reg_enter();

    if (!hive_table_inited) {
        hive_table_inited = 1;
        reg_count_rooms_locked();
    }
    reg_leave(flags);
}

/* Find the sub-key pointer for a hive descriptor. Needs reg_lock. */
static reg_key_t *hive_desc_root(const hive_desc_t *h)
{
    REG_WORK(REG_WORK_HIVE_ROOT);
    if (!h->parent_ptr || !*h->parent_ptr)
        return (reg_key_t *)0;
    return reg_find_child(*h->parent_ptr, h->sub_name);
}

static reg_key_t *hive_get_subkey(uint32_t idx)
{
    return hive_desc_root(&hive_table[idx]);
}

static int hive_is_root(const reg_key_t *key)
{
    uint32_t i;

    for (i = 0; i < REG_HIVE_COUNT; i++)
        if (hive_get_subkey(i) == key)
            return 1;
    return key == reg_find_child(reg_root_hklm, "HARDWARE");     /* kept in memory only */
}

static int hive_is_parent(const reg_key_t *key)
{
    uint32_t i;

    for (i = 0; i < REG_HIVE_COUNT; i++)
        if (hive_table[i].parent_ptr && *hive_table[i].parent_ptr == key && hive_get_subkey(i))
            return 1;
    return 0;
}

/* The root key of hive IDX, for a caller that does not hold the lock. A key keeps its
 * place in the pool when it is deleted; whoever uses it next looks at its name. */
static reg_key_t *hive_root_of(uint32_t idx)
{
    uint64_t flags = reg_enter();
    reg_key_t *root = hive_get_subkey(idx);

    reg_leave(flags);
    return root;
}

/* Which hives a flush saves: every one; marked ones; of those, the ones due for
 * another try (the saving thread's); or marked ones, and never again. */
enum hive_flush_mode { HIVE_FLUSH_ALWAYS, HIVE_FLUSH_MARKED, HIVE_FLUSH_DUE, HIVE_FLUSH_LAST };

static int hive_ensure_dir(const char *path);
static int registry_flush_hives(enum hive_flush_mode mode);

uint32_t registry_save_wait_ms(uint32_t last_ms)
{
    if (last_ms == 0)
        return 2u * HIVE_SAVE_PERIOD_MS;
    return last_ms >= HIVE_SAVE_PERIOD_MAX_MS / 2u ? HIVE_SAVE_PERIOD_MAX_MS : last_ms * 2u;
}

/* When the saving thread may try a hive again. Needs its save lock. */
static void hive_note_result(hive_desc_t *h, int rc)
{
    h->wait_ms = rc == 0 ? 0 : registry_save_wait_ms(h->wait_ms);
    h->due_ns = rc == 0 ? 0 : uptime_ns() + (uint64_t)h->wait_ms * 1000000u;
}

/* Save a hive and settle its dirty mark, all under its save lock: a clear mark
 * read with the lock held means the last change is saved, never that a save of
 * it is still running. The mark says "being saved" before the tree is read, so
 * a change made during the save marks it again, and a saving thread that ends
 * early leaves it unsaved. A failed save puts it back, and so does a marked
 * hive whose root is gone, which cannot be saved. With no ROOT, it is
 * descriptor H's root key of that moment: one found before the
 * wait, or before the mark was taken, may have been deleted and made anew, and
 * its successor would lose the mark. A held hive is refused and keeps its
 * mark: the copy it would replace may be the better one. After the last save of a
 * hive, the volume may be closed at any time, and no other starts. */
static int hive_flush_locked(hive_desc_t *h, reg_key_t *root, const char *filepath, uint8_t *dirty,
                             enum hive_flush_mode mode)
{
    mutex_t *lock = &s_hive_save_locks[hive_save_lock_of(filepath)];
    const int always = mode == HIVE_FLUSH_ALWAYS;
    int rc = 0;
    uint8_t was, saving = HIVE_MARK_SAVING;

    /* The thread that saves them all has nothing to do with a hive that has not
     * changed, and waits for none another save is at. */
    if (mode == HIVE_FLUSH_DUE && __atomic_load_n(dirty, __ATOMIC_SEQ_CST) == HIVE_MARK_CLEAN)
        return 0;
    if (mode != HIVE_FLUSH_DUE)
        mutex_lock(lock);
    else if (!mutex_trylock(lock))
        return 0;
    if (h && mode == HIVE_FLUSH_DUE && (h->ended || uptime_ns() < h->due_ns)) {
        mutex_unlock(lock);
        return 0;       /* power off has saved it, or it waits for its next try */
    }
    if (h && h->ended) {
        mutex_unlock(lock);
        return -1;
    }
    was = __atomic_load_n(dirty, __ATOMIC_SEQ_CST);
    if (was || always)
        __atomic_store_n(dirty, HIVE_MARK_SAVING, __ATOMIC_SEQ_CST);
    if (!root && h) {
        uint64_t flags = reg_enter();

        root = hive_desc_root(h);
        reg_leave(flags);
    }
    if (!root)
        rc = was || !h ? -1 : 0;
    else if (was || always) {
        const int held = h && __atomic_load_n(&h->held, __ATOMIC_SEQ_CST);

        if (h && h->wait_ms && !held)
            (void)hive_ensure_dir(filepath);    /* that may be why the last one failed */
        rc = held ? -1 : hive_save_locked(root, filepath);
    }
    if (h && (was || always))
        hive_note_result(h, rc);
    if (rc != 0)
        __atomic_store_n(dirty, HIVE_MARK_DIRTY, __ATOMIC_SEQ_CST);
    else    /* a change made meanwhile keeps its own mark */
        (void)__atomic_compare_exchange_n(dirty, &saving, HIVE_MARK_CLEAN, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    if (h && mode == HIVE_FLUSH_LAST)
        h->ended = 1;
    mutex_unlock(lock);
    return rc;
}

int hive_flush(reg_key_t *root, const char *filepath, uint8_t *dirty)
{
    return hive_flush_locked((hive_desc_t *)0, root, filepath, dirty, HIVE_FLUSH_ALWAYS);
}

static int hive_flush_index(uint32_t idx, enum hive_flush_mode mode)
{
    return hive_flush_locked(&hive_table[idx], (reg_key_t *)0, hive_table[idx].path, &hive_table[idx].dirty, mode);
}

/* ---- Dirty-flag tracking ---- */

#ifdef KERNEL_TESTS
static uint32_t s_mark_count;
static uint32_t s_mark_unlocked;        /* those made without reg_lock */

uint32_t registry_test_mark_count(void)
{
    return __atomic_exchange_n(&s_mark_count, 0u, __ATOMIC_SEQ_CST);
}

uint32_t registry_test_unlocked_marks(void)
{
    return __atomic_exchange_n(&s_mark_unlocked, 0u, __ATOMIC_SEQ_CST);
}
#endif

/* The hives holding a key, a bit each: none or one.
 * Walks up the parent chain to find which root sub-key the key belongs to. */
static uint32_t hive_mask_of(const reg_key_t *key)
{
    const reg_key_t *cur = key;
    uint32_t i;

    if (!hive_table_inited) return 0;

    /* Walk to depth-1 child of a root key */
    while (cur && cur->parent && cur->parent->parent) {
        if (cur->flags & REG_FLAG_VOLATILE)
            return 0;   /* nothing in a volatile subtree is ever saved */
        cur = cur->parent;
    }

    /* cur is now a direct child of a root key -- match it to a hive */
    for (i = 0; i < REG_HIVE_COUNT; i++) {
        reg_key_t *sub = hive_get_subkey(i);
        if (sub && sub == cur)
            return 1u << i;
    }
    return 0;
}

static void hive_mark_mask(uint32_t mask)
{
    uint32_t i;

#ifdef KERNEL_TESTS
    if (mask)
        __atomic_fetch_add(&s_mark_count, 1u, __ATOMIC_SEQ_CST);
    if (mask && !spin_is_locked(&reg_lock))
        __atomic_fetch_add(&s_mark_unlocked, 1u, __ATOMIC_SEQ_CST);
#endif
    for (i = 0; i < REG_HIVE_COUNT; i++)
        if (mask & (1u << i))
            __atomic_store_n(&hive_table[i].dirty, HIVE_MARK_DIRTY, __ATOMIC_SEQ_CST);
}

#ifdef KERNEL_TESTS
reg_key_t *registry_test_child(reg_key_t *parent, const char *name, int make)
{
    uint64_t flags = reg_enter();
    int created;
    reg_key_t *key = make ? reg_make_child_locked((reg_changes_t *)0, parent, name, 0, &created)
                          : reg_find_child(parent, name);

    reg_leave(flags);
    return key;
}

uint64_t registry_test_lock(void)
{
    return reg_enter();
}

void registry_test_unlock(uint64_t flags)
{
    reg_leave(flags);
}

static reg_changes_t s_test_runs[3];

void registry_test_run_add(uint32_t n, const struct thread *thr)
{
    uint64_t flags = reg_enter();

    reg_changes_init(&s_test_runs[n]);
    s_test_runs[n].owner = thr;
    s_test_runs[n].next = reg_runs;
    reg_runs = &s_test_runs[n];
    reg_leave(flags);
}

int registry_test_run_take(uint32_t n)
{
    uint64_t flags = reg_enter();
    reg_changes_t **at = &reg_runs;
    int there;

    while (*at && *at != &s_test_runs[n])
        at = &(*at)->next;
    there = *at != (reg_changes_t *)0;
    if (there)
        *at = (*at)->next;
    reg_leave(flags);
    return there;
}

int registry_test_hive_dirty_swap(uint32_t idx, uint8_t value)
{
    if (!hive_table_inited || idx >= REG_HIVE_COUNT)
        return -1;
    return (int)__atomic_exchange_n(&hive_table[idx].dirty, value, __ATOMIC_SEQ_CST);
}

int registry_test_hive_held_swap(uint32_t idx, uint8_t value)
{
    return (int)__atomic_exchange_n(&hive_table[idx].held, value, __ATOMIC_SEQ_CST);
}

uint32_t registry_test_key_pool_swap(uint32_t next)
{
    uint64_t flags = reg_enter();
    uint32_t was = reg_key_pool_next;

    reg_key_pool_next = next;
    reg_leave(flags);
    return was;
}

uint32_t registry_test_value_pool_swap(uint32_t next)
{
    uint64_t flags = reg_enter();
    uint32_t was = reg_value_pool_next;

    reg_value_pool_next = next;
    reg_leave(flags);
    return was;
}

void registry_test_hive_swap(uint32_t idx, reg_key_t ***parent, const char **path)
{
    reg_key_t **p = hive_table[idx].parent_ptr;
    const char *f = hive_table[idx].path;

    hive_table[idx].parent_ptr = *parent;
    hive_table[idx].path = *path;
    *parent = p;
    *path = f;
}

void registry_test_room_swap(uint32_t idx, uint32_t *keys, uint32_t *values)
{
    uint64_t flags = reg_enter();
    uint32_t k = s_reg_used.keys[idx], v = s_reg_used.values[idx];

    s_reg_used.keys[idx] = *keys;
    s_reg_used.values[idx] = *values;
    reg_leave(flags);
    *keys = k;
    *values = v;
}

void registry_test_heap_policy_forget(void)
{
    s_heap_policy_bound = 0;
}

int registry_test_flush_due(void)
{
    return registry_flush_hives(HIVE_FLUSH_DUE);
}

int registry_test_hives_unavailable_swap(int on)
{
    int was = s_hives_unavailable;

    s_hives_unavailable = on ? 1u : 0u;
    return was;
}

int registry_test_hive_wire(int on)
{
    int was = hive_table_inited ? 1 : 0;
    uint32_t i;

    if (on)
        hive_table_init();
    else
        hive_table_inited = 0;
    reg_count_rooms_locked();
    for (i = 0; i < REG_HIVE_COUNT; i++) {
        hive_table[i].ended = 0;
        hive_table[i].wait_ms = 0;
        hive_table[i].due_ns = 0;
    }
    s_reg_closed = 0;
    s_defaults_in = 0;
    event_reset(&s_saving_ended);
    return was;
}
#endif

/* ---- Directory creation helper ---- */

/* Make the folders the hives are in, where they are missing. */
static int hive_ensure_dir(const char *path)
{
    char dir[HIVE_PATH_MAX];
    uint32_t j;
    int rc = 0;

    REG_WORK(REG_WORK_HIVE_DIR);
    for (j = 0; path[j] && j < sizeof(dir); j++) {
        if (j > 2u && path[j] == '\\') {
            dir[j] = '\0';
            /* A name a crash left with no folder behind it goes first, as a file's does. */
            if (vfs_name_state(dir) == VFS_NAME_ABSENT && vfs_create(dir, VFS_DIRECTORY) != 0 &&
                (vfs_name_state(dir) != VFS_NAME_ABSENT || vfs_unlink(dir) != 0 ||
                 vfs_create(dir, VFS_DIRECTORY) != 0)) {
                klog(LOG_WARN, "registry", "Folder '%s' could not be made", dir);
                rc = -1;
            }
        }
        dir[j] = path[j];
    }
    return rc;
}

/* ---- Saving: the checked flush, its thread, and the last one ---- */

static int registry_flush_hives(enum hive_flush_mode mode)
{
    uint32_t i;
    int failures = 0;

    if (!registry_ready || !hive_table_inited)
        return -1;
    if (!vfs_is_mounted('C'))
        return -1;

    /* Every hive, marked or not: a save another thread has running may yet
     * fail and mark its hive again, and this returns only once it is done. */
    for (i = 0; i < REG_HIVE_COUNT; i++) {
        if (hive_flush_index(i, mode) != 0) {
            failures++;
            klog(LOG_ERROR, "registry", "Flush FAILED for hive: %s",
                 hive_table[i].path);
        }
    }
    return failures;  /* 0 = all clean, >0 = count of failed hives */
}

int registry_flush_checked(void)
{
    return registry_flush_hives(HIVE_FLUSH_MARKED);
}

/* First nothing more may be changed, then what was is saved: so every change
 * that was accepted is in that save, though programs still run. */
int registry_end_saving(void)
{
    uint64_t flags = reg_enter();
    uint32_t tries;

    s_reg_closed = 1;
    reg_leave(flags);
    event_set(&s_saving_ended);
    for (tries = 1; tries < HIVE_LAST_TRIES && registry_flush_hives(HIVE_FLUSH_MARKED) != 0; tries++)
        ;       /* a disk that fails once may work again */
    return registry_flush_hives(HIVE_FLUSH_LAST);
}

/* Saves what changed, so that no thread a user waits for has to. It takes turns
 * with the desktop and the programs, and while it waits it uses no processor. */
static void registry_saver(void *arg)
{
    (void)arg;
    (void)sched_set_thread_priority(task_current()->pid, thread_current()->id, SCHED_PRIO_USER);
    while (!event_wait_timeout(&s_saving_ended, HIVE_SAVE_PERIOD_MS))
        (void)registry_flush_hives(HIVE_FLUSH_DUE);
}

void registry_start_saver(void)
{
    if (!registry_ready || !hive_table_inited)
        return;
    if (kthread_create(registry_saver, (void *)0, REGISTRY_SAVER_STACK) < 0)
        klog(LOG_ERROR, "registry", "No thread to save settings: they are saved at shutdown only");
}

/* ---- RegFlushKey: force an immediate flush of one hive ---- */

long RegFlushKey(HKEY hKey)
{
    uint32_t i, hives = 0;
    int all = 0;
    reg_key_t *key;
    uint64_t flags;
    long rc;

    /* Flushing forces persistence I/O; require a read right on the handle so a
     * no-access handle cannot drive disk activity. */
    flags = reg_enter();
    rc = reg_handle_key_locked(hKey, KEY_QUERY_VALUE, &key);
    if (rc == ERROR_SUCCESS) {
        hives = hive_mask_of(key);
        all = key == reg_root_hklm || key == reg_root_hku;
    }
    reg_leave(flags);
    if (rc != ERROR_SUCCESS)
        return rc;

    if (s_hives_unavailable)
        return ERROR_NOT_READY;
    /* Nothing persisted yet this boot -- nothing to flush. */
    if (!registry_ready || !hive_table_inited)
        return ERROR_SUCCESS;

    /* A key no file holds (it or a key above it is volatile, or it is under no
     * hive) is a no-op success, as in Win32. */
    if (hives == 0 && !all)
        return ERROR_SUCCESS;
    if (!vfs_is_mounted('C'))
        return ERROR_NOT_READY;

    /* A persisted-root handle (\Registry\Machine, \Registry\User) covers
     * several hives; flush all of them rather than returning a no-op that
     * would silently drop dirty SYSTEM/SOFTWARE/HARDWARE/DEFAULT data.  Only
     * these two roots back hives. */
    if (all)
        return registry_flush_checked() > 0 ? ERROR_REGISTRY_IO_FAILED : ERROR_SUCCESS;

    /* Save only the single hive that holds the key. */
    for (i = 0; i < REG_HIVE_COUNT; i++)
        if ((hives & (1u << i)) && hive_flush_index(i, HIVE_FLUSH_ALWAYS) != 0)
            return ERROR_REGISTRY_IO_FAILED;
    return ERROR_SUCCESS;
}

int registry_persistence_active(void)
{
    /* Persistence-ORIGIN latch, not flush liveness. hive_table_inited is set
     * once the on-disk hive layer first engages this boot (save/load) and is
     * never cleared, so recoverable hive copies (main/.bak/journal) may exist
     * from here on. It deliberately does NOT test vfs_is_mounted('C'): a later
     * unmount must not make this return 0 and re-open the in-memory absorb
     * path for disk-originated one-shot secrets. Side-effect free (saves
     * nothing) -- unlike registry_flush_checked(), which DOES flush and which
     * returns -1 on unmount. */
    return (registry_ready && hive_table_inited) ? 1 : 0;
}

/* ---- registry_save_all ---- */

void registry_save_all(void)
{
    uint32_t i, failed = 0;

    if (!registry_ready) return;
    if (!vfs_is_mounted('C')) return;

    hive_table_init();

    for (i = 0; i < REG_HIVE_COUNT; i++)
        (void)hive_ensure_dir(hive_table[i].path);
    for (i = 0; i < REG_HIVE_COUNT; i++)
        failed += hive_flush_index(i, HIVE_FLUSH_ALWAYS) != 0 ? 1u : 0u;

    if (failed == 0)
        klog(LOG_DEBUG, "registry", "All hives saved to disk");
}

/* ---- registry_load_hives ---- */

/* Whether a boot keeps the registry in memory: the kernel tests change settings at
 * will, so one that runs them neither loads nor saves. An image without them runs
 * none, whatever it is asked. */
int registry_boot_in_memory(int tests_in_image, int test, int debug)
{
    return tests_in_image && (test || debug);
}

void registry_load_hives(void)
{
    uint32_t i;
    uint32_t loaded = 0;

    if (!registry_ready) return;
    if (!vfs_is_mounted('C')) {
        s_hives_unavailable = 1;
        klog(LOG_ERROR, "registry", "C: is not mounted: settings changed now are lost at the restart");
        return;
    }

    hive_table_init();

    for (i = 0; i < REG_HIVE_COUNT; i++) {
        reg_key_t *sub = hive_root_of(i);
        uint8_t held = 0, stale = 0;
        int rc;

        if (!sub) continue;

        if (hive_ensure_dir(hive_table[i].path) != 0)
            hive_note_result(&hive_table[i], -1);       /* the next save tries again */
        rc = hive_load_best(hive_table[i].path, sub, &held, &stale);   /* none whole: the defaults stay */
        __atomic_store_n(&hive_table[i].held, held, __ATOMIC_SEQ_CST);
        if (stale) {
            uint64_t flags = reg_enter();

            reg_mark_dirty_locked(sub);   /* the next flush puts the hive itself right */
            reg_leave(flags);
        }
        if (rc > 0) {
            loaded++;
            klog(LOG_DEBUG, "registry", "Loaded hive: %s (%d values)",
                 hive_table[i].path, rc);
        }
    }

    klog(LOG_INFO, "registry", "Hive load complete: %u/%u hives loaded (%u keys, %u values in use)",
         (uint64_t)loaded, (uint64_t)REG_HIVE_COUNT, (uint64_t)reg_keys_used(), (uint64_t)reg_values_used());
}

/* ---- Boot number ---- */

#define BOOT_ID_PATH "SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Memory Management\\PrefetchParameters"

uint32_t registry_count_boot(void)
{
    HKEY key = (HKEY)0;
    uint32_t disp, id = 0;

    if (RegCreateKeyEx(HKEY_LOCAL_MACHINE, BOOT_ID_PATH, 0, (const char *)0, 0, KEY_ALL_ACCESS,
                       (void *)0, &key, &disp) != ERROR_SUCCESS)
        return 0;
    (void)RegGetDword(key, "BootId", &id);      /* none yet: this is the first */
    id++;
    if (RegSetDword(key, "BootId", id) != ERROR_SUCCESS)
        id = 0;
    RegCloseKey(key);
    s_defaults_in = hive_table_inited;
    return id;
}
