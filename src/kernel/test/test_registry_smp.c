/* ============================================================================
 * test_registry_smp.c -- the registry used from two CPUs at once
 *
 * The other CPU runs its side in a deferred call aimed at it. A round that has to
 * collide starts both sides from one barrier. The key pool never gives a slot back,
 * so a test returns its mark to where it found it once its keys are gone and the
 * other CPU is done.
 * ============================================================================ */

#ifdef KERNEL_TESTS

#include "kernel/test/test.h"
#include "kernel/types.h"
#include "kernel/nt/nt_types.h"
#include "kernel/nt/ntstatus.h"
#include "kernel/nt/service_numbers.h"
#include "kernel/nt/ssdt.h"
#include "kernel/sched/dpc.h"
#include "kernel/sched/irql.h"
#include "kernel/sched/sched.h"
#include "kernel/sched/task.h"
#include "kernel/smp.h"
#include "kernel/env_apppaths.h"
#include "kernel/security/mic.h"
#include "registry.h"
#include "libc/string.h"
#include "test_two_cpus.h"

#define RS_BASE     "Software\\SmpTest"
#define RS_SPINS    400000000u          /* a wait that gives up: seconds, never reached */
#define RS_BATCHES  40u
#define RS_ROUNDS   25u                 /* a batch: at most four keys a round */

typedef void (*rs_side_fn)(void);

static KDPC       s_rs_dpc;
static rs_side_fn  s_rs_side;
static uint32_t    s_rs_begun;          /* the other CPU is in its side */
static uint32_t    s_rs_done;           /* the other CPU's side has returned */
static uint32_t    s_rs_over;           /* this CPU's side is at its end */
static uint32_t    s_rs_lost;           /* one never did: its state is still in use */
static uint32_t    s_rs_at[2];          /* the last barrier each side reached */
static uint32_t    s_rs_stop;           /* a side gave up waiting: both leave */

static void rs_dpc(KDPC *dpc, void *context, void *arg1, void *arg2)
{
    (void)dpc; (void)context; (void)arg1; (void)arg2;
    __atomic_store_n(&s_rs_begun, 1u, __ATOMIC_RELEASE);
    s_rs_side();
    __atomic_store_n(&s_rs_done, 1u, __ATOMIC_RELEASE);
}

static int rs_wait(const uint32_t *word, uint32_t want)
{
    uint32_t spins = 0;

    while (__atomic_load_n(word, __ATOMIC_ACQUIRE) < want) {
        if (++spins == RS_SPINS || __atomic_load_n(&s_rs_stop, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&s_rs_stop, 1u, __ATOMIC_RELEASE);
            return 0;
        }
        __asm__ volatile ("pause");
    }
    return 1;
}

/* Both sides meet at step `n`, counted from 1. 0: the other did not come. */
static int rs_meet(uint32_t side, uint32_t n)
{
    __atomic_store_n(&s_rs_at[side], n, __ATOMIC_RELEASE);
    return rs_wait(&s_rs_at[side ^ 1u], n);
}

/* Run `fn` on another CPU, in a deferred call: it runs no threads yet, and the registry
 * takes the CPU itself for the one that calls (reg_runner()). 0 (and a skip) when there
 * is none. */
int test_other_cpu_start(rs_side_fn fn)
{
    uint32_t slot, me = smp_this_cpu()->cpu_id;

    if (__atomic_load_n(&s_rs_lost, __ATOMIC_ACQUIRE)) {
        TEST_ASSERT(0, "the other CPU never came back from an earlier test");
        return 0;
    }
    for (slot = 0; slot < MAX_CPUS; slot++)
        if (slot != me && smp_cpu_is_online(slot))
            break;
    if (slot == MAX_CPUS) {
        TEST_SKIP("one CPU");
        return 0;
    }
    s_rs_side = fn;
    s_rs_done = s_rs_stop = s_rs_over = s_rs_begun = 0;
    s_rs_at[0] = s_rs_at[1] = 0;
    KeInitializeDpc(&s_rs_dpc, rs_dpc, (void *)0);
    KeSetTargetProcessorDpc(&s_rs_dpc, (uint8_t)slot);
    (void)KeInsertQueueDpc(&s_rs_dpc, (void *)0, (void *)0);
    (void)rs_wait(&s_rs_begun, 1u);
    return 1;
}

int test_other_cpu_wanted(void)
{
    return !__atomic_load_n(&s_rs_over, __ATOMIC_ACQUIRE);
}

int test_other_cpu_finish(void)
{
    uint32_t spins = 0;

    __atomic_store_n(&s_rs_over, 1u, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&s_rs_done, __ATOMIC_ACQUIRE) && ++spins < RS_SPINS)
        __asm__ volatile ("pause");
    if (!__atomic_load_n(&s_rs_done, __ATOMIC_ACQUIRE))
        __atomic_store_n(&s_rs_lost, 1u, __ATOMIC_RELEASE);
    TEST_ASSERT(s_rs_done && !s_rs_stop, "the other CPU did its part");
    return !s_rs_lost;
}

/* Make HKLM\Software\SmpTest\<name>, or open it, and close it again. 1: made here. */
static int rs_make(const char *path, uint32_t options)
{
    uint32_t disp = 0;
    HKEY k = (HKEY)0;

    if (RegCreateKeyEx(HKEY_LOCAL_MACHINE, path, 0, NULL, options, KEY_ALL_ACCESS, NULL, &k, &disp) != ERROR_SUCCESS)
        return 0;
    (void)RegCloseKey(k);
    return disp == REG_CREATED_NEW_KEY;
}

/* ---- Making, listing and deleting ---- */

static uint32_t s_rs_made[2], s_rs_bad[2];

static void rs_churn(uint32_t side)
{
    static const char *const own[2] = { RS_BASE "\\Cpu0", RS_BASE "\\Cpu1" };
    static const uint8_t data[4] = { 1, 2, 3, 4 };
    uint32_t i;

    if (!rs_meet(side, 1u))
        return;
    for (i = 0; i < RS_ROUNDS; i++) {
        char name[REG_MAX_KEY_NAME + 1];
        uint32_t len = sizeof(name), n, type, size = 4;
        uint8_t got[4] = { 0 };
        HKEY k = (HKEY)0, base = (HKEY)0;

        s_rs_made[side] += (uint32_t)rs_make(own[side], 0);
        s_rs_made[side] += (uint32_t)rs_make(RS_BASE "\\Both", 0);
        if (RegOpenKeyEx(HKEY_LOCAL_MACHINE, own[side], 0, KEY_ALL_ACCESS, &k) != ERROR_SUCCESS ||
            RegSetValueEx(k, "V", 0, REG_BINARY, data, 4) != ERROR_SUCCESS ||
            RegQueryValueEx(k, "V", NULL, &type, got, &size) != ERROR_SUCCESS || size != 4 || got[3] != 4)
            s_rs_bad[side]++;           /* nobody else touches this key */
        (void)RegCloseKey(k);
        if (RegOpenKeyEx(HKEY_LOCAL_MACHINE, RS_BASE, 0, KEY_READ, &base) != ERROR_SUCCESS ||
            RegQueryInfoKey(base, NULL, NULL, NULL, &n, NULL, NULL, NULL, NULL, NULL, NULL, NULL) != ERROR_SUCCESS ||
            n == 0 || n > 3u || RegEnumKeyEx(base, 0, name, &len, NULL, NULL, NULL, NULL) != ERROR_SUCCESS)
            s_rs_bad[side]++;           /* its own key is there, so one to three are */
        (void)RegCloseKey(base);
        (void)RegDeleteKey(HKEY_LOCAL_MACHINE, RS_BASE "\\Both");
        if (RegDeleteKey(HKEY_LOCAL_MACHINE, own[side]) != ERROR_SUCCESS)
            s_rs_bad[side]++;
    }
}

static void rs_churn_other(void) { rs_churn(1u); }

/* Two CPUs make, fill, list and delete keys under one parent, a key of their own and
 * one both want: no change is lost, and no slot of the pool is given out twice. */
static void test_registry_smp_churn(void)
{
    uint32_t batch, made = 0, used = 0, bad = 0, keys = 0, values = 0;
    HKEY base = (HKEY)0;

    if (RegCreateKeyEx(HKEY_LOCAL_MACHINE, RS_BASE, 0, NULL, 0, KEY_ALL_ACCESS, NULL, &base, NULL) != ERROR_SUCCESS) {
        TEST_ASSERT(0, "a key to work under");
        return;
    }
    for (batch = 0; batch < RS_BATCHES; batch++) {
        uint32_t mark = reg_keys_used();
        uint32_t vmark = reg_values_used();

        s_rs_made[0] = s_rs_made[1] = s_rs_bad[0] = s_rs_bad[1] = 0;
        if (!test_other_cpu_start(rs_churn_other))
            break;
        rs_churn(0);
        if (!test_other_cpu_finish())
            return;
        (void)RegDeleteKey(HKEY_LOCAL_MACHINE, RS_BASE "\\Both");
        made += s_rs_made[0] + s_rs_made[1];
        bad += s_rs_bad[0] + s_rs_bad[1];
        used += registry_test_key_pool_swap(mark) - mark;
        (void)registry_test_value_pool_swap(vmark);
    }
    if (batch == RS_BATCHES) {
        TEST_ASSERT_EQ(bad, 0u, "every call on a key of its own does what it says");
        TEST_ASSERT(made >= 2u * RS_BATCHES * RS_ROUNDS, "each made its own every time");
        TEST_ASSERT_EQ(used, made, "and each key made took one slot");
        TEST_ASSERT_EQ(RegQueryInfoKey(base, NULL, NULL, NULL, &keys, NULL, NULL, &values, NULL, NULL, NULL, NULL),
                       ERROR_SUCCESS, "the parent is asked");
        TEST_ASSERT(keys == 0 && values == 0 && RegEnumKeyEx(base, 0, (char[8]){0}, &(uint32_t){8}, NULL, NULL, NULL,
                                                             NULL) == ERROR_NO_MORE_ITEMS,
                    "and none is left");
    }
    (void)RegCloseKey(base);
    (void)RegDeleteTree(HKEY_LOCAL_MACHINE, RS_BASE);
}

/* ---- Two calls that want the same key ---- */

#define RS_RACES 60u

enum rs_race { RS_RACE_CREATE, RS_RACE_RENAME, RS_RACE_DELETE, RS_RACE_REUSE, RS_RACE_KINDS };

static enum rs_race s_rs_race;
static long         s_rs_rc[2];
static HKEY         s_rs_handle;
static HKEY         s_rs_again;         /* opened in its slot, until the race is judged */
static uint32_t     s_rs_reused;        /* times it was that slot */

static void rs_race_one(uint32_t side)
{
    switch (s_rs_race) {
    case RS_RACE_CREATE:                /* one wants it kept, the other volatile */
        s_rs_rc[side] = rs_make(RS_BASE "\\Race", side ? REG_OPTION_VOLATILE : 0u);
        break;
    case RS_RACE_RENAME:                /* two keys want one name */
        s_rs_rc[side] = RegRenameKey(HKEY_LOCAL_MACHINE, side ? RS_BASE "\\B" : RS_BASE "\\A", "Race");
        break;
    case RS_RACE_DELETE:                /* a key renamed while it is deleted */
        s_rs_rc[side] = side ? RegDeleteKey(HKEY_LOCAL_MACHINE, RS_BASE "\\A")
                             : RegRenameKey(HKEY_LOCAL_MACHINE, RS_BASE "\\A", "Race");
        break;
    case RS_RACE_REUSE:                 /* a handle closed and its slot given to another key */
        if (side) {
            s_rs_reused += RegCloseKey(s_rs_handle) == ERROR_SUCCESS &&
                           RegOpenKeyEx(HKEY_LOCAL_MACHINE, RS_BASE "\\B", 0, KEY_READ, &s_rs_again) ==
                               ERROR_SUCCESS && s_rs_again == s_rs_handle;
        } else {
            s_rs_rc[0] = reg_delete_key(s_rs_handle);
        }
        break;
    default:
        break;
    }
}

static void rs_race_other(void)
{
    uint32_t i;

    for (i = 0; i < RS_RACES; i++) {
        if (!rs_meet(1u, 2u * i + 1u))
            return;
        rs_race_one(1u);
        if (!rs_meet(1u, 2u * i + 2u))
            return;
    }
}

static int rs_there(const char *path)
{
    HKEY k = (HKEY)0;

    if (RegOpenKeyEx(HKEY_LOCAL_MACHINE, path, 0, KEY_READ, &k) != ERROR_SUCCESS)
        return 0;
    (void)RegCloseKey(k);
    return 1;
}

/* Whether the race just run ended as one call after the other would. */
static int rs_race_is_right(void)
{
    int right = 1;
    HKEY k = (HKEY)0;

    switch (s_rs_race) {
    case RS_RACE_CREATE:                /* one made it, and what that one asked for holds */
        (void)RegOpenKeyEx(HKEY_LOCAL_MACHINE, RS_BASE "\\Race", 0, KEY_READ, &k);
        right = s_rs_rc[0] + s_rs_rc[1] == 1 && k &&
                ((k->key->flags & REG_FLAG_VOLATILE) != 0) == (s_rs_rc[1] != 0);
        (void)RegCloseKey(k);
        break;
    case RS_RACE_RENAME:
        right = (s_rs_rc[0] == ERROR_SUCCESS && s_rs_rc[1] == ERROR_ALREADY_EXISTS) ||
                (s_rs_rc[1] == ERROR_SUCCESS && s_rs_rc[0] == ERROR_ALREADY_EXISTS);
        right = right && rs_there(RS_BASE "\\Race") && rs_there(RS_BASE "\\A") != rs_there(RS_BASE "\\B");
        break;
    case RS_RACE_DELETE:
        right = (s_rs_rc[0] == ERROR_SUCCESS) != (s_rs_rc[1] == ERROR_SUCCESS) && !rs_there(RS_BASE "\\A") &&
                rs_there(RS_BASE "\\Race") == (s_rs_rc[0] == ERROR_SUCCESS);
        break;
    case RS_RACE_REUSE:                 /* the key it was opened on goes, or none does */
        right = rs_there(RS_BASE "\\B") && rs_there(RS_BASE "\\A") == (s_rs_rc[0] != ERROR_SUCCESS);
        break;
    default:
        break;
    }
    return right;
}

static void test_registry_smp_races(void)
{
    static const char *const what[RS_RACE_KINDS] = {
        "a key two calls make is made once, as the one that made it asked",
        "of two keys renamed to one name, one gets it",
        "a key is renamed or deleted, never both",
        "a delete by a handle takes the key the handle's rights are for",
    };

    for (s_rs_race = RS_RACE_CREATE; s_rs_race < RS_RACE_KINDS; s_rs_race++) {
        uint32_t i, wrong = 0, mark;

        (void)rs_make(RS_BASE, 0);
        mark = reg_keys_used();
        s_rs_reused = 0;
        if (!test_other_cpu_start(rs_race_other))
            break;
        for (i = 0; i < RS_RACES; i++) {
            s_rs_rc[0] = s_rs_rc[1] = 0;
            s_rs_handle = s_rs_again = (HKEY)0;
            if (s_rs_race != RS_RACE_CREATE) {
                (void)rs_make(RS_BASE "\\A", 0);
                (void)rs_make(RS_BASE "\\B", 0);
            }
            if (s_rs_race == RS_RACE_REUSE)
                (void)RegOpenKeyEx(HKEY_LOCAL_MACHINE, RS_BASE "\\A", 0, KEY_ALL_ACCESS, &s_rs_handle);
            if (!rs_meet(0, 2u * i + 1u))
                break;
            rs_race_one(0);
            if (!rs_meet(0, 2u * i + 2u))
                break;
            wrong += !rs_race_is_right();
            (void)RegCloseKey(s_rs_again);
            (void)RegDeleteTree(HKEY_LOCAL_MACHINE, RS_BASE "\\A");
            (void)RegDeleteTree(HKEY_LOCAL_MACHINE, RS_BASE "\\B");
            (void)RegDeleteTree(HKEY_LOCAL_MACHINE, RS_BASE "\\Race");
        }
        if (!test_other_cpu_finish())
            return;
        TEST_ASSERT_EQ(wrong, 0u, what[s_rs_race]);
        if (s_rs_race == RS_RACE_REUSE)
            TEST_ASSERT_EQ(s_rs_reused, RS_RACES, "and its slot was given to the other key every time");
        (void)registry_test_key_pool_swap(mark);
    }
    (void)RegDeleteTree(HKEY_LOCAL_MACHINE, RS_BASE);
}

/* ---- A watcher that is being called ---- */

static uint32_t s_rs_inside;            /* the callback has begun */
static uint32_t s_rs_leave;             /* it may end */
static uint32_t s_rs_left;              /* it has ended */

/* Stays a while after it may end, reading its context as a real one does. */
static void rs_slow_callback(const char *path, uint32_t change, const char *value, void *ctx)
{
    uint32_t i;

    (void)path; (void)change; (void)value;
    __atomic_store_n(&s_rs_inside, 1u, __ATOMIC_RELEASE);
    (void)rs_wait(&s_rs_leave, 1u);
    for (i = 0; i < 2000000u; i++)
        __asm__ volatile ("pause");
    __atomic_store_n((uint32_t *)ctx, 1u, __ATOMIC_RELEASE);
}

static void rs_write_watched(void)
{
    HKEY k = (HKEY)0;

    if (RegOpenKeyEx(HKEY_LOCAL_MACHINE, RS_BASE "\\Watched", 0, KEY_ALL_ACCESS, &k) == ERROR_SUCCESS) {
        (void)RegSetDword(k, "V", 1);
        (void)RegCloseKey(k);
    }
}

static uint64_t rs_watch_slowly(reg_notify_fn callback)
{
    uint64_t id = 0;
    HKEY k = (HKEY)0;

    s_rs_inside = s_rs_leave = s_rs_left = 0;
    if (RegCreateKeyEx(HKEY_LOCAL_MACHINE, RS_BASE "\\Watched", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, NULL) ==
        ERROR_SUCCESS)
        id = reg_notify_register(k, REG_NOTIFY_CHANGE_LAST_SET, 0, callback, &s_rs_left, 0);
    (void)RegCloseKey(k);
    TEST_ASSERT(id != 0, "a key is watched");
    return id;
}

/* Once a watcher is taken off, its context may be freed: the call waits for a callback
 * that is running on another CPU, also when an earlier call or the key's deletion took
 * the watcher off, and says so where it cannot wait. */
static void test_registry_smp_unregister_waits(void)
{
    enum { RS_FIRST_CALL, RS_SECOND_CALL, RS_KEY_DELETED, RS_WAYS } way;

    for (way = RS_FIRST_CALL; way < RS_WAYS; way++) {
        uint64_t id = rs_watch_slowly(rs_slow_callback);
        long rc;

        if (!id || !test_other_cpu_start(rs_write_watched)) {
            (void)RegUnregisterNotify(id);
            break;
        }
        TEST_ASSERT(rs_wait(&s_rs_inside, 1u), "the other CPU is in the callback");
        if (way == RS_KEY_DELETED)
            TEST_ASSERT_EQ(RegDeleteKey(HKEY_LOCAL_MACHINE, RS_BASE "\\Watched"), ERROR_SUCCESS, "the key goes");
        if (way != RS_FIRST_CALL) {
            uint32_t left;
            KIRQL old;

            KeRaiseIrql(DISPATCH_LEVEL, &old);
            rc = RegUnregisterNotify(id);
            left = __atomic_load_n(&s_rs_left, __ATOMIC_ACQUIRE);
            KeLowerIrql(old);
            TEST_ASSERT(rc == ERROR_IO_PENDING && left == 0, "where it cannot wait it says a call still runs");
        }
        __atomic_store_n(&s_rs_leave, 1u, __ATOMIC_RELEASE);
        rc = RegUnregisterNotify(id);
        TEST_ASSERT_EQ(__atomic_load_n(&s_rs_left, __ATOMIC_ACQUIRE), 1u, "where it can, the callback has ended");
        TEST_ASSERT_EQ(rc, way == RS_FIRST_CALL ? ERROR_SUCCESS : ERROR_FILE_NOT_FOUND, "and it says who took it off");
        if (!test_other_cpu_finish())
            return;
    }
    (void)RegDeleteTree(HKEY_LOCAL_MACHINE, RS_BASE);
}

/* Gives the CPU away inside the callback, so another thread of this CPU runs meanwhile. */
static void rs_yielding_callback(const char *path, uint32_t change, const char *value, void *ctx)
{
    uint32_t i;

    (void)path; (void)change; (void)value;
    __atomic_store_n(&s_rs_inside, 1u, __ATOMIC_RELEASE);
    for (i = 0; i < 1000000u && !__atomic_load_n(&s_rs_leave, __ATOMIC_ACQUIRE); i++)
        thread_yield();
    for (i = 0; i < 20u; i++)           /* and stays a while after it may end */
        thread_yield();
    __atomic_store_n((uint32_t *)ctx, 1u, __ATOMIC_RELEASE);
}

static void rs_write_thread(void *arg)
{
    (void)arg;
    rs_write_watched();
}

/* The same between two threads of one CPU. */
static void test_registry_unregister_waits_for_thread(void)
{
    uint64_t id = rs_watch_slowly(rs_yielding_callback);
    int tid = kthread_create(rs_write_thread, (void *)0, 0);
    uint32_t i, prio = thread_current()->priority;
    long rc;

    TEST_ASSERT(tid >= 0, "a thread that writes the key");
    for (i = 0; tid >= 0 && i < 1000000u && !__atomic_load_n(&s_rs_inside, __ATOMIC_ACQUIRE); i++)
        thread_yield();
    __atomic_store_n(&s_rs_leave, 1u, __ATOMIC_RELEASE);
    /* Above the other thread: it runs only while this one does not want to. */
    thread_set_priority(task_current()->pid, thread_current()->id, prio + 1u);
    rc = RegUnregisterNotify(id);
    thread_set_priority(task_current()->pid, thread_current()->id, prio);
    if (tid >= 0) {
        TEST_ASSERT_EQ(s_rs_inside, 1u, "it is in the callback");
        TEST_ASSERT_EQ(__atomic_load_n(&s_rs_left, __ATOMIC_ACQUIRE), 1u, "the callback has ended when it is off");
        TEST_ASSERT_EQ(rc, ERROR_SUCCESS, "and it was taken off");
        (void)thread_join((uint32_t)tid);
    }
    (void)RegDeleteTree(HKEY_LOCAL_MACHINE, RS_BASE);
}

static void rs_heard(const char *path, uint32_t change, const char *value, void *ctx)
{
    (void)path; (void)change; (void)value;
    (*(uint32_t *)ctx)++;
}

static void rs_write_key(void *key)
{
    (void)RegSetDword((HKEY)key, "V", 1);
}

/* A thread ended inside a callback never comes back from it: the call is over, for the
 * wait and for the depth of whoever uses the thread's slot next. */
static void test_registry_thread_ends_in_callback(void)
{
    uint64_t id = rs_watch_slowly(rs_yielding_callback);
    uint32_t i, heard = 0;
    HKEY k = (HKEY)0;
    int tid;

    (void)RegOpenKeyEx(HKEY_LOCAL_MACHINE, RS_BASE "\\Watched", 0, KEY_ALL_ACCESS, &k);
    tid = kthread_create(rs_write_key, k, 0);
    TEST_ASSERT(k && tid >= 0, "a thread that writes the key");
    for (i = 0; tid >= 0 && i < 1000000u && !__atomic_load_n(&s_rs_inside, __ATOMIC_ACQUIRE); i++)
        thread_yield();
    TEST_ASSERT_EQ(s_rs_inside, 1u, "it is in the callback");
    if (tid >= 0) {
        TEST_ASSERT_EQ(ssdt_dispatch(SSDT_NtTerminateThread, (uint64_t)(uint32_t)tid, 0, 0, 0, 0, 0), STATUS_SUCCESS,
                       "and is ended there");
        (void)thread_join((uint32_t)tid);
    }
    TEST_ASSERT_EQ(RegUnregisterNotify(id), ERROR_SUCCESS, "the watcher comes off without waiting for it");
    TEST_ASSERT_EQ(s_rs_left, 0u, "and it never left the callback");
    id = reg_notify_register(k, REG_NOTIFY_CHANGE_LAST_SET, 0, rs_heard, &heard, 0);
    tid = kthread_create(rs_write_key, k, 0);
    if (tid >= 0)
        (void)thread_join((uint32_t)tid);
    TEST_ASSERT_EQ(heard, 1u, "and the next thread's write is told of");
    (void)RegUnregisterNotify(id);
    (void)RegCloseKey(k);
    (void)RegDeleteTree(HKEY_LOCAL_MACHINE, RS_BASE);
}

/* A task that ends takes its threads' calls with it, and nobody else's. Task slots are
 * not used twice, so a call is recorded for each of a made-up task's threads. */
static void test_registry_task_ends_in_callback(void)
{
    static struct task gone;
    static struct thread other;

    __builtin_memset(&gone, 0, sizeof(gone));
    gone.num_threads = 2;
    registry_test_run_add(0, &gone.threads[0]);
    registry_test_run_add(1, &other);
    registry_test_run_add(2, &gone.threads[1]);
    sched_task_retire_all(&gone);
    TEST_ASSERT_EQ(registry_test_run_take(0), 0, "the first thread's call is over");
    TEST_ASSERT_EQ(registry_test_run_take(2), 0, "the second one's too");
    TEST_ASSERT_EQ(registry_test_run_take(1), 1, "another task's is not");
}

static void rs_hold_lock(void)
{
    uint64_t flags = registry_test_lock();

    __atomic_store_n(&s_rs_inside, 1u, __ATOMIC_RELEASE);
    (void)rs_wait(&s_rs_leave, 1u);
    registry_test_unlock(flags);
}

/* The stop screen gives up on a lock another CPU never lets go, and has interrupts as
 * they were. */
static void test_registry_smp_stop_gives_up(void)
{
    const uint64_t params[4] = { 0, 0, 0, 0 };
    int on;

    s_rs_inside = s_rs_leave = 0;
    if (!test_other_cpu_start(rs_hold_lock))
        return;
    if (rs_wait(&s_rs_inside, 1u)) {
        registry_record_stop(0xFFFFu, params, 1u);
        on = irqs_enabled();
        TEST_ASSERT(on, "interrupts are on again when the lock was not to be had");
        if (!on)
            local_irq_restore(1ULL << 9);
    }
    __atomic_store_n(&s_rs_leave, 1u, __ATOMIC_RELEASE);
    (void)test_other_cpu_finish();
}

static uint64_t s_rs_outer, s_rs_inner;     /* watchers: of the key, and of the one its callback writes */
static long     s_rs_off[2];                /* what the inner callback was told of each */

static void rs_outer_callback(const char *path, uint32_t change, const char *value, void *ctx)
{
    (void)path; (void)change; (void)value;
    (void)RegSetDword((HKEY)ctx, "V", 1);
}

static void rs_inner_callback(const char *path, uint32_t change, const char *value, void *ctx)
{
    (void)path; (void)change; (void)value; (void)ctx;
    s_rs_off[0] = RegUnregisterNotify(s_rs_outer);
    s_rs_off[1] = RegUnregisterNotify(s_rs_inner);
}

/* A callback that takes itself off is told that the call still runs. What it changed is
 * told once it has returned, so a watcher told of that finds it ended. */
static void test_registry_unregister_from_inside(void)
{
    HKEY out = (HKEY)0, in = (HKEY)0;

    (void)RegCreateKeyEx(HKEY_LOCAL_MACHINE, RS_BASE "\\Out", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &out, NULL);
    (void)RegCreateKeyEx(HKEY_LOCAL_MACHINE, RS_BASE "\\In", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &in, NULL);
    s_rs_outer = reg_notify_register(out, REG_NOTIFY_CHANGE_LAST_SET, 0, rs_outer_callback, in, 0);
    s_rs_inner = reg_notify_register(in, REG_NOTIFY_CHANGE_LAST_SET, 0, rs_inner_callback, (void *)0, 0);
    s_rs_off[0] = s_rs_off[1] = ERROR_SUCCESS;
    TEST_ASSERT(s_rs_outer != 0 && s_rs_inner != 0, "two keys are watched");
    (void)RegSetDword(out, "V", 1);
    TEST_ASSERT_EQ(s_rs_off[0], ERROR_SUCCESS, "the one that made the change has ended");
    TEST_ASSERT_EQ(s_rs_off[1], ERROR_IO_PENDING, "the one that asks still runs");
    TEST_ASSERT(RegUnregisterNotify(s_rs_outer) == ERROR_FILE_NOT_FOUND &&
                    RegUnregisterNotify(s_rs_inner) == ERROR_FILE_NOT_FOUND,
                "both are off and have ended");
    (void)RegCloseKey(out);
    (void)RegCloseKey(in);
    (void)RegDeleteTree(HKEY_LOCAL_MACHINE, RS_BASE);
}

/* ---- Callbacks that change what is watched ---- */

static uint32_t s_rs_fires[2];          /* by side: calls of the one that writes again */
static uint32_t s_rs_quiet;             /* calls of the others */
static uint32_t s_rs_first;             /* each side is in its first callback */
static uint32_t s_rs_side0_cpu;

static void rs_again(const char *path, uint32_t change, const char *value, void *ctx)
{
    uint32_t side = smp_this_cpu()->cpu_id != s_rs_side0_cpu;

    (void)path; (void)change; (void)value;
    if (__atomic_fetch_add(&s_rs_fires[side], 1u, __ATOMIC_SEQ_CST) == 0) {
        __atomic_fetch_add(&s_rs_first, 1u, __ATOMIC_SEQ_CST);
        (void)rs_wait(&s_rs_first, 2u); /* both are in a callback from here */
    }
    if (s_rs_fires[side] < 32u)         /* a lost bound must not take the stack */
        (void)RegSetDword((HKEY)ctx, "V", s_rs_fires[side]);
}

static void rs_count(const char *path, uint32_t change, const char *value, void *ctx)
{
    (void)path; (void)change; (void)value; (void)ctx;
    __atomic_fetch_add(&s_rs_quiet, 1u, __ATOMIC_SEQ_CST);
}

/* A callback that writes the key it watches is called in four rounds, and no more, with
 * every watcher in use; another CPU's callbacks do not count. */
static void test_registry_smp_callback_rounds(void)
{
    uint64_t ids[REG_WATCHER_POOL_SIZE];
    uint32_t n = 0, i;
    HKEY k = (HKEY)0;

    if (RegCreateKeyEx(HKEY_LOCAL_MACHINE, RS_BASE "\\Watched", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, NULL) !=
        ERROR_SUCCESS) {
        TEST_ASSERT(0, "a key to watch");
        return;
    }
    s_rs_side0_cpu = smp_this_cpu()->cpu_id;
    s_rs_fires[0] = s_rs_fires[1] = s_rs_quiet = s_rs_first = 0;
    ids[n++] = reg_notify_register(k, REG_NOTIFY_CHANGE_LAST_SET, 0, rs_again, k, 0);
    while (n < REG_WATCHER_POOL_SIZE) {
        ids[n] = reg_notify_register(k, REG_NOTIFY_CHANGE_LAST_SET, 0, rs_count, (void *)0, 0);
        if (ids[n] == 0)
            break;
        n++;
    }
    TEST_ASSERT(n == REG_WATCHER_POOL_SIZE && ids[0] != 0, "every watcher there can be is in use");
    TEST_ASSERT_EQ(reg_notify_register(k, REG_NOTIFY_CHANGE_LAST_SET, 0, rs_count, (void *)0, 0), 0u,
                   "and one more is refused");
    if (test_other_cpu_start(rs_write_watched)) {
        rs_write_watched();
        (void)test_other_cpu_finish();
        TEST_ASSERT(s_rs_fires[0] == 4u && s_rs_fires[1] == 4u, "four rounds on each CPU");
        TEST_ASSERT_EQ(s_rs_quiet, 8u * (REG_WATCHER_POOL_SIZE - 1u), "and every other hears of each of the eight");
    }
    if (!s_rs_lost) {
        for (i = 0; i < n; i++)
            (void)RegUnregisterNotify(ids[i]);
        (void)RegCloseKey(k);
        (void)RegDeleteTree(HKEY_LOCAL_MACHINE, RS_BASE);
    }
}

static HKEY     s_rs_fan_key;
static uint32_t s_rs_fan_calls, s_rs_fan_in, s_rs_fan_nested;

static void rs_fan(const char *path, uint32_t change, const char *value, void *ctx)
{
    (void)path; (void)change; (void)value; (void)ctx;
    s_rs_fan_nested += s_rs_fan_in++;
    if (++s_rs_fan_calls < 1024u)       /* a lost bound must end */
        (void)RegSetDword(s_rs_fan_key, "V", s_rs_fan_calls);
    s_rs_fan_in--;
}

/* Every watcher there can be writes what all of them watch: each hears of it once a
 * round, not once for every call of another, and never inside one. */
static void test_registry_callback_fan_out(void)
{
    uint64_t ids[REG_WATCHER_POOL_SIZE];
    uint32_t n = 0;

    s_rs_fan_key = (HKEY)0;
    s_rs_fan_calls = s_rs_fan_in = s_rs_fan_nested = 0;
    (void)RegCreateKeyEx(HKEY_LOCAL_MACHINE, RS_BASE "\\Fan", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &s_rs_fan_key,
                         NULL);
    while (n < REG_WATCHER_POOL_SIZE) {
        ids[n] = reg_notify_register(s_rs_fan_key, REG_NOTIFY_CHANGE_LAST_SET, 0, rs_fan, (void *)0, 0);
        if (ids[n] == 0)
            break;
        n++;
    }
    TEST_ASSERT_EQ(n, (uint32_t)REG_WATCHER_POOL_SIZE, "every watcher there can be is in use");
    (void)RegSetDword(s_rs_fan_key, "V", 0);
    TEST_ASSERT_EQ(s_rs_fan_calls, 4u * n, "four rounds of one call each");
    TEST_ASSERT_EQ(s_rs_fan_nested, 0u, "none inside another");
    while (n > 0)
        (void)RegUnregisterNotify(ids[--n]);
    (void)RegCloseKey(s_rs_fan_key);
    (void)RegDeleteTree(HKEY_LOCAL_MACHINE, RS_BASE);
}

static uint32_t s_rs_named, s_rs_unnamed;

static void rs_names(const char *path, uint32_t change, const char *value, void *ctx)
{
    (void)path; (void)change; (void)ctx;
    if (value)
        s_rs_named++;
    else
        s_rs_unnamed++;
}

static void rs_write_other(const char *path, uint32_t change, const char *value, void *ctx)
{
    (void)path; (void)change;
    if (value)
        (void)RegSetDword((HKEY)ctx, "Other", 1);
}

/* A watcher whose turn comes after another one changed the key hears of both changes
 * in one call, which names neither value. Another key's change is not its business. */
static void test_registry_callback_joins_changes(void)
{
    uint64_t ids[3];
    uint32_t heard = 0;
    HKEY other = (HKEY)0;

    s_rs_fan_key = (HKEY)0;
    s_rs_named = s_rs_unnamed = 0;
    (void)RegCreateKeyEx(HKEY_LOCAL_MACHINE, RS_BASE "\\Join", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &s_rs_fan_key,
                         NULL);
    ids[0] = reg_notify_register(s_rs_fan_key, REG_NOTIFY_CHANGE_LAST_SET, 0, rs_names, (void *)0, 0);
    (void)RegSetDword(s_rs_fan_key, "V", 0);
    TEST_ASSERT(s_rs_named == 1u && s_rs_unnamed == 0, "one value's change names it");
    ids[1] = reg_notify_register(s_rs_fan_key, REG_NOTIFY_CHANGE_LAST_SET, 0, rs_write_other, s_rs_fan_key, 0);
    (void)RegSetDword(s_rs_fan_key, "V", 1);
    TEST_ASSERT(s_rs_named == 1u && s_rs_unnamed == 1u, "two are told at once, without a name");
    (void)RegUnregisterNotify(ids[1]);

    (void)RegCreateKeyEx(HKEY_LOCAL_MACHINE, RS_BASE "\\Apart", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &other, NULL);
    ids[1] = reg_notify_register(s_rs_fan_key, REG_NOTIFY_CHANGE_LAST_SET, 0, rs_write_other, other, 0);
    ids[2] = reg_notify_register(other, REG_NOTIFY_CHANGE_LAST_SET, 0, rs_heard, &heard, 0);
    (void)RegSetDword(s_rs_fan_key, "V", 2);
    TEST_ASSERT(s_rs_named == 2u && s_rs_unnamed == 1u, "a change of another key leaves the name");
    TEST_ASSERT_EQ(heard, 1u, "and that key's watcher hears of it");
    for (uint32_t i = 0; i < 3u; i++)
        (void)RegUnregisterNotify(ids[i]);
    (void)RegCloseKey(other);
    (void)RegCloseKey(s_rs_fan_key);
    (void)RegDeleteTree(HKEY_LOCAL_MACHINE, RS_BASE);
}

static uint64_t s_rs_swap_ids[2];
static uint32_t s_rs_swap_calls, s_rs_swap_heard;

static void rs_swap(const char *path, uint32_t change, const char *value, void *ctx)
{
    (void)path; (void)change; (void)value; (void)ctx;
    if (++s_rs_swap_calls > 1u)
        return;
    (void)RegSetDword(s_rs_fan_key, "V", 1);
    (void)RegUnregisterNotify(s_rs_swap_ids[1]);
    s_rs_swap_ids[1] = reg_notify_register(s_rs_fan_key, REG_NOTIFY_CHANGE_LAST_SET, 0, rs_heard, &s_rs_swap_heard,
                                           0);
}

/* A watcher taken off between a change and its round is not told, nor is the new one
 * that has its place. */
static void test_registry_callback_swaps_watcher(void)
{
    uint32_t gone = 0;

    s_rs_fan_key = (HKEY)0;
    s_rs_swap_calls = s_rs_swap_heard = 0;
    (void)RegCreateKeyEx(HKEY_LOCAL_MACHINE, RS_BASE "\\Swap", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &s_rs_fan_key,
                         NULL);
    s_rs_swap_ids[1] = reg_notify_register(s_rs_fan_key, REG_NOTIFY_CHANGE_LAST_SET, 0, rs_heard, &gone, 0);
    s_rs_swap_ids[0] = reg_notify_register(s_rs_fan_key, REG_NOTIFY_CHANGE_LAST_SET, 0, rs_swap, (void *)0, 0);
    (void)RegSetDword(s_rs_fan_key, "V", 0);
    TEST_ASSERT_EQ(s_rs_swap_calls, 2u, "the writer is told of its own change");
    TEST_ASSERT(gone == 0 && s_rs_swap_heard == 0, "neither the old nor the new one hears of it");
    (void)RegSetDword(s_rs_fan_key, "V", 2);
    TEST_ASSERT_EQ(s_rs_swap_heard, 1u, "the new one hears of the next");
    (void)RegUnregisterNotify(s_rs_swap_ids[0]);
    (void)RegUnregisterNotify(s_rs_swap_ids[1]);
    (void)RegCloseKey(s_rs_fan_key);
    (void)RegDeleteTree(HKEY_LOCAL_MACHINE, RS_BASE);
}

static struct task s_rs_user;

/* Both have a Path: one that is taken out and put back takes a new slot each time. */
static void rs_register_pairs(void)
{
    uint32_t n = 0;

    while (test_other_cpu_wanted())
        if (n++ & 1u)
            (void)app_paths_register(&s_rs_user, HKEY_CURRENT_USER, "pair.exe", "C:\\New\\pair.exe", "C:\\New");
        else
            (void)app_paths_register(&s_rs_user, HKEY_CURRENT_USER, "pair.exe", "C:\\Old\\pair.exe", "C:\\Old");
}

/* One CPU registers a program here and there in turn; another looks it up. */
static void test_registry_smp_app_paths(void)
{
    static ACCESS_TOKEN token;
    char path[32], more[32];
    uint32_t i, old = 0, new = 0, mixed = 0, absent = 0;

    __builtin_memset(&token, 0, sizeof(token));
    token.IntegrityLevelSid = (SID *)SeILMedium;
    s_rs_user.token = &token;
    (void)app_paths_register(&s_rs_user, HKEY_CURRENT_USER, "pair.exe", "C:\\Old\\pair.exe", "C:\\Old");
    if (test_other_cpu_start(rs_register_pairs)) {
        for (i = 0; i < 200000u && (i < 20000u || !old || !new); i++) {
            if (app_paths_lookup(&s_rs_user, "pair", path, sizeof(path), NULL, more, sizeof(more), NULL) !=
                ERROR_SUCCESS)
                absent++;
            else if (strcmp(path, "C:\\Old\\pair.exe") == 0 && strcmp(more, "C:\\Old") == 0)
                old++;
            else if (strcmp(path, "C:\\New\\pair.exe") == 0 && strcmp(more, "C:\\New") == 0)
                new++;
            else
                mixed++;
        }
        if (!test_other_cpu_finish())
            return;                     /* it may still register with the token */
        TEST_ASSERT_EQ(mixed, 0u, "each is found as it was registered");
        TEST_ASSERT_EQ(absent, 0u, "and at any time");
        TEST_ASSERT(old && new, "both were seen");
    }
    s_rs_user.token = NULL;
    (void)RegDeleteTree(HKEY_CURRENT_USER, APP_PATHS_BASE "\\pair.exe");
}

void test_register_registry_smp(void)
{
    test_suite_register_cat("Registry: a program registered while it is looked up", test_registry_smp_app_paths,
                            TEST_CAT_ABI);
    test_suite_register_cat("Registry: two CPUs make, list and delete", test_registry_smp_churn, TEST_CAT_ABI);
    test_suite_register_cat("Registry: a task that ends inside callbacks", test_registry_task_ends_in_callback,
                            TEST_CAT_ABI);
    test_suite_register_cat("Registry: two CPUs want one key", test_registry_smp_races, TEST_CAT_ABI);
    test_suite_register_cat("Registry: a watcher taken off while it is called", test_registry_smp_unregister_waits,
                            TEST_CAT_ABI);
    test_suite_register_cat("Registry: a watcher taken off while another thread is in it",
                            test_registry_unregister_waits_for_thread, TEST_CAT_ABI);
    test_suite_register_cat("Registry: a thread that ends inside a callback",
                            test_registry_thread_ends_in_callback, TEST_CAT_ABI);
    test_suite_register_cat("Registry: the stop record and a lock another CPU holds",
                            test_registry_smp_stop_gives_up, TEST_CAT_ABI);
    test_suite_register_cat("Registry: a watcher taken off from inside its callback",
                            test_registry_unregister_from_inside, TEST_CAT_ABI);
    test_suite_register_cat("Registry: callbacks that write, on two CPUs", test_registry_smp_callback_rounds,
                            TEST_CAT_ABI);
    test_suite_register_cat("Registry: every watcher writes what all watch", test_registry_callback_fan_out,
                            TEST_CAT_ABI);
    test_suite_register_cat("Registry: two changes told in one call", test_registry_callback_joins_changes,
                            TEST_CAT_ABI);
    test_suite_register_cat("Registry: a watcher replaced before its round", test_registry_callback_swaps_watcher,
                            TEST_CAT_ABI);
}

#endif /* KERNEL_TESTS */
