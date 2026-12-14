/* ============================================================================
 * keyboard.h -- PS/2 Keyboard driver
 *
 * Handles IRQ 1, translates scan codes to ASCII (US QWERTY layout),
 * supports Shift, Caps Lock, Ctrl, Alt modifiers.
 * ============================================================================ */

#pragma once

#include "kernel/types.h"

/* Console fallback circular input buffer size (1023 usable slots, > KEY_EVENT_QUEUE_SIZE). */
#define KB_BUFFER_SIZE 1024

/* Special key codes (non-ASCII, returned by keyboard_getchar) */
#define KEY_NONE       0
#define KEY_ESCAPE     27
#define KEY_BACKSPACE  '\b'
#define KEY_TAB        '\t'
#define KEY_ENTER      '\n'

/* Arrow keys (non-ASCII, use high values) */
#define KEY_UP         0x80
#define KEY_DOWN       0x81
#define KEY_LEFT       0x82
#define KEY_RIGHT      0x83

/* Initialize the PS/2 keyboard driver (registers IRQ 1) */
void keyboard_init(void);

/* 1 if the PS/2 keyboard init reached the success path (i8042 present and IRQ
 * 1 claimed), 0 on an early-exit (no i8042 / ACPI hardware-reduced) or a
 * failed IRQ claim. For the input diag summary. */
int keyboard_is_present(void);

/* enum boot_probe_result of the last keyboard_init(): OK (i8042 present and
 * IRQ 1 claimed), ABSENT (no i8042, or ACPI hardware-reduced), FAILED (i8042
 * present but IRQ 1 could not be claimed). A keyboard device is not probed, so
 * an i8042 with an empty keyboard port reads OK. */
int keyboard_probe_result(void);

/* Blocking read: waits until a character is available, returns ASCII */
char keyboard_getchar(void);

/* Non-blocking read: returns character or 0 if buffer empty */
char keyboard_trygetchar(void);

/* Returns 1 if an overflow-damaged console line still has queued prefix or
 * cancellation bytes waiting for dispatch (e.g. contended dispatcher), so
 * shared stdin wrappers (syscall.c / nt_syscall.c) can defer serial fallback
 * until FIFO console recovery completes. IRQ-safe. */
int keyboard_console_recovery_pending(void);

/* Push a character into the console fallback ring buffer (used by
 * input_dispatch() when no WM window or terminal is open). IRQ-safe.
 * Returns 1 if inserted, 0 if dropped (c == 0 or buffer full). */
int keyboard_console_push(char c);

/* Clear unread bytes from the console fallback ring buffer (used on
 * degraded-console to terminal-window handover so fallback bytes are not
 * stranded across the stdin switch). IRQ-safe. */
void keyboard_console_clear(void);

/* Inject a PS/2-style scan code (used by Hyper-V synthetic keyboard).
 * Processes modifiers, lookup tables, and pushes into the ring buffer
 * exactly as if the scan code came from the PS/2 IRQ handler. */
void keyboard_inject_scancode(uint8_t scancode);

/* Unshifted US QWERTY ASCII for a scan code set 1 MAKE code, 0 when it has
 * none. Pure. The boot confirmation prompt's own small decode is tested
 * against it so the two maps cannot drift. */
char keyboard_scancode_ascii(uint8_t scancode);

/* Inject one newly-pressed USB HID boot-protocol key (usage ID + the report's
 * modifier byte). Combines `hid_modifiers` with the global combined modifier
 * bitmap (PS/2 OR all active USB keyboards) so modifiers held on any keyboard
 * apply symmetrically to characters typed on any other keyboard; standalone
 * callers with a clean modifier state still get report-only translation via
 * `hid_modifiers`. Routes to the same Ctrl-C / terminal / kb_buffer path so
 * keyboard_trygetchar() is source-blind. Caller filters error/rollover usages
 * (0x01-0x03). */
void keyboard_inject_hid_key(uint8_t usage, uint8_t hid_modifiers);

/* Maximum concurrent USB HID keyboard sources tracked for modifier state.
 * Mirrors MOUSE_USB_SOURCE_COUNT; xhci_dev.c pins XHCI_MAX_DEVICES <= this. */
#define KEYBOARD_USB_SOURCE_COUNT 64

/* Publish the current USB HID boot-protocol modifier byte for one USB keyboard
 * slot (0..KEYBOARD_USB_SOURCE_COUNT-1). Called on every valid HID keyboard
 * report (including modifier-only and release reports) so input_get_modifiers()
 * combines USB and PS/2 keyboards cleanly. Returns 0 on success, -1 if
 * usb_source is out of range. ISR-safe. */
int keyboard_usb_update_modifiers(int usb_source, uint8_t hid_modifiers);

/* Clear the modifier state for a disconnected / stopped USB keyboard slot.
 * Returns 0 on success, -1 if usb_source is out of range. ISR-safe. */
int keyboard_usb_source_release(int usb_source);

/* Reset all latched keyboard state: ring buffer plus every modifier
 * (PS/2 and USB HID shift / ctrl / alt / win / capslock) and any pending
 * 0xE0/0xE1 prefix. Used by test infrastructure between injection sequences so
 * a stuck modifier or orphan prefix from a prior test cannot contaminate the
 * next one. Safe to call at any time; does not touch hardware registers. */
void keyboard_reset_state(void);

#ifdef KERNEL_TESTS
typedef void (*keyboard_bugcheck_hook_t)(uint8_t scancode, int ctrl_held);

/* Redirect the IRQ-path bugcheck_keyboard_check() call to a test hook (pass
 * NULL to restore the real handler). */
void keyboard_test_set_bugcheck_hook(keyboard_bugcheck_hook_t hook);

/* Inject a PS/2 Set 1 scancode through the IRQ-equivalent path (including
 * the bugcheck_keyboard_check() trigger check). */
void keyboard_test_inject_irq_scancode(uint8_t scancode);
#endif
