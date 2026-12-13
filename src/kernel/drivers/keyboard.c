/* ============================================================================
 * keyboard.c -- PS/2 Keyboard driver
 *
 * Handles IRQ 1 (interrupt vector 33 after PIC remap).
 * Reads scan codes from port 0x60, translates to ASCII using a
 * US QWERTY lookup table, and pushes characters into a circular buffer.
 *
 * Supports: Shift (left/right), Caps Lock, Ctrl, Alt modifier keys.
 * ============================================================================ */

#include "kernel/drivers/keyboard.h"
#include "kernel/input.h"
#include "kernel/drivers/i8042.h"
#include "kernel/irq.h"
#include "kernel/boot_probe.h"
#include "kernel/drivers/pic.h"
#include "kernel/drivers/ioapic.h"
#include "kernel/acpi.h"
#include "kernel/boot_init.h"
#include "kernel/klog.h"
#include "kernel/ipc/signal.h"
#include "kernel/sched/spinlock.h"
#include "desktop/terminal.h"
#include "desktop/wm.h"

/* --- Port I/O --- */

static inline uint8_t inb(uint16_t port)
{
    uint8_t ret;
    __asm__ volatile ("inb %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}

/* --- Circular input buffer --- */
#define KB_BUFFER_SIZE 256

static char kb_buffer[KB_BUFFER_SIZE];
static volatile uint32_t kb_head = 0;  /* write position (IRQ side) */
static volatile uint32_t kb_tail = 0;  /* read position  (thread side) */

/* Spinlock protecting the ring buffer.
 * Both IRQ-side push and thread-side pop use irqsave/irqrestore so the
 * lock is safe regardless of which context the caller runs in. */
static spinlock_t kb_lock = SPINLOCK_INIT;

/* Set 1 once keyboard_init reaches the success path: i8042 present and the IRQ
 * 1 handler claimed. 0 on the early-exit (no-i8042 / ACPI-reduced) paths and
 * when the claim failed, since keystrokes arrive only through that handler. */
static volatile uint8_t s_kbd_present;

/* Outcome of the last keyboard_init(), for the boot load-status record.
 * Written once by the initialising CPU before the record is taken. */
static int s_kbd_probe_rc = BOOT_PROBE_ABSENT;

static void kb_buffer_push(char c)
{
    /* Called from IRQ context -- use irqsave (IRQs are already off here,
     * so irqrestore will NOT blindly re-enable them). */
    uint64_t flags;
    spin_lock_irqsave(&kb_lock, &flags);
    uint32_t next = (kb_head + 1) % KB_BUFFER_SIZE;
    if (next != kb_tail) {
        kb_buffer[kb_head] = c;
        kb_head = next;
    }
    spin_unlock_irqrestore(&kb_lock, flags);
}

/* --- Modifier key state ---
 * All mutations run under kb_lock (spin_lock_irqsave). g_modifiers is the
 * published combined bitmap (PS/2 OR all active USB HID keyboards), written
 * with __ATOMIC_RELEASE under kb_lock and read lock-free with __ATOMIC_ACQUIRE
 * in input_get_modifiers(). */
/* Explicit decoder state machine for PS/2 Set 1 E1 Pause sequences
 * (E1 1D 45 E1 9D C5). Rejects malformed/truncated bytes by resynchronizing
 * to E1_IDLE and re-processing the unexpected byte normally so a truncated
 * Pause can never swallow a following E0 prefix or modifier release. */
enum kb_e1_state {
    E1_IDLE = 0,
    E1_AFTER_E1,
    E1_EXPECT_45,
    E1_EXPECT_C5
};

static uint16_t g_modifiers = 0;
static uint16_t s_ps2_modifiers = 0;
static uint8_t  s_usb_source_modifiers[KEYBOARD_USB_SOURCE_COUNT];
static uint8_t  capslock_on = 0;
static uint8_t  capslock_held = 0;  /* suppresses CapsLock typematic repeat */
static uint8_t  scrolllock_held = 0;/* suppresses ScrollLock typematic repeat */
static uint8_t  e0_prefix = 0;      /* set when 0xE0 prefix byte received */
static uint8_t  e1_state = E1_IDLE; /* Pause sequence state machine */

#ifdef KERNEL_TESTS
static keyboard_bugcheck_hook_t s_test_bugcheck_hook = (keyboard_bugcheck_hook_t)0;
#endif

static uint16_t kb_publish_modifiers_locked(void)
{
    uint16_t combined = s_ps2_modifiers;
    for (int i = 0; i < KEYBOARD_USB_SOURCE_COUNT; i++)
        combined |= (uint16_t)s_usb_source_modifiers[i];
    combined &= MOD_MASK;
    __atomic_store_n(&g_modifiers, combined, __ATOMIC_RELEASE);
    return combined;
}

uint16_t input_get_modifiers(void)
{
    return __atomic_load_n(&g_modifiers, __ATOMIC_ACQUIRE);
}

int keyboard_usb_update_modifiers(int usb_source, uint8_t hid_modifiers)
{
    uint64_t flags;
    if (usb_source < 0 || usb_source >= KEYBOARD_USB_SOURCE_COUNT)
        return -1;
    spin_lock_irqsave(&kb_lock, &flags);
    if (s_usb_source_modifiers[usb_source] == hid_modifiers) {
        spin_unlock_irqrestore(&kb_lock, flags);
        return 0;
    }
    s_usb_source_modifiers[usb_source] = hid_modifiers;
    (void)kb_publish_modifiers_locked();
    spin_unlock_irqrestore(&kb_lock, flags);
    return 0;
}

int keyboard_usb_source_release(int usb_source)
{
    return keyboard_usb_update_modifiers(usb_source, 0);
}

/* --- Scan code set 1 → ASCII lookup tables (US QWERTY) --- */

/* Normal (unshifted) ASCII for scan codes 0x00-0x58 */
static const char scancode_normal[0x59] = {
    0,    27,  '1', '2', '3', '4', '5', '6',   /* 00-07 */
    '7', '8', '9', '0', '-', '=', '\b', '\t',  /* 08-0F */
    'q', 'w', 'e', 'r', 't', 'y', 'u', 'i',   /* 10-17 */
    'o', 'p', '[', ']', '\n', 0,   'a', 's',   /* 18-1F (1D=LCtrl) */
    'd', 'f', 'g', 'h', 'j', 'k', 'l', ';',   /* 20-27 */
    '\'', '`', 0,   '\\', 'z', 'x', 'c', 'v', /* 28-2F (2A=LShift) */
    'b', 'n', 'm', ',', '.', '/', 0,   '*',    /* 30-37 (36=RShift) */
    0,   ' ', 0,   0,   0,   0,   0,   0,      /* 38-3F (38=LAlt, 3A=CapsLock) */
    0,   0,   0,   0,   0,   0,   0,   '7',    /* 40-47 (F1-F10, NumLock, ScrollLock, KP7) */
    '8', '9', '-', '4', '5', '6', '+', '1',    /* 48-4F */
    '2', '3', '0', '.',  0,   0,   0,   0,     /* 50-57 */
    0,                                           /* 58 */
};

/* Shifted ASCII for scan codes 0x00-0x58 */
static const char scancode_shifted[0x59] = {
    0,    27,  '!', '@', '#', '$', '%', '^',   /* 00-07 */
    '&', '*', '(', ')', '_', '+', '\b', '\t',  /* 08-0F */
    'Q', 'W', 'E', 'R', 'T', 'Y', 'U', 'I',   /* 10-17 */
    'O', 'P', '{', '}', '\n', 0,   'A', 'S',   /* 18-1F */
    'D', 'F', 'G', 'H', 'J', 'K', 'L', ':',   /* 20-27 */
    '"', '~', 0,   '|', 'Z', 'X', 'C', 'V',   /* 28-2F */
    'B', 'N', 'M', '<', '>', '?', 0,   '*',    /* 30-37 */
    0,   ' ', 0,   0,   0,   0,   0,   0,      /* 38-3F */
    0,   0,   0,   0,   0,   0,   0,   '7',    /* 40-47 */
    '8', '9', '-', '4', '5', '6', '+', '1',    /* 48-4F */
    '2', '3', '0', '.',  0,   0,   0,   0,     /* 50-57 */
    0,                                           /* 58 */
};

/* --- USB HID boot-protocol usage -> ASCII (US QWERTY) ---
 * Indexed by HID usage ID 0x00-0x3F (the printable boot-protocol range).
 * Independent of the PS/2 scancode tables and the shift_held latch -- the HID
 * report carries its own modifier byte, so USB keys never mutate the shared
 * PS/2 modifier state. */
#define HID_USAGE_MAX 0x40

static const char hid_normal[HID_USAGE_MAX] = {
    0, 0, 0, 0, 'a', 'b', 'c', 'd',            /* 00-07 (01-03 = rollover/error) */
    'e', 'f', 'g', 'h', 'i', 'j', 'k', 'l',    /* 08-0F */
    'm', 'n', 'o', 'p', 'q', 'r', 's', 't',    /* 10-17 */
    'u', 'v', 'w', 'x', 'y', 'z', '1', '2',    /* 18-1F */
    '3', '4', '5', '6', '7', '8', '9', '0',    /* 20-27 */
    '\n', 27, '\b', '\t', ' ', '-', '=', '[',  /* 28-2F (28=Enter 29=Esc 2A=BS 2B=Tab 2C=Sp) */
    ']', '\\', 0, ';', '\'', '`', ',', '.',    /* 30-37 (32=non-US# skip) */
    '/', 0, 0, 0, 0, 0, 0, 0,                  /* 38-3F (39=CapsLock, 3A+=F-keys) */
};

static const char hid_shifted[HID_USAGE_MAX] = {
    0, 0, 0, 0, 'A', 'B', 'C', 'D',
    'E', 'F', 'G', 'H', 'I', 'J', 'K', 'L',
    'M', 'N', 'O', 'P', 'Q', 'R', 'S', 'T',
    'U', 'V', 'W', 'X', 'Y', 'Z', '!', '@',
    '#', '$', '%', '^', '&', '*', '(', ')',
    '\n', 27, '\b', '\t', ' ', '_', '+', '{',
    '}', '|', 0, ':', '"', '~', '<', '>',
    '?', 0, 0, 0, 0, 0, 0, 0,
};

/* HID boot-protocol modifier byte bits (must match input.h MOD_* 1:1) */
#define HID_MOD_LCTRL   0x01
#define HID_MOD_LSHIFT  0x02
#define HID_MOD_LALT    0x04
#define HID_MOD_LWIN    0x08
#define HID_MOD_RCTRL   0x10
#define HID_MOD_RSHIFT  0x20
#define HID_MOD_RALT    0x40
#define HID_MOD_RWIN    0x80

_Static_assert(HID_MOD_LCTRL  == MOD_LCTRL,  "HID_MOD_LCTRL must match MOD_LCTRL");
_Static_assert(HID_MOD_LSHIFT == MOD_LSHIFT, "HID_MOD_LSHIFT must match MOD_LSHIFT");
_Static_assert(HID_MOD_LALT   == MOD_LALT,   "HID_MOD_LALT must match MOD_LALT");
_Static_assert(HID_MOD_LWIN   == MOD_LWIN,   "HID_MOD_LWIN must match MOD_LWIN");
_Static_assert(HID_MOD_RCTRL  == MOD_RCTRL,  "HID_MOD_RCTRL must match MOD_RCTRL");
_Static_assert(HID_MOD_RSHIFT == MOD_RSHIFT, "HID_MOD_RSHIFT must match MOD_RSHIFT");
_Static_assert(HID_MOD_RALT   == MOD_RALT,   "HID_MOD_RALT must match MOD_RALT");
_Static_assert(HID_MOD_RWIN   == MOD_RWIN,   "HID_MOD_RWIN must match MOD_RWIN");

/* Scan code set 1 constants for modifier and special keys */
#define SC_LSHIFT_PRESS     0x2A
#define SC_LSHIFT_RELEASE   0xAA
#define SC_RSHIFT_PRESS     0x36
#define SC_RSHIFT_RELEASE   0xB6
#define SC_LCTRL_PRESS      0x1D
#define SC_LCTRL_RELEASE    0x9D
#define SC_LALT_PRESS       0x38
#define SC_LALT_RELEASE     0xB8
#define SC_CAPSLOCK_PRESS   0x3A
#define SC_CAPSLOCK_RELEASE 0xBA
#define SC_F4                 0x3E  /* Alt+F4 closes the focused window */
#define SC_SCROLLLOCK_PRESS   0x46  /* Ctrl+ScrollLock x2 crash trigger */
#define SC_SCROLLLOCK_RELEASE 0xC6

/* Extended (0xE0-prefixed) modifier scan codes */
#define SC_E0_RCTRL_PRESS   0x1D
#define SC_E0_RCTRL_RELEASE 0x9D
#define SC_E0_RALT_PRESS    0x38
#define SC_E0_RALT_RELEASE  0xB8
#define SC_E0_LWIN_PRESS    0x5B
#define SC_E0_LWIN_RELEASE  0xDB
#define SC_E0_RWIN_PRESS    0x5C
#define SC_E0_RWIN_RELEASE  0xDC
#define SC_E1_PREFIX        0xE1    /* Pause key prefix (E1 1D 45 E1 9D C5) */

/* Update a PS/2 modifier bit under kb_lock. On press, if the bit is already
 * set (hardware typematic repeat), ignore without re-publishing. */
static void kb_ps2_set_mod_locked(uint16_t bit, int pressed)
{
    if (pressed) {
        if (s_ps2_modifiers & bit)
            return;
        s_ps2_modifiers |= bit;
    } else {
        if (!(s_ps2_modifiers & bit))
            return;
        s_ps2_modifiers &= (uint16_t)~bit;
    }
    (void)kb_publish_modifiers_locked();
}

/* Shared PS/2 Set 1 scancode processor used by both IRQ 1 and
 * keyboard_inject_scancode(). Takes kb_lock only around prefix/modifier state
 * transitions and releases it before invoking external callbacks. */
static void kb_process_scancode(uint8_t scancode, int allow_bugcheck)
{
    uint64_t flags;
    uint16_t mods;
    uint8_t caps;
    int fire_bugcheck = 0;
#ifdef KERNEL_TESTS
    keyboard_bugcheck_hook_t bugcheck_hook = (keyboard_bugcheck_hook_t)0;
#endif
    char c = 0;

    spin_lock_irqsave(&kb_lock, &flags);

    /* Validate E1 Pause sequence (E1 1D 45 E1 9D C5) with an explicit state
     * machine. On mismatch after E1 9D, recover a tentative LCtrl release so a
     * stray E1 can never leave Ctrl latched; on mismatch after E1 1D, NEVER
     * manufacture a held Ctrl from an ambiguous Pause byte (only reset to
     * E1_IDLE and fall through to decode the unexpected byte normally). */
    if (e1_state != E1_IDLE) {
        if (e1_state == E1_AFTER_E1) {
            if (scancode == 0x1D) {
                e1_state = E1_EXPECT_45;
                spin_unlock_irqrestore(&kb_lock, flags);
                return;
            }
            if (scancode == 0x9D) {
                e1_state = E1_EXPECT_C5;
                spin_unlock_irqrestore(&kb_lock, flags);
                return;
            }
            e1_state = E1_IDLE;
        } else if (e1_state == E1_EXPECT_45) {
            e1_state = E1_IDLE;
            if (scancode == 0x45) {
                spin_unlock_irqrestore(&kb_lock, flags);
                return;
            }
            /* Do NOT promote tentative 0x1D to MOD_LCTRL: fall through to
             * decode `scancode` cleanly without manufacturing a held Ctrl. */
        } else { /* E1_EXPECT_C5 */
            e1_state = E1_IDLE;
            if (scancode == 0xC5) {
                spin_unlock_irqrestore(&kb_lock, flags);
                return;
            }
            /* Tentative 0x9D was not followed by 0xC5: recover LCtrl break. */
            kb_ps2_set_mod_locked(MOD_LCTRL, 0);
        }
    }

    if (scancode == SC_E1_PREFIX) {
        e0_prefix = 0;
        e1_state = E1_AFTER_E1;
        spin_unlock_irqrestore(&kb_lock, flags);
        return;
    }

    /* Handle 0xE0 prefix (extended scan codes: RCtrl, RAlt, Win, arrows) */
    if (scancode == I8042_EXTENDED_PREFIX) {
        e0_prefix = 1;
        spin_unlock_irqrestore(&kb_lock, flags);
        return;
    }

    if (e0_prefix) {
        e0_prefix = 0;

        /* Extended modifier keys (press and release). Fake extended shifts
         * (E0 2A/AA, E0 36/B6) and Ctrl+Break (E0 46/C6) fall through to
         * default and are ignored without altering modifiers or triggering
         * bugcheck_keyboard_check(). */
        switch (scancode) {
        case SC_E0_RCTRL_PRESS:
            kb_ps2_set_mod_locked(MOD_RCTRL, 1);
            spin_unlock_irqrestore(&kb_lock, flags);
            return;
        case SC_E0_RCTRL_RELEASE:
            kb_ps2_set_mod_locked(MOD_RCTRL, 0);
            spin_unlock_irqrestore(&kb_lock, flags);
            return;
        case SC_E0_RALT_PRESS:
            kb_ps2_set_mod_locked(MOD_RALT, 1);
            spin_unlock_irqrestore(&kb_lock, flags);
            return;
        case SC_E0_RALT_RELEASE:
            kb_ps2_set_mod_locked(MOD_RALT, 0);
            spin_unlock_irqrestore(&kb_lock, flags);
            return;
        case SC_E0_LWIN_PRESS:
            kb_ps2_set_mod_locked(MOD_LWIN, 1);
            spin_unlock_irqrestore(&kb_lock, flags);
            return;
        case SC_E0_LWIN_RELEASE:
            kb_ps2_set_mod_locked(MOD_LWIN, 0);
            spin_unlock_irqrestore(&kb_lock, flags);
            return;
        case SC_E0_RWIN_PRESS:
            kb_ps2_set_mod_locked(MOD_RWIN, 1);
            spin_unlock_irqrestore(&kb_lock, flags);
            return;
        case SC_E0_RWIN_RELEASE:
            kb_ps2_set_mod_locked(MOD_RWIN, 0);
            spin_unlock_irqrestore(&kb_lock, flags);
            return;
        default:
            break;
        }

        if (!(scancode & I8042_BREAK_CODE)) {
            switch (scancode) {
            case 0x48: c = (char)KEY_UP;    break;
            case 0x50: c = (char)KEY_DOWN;  break;
            case 0x4B: c = (char)KEY_LEFT;  break;
            case 0x4D: c = (char)KEY_RIGHT; break;
            default: break;
            }
        }
        spin_unlock_irqrestore(&kb_lock, flags);

        if (c != 0) {
            if (terminal_is_open())
                terminal_key_input(c);
            else
                kb_buffer_push(c);
        }
        return;
    }

    /* Non-extended modifier key presses and releases (no key repeat) */
    switch (scancode) {
    case SC_LSHIFT_PRESS:
        kb_ps2_set_mod_locked(MOD_LSHIFT, 1);
        spin_unlock_irqrestore(&kb_lock, flags);
        return;
    case SC_LSHIFT_RELEASE:
        kb_ps2_set_mod_locked(MOD_LSHIFT, 0);
        spin_unlock_irqrestore(&kb_lock, flags);
        return;
    case SC_RSHIFT_PRESS:
        kb_ps2_set_mod_locked(MOD_RSHIFT, 1);
        spin_unlock_irqrestore(&kb_lock, flags);
        return;
    case SC_RSHIFT_RELEASE:
        kb_ps2_set_mod_locked(MOD_RSHIFT, 0);
        spin_unlock_irqrestore(&kb_lock, flags);
        return;
    case SC_LCTRL_PRESS:
        kb_ps2_set_mod_locked(MOD_LCTRL, 1);
        spin_unlock_irqrestore(&kb_lock, flags);
        return;
    case SC_LCTRL_RELEASE:
        kb_ps2_set_mod_locked(MOD_LCTRL, 0);
        spin_unlock_irqrestore(&kb_lock, flags);
        return;
    case SC_LALT_PRESS:
        kb_ps2_set_mod_locked(MOD_LALT, 1);
        spin_unlock_irqrestore(&kb_lock, flags);
        return;
    case SC_LALT_RELEASE:
        kb_ps2_set_mod_locked(MOD_LALT, 0);
        spin_unlock_irqrestore(&kb_lock, flags);
        return;
    case SC_CAPSLOCK_PRESS:
        if (!capslock_held) {
            capslock_held = 1;
            capslock_on = !capslock_on;
        }
        spin_unlock_irqrestore(&kb_lock, flags);
        return;
    case SC_CAPSLOCK_RELEASE:
        capslock_held = 0;
        spin_unlock_irqrestore(&kb_lock, flags);
        return;
    case SC_SCROLLLOCK_PRESS:
        if (!scrolllock_held) {
            scrolllock_held = 1;
            if (allow_bugcheck && (g_modifiers & MOD_CTRL)) {
                fire_bugcheck = 1;
#ifdef KERNEL_TESTS
                bugcheck_hook = s_test_bugcheck_hook;
#endif
            }
        }
        spin_unlock_irqrestore(&kb_lock, flags);
        if (fire_bugcheck) {
#ifdef KERNEL_TESTS
            if (bugcheck_hook) {
                bugcheck_hook(SC_SCROLLLOCK_PRESS, 1);
                return;
            }
#endif
            {
                extern void bugcheck_keyboard_check(uint8_t sc, int ctrl);
                bugcheck_keyboard_check(SC_SCROLLLOCK_PRESS, 1);
            }
        }
        return;
    case SC_SCROLLLOCK_RELEASE:
        scrolllock_held = 0;
        spin_unlock_irqrestore(&kb_lock, flags);
        return;
    default:
        break;
    }

    mods = g_modifiers;
    caps = capslock_on;
    spin_unlock_irqrestore(&kb_lock, flags);

    /* Alt+F4: close the focused window. Trap before the release/range
     * filter so a one-shot Alt+F4 press fires exactly once (the press
     * goes through; the matching 0xBE release falls through and is
     * swallowed by the release check below). F4's scancode_normal[]
     * entry is 0, so allowing it past the filter would produce no char;
     * handling it here keeps the key out of the terminal input ring
     * too. */
    if ((mods & MOD_ALT) && scancode == SC_F4) {
        wm_close_focused_window();
        return;
    }

    /* Ignore key releases (bit 7 set) */
    if (scancode & I8042_BREAK_CODE)
        return;

    /* Ignore out-of-range scan codes */
    if (scancode >= 0x59)
        return;

    /* Look up the character */
    if (mods & MOD_SHIFT)
        c = scancode_shifted[scancode];
    else
        c = scancode_normal[scancode];

    /* Apply Caps Lock (only affects a-z / A-Z) */
    if (caps && c >= 'a' && c <= 'z')
        c -= 32;   /* to uppercase */
    else if (caps && c >= 'A' && c <= 'Z')
        c += 32;   /* Shift+CapsLock = lowercase */

    /* Handle Ctrl+letter (produce control codes 1-26) */
    if ((mods & MOD_CTRL) && c >= 'a' && c <= 'z')
        c = (char)(c - 'a' + 1);
    else if ((mods & MOD_CTRL) && c >= 'A' && c <= 'Z')
        c = (char)(c - 'A' + 1);

    /* Ctrl+C (char code 3): dispatch SIGINT to foreground task */
    if (c == 3) {
        signal_ctrl_c();
        return;
    }

    /* Push printable/control characters into the appropriate buffer */
    if (c != 0) {
        if (terminal_is_open())
            terminal_key_input(c);
        else
            kb_buffer_push(c);
    }
}

/* --- IRQ 1 handler (via irq_register API) --- */
static void keyboard_irq_callback(uint8_t vector, void *ctx)
{
    uint8_t scancode;

    (void)vector;
    (void)ctx;

    /* Read the scan code from the keyboard data port */
    scancode = inb(I8042_DATA_PORT);

    kb_process_scancode(scancode, 1);

    /* EOI handled by irq_dispatch_wrapper */
}

void keyboard_init(void)
{
    POST16(0xD502);

    /* Gate: never touch 0x60/0x64 unless an i8042 is actually present.
     * - Hardware-reduced ACPI is the reliable "no legacy fixed hardware"
     *   signal -- hard-skip without probing.
     * - Otherwise the FADT IAPC_BOOT_ARCH.8042 bit is unreliable (QEMU WHPX
     *   reports 0 for a working emulated i8042), so the authoritative test is
     *   a direct port-0x64 probe: 0xFF = floating bus = no controller. The
     *   probe runs unconditionally (not only when acpi_has_8042() is false),
     *   so a no/short-FADT box with no i8042 is still skipped before any I/O. */
    if (acpi_hw_reduced()) {
        klog(LOG_INFO, "input", "PS/2 keyboard: skipped (ACPI hardware-reduced -- no i8042)");
        s_kbd_probe_rc = BOOT_PROBE_ABSENT;
        return;
    }
    {
        uint8_t probe = inb(I8042_STATUS_PORT);
        if (!i8042_status_says_present(probe)) {
            klog(LOG_INFO, "input", "PS/2 keyboard: skipped (no i8042 -- port 0x64 reads 0xFF)");
            s_kbd_probe_rc = BOOT_PROBE_ABSENT;
            return;
        }
        if (!acpi_has_8042())
            klog(LOG_INFO, "input", "PS/2 keyboard: FADT says no i8042 but port probe OK (0x%x)",
                 (uint32_t)probe);
    }

    /* Flush any pending data in the keyboard buffer.
     * Timeout prevents infinite loop on platforms without an i8042
     * controller where port 0x64 returns 0xFF. */
    {
        uint32_t timeout = 1024;
        while ((inb(I8042_STATUS_PORT) & I8042_STATUS_OBF) && --timeout)
            inb(I8042_DATA_PORT);
    }

    /* Register keyboard via GSI-based routing (IOAPIC handles vector
     * allocation). Keystrokes reach kb_buffer only through this handler, so a
     * failed claim leaves a controller that cannot deliver input: FAILED. */
    {
        int irq_ok;

        if (ioapic_available())
            irq_ok = irq_request_gsi(ioapic_isa_to_gsi(IRQ_KEYBOARD),
                                     keyboard_irq_callback, (void *)0,
                                     "ps2_kbd") != 0;
        else
            irq_ok = irq_register(33, keyboard_irq_callback, (void *)0,
                                  "ps2_kbd") == IRQ_OK;
        if (!irq_ok) {
            klog(LOG_ERROR, "input",
                 "PS/2 keyboard: IRQ %u could not be claimed -- device unusable",
                 (uint64_t)IRQ_KEYBOARD);
            s_kbd_probe_rc = BOOT_PROBE_FAILED;
            return;
        }
        if (!ioapic_available())
            pic_unmask_irq(IRQ_KEYBOARD);
    }

    /* OK means the i8042 answered and the keystroke path is bound. Whether a
     * keyboard is plugged into it is not probed: a device command such as
     * GETID can confuse translated laptop keyboards (Linux skips it there via
     * atkbd_skip_getid), so an empty keyboard port is indistinguishable here,
     * as it is to Linux. */
    s_kbd_probe_rc = BOOT_PROBE_OK;
    s_kbd_present = 1;
    klog(LOG_INFO, "input", "PS/2 keyboard initialized (US QWERTY, IRQ %u)",
         ioapic_available() ? (uint32_t)ioapic_isa_to_gsi(IRQ_KEYBOARD)
                            : (uint32_t)IRQ_KEYBOARD);
}

int keyboard_is_present(void)
{
    return s_kbd_present ? 1 : 0;
}

int keyboard_probe_result(void)
{
    return s_kbd_probe_rc;
}

char keyboard_getchar(void)
{
    char c;
    uint64_t flags;

    /* Block until a character is available */
    for (;;) {
        spin_lock_irqsave(&kb_lock, &flags);
        if (kb_head != kb_tail) break;
        spin_unlock_irqrestore(&kb_lock, flags);
        __asm__ volatile("hlt");   /* sleep until next interrupt */
    }
    c = kb_buffer[kb_tail];
    kb_tail = (kb_tail + 1) % KB_BUFFER_SIZE;
    spin_unlock_irqrestore(&kb_lock, flags);
    return c;
}

char keyboard_trygetchar(void)
{
    char c;
    uint64_t flags;

    spin_lock_irqsave(&kb_lock, &flags);
    if (kb_head == kb_tail) {
        spin_unlock_irqrestore(&kb_lock, flags);
        return 0;
    }
    c = kb_buffer[kb_tail];
    kb_tail = (kb_tail + 1) % KB_BUFFER_SIZE;
    spin_unlock_irqrestore(&kb_lock, flags);
    return c;
}

char keyboard_scancode_ascii(uint8_t scancode)
{
    if (scancode >= sizeof(scancode_normal))
        return 0;
    return scancode_normal[scancode];
}

void keyboard_inject_scancode(uint8_t scancode)
{
    kb_process_scancode(scancode, 0);
}

#ifdef KERNEL_TESTS
void keyboard_test_set_bugcheck_hook(keyboard_bugcheck_hook_t hook)
{
    uint64_t flags;
    spin_lock_irqsave(&kb_lock, &flags);
    s_test_bugcheck_hook = hook;
    spin_unlock_irqrestore(&kb_lock, flags);
}

void keyboard_test_inject_irq_scancode(uint8_t scancode)
{
    kb_process_scancode(scancode, 1);
}
#endif

/* Inject one newly-pressed USB HID boot-protocol key. Combines the report's
 * modifier byte with the global combined modifier bitmap (PS/2 OR all active
 * USB keyboards) so holding a modifier on any keyboard applies symmetrically to
 * characters typed on any other keyboard, while standalone callers passing
 * hid_modifiers directly still get their report's modifiers even when no
 * persistent slot was updated. Routes to the same Ctrl-C signal / terminal /
 * kb_buffer path as the PS/2 driver. ISR-context-safe. */
void keyboard_inject_hid_key(uint8_t usage, uint8_t hid_modifiers)
{
    char c;
    uint64_t flags;
    uint16_t effective_mods;
    uint8_t caps;
    int shift, ctrl;

    /* Caps Lock (HID usage 0x39) toggles the shared latch on each press, like
     * the PS/2 path; it produces no character. */
    if (usage == 0x39) {
        spin_lock_irqsave(&kb_lock, &flags);
        capslock_on = !capslock_on;
        spin_unlock_irqrestore(&kb_lock, flags);
        return;
    }

    if (usage >= HID_USAGE_MAX)
        return;

    /* Snapshot combined modifiers and CapsLock together under kb_lock. */
    spin_lock_irqsave(&kb_lock, &flags);
    effective_mods = ((uint16_t)hid_modifiers | g_modifiers) & MOD_MASK;
    caps = capslock_on;
    spin_unlock_irqrestore(&kb_lock, flags);

    shift = (effective_mods & MOD_SHIFT) ? 1 : 0;
    ctrl  = (effective_mods & MOD_CTRL) ? 1 : 0;

    c = shift ? hid_shifted[usage] : hid_normal[usage];
    if (c == 0)
        return;

    if (caps && c >= 'a' && c <= 'z') c = (char)(c - 32);
    else if (caps && c >= 'A' && c <= 'Z') c = (char)(c + 32);

    if (ctrl && c >= 'a' && c <= 'z') c = (char)(c - 'a' + 1);
    else if (ctrl && c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 1);

    if (c == 3) { signal_ctrl_c(); return; }

    if (terminal_is_open())
        terminal_key_input(c);
    else
        kb_buffer_push(c);
}

void keyboard_reset_state(void)
{
    /* Single critical section over the buffer indices AND every modifier /
     * prefix scalar (both PS/2 and per-device USB HID slots). Splitting them
     * would be racy against IRQ1 or the xHCI tick-ISR poller. */
    uint64_t flags;
    spin_lock_irqsave(&kb_lock, &flags);
    kb_head         = 0;
    kb_tail         = 0;
    s_ps2_modifiers = 0;
    for (int i = 0; i < KEYBOARD_USB_SOURCE_COUNT; i++)
        s_usb_source_modifiers[i] = 0;
    __atomic_store_n(&g_modifiers, 0u, __ATOMIC_RELEASE);
    capslock_on     = 0;
    capslock_held   = 0;
    scrolllock_held = 0;
    e0_prefix       = 0;
    e1_state        = E1_IDLE;
    spin_unlock_irqrestore(&kb_lock, flags);
}
