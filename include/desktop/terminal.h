/* ============================================================================
 * terminal.h -- Graphical terminal emulator window
 *
 * Provides a text-mode terminal inside a WM window.  Shell I/O is routed
 * through this module: sys_write calls terminal_puts() to render text,
 * sys_read calls terminal_trygetchar() to consume keyboard input.
 * ============================================================================ */

#pragma once

#include "kernel/types.h"

/* ---- Terminal dimensions (in characters) ---- */
#define TERM_COLS    80
#define TERM_ROWS    20
#define TERM_INPUT_BUF 1024

/* ---- Lifecycle ---- */

/* Open a new terminal window on the desktop.
 * Returns 0 on success, -1 on failure. */
int terminal_open(void);

/* Close the terminal window and free resources. */
void terminal_close(void);

/* Notify the terminal that WM window (handle, gen) is being destroyed before
 * its slot becomes reusable. Clears window ownership without breaking a live
 * shell's console session attachment. */
void terminal_on_window_destroyed(int handle, uint32_t gen);

/* Notify the terminal that WM window (handle, gen) committed a new client
 * size. Updates the visible viewport (cols/rows) without discarding wider
 * backing-grid columns and marks the terminal dirty for full repaint. */
void terminal_on_window_resized(int handle, uint32_t gen,
                                uint32_t width, uint32_t height);

/* Query the active terminal viewport dimensions in characters. */
void terminal_get_viewport(int *out_cols, int *out_rows);
/* Query the active horizontal scroll offset (column index of viewport col 0). */
int terminal_get_view_col_offset(void);

/* Shared shell-task ownership hooks (used by shell_loader_func and Start >
 * Terminal so only one active shell reads the terminal input ring, and failed
 * loaders retain their PID until reaped by task_cleanup). */
void terminal_register_shell_pid(uint32_t pid);
void terminal_report_shell_failure(uint32_t pid, const char *reason);

/* Open/focus the terminal from Start > Terminal and launch a shell only if no
 * active shell task is already running (focus-only when active; reaps a dead
 * shell and resets the input session before launching a replacement). */
int terminal_launch_from_desktop(void);

/* Lock-free terminal input session generation (incremented on fresh/replacement
 * shell sessions so queued pre-session terminal events are dropped without
 * discarding queued keystrokes belonging to other windows). IRQ-safe. */
uint32_t terminal_get_input_session_gen(void);

/* 1 if (handle, gen) matches the live terminal WM window instance, 0
 * otherwise. Generation-checked so a destroyed-and-reused window slot can
 * never receive terminal input. */
int terminal_matches_window(int handle, uint32_t gen);

/* Is a terminal window currently open? */
int terminal_is_open(void);

/* 1 if boot terminal_open() failed while a live shell is registered without an
 * open terminal session, so the live compositor must preserve console keyboard
 * fallback for unhandled keys not owned by a focused application control. */
int terminal_needs_console_fallback(void);

/* ---- Output (called from sys_write) ---- */

/* Write a single character to the terminal (handles \n, \b, \r, scroll). */
void terminal_putchar(char c);

/* Write a string of given length to the terminal. */
void terminal_puts(const char *s, int len);

/* ---- Input (keyboard → terminal → sys_read) ---- */

/* Feed a keyboard character into the terminal's input ring buffer.
 * Returns 1 if inserted, 0 if dropped (failed/missing shell or ring full). */
int terminal_key_input(char c);

/* Remaining free byte capacity in the terminal input ring buffer. IRQ-safe. */
uint32_t terminal_input_free_space(void);

/* Try to consume one character from the input ring buffer.
 * Returns the character, or 0 if the buffer is empty. */
char terminal_trygetchar(void);

/* Get the WM window handle for focus checking. Returns -1 if not open. */
int terminal_get_handle(void);

/* Render the terminal contents to its WM window. Call once per frame. */
void terminal_render(void);

/* 1 if the terminal has unrendered output damage pending for an open window. */
int terminal_is_dirty(void);

/* ---- Introspection (desktop UI test framework hook) ---- */

/* Copy the terminal's text grid into dest as a flat TERM_ROWS*TERM_COLS
 * byte array (row-major, row N starts at dest[N*TERM_COLS]). No null
 * terminator is written; use explicit lengths. dest_capacity must be at
 * least TERM_ROWS*TERM_COLS. Returns the number of bytes written on
 * success, 0 when the terminal is not open, -1 when dest is NULL or
 * dest_capacity is too small.
 *
 * Concurrency: reads term_cells locklessly, so a concurrent
 * terminal_putchar on another thread can produce a torn snapshot. Safe
 * under either (a) single-threaded callers, as in the current kernel
 * test phase which runs before the desktop compositor starts, or (b) a
 * quiesced state where terminal writers have been paused. Richer locking
 * is scheduled in the desktop test-isolation layer; see the desktop UI
 * test framework TODO's isolation/artifact section for the concrete
 * hardening plan. */
int terminal_get_buffer(char *dest, int dest_capacity);

/* Return 1 if the terminal's text grid currently contains the NUL-
 * terminated substring `needle`, 0 otherwise. The search ignores row
 * boundaries: a needle that spans the end of one row and the start of
 * the next is found. Returns 0 if needle is NULL / empty / longer than
 * TERM_ROWS*TERM_COLS or when the terminal is not open. Same concurrency
 * caveat as terminal_get_buffer. */
int terminal_buffer_contains(const char *needle);

#ifdef KERNEL_TESTS
/* Test-only harness: initialize the terminal's internal state without
 * creating a WM window. Lets the kernel test phase (which runs before
 * the compositor starts and before wm_create_window works) exercise the
 * terminal_get_buffer / terminal_buffer_contains success paths against a
 * populated term_cells grid. Sets term_handle to a sentinel so
 * terminal_is_open() returns true; terminal_render must NOT be called
 * in this mode because there is no real window to render into.
 * Paired with terminal_test_force_close() which resets term_handle to
 * -1 without a WM call. */
void terminal_test_force_open(void);
void terminal_test_force_close(void);
/* Test-only: bind the terminal to a real WM test slot and generation so live
 * desktop dispatch and destruction/reuse paths can be exercised end to end. */
void terminal_test_bind_window(int handle, uint32_t gen);
/* Test-only: invoke the coordinated new-session input reset (dispatch-locked
 * queue flush + focus-rev bump + terminal ring clear). */
void terminal_test_reset_input_session(void);
/* Test-only: inject controlled task spawn / liveness / cleanup hooks so unit
 * tests can exercise terminal_launch_from_desktop() without consuming real
 * scheduler slots. Pass NULLs to restore production task_* functions. */
void terminal_test_set_shell_ops(int (*spawn_fn)(void),
                                 int (*is_alive_fn)(uint32_t pid),
                                 void (*cleanup_fn)(uint32_t pid));
/* Test-only: inject a WM window creator (e.g. wm_test_install_window wrapper)
 * so terminal_open() reattachment can run in Phase 3 tests before wm_init(). */
void terminal_test_set_window_creator(int (*create_fn)(void));
#endif
