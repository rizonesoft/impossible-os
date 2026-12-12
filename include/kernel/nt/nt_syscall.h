/* ============================================================================
 * nt_syscall.h -- NT native syscall wrappers (SSDT migration layer)
 *
 * NtXxx functions that wrap existing SYS_* implementations with proper
 * NTSTATUS returns and SSDT-compatible signatures. These are the user-mode
 * callable entry points via INT 0x2E / SYSCALL; the old INT 0x80 path
 * continues to work for backward compatibility.
 *
 * Each NtXxx function is registered in the SSDT at the index defined in
 * service_numbers.h. Call nt_syscall_register_ssdt() after ssdt_init().
 * ============================================================================ */

#pragma once

#include "kernel/types.h"
#include "kernel/nt/ntstatus.h"
#include "kernel/nt/ssdt.h"

/* Register all NtXxx syscall wrappers with the SSDT.
 * Call once during Phase 3, after ssdt_init(). */
void nt_syscall_register_ssdt(void);

#ifdef KERNEL_TESTS
/* Test seam: run `fn` inside a directory query, between reading the handle's
 * directory position and advancing it, so a test can hold one query there
 * while another runs. NULL removes it. */
void nt_dir_query_test_pause(void (*fn)(void));
/* The next directory query's copy to its caller fails, once. */
void nt_dir_query_test_fail_delivery(void);
/* With `on`, the next NtCreateFile or NtOpenFile's copy of its handle to the
 * caller fails, once; 0 disarms it. */
void nt_create_test_fail_delivery(int on);
/* Test seam: run `fn` inside a native file read or write, between choosing
 * the handle's position and moving bytes at it. NULL removes it. */
void nt_file_io_test_pause(void (*fn)(void));
struct file_object;
struct vfs_node;
/* A directory listing of `dir` through `fo` (the extended classes), for tests. */
/* The kernel buffer a directory query of `info_class` asks for. */
uint64_t nt_dir_query_cap_test(uint32_t info_class, uint32_t single);
NTSTATUS nt_dir_query_test(struct file_object *fo, struct vfs_node *dir, uint8_t *buf, uint64_t len,
                           uint64_t *info, uint32_t info_class, int single);
#endif
