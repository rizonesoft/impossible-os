/* ============================================================================
 * syscall.h -- System call interface
 *
 * User-mode programs invoke system calls via INT 0x80.
 * Syscall number in RAX, arguments in RDI, RSI, RDX.
 * Return value in RAX.
 * ============================================================================ */

#pragma once

#include "kernel/types.h"

struct task;   /* sched/task.h -- only the test-flavor decls below need it */

/* Syscall numbers */
#define SYS_WRITE    1   /* sys_write(fd, buf, len) → bytes written */
#define SYS_READ     2   /* sys_read(fd, buf, len)  → bytes read */
#define SYS_EXIT     3   /* sys_exit(code)           → no return */
#define SYS_YIELD    4   /* sys_yield()              → 0 */
#define SYS_FORK     5   /* sys_fork()               → child PID / 0 */
#define SYS_EXEC     6   /* sys_exec(path, argv, envp) → 0 / -1 */
#define SYS_WAITPID  7   /* sys_waitpid(child_pid)   → exit status */
#define SYS_READFILE 8   /* sys_readfile(name, buf, bufsize) → bytes read */
#define SYS_READDIR  9   /* sys_readdir(name_buf, bufsize, index) → 0=ok / -1 */
#define SYS_GETPROCS 10  /* sys_getprocs(buf, bufsize) → num processes */
#define SYS_KILL     11  /* sys_kill(pid)             → 0 / -1 */
#define SYS_UPTIME   12  /* sys_uptime()              → seconds */
#define SYS_REBOOT   13  /* sys_reboot()              → no return */
#define SYS_SHUTDOWN 14  /* sys_shutdown()             → no return */
#define SYS_PING     15  /* sys_ping(ip_addr)           → 0 / -1 */
#define SYS_NETINFO  16  /* sys_netinfo(buf, size)       → 0 */
#define SYS_LOG      17  /* sys_log(level, msg, len)     → 0 / -1 */
#define SYS_GETPID   18  /* sys_getpid()                  → current task PID */
#define SYS_SETPGID  19  /* sys_setpgid(pid, pgid)        → 0 / -errno */
#define SYS_GETPGID  20  /* sys_getpgid(pid)              → pgid / -errno */
#define SYS_SETSID   21  /* sys_setsid()                  → new sid / -errno */
#define SYS_GETSID   22  /* sys_getsid(pid)               → sid / -errno */
#define SYS_GETPGRP  23  /* sys_getpgrp()                 → caller pgid */
#define SYS_TCSETPGRP 24 /* sys_tcsetpgrp(pgid)           → 0 / -errno */
#define SYS_TCGETPGRP 25 /* sys_tcgetpgrp()               → fg pgid / -errno */
#define SYS_GENCONSOLECTRL 26 /* GenerateConsoleCtrlEvent(event, pgid) → 1 / 0 */
#define SYS_PIPE     33  /* sys_pipe(fds)                → 0 / -1 */
#define SYS_SIGNAL   34  /* sys_signal(sig, handler)      → old handler */
#define SYS_SHMEM_CREATE 35 /* sys_shmem_create(name, size) → id / -1 */
#define SYS_SHMEM_MAP    36 /* sys_shmem_map(id)            → ptr / 0 */
#define SYS_MMAP         37 /* sys_mmap(addr, len, prot, flags, fd, off) → ptr */
#define SYS_MUNMAP       38 /* sys_munmap(addr, len)         → 0 / -1 */
#define SYS_OPENFILE     39 /* sys_openfile(path, access)    → HANDLE / -1 */
#define SYS_CLOSEHANDLE  40 /* sys_closehandle(handle)       → 0 / -1 */
#define SYS_READHANDLE   41 /* sys_readhandle(handle, buf, size) → bytes / -1 */
#define SYS_OPENDIROBJ   42 /* NtOpenDirectoryObject(name, access, &handle) → 0 / -1 */
#define SYS_QUERYDIROBJ  43 /* NtQueryDirectoryObject(handle, buf, count, &ctx, &ret) → 0 / -1 */
#define SYS_FAULT_INJECT 44 /* sys_fault_inject(kind, countdown) → 0 / -1
                             * (test=1 gated, self-pid scoped) -- see the
                             * user-mode fault-injection bridge section in
                             * the user-mode test framework TODO
                             * KERNEL_TESTS-gated: the handler exists only in
                             * the test flavor; `make KERNEL_TESTS=off` drops
                             * it and syscall 44 returns -1 as an unknown
                             * syscall. The NUMBER stays reserved in both
                             * flavors (ABI promise + IMPOSSIBLE_OS_ABI_HASH
                             * input), so the fingerprint does not differ. */
#define SYS_WRITEHANDLE  45 /* sys_writehandle(handle, buf, size) → bytes / -1
                             * mirror of SYS_READHANDLE; routes through
                             * ob_file_write() so pipe write-ends and future
                             * file write paths go through the OB handle
                             * table like their read siblings. */
#define SYS_UNMAPVIEW    46 /* sys_unmapview(addr) → 0 / -1
                             * Drops the section view + ObReferenceObject pin
                             * that SYS_SHMEM_MAP took. Without this,
                             * task_cleanup leaves mapped sections pinned
                             * until reboot because handle_table destroy
                             * does NOT walk section views. Mirror of
                             * NtUnmapViewOfSection on the INT 0x80 path. */
#define SYS_TIME         55 /* sys_time() returns UTC seconds since 1970 */
#define SYS_TEST_REPORT  48 /* sys_test_report(passed, failed, skipped) -> 0 / -1
                             * Ring-3 harness self-report: the assertion and
                             * skip-block statistics a test binary accumulated,
                             * submitted ONCE from UTEST_END before the binary
                             * returns. The launcher reads the record off the
                             * child's TCB after it dies, so a binary that
                             * skipped a sub-test is no longer indistinguishable
                             * from one that ran every case: an exit code
                             * carries two outcomes and honest reporting needs
                             * three. FAIL-CLOSED, because every count here is
                             * ring-3 supplied. A second call, a count above
                             * TASK_UTEST_REPORT_MAX, or counts that contradict
                             * the exit status mark the record INVALID and the
                             * launcher escalates that binary to FAIL. A binary
                             * that never calls it stays on the legacy
                             * exit-code-only path (state NONE).
                             * KERNEL_TESTS-gated exactly like SYS_FAULT_INJECT:
                             * the NUMBER stays reserved in both flavors (ABI
                             * promise + IMPOSSIBLE_OS_ABI_HASH input) but the
                             * release flavor drops the case, so syscall 48
                             * returns -1 as an unknown syscall. */
#define SYS_ABI_HANDSHAKE 47 /* sys_abi_handshake() -> IMPOSSIBLE_OS_ABI_HASH
                              * Returns the kernel's 64-bit ABI fingerprint
                              * FNV-1a over the SYS_ SSDT_ TEB KUSD layout.
                              * User crt0 compares the returned value against
                              * the hash it was compiled with; mismatch means
                              * EX_ABI_MISMATCH=0x42 abort BEFORE any other
                              * syscall with corrupted semantics. Section 17
                              * drift generator guarantees the values match
                              * at build time; this is the runtime gate. */
#define SYS_MPROTECT      49 /* sys_mprotect(addr, len, prot) -> 0 / -1
                              * POSIX-compatible protection change over the
                              * calling process's own user_vm or live PE
                              * image mappings (ownership + SMP shootdown). */

#ifdef KERNEL_TESTS
/* Test-flavor only: the SYS_FAULT_INJECT dispatch behind syscall 44, exposed
 * non-static so kernel unit tests can drive the gate logic directly. Declared
 * here rather than privately in each consumer so a signature change is caught
 * by the compiler instead of linking under an incompatible calling contract. */
int64_t sys_fault_inject_dispatch(uint32_t kind, uint32_t countdown);

/* Test-flavor only: the SYS_TEST_REPORT dispatch behind syscall 48, exposed
 * non-static for the same reason -- kernel unit tests drive the validation
 * ladder (double call, over-cap counts) directly against a scratch TCB
 * instead of spawning a ring-3 binary, which the test policy forbids. */
int64_t sys_test_report_dispatch(struct task *t, uint64_t passed,
                                 uint64_t failed, uint64_t skipped);
/* The copy of a path or argument that SYS_EXEC takes. */
int exec_test_snapshot_str(const char *uptr, uint32_t max, char **out, uint32_t *out_len);
#endif /* KERNEL_TESTS */

/* ---- SYS_FAULT_INJECT subcommand selectors ----
 * All fault-injection countdowns are per-CPU + task-filtered. The
 * `countdown` argument is the N-th call to fail (N=1 => next call).
 * `pmm_fail_next` variants reuse the existing kernel-test-harness fault
 * injection APIs; the user-mode bridge just forwards the countdown +
 * the caller's own PID as the task filter so a test can only DoS
 * itself. */
#define FAULT_KMALLOC_NEXT       1  /* arg2 ignored; fail next kmalloc      */
#define FAULT_KMALLOC_COUNTDOWN  2  /* arg2 = N; fail the N-th kmalloc      */
#define FAULT_PMM_NEXT           3  /* fail next pmm_alloc_frame            */
#define FAULT_VMM_MAP_NEXT       4  /* fail next vmm_map_page               */
#define FAULT_COPY_USER_NEXT     5  /* fail next copy_from_user/to_user     */
#define FAULT_CLEAR_ALL          6  /* disarm every countdown + filter      */
#define FAULT_PMM_COUNTDOWN      7  /* arg2 = N; fail the N-th pmm frame    */
#define FAULT_KMALLOC_SITE       8  /* arg2 = FAULT_SITE_*; named kmalloc   */
#define FAULT_PMM_SITE           9  /* arg2 = FAULT_SITE_*; named pmm frame */
#define FAULT_SITE_QUERY        10  /* arg2 = FI_ALLOC_*; read the arm word */

/* ---- FAULT_SITE_* named allocation sites ----
 * An ORDINAL selector (FAULT_*_COUNTDOWN) fails the N-th allocation on a
 * path, so which branch it lands on shifts the moment any code on that
 * path gains or loses an allocation. A SITE selector names the allocation
 * instead: the kernel fails the allocation performed at exactly this site
 * and no other, however many allocations precede it.
 *
 * The ids are a stable ABI enum, never a line number. They ride the FAULT_
 * prefix into user/include/abi_numbers.h via scripts/gen-user-abi.py, so a
 * ring-3 test and the kernel cannot disagree about a site without
 * `make check-abi` failing. Adding a site means APPENDING here and bumping
 * FAULT_SITE_MAX -- never renumbering, which would silently retarget every
 * existing test that names the old id.
 *
 * A site selector installs a COMPLETE arm program in ONE syscall (single
 * shot, self-PID scoped) and REPLACES any ordinal arm for the same
 * allocator, so the two modes are never both live and a fired site cannot
 * fall through to a stale countdown. */
/* Allocator tags. Ring 3 needs these to name which allocator's arm it is
 * querying with FAULT_SITE_QUERY, so they live here (and therefore ride the
 * FAULT_ prefix into abi_numbers.h) rather than kernel-side. The kernel's
 * FI_ALLOC_* names in kernel/sched/task.h alias these -- one source. */
#define FAULT_ALLOC_KMALLOC             1  /* kmalloc() arm slot            */
#define FAULT_ALLOC_PMM                 2  /* pmm_alloc_frame() arm slot    */

#define FAULT_SITE_NONE                 0  /* not inside any annotated site */
#define FAULT_SITE_EXEC_ARGV_TABLE      1  /* task_exec argv address table  */
#define FAULT_SITE_EXEC_PRIVATE_FRAMES  2  /* task_exec new address space */
#define FAULT_SITE_PEB_FRAMES           3  /* peb_alloc_for_task PEB frames */
#define FAULT_SITE_FORK_CHILD_PML4      4  /* task_fork child address space */
#define FAULT_SITE_PE_NAME_MAP          5  /* PE import walk name-map pages */
#define FAULT_SITE_MAX                  5  /* highest valid site id         */

/* --- SSDT index aliases for transition ---
 * These map existing SYS_* names to their SSDT NtXxx equivalents.
 * Use with INT 0x2E or SYSCALL instruction (not INT 0x80).
 * INT 0x80 continues to use the legacy numbers above. */
#define SYS_NT_WRITE        0x0013  /* SSDT_NtWriteFile */
#define SYS_NT_READ         0x0012  /* SSDT_NtReadFile */
#define SYS_NT_EXIT         0x0033  /* SSDT_NtTerminateProcess */
#define SYS_NT_YIELD        0x0044  /* SSDT_NtYieldExecution */
#define SYS_NT_WAITPID      0x0006  /* SSDT_NtWaitForSingleObject */
#define SYS_NT_READDIR      0x0017  /* SSDT_NtQueryDirectoryFile */
#define SYS_NT_GETPROCS     0x00D0  /* SSDT_NtQuerySystemInformation */
#define SYS_NT_SHUTDOWN     0x00D7  /* SSDT_NtShutdownSystem */
#define SYS_NT_PIPE         0x001B  /* SSDT_NtCreateNamedPipeFile */
#define SYS_NT_SHMEM_CREATE 0x005C  /* SSDT_NtCreateSection */
#define SYS_NT_SHMEM_MAP    0x005E  /* SSDT_NtMapViewOfSection */
#define SYS_NT_CLOSE        0x0000  /* SSDT_NtClose */

/* File descriptors */
#define STDOUT_FD   1
#define STDIN_FD    0

/* RFLAGS bits cleared on SYSCALL entry (written to IA32_FMASK):
 *   TF 0x100 | IF 0x200 | DF 0x400 | IOPL 0x3000 | NT 0x4000 | AC 0x40000 */
#define SYSCALL_FMASK  0x47700ULL

/* Initialize the syscall handler (registers INT 0x80 + INT 0x2E) */
void syscall_init(void);

/* Configure SYSCALL/SYSRET MSRs (STAR/LSTAR/FMASK/EFER.SCE) with readback
 * verification. syscall_init_fast() runs on the BSP (logs result);
 * syscall_init_fast_ap() runs quietly on each AP before online publication
 * (zero klog with IRQs masked) and returns 1 on verified setup, 0 on error. */
int  syscall_init_fast(void);
int  syscall_init_fast_ap(void);

/* Read back STAR/LSTAR/FMASK/EFER.SCE on the calling CPU and return 1 iff all
 * four match the expected SYSCALL/SYSRET configuration. */
int  syscall_fast_msrs_valid(void);

/* Called from syscall_entry.asm while still on kernel RSP and kernel GS if
 * the saved user return RIP is non-canonical (or outside the lower half).
 * Reports STATUS_ACCESS_VIOLATION via WerpReportFault and terminates the
 * faulting task without ever executing SYSRET on a bad RIP. */
void syscall_bad_return_rip(uint64_t bad_rip);
