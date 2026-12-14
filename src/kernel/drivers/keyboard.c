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
#include "kernel/ipc/pgroup.h"
#include "kernel/ipc/signal.h"
#include "kernel/sched/spinlock.h"
#include "desktop/controls.h"
#include "desktop/terminal.h"
#include "desktop/wm.h"

/* --- Port I/O --- */

static inline uint8_t inb(uint16_t port)
{
    uint8_t ret;
    __asm__ volatile ("inb %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}

/* --- Circular input buffer (KB_BUFFER_SIZE defined in keyboard.h) --- */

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

static uint32_t kb_buffer_free_space(void)
{
    uint64_t flags;
    uint32_t used;
    spin_lock_irqsave(&kb_lock, &flags);
    used = (kb_head - kb_tail + KB_BUFFER_SIZE) % KB_BUFFER_SIZE;
    spin_unlock_irqrestore(&kb_lock, flags);
    return (uint32_t)(KB_BUFFER_SIZE - 1u) - used;
}

static int kb_buffer_push(char c)
{
    /* Called from IRQ context -- use irqsave (IRQs are already off here,
     * so irqrestore will NOT blindly re-enable them). */
    uint64_t flags;
    int inserted = 0;
    spin_lock_irqsave(&kb_lock, &flags);
    uint32_t next = (kb_head + 1) % KB_BUFFER_SIZE;
    if (next != kb_tail) {
        kb_buffer[kb_head] = c;
        kb_head = next;
        inserted = 1;
    }
    spin_unlock_irqrestore(&kb_lock, flags);
    return inserted;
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

/* USB HID boot-protocol usage (0x00-0x3F) -> Set 1 make scancode.
 * Covers alphanumerics, Enter/Esc/Backspace/Tab/Space, punctuation, and
 * F1-F6 (including 0x3D -> 0x3E F4 for Alt+F4). Arrows (0x4F-0x52) are
 * handled explicitly with extended=1 in keyboard_inject_hid_key(). */
static const uint8_t hid_usage_to_set1[HID_USAGE_MAX] = {
    0x00, 0x00, 0x00, 0x00, 0x1E, 0x30, 0x2E, 0x20, /* 00-07: _,_,_,_,a,b,c,d */
    0x12, 0x21, 0x22, 0x23, 0x17, 0x24, 0x25, 0x26, /* 08-0F: e,f,g,h,i,j,k,l */
    0x32, 0x31, 0x18, 0x19, 0x10, 0x13, 0x1F, 0x14, /* 10-17: m,n,o,p,q,r,s,t */
    0x16, 0x2F, 0x11, 0x2D, 0x15, 0x2C, 0x02, 0x03, /* 18-1F: u,v,w,x,y,z,1,2 */
    0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B, /* 20-27: 3,4,5,6,7,8,9,0 */
    0x1C, 0x01, 0x0E, 0x0F, 0x39, 0x0C, 0x0D, 0x1A, /* 28-2F: Ret,Esc,BS,Tab,Sp,-,=,[ */
    0x1B, 0x2B, 0x00, 0x27, 0x28, 0x29, 0x33, 0x34, /* 30-37: ],\,_,;,',`,,., */
    0x35, 0x3A, 0x3B, 0x3C, 0x3D, 0x3E, 0x3F, 0x40, /* 38-3F: /,Caps,F1..F6 */
};

/* --- IRQ-safe key event queue --- */
/* KEY_EVENT_QUEUE_SIZE is defined in include/kernel/input.h (512 slots). */

struct queued_key_event {
    struct key_event ev;
    uint8_t          has_target;
    uint8_t          captured_live;
    uint8_t          has_focused_ctrl;
    uint8_t          counts_as_shell_char;
    int32_t          target_window;
    uint32_t         target_gen;
    uint32_t         target_focus_rev;
    uint32_t         term_session_gen;
    uint64_t         damage_seq;
};

static struct queued_key_event s_key_evt_ring[KEY_EVENT_QUEUE_SIZE];
static uint32_t                s_key_evt_head = 0;
static uint32_t                s_key_evt_tail = 0;
static uint32_t                s_key_evt_count = 0;
static uint32_t                s_key_evt_shell_chars = 0;
static uint32_t                s_key_evt_drops = 0;
/* Per-destination command-line damage state:
 *   0 = clean
 *   1 = damaged (overflow dropped a byte; drop further non-terminators and
 *       convert the next terminator/Ctrl+C to 0x03)
 *   2 = cancellation in flight (0x03 admitted; cleared to 0 ONLY upon
 *       confirmed downstream insertion, or reverted to 1 if dropped). */
#define SHELL_RES_HELD           0x01u
#define SHELL_RES_TERM_CANCEL    0x02u
#define SHELL_RES_CONSOLE_CANCEL 0x04u
static uint8_t                 s_term_line_damaged = 0;
static uint32_t                s_term_damage_gen = 0;
static uint64_t                s_term_damage_seq = 0;
static uint64_t                s_term_cleared_seq = 0;
static uint8_t                 s_console_line_damaged = 0;
static uint8_t                 s_console_contended_cancel_sent = 0;
static uint32_t                s_console_damage_gen = 0;
static uint64_t                s_console_damage_seq = 0;
static uint64_t                s_console_cleared_seq = 0;
static spinlock_t              s_key_evt_lock = SPINLOCK_INIT;

int input_push_key_event(const struct key_event *ev)
{
    uint64_t flags;
    int32_t target_window = -1;
    uint32_t target_gen = 0;
    uint32_t target_focus_rev = 0;
    uint32_t term_session_gen = 0;

    uint8_t captured_live = (uint8_t)(input_is_live_desktop() != 0);
    uint8_t has_focused_ctrl = 0;
    uint8_t counts_as_shell_char = 0;
    int is_live_term = 0;
    int live_fallback = 0;
    int targets_term = 0;
    int targets_console = 0;

    if (!ev)
        return -1;

    /* Capture focused window handle, generation, input-focus revision, and
     * terminal input session generation at ingestion. Compute live terminal
     * match and degraded fallback once per event, and only query the control
     * registry when routing or non-live reclamation actually needs it. */
    wm_snapshot_focused_target(&target_window, &target_gen, &target_focus_rev);
    term_session_gen = terminal_get_input_session_gen();
    if (captured_live) {
        if (target_window >= 0)
            is_live_term = terminal_matches_window((int)target_window, target_gen);
        if (!is_live_term && ev->pressed && ev->ascii != 0)
            live_fallback = terminal_needs_console_fallback();
    }
    if (target_window >= 0) {
        int need_ctrl = !captured_live ||
                        (!is_live_term && ev->pressed &&
                         ((ev->extended && ev->scancode == 0x53u) || live_fallback));
        if (need_ctrl && ctrl_has_focused_control((int)target_window))
            has_focused_ctrl = 1u;
    }

    if (ev->pressed && ev->ascii != 0) {
        targets_term = captured_live
            ? is_live_term
            : (!has_focused_ctrl && terminal_is_open());
        targets_console = captured_live
            ? (live_fallback && (target_window < 0 || !has_focused_ctrl))
            : (!has_focused_ctrl && !terminal_is_open());
        if (targets_term || targets_console)
            counts_as_shell_char = 1u;
    }

    spin_lock_irqsave(&s_key_evt_lock, &flags);
    {
        /* Reserve the upper half of the queue (256 slots) for character-
         * producing press events, Alt+F4, and actionable focused-control
         * Delete presses in BOTH headless and live modes so disposable releases
         * and unhandled function keys cannot displace meaningful input. */
        int is_char_press = (ev->pressed && ev->ascii != 0);
        int is_alt_f4 = (ev->pressed && !ev->extended &&
                         (ev->modifiers & MOD_ALT) && ev->scancode == 0x3Eu);
        int is_ctrl_del = (ev->pressed && ev->extended &&
                           ev->scancode == 0x53u && has_focused_ctrl);
        if (!is_char_press && !is_alt_f4 && !is_ctrl_del &&
            s_key_evt_count >= (KEY_EVENT_QUEUE_SIZE / 2u)) {
            s_key_evt_drops++;
            spin_unlock_irqrestore(&s_key_evt_lock, flags);
            return -1;
        }
    }
    {
        struct key_event queued_ev = *ev;
        uint8_t *line_damaged = targets_term ? &s_term_line_damaged : &s_console_line_damaged;
        uint32_t *damage_gen  = targets_term ? &s_term_damage_gen   : &s_console_damage_gen;
        uint64_t *damage_seq  = targets_term ? &s_term_damage_seq   : &s_console_damage_seq;
        int clear_damage_on_admit = 0;

        if (counts_as_shell_char && *line_damaged == 1u &&
            *damage_gen == term_session_gen) {
            if (queued_ev.ascii != '\n' && queued_ev.ascii != '\r' &&
                queued_ev.ascii != 3) {
                /* Drop further bytes of an already-damaged command line until
                 * its terminator or Ctrl+C arrives. */
                s_key_evt_drops++;
                spin_unlock_irqrestore(&s_key_evt_lock, flags);
                return -1;
            }
            /* Convert terminator/cancellation of a damaged line to Ctrl+C
             * (0x03) and keep damage protection active until confirmed
             * downstream delivery. */
            queued_ev.ascii = 3;
            clear_damage_on_admit = 1;
        }
        if (counts_as_shell_char) {
            /* Synchronize downstream free-space check with s_key_evt_shell_chars
             * under s_key_evt_lock (lock order: s_key_evt_lock -> ring lock). */
            uint32_t free_space = targets_term
                ? terminal_input_free_space()
                : kb_buffer_free_space();
            if (s_key_evt_shell_chars >= free_space) {
                if (*line_damaged != 1u || *damage_gen != term_session_gen)
                    (*damage_seq)++;
                *line_damaged = 1u;
                *damage_gen   = term_session_gen;
                s_key_evt_drops++;
                spin_unlock_irqrestore(&s_key_evt_lock, flags);
                return -1;
            }
        }
        if (s_key_evt_count >= KEY_EVENT_QUEUE_SIZE) {
            if (counts_as_shell_char) {
                if (*line_damaged != 1u || *damage_gen != term_session_gen)
                    (*damage_seq)++;
                *line_damaged = 1u;
                *damage_gen   = term_session_gen;
            }
            s_key_evt_drops++;
            spin_unlock_irqrestore(&s_key_evt_lock, flags);
            return -1;
        }
        if (clear_damage_on_admit) {
            *line_damaged = 2u; /* CANCEL_IN_FLIGHT until confirmed delivery */
            counts_as_shell_char |= targets_term
                ? SHELL_RES_TERM_CANCEL
                : SHELL_RES_CONSOLE_CANCEL;
        }
        s_key_evt_ring[s_key_evt_head].ev                   = queued_ev;
        s_key_evt_ring[s_key_evt_head].has_target           = 1u;
        s_key_evt_ring[s_key_evt_head].captured_live        = captured_live;
        s_key_evt_ring[s_key_evt_head].has_focused_ctrl     = has_focused_ctrl;
        s_key_evt_ring[s_key_evt_head].counts_as_shell_char = counts_as_shell_char;
        s_key_evt_ring[s_key_evt_head].target_window        = target_window;
        s_key_evt_ring[s_key_evt_head].target_gen           = target_gen;
        s_key_evt_ring[s_key_evt_head].target_focus_rev     = target_focus_rev;
        s_key_evt_ring[s_key_evt_head].term_session_gen     = term_session_gen;
        s_key_evt_ring[s_key_evt_head].damage_seq           = counts_as_shell_char ? *damage_seq : 0u;
        s_key_evt_head = (s_key_evt_head + 1u) % KEY_EVENT_QUEUE_SIZE;
        s_key_evt_count++;
        if (counts_as_shell_char)
            s_key_evt_shell_chars++;
    }
    spin_unlock_irqrestore(&s_key_evt_lock, flags);
    return 0;
}

int input_pop_key_event_targeted(struct key_event *out,
                                 uint8_t *out_has_target,
                                 uint8_t *out_captured_live,
                                 uint8_t *out_counts_as_shell_char,
                                 int32_t *out_target_window,
                                 uint32_t *out_target_gen,
                                 uint32_t *out_focus_rev,
                                 uint32_t *out_term_session_gen,
                                 uint64_t *out_damage_seq)
{
    uint64_t flags;
    uint8_t was_shell_char;

    if (!out)
        return 0;

    spin_lock_irqsave(&s_key_evt_lock, &flags);
    if (s_key_evt_count == 0) {
        spin_unlock_irqrestore(&s_key_evt_lock, flags);
        return 0;
    }
    *out = s_key_evt_ring[s_key_evt_tail].ev;
    was_shell_char = s_key_evt_ring[s_key_evt_tail].counts_as_shell_char;
    if (out_has_target)
        *out_has_target = s_key_evt_ring[s_key_evt_tail].has_target;
    if (out_captured_live)
        *out_captured_live = s_key_evt_ring[s_key_evt_tail].captured_live;
    if (out_counts_as_shell_char) {
        /* Caller holds the reservation until delivery completes, then calls
         * input_release_shell_char_reservation(). */
        *out_counts_as_shell_char = was_shell_char;
    } else if ((was_shell_char & SHELL_RES_HELD) && s_key_evt_shell_chars > 0u) {
        s_key_evt_shell_chars--;
    }
    if (out_target_window)
        *out_target_window = s_key_evt_ring[s_key_evt_tail].target_window;
    if (out_target_gen)
        *out_target_gen = s_key_evt_ring[s_key_evt_tail].target_gen;
    if (out_focus_rev)
        *out_focus_rev = s_key_evt_ring[s_key_evt_tail].target_focus_rev;
    if (out_term_session_gen)
        *out_term_session_gen = s_key_evt_ring[s_key_evt_tail].term_session_gen;
    if (out_damage_seq)
        *out_damage_seq = s_key_evt_ring[s_key_evt_tail].damage_seq;
    s_key_evt_tail = (s_key_evt_tail + 1u) % KEY_EVENT_QUEUE_SIZE;
    s_key_evt_count--;
    spin_unlock_irqrestore(&s_key_evt_lock, flags);
    return 1;
}

void input_release_shell_char_reservation(uint8_t res_flags, uint64_t damage_seq)
{
    uint64_t flags;
    spin_lock_irqsave(&s_key_evt_lock, &flags);
    if ((res_flags & SHELL_RES_HELD) && s_key_evt_shell_chars > 0u)
        s_key_evt_shell_chars--;
    if ((res_flags & SHELL_RES_TERM_CANCEL) && s_term_line_damaged == 2u &&
        damage_seq == s_term_damage_seq)
        s_term_line_damaged = 1u;
    if ((res_flags & SHELL_RES_CONSOLE_CANCEL) && s_console_line_damaged == 2u &&
        damage_seq == s_console_damage_seq)
        s_console_line_damaged = 1u;
    spin_unlock_irqrestore(&s_key_evt_lock, flags);
}

int input_deliver_terminal_char_reserved(char c, uint8_t res_flags, uint64_t damage_seq)
{
    uint64_t flags;
    int rc = 0;
    (void)res_flags;
    spin_lock_irqsave(&s_key_evt_lock, &flags);
    if ((int64_t)(damage_seq - s_term_cleared_seq) > 0) {
        /* Overflow epoch damage_seq has not yet been confirmed cancelled:
         * suppress non-terminators and convert the next terminator/Ctrl+C to
         * 0x03, advancing s_term_cleared_seq only up to damage_seq on success. */
        if (c == '\n' || c == '\r' || c == 3) {
            rc = terminal_key_input((char)3);
            if (rc) {
                s_term_cleared_seq = damage_seq;
                if (s_term_cleared_seq == s_term_damage_seq)
                    s_term_line_damaged = 0u;
            } else if (s_term_line_damaged == 2u &&
                       damage_seq == s_term_damage_seq) {
                s_term_line_damaged = 1u;
            }
        }
    } else {
        rc = terminal_key_input(c);
    }
    if (s_key_evt_shell_chars > 0u)
        s_key_evt_shell_chars--;
    spin_unlock_irqrestore(&s_key_evt_lock, flags);
    return rc;
}

int input_deliver_console_char_reserved(char c, uint8_t res_flags, uint64_t damage_seq)
{
    uint64_t flags;
    int rc = 0;
    (void)res_flags;
    spin_lock_irqsave(&s_key_evt_lock, &flags);
    if ((int64_t)(damage_seq - s_console_cleared_seq) > 0) {
        if (c == '\n' || c == '\r' || c == 3) {
            rc = keyboard_console_push((char)3);
            if (rc) {
                s_console_cleared_seq = damage_seq;
                if (s_console_cleared_seq == s_console_damage_seq)
                    s_console_line_damaged = 0u;
            } else if (s_console_line_damaged == 2u &&
                       damage_seq == s_console_damage_seq) {
                s_console_line_damaged = 1u;
            }
        }
    } else {
        rc = keyboard_console_push(c);
    }
    if (s_key_evt_shell_chars > 0u)
        s_key_evt_shell_chars--;
    spin_unlock_irqrestore(&s_key_evt_lock, flags);
    return rc;
}

void input_reclaim_stale_terminal_events(uint32_t valid_term_session_gen)
{
    uint64_t flags;
    uint32_t i, kept = 0, dropped_shell_chars = 0;

    spin_lock_irqsave(&s_key_evt_lock, &flags);
    for (i = 0; i < s_key_evt_count; i++) {
        uint32_t src = (s_key_evt_tail + i) % KEY_EVENT_QUEUE_SIZE;
        struct queued_key_event e = s_key_evt_ring[src];
        int keep = (e.term_session_gen == valid_term_session_gen);
        if (!keep && e.has_target && e.target_window >= 0 &&
            !terminal_matches_window((int)e.target_window, e.target_gen) &&
            (e.captured_live || e.has_focused_ctrl)) {
            keep = 1;
        }
        if (keep) {
            uint32_t dst = (s_key_evt_tail + kept) % KEY_EVENT_QUEUE_SIZE;
            if (dst != src)
                s_key_evt_ring[dst] = e;
            kept++;
        } else if (e.counts_as_shell_char) {
            dropped_shell_chars++;
        }
    }
    s_key_evt_head = (s_key_evt_tail + kept) % KEY_EVENT_QUEUE_SIZE;
    s_key_evt_count = kept;
    /* Subtract only reservations belonging to discarded queued entries so
     * in-flight popped reservations held by an active drain are preserved. */
    if (s_key_evt_shell_chars >= dropped_shell_chars)
        s_key_evt_shell_chars -= dropped_shell_chars;
    else
        s_key_evt_shell_chars = 0u;
    if (s_term_line_damaged && s_term_damage_gen != valid_term_session_gen) {
        s_term_line_damaged = 0u;
        s_term_cleared_seq = s_term_damage_seq;
    }
    if (s_console_line_damaged && s_console_damage_gen != valid_term_session_gen) {
        s_console_line_damaged = 0u;
        s_console_cleared_seq = s_console_damage_seq;
    }
    spin_unlock_irqrestore(&s_key_evt_lock, flags);
}

int input_pop_key_event(struct key_event *out)
{
    return input_pop_key_event_targeted(out, (uint8_t *)0, (uint8_t *)0,
                                        (uint8_t *)0,
                                        (int32_t *)0, (uint32_t *)0,
                                        (uint32_t *)0, (uint32_t *)0,
                                        (uint64_t *)0);
}

uint32_t input_key_queue_pending(void)
{
    uint64_t flags;
    uint32_t count;

    spin_lock_irqsave(&s_key_evt_lock, &flags);
    count = s_key_evt_count;
    spin_unlock_irqrestore(&s_key_evt_lock, flags);
    return count;
}

uint32_t input_key_queue_drops(void)
{
    uint64_t flags;
    uint32_t drops;

    spin_lock_irqsave(&s_key_evt_lock, &flags);
    drops = s_key_evt_drops;
    spin_unlock_irqrestore(&s_key_evt_lock, flags);
    return drops;
}

void input_key_queue_reset(void)
{
    uint64_t flags;

    spin_lock_irqsave(&s_key_evt_lock, &flags);
    s_key_evt_head  = 0;
    s_key_evt_tail  = 0;
    s_key_evt_count = 0;
    s_key_evt_shell_chars = 0;
    s_key_evt_drops = 0;
    s_term_line_damaged = 0;
    s_term_damage_gen = 0;
    s_term_damage_seq = 0;
    s_term_cleared_seq = 0;
    s_console_line_damaged = 0;
    s_console_contended_cancel_sent = 0;
    s_console_damage_gen = 0;
    s_console_damage_seq = 0;
    s_console_cleared_seq = 0;
    spin_unlock_irqrestore(&s_key_evt_lock, flags);
}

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
        mods = g_modifiers;
        spin_unlock_irqrestore(&kb_lock, flags);

        /* Push extended key event (make or break) onto the key event queue.
         * Fake extended shifts (E0 2A/AA, E0 36/B6) and Ctrl+Break (E0 46/C6)
         * still carry extended=1 and ascii=0 so they never false-trigger
         * non-extended handlers or leak characters. */
        {
            struct key_event ev;
            ev.scancode  = (uint8_t)(scancode & 0x7Fu);
            ev.ascii     = c;
            ev.modifiers = mods;
            ev.pressed   = (scancode & I8042_BREAK_CODE) ? 0u : 1u;
            ev.extended  = 1u;
            (void)input_push_key_event(&ev);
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

    /* Alt+F4: close the focused window. Snapshot the target window handle and
     * generation at ingestion (IRQ-safe) so a mouse click before the event
     * queue drains cannot redirect Alt+F4 onto a different window. */
    if ((mods & MOD_ALT) && scancode == SC_F4) {
        wm_close_focused_window();
        return;
    }

    /* Key releases (bit 7 set): emit a break key_event (ascii=0, pressed=0) */
    if (scancode & I8042_BREAK_CODE) {
        uint8_t make_sc = (uint8_t)(scancode & 0x7Fu);
        if (make_sc < 0x59u) {
            struct key_event ev;
            ev.scancode  = make_sc;
            ev.ascii     = 0;
            ev.modifiers = mods;
            ev.pressed   = 0u;
            ev.extended  = 0u;
            (void)input_push_key_event(&ev);
        }
        return;
    }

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

    /* Ctrl+C (char code 3): if a foreground process group owns the console,
     * dispatch SIGINT immediately at ingestion so a foreground-group change
     * before queue drain cannot misroute it. Otherwise (e.g. cmd.exe readline),
     * enqueue ascii=3 in FIFO order so the focused shell cancels its line. */
    if (c == 3) {
        uint32_t fg_pgid = 0u;
        if (pgroup_foreground_snapshot(&fg_pgid)) {
            signal_send_group(fg_pgid, SIGINT);
            return;
        }
    }

    /* Push structured key_event into the IRQ-safe event queue for unified
     * dispatch via input_dispatch(). */
    {
        struct key_event ev;
        ev.scancode  = scancode;
        ev.ascii     = c;
        ev.modifiers = mods;
        ev.pressed   = 1u;
        ev.extended  = 0u;
        (void)input_push_key_event(&ev);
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

    /* Block until a character is available */
    for (;;) {
        c = keyboard_trygetchar();
        if (c != 0)
            return c;
        __asm__ volatile("hlt");   /* sleep until next interrupt */
    }
}

char keyboard_trygetchar(void)
{
    char c;
    uint64_t flags;

    /* Drain queued keyboard events on demand ONLY when the live desktop
     * compositor is not active (early boot, headless mode, pre-desktop tests). */
    input_drain_key_events_on_demand();

    /* Lock order: s_key_evt_lock -> kb_lock. If the console ring is empty while
     * an overflow-damaged console line remains uncancelled:
     * - If queued shell events (accepted prefix bytes or a pending 0x03 cancel)
     *   are still waiting in s_key_evt_ring (e.g. live degraded mode before
     *   the next compositor frame), attempt a non-blocking drain in FIFO order
     *   (input_try_drain_key_events() never spins and never alters IF, so an
     *   IF=0 syscall reader can never deadlock on a preempted dispatcher).
     * - After ANY drain outcome (including 0 or -1 when a competing dispatcher
     *   already ran), re-check kb_buffer FIRST so pushed prefix/cancel bytes
     *   are always returned in FIFO order; emit synthetic 0x03 ONLY when
     *   kb_buffer is empty AND s_key_evt_shell_chars == 0. */
    {
        int tried_drain = 0;
        for (;;) {
            int need_drain = 0;
            spin_lock_irqsave(&s_key_evt_lock, &flags);
            spin_lock(&kb_lock);
            if (kb_head != kb_tail) {
                c = kb_buffer[kb_tail];
                kb_tail = (kb_tail + 1) % KB_BUFFER_SIZE;
                s_console_contended_cancel_sent = 0u;
                spin_unlock(&kb_lock);
                spin_unlock_irqrestore(&s_key_evt_lock, flags);
                return c;
            }
            spin_unlock(&kb_lock);
            if ((int64_t)(s_console_damage_seq - s_console_cleared_seq) > 0) {
                if (s_key_evt_shell_chars == 0u) {
                    s_console_cleared_seq = s_console_damage_seq;
                    s_console_line_damaged = 0u;
                    s_console_contended_cancel_sent = 0u;
                    spin_unlock_irqrestore(&s_key_evt_lock, flags);
                    return (char)3;
                }
                if (!tried_drain) {
                    need_drain = 1;
                } else if (!s_console_contended_cancel_sent) {
                    /* Contended with a preempted dispatcher: cancel the
                     * already-read prefix in readline() BEFORE returning 0
                     * to serial fallback, without advancing cleared_seq so
                     * any in-flight bytes still cancel after they drain. */
                    s_console_contended_cancel_sent = 1u;
                    spin_unlock_irqrestore(&s_key_evt_lock, flags);
                    return (char)3;
                }
            }
            spin_unlock_irqrestore(&s_key_evt_lock, flags);
            if (!need_drain)
                return 0;
            tried_drain = 1;
            (void)input_try_drain_key_events();
        }
    }
}

int keyboard_console_push(char c)
{
    if (c != 0)
        return kb_buffer_push(c);
    return 0;
}

void keyboard_console_clear(void)
{
    uint64_t flags;
    spin_lock_irqsave(&s_key_evt_lock, &flags);
    s_console_line_damaged = 0u;
    s_console_contended_cancel_sent = 0u;
    s_console_cleared_seq = s_console_damage_seq;
    spin_unlock_irqrestore(&s_key_evt_lock, flags);
    spin_lock_irqsave(&kb_lock, &flags);
    kb_head = 0;
    kb_tail = 0;
    spin_unlock_irqrestore(&kb_lock, flags);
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
    char c = 0;
    uint8_t sc = 0;
    uint8_t ext = 0;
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

    /* Snapshot combined modifiers and CapsLock together under kb_lock. */
    spin_lock_irqsave(&kb_lock, &flags);
    effective_mods = ((uint16_t)hid_modifiers | g_modifiers) & MOD_MASK;
    caps = capslock_on;
    spin_unlock_irqrestore(&kb_lock, flags);

    shift = (effective_mods & MOD_SHIFT) ? 1 : 0;
    ctrl  = (effective_mods & MOD_CTRL) ? 1 : 0;

    if (usage < HID_USAGE_MAX) {
        sc = hid_usage_to_set1[usage];
        c  = shift ? hid_shifted[usage] : hid_normal[usage];
    } else {
        /* USB HID function keys F7-F12, PrintScreen, navigation/Delete, and
         * arrow keys mapped to Set 1 scancodes + extended flag for producer
         * parity with PS/2. */
        switch (usage) {
        case 0x40: sc = 0x41; ext = 0u; break; /* F7 */
        case 0x41: sc = 0x42; ext = 0u; break; /* F8 */
        case 0x42: sc = 0x43; ext = 0u; break; /* F9 */
        case 0x43: sc = 0x44; ext = 0u; break; /* F10 */
        case 0x44: sc = 0x57; ext = 0u; break; /* F11 */
        case 0x45: sc = 0x58; ext = 0u; break; /* F12 */
        case 0x46: sc = 0x37; ext = 1u; break; /* PrintScreen (E0 37) */
        case 0x49: sc = 0x52; ext = 1u; break; /* Insert */
        case 0x4A: sc = 0x47; ext = 1u; break; /* Home */
        case 0x4B: sc = 0x49; ext = 1u; break; /* PageUp */
        case 0x4C: sc = 0x53; ext = 1u; break; /* Delete (translated for controls only) */
        case 0x4D: sc = 0x4F; ext = 1u; break; /* End */
        case 0x4E: sc = 0x51; ext = 1u; break; /* PageDown */
        case 0x4F: sc = 0x4D; ext = 1u; c = (char)KEY_RIGHT; break;
        case 0x50: sc = 0x4B; ext = 1u; c = (char)KEY_LEFT;  break;
        case 0x51: sc = 0x50; ext = 1u; c = (char)KEY_DOWN;  break;
        case 0x52: sc = 0x48; ext = 1u; c = (char)KEY_UP;    break;
        default: return;
        }
    }

    /* USB Alt+F4: snapshot target window handle + generation at ingestion */
    if ((effective_mods & MOD_ALT) && !ext && sc == SC_F4) {
        wm_close_focused_window();
        return;
    }

    if (c == 0 && sc == 0)
        return;

    if (caps && c >= 'a' && c <= 'z') c = (char)(c - 32);
    else if (caps && c >= 'A' && c <= 'Z') c = (char)(c + 32);

    if (ctrl && c >= 'a' && c <= 'z') c = (char)(c - 'a' + 1);
    else if (ctrl && c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 1);

    /* Immediate IRQ-safe SIGINT on Ctrl+C when a foreground process group is
     * active; otherwise enqueue ascii=3 in FIFO order for focused shell
     * cancellation (matches PS/2 path). */
    if (c == 3) {
        uint32_t fg_pgid = 0u;
        if (pgroup_foreground_snapshot(&fg_pgid)) {
            signal_send_group(fg_pgid, SIGINT);
            return;
        }
    }

    {
        struct key_event ev;
        ev.scancode  = sc;
        ev.ascii     = c;
        ev.modifiers = effective_mods;
        ev.pressed   = 1u;
        ev.extended  = ext;
        (void)input_push_key_event(&ev);
    }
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
    input_key_queue_reset();
}
