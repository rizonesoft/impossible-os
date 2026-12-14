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
/* Capacity of the IRQ-safe key event queue. 512 slots hold 256 full PS/2
 * make+break pairs, matching TERM_INPUT_BUF (255-char headless type-ahead). */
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
 * Returns 0 on success, -1 if ev is NULL or the queue is full (event dropped). */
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
                                 int32_t *out_target_window,
                                 uint32_t *out_target_gen,
                                 uint32_t *out_focus_rev,
                                 uint32_t *out_term_session_gen);

/* Peek the queued key event at `offset` from tail without removing it so
 * dispatch can apply per-destination FIFO backpressure while allowing
 * unrelated focused controls behind a full shell ring to progress. IRQ-safe. */
int input_peek_key_event_at(uint32_t offset,
                            struct key_event *out,
                            uint8_t *out_has_target,
                            uint8_t *out_captured_live,
                            uint8_t *out_validated_dest,
                            int32_t *out_target_window,
                            uint32_t *out_target_gen,
                            uint32_t *out_focus_rev,
                            uint32_t *out_term_session_gen,
                            uint64_t *out_seq);

/* Record a validated downstream destination (1 = terminal, 2 = console) on the
 * backpressured event at `offset` (and any contiguous following events in the
 * same focus-target and session run) so an intervening focus change cannot
 * discard an already-accepted command suffix while waiting for ring space. */
void input_mark_key_event_dest_at_if_seq(uint32_t offset, uint64_t seq, uint8_t dest);

/* Consume the queued key event at `offset` only if its monotonic sequence
 * matches `seq`, preserving exact FIFO order of skipped events. IRQ-safe. */
void input_consume_key_event_at_if_seq(uint32_t offset, uint64_t seq);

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

/* On-demand drain for stdin readers (terminal_trygetchar / keyboard_trygetchar):
 * drains queued events ONLY when the live desktop compositor is not active
 * (headless mode, early boot, pre-desktop tests), guaranteeing mutual exclusion
 * with the compositor loop. */
int input_drain_key_events_on_demand(void);
