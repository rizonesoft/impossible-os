<!-- docs: covers=todo/02-kernel-core/TODO-14-registry-completion.md sources=src/kernel/registry.c,src/kernel/registry_hive_parse.c,src/kernel/registry_hive_files.c,include/registry.h,include/registry_hive_files.h,src/kernel/nt/nt_registry.c,src/kernel/test/test_registry.c,src/kernel/test/test_registry_smp.c reviewed=2026-12-22T00:18 order=14 -->
# Registry

## What is it?

The Registry is Impossible OS's hierarchical, typed key/value configuration store, the kernel-resident equivalent of Windows' `HKEY_LOCAL_MACHINE` tree. It gives every subsystem, from boot device discovery to NLS locale policy, one place to persist settings as `reg_key_t` nodes carrying `reg_value_t` entries (`REG_SZ`, `REG_DWORD`, `REG_BINARY`, and the rest of the standard type set), backed by an on-disk hive format with a write-ahead journal. The core engine (`src/kernel/registry.c`) implements the full Win32 `RegXxx` surface, access-right enforcement, a change-notification engine, and 20 NT syscalls; what remains open is mostly user-mode exposure (advapi32, `regedit`) and a set of exclusive features (transactions, snapshots, schema validation) that go beyond what either Windows or Linux ships.

## How does it work?

Every key lives in a static pool (`reg_key_t` / `reg_value_t`), addressed by an FNV-1a hash and a parent/child linked structure; a 32-entry LRU cache (`reg_kcb_cache`, [`registry.c`](../../src/kernel/registry.c)) shortcuts repeated `(parent, name)` resolutions. All five root keys (`HKLM`, `HKCU`, `HKCR`, `HKU`, `HKCC`) exist, and the internal path walker (`reg_walk_path()`) follows `REG_LINK` keys transparently. Every public entry point (`RegOpenKeyEx`, `RegCreateKeyEx`, `RegSetValueEx`, and so on) funnels through `reg_check_access()`, which checks the caller's granted access mask against the key's `KEY_*` rights; the underlying `SeAccessCheck` DACL walk is not implemented yet (see below), so `reg_check_access()` currently enforces only the mask recorded on the open handle, not the security descriptor.

On disk, a hive is a flat file with two journals and a backup beside it (below). [`registry.c`](../../src/kernel/registry.c) builds the tree from a hive's bytes and the bytes from the tree, [`registry_hive_files.c`](../../src/kernel/registry_hive_files.c) keeps the files, and [`registry_hive_parse.c`](../../src/kernel/registry_hive_parse.c) is the one reader of their records: it validates the whole payload before a load walks it again to build the tree, and the host fuzzer runs it. The header's checksum covers one of the payload (format 2; a format 1 file, which has none, counts as damaged), so damage after a finished save is seen. A save reads the tree in one hold of the registry lock and refuses one a load would not take: over 1 MiB, or nested past 12 keys. One save of a hive runs at a time (each hive has its own lock). `RegCopyTree()` and `RegRenameKey()` provide recursive subtree copy and in-place rename (not copy-plus-delete). A change-notification engine (`reg_watcher_pool`, 64 static slots) lets kernel-internal callers register on `REG_NOTIFY_CHANGE_NAME`/`ATTRIBUTES`/`LAST_SET`/`SECURITY`; a change notes the watchers of its key and, for a subtree watcher, of every key above, and calls them once the lock is free. A key that is deleted or unloaded takes its watchers with it. The Win32-facing `RegNotifyChangeKeyValue` (event-based, asynchronous) is not wired to this engine yet.

The NT syscall surface in `src/kernel/nt/nt_registry.c` wires 20 handlers to the SSDT: `NtCreateKey`, `NtOpenKey(Ex)`, `NtDeleteKey`, `NtSetValueKey`, `NtQueryValueKey`, `NtDeleteValueKey`, `NtEnumerateKey`, `NtEnumerateValueKey`, `NtQueryKey`, `NtFlushKey`, `NtNotifyChangeKey`, `NtRenameKey`, `NtSaveKey(Ex)`, `NtRestoreKey`, `NtLoadKey(Ex)`, `NtUnloadKey(Ex)`. `NtNotifyChangeKey` is a real syscall slot but its handler unconditionally returns `STATUS_NOT_IMPLEMENTED`; it is waiting on the same event-based wiring as the Win32 entry point. `HKEY` values returned to user mode are still raw pointers into a 128-entry handle pool rather than Object Manager handles, so `NtClose` cannot release them today.

```mermaid
flowchart LR
    Win32["RegXxx (Win32)"] --> Core["registry.c<br/>reg_check_access, tree, KCB cache"]
    NT["NtCreateKey / NtSetValueKey / ..."] --> Core
    Core --> Hive["hive_save / hive_load<br/>two journals, a backup"]
    Core --> Notify["reg_note, reg_leave_tell<br/>64-slot watcher pool"]
```

## What are its interfaces?

| Interface | Purpose |
| --- | --- |
| `RegOpenKeyEx()`, `RegCreateKeyEx()`, `RegCloseKey()`, `RegDeleteKey()`, `RegDeleteTree()` | Core key lifecycle ([`registry.h`](../../include/registry.h)) |
| `RegSetValueEx()`, `RegQueryValueEx()`, `RegGetValue()`, `RegDeleteValue()`, `RegEnumValue()` | Value read/write |
| `reg_put_values()`, `reg_get_values()`, `reg_snapshot_values()` | Values that belong together, in one step (inside the kernel) |
| `RegEnumKeyEx()`, `RegQueryInfoKey()` | Enumeration and metadata (FILETIME `LastWriteTime`) |
| `RegCopyTree()`, `RegRenameKey()` | Recursive subtree copy and in-place rename |
| `RegFlushKey()` | Immediate single-hive save |
| `registry_load_hives()`, `registry_start_saver()`, `registry_end_saving()` | Loading at boot, the thread that saves, and the last save before the volumes close |
| `reg_default_dword()`, `reg_default_string()` | Set a value only where there is none |
| `reg_notify_register()`, `RegUnregisterNotify()` | Kernel-internal change-notification callbacks |
| `reg_check_access()` | The per-operation `KEY_*` access-mask chokepoint |
| `NtCreateKey`, `NtOpenKey`, `NtSetValueKey`, `NtQueryValueKey`, `NtEnumerateKey`, `NtQueryKey`, `NtFlushKey` | NT syscalls wired to the SSDT ([`nt_registry.c`](../../src/kernel/nt/nt_registry.c)) |
| `NtSaveKey`, `NtRestoreKey`, `NtLoadKey`, `NtUnloadKey`, `NtRenameKey` | Hive-level NT syscalls |
| `NtNotifyChangeKey` | Wired SSDT slot, returns `STATUS_NOT_IMPLEMENTED` |

## How do I use it?

The registry starts on every boot, with no setting to disable it. `SMOKE_BOOT_NUMBER=N bash scripts/test-smoke.sh` fails unless the machine has kept its settings through N starts; the boot matrix runs it over a shutdown and a power cut.

```bash
bash scripts/test.sh SUITE=abi        # or: make test-abi
```

Kernel code reads and writes through the `RegXxx` functions directly (`RegGetDword`, `RegSetString`, `RegReadKeyValue` are one-shot convenience wrappers); user-mode code goes through the NT syscalls once a process has a valid `HKEY`. `%VAR%` expansion for boot-path values uses `reg_lookup_env_var()`/`reg_expand_sz()`. The suite in [`test_registry.c`](../../src/kernel/test/test_registry.c) covers access rights, `RegCopyTree`/`RegRenameKey`, volatile keys, the KCB cache, and the notification engine; [`test_registry_smp.c`](../../src/kernel/test/test_registry_smp.c) runs the same calls from two CPUs at once.

## When are settings saved?

Three hives are kept in `C:\Impossible\System\Config\Registry`: `SYSTEM`, `SOFTWARE` and `DEFAULT`. A boot loads them first and then adds each default that has no value of its name, so a changed setting stays changed. From then on a kernel thread looks every 5 seconds and saves each hive that changed; a hive whose save fails is tried again later, twice as long each time, up to 5 minutes, and the others do not wait for it. Power off and restart close the registry to changes (they get `ERROR_SHUTDOWN_IN_PROGRESS`), then save what is left, after any save still running and with up to three tries while the disk fails: every change that was accepted is saved if the disk works by then. So a power cut costs at most the last few seconds of changes, and no thread that draws the desktop waits for the disk.

| What | Kept across a restart? |
|---|---|
| Settings and defaults | Yes |
| What this boot found: `HKLM\HARDWARE`, `SYSTEM\Boot\Device`, `Decision`, `Firmware` and `Trust`, the entropy diagnostics, `SYSTEM\SecureBoot`, the firmware advice | No: volatile keys, made anew each boot |
| A heap limit on the boot command line | No: it holds for that boot, and `SYSTEM\Memory\HeapMaxMiB` stays as it was set |
| Anything, in a boot that runs the kernel tests (`test=1` or `debug=1` in an image built with them) | No: the hives are neither loaded nor saved |
| Anything, in a boot with no `C:` | No: the log says so, and `RegFlushKey()` returns `ERROR_NOT_READY` |

A saved hive nests at most 12 keys below its root, so a deeper key is refused with `ERROR_INVALID_PARAMETER`; a volatile one may be deeper. Each of the three hives may take 512 keys and 1,024 values, and 32 keys and 128 values more for the defaults a start adds. What no hive saves has 320 keys and 1,536 values of its own. So a hive this system saved always fits at the next start, whichever copy of the others is loaded and however much the machine reports. A slot is used once in a boot, so many deletes and new values use them up too: a setting that finds none left gets `ERROR_OUTOFMEMORY`. So does a new name for a saved key in a hive that is full, since the next start may make the old name again.

A key cannot be renamed to the name of one of the volatile keys above, or of a key one of them is in (`ERROR_ACCESS_DENIED`): the next start would leave its contents out. `RegLoadKey()` takes everything in the file it is given, volatile keys included. A file in which a key holds two subkeys or two values of one name, in any case, is refused as damaged (`ERROR_BADDB`), because a load would make one of the two. A copy of a hive with more keys or values than the registry has room for is passed over, and nothing is saved over it.

Each boot adds one to `BootId`, under `Session Manager\Memory Management\PrefetchParameters` as on Windows, and logs it.

## What happens when a save is cut short, or a file goes bad?

Each hive is three files, and a fourth while a save needs it. After a cut and the loss of any one of them the last finished save, or the one being made, can still be loaded.

| File | What it holds |
|---|---|
| `SYSTEM.hive` | The hive |
| `SYSTEM.hive.log1`, `SYSTEM.hive.log2` | The last two saves, in turn: each one all of the hive |
| `SYSTEM.hive.new` | Only while a save writes over files not proved to be spare, or after one that was cut: all of the hive that save was making |
| `SYSTEM.hive.bak` | Only from an earlier build: the hive as it was one save earlier. No save writes it now |
| `SYSTEM.hive.unread` | Only after a failed read: which files it was, for the next start |

A save writes all of the hive to a journal, and puts it on the device. Only then does it write the pages of the hive that changed, with the hive's header last, once the device holds the rest: a hive whose header proves itself has every page that header was written with. Then it marks its journal as done with.

It does that at once in three cases: the hive and a journal are both proved to hold the last state, page for page, and no other journal, backup or `SYSTEM.hive.new` has a higher save number, so whatever is written over, one of them still has it; the last state came from `SYSTEM.hive.new`, which this save leaves alone until it is done; or there is no file of the hive at all. In every other case (a hive that is damaged, a journal missing, a save that was cut, files an earlier build left) the save first writes all of the new state to a file of its own, `SYSTEM.hive.new`. It writes it under the name `SYSTEM.hive.new.part`, reads it back, and only then renames it, so a file with that name was whole when it got it. No other file of the hive has been touched by then. So a read that goes wrong once, and makes a good file look damaged, cannot cost the last state. The file is deleted once the hive and a journal hold the save; when a crash leaves it, the next start loads from it. A save that starts from it first reads every newer journal a second time, and the hive and its backup too when such a journal holds only some of the pages: if what it holds is not what the first look at it said, the save is refused and no file is touched. Every read of a hive's file is itself made until two in a row agree, at most four times, so a read that goes wrong once is only read again.

A save never writes the journal the loaded state came from, nor the one proved to hold what the hive does; else it takes the older. A save with nothing new is skipped only while a journal holds the whole hive page for page: a hive put back from another system with the same save number is saved again in full. A sector of a journal that lies past the hive's end may fail to read without cost. A save of what the disk has already writes nothing, but the mark of a journal whose save was cut before it had one: a read of a hive file does not note the time it was read. A save that is refused has written nothing either, not even a journal's mark: every read it needs, and the read back of a `.new` file, come first. A file that was there at the first read and gone at the second is one that cannot be read, never one that was not there. A save that writes tries to delete a backup an earlier build left, unless it cannot be read or is of a newer format; when another program has it open, the next save that writes tries again.

Every file is read twice, one read after the other, and nothing is decided from bytes the two did not give alike. So one read that goes wrong, in a byte or as a whole older sector, neither hides a state nor lets a save write over one: the file is read again, at most four times in all, until two reads in a row agree. A file that keeps reading differently counts as one that cannot be read (below). The note of files that could not be read is held to the same rule. A file counts as missing only when its whole folder was read without it, and the file system does not take a folder's bytes from one unproved read either: FAT32 uses a folder's sectors only when two reads in a row agree, and IXFS holds each folder block to its checksum. And the mark in a journal is written with its whole page, so nothing of the journal is read back to write it.

A start takes the newest state that proves whole by its checksums. It writes to neither the hive nor what a journal holds; the one thing it may write is the mark that a journal is done with (below):

1. the hive a cut save left in `SYSTEM.hive.new`, when no journal says that save, or a later one, was finished and neither journal holds a newer whole state; else the hive with the newest journal when that save had not reached it; else the hive;
2. when the hive is damaged, the state with the highest save number: a journal, `SYSTEM.hive.new`, or a backup an earlier build left. While that backup cannot be read, or is of a newer format, the state is held, because the backup may be newer.

A hive file that you put back by hand loads as it is. Once a save is finished, its journal is marked as done with, and a journal that is marked is never laid over a whole hive. When a crash left one unmarked, the start that loads the hive marks it; if it cannot, the log says so and the hive is saved again. One case needs your help: when the power went during a save and you put the hive of just before that save back from another system, before Impossible OS has started again, delete `SYSTEM.hive.log1`, `SYSTEM.hive.log2` and, when it is there, `SYSTEM.hive.new` with it. These files are then exactly what the cut save left, so the start would finish that save.

**A file that cannot be read** (the disk reports an error in a part that is in use) is not the same as a damaged one, since it may be fine tomorrow. At the first start the hive is loaded from the others and held: changes work but are not saved. If the same file cannot be read at the next start either, it is renamed to `SYSTEM.hive.kept1` (then `kept2`, up to 9) and the hive is saved again. Nothing writes to a kept file any more. It is there for you to look at; the others have every save that was finished without it. A read that fails for want of memory, or while a program has the file open (every place for an open taken, or one that lets nobody read it), does not count, and is never set aside. A backup that cannot be read holds the hive while it cannot, because it may have a higher number than any save would. A file of a newer format, or one too large for this system, is never set aside: the hive stays held.

`HKLM\HARDWARE\RegistryRecovery` has a value for each hive this touched at the last start: 1, its settings are older than a save that finished, or a file was set aside; 2, held, so changes are not saved. A journal that finishes a save the hive had not reached is not older.

## How is it shared between CPUs?

One spinlock, `reg_lock` in [`registry.c`](../../src/kernel/registry.c), guards the key tree, the values, the handles, the path cache, the watchers and the marks that say a hive needs saving. What one call changes, it changes while it holds the lock once, so a rename, a tree copy, a delete or a hive load is seen whole or not at all. A look before the change, the calls to watchers and a last look at the key after them take it again. It is taken with interrupts off, because an interrupt may read a setting. Only a thread changes the registry, since a change calls watchers: a disk's hot-plug interrupt leaves its write to the system worker thread. A CPU that runs no threads yet may change it in a deferred call. Nothing waits while it is held: files are read and written, log lines printed and callbacks run before or after.

| Order | Lock | Held for |
|---|---|---|
| 1 | A hive's save lock | One save of that hive, its file writes included |
| 2 | `reg_lock` | One registry call, or copying a hive into memory for a save |
| 3 | The heap's policy lock | Passing on a new heap limit |

Values that only make sense together are written and read together:

- `reg_put_values()` sets and takes out several values of one key, and makes the key when it is missing and a value is set. It looks first whether every name, size and slot is there, so it does all of it or nothing, and a watcher hears of it once for each kind of change.
- `reg_get_values()` gives several values of one key, each with its own result. A program's App Paths entry (its file and its `Path`) is registered and looked up with this pair.
- `reg_snapshot_values()` copies every value of several keys into one buffer. With too little room it tells the size. A task's first environment, and one made for no user, are put together from such a copy.

A lock of the file system, the Object Manager or the page allocator is never taken under `reg_lock`. A caller that holds one of those may use the registry, but a change also runs the callbacks of its watchers, so a callback must not need a lock its writer may hold.

A change tells its watchers once the lock is free:

- A watcher hears once of each kind of change (a name, a value) that one call made, with the path of the first key it concerned. One that asked for a coalescing window hears once in that time, whatever the kind. The path is empty when that key has gone since.
- A callback may use the registry. What callbacks change is told in rounds: a watcher whose turn in this round is still to come hears of it in that call, the others in the next round, without a value name. A round calls a watcher once for names and once for values at most. After four rounds further changes tell nobody. Callbacks never run inside each other, so watchers that write what they watch cost a round, not a call for every call; those of other threads and CPUs do not count.
- `RegUnregisterNotify()` waits for a callback that is still running elsewhere, so the caller may free its context afterwards. Where it cannot wait (inside a callback, or at raised IRQL) it returns `ERROR_IO_PENDING`: the watcher is off, and asking again from outside a callback waits for that last call. A callback that takes itself off gets this answer too. A callback has to return. When another thread ends its thread inside it, the call is over and what was still to tell is not told, and a hive load holds no memory by then.

What the disks have for the registry (drives that come and go, error counts) is written by the system worker thread, once a second and only what differs. What is said of one drive is written in one step. On a machine that had no memory for that thread at boot the thread is made later (a timer tries again after 1 second, then twice as long each time, at most 60 seconds), and the jobs that waited run then; the log says so.

A stop screen writes its record through `registry_record_stop()`, which gives up after a bounded wait when the CPU that holds the lock has stopped.

## What is not implemented yet?

- `SeAccessCheck` (the DACL walk itself) is not built, so `reg_check_access()` enforces only the handle's granted mask, not the key's security descriptor; see the [Security Reference Monitor](security-reference-monitor.md) ([SeAccessCheck Engine](../../todo/02-kernel-core/TODO-15-security-reference-monitor.md#5-seaccesscheck-engine)).
- `NtNotifyChangeKey` and the Win32 `RegNotifyChangeKeyValue` event path are unimplemented stubs; only the kernel-internal callback engine works today ([Change Notifications](../../todo/02-kernel-core/TODO-14-registry-completion.md#3-change-notifications)).
- `HKEY` values are raw pointers into a 128-entry pool, not Object Manager handles, so a long-running process leaking `HKEY`s cannot be closed via `NtClose` ([Nt/Zw Registry Syscalls](../../todo/02-kernel-core/TODO-14-registry-completion.md#4-ntzw-registry-syscalls)).
- `RegSaveKey`/`RegRestoreKey` and their NT equivalents have their privilege gates wired but return `ERROR_NOT_SUPPORTED`/no hive I/O body ([Advanced Key Operations](../../todo/02-kernel-core/TODO-14-registry-completion.md#2-advanced-key-operations)).
- `advapi32.dll` A/W export shims, the merged `HKCR` view, `.reg` import/export, and the `regedit` shell tool do not exist ([advapi32.dll Win32 Compatibility](../../todo/02-kernel-core/TODO-14-registry-completion.md#5-advapi32dll-win32-compatibility)).
- Registry virtualization (`VirtualStore` redirect for low-IL writes) is not built ([Registry Virtualization & .reg Import/Export](../../todo/02-kernel-core/TODO-14-registry-completion.md#6-registry-virtualization--reg-importexport)).
- Transactions, the pattern-search API, snapshot/diff, schema validation, dual-log WAJ failover, incremental delta flush, and hive compaction are all deferred, exclusive-feature work ([Transactions, Search API & Snapshot/Diff](../../todo/02-kernel-core/TODO-14-registry-completion.md#9-transactions-search-api--snapshotdiff), [Advanced Hive Features](../../todo/02-kernel-core/TODO-14-registry-completion.md#8-advanced-hive-features)).
- Value name/data limits are still 255 chars / 512 bytes, short of the 16383-char / 1 MiB Windows 11 limits, pending a heap-backed migration of five fixed stack buffers ([Registry Values of Any Windows Size](../../todo/02-kernel-core/TODO-14-registry-completion.md#19-registry-values-of-any-windows-size)).

## How does it compare with Windows 11 and Linux?

Windows 11's registry is the direct model: a hierarchical typed store, `.LOG1`/`.LOG2` crash-safe journaling, `RegNotifyChangeKeyValue`, and a full NT syscall surface with DACL enforcement. Linux has no in-kernel equivalent; GNOME's dconf is the closest analogue, a user-space binary database with no write-ahead journal and no typed access-rights model. Impossible OS already matches Windows on the core tree, hive persistence with two journals, `RegCopyTree`/`RegRenameKey`, volatile keys, and a 32-entry hot-key cache Windows' `CmpCache` pushlock also provides. It is behind Windows 11 on DACL enforcement, the full NT syscall surface (`NtNotifyChangeKey` is a stub) and advapi32 A/W exposure, all tracked above. Sections not yet started (transactions, snapshot/diff, schema-validated keys, incremental delta flush) are designed to exceed what either OS offers once built.

## See also

- [Registry System Completion roadmap](../../todo/02-kernel-core/TODO-14-registry-completion.md)
- [Security Reference Monitor](security-reference-monitor.md)
- [Object Manager](object-manager.md)
- [Atom, NLS and Locale Subsystem](atom-nls-locale.md)
