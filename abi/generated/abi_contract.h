/* ============================================================================
 * abi_contract.h -- Kernel/ring-3 ABI contract (GENERATED, SINGLE SOURCE)
 *
 * Regenerate via: python3 scripts/gen-user-abi.py
 * Verified via:   make check-abi
 *
 * DO NOT EDIT BY HAND. This header is machine-derived from:
 *   include/kernel/sched/syscall.h       (INT 0x80 SYS_* numbers)
 *   include/kernel/nt/service_numbers.h  (SSDT_* service numbers)
 *   include/kernel/nt/ntstatus.h         (NTSTATUS return codes)
 *   include/kernel/sched/task.h          (TASK_EXIT_* exit statuses)
 *   src/kernel/sched/syscall.c           (ARGC_SYS_* argument counts)
 *   src/kernel, SSDT_ENTRY lines         (ARGC_SSDT_* argument counts)
 *
 * Any kernel-side renumber that forgets to regenerate this header will
 * fail `make check-abi` before the drift leaks to runtime. User-mode
 * tests + user/lib MUST consume these constants rather than duplicating
 * the kernel values by hand -- the hand-copy pattern is exactly what
 * TODO-04 -17 was filed to eliminate.
 *
 * SINGLE COMMIT POINT. This file is the ONLY generated ABI artifact. It
 * used to be a PAIR -- user/include/abi_numbers.h plus
 * include/kernel/abi_hash.h -- published by two back-to-back os.replace
 * calls. POSIX rename is atomic for ONE path, so a SIGKILL between those
 * calls left a mismatched pair on disk, and crt0 aborts every ring-3
 * binary at SYS_ABI_HANDSHAKE when the two disagree. One generated file
 * means one rename: no reader can observe half a generation. Both former
 * destinations are now STATIC committed shims over this file; a shim
 * carries no generated data, so it cannot desynchronize from the source.
 *
 * TWO INDEPENDENT GUARDS, deliberately. The fingerprint and the native
 * services' argument counts are always visible (the kernel checks each handler
 * against its count); the number tables appear only under ABI_CONTRACT_WANT_NUMBERS, which the
 * ring-3 shim defines and the kernel shim does not -- the kernel already
 * defines SYS_* in include/kernel/sched/syscall.h and would collide. The
 * guards are separate rather than one `#pragma once` so INCLUSION ORDER
 * cannot matter: a translation unit that already saw this header without
 * the macro still gets the tables when a later include defines it.
 *
 * Layout contract: flat `#define` block per category. No enums (user libc
 * is freestanding and may be compiled without -std=c11+), no function-like
 * macros (keeps parse surface minimal for future tooling).
 * ============================================================================ */

#ifndef IMPOSSIBLE_OS_ABI_CONTRACT_H
#define IMPOSSIBLE_OS_ABI_CONTRACT_H

/* ---- ABI fingerprint (FNV-1a 64-bit) --------------------------------------------------------- */
/* Hash over the sorted tuple of (SYS_*, ARGC_*, SSDT_*, FAULT_*, exported
 * TASK_EXIT_* statuses, TEB offsets, KUSD offsets). The STATUS_* codes
 * in the number block are NOT fingerprinted -- they mirror a stable external
 * contract rather than a number this kernel assigns. Changing an
 * exported exit status therefore invalidates existing user binaries at
 * crt0, which is deliberate: a stale binary would otherwise compare a
 * waitpid result against a number the kernel no longer produces.
 * Kernel emits the same hash via SYS_ABI_HANDSHAKE; user
 * crt0 calls that syscall and aborts with EX_ABI_MISMATCH = 0x42 on
 * disagreement. A kernel-side renumber that slipped through review
 * but skipped this generator surfaces at process start, not at the
 * first syscall with corrupted semantics. */
#define IMPOSSIBLE_OS_ABI_HASH   0xF372DC8633225C33ULL

/* ---- Native service argument counts (ARGC_SSDT_*), read from the handlers ---------- */
#define ARGC_SSDT_NtAddAtom                          3
#define ARGC_SSDT_NtAdjustGroupsToken                6
#define ARGC_SSDT_NtAdjustPrivilegesToken            6
#define ARGC_SSDT_NtAlertResumeThread                2
#define ARGC_SSDT_NtAlertThread                      1
#define ARGC_SSDT_NtAllocateLocallyUniqueId          1
#define ARGC_SSDT_NtAllocateVirtualMemory            6
#define ARGC_SSDT_NtAlpcAcceptConnectPort            4
#define ARGC_SSDT_NtAlpcConnectPort                  6
#define ARGC_SSDT_NtAlpcCreatePort                   3
#define ARGC_SSDT_NtAlpcDisconnectPort               1
#define ARGC_SSDT_NtAlpcSendWaitReceivePort          6
#define ARGC_SSDT_NtAlpcSetInformation               4
#define ARGC_SSDT_NtAreMappedFilesTheSame            2
#define ARGC_SSDT_NtAssignProcessToJobObject         2
#define ARGC_SSDT_NtCancelIoFile                     2
#define ARGC_SSDT_NtCancelIoFileEx                   3
#define ARGC_SSDT_NtCancelTimer                      2
#define ARGC_SSDT_NtClose                            1
#define ARGC_SSDT_NtCreateDirectoryObject            3
#define ARGC_SSDT_NtCreateEvent                      5
#define ARGC_SSDT_NtCreateFile                       11
#define ARGC_SSDT_NtCreateIoCompletion               4
#define ARGC_SSDT_NtCreateJobObject                  3
#define ARGC_SSDT_NtCreateJobSet                     3
#define ARGC_SSDT_NtCreateKey                        7
#define ARGC_SSDT_NtCreateMutant                     4
#define ARGC_SSDT_NtCreateNamedPipeFile              1
#define ARGC_SSDT_NtCreateProcess                    5
#define ARGC_SSDT_NtCreateProcessEx                  9
#define ARGC_SSDT_NtCreateSection                    6
#define ARGC_SSDT_NtCreateSemaphore                  5
#define ARGC_SSDT_NtCreateSymbolicLinkObject         4
#define ARGC_SSDT_NtCreateThread                     6
#define ARGC_SSDT_NtCreateThreadEx                   11
#define ARGC_SSDT_NtCreateTimer                      4
#define ARGC_SSDT_NtCreateTrace                      4
#define ARGC_SSDT_NtDelayExecution                   2
#define ARGC_SSDT_NtDeleteAtom                       1
#define ARGC_SSDT_NtDeleteFile                       1
#define ARGC_SSDT_NtDeleteKey                        1
#define ARGC_SSDT_NtDeleteValueKey                   2
#define ARGC_SSDT_NtDisplayString                    1
#define ARGC_SSDT_NtEnumerateKey                     6
#define ARGC_SSDT_NtEnumerateValueKey                6
#define ARGC_SSDT_NtExtendSection                    2
#define ARGC_SSDT_NtFindAtom                         3
#define ARGC_SSDT_NtFlushBuffersFile                 2
#define ARGC_SSDT_NtFlushInstallUILanguage           2
#define ARGC_SSDT_NtFlushKey                         1
#define ARGC_SSDT_NtFlushTrace                       3
#define ARGC_SSDT_NtFlushVirtualMemory               4
#define ARGC_SSDT_NtFreeVirtualMemory                4
#define ARGC_SSDT_NtGetMUIRegistryInfo               3
#define ARGC_SSDT_NtGetRandom                        3
#define ARGC_SSDT_NtIsProcessInJob                   2
#define ARGC_SSDT_NtIsUILanguageComitted             2
#define ARGC_SSDT_NtLoadKey                          2
#define ARGC_SSDT_NtLoadKeyEx                        8
#define ARGC_SSDT_NtLockFile                         10
#define ARGC_SSDT_NtLockVirtualMemory                4
#define ARGC_SSDT_NtMapViewOfSection                 5
#define ARGC_SSDT_NtOpenDirectoryObject              3
#define ARGC_SSDT_NtOpenEvent                        3
#define ARGC_SSDT_NtOpenFile                         6
#define ARGC_SSDT_NtOpenJobObject                    3
#define ARGC_SSDT_NtOpenKey                          3
#define ARGC_SSDT_NtOpenKeyEx                        4
#define ARGC_SSDT_NtOpenMutant                       3
#define ARGC_SSDT_NtOpenProcess                      4
#define ARGC_SSDT_NtOpenProcessToken                 3
#define ARGC_SSDT_NtOpenProcessTokenEx               4
#define ARGC_SSDT_NtOpenSection                      3
#define ARGC_SSDT_NtOpenSemaphore                    3
#define ARGC_SSDT_NtOpenSymbolicLinkObject           3
#define ARGC_SSDT_NtOpenThread                       4
#define ARGC_SSDT_NtOpenThreadToken                  4
#define ARGC_SSDT_NtOpenThreadTokenEx                5
#define ARGC_SSDT_NtOpenTimer                        3
#define ARGC_SSDT_NtPledge                           1
#define ARGC_SSDT_NtPrivilegeCheck                   3
#define ARGC_SSDT_NtProtectVirtualMemory             5
#define ARGC_SSDT_NtPulseEvent                       2
#define ARGC_SSDT_NtQueryAttributesFile              2
#define ARGC_SSDT_NtQueryCurrentDirectory            2
#define ARGC_SSDT_NtQueryDefaultLocale               2
#define ARGC_SSDT_NtQueryDefaultUILanguage           1
#define ARGC_SSDT_NtQueryDirectoryFile               11
#define ARGC_SSDT_NtQueryDirectoryObject             7
#define ARGC_SSDT_NtQueryEnvironmentVariable         3
#define ARGC_SSDT_NtQueryEvent                       4
#define ARGC_SSDT_NtQueryInformationAtom             5
#define ARGC_SSDT_NtQueryInformationFile             5
#define ARGC_SSDT_NtQueryInformationJobObject        5
#define ARGC_SSDT_NtQueryInformationProcess          5
#define ARGC_SSDT_NtQueryInformationThread           5
#define ARGC_SSDT_NtQueryInformationToken            5
#define ARGC_SSDT_NtQueryInstallUILanguage           1
#define ARGC_SSDT_NtQueryKey                         5
#define ARGC_SSDT_NtQueryMutant                      4
#define ARGC_SSDT_NtQueryPerformanceCounter          2
#define ARGC_SSDT_NtQuerySection                     5
#define ARGC_SSDT_NtQuerySemaphore                   4
#define ARGC_SSDT_NtQuerySymbolicLinkObject          3
#define ARGC_SSDT_NtQuerySyscallAuditState           3
#define ARGC_SSDT_NtQuerySystemEnvironmentValue      4
#define ARGC_SSDT_NtQuerySystemEnvironmentValueEx    5
#define ARGC_SSDT_NtQuerySystemInformation           4
#define ARGC_SSDT_NtQuerySystemTime                  1
#define ARGC_SSDT_NtQueryTimer                       5
#define ARGC_SSDT_NtQueryTimerResolution             3
#define ARGC_SSDT_NtQueryTrace                       4
#define ARGC_SSDT_NtQueryValueKey                    6
#define ARGC_SSDT_NtQueryVirtualMemory               6
#define ARGC_SSDT_NtQueryVolumeInformationFile       5
#define ARGC_SSDT_NtRaiseHardError                   6
#define ARGC_SSDT_NtReadFile                         9
#define ARGC_SSDT_NtReadVirtualMemory                5
#define ARGC_SSDT_NtReleaseMutant                    2
#define ARGC_SSDT_NtReleaseSemaphore                 3
#define ARGC_SSDT_NtRemoveIoCompletion               5
#define ARGC_SSDT_NtRenameKey                        2
#define ARGC_SSDT_NtResetEvent                       2
#define ARGC_SSDT_NtRestoreKey                       3
#define ARGC_SSDT_NtResumeThread                     2
#define ARGC_SSDT_NtSaveKey                          2
#define ARGC_SSDT_NtSaveKeyEx                        3
#define ARGC_SSDT_NtSetCurrentDirectory              1
#define ARGC_SSDT_NtSetDefaultLocale                 2
#define ARGC_SSDT_NtSetDefaultUILanguage             1
#define ARGC_SSDT_NtSetEnvironmentVariable           2
#define ARGC_SSDT_NtSetEvent                         2
#define ARGC_SSDT_NtSetInformationFile               5
#define ARGC_SSDT_NtSetInformationJobObject          4
#define ARGC_SSDT_NtSetInformationProcess            4
#define ARGC_SSDT_NtSetInformationThread             4
#define ARGC_SSDT_NtSetInformationToken              4
#define ARGC_SSDT_NtSetIoCompletion                  5
#define ARGC_SSDT_NtSetSystemEnvironmentValue        2
#define ARGC_SSDT_NtSetSystemEnvironmentValueEx      5
#define ARGC_SSDT_NtSetSystemInformation             3
#define ARGC_SSDT_NtSetSystemTime                    2
#define ARGC_SSDT_NtSetTimer                         7
#define ARGC_SSDT_NtSetTimerEx                       4
#define ARGC_SSDT_NtSetTimerResolution               3
#define ARGC_SSDT_NtSetValueKey                      6
#define ARGC_SSDT_NtShutdownSystem                   1
#define ARGC_SSDT_NtSignalAndWaitForSingleObject     4
#define ARGC_SSDT_NtStopTrace                        3
#define ARGC_SSDT_NtSuspendThread                    2
#define ARGC_SSDT_NtTerminateJobObject               2
#define ARGC_SSDT_NtTerminateProcess                 2
#define ARGC_SSDT_NtTerminateThread                  2
#define ARGC_SSDT_NtTestAlert                        0
#define ARGC_SSDT_NtTraceControl                     6
#define ARGC_SSDT_NtTraceEvent                       4
#define ARGC_SSDT_NtUnloadKey                        1
#define ARGC_SSDT_NtUnloadKeyEx                      2
#define ARGC_SSDT_NtUnlockFile                       5
#define ARGC_SSDT_NtUnlockVirtualMemory              4
#define ARGC_SSDT_NtUnmapViewOfSection               2
#define ARGC_SSDT_NtUnveil                           2
#define ARGC_SSDT_NtUpdateTrace                      3
#define ARGC_SSDT_NtWaitForMultipleObjects           5
#define ARGC_SSDT_NtWaitForSingleObject              3
#define ARGC_SSDT_NtWriteFile                        9
#define ARGC_SSDT_NtWriteVirtualMemory               5
#define ARGC_SSDT_NtYieldExecution                   0
/* Every service the kernel registers, and its count: 0 for an unbuilt one. */
#define ABI_SSDT_SERVICES(X) \
    X(SSDT_NtAcceptConnectPort, 0) \
    X(SSDT_NtAddAtom, 3) \
    X(SSDT_NtAdjustGroupsToken, 6) \
    X(SSDT_NtAdjustPrivilegesToken, 6) \
    X(SSDT_NtAlertResumeThread, 2) \
    X(SSDT_NtAlertThread, 1) \
    X(SSDT_NtAllocateLocallyUniqueId, 1) \
    X(SSDT_NtAllocateUserPhysicalPages, 0) \
    X(SSDT_NtAllocateVirtualMemory, 6) \
    X(SSDT_NtAlpcAcceptConnectPort, 4) \
    X(SSDT_NtAlpcCancelMessage, 0) \
    X(SSDT_NtAlpcConnectPort, 6) \
    X(SSDT_NtAlpcConnectPortEx, 0) \
    X(SSDT_NtAlpcCreatePort, 3) \
    X(SSDT_NtAlpcCreatePortSection, 0) \
    X(SSDT_NtAlpcCreateResourceReserve, 0) \
    X(SSDT_NtAlpcCreateSectionView, 0) \
    X(SSDT_NtAlpcDeletePortSection, 0) \
    X(SSDT_NtAlpcDeleteResourceReserve, 0) \
    X(SSDT_NtAlpcDeleteSectionView, 0) \
    X(SSDT_NtAlpcDisconnectPort, 1) \
    X(SSDT_NtAlpcQueryInformation, 0) \
    X(SSDT_NtAlpcQueryInformationMessage, 0) \
    X(SSDT_NtAlpcSendWaitReceivePort, 6) \
    X(SSDT_NtAlpcSetInformation, 4) \
    X(SSDT_NtAreMappedFilesTheSame, 2) \
    X(SSDT_NtAssignProcessToJobObject, 2) \
    X(SSDT_NtCancelIoFile, 2) \
    X(SSDT_NtCancelIoFileEx, 3) \
    X(SSDT_NtCancelTimer, 2) \
    X(SSDT_NtClose, 1) \
    X(SSDT_NtCompleteConnectPort, 0) \
    X(SSDT_NtConnectPort, 0) \
    X(SSDT_NtCreateDirectoryObject, 3) \
    X(SSDT_NtCreateEvent, 5) \
    X(SSDT_NtCreateFile, 11) \
    X(SSDT_NtCreateIoCompletion, 4) \
    X(SSDT_NtCreateJobObject, 3) \
    X(SSDT_NtCreateJobSet, 3) \
    X(SSDT_NtCreateKey, 7) \
    X(SSDT_NtCreateKeyedEvent, 0) \
    X(SSDT_NtCreateMailslotFile, 0) \
    X(SSDT_NtCreateMutant, 4) \
    X(SSDT_NtCreateNamedPipeFile, 1) \
    X(SSDT_NtCreatePort, 0) \
    X(SSDT_NtCreateProcess, 5) \
    X(SSDT_NtCreateProcessEx, 9) \
    X(SSDT_NtCreateSection, 6) \
    X(SSDT_NtCreateSemaphore, 5) \
    X(SSDT_NtCreateSymbolicLinkObject, 4) \
    X(SSDT_NtCreateThread, 6) \
    X(SSDT_NtCreateThreadEx, 11) \
    X(SSDT_NtCreateTimer, 4) \
    X(SSDT_NtCreateTrace, 4) \
    X(SSDT_NtCreateUserProcess, 0) \
    X(SSDT_NtCreateWaitablePort, 0) \
    X(SSDT_NtDelayExecution, 2) \
    X(SSDT_NtDeleteAtom, 1) \
    X(SSDT_NtDeleteFile, 1) \
    X(SSDT_NtDeleteKey, 1) \
    X(SSDT_NtDeleteValueKey, 2) \
    X(SSDT_NtDeviceIoControlFile, 0) \
    X(SSDT_NtDisplayString, 1) \
    X(SSDT_NtEnumerateKey, 6) \
    X(SSDT_NtEnumerateValueKey, 6) \
    X(SSDT_NtExtendSection, 2) \
    X(SSDT_NtFindAtom, 3) \
    X(SSDT_NtFlushBuffersFile, 2) \
    X(SSDT_NtFlushInstallUILanguage, 2) \
    X(SSDT_NtFlushKey, 1) \
    X(SSDT_NtFlushTrace, 3) \
    X(SSDT_NtFlushVirtualMemory, 4) \
    X(SSDT_NtFreeUserPhysicalPages, 0) \
    X(SSDT_NtFreeVirtualMemory, 4) \
    X(SSDT_NtFsControlFile, 0) \
    X(SSDT_NtGetContextThread, 0) \
    X(SSDT_NtGetMUIRegistryInfo, 3) \
    X(SSDT_NtGetRandom, 3) \
    X(SSDT_NtImpersonateClientOfPort, 0) \
    X(SSDT_NtImpersonateThread, 0) \
    X(SSDT_NtIsProcessInJob, 2) \
    X(SSDT_NtIsUILanguageComitted, 2) \
    X(SSDT_NtListenPort, 0) \
    X(SSDT_NtLoadKey, 2) \
    X(SSDT_NtLoadKeyEx, 8) \
    X(SSDT_NtLockFile, 10) \
    X(SSDT_NtLockVirtualMemory, 4) \
    X(SSDT_NtMapUserPhysicalPages, 0) \
    X(SSDT_NtMapViewOfSection, 5) \
    X(SSDT_NtNotifyChangeDirectoryFile, 0) \
    X(SSDT_NtNotifyChangeKey, 0) \
    X(SSDT_NtOpenDirectoryObject, 3) \
    X(SSDT_NtOpenEvent, 3) \
    X(SSDT_NtOpenFile, 6) \
    X(SSDT_NtOpenJobObject, 3) \
    X(SSDT_NtOpenKey, 3) \
    X(SSDT_NtOpenKeyEx, 4) \
    X(SSDT_NtOpenKeyedEvent, 0) \
    X(SSDT_NtOpenMutant, 3) \
    X(SSDT_NtOpenProcess, 4) \
    X(SSDT_NtOpenProcessToken, 3) \
    X(SSDT_NtOpenProcessTokenEx, 4) \
    X(SSDT_NtOpenSection, 3) \
    X(SSDT_NtOpenSemaphore, 3) \
    X(SSDT_NtOpenSymbolicLinkObject, 3) \
    X(SSDT_NtOpenThread, 4) \
    X(SSDT_NtOpenThreadToken, 4) \
    X(SSDT_NtOpenThreadTokenEx, 5) \
    X(SSDT_NtOpenTimer, 3) \
    X(SSDT_NtPledge, 1) \
    X(SSDT_NtPrivilegeCheck, 3) \
    X(SSDT_NtProtectVirtualMemory, 5) \
    X(SSDT_NtPulseEvent, 2) \
    X(SSDT_NtQueryAttributesFile, 2) \
    X(SSDT_NtQueryCurrentDirectory, 2) \
    X(SSDT_NtQueryDefaultLocale, 2) \
    X(SSDT_NtQueryDefaultUILanguage, 1) \
    X(SSDT_NtQueryDirectoryFile, 11) \
    X(SSDT_NtQueryDirectoryObject, 7) \
    X(SSDT_NtQueryEnvironmentVariable, 3) \
    X(SSDT_NtQueryEvent, 4) \
    X(SSDT_NtQueryInformationAtom, 5) \
    X(SSDT_NtQueryInformationFile, 5) \
    X(SSDT_NtQueryInformationJobObject, 5) \
    X(SSDT_NtQueryInformationProcess, 5) \
    X(SSDT_NtQueryInformationThread, 5) \
    X(SSDT_NtQueryInformationToken, 5) \
    X(SSDT_NtQueryInstallUILanguage, 1) \
    X(SSDT_NtQueryKey, 5) \
    X(SSDT_NtQueryMutant, 4) \
    X(SSDT_NtQueryPerformanceCounter, 2) \
    X(SSDT_NtQuerySection, 5) \
    X(SSDT_NtQuerySemaphore, 4) \
    X(SSDT_NtQuerySymbolicLinkObject, 3) \
    X(SSDT_NtQuerySyscallAuditState, 3) \
    X(SSDT_NtQuerySystemEnvironmentValue, 4) \
    X(SSDT_NtQuerySystemEnvironmentValueEx, 5) \
    X(SSDT_NtQuerySystemInformation, 4) \
    X(SSDT_NtQuerySystemTime, 1) \
    X(SSDT_NtQueryTimer, 5) \
    X(SSDT_NtQueryTimerResolution, 3) \
    X(SSDT_NtQueryTrace, 4) \
    X(SSDT_NtQueryValueKey, 6) \
    X(SSDT_NtQueryVirtualMemory, 6) \
    X(SSDT_NtQueryVolumeInformationFile, 5) \
    X(SSDT_NtQueueApcThread, 0) \
    X(SSDT_NtRaiseHardError, 6) \
    X(SSDT_NtReadFile, 9) \
    X(SSDT_NtReadFileScatter, 0) \
    X(SSDT_NtReadRequestData, 0) \
    X(SSDT_NtReadVirtualMemory, 5) \
    X(SSDT_NtReleaseKeyedEvent, 0) \
    X(SSDT_NtReleaseMutant, 2) \
    X(SSDT_NtReleaseSemaphore, 3) \
    X(SSDT_NtRemoveIoCompletion, 5) \
    X(SSDT_NtRenameKey, 2) \
    X(SSDT_NtReplyPort, 0) \
    X(SSDT_NtReplyWaitReceivePort, 0) \
    X(SSDT_NtReplyWaitReceivePortEx, 0) \
    X(SSDT_NtRequestPort, 0) \
    X(SSDT_NtRequestWaitReplyPort, 0) \
    X(SSDT_NtResetEvent, 2) \
    X(SSDT_NtRestoreKey, 3) \
    X(SSDT_NtResumeThread, 2) \
    X(SSDT_NtSaveKey, 2) \
    X(SSDT_NtSaveKeyEx, 3) \
    X(SSDT_NtSecureConnectPort, 0) \
    X(SSDT_NtSetContextThread, 0) \
    X(SSDT_NtSetCurrentDirectory, 1) \
    X(SSDT_NtSetDefaultLocale, 2) \
    X(SSDT_NtSetDefaultUILanguage, 1) \
    X(SSDT_NtSetEnvironmentVariable, 2) \
    X(SSDT_NtSetEvent, 2) \
    X(SSDT_NtSetInformationFile, 5) \
    X(SSDT_NtSetInformationJobObject, 4) \
    X(SSDT_NtSetInformationProcess, 4) \
    X(SSDT_NtSetInformationThread, 4) \
    X(SSDT_NtSetInformationToken, 4) \
    X(SSDT_NtSetIoCompletion, 5) \
    X(SSDT_NtSetSystemEnvironmentValue, 2) \
    X(SSDT_NtSetSystemEnvironmentValueEx, 5) \
    X(SSDT_NtSetSystemInformation, 3) \
    X(SSDT_NtSetSystemTime, 2) \
    X(SSDT_NtSetTimer, 7) \
    X(SSDT_NtSetTimerEx, 4) \
    X(SSDT_NtSetTimerResolution, 3) \
    X(SSDT_NtSetValueKey, 6) \
    X(SSDT_NtShutdownSystem, 1) \
    X(SSDT_NtSignalAndWaitForSingleObject, 4) \
    X(SSDT_NtStopTrace, 3) \
    X(SSDT_NtSuspendThread, 2) \
    X(SSDT_NtTerminateJobObject, 2) \
    X(SSDT_NtTerminateProcess, 2) \
    X(SSDT_NtTerminateThread, 2) \
    X(SSDT_NtTestAlert, 0) \
    X(SSDT_NtTraceControl, 6) \
    X(SSDT_NtTraceEvent, 4) \
    X(SSDT_NtUnloadKey, 1) \
    X(SSDT_NtUnloadKeyEx, 2) \
    X(SSDT_NtUnlockFile, 5) \
    X(SSDT_NtUnlockVirtualMemory, 4) \
    X(SSDT_NtUnmapViewOfSection, 2) \
    X(SSDT_NtUnveil, 2) \
    X(SSDT_NtUpdateTrace, 3) \
    X(SSDT_NtWaitForKeyedEvent, 0) \
    X(SSDT_NtWaitForMultipleObjects, 5) \
    X(SSDT_NtWaitForSingleObject, 3) \
    X(SSDT_NtWriteFile, 9) \
    X(SSDT_NtWriteFileGather, 0) \
    X(SSDT_NtWriteRequestData, 0) \
    X(SSDT_NtWriteVirtualMemory, 5) \
    X(SSDT_NtYieldExecution, 0) \


#endif /* IMPOSSIBLE_OS_ABI_CONTRACT_H */

#if defined(ABI_CONTRACT_WANT_NUMBERS) && !defined(IMPOSSIBLE_OS_ABI_NUMBERS_H)
#define IMPOSSIBLE_OS_ABI_NUMBERS_H

/* ---- INT 0x80 syscall numbers (SYS_*, FAULT_*) --------------------------------------------------------- */
#define SYS_WRITE                1
#define SYS_READ                 2
#define SYS_EXIT                 3
#define SYS_YIELD                4
#define SYS_FORK                 5
#define SYS_EXEC                 6
#define SYS_WAITPID              7
#define SYS_READFILE             8
#define SYS_READDIR              9
#define SYS_GETPROCS             10
#define SYS_KILL                 11
#define SYS_UPTIME               12
#define SYS_REBOOT               13
#define SYS_SHUTDOWN             14
#define SYS_PING                 15
#define SYS_NETINFO              16
#define SYS_LOG                  17
#define SYS_GETPID               18
#define SYS_SETPGID              19
#define SYS_GETPGID              20
#define SYS_SETSID               21
#define SYS_GETSID               22
#define SYS_GETPGRP              23
#define SYS_TCSETPGRP            24
#define SYS_TCGETPGRP            25
#define SYS_GENCONSOLECTRL       26
#define SYS_PIPE                 33
#define SYS_SIGNAL               34
#define SYS_SHMEM_CREATE         35
#define SYS_SHMEM_MAP            36
#define SYS_MMAP                 37
#define SYS_MUNMAP               38
#define SYS_OPENFILE             39
#define SYS_CLOSEHANDLE          40
#define SYS_READHANDLE           41
#define SYS_OPENDIROBJ           42
#define SYS_QUERYDIROBJ          43
#define SYS_FAULT_INJECT         44
#define SYS_WRITEHANDLE          45
#define SYS_UNMAPVIEW            46
#define SYS_TIME                 55
#define SYS_TEST_REPORT          48
#define SYS_ABI_HANDSHAKE        47
#define SYS_MPROTECT             49
#define FAULT_KMALLOC_NEXT       1
#define FAULT_KMALLOC_COUNTDOWN  2
#define FAULT_PMM_NEXT           3
#define FAULT_VMM_MAP_NEXT       4
#define FAULT_COPY_USER_NEXT     5
#define FAULT_CLEAR_ALL          6
#define FAULT_PMM_COUNTDOWN      7
#define FAULT_KMALLOC_SITE       8
#define FAULT_PMM_SITE           9
#define FAULT_SITE_QUERY         10
#define FAULT_ALLOC_KMALLOC      1
#define FAULT_ALLOC_PMM          2
#define FAULT_SITE_NONE          0
#define FAULT_SITE_EXEC_ARGV_TABLE 1
#define FAULT_SITE_EXEC_PRIVATE_FRAMES 2
#define FAULT_SITE_PEB_FRAMES    3
#define FAULT_SITE_FORK_CHILD_PML4 4
#define FAULT_SITE_PE_NAME_MAP   5
#define FAULT_SITE_MAX           5
#define SYS_NT_WRITE             0x0013
#define SYS_NT_READ              0x0012
#define SYS_NT_EXIT              0x0033
#define SYS_NT_YIELD             0x0044
#define SYS_NT_WAITPID           0x0006
#define SYS_NT_READDIR           0x0017
#define SYS_NT_GETPROCS          0x00D0
#define SYS_NT_SHUTDOWN          0x00D7
#define SYS_NT_PIPE              0x001B
#define SYS_NT_SHMEM_CREATE      0x005C
#define SYS_NT_SHMEM_MAP         0x005E
#define SYS_NT_CLOSE             0x0000

/* ---- INT 0x80 argument counts (ARGC_SYS_*), read from syscall_handler() -------------- */
#define ARGC_SYS_ABI_HANDSHAKE       0
#define ARGC_SYS_CLOSEHANDLE         1
#define ARGC_SYS_EXEC                3
#define ARGC_SYS_EXIT                1
#define ARGC_SYS_FAULT_INJECT        2
#define ARGC_SYS_FORK                0
#define ARGC_SYS_GENCONSOLECTRL      2
#define ARGC_SYS_GETPGID             1
#define ARGC_SYS_GETPGRP             0
#define ARGC_SYS_GETPID              0
#define ARGC_SYS_GETPROCS            2
#define ARGC_SYS_GETSID              1
#define ARGC_SYS_KILL                1
#define ARGC_SYS_LOG                 3
#define ARGC_SYS_MPROTECT            3
#define ARGC_SYS_NETINFO             2
#define ARGC_SYS_OPENDIROBJ          2
#define ARGC_SYS_OPENFILE            2
#define ARGC_SYS_PING                2
#define ARGC_SYS_PIPE                1
#define ARGC_SYS_QUERYDIROBJ         3
#define ARGC_SYS_READ                3
#define ARGC_SYS_READDIR             3
#define ARGC_SYS_READFILE            3
#define ARGC_SYS_READHANDLE          3
#define ARGC_SYS_REBOOT              0
#define ARGC_SYS_SETPGID             2
#define ARGC_SYS_SETSID              0
#define ARGC_SYS_SHMEM_CREATE        2
#define ARGC_SYS_SHMEM_MAP           1
#define ARGC_SYS_SHUTDOWN            0
#define ARGC_SYS_SIGNAL              2
#define ARGC_SYS_TCGETPGRP           0
#define ARGC_SYS_TCSETPGRP           1
#define ARGC_SYS_TEST_REPORT         3
#define ARGC_SYS_TIME                0
#define ARGC_SYS_UNMAPVIEW           1
#define ARGC_SYS_UPTIME              0
#define ARGC_SYS_WAITPID             1
#define ARGC_SYS_WRITE               3
#define ARGC_SYS_WRITEHANDLE         3
#define ARGC_SYS_YIELD               0
/* No INT 0x80 case, so no count ("none" in the fingerprint):
 *   SYS_MMAP
 *   SYS_MUNMAP
 *   SYS_NT_CLOSE
 *   SYS_NT_EXIT
 *   SYS_NT_GETPROCS
 *   SYS_NT_PIPE
 *   SYS_NT_READ
 *   SYS_NT_READDIR
 *   SYS_NT_SHMEM_CREATE
 *   SYS_NT_SHMEM_MAP
 *   SYS_NT_SHUTDOWN
 *   SYS_NT_WAITPID
 *   SYS_NT_WRITE
 *   SYS_NT_YIELD
 */

/* ---- SSDT service numbers (SSDT_*) -- fastpath probe --------------------------------------------------------- */
#define SSDT_NtClose                     0x0000
#define SSDT_NtWaitForSingleObject       0x0006
#define SSDT_NtCreateFile                0x0010
#define SSDT_NtOpenFile                  0x0011
#define SSDT_NtReadFile                  0x0012
#define SSDT_NtWriteFile                 0x0013
#define SSDT_NtDeleteFile                0x0014
#define SSDT_NtQueryInformationFile      0x0015
#define SSDT_NtSetInformationFile        0x0016
#define SSDT_NtQueryDirectoryFile        0x0017
#define SSDT_NtLockFile                  0x001D
#define SSDT_NtUnlockFile                0x001E
#define SSDT_NtTerminateProcess          0x0033
#define SSDT_NtQueryInformationProcess   0x0034
#define SSDT_NtYieldExecution            0x0044
#define SSDT_NtAllocateVirtualMemory     0x0050
#define SSDT_NtFreeVirtualMemory         0x0051
#define SSDT_NtProtectVirtualMemory      0x0052
#define SSDT_NtQueryVirtualMemory        0x0053
#define SSDT_NtReadVirtualMemory         0x0057
#define SSDT_NtWriteVirtualMemory        0x0058
#define SSDT_NtCreateEvent               0x0070
#define SSDT_NtCreateTimer               0x007E
#define SSDT_NtSetTimer                  0x0080
#define SSDT_NtQueryTimer                0x0082
#define SSDT_NtRemoveIoCompletion        0x008A
#define SSDT_NtQuerySystemInformation    0x00D0
#define SSDT_NtQueryDirectoryObject      0x0122
#define SSDT_NtPledge                    0x03DB
#define SSDT_NtUnveil                    0x03DC
#define SSDT_NtQueryEnvironmentVariable  0x03DD
#define SSDT_NtSetEnvironmentVariable    0x03DE

/* ---- NTSTATUS return codes used by user probes --------------------------------------------------------- */
#define STATUS_SUCCESS                   0x00000000
#define STATUS_NOT_IMPLEMENTED           0xC0000002
#define STATUS_ACCESS_VIOLATION          0xC0000005
#define STATUS_INVALID_HANDLE            0xC0000008
#define STATUS_INVALID_PARAMETER         0xC000000D
#define STATUS_ACCESS_DENIED             0xC0000022
#define STATUS_NOT_SUPPORTED             0xC00000BB
#define STATUS_EAS_NOT_SUPPORTED         0xC000004F

/* ---- Kernel exit statuses (TASK_EXIT_*) -- resolved, signed --------------------------------------------------------- */
#define TASK_EXIT_EXEC_IMAGE_DESTROYED   (-1001)

/* ---- crt0 handshake failure exit status --------------------------------------------------- */
#define EX_ABI_MISMATCH          0x42

#endif /* ABI_CONTRACT_WANT_NUMBERS */
