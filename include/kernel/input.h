/* ============================================================================
 * input.h -- Kernel input modifier bitmap and query interface
 *
 * Tracks held modifier keys (left/right Shift, Ctrl, Alt, Win) across PS/2
 * and USB HID keyboards. The low 8 bits match the USB HID boot-protocol
 * modifier byte (byte 0) 1:1 so HID reports map without bit translation.
 * ============================================================================ */

#pragma once

#include "kernel/types.h"

/* Individual modifier key bits (low 8 bits match USB HID boot-protocol byte 0) */
#define MOD_LCTRL   (1u << 0)   /* 0x0001 */
#define MOD_LSHIFT  (1u << 1)   /* 0x0002 */
#define MOD_LALT    (1u << 2)   /* 0x0004 */
#define MOD_LWIN    (1u << 3)   /* 0x0008 */
#define MOD_RCTRL   (1u << 4)   /* 0x0010 */
#define MOD_RSHIFT  (1u << 5)   /* 0x0020 */
#define MOD_RALT    (1u << 6)   /* 0x0040 */
#define MOD_RWIN    (1u << 7)   /* 0x0080 */

/* Combined side-agnostic masks */
#define MOD_CTRL    (MOD_LCTRL  | MOD_RCTRL)
#define MOD_SHIFT   (MOD_LSHIFT | MOD_RSHIFT)
#define MOD_ALT     (MOD_LALT   | MOD_RALT)
#define MOD_WIN     (MOD_LWIN   | MOD_RWIN)
#define MOD_MASK    0x00FFu

/* Return the current combined modifier bitmap (PS/2 OR all active USB HID
 * keyboards). Lock-free atomic read; safe in both IRQ and thread context. */
uint16_t input_get_modifiers(void);

/* ---- Unified key event and dispatch pipeline ---- */

/* Canonical keyboard event produced by PS/2 IRQ1 and USB HID injection and
 * routed through input_dispatch(): global hotkeys -> WM -> focused window ->
 * focused control -> focused terminal (dropping unhandled or unfocused keys
 * on a live desktop; falling back to open terminal or console ring only in
 * non-live headless/boot/test modes). */
/* Capacity of the IRQ-safe key event queue (512 events). Disposable
 * non-character traffic is capped once queue occupancy reaches 256 (exempting
 * character presses, Alt+F4, and focused-control extended Delete). Both
 * downstream shell rings (TERM_INPUT_BUF and KB_BUFFER_SIZE) are 1024 bytes
 * (1023 usable slots each) with atomic admission-time capacity reservation. */
#define KEY_EVENT_QUEUE_SIZE 512u

struct key_event {
    uint8_t  scancode;   /* Set 1 make scancode (bit 7 clear; 0 if unmapped) */
    char     ascii;      /* Translated character (0 for non-character keys) */
    uint16_t modifiers;  /* Snapshot of MOD_* bitmap at event time */
    uint8_t  pressed;    /* 1 = key down (make), 0 = key up (break) */
    uint8_t  extended;   /* 1 if 0xE0-prefixed extended key (arrows, PrintScreen) */
};

/* Global hotkey callback registered by the global hotkey table.
 * Returns 1 if the hotkey consumed the event, 0 otherwise. */
typedef int (*input_hotkey_fn)(const struct key_event *ev);

/* Register (or clear with NULL) the global hotkey stage callback checked
 * first by input_dispatch(). */
void input_set_hotkey_handler(input_hotkey_fn fn);

/* Push a key event into the IRQ-safe key event queue.
 * Returns 0 on success, -1 if ev is NULL, the queue is full (512 events),
 * disposable non-character traffic hits the 256-event threshold, a shell-bound
 * character press cannot reserve a free slot in its 1023-byte downstream ring
 * (TERM_INPUT_BUF or KB_BUFFER_SIZE) (marking that destination's line damaged),
 * or a non-terminator shell press arrives while that line is damaged (even
 * after capacity frees up). While damaged, the next terminator (\n, \r, or
 * 0x03) is converted to 0x03 (Ctrl+C) and clears damage only upon confirmed
 * downstream delivery (or at the empty-buffer console boundary before serial
 * fallback). */
int input_push_key_event(const struct key_event *ev);

/* Pop the oldest key event from the IRQ-safe key event queue.
 * Returns 1 if an event was popped into *out, 0 if empty or out is NULL. */
int input_pop_key_event(struct key_event *out);

/* Pop the oldest key event along with the ingestion-time focused window
 * target snapshot (handle, generation, input-focus revision, and terminal
 * session generation) captured when the key was enqueued. Returns 1 if popped,
 * 0 if empty or out is NULL. */
int input_pop_key_event_targeted(struct key_event *out,
                                 uint8_t *out_has_target,
                                 uint8_t *out_captured_live,
                                 uint8_t *out_counts_as_shell_char,
                                 int32_t *out_target_window,
                                 uint32_t *out_target_gen,
                                 uint32_t *out_focus_rev,
                                 uint32_t *out_term_session_gen,
                                 uint64_t *out_damage_seq);

/* Release one in-flight shell-character capacity reservation after
 * input_dispatch_core() has dropped an event without delivering it. If
 * res_flags carries a pending damage-cancellation bit matching damage_seq,
 * damage protection is restored so the uncancelled prefix cannot execute on a
 * later Enter. IRQ-safe. */
void input_release_shell_char_reservation(uint8_t res_flags, uint64_t damage_seq);

/* Atomically insert a character into the terminal/console ring AND retire its
 * in-flight capacity reservation under s_key_evt_lock (preserving the
 * s_key_evt_lock -> ring lock order) so concurrent IRQs never observe
 * double-booking or double-counting. Enforces damage_seq ordering so an older
 * Ctrl+C cannot clear a newer overflow and events behind a rejected cancel
 * cannot execute an uncancelled prefix. IRQ-safe.
 * Returns 1 if inserted, 0 if dropped (failed/missing shell or full ring). */
int input_deliver_terminal_char_reserved(char c, uint8_t res_flags, uint64_t damage_seq);
int input_deliver_console_char_reserved(char c, uint8_t res_flags, uint64_t damage_seq);

/* Return the number of key events currently queued. IRQ-safe. */
uint32_t input_key_queue_pending(void);

/* Return the cumulative number of key events dropped due to queue overflow. */
uint32_t input_key_queue_drops(void);

/* Reclaim queued key events whose terminal input session generation is stale
 * (except events targeting an unrelated WM window), freeing ring capacity at
 * session boundaries without waiting for the next drain. IRQ-safe. */
void input_reclaim_stale_terminal_events(uint32_t valid_term_session_gen);

/* Clear all pending events from the key event queue. IRQ-safe. */
void input_key_queue_reset(void);

/* Mark whether the live interactive desktop compositor owns input dispatch
 * (1 = live compositor exclusive owner, 0 = headless/pre-desktop on-demand). */
void input_set_live_desktop(int live);
int input_is_live_desktop(void);

/* Route one key event through the unified pipeline:
 *   1. Global hotkeys (registered hook, built-in Alt+F4 and Ctrl+C)
 *   2. WM -> focused window -> focused control -> focused terminal
 *   3. Console/terminal fallback only when NOT on a live desktop (headless,
 *      early boot, or pre-desktop test harness)
 *   4. Drop if unhandled (returns 0).
 * Serialized against concurrent dispatchers. Returns 1 if consumed, 0 if dropped. */
int input_dispatch(struct key_event ev);

/* Drain all currently queued key events through input_dispatch() using the
 * ingestion-time focus target snapshot. Serialized; returns count dispatched. */
int input_drain_key_events(void);

/* Drain queued key events non-blockingly using input_dispatch_tryacquire().
 * Returns the number of events drained (>= 0), or -1 if another consumer
 * currently owns dispatch (never spins and never alters incoming IF). */
int input_try_drain_key_events(void);

#ifdef KERNEL_TESTS
/* Test-only: simulate a preempted dispatcher holding s_dispatch_busy. */
void input_test_set_dispatch_busy(int busy);
#endif

/* On-demand drain for stdin readers (terminal_trygetchar / keyboard_trygetchar):
 * drains queued events ONLY when the live desktop compositor is not active
 * (headless mode, early boot, pre-desktop tests), guaranteeing mutual exclusion
 * with the compositor loop. */
int input_drain_key_events_on_demand(void);
