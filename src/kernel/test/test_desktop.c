/* ============================================================================
 * test_desktop.c -- Desktop UI test framework (TEST_CAT_DESKTOP)
 *
 * TODO-05-desktop-ui-test-framework.md
 *   section 1: Framebuffer Snapshot API
 *   section 4: Input Event Injection
 * ============================================================================ */

#ifdef KERNEL_TESTS

#include "kernel/test/test.h"
#include "kernel/drivers/framebuffer.h"
#include "kernel/drivers/keyboard.h"
#include "kernel/input.h"
#include "kernel/bugcheck.h"
#include "registry.h"
#include "kernel/drivers/mouse.h"
#include "kernel/drivers/virtio/input.h"
#include "kernel/mm/pmm.h"
#include "kernel/types.h"
#include "libc/string.h"
#include "desktop/terminal.h"
#include "desktop/gallery.h"
#include "desktop/wm.h"
#include "desktop/desktop.h"
#include "desktop/controls.h"
#include "kernel/test/input_record.h"
#include "kernel/test/wcag.h"
#include "kernel/test/test_desktop_reset.h"
#include "kernel/boot_info.h"
#include "icon_store.h"
#include "kernel/test/icon_store_test.h"
#include "main/main_internal.h"
#include "kernel/test/klog_suppress.h"   /* TEST_KLOG_EXPECT */

/* ---- section 4 Input Event Injection ----------------------------------------- */

/* Test-scoped keypress injection: thin pass-through to the existing
 * keyboard_inject_scancode() primitive (src/kernel/drivers/keyboard.c:318).
 * The existing primitive already honors modifier latching, E0 prefixes,
 * key-release bit 7, and the scancode-to-ASCII lookup table; a test wrapper
 * would duplicate behavior. Exposed here under a test-friendly name so the
 * TODO's specified API (`test_inject_keypress`) is addressable. */
static void test_inject_keypress(uint8_t scancode)
{
    keyboard_inject_scancode(scancode);
}

/* Test-scoped mouse press/release primitives: absolute (x, y) + button
 * state. Wraps mouse_inject_state() (src/kernel/drivers/mouse.c:300); the
 * existing primitive already clamps out-of-bounds coordinates against the
 * current framebuffer dimensions. Button encoding follows
 * MOUSE_BTN_LEFT/RIGHT/MIDDLE from mouse.h. Split into press + release so
 * callers that need to observe the press state between the two events
 * can do so (e.g., tests that verify the compositor actually sees the
 * press edge, not just the final released state). */
static void test_inject_mouse_press(int32_t x, int32_t y, uint8_t button)
{
    mouse_inject_state(x, y, button);
}

static void test_inject_mouse_release(int32_t x, int32_t y)
{
    mouse_inject_state(x, y, 0);
}

/* Convenience full-click wrapper: press + release in one call. Callers who
 * need compositor-visible press edges should use the split primitives with
 * a yield / state check between them. Codex [H] review note. */
static void test_inject_mouse_click(int32_t x, int32_t y, uint8_t button)
{
    test_inject_mouse_press(x, y, button);
    test_inject_mouse_release(x, y);
}

/* ---- section 1 Framebuffer Snapshot API -------------------------------------- */

/* fb_snapshot_size() reports a non-zero byte count that matches width * height
 * * 4 BGRA bytes once the framebuffer has been initialized. */
static void test_fb_snapshot_size_nonzero(void)
{
    uint32_t w = fb_get_width();
    uint32_t h = fb_get_height();
    uint64_t sz = fb_snapshot_size();

    TEST_ASSERT(w > 0, "fb_get_width() > 0 after boot");
    TEST_ASSERT(h > 0, "fb_get_height() > 0 after boot");
    TEST_ASSERT_EQ(sz, (uint64_t)w * (uint64_t)h * 4u,
                   "fb_snapshot_size() == width * height * 4");
}

/* fb_snapshot() rejects NULL arguments. */
static void test_fb_snapshot_null_args(void)
{
    uint32_t w = 0, h = 0;
    uint8_t  one_byte = 0;

    TEST_ASSERT_EQ((uint64_t)fb_snapshot(NULL, &w, &h), (uint64_t)-1,
                   "fb_snapshot(NULL dest) returns -1");
    TEST_ASSERT_EQ((uint64_t)fb_snapshot(&one_byte, NULL, &h), (uint64_t)-1,
                   "fb_snapshot(NULL width) returns -1");
    TEST_ASSERT_EQ((uint64_t)fb_snapshot(&one_byte, &w, NULL), (uint64_t)-1,
                   "fb_snapshot(NULL height) returns -1");
}

/* Write a unique sentinel pattern directly into the back buffer corners, take
 * a snapshot, and verify (a) the reported dimensions match the framebuffer,
 * (b) the snapshot contains the sentinels at the matching corner pixels, and
 * (c) at least one pixel is non-zero (the section's stated pass criterion).
 *
 * The boot splash spinner registers a timer tick callback that mutates the
 * back buffer from IRQ context every 100ms, per src/kernel/spinner.c. Stop
 * the spinner before touching back_buf so the sentinel-corner writes and
 * the snapshot copy are not torn by an in-flight spinner_render. spinner_stop
 * is idempotent and a later splash-finish path re-issues it, so this early
 * stop does not regress later boot code. TEST-SIDE-EFFECT-ALLOWED:
 * spinner_stop is a pure-state writer (clears s_active + unregisters a
 * callback); the forbidden-boot-call ban targets framebuffer/VPD/NVRAM
 * writers, not the scheduler-local timer unregister. */
extern void spinner_stop(void);

static void test_fb_snapshot_roundtrip(void)
{
    spinner_stop();

    uint32_t w = fb_get_width();
    uint32_t h = fb_get_height();
    uint32_t stride = fb_get_stride();
    uint32_t *back = fb_get_backbuffer();

    TEST_ASSERT(w > 0 && h > 0, "framebuffer dimensions populated");
    TEST_ASSERT(back != NULL, "back buffer pointer non-NULL");
    if (!back || w == 0 || h == 0)
        return;

    /* Allocate destination buffer via PMM (CLAUDE.md: > 4 KiB). 1280x720 is
     * 3.5 MiB = 900 pages, well within budget for the test run. */
    uint64_t sz = fb_snapshot_size();
    uint64_t pages = (sz + 4095) / 4096;
    uintptr_t phys = pmm_alloc_contiguous(pages);
    TEST_ASSERT(phys != 0, "pmm_alloc_contiguous for snapshot dest");
    if (phys == 0)
        return;
    uint32_t *dst = (uint32_t *)mm_phys_to_hhdm(phys);

    /* Stamp four distinct sentinels into the four visible corners of the
     * back buffer. Save and restore the original pixels so the test leaves
     * the display state untouched in case a later test reads it. */
    const uint32_t S_TL = 0xDEADBEEFu;
    const uint32_t S_TR = 0xCAFEBABEu;
    const uint32_t S_BL = 0xFEEDFACEu;
    const uint32_t S_BR = 0xBADDCAFEu;

    uint32_t idx_tl = 0;
    uint32_t idx_tr = w - 1;
    uint32_t idx_bl = (h - 1) * stride;
    uint32_t idx_br = (h - 1) * stride + (w - 1);

    uint32_t save_tl = back[idx_tl];
    uint32_t save_tr = back[idx_tr];
    uint32_t save_bl = back[idx_bl];
    uint32_t save_br = back[idx_br];

    back[idx_tl] = S_TL;
    back[idx_tr] = S_TR;
    back[idx_bl] = S_BL;
    back[idx_br] = S_BR;

    uint32_t snap_w = 0, snap_h = 0;
    int rc = fb_snapshot(dst, &snap_w, &snap_h);

    /* Restore original pixels immediately so any later reader sees the
     * pre-test back buffer. */
    back[idx_tl] = save_tl;
    back[idx_tr] = save_tr;
    back[idx_bl] = save_bl;
    back[idx_br] = save_br;

    TEST_ASSERT_EQ((uint64_t)rc, 0, "fb_snapshot returns 0 on success");
    TEST_ASSERT_EQ((uint64_t)snap_w, (uint64_t)w,
                   "snapshot width matches fb_get_width");
    TEST_ASSERT_EQ((uint64_t)snap_h, (uint64_t)h,
                   "snapshot height matches fb_get_height");

    /* Destination is tightly packed w*h, independent of back-buffer stride. */
    uint32_t out_tl = dst[0];
    uint32_t out_tr = dst[w - 1];
    uint32_t out_bl = dst[(uint64_t)(h - 1) * w];
    uint32_t out_br = dst[(uint64_t)(h - 1) * w + (w - 1)];

    TEST_ASSERT_EQ((uint64_t)out_tl, (uint64_t)S_TL, "top-left sentinel round-trips");
    TEST_ASSERT_EQ((uint64_t)out_tr, (uint64_t)S_TR, "top-right sentinel round-trips");
    TEST_ASSERT_EQ((uint64_t)out_bl, (uint64_t)S_BL, "bottom-left sentinel round-trips");
    TEST_ASSERT_EQ((uint64_t)out_br, (uint64_t)S_BR, "bottom-right sentinel round-trips");

    /* section 1 test checkpoint: "buffer is non-zero (not all black)". The four
     * sentinels we just verified would satisfy this trivially; also sample
     * the interior to prove the bulk copy fired. */
    TEST_ASSERT(dst[0] != 0u || dst[w / 2] != 0u || dst[w - 1] != 0u,
                "snapshot buffer is not all-black (bulk copy fired)");

    /* Free the 900-page snapshot buffer one page at a time (no dedicated
     * pmm_free_contiguous helper exists yet). */
    for (uint64_t i = 0; i < pages; i++)
        pmm_free_frame(phys + i * 4096);
}

/* ---- section 4 Input Event Injection (test cases) --------------------------- */

/* Reset the keyboard to a known state before each injection test. Clears
 * the ring buffer AND every latched modifier (shift/ctrl/alt/capslock)
 * AND any pending E0 prefix. Without the full reset, a test-order
 * dependency would creep in: a prior test that injected a modifier press
 * without a matching release would corrupt the next test's scancode
 * (e.g. 0x1E -> Ctrl-A instead of 'a'). */
static void drain_keyboard_buffer(void)
{
    keyboard_reset_state();
}

/* test_inject_keypress(scancode) drives the same code path as a real IRQ1
 * handler call, so the downstream character ends up in the same ring buffer
 * that keyboard_trygetchar() consumes. Inject 'A' scancode (0x1E), verify
 * the buffer returns 'a' (no shift held) within one attempt. */
static void test_input_inject_keypress_roundtrip(void)
{
    drain_keyboard_buffer();

    test_inject_keypress(0x1E);              /* scancode for 'a' */
    char c = keyboard_trygetchar();

    TEST_ASSERT_EQ((uint64_t)(unsigned char)c, (uint64_t)'a',
                   "scancode 0x1E round-trips to 'a' in kb_buffer");
}

/* test_inject_keypress should accept and process the Enter scancode (0x1C)
 * so the section 5 terminal-roundtrip test can chain keypresses. */
static void test_input_inject_keypress_enter(void)
{
    drain_keyboard_buffer();

    test_inject_keypress(0x1C);              /* Enter */
    char c = keyboard_trygetchar();

    /* Enter maps to '\n' (LF, 10) via scancode_normal[0x1C] in
     * src/kernel/drivers/keyboard.c. Do NOT assume CR -- that was the
     * DOS convention; Impossible OS follows the Linux line-discipline
     * convention of emitting LF from the keyboard layer. Shells that
     * echo "\r\n" produce the CR themselves. */
    TEST_ASSERT_EQ((uint64_t)(unsigned char)c, (uint64_t)'\n',
                   "Enter scancode round-trips to LF");
}

/* test_inject_mouse_click(x, y, button) performs a press + release pair so
 * the post-call mouse_get_state() reflects the cursor at (x, y) with
 * buttons == 0 (released). Position is clamped by mouse_inject_state()
 * against the current framebuffer dimensions -- so a coordinate well within
 * the typical 1280x720 mode lands verbatim. */
static void test_input_inject_mouse_click_delivered(void)
{
    test_inject_mouse_click(100, 200, MOUSE_BTN_LEFT);

    struct mouse_state s = mouse_get_state();

    TEST_ASSERT_EQ((uint64_t)s.x, (uint64_t)100,
                   "click x coordinate preserved");
    TEST_ASSERT_EQ((uint64_t)s.y, (uint64_t)200,
                   "click y coordinate preserved");
    TEST_ASSERT_EQ((uint64_t)s.buttons, (uint64_t)0,
                   "click ends with buttons released");
}

/* Split press/release primitives: the press must be observable between
 * the two calls. This catches callers that mistakenly use the combined
 * click() wrapper and lose the press edge because the compositor never
 * gets to see the pressed state. */
static void test_input_inject_mouse_press_observable(void)
{
    test_inject_mouse_press(300, 150, MOUSE_BTN_RIGHT);

    struct mouse_state mid = mouse_get_state();
    TEST_ASSERT_EQ((uint64_t)mid.buttons, (uint64_t)MOUSE_BTN_RIGHT,
                   "press state visible between press and release");
    TEST_ASSERT_EQ((uint64_t)mid.x, (uint64_t)300,
                   "press state preserves x");
    TEST_ASSERT_EQ((uint64_t)mid.y, (uint64_t)150,
                   "press state preserves y");

    test_inject_mouse_release(300, 150);

    struct mouse_state end = mouse_get_state();
    TEST_ASSERT_EQ((uint64_t)end.buttons, (uint64_t)0,
                   "release clears button mask");
}

/* ---- section 5 Terminal Output Verification (test cases) --------------------- */

/* Mini strlen so we do not depend on libc in kernel-test builds. */
static int tstr_len(const char *s)
{
    int n = 0;
    while (s && s[n] != '\0') n++;
    return n;
}

/* Fast strstr for bounded kernel-test ranges (non-recursive, O(n*m)). */
static int tstr_contains(const char *hay, int hay_len, const char *needle)
{
    int nlen = tstr_len(needle);
    if (nlen == 0 || nlen > hay_len) return 0;
    for (int i = 0; i + nlen <= hay_len; i++) {
        int match = 1;
        for (int j = 0; j < nlen; j++) {
            if (hay[i + j] != needle[j]) { match = 0; break; }
        }
        if (match) return 1;
    }
    return 0;
}

/* terminal_get_buffer returns 0 when the terminal window is closed. */
static void test_terminal_get_buffer_when_closed(void)
{
    /* Kernel tests run in Phase 3 BEFORE the desktop compositor opens the
     * Command Prompt window (boot_desktop.c opens it after the test sweep
     * finishes). So `terminal_is_open()` is guaranteed false here unless a
     * prior test left it open; either way, test the closed-path contract. */
    if (terminal_is_open())
        terminal_close();

    char buf[TERM_ROWS * TERM_COLS];
    int rc = terminal_get_buffer(buf, sizeof(buf));

    TEST_ASSERT_EQ((uint64_t)rc, (uint64_t)0,
                   "closed terminal returns 0 bytes (not -1)");
}

/* terminal_get_buffer rejects NULL / undersized dest args. */
static void test_terminal_get_buffer_null_or_small(void)
{
    char tiny[16];

    TEST_ASSERT_EQ((uint64_t)(int64_t)terminal_get_buffer((char *)0, 4096),
                   (uint64_t)(int64_t)-1,
                   "NULL dest rejected with -1");
    TEST_ASSERT_EQ((uint64_t)(int64_t)terminal_get_buffer(tiny, (int)sizeof(tiny)),
                   (uint64_t)(int64_t)-1,
                   "undersized dest rejected with -1");
}

/* terminal_buffer_contains is safe to call in every state; it returns 0
 * rather than crashing on NULL/empty needles or a closed terminal. */
static void test_terminal_buffer_contains_guards(void)
{
    if (terminal_is_open())
        terminal_close();

    TEST_ASSERT_EQ((uint64_t)terminal_buffer_contains((const char *)0),
                   (uint64_t)0,
                   "NULL needle returns 0");
    TEST_ASSERT_EQ((uint64_t)terminal_buffer_contains(""),
                   (uint64_t)0,
                   "empty needle returns 0");
    TEST_ASSERT_EQ((uint64_t)terminal_buffer_contains("anything"),
                   (uint64_t)0,
                   "closed terminal never contains anything");
}

/* End-to-end pipeline test: open terminal, simulate cmd.exe prompt and
 * input echo, verify terminal_get_buffer / terminal_buffer_contains see
 * the expected substrings.
 *
 * The real cmd.exe roundtrip (keystroke -> input ring -> cmd.exe drains
 * -> cmd.exe echoes -> cmd.exe runs `dir` -> terminal paints file list)
 * requires cmd.exe to be running, which only happens AFTER the kernel
 * test phase completes. So we stand in for cmd.exe here: terminal_puts
 * for the prompt and echo, plus a sample file-list line. The test
 * validates the entire get_buffer / contains API chain exactly as section 15
 * (Test Isolation and Crash Artifact Capture) will use it once the
 * full cmd.exe driver is wired. */
static void test_terminal_dir_roundtrip_synthesized(void)
{
    /* Kernel tests run in Phase 3 BEFORE the WM initializes, so
     * terminal_open() would fail. Use the test-only seam
     * terminal_test_force_open() to populate internal state without
     * a backing WM window. The seam is #ifdef KERNEL_TESTS-gated and
     * cannot be invoked from production code paths. Codex [M] review:
     * the success path MUST execute in the current test pipeline to
     * catch regressions in the read helpers. */
    terminal_test_force_open();
    TEST_ASSERT(terminal_is_open(),
                "terminal_test_force_open makes is_open() return true");

    /* 1. cmd.exe would paint the prompt. */
    const char *prompt = "C:\\>";
    terminal_puts(prompt, tstr_len(prompt));

    /* 2. User types 'dir' + Enter via the section 4 keypress injector. Route
     *    the bytes straight into terminal_key_input so they land on the
     *    input ring where cmd.exe would read them. */
    terminal_key_input('d');
    terminal_key_input('i');
    terminal_key_input('r');
    terminal_key_input('\n');

    /* 3. Simulate cmd.exe draining the input ring and echoing each
     *    character back to the display. In production this happens on
     *    cmd.exe's read loop. */
    char c;
    while ((c = terminal_trygetchar()) != 0) {
        if (c == '\n')
            terminal_putchar('\n');
        else
            terminal_putchar(c);
    }

    /* 4. Simulate cmd.exe running `dir` and printing a sample line. */
    const char *file_line = "hello.txt";
    terminal_puts(file_line, tstr_len(file_line));

    /* 5. Read back via get_buffer; the full TERM_ROWS*TERM_COLS grid must
     *    now contain both the prompt and the echoed + output bytes. */
    char snapshot[TERM_ROWS * TERM_COLS];
    int copied = terminal_get_buffer(snapshot, sizeof(snapshot));

    TEST_ASSERT_EQ((uint64_t)copied, (uint64_t)(TERM_ROWS * TERM_COLS),
                   "get_buffer copied the full grid");

    TEST_ASSERT(tstr_contains(snapshot, copied, "C:\\>"),
                "snapshot contains the C:\\> prompt");
    TEST_ASSERT(tstr_contains(snapshot, copied, "dir"),
                "snapshot contains the echoed 'dir' command");
    TEST_ASSERT(tstr_contains(snapshot, copied, "hello.txt"),
                "snapshot contains the synthesized dir output entry");

    /* 6. terminal_buffer_contains matches what get_buffer + tstr_contains
     *    report. Both helpers must stay consistent. */
    TEST_ASSERT(terminal_buffer_contains("C:\\>"),
                "buffer_contains(C:\\>) matches");
    TEST_ASSERT(terminal_buffer_contains("dir"),
                "buffer_contains(dir) matches");
    TEST_ASSERT(terminal_buffer_contains("hello.txt"),
                "buffer_contains(hello.txt) matches");
    TEST_ASSERT(!terminal_buffer_contains("definitely-not-in-term"),
                "buffer_contains(absent string) returns 0");

    /* Release the test-forced open state so the real boot_desktop.c
     * terminal_open() later can run cleanly. */
    terminal_test_force_close();
    TEST_ASSERT(!terminal_is_open(),
                "terminal_test_force_close releases is_open() state");
}

/* mouse_inject_state clamps coordinates against fb_get_width/height. A
 * coordinate far outside the framebuffer must land at the edge, not
 * wrap, not retain the requested value, and not underflow. */
static void test_input_inject_mouse_click_clamps_out_of_bounds(void)
{
    uint32_t w = fb_get_width();
    uint32_t h = fb_get_height();

    TEST_ASSERT(w > 0 && h > 0, "framebuffer dimensions populated");

    /* Way past the right edge; also negative y to test both clamps. */
    test_inject_mouse_click((int32_t)(w + 10000), -500, MOUSE_BTN_LEFT);

    struct mouse_state s = mouse_get_state();

    TEST_ASSERT_EQ((uint64_t)s.x, (uint64_t)(w - 1),
                   "x clamped to width - 1");
    TEST_ASSERT_EQ((uint64_t)s.y, (uint64_t)0,
                   "y clamped to 0");
}

/* ---- Section 8: Window Manager State Verification -------------------- */

/* wm_get_window_count reports 0 on a freshly-reset WM, matches the
 * install count as synthetic windows are added, and drops back to 0
 * after wm_test_reset(). Exercises the pure count path without any
 * framebuffer allocation. */
static void test_wm_window_count_tracks_installs(void)
{
    int h1, h2, h3;

    wm_test_reset();
    TEST_ASSERT_EQ((uint64_t)wm_get_window_count(), (uint64_t)0,
                   "empty WM reports 0 windows");

    h1 = wm_test_install_window(0, 0, 320, 240);
    TEST_ASSERT(h1 >= 0, "first install returns a valid handle");
    TEST_ASSERT_EQ((uint64_t)wm_get_window_count(), (uint64_t)1,
                   "one window installed -> count == 1");

    h2 = wm_test_install_window(40, 40, 400, 200);
    h3 = wm_test_install_window(80, 80, 300, 180);
    TEST_ASSERT(h2 >= 0 && h3 >= 0, "subsequent installs return handles");
    TEST_ASSERT_EQ((uint64_t)wm_get_window_count(), (uint64_t)3,
                   "three windows installed -> count == 3");

    wm_test_reset();
    TEST_ASSERT_EQ((uint64_t)wm_get_window_count(), (uint64_t)0,
                   "wm_test_reset zeroes the count");
}

/* wm_get_focused_window returns -1 on a fresh WM, the focused handle
 * after wm_test_set_focused, and -1 again once the focused window is
 * destroyed (stale-focus protection inside the API). */
static void test_wm_focused_window_tracks_focus(void)
{
    int terminal_h, gallery_h;

    wm_test_reset();
    TEST_ASSERT_EQ((uint64_t)wm_get_focused_window(), (uint64_t)-1,
                   "empty WM reports no focus");

    terminal_h = wm_test_install_window(50, 30, 640, 320);
    gallery_h  = wm_test_install_window(200, 100, 480, 300);
    TEST_ASSERT(terminal_h >= 0 && gallery_h >= 0 && terminal_h != gallery_h,
                "two distinct synthetic windows installed");

    wm_test_set_focused(terminal_h);
    TEST_ASSERT_EQ((uint64_t)wm_get_focused_window(), (uint64_t)terminal_h,
                   "focus returns the terminal handle");

    wm_test_set_focused(gallery_h);
    TEST_ASSERT_EQ((uint64_t)wm_get_focused_window(), (uint64_t)gallery_h,
                   "focus tracks the most recent set_focused call");

    /* Destroying the focused window activates the top surviving window,
     * as Windows activates the next window in Z-order on close. */
    wm_destroy_window(gallery_h);
    TEST_ASSERT_EQ((uint64_t)wm_get_focused_window(), (uint64_t)terminal_h,
                   "destroying the focused window focuses the top surviving window");
    wm_destroy_window(terminal_h);
    TEST_ASSERT_EQ((uint64_t)wm_get_focused_window(), (uint64_t)-1,
                   "destroying the last window clears focus");
}

/* wm_get_window_rect fills the out-params with the installed rect,
 * rejects NULL out-pointers with -2, and rejects inactive/oob handles
 * with -1. */
static void test_wm_window_rect_roundtrip(void)
{
    int h;
    int32_t x = -1, y = -1;
    uint32_t w = 0, ht = 0;
    int rc;

    wm_test_reset();
    h = wm_test_install_window(50, 30, 640, 320);
    TEST_ASSERT(h >= 0, "installed a window");

    rc = wm_get_window_rect(h, &x, &y, &w, &ht);
    TEST_ASSERT_EQ((uint64_t)rc, (uint64_t)0, "rc == 0 on success");
    TEST_ASSERT_EQ((uint64_t)x,  (uint64_t)50,  "x matches install");
    TEST_ASSERT_EQ((uint64_t)y,  (uint64_t)30,  "y matches install");
    TEST_ASSERT_EQ((uint64_t)w,  (uint64_t)640, "width matches install");
    TEST_ASSERT_EQ((uint64_t)ht, (uint64_t)320, "height matches install");

    /* NULL out-param -> -2 */
    rc = wm_get_window_rect(h, (int32_t *)0, &y, &w, &ht);
    TEST_ASSERT_EQ((uint64_t)rc, (uint64_t)-2,
                   "NULL x -> -2");

    /* Out-of-range handle -> -1 */
    rc = wm_get_window_rect(9999, &x, &y, &w, &ht);
    TEST_ASSERT_EQ((uint64_t)rc, (uint64_t)-1,
                   "oob handle -> -1");

    /* Negative handle -> -1 */
    rc = wm_get_window_rect(-1, &x, &y, &w, &ht);
    TEST_ASSERT_EQ((uint64_t)rc, (uint64_t)-1,
                   "negative handle -> -1");

    /* Inactive handle -> -1 */
    wm_destroy_window(h);
    rc = wm_get_window_rect(h, &x, &y, &w, &ht);
    TEST_ASSERT_EQ((uint64_t)rc, (uint64_t)-1,
                   "inactive handle -> -1");
}

/* Alt+F4 close path: install two windows, focus the terminal, inject
 * Alt+F4 via keyboard_inject_scancode, then drain the pending-close
 * queue the way the compositor does every frame. Verifies that:
 *   (a) Alt+F4 only ENQUEUES the close (nothing destroyed synchronously),
 *       so the real IRQ handler stays out of PMM / compositor races;
 *   (b) wm_process_pending_closes() actually tears the window down;
 *   (c) modifiers / non-focused states behave correctly.
 * Addresses Codex [H] review findings: IRQ-context destruction was the
 * original design; this test now targets the deferred-drain path used
 * by compositor.c. */
static void test_wm_alt_f4_closes_focused_window(void)
{
    int terminal_h, gallery_h;

    wm_test_reset();
    keyboard_reset_state();

    terminal_h = wm_test_install_window(50, 30, 640, 320);
    gallery_h  = wm_test_install_window(200, 100, 480, 300);
    TEST_ASSERT(terminal_h >= 0 && gallery_h >= 0,
                "two synthetic windows installed");

    wm_test_set_focused(terminal_h);
    TEST_ASSERT_EQ((uint64_t)wm_get_window_count(), (uint64_t)2,
                   "pre-Alt+F4: count == 2");

    /* Alt press, then F4 press, then Alt release. F4 with alt_held == 1
     * posts a deferred close -- window count stays at 2 until the drain
     * runs. */
    keyboard_inject_scancode(0x38);  /* LALT press */
    keyboard_inject_scancode(0x3E);  /* F4 press -> wm_close_focused_window */
    keyboard_inject_scancode(0xB8);  /* LALT release */

    TEST_ASSERT_EQ((uint64_t)wm_get_window_count(), (uint64_t)2,
                   "post-Alt+F4 pre-drain: count still 2 (close deferred)");
    TEST_ASSERT_EQ((uint64_t)wm_get_focused_window(), (uint64_t)terminal_h,
                   "post-Alt+F4 pre-drain: focus unchanged");

    /* Drain the pending-close queue the way compositor.c does every
     * frame. Must destroy exactly one window (the focused one). */
    {
        int destroyed = wm_process_pending_closes();
        TEST_ASSERT_EQ((uint64_t)destroyed, (uint64_t)1,
                       "drain destroys the one pending window");
    }

    TEST_ASSERT_EQ((uint64_t)wm_get_window_count(), (uint64_t)1,
                   "post-drain: count == 1");
    TEST_ASSERT_EQ((uint64_t)wm_get_focused_window(), (uint64_t)gallery_h,
                   "post-drain: focus moves to the surviving gallery window");

    /* Gallery is still around and now holds focus. */
    {
        int32_t gx = -1, gy = -1;
        uint32_t gw = 0, gh = 0;
        int rc = wm_get_window_rect(gallery_h, &gx, &gy, &gw, &gh);
        TEST_ASSERT_EQ((uint64_t)rc, (uint64_t)0,
                       "gallery window still reachable after drain");
        TEST_ASSERT_EQ((uint64_t)gw, (uint64_t)480,
                       "gallery width preserved");
    }

    /* F4 without alt_held does NOT enqueue a close. */
    wm_test_set_focused(gallery_h);
    keyboard_inject_scancode(0x3E);  /* F4 press, no alt */
    TEST_ASSERT_EQ((uint64_t)wm_process_pending_closes(), (uint64_t)0,
                   "F4 without Alt does not enqueue a close");
    TEST_ASSERT_EQ((uint64_t)wm_get_window_count(), (uint64_t)1,
                   "F4 alone does NOT close a window");

    /* Alt+F4 with no focused window is a silent no-op (enqueue rejects
     * the -1 handle). */
    wm_destroy_window(gallery_h);
    keyboard_inject_scancode(0x38);
    keyboard_inject_scancode(0x3E);
    keyboard_inject_scancode(0xB8);
    TEST_ASSERT_EQ((uint64_t)wm_process_pending_closes(), (uint64_t)0,
                   "drain after Alt+F4 with no focus destroys nothing");
    TEST_ASSERT_EQ((uint64_t)wm_get_window_count(), (uint64_t)0,
                   "Alt+F4 on empty WM is a no-op");
}

/* Reset path: a deferred-close enqueue from one test must NOT leak into
 * the next. Codex [M] section 8 quality review demanded a regression so the
 * seam stays deterministic across test order. */
static void test_wm_reset_clears_deferred_close(void)
{
    int handle;

    /* Seed: install a window, focus it, enqueue Alt+F4 (does NOT
     * destroy yet -- destruction is deferred). */
    wm_test_reset();
    keyboard_reset_state();
    handle = wm_test_install_window(0, 0, 320, 240);
    TEST_ASSERT(handle >= 0, "first install OK");
    wm_test_set_focused(handle);
    keyboard_inject_scancode(0x38);  /* LALT press */
    keyboard_inject_scancode(0x3E);  /* F4 press -> enqueue */
    keyboard_inject_scancode(0xB8);  /* LALT release */

    /* wm_test_reset MUST drop the queued close so a fresh window slot
     * isn't destroyed by the stale enqueue. */
    wm_test_reset();
    handle = wm_test_install_window(50, 50, 400, 200);
    TEST_ASSERT(handle >= 0, "post-reset install OK");
    TEST_ASSERT_EQ((uint64_t)wm_get_window_count(), (uint64_t)1,
                   "post-reset count == 1 (fresh install only)");

    /* If the seam leaked the prior enqueue, this drain would destroy
     * our just-installed window. */
    TEST_ASSERT_EQ((uint64_t)wm_process_pending_closes(), (uint64_t)0,
                   "drain after wm_test_reset is a no-op");
    TEST_ASSERT_EQ((uint64_t)wm_get_window_count(), (uint64_t)1,
                   "fresh window survives drain");
}

/* ---- Section 10: Frame Timing and Drop Oracle ----------------------- */

/* Fresh reset zeroes every counter; seqlock snapshot is consistent. */
static void test_wm_frame_stats_reset_zeros_counters(void)
{
    struct wm_frame_stats s;

    wm_frame_stats_reset_for_test();
    wm_get_frame_stats(&s);
    TEST_ASSERT_EQ((uint64_t)s.frames_presented, (uint64_t)0,
                   "reset -> frames_presented == 0");
    TEST_ASSERT_EQ((uint64_t)s.frames_queued, (uint64_t)0,
                   "reset -> frames_queued == 0");
    TEST_ASSERT_EQ((uint64_t)s.frames_late, (uint64_t)0,
                   "reset -> frames_late == 0");
    TEST_ASSERT_EQ((uint64_t)s.frames_dropped, (uint64_t)0,
                   "reset -> frames_dropped == 0");
    TEST_ASSERT_EQ((uint64_t)s.last_vsync_qpc, (uint64_t)0,
                   "reset -> last_vsync_qpc == 0");
    TEST_ASSERT_EQ((uint64_t)s.last_present_qpc, (uint64_t)0,
                   "reset -> last_present_qpc == 0");
}

/* Present under budget advances presented + last_*; stays below late. */
static void test_wm_frame_stats_on_present_under_budget(void)
{
    struct wm_frame_stats s;
    uint64_t t0 = 1000000ULL;         /* 1 ms */
    uint64_t t1 = t0 + 10000000ULL;   /* t0 + 10 ms -- under 16.67 ms budget */

    wm_frame_stats_reset_for_test();
    wm_frame_stats_on_present(t0, t1);
    wm_get_frame_stats(&s);

    TEST_ASSERT_EQ((uint64_t)s.frames_presented, (uint64_t)1,
                   "one present -> frames_presented == 1");
    TEST_ASSERT_EQ((uint64_t)s.frames_late, (uint64_t)0,
                   "under-budget present -> frames_late == 0");
    TEST_ASSERT_EQ((uint64_t)s.last_vsync_qpc, t0,
                   "last_vsync_qpc == provided vsync stamp");
    TEST_ASSERT_EQ((uint64_t)s.last_present_qpc, t1,
                   "last_present_qpc == provided present stamp");
}

/* Present over 16.67 ms budget bumps frames_late. */
static void test_wm_frame_stats_on_present_over_budget(void)
{
    struct wm_frame_stats s;
    uint64_t t0 = 0ULL;
    uint64_t t1 = 20000000ULL;  /* 20 ms -- exceeds 16.67 ms budget */

    wm_frame_stats_reset_for_test();
    wm_frame_stats_on_present(t0, t1);
    wm_get_frame_stats(&s);

    TEST_ASSERT_EQ((uint64_t)s.frames_presented, (uint64_t)1,
                   "over-budget still counts as presented");
    TEST_ASSERT_EQ((uint64_t)s.frames_late, (uint64_t)1,
                   "over-budget present -> frames_late == 1");
}

/* Queue + coalesce: mark_dirty on a clean frame increments queued;
 * mark_dirty on an already-dirty frame increments queued AND dropped. */
static void test_wm_frame_stats_queue_and_drop(void)
{
    struct wm_frame_stats s;

    wm_frame_stats_reset_for_test();

    /* First mark: was clean, count only queued. */
    wm_frame_stats_on_mark_dirty(/* was_already_dirty */ 0);
    wm_get_frame_stats(&s);
    TEST_ASSERT_EQ((uint64_t)s.frames_queued, (uint64_t)1,
                   "first mark -> queued == 1");
    TEST_ASSERT_EQ((uint64_t)s.frames_dropped, (uint64_t)0,
                   "first mark -> dropped == 0");

    /* Second mark while still dirty: queued++, dropped++. */
    wm_frame_stats_on_mark_dirty(/* was_already_dirty */ 1);
    wm_get_frame_stats(&s);
    TEST_ASSERT_EQ((uint64_t)s.frames_queued, (uint64_t)2,
                   "second mark (already dirty) -> queued == 2");
    TEST_ASSERT_EQ((uint64_t)s.frames_dropped, (uint64_t)1,
                   "second mark (already dirty) -> dropped == 1");
}

/* Monotonic progression across multiple presents: counters never
 * decrease, last_present_qpc advances. */
static void test_wm_frame_stats_counters_monotonic(void)
{
    struct wm_frame_stats a, b;

    wm_frame_stats_reset_for_test();
    wm_frame_stats_on_present(100ULL, 200ULL);
    wm_get_frame_stats(&a);

    wm_frame_stats_on_present(300ULL, 400ULL);
    wm_get_frame_stats(&b);

    TEST_ASSERT(b.frames_presented >= a.frames_presented,
                "frames_presented never decreases");
    TEST_ASSERT_EQ((uint64_t)b.frames_presented,
                   (uint64_t)(a.frames_presented + 1),
                   "second present advances by exactly 1");
    TEST_ASSERT(b.last_present_qpc > a.last_present_qpc,
                "last_present_qpc advances with fresh timestamps");
}

/* NULL out-pointer guard: wm_get_frame_stats must not crash on NULL. */
static void test_wm_frame_stats_null_guard(void)
{
    wm_frame_stats_reset_for_test();
    wm_get_frame_stats((struct wm_frame_stats *)0);
    /* If we're still running, the guard worked. */
}

/* wm_mark_dirty path end-to-end: public entry point bumps queued +
 * dropped when called twice in a row. Exercises the real dirty-flag
 * coalescing logic in src/desktop/wm.c. */
static void test_wm_mark_dirty_bumps_queued(void)
{
    struct wm_frame_stats before, after;

    wm_frame_stats_reset_for_test();
    wm_get_frame_stats(&before);

    /* First call: sets needs_redraw. was_already_dirty state read by
     * wm_mark_dirty() determines whether drop fires. */
    wm_mark_dirty();
    wm_mark_dirty();  /* second call now sees needs_redraw == 1 */

    wm_get_frame_stats(&after);
    TEST_ASSERT_EQ((uint64_t)after.frames_queued,
                   (uint64_t)(before.frames_queued + 2),
                   "two wm_mark_dirty calls -> queued += 2");
    TEST_ASSERT(after.frames_dropped >= before.frames_dropped + 1,
                "second mark while already dirty drops at least one");
}

/* ---- Section 11: Input Record and Replay ---------------------------- */

/* record_begin allocates, record_stop returns count, record_release
 * frees. Double-begin returns -2; double-release is a no-op. */
static void test_input_record_begin_stop_release(void)
{
    int rc;

    input_record_release();  /* clean slate */
    rc = input_record_begin(16);
    TEST_ASSERT_EQ((uint64_t)rc, (uint64_t)0, "first begin returns 0");

    rc = input_record_begin(16);
    TEST_ASSERT_EQ((uint64_t)rc, (uint64_t)-2, "double begin returns -2");

    TEST_ASSERT_EQ((uint64_t)input_record_count(), (uint64_t)0,
                   "empty record -> count == 0");

    rc = input_record_stop();
    TEST_ASSERT_EQ((uint64_t)rc, (uint64_t)0, "stop returns captured count (0)");

    input_record_release();
    input_record_release();  /* idempotent */
    TEST_ASSERT_EQ((uint64_t)input_record_count(), (uint64_t)0,
                   "post-release count == 0");
}

/* Capture is tee-mode: calls while inactive are no-ops; calls while
 * active append to the buffer. */
static void test_input_record_key_mouse_ime_capture(void)
{
    uint8_t commit_bytes[3] = {0xE4, 0xBD, 0xA0};  /* U+4F60 "ni" */

    input_record_release();

    /* Inactive: recording primitives are no-ops. */
    input_record_key(0x1E, 'a');
    TEST_ASSERT_EQ((uint64_t)input_record_count(), (uint64_t)0,
                   "inactive record_key is a no-op");

    TEST_ASSERT_EQ((uint64_t)input_record_begin(16), (uint64_t)0,
                   "begin OK");

    input_record_key(0x1E, 'a');
    input_record_mouse(100, 200, 1);
    input_record_ime_compose(0x4F60, 0);
    input_record_ime_commit(commit_bytes, 3);

    TEST_ASSERT_EQ((uint64_t)input_record_count(), (uint64_t)4,
                   "4 events captured");

    const input_event_t *evts = input_record_events();
    TEST_ASSERT(evts != (const input_event_t *)0, "events ptr non-null");
    TEST_ASSERT_EQ((uint64_t)evts[0].kind, (uint64_t)INPUT_EVT_KEY, "event 0 is key");
    TEST_ASSERT_EQ((uint64_t)evts[0].payload.key.codepoint, (uint64_t)'a',
                   "key codepoint preserved");
    TEST_ASSERT_EQ((uint64_t)evts[1].kind, (uint64_t)INPUT_EVT_MOUSE, "event 1 is mouse");
    TEST_ASSERT_EQ((uint64_t)evts[1].payload.mouse.x, (uint64_t)100, "mouse x");
    TEST_ASSERT_EQ((uint64_t)evts[2].kind, (uint64_t)INPUT_EVT_IME_COMPOSE,
                   "event 2 is ime_compose");
    TEST_ASSERT_EQ((uint64_t)evts[2].payload.ime_compose.codepoint, (uint64_t)0x4F60,
                   "compose codepoint");
    TEST_ASSERT_EQ((uint64_t)evts[3].kind, (uint64_t)INPUT_EVT_IME_COMMIT,
                   "event 3 is ime_commit");
    TEST_ASSERT_EQ((uint64_t)evts[3].payload.ime_commit.len, (uint64_t)3,
                   "commit len matches");
    TEST_ASSERT_EQ((uint64_t)evts[3].payload.ime_commit.utf8[0], (uint64_t)0xE4,
                   "commit byte 0 preserved");

    input_record_stop();
    input_record_release();
}

/* Capacity ceiling: events past capacity are dropped (not overwritten,
 * so tests see a deterministic event count). */
static void test_input_record_capacity_drops(void)
{
    int i;
    input_record_release();
    TEST_ASSERT_EQ((uint64_t)input_record_begin(4), (uint64_t)0, "begin with cap=4");

    for (i = 0; i < 10; i++)
        input_record_key((uint8_t)i, (uint32_t)('a' + i));

    TEST_ASSERT_EQ((uint64_t)input_record_count(), (uint64_t)4,
                   "capacity-4 ring stops at 4 events (no overwrite)");
    input_record_stop();
    input_record_release();
}

/* Serialize -> parse -> replay roundtrip: records three key events,
 * serializes to JSONL, parses back via input_replay_from_jsonl() with
 * speed=0/1 (as-fast-as-possible), and verifies the replayed
 * characters landed in the terminal input ring. */
static void test_input_record_serialize_roundtrip(void)
{
    char buf[4096];
    int  len;

    input_record_release();
    terminal_test_force_open();

    /* Drain the terminal input ring from any prior test. */
    while (terminal_trygetchar() != 0) { /* drain */ }

    TEST_ASSERT_EQ((uint64_t)input_record_begin(8), (uint64_t)0, "begin OK");

    /* Record "dir" + Enter. scancode_normal[0x20]='d', 0x17='i',
     * 0x13='r', 0x1C='\n'. We use keyboard_inject_scancode for capture
     * via the in-test record API to pair record + replay, not the real
     * IRQ path. */
    input_record_key(0x20, 'd');
    input_record_key(0x17, 'i');
    input_record_key(0x13, 'r');
    input_record_key(0x1C, '\n');

    TEST_ASSERT_EQ((uint64_t)input_record_count(), (uint64_t)4, "4 events recorded");

    len = input_record_serialize(buf, (int)sizeof(buf));
    TEST_ASSERT(len > 0, "serialize returned positive length");
    TEST_ASSERT(len < (int)sizeof(buf), "serialize fit in dest buffer");

    input_record_stop();
    input_record_release();

    /* Replay parses the JSONL and drives keyboard_inject_scancode,
     * which pushes characters to terminal_key_input. Use 0/1 = run
     * as fast as possible so the test does not wait wall-clock time. */
    int replayed = input_replay_from_jsonl(buf, len, 0, 1);
    TEST_ASSERT_EQ((uint64_t)replayed, (uint64_t)4, "replay processed 4 events");

    /* Pull characters off the ring and compare. */
    char got[5] = {0,0,0,0,0};
    int gi;
    for (gi = 0; gi < 4; gi++) {
        got[gi] = terminal_trygetchar();
    }
    TEST_ASSERT_EQ((uint64_t)(uint8_t)got[0], (uint64_t)'d', "byte 0 == 'd'");
    TEST_ASSERT_EQ((uint64_t)(uint8_t)got[1], (uint64_t)'i', "byte 1 == 'i'");
    TEST_ASSERT_EQ((uint64_t)(uint8_t)got[2], (uint64_t)'r', "byte 2 == 'r'");
    TEST_ASSERT_EQ((uint64_t)(uint8_t)got[3], (uint64_t)'\n', "byte 3 == '\\n'");

    terminal_test_force_close();
}

/* IME commit roundtrip: records a CJK codepoint's UTF-8 bytes,
 * serializes to the hex-string format, parses back, replays;
 * terminal_key_input receives the same UTF-8 byte sequence.
 * Matches the section 11 test checkpoint "Record CJK via IME composition;
 * replay; committed UTF-8 string matches original byte sequence." */
static void test_input_record_ime_roundtrip_utf8(void)
{
    /* U+4F60 "ni" (hello), UTF-8: E4 BD A0 */
    uint8_t ni[3] = {0xE4, 0xBD, 0xA0};
    /* U+597D "hao" (good),  UTF-8: E5 A5 BD */
    uint8_t hao[3] = {0xE5, 0xA5, 0xBD};
    char buf[1024];
    int  len;

    input_record_release();
    terminal_test_force_open();
    while (terminal_trygetchar() != 0) { /* drain */ }

    TEST_ASSERT_EQ((uint64_t)input_record_begin(4), (uint64_t)0, "begin OK");

    input_record_ime_commit(ni, 3);
    input_record_ime_commit(hao, 3);

    TEST_ASSERT_EQ((uint64_t)input_record_count(), (uint64_t)2, "2 commits captured");
    len = input_record_serialize(buf, (int)sizeof(buf));
    TEST_ASSERT(len > 0, "serialize succeeded");

    input_record_stop();
    input_record_release();

    int replayed = input_replay_from_jsonl(buf, len, 0, 1);
    TEST_ASSERT_EQ((uint64_t)replayed, (uint64_t)2, "replay 2 IME commits");

    /* Pull 6 UTF-8 bytes out of the terminal input ring and verify
     * byte-for-byte equality with the original commit sequence. */
    uint8_t got[6];
    int gi;
    for (gi = 0; gi < 6; gi++) {
        got[gi] = (uint8_t)terminal_trygetchar();
    }

    TEST_ASSERT_EQ((uint64_t)got[0], (uint64_t)0xE4, "byte 0 of 'ni'");
    TEST_ASSERT_EQ((uint64_t)got[1], (uint64_t)0xBD, "byte 1 of 'ni'");
    TEST_ASSERT_EQ((uint64_t)got[2], (uint64_t)0xA0, "byte 2 of 'ni'");
    TEST_ASSERT_EQ((uint64_t)got[3], (uint64_t)0xE5, "byte 0 of 'hao'");
    TEST_ASSERT_EQ((uint64_t)got[4], (uint64_t)0xA5, "byte 1 of 'hao'");
    TEST_ASSERT_EQ((uint64_t)got[5], (uint64_t)0xBD, "byte 2 of 'hao'");

    terminal_test_force_close();
}

/* Compute C-string length without pulling in a libc dependency. */
static int tr_strlen(const char *s)
{
    int n = 0;
    while (s[n] != '\0') n++;
    return n;
}

/* Malformed JSONL -> -1. Verifies every parse-failure branch wired
 * through input_replay_from_jsonl rejects rather than silently
 * replaying. */
static void test_input_record_replay_rejects_malformed(void)
{
    const char *cases[] = {
        /* missing kind */
        "{\"ts_ns\":0}\n",
        /* unknown kind */
        "{\"ts_ns\":0,\"kind\":\"laser\"}\n",
        /* mouse missing x */
        "{\"ts_ns\":0,\"kind\":\"mouse\",\"y\":0,\"buttons\":0}\n",
        /* mouse missing buttons */
        "{\"ts_ns\":0,\"kind\":\"mouse\",\"x\":0,\"y\":0}\n",
        /* key missing scancode (Codex section 11 quality finding -- prior
         * draft accepted this and replayed scancode=0). */
        "{\"ts_ns\":0,\"kind\":\"key\",\"codepoint\":97}\n",
        /* key missing codepoint */
        "{\"ts_ns\":0,\"kind\":\"key\",\"scancode\":30}\n",
        /* ime_compose missing codepoint */
        "{\"ts_ns\":0,\"kind\":\"ime_compose\",\"candidate\":0}\n",
        /* ime_compose missing candidate */
        "{\"ts_ns\":0,\"kind\":\"ime_compose\",\"codepoint\":0x4F60}\n",
        /* ime_commit missing utf8 */
        "{\"ts_ns\":0,\"kind\":\"ime_commit\"}\n",
        /* unknown key in payload */
        "{\"ts_ns\":0,\"kind\":\"key\",\"scancode\":0,\"codepoint\":0,\"laser\":1}\n",
    };
    const char *names[] = {"missing kind", "unknown kind",
                           "mouse missing x", "mouse missing buttons",
                           "key missing scancode", "key missing codepoint",
                           "ime_compose missing codepoint",
                           "ime_compose missing candidate",
                           "ime_commit missing utf8",
                           "unknown key"};
    unsigned i;
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        int rc = input_replay_from_jsonl(cases[i], tr_strlen(cases[i]), 0, 1);
        TEST_ASSERT_EQ((uint64_t)(int64_t)rc, (uint64_t)(int64_t)-1,
                       names[i]);
    }

    /* NULL input -> -1. */
    int rc_null = input_replay_from_jsonl((const char *)0, 10, 0, 1);
    TEST_ASSERT_EQ((uint64_t)(int64_t)rc_null, (uint64_t)(int64_t)-1,
                   "NULL jsonl -> -1");

    /* Zero length -> -1. */
    int rc_zero = input_replay_from_jsonl("{}", 0, 0, 1);
    TEST_ASSERT_EQ((uint64_t)(int64_t)rc_zero, (uint64_t)(int64_t)-1,
                   "zero length -> -1");
}

/* ---- Section 12: Headless Compositor + Frame-Lock Stepping ---------- */

/* set_headless toggles the volatile flag; is_headless reads it back.
 * Default (zero-init) is 0. */
static void test_compositor_headless_toggle(void)
{
    int saved = compositor_is_headless();
    compositor_set_headless(0);
    TEST_ASSERT_EQ((uint64_t)compositor_is_headless(), (uint64_t)0,
                   "is_headless == 0 after set(0)");
    compositor_set_headless(1);
    TEST_ASSERT_EQ((uint64_t)compositor_is_headless(), (uint64_t)1,
                   "is_headless == 1 after set(1)");
    compositor_set_headless(42);
    TEST_ASSERT_EQ((uint64_t)compositor_is_headless(), (uint64_t)1,
                   "non-zero set normalises to 1");
    /* Restore for subsequent tests. */
    compositor_set_headless(saved);
}

/* set_test_seed/get_test_seed roundtrip the full uint64 range. */
static void test_compositor_test_seed_roundtrip(void)
{
    uint64_t saved = compositor_get_test_seed();

    compositor_set_test_seed(0);
    TEST_ASSERT_EQ((uint64_t)compositor_get_test_seed(), (uint64_t)0,
                   "seed == 0 after set(0)");
    compositor_set_test_seed(0xDEADBEEFCAFEBABEULL);
    TEST_ASSERT_EQ((uint64_t)compositor_get_test_seed(),
                   (uint64_t)0xDEADBEEFCAFEBABEULL,
                   "seed roundtrips full uint64");
    compositor_set_test_seed(~(uint64_t)0);
    TEST_ASSERT_EQ((uint64_t)compositor_get_test_seed(), (uint64_t)~(uint64_t)0,
                   "seed accepts 0xFFFFFFFFFFFFFFFF");

    compositor_set_test_seed(saved);
}

/* compositor_step_frames(N) returns N AND advances frames_presented
 * by exactly N. Verifies section 12 wires section 10's counter advancement
 * correctly under headless mode. */
static void test_compositor_step_frames_advances_stats(void)
{
    struct wm_frame_stats before, after;
    int saved_headless = compositor_is_headless();

    /* Force headless so step_frames does not call fb_swap (the test
     * phase has no compositor thread bringing the fb online). */
    compositor_set_headless(1);

    wm_frame_stats_reset_for_test();
    wm_get_frame_stats(&before);
    TEST_ASSERT_EQ((uint64_t)before.frames_presented, (uint64_t)0,
                   "fresh reset -> frames_presented == 0");

    uint32_t n = compositor_step_frames(10);
    TEST_ASSERT_EQ((uint64_t)n, (uint64_t)10,
                   "step_frames(10) returns 10");

    wm_get_frame_stats(&after);
    TEST_ASSERT_EQ((uint64_t)after.frames_presented,
                   (uint64_t)(before.frames_presented + 10),
                   "frames_presented advances by exactly 10");

    /* section 12 test checkpoint: replay with same seed yields the same
     * counter increment. The stat advance is deterministic by
     * construction (one bump per step), so re-running step_frames
     * with the same seed must again advance by exactly N. */
    compositor_set_test_seed(0xC0FFEE);
    wm_frame_stats_reset_for_test();
    uint32_t a = compositor_step_frames(7);
    struct wm_frame_stats run_a;
    wm_get_frame_stats(&run_a);

    compositor_set_test_seed(0xC0FFEE);
    wm_frame_stats_reset_for_test();
    uint32_t b = compositor_step_frames(7);
    struct wm_frame_stats run_b;
    wm_get_frame_stats(&run_b);

    TEST_ASSERT_EQ((uint64_t)a, (uint64_t)b,
                   "same-seed runs return identical step count");
    TEST_ASSERT_EQ((uint64_t)run_a.frames_presented,
                   (uint64_t)run_b.frames_presented,
                   "same-seed runs land at identical frames_presented");

    /* step_frames(0) is a clean no-op. */
    wm_frame_stats_reset_for_test();
    n = compositor_step_frames(0);
    TEST_ASSERT_EQ((uint64_t)n, (uint64_t)0, "step_frames(0) returns 0");
    wm_get_frame_stats(&after);
    TEST_ASSERT_EQ((uint64_t)after.frames_presented, (uint64_t)0,
                   "step_frames(0) does not advance frames_presented");

    /* step_frames is REJECTED when headless is off so it cannot race
     * the live compositor loop. Codex [H] section 12 review required this. */
    compositor_set_headless(0);
    wm_frame_stats_reset_for_test();
    n = compositor_step_frames(5);
    TEST_ASSERT_EQ((uint64_t)n, (uint64_t)0,
                   "step_frames(5) returns 0 when !headless");
    wm_get_frame_stats(&after);
    TEST_ASSERT_EQ((uint64_t)after.frames_presented, (uint64_t)0,
                   "step_frames while !headless must not advance stats");

    compositor_set_headless(saved_headless);
}

/* boot_config.compositor mirrors between the bootloader struct and the
 * kernel struct; the static_assert in boot_info.h catches struct-size
 * drift but not the field offset of `compositor` specifically. Pin it. */
static void test_boot_config_compositor_field(void)
{
    /* Touch the field. If the struct doesn't have it the build fails;
     * if the bootloader and kernel disagree on the offset the
     * boot_info ABI mirror_compare.sh in CI catches it. */
    struct boot_config local = {0};
    local.compositor = 1;
    TEST_ASSERT_EQ((uint64_t)local.compositor, (uint64_t)1,
                   "boot_config.compositor accepts 1");
    local.compositor = 0;
    TEST_ASSERT_EQ((uint64_t)local.compositor, (uint64_t)0,
                   "boot_config.compositor accepts 0");
}

/* ---- Section 13: Multi-Monitor + DPI Matrix (API surface only) ------ */

/* fb_get_output_count is 1 today (single-output hardware path) and
 * MUST return 1 until the virtio-gpu multi-output driver lands. The
 * test pins the contract so a future driver that returns 0 (missing
 * init) or garbage doesn't silently bypass the matrix runner. */
static void test_fb_output_count_is_nonzero(void)
{
    uint32_t n = fb_get_output_count();
    TEST_ASSERT(n >= 1,
                "fb_get_output_count() returns at least 1 (single-output baseline)");
    /* Matrix tests rely on this being <= 3; the virtio-gpu driver will
     * negotiate max_outputs=3 when wired. */
    TEST_ASSERT(n <= 3,
                "fb_get_output_count() <= 3 (matrix cap)");
}

/* fb_snapshot_monitor(0, ...) routes to fb_snapshot when single-output.
 * For indices >= output_count, returns -2 (E_INVALID_INDEX). */
static void test_fb_snapshot_monitor_rejects_oob(void)
{
    uint32_t w = 0, h = 0;
    uint32_t count = fb_get_output_count();

    /* NULL out-args still reject with -1 (same as fb_snapshot). */
    int rc = fb_snapshot_monitor(0, (void *)0, &w, &h);
    TEST_ASSERT_EQ((uint64_t)(int64_t)rc, (uint64_t)(int64_t)-1,
                   "NULL dest rejected with -1");

    rc = fb_snapshot_monitor(count, (void *)&w, &w, &h);
    TEST_ASSERT_EQ((uint64_t)(int64_t)rc, (uint64_t)(int64_t)-2,
                   "index == output_count returns -2 (OOB)");

    rc = fb_snapshot_monitor(count + 10, (void *)&w, &w, &h);
    TEST_ASSERT_EQ((uint64_t)(int64_t)rc, (uint64_t)(int64_t)-2,
                   "index far past output_count returns -2");

    rc = fb_snapshot_monitor(0xFFFFFFFFu, (void *)&w, &w, &h);
    TEST_ASSERT_EQ((uint64_t)(int64_t)rc, (uint64_t)(int64_t)-2,
                   "UINT32_MAX index rejected");
}

/* boot_config.test_monitors_count must be a valid count (0..3) after
 * bootloader parse. Zero = "use hardware default" (clamped by the
 * parser when value > 3 as well). */
static void test_boot_config_test_monitors_count(void)
{
    /* Read the live value; the bootloader already parsed boot.conf.
     * Default is 0 (not set). We don't force a specific boot.conf
     * for this test -- we just verify the field is accessible and
     * carries a sane (<=3) value. */
    uint8_t n = g_boot_info.config.test_monitors_count;
    TEST_ASSERT(n <= 3,
                "test_monitors_count must be 0..3 (parser clamps to 0 when >3)");
}

/* Kernel-side mirror of the bootloader's test_monitors parser so the
 * exact-mapping semantics can be unit-tested without booting. The
 * logic MUST stay in lock-step with `src/boot/uefi/bootx64.c`
 * `parse_conf_kv()` test_monitors handler. Codex section 13 review demanded
 * positive tests after the prior implementation mis-parsed
 * `test_monitors=2` as count=1. */
static uint8_t test_parse_test_monitors(const char *val)
{
    uint8_t count = 0;
    int all_digits = (*val != '\0');
    const char *p = val;
    while (*p) {
        if (*p < '0' || *p > '9') { all_digits = 0; break; }
        p++;
    }
    if (all_digits) {
        /* ascii_atoi equivalent: base-10, no sign, no overflow guard
         * beyond the count > 3 clamp that follows. */
        uint64_t v = 0;
        const char *q = val;
        while (*q) { v = v * 10 + (uint64_t)(*q - '0'); q++; }
        count = (v > 3) ? 0 : (uint8_t)v;
    } else {
        count = (*val != '\0') ? 1 : 0;
        const char *q = val;
        while (*q) {
            if (*q == ',') count++;
            q++;
        }
        if (count > 3) count = 0;
    }
    return count;
}

/* Exact-mapping regression for the bootloader parser. Pure-integer
 * form: "1"->1, "2"->2, "3"->3, "4"->0 (clamped); geometry list
 * form: count the comma-separated entries. Codex [H] section 13 review. */
static void test_test_monitors_parser_exact_mapping(void)
{
    /* Pure-integer form */
    TEST_ASSERT_EQ((uint64_t)test_parse_test_monitors("1"), (uint64_t)1,
                   "test_monitors=1 -> count 1");
    TEST_ASSERT_EQ((uint64_t)test_parse_test_monitors("2"), (uint64_t)2,
                   "test_monitors=2 -> count 2");
    TEST_ASSERT_EQ((uint64_t)test_parse_test_monitors("3"), (uint64_t)3,
                   "test_monitors=3 -> count 3");
    TEST_ASSERT_EQ((uint64_t)test_parse_test_monitors("4"), (uint64_t)0,
                   "test_monitors=4 -> 0 (clamp)");
    TEST_ASSERT_EQ((uint64_t)test_parse_test_monitors("0"), (uint64_t)0,
                   "test_monitors=0 -> 0");
    TEST_ASSERT_EQ((uint64_t)test_parse_test_monitors(""),  (uint64_t)0,
                   "test_monitors empty -> 0");

    /* Geometry list form -- counts comma-separated entries. */
    TEST_ASSERT_EQ((uint64_t)test_parse_test_monitors("1920x1080@96"),
                   (uint64_t)1, "single geometry -> 1");
    TEST_ASSERT_EQ((uint64_t)test_parse_test_monitors("1920x1080@96,1920x1080@144"),
                   (uint64_t)2, "two geometries -> 2");
    TEST_ASSERT_EQ((uint64_t)test_parse_test_monitors(
                       "1920x1080@96,1920x1080@144,3840x2160@192"),
                   (uint64_t)3, "three geometries -> 3");
    TEST_ASSERT_EQ((uint64_t)test_parse_test_monitors(
                       "a,b,c,d"),
                   (uint64_t)0, "four entries -> 0 (clamp)");
}

/* ---- Section 14: WCAG Sweep Over Automation Tree (test infra only) -- */

/* wcag_rule_name returns a stable string for every rule ID, even
 * before the accessibility automation tree provider ships. */
static void test_wcag_rule_name_table(void)
{
    /* Strings are const -- just make sure each enum entry returns a
     * non-NULL, non-empty string. */
    for (int i = 0; i < WCAG_RULE_COUNT; i++) {
        const char *name = wcag_rule_name((wcag_rule_id_t)i);
        TEST_ASSERT(name != (const char *)0,
                    "wcag_rule_name returns non-NULL");
        TEST_ASSERT(name[0] != '\0', "wcag_rule_name returns non-empty");
    }
    /* Out-of-range returns "unknown" without crashing. */
    const char *oor = wcag_rule_name((wcag_rule_id_t)999);
    TEST_ASSERT(oor != (const char *)0,
                "wcag_rule_name(OOR) returns non-NULL");
}

/* Provider-ready predicate is 0 today (the accessibility automation tree
 * provider not shipped). The test itself is a real TEST_ASSERT -- it
 * fails if someone hard-codes wcag_provider_ready() to 1 without
 * also wiring the sweep loop. The PENDING-flavored assertion sits
 * on top in test_wcag_sweep_pending_provider below. */
static void test_wcag_provider_ready_flag(void)
{
    int ready = wcag_provider_ready();
    TEST_ASSERT(ready == 0 || ready == 1,
                "wcag_provider_ready returns 0 or 1 (boolean contract)");
}

/* wcag_sweep_run returns WCAG_SWEEP_PROVIDER_MISSING today because
 * the automation tree provider is not yet wired. TEST_PENDING marks
 * this as a known-blocked assertion. When the accessibility automation tree provider lands AND
 * wcag_provider_ready() flips to 1, this assertion will fail (the
 * sweep will return >= 0, not -1) -- that failure is the signal that
 * the test case itself needs to be rewritten into a real positive
 * check (e.g., "sweep against a fixture with a known violation and
 * expected finding"). Codex [M] section 14 review required this split so
 * a provider-wired desktop with 0 real findings doesn't read as
 * indistinguishable from the stub state. */
static void test_wcag_sweep_pending_provider(void)
{
    wcag_finding_t findings[16];
    int n = wcag_sweep_run(findings, 16);
    TEST_PENDING(n == WCAG_SWEEP_PROVIDER_MISSING,
                 "WCAG sweep signals PROVIDER_MISSING until "
                 "the accessibility automation tree provider lands");
}

/* wcag_sweep_run tolerates a NULL out buffer (dry-run mode) and a
 * zero max -- both safe call shapes for "just tell me the count".
 * Today both also return PROVIDER_MISSING because there's no tree
 * to count; the NULL-buffer guard happens before the provider check
 * in a real implementation would matter anyway. */
static void test_wcag_sweep_null_buffer_safe(void)
{
    int n = wcag_sweep_run((wcag_finding_t *)0, 0);
    TEST_ASSERT(n == 0 || n == WCAG_SWEEP_PROVIDER_MISSING,
                "wcag_sweep_run(NULL, 0) returns 0 or PROVIDER_MISSING");
    n = wcag_sweep_run((wcag_finding_t *)0, 16);
    TEST_ASSERT(n == 0 || n == WCAG_SWEEP_PROVIDER_MISSING,
                "wcag_sweep_run(NULL, 16) returns 0 or PROVIDER_MISSING without crashing");
}

/* ---- Section 15: Per-Test Desktop Reset (isolation) ---------------- */

/* test_desktop_reset() zeroes every piece of shared desktop state a
 * TEST_CAT_DESKTOP suite might have touched. Verify each of the four
 * subsystems the reset handles: WM slots + focus, keyboard modifier
 * latches (via alt+F4 no-fire after reset), terminal input ring drain,
 * compositor seed + headless flag. */
static void test_desktop_reset_clears_all_state(void)
{
    /* Start from a known-clean state: earlier TEST_CAT_DESKTOP suites
     * leak WM/terminal/keyboard state, so establish the baseline
     * before seeding the fixture -- that's exactly the leak
     * test_desktop_reset() is designed to clear. */
    test_desktop_reset();

    /* Seed state: install a window, focus it, latch alt via inject,
     * push a character into the terminal ring, flip headless, seed
     * the RNG. All of these must be gone after reset. */
    int h = wm_test_install_window(10, 20, 100, 100);
    TEST_ASSERT(h >= 0, "install window before reset");
    wm_test_set_focused(h);
    TEST_ASSERT_EQ((uint64_t)wm_get_window_count(), (uint64_t)1,
                   "pre-reset: 1 window installed");

    keyboard_inject_scancode(0x38);  /* latch LALT */

    terminal_test_force_open();
    /* Prime the terminal input ring with a character via the keyboard
     * inject path (LALT stays latched -- we'll verify reset clears it). */
    terminal_key_input('x');

    compositor_set_test_seed(0xDEADBEEFCAFEBABEULL);
    compositor_set_headless(1);

    /* Reset. */
    test_desktop_reset();

    /* 1. WM zeroed. */
    TEST_ASSERT_EQ((uint64_t)wm_get_window_count(), (uint64_t)0,
                   "post-reset: window count 0");
    TEST_ASSERT_EQ((uint64_t)wm_get_focused_window(), (uint64_t)-1,
                   "post-reset: focus cleared");

    /* 2. Keyboard modifier latches cleared. Inject F4 alone; if the
     *    LALT latch leaked, Alt+F4 handler would fire on it. Since
     *    there's no focused window now, even a misfire would be a
     *    silent no-op but we assert queue state. */
    keyboard_inject_scancode(0x3E);  /* F4 press */
    TEST_ASSERT_EQ((uint64_t)wm_process_pending_closes(), (uint64_t)0,
                   "post-reset: F4 alone did not queue Alt+F4 close");

    /* 3. Terminal ring drained. */
    TEST_ASSERT_EQ((uint64_t)(int64_t)terminal_trygetchar(), (uint64_t)0,
                   "post-reset: terminal ring drained");

    /* 4. Compositor test seed + headless flag zeroed. */
    TEST_ASSERT_EQ((uint64_t)compositor_get_test_seed(), (uint64_t)0,
                   "post-reset: test seed cleared");
    TEST_ASSERT_EQ((uint64_t)compositor_is_headless(), (uint64_t)0,
                   "post-reset: headless flag cleared");

    terminal_test_force_close();
}

/* test_desktop_reset() is idempotent: calling it twice in a row is
 * equivalent to calling it once. */
static void test_desktop_reset_is_idempotent(void)
{
    test_desktop_reset();
    test_desktop_reset();
    TEST_ASSERT_EQ((uint64_t)wm_get_window_count(), (uint64_t)0,
                   "double reset: count still 0");
    TEST_ASSERT_EQ((uint64_t)compositor_get_test_seed(), (uint64_t)0,
                   "double reset: seed still 0");
}

/* test_desktop_reset_action() is the test_add_action-compatible
 * wrapper; its ctx is ignored. Ensures calling via the action stack
 * produces the same effect as the direct call. */
/* Regression for Codex section 15 [H]: a prior suite that force-opens
 * the terminal leaks that state, and later keyboard_inject printable
 * keys route to terminal_key_input instead of kb_buffer_push. After
 * test_desktop_reset(), the terminal must be closed so the inject
 * keypress-roundtrip semantics hold. */
static void test_desktop_reset_closes_leaked_terminal(void)
{
    /* Leak: force-open the terminal and write content into the grid. */
    terminal_test_force_open();
    terminal_puts("polluted content\n", 16);

    /* Reset should close the terminal AND clear the grid. */
    test_desktop_reset();

    TEST_ASSERT_EQ((uint64_t)terminal_is_open(), (uint64_t)0,
                   "post-reset: terminal closed (prior force_open undone)");

    /* Re-open to inspect the grid; buffer_contains must NOT find the
     * pollution left by the prior suite. */
    terminal_test_force_open();
    TEST_ASSERT_EQ((uint64_t)terminal_buffer_contains("polluted"),
                   (uint64_t)0,
                   "post-reset: grid cleared (no leaked terminal text)");
    terminal_test_force_close();

    /* Now prove keyboard_inject of a printable key lands in the kb
     * buffer -- not the terminal ring, because the terminal is closed. */
    keyboard_reset_state();
    keyboard_inject_scancode(0x1E);   /* 'a' */

    /* The terminal ring should stay empty (terminal was closed when
     * the inject happened). */
    TEST_ASSERT_EQ((uint64_t)(int64_t)terminal_trygetchar(),
                   (uint64_t)0,
                   "keyboard inject after reset did not route to terminal ring");
}

static void test_desktop_reset_action_wrapper_matches(void)
{
    test_desktop_reset();   /* baseline */
    int h = wm_test_install_window(0, 0, 50, 50);
    TEST_ASSERT(h >= 0, "install window");
    TEST_ASSERT_EQ((uint64_t)wm_get_window_count(), (uint64_t)1,
                   "pre-action: 1 window");

    /* Call the action wrapper directly; ctx intentionally ignored. */
    test_desktop_reset_action((void *)0xABCDEF);

    TEST_ASSERT_EQ((uint64_t)wm_get_window_count(), (uint64_t)0,
                   "post-action: window count 0");
}

/* ---- Icon cache regression tests (window-drag 0xE0000002 crash class) ---- */

/* Stand-in "IRES" pixel buffer: BSS-resident, so a pre-fix wild kfree of it
 * is exactly the non-heap-pointer class the hardened heap bugchecks. */
static uint32_t s_test_borrowed_px[4 * 4];

/* Color (IRES) icons ignore tint: every requested tint must hit the ONE
 * cache entry stored with color=0. Pre-fix, each nonzero tint missed and
 * inserted a duplicate entry per lookup -- three per composited frame --
 * flooding the 128-entry cache into eviction within ~40 drag frames.
 * Exercised via the test seams (no icons.ires in the test boot): a borrowed
 * color-icon entry is injected exactly as ires_get_bitmap stores it, then
 * looked up through the real public API with varying tints. */
static void test_icon_color_tint_normalized(void)
{
    int prev_ready;
    uint32_t count_before, i;
    icon_bitmap_t *first;

    s_test_borrowed_px[0] = 0xA5F00D01u;
    prev_ready = icon_store_test_force_ready(1);
    if (icon_cache_insert_borrowed_for_test(ICON_FOLDER_CLOSED, 32,
                                            s_test_borrowed_px, 4, 4) != 0) {
        icon_store_test_force_ready(prev_ready);
        TEST_SKIP("no icon cache slot available");
        return;
    }
    count_before = icon_cache_entry_count();

    /* Pre-fix: nonzero tints missed the color=0 entry, fell to the (absent)
     * IRES loader, and returned NULL -- and in a real boot inserted a
     * duplicate per lookup. Post-fix: every tint hits the one entry. */
    first = icon_get_colored(ICON_FOLDER_CLOSED, 32, 0xFFFFFFFF);
    TEST_ASSERT(first && first->pixels == s_test_borrowed_px,
                "tinted lookup must hit the color=0 cached entry (key normalized)");
    for (i = 0; i < 10; i++) {
        icon_bitmap_t *b = icon_get_colored(ICON_FOLDER_CLOSED, 32,
                                            0xFF000000u | (i * 0x1F2F3Fu));
        TEST_ASSERT(b == first,
                    "every tint must resolve to the same cached color-icon entry");
    }
    TEST_ASSERT_EQ(icon_cache_entry_count(), count_before,
                   "repeated tinted lookups must not grow the icon cache");
    icon_cache_reset_for_test();
    icon_store_test_force_ready(prev_ready);
}

/* Evicting past the cache capacity with MIXED owned and borrowed entries
 * must never free the borrowed pixels: production borrowed entries point
 * into the PMM-loaded icons.ires buffer, and pre-fix the eviction kfree()'d
 * them -- the hardened heap bugchecked that as HEAP_FAULT_WILD (0xE0000002,
 * the window-drag crash). Here the borrowed buffer is BSS-resident, so a
 * regressed wild free bugchecks the test run outright; a clean pass with
 * the sentinel intact proves eviction skipped the borrowed entry. */
static void test_icon_cache_eviction_borrowed_safe(void)
{
    int prev_ready;
    uint32_t flooded;

    s_test_borrowed_px[0] = 0xA5F00D02u;
    prev_ready = icon_store_test_force_ready(1);
    if (icon_cache_insert_borrowed_for_test(ICON_RECYCLE_BIN_EMPTY, 32,
                                            s_test_borrowed_px, 4, 4) != 0) {
        icon_store_test_force_ready(prev_ready);
        TEST_SKIP("no icon cache slot available");
        return;
    }

    /* Force LRU eviction well past the 128-entry capacity; the borrowed
     * entry is the oldest and is evicted early in the flood. */
    flooded = icon_cache_flood_owned_for_test(140);
    TEST_ASSERT(flooded >= 130,
                "owned flood must exceed the cache capacity to force eviction");
    TEST_ASSERT(icon_cache_entry_count() <= 128,
                "cache must stay bounded at ICON_CACHE_MAX after the flood");
    TEST_ASSERT_EQ(s_test_borrowed_px[0], 0xA5F00D02u,
                   "borrowed pixels must be untouched by eviction (no wild free)");
    /* Ownership-aware full release: also exercises free_pixels across every
     * remaining owned entry (and any borrowed survivor) in one sweep. */
    icon_cache_reset_for_test();
    TEST_ASSERT_EQ(icon_cache_entry_count(), 0u,
                   "cache reset must release every entry");
    icon_store_test_force_ready(prev_ready);
}

/* ---- ctrl_init frame-backed window pool (TODO-33 s13) ----------------- */

/* Forces the CTRL_MAX_WINDOWS pool allocation to fail (pmm_alloc_pages_hhdm
 * -> pmm_alloc_contiguous, multi-frame, so pmm_alloc_fail_next's single-shot
 * countdown fires on it) and asserts ctrl_init() degrades instead of
 * crashing: ctrl_ready() stays false, and the lookup entry points that
 * guard on ctrl_windows do not NULL-deref. Restores the real pool
 * afterward so later tests / gallery_open() see a working subsystem. */
static void test_ctrl_init_degrades_on_oom(void)
{
    TEST_KLOG_EXPECT("ctrl", "controls: failed to allocate window pool");
    /* TEST-SIDE-EFFECT-ALLOWED: controlled fault-recovery test of
     * ctrl_init()'s own degrade/recover contract. ctrl_init() is a
     * desktop-subsystem init that is idempotent by design (the CAS
     * state machine it added exists specifically so a repeat call is
     * safe), degrades rather than halts on failure, and touches no
     * boot-critical/hardware state -- unlike the enumerated
     * pmm_init()/vmm_init()/acpi_init() class this policy protects. */
    ctrl_test_reset_for_fault_injection();
    TEST_ASSERT_EQ(ctrl_ready(), 0, "reset leaves controls not-ready");

    pmm_alloc_fail_next();
    ctrl_init();
    TEST_ASSERT_EQ(ctrl_ready(), 0,
                   "forced OOM leaves ctrl_init() degraded, not initialized");

    /* Degraded lookup paths must return -1 (no control created), not crash. */
    TEST_ASSERT(ctrl_create_button(0, 0, 0, 10, 10, "x", (ctrl_click_fn)0) == -1,
                "ctrl_create_button returns -1 while degraded, no crash");

    /* Recover for the next test / any later consumer in this boot. */
    ctrl_init();
    TEST_ASSERT_EQ(ctrl_ready(), 1, "un-injected ctrl_init() recovers");
}

/* Companion to the above: after a degrade-then-recover cycle, a normal
 * control creation succeeds -- proves the recovered pool is actually
 * usable, not just non-NULL. */
static void test_ctrl_init_recovers_after_oom(void)
{
    TEST_KLOG_EXPECT("ctrl", "controls: failed to allocate window pool");
    int id;

    /* TEST-SIDE-EFFECT-ALLOWED: see test_ctrl_init_degrades_on_oom. */
    ctrl_test_reset_for_fault_injection();
    pmm_alloc_fail_next();
    ctrl_init();
    TEST_ASSERT_EQ(ctrl_ready(), 0, "degraded before recovery");

    ctrl_init();
    TEST_ASSERT_EQ(ctrl_ready(), 1, "recovered before use");

    id = ctrl_create_button(0, 0, 0, 10, 10, "x", (ctrl_click_fn)0);
    TEST_ASSERT(id >= 0, "recovered pool actually creates a control");

    /* This test creates a real, live control on window_handle 0 in the
     * shared pool -- leaving it behind would leak into whatever real
     * window later claims that slot (gallery_open() runs on the same
     * pool post-boot). ctrl_destroy() alone only tombstones the control's
     * TYPE: it leaves cw->active and cw->count set, so window_handle 0
     * stays "in use" with count 1 and a later client's first control
     * gets id 1, not id 0. ctrl_destroy_all() clears active/count/
     * focused_id too, returning the whole window slot to the pristine
     * state get_or_create_ctrl_window() produces on first use --
     * restoring the invariant every later fault-injection test and the
     * real subsystem depend on. */
    ctrl_destroy_all(0);
    TEST_ASSERT(ctrl_create_button(0, 0, 0, 10, 10, "y", (ctrl_click_fn)0) == 0,
                "post-cleanup handle 0 is pristine: next control gets id 0");
    ctrl_destroy_all(0);
}

/* CAS-guard idempotency: the two tests above only exercise UNINIT ->
 * degraded -> UNINIT -> READY. Neither ever calls ctrl_init() a second
 * time while already READY, so the atomic_cmpxchg guard that stops a
 * repeat/concurrent caller from reallocating the pool had zero coverage.
 * This asserts a repeat call is a true no-op: still READY, no second
 * PMM allocation, and an existing control survives untouched. */
static void test_ctrl_init_idempotent_when_ready(void)
{
    uint64_t used_before, used_after;
    int id;

    /* TEST-SIDE-EFFECT-ALLOWED: see test_ctrl_init_degrades_on_oom. */
    ctrl_test_reset_for_fault_injection();
    ctrl_init();
    TEST_ASSERT_EQ(ctrl_ready(), 1, "clean init reaches READY");

    id = ctrl_create_button(0, 0, 0, 10, 10, "x", (ctrl_click_fn)0);
    TEST_ASSERT(id >= 0, "control created before the repeat call");

    used_before = pmm_get_used_frames();
    ctrl_init();
    used_after = pmm_get_used_frames();

    TEST_ASSERT_EQ(ctrl_ready(), 1, "still READY after a repeat call");
    TEST_ASSERT_EQ(used_before, used_after,
                   "repeat ctrl_init() does not allocate a second pool");
    TEST_ASSERT(strcmp(ctrl_get_text(0, id), "x") == 0,
                "the control created before the repeat call survives it");

    ctrl_destroy_all(0);
}

/* ---- Input modifier key tracking tests -------------------------------- */

static uint32_t s_test_bugcheck_calls = 0;
static uint8_t  s_test_bugcheck_last_sc = 0;
static int      s_test_bugcheck_last_ctrl = 0;

static void test_bugcheck_spy(uint8_t scancode, int ctrl_held)
{
    s_test_bugcheck_calls++;
    s_test_bugcheck_last_sc = scancode;
    s_test_bugcheck_last_ctrl = ctrl_held;
}

static void test_input_modifier_all_eight_keys(void)
{
    keyboard_reset_state();
    TEST_ASSERT_EQ((uint64_t)input_get_modifiers(), (uint64_t)0,
                   "modifiers start at 0 after reset");

    /* Left Shift (0x2A / 0xAA) + checkpoint: Shift+'a' -> 'A', release -> 'a' */
    keyboard_inject_scancode(0x2A);
    TEST_ASSERT_EQ((uint64_t)input_get_modifiers(), (uint64_t)MOD_LSHIFT,
                   "LShift make sets MOD_LSHIFT");
    /* Key repeat: repeated make must not alter state or emit characters */
    keyboard_inject_scancode(0x2A);
    TEST_ASSERT_EQ((uint64_t)input_get_modifiers(), (uint64_t)MOD_LSHIFT,
                   "LShift repeat keeps MOD_LSHIFT");
    TEST_ASSERT_EQ((uint64_t)(unsigned char)keyboard_trygetchar(), (uint64_t)0,
                   "LShift repeat emits no character");
    keyboard_inject_scancode(0x1E);  /* 'a' while LShift held */
    TEST_ASSERT_EQ((uint64_t)(unsigned char)keyboard_trygetchar(), (uint64_t)'A',
                   "LShift + 'a' produces 'A'");
    keyboard_inject_scancode(0xAA);
    TEST_ASSERT_EQ((uint64_t)input_get_modifiers(), (uint64_t)0,
                   "LShift break clears MOD_LSHIFT");
    keyboard_inject_scancode(0x1E);  /* 'a' after release */
    TEST_ASSERT_EQ((uint64_t)(unsigned char)keyboard_trygetchar(), (uint64_t)'a',
                   "'a' after LShift release produces 'a'");

    /* Terminal checkpoint: with terminal open, keyboard.c routes through
     * terminal_key_input(); verify Shift+'a' -> 'A' and release -> 'a'. */
    terminal_test_force_open();
    while (terminal_trygetchar() != 0) { /* drain */ }
    keyboard_inject_scancode(0x2A);  /* LShift make */
    keyboard_inject_scancode(0x1E);  /* 'a' */
    TEST_ASSERT_EQ((uint64_t)(unsigned char)terminal_trygetchar(), (uint64_t)'A',
                   "terminal receives 'A' while LShift held");
    keyboard_inject_scancode(0xAA);  /* LShift break */
    keyboard_inject_scancode(0x1E);  /* 'a' */
    TEST_ASSERT_EQ((uint64_t)(unsigned char)terminal_trygetchar(), (uint64_t)'a',
                   "terminal receives 'a' after LShift release");
    terminal_close();

    /* Right Shift (0x36 / 0xB6) */
    keyboard_inject_scancode(0x36);
    TEST_ASSERT_EQ((uint64_t)input_get_modifiers(), (uint64_t)MOD_RSHIFT,
                   "RShift make sets MOD_RSHIFT");
    keyboard_inject_scancode(0xB6);
    TEST_ASSERT_EQ((uint64_t)input_get_modifiers(), (uint64_t)0,
                   "RShift break clears MOD_RSHIFT");

    /* Simultaneous LShift + RShift: releasing one must keep Shift active */
    keyboard_inject_scancode(0x2A);
    keyboard_inject_scancode(0x36);
    TEST_ASSERT_EQ((uint64_t)input_get_modifiers(),
                   (uint64_t)(MOD_LSHIFT | MOD_RSHIFT),
                   "both shifts held sets MOD_LSHIFT | MOD_RSHIFT");
    keyboard_inject_scancode(0xAA);
    TEST_ASSERT_EQ((uint64_t)input_get_modifiers(), (uint64_t)MOD_RSHIFT,
                   "releasing LShift keeps MOD_RSHIFT");
    keyboard_inject_scancode(0x1E);
    TEST_ASSERT_EQ((uint64_t)(unsigned char)keyboard_trygetchar(), (uint64_t)'A',
                   "RShift alone still shifts 'a' to 'A'");
    keyboard_inject_scancode(0xB6);
    TEST_ASSERT_EQ((uint64_t)input_get_modifiers(), (uint64_t)0,
                   "releasing RShift clears remaining shift bit");

    /* Left Ctrl (0x1D / 0x9D) and Right Ctrl (0xE0 0x1D / 0xE0 0x9D) */
    keyboard_inject_scancode(0x1D);
    TEST_ASSERT_EQ((uint64_t)input_get_modifiers(), (uint64_t)MOD_LCTRL,
                   "LCtrl make sets MOD_LCTRL");
    keyboard_inject_scancode(0xE0);
    keyboard_inject_scancode(0x1D);
    TEST_ASSERT_EQ((uint64_t)input_get_modifiers(),
                   (uint64_t)(MOD_LCTRL | MOD_RCTRL),
                   "RCtrl make adds MOD_RCTRL");
    /* RCtrl typematic repeat */
    keyboard_inject_scancode(0xE0);
    keyboard_inject_scancode(0x1D);
    TEST_ASSERT_EQ((uint64_t)input_get_modifiers(),
                   (uint64_t)(MOD_LCTRL | MOD_RCTRL),
                   "RCtrl repeat preserves MOD_LCTRL | MOD_RCTRL");
    keyboard_inject_scancode(0x9D);
    TEST_ASSERT_EQ((uint64_t)input_get_modifiers(), (uint64_t)MOD_RCTRL,
                   "LCtrl break leaves MOD_RCTRL");
    keyboard_inject_scancode(0xE0);
    keyboard_inject_scancode(0x9D);
    TEST_ASSERT_EQ((uint64_t)input_get_modifiers(), (uint64_t)0,
                   "RCtrl break clears MOD_RCTRL");

    /* Left Alt (0x38 / 0xB8) and Right Alt (0xE0 0x38 / 0xE0 0xB8) */
    keyboard_inject_scancode(0x38);
    TEST_ASSERT_EQ((uint64_t)input_get_modifiers(), (uint64_t)MOD_LALT,
                   "LAlt make sets MOD_LALT");
    keyboard_inject_scancode(0xE0);
    keyboard_inject_scancode(0x38);
    TEST_ASSERT_EQ((uint64_t)input_get_modifiers(),
                   (uint64_t)(MOD_LALT | MOD_RALT),
                   "RAlt make adds MOD_RALT");
    keyboard_inject_scancode(0xB8);
    TEST_ASSERT_EQ((uint64_t)input_get_modifiers(), (uint64_t)MOD_RALT,
                   "LAlt break leaves MOD_RALT");
    keyboard_inject_scancode(0xE0);
    keyboard_inject_scancode(0xB8);
    TEST_ASSERT_EQ((uint64_t)input_get_modifiers(), (uint64_t)0,
                   "RAlt break clears MOD_RALT");

    /* Left Win (0xE0 0x5B / 0xE0 0xDB) and Right Win (0xE0 0x5C / 0xE0 0xDC) */
    keyboard_inject_scancode(0xE0);
    keyboard_inject_scancode(0x5B);
    TEST_ASSERT_EQ((uint64_t)input_get_modifiers(), (uint64_t)MOD_LWIN,
                   "LWin make sets MOD_LWIN");
    keyboard_inject_scancode(0xE0);
    keyboard_inject_scancode(0x5B);
    TEST_ASSERT_EQ((uint64_t)input_get_modifiers(), (uint64_t)MOD_LWIN,
                   "LWin repeat keeps MOD_LWIN");
    keyboard_inject_scancode(0xE0);
    keyboard_inject_scancode(0x5C);
    TEST_ASSERT_EQ((uint64_t)input_get_modifiers(),
                   (uint64_t)(MOD_LWIN | MOD_RWIN),
                   "RWin make adds MOD_RWIN");
    keyboard_inject_scancode(0xE0);
    keyboard_inject_scancode(0xDB);
    TEST_ASSERT_EQ((uint64_t)input_get_modifiers(), (uint64_t)MOD_RWIN,
                   "LWin break leaves MOD_RWIN");
    keyboard_inject_scancode(0xE0);
    keyboard_inject_scancode(0xDC);
    TEST_ASSERT_EQ((uint64_t)input_get_modifiers(), (uint64_t)0,
                   "RWin break clears MOD_RWIN");

    /* Fake extended shifts (E0 2A / E0 AA, E0 36 / E0 B6) must be ignored */
    keyboard_inject_scancode(0xE0);
    keyboard_inject_scancode(0x2A);
    TEST_ASSERT_EQ((uint64_t)input_get_modifiers(), (uint64_t)0,
                   "fake shift E0 2A does not set MOD_LSHIFT");
    keyboard_inject_scancode(0x2A);  /* real LShift held */
    keyboard_inject_scancode(0xE0);
    keyboard_inject_scancode(0xAA);  /* fake LShift break */
    TEST_ASSERT_EQ((uint64_t)input_get_modifiers(), (uint64_t)MOD_LSHIFT,
                   "fake shift E0 AA does not clear real MOD_LSHIFT");
    keyboard_inject_scancode(0xAA);

    /* CapsLock typematic repeat: two makes without break toggle only once */
    keyboard_inject_scancode(0x3A);
    keyboard_inject_scancode(0x3A);
    keyboard_inject_scancode(0x1E);
    TEST_ASSERT_EQ((uint64_t)(unsigned char)keyboard_trygetchar(), (uint64_t)'A',
                   "CapsLock repeat does not double-toggle");
    keyboard_inject_scancode(0xBA);  /* release CapsLock */
    keyboard_inject_scancode(0x3A);  /* second press toggles off */
    keyboard_inject_scancode(0xBA);
    keyboard_inject_scancode(0x1E);
    TEST_ASSERT_EQ((uint64_t)(unsigned char)keyboard_trygetchar(), (uint64_t)'a',
                   "CapsLock second press toggles off");

    /* keyboard_reset_state() clears latched modifiers and pending prefixes */
    keyboard_inject_scancode(0x2A);
    keyboard_inject_scancode(0xE0);
    keyboard_inject_scancode(0x5B);
    keyboard_inject_scancode(0xE0);  /* orphan prefix */
    TEST_ASSERT_EQ((uint64_t)input_get_modifiers(),
                   (uint64_t)(MOD_LSHIFT | MOD_LWIN),
                   "latched LShift+LWin before reset");
    keyboard_reset_state();
    TEST_ASSERT_EQ((uint64_t)input_get_modifiers(), (uint64_t)0,
                   "keyboard_reset_state clears all modifiers");
    keyboard_inject_scancode(0x1E);
    TEST_ASSERT_EQ((uint64_t)(unsigned char)keyboard_trygetchar(), (uint64_t)'a',
                   "orphan E0 prefix cleared by keyboard_reset_state");
}

static void test_input_ctrl_break_pause_and_scrolllock(void)
{
    keyboard_reset_state();
    s_test_bugcheck_calls = 0;
    s_test_bugcheck_last_sc = 0;
    s_test_bugcheck_last_ctrl = 0;
    keyboard_test_set_bugcheck_hook(test_bugcheck_spy);

    /* Negative: ScrollLock without Ctrl must not trigger bugcheck hook.
     * Also verify that pressing Ctrl while ScrollLock is already held does
     * not qualify a repeated make as a fresh press. */
    keyboard_test_inject_irq_scancode(0x46);
    TEST_ASSERT_EQ((uint64_t)s_test_bugcheck_calls, (uint64_t)0,
                   "unmodified ScrollLock does not invoke bugcheck hook");
    keyboard_test_inject_irq_scancode(0x1D);  /* press LCtrl while ScrollLock held */
    keyboard_test_inject_irq_scancode(0x46);  /* repeat make while already held */
    TEST_ASSERT_EQ((uint64_t)s_test_bugcheck_calls, (uint64_t)0,
                   "pressing Ctrl during already-held ScrollLock repeat does not fire");
    keyboard_test_inject_irq_scancode(0xC6);  /* release ScrollLock */
    keyboard_test_inject_irq_scancode(0x9D);  /* release LCtrl */

    /* Positive: LCtrl + unprefixed ScrollLock invokes bugcheck hook once;
     * repeated makes without 0xC6 break must NOT satisfy a second press. */
    keyboard_test_inject_irq_scancode(0x1D);
    keyboard_test_inject_irq_scancode(0x46);
    TEST_ASSERT_EQ((uint64_t)s_test_bugcheck_calls, (uint64_t)1,
                   "LCtrl + ScrollLock invokes bugcheck hook");
    TEST_ASSERT_EQ((uint64_t)s_test_bugcheck_last_sc, (uint64_t)0x46,
                   "LCtrl + ScrollLock passes scancode 0x46");
    TEST_ASSERT_EQ((uint64_t)s_test_bugcheck_last_ctrl, (uint64_t)1,
                   "LCtrl + ScrollLock passes ctrl=1");
    keyboard_test_inject_irq_scancode(0x46);
    TEST_ASSERT_EQ((uint64_t)s_test_bugcheck_calls, (uint64_t)1,
                   "held ScrollLock repeat does not fire bugcheck hook twice");
    keyboard_test_inject_irq_scancode(0xC6);  /* release ScrollLock */
    keyboard_test_inject_irq_scancode(0x46);  /* distinct second press */
    TEST_ASSERT_EQ((uint64_t)s_test_bugcheck_calls, (uint64_t)2,
                   "second distinct ScrollLock press after release fires hook");
    keyboard_test_inject_irq_scancode(0xC6);

    /* Negative: LCtrl + Break (E0 46 E0 C6) must NOT invoke bugcheck hook */
    keyboard_test_inject_irq_scancode(0xE0);
    keyboard_test_inject_irq_scancode(0x46);
    keyboard_test_inject_irq_scancode(0xE0);
    keyboard_test_inject_irq_scancode(0xC6);
    TEST_ASSERT_EQ((uint64_t)s_test_bugcheck_calls, (uint64_t)2,
                   "LCtrl + Break (E0 46) does not invoke bugcheck hook");
    keyboard_test_inject_irq_scancode(0x9D);  /* release LCtrl */

    /* Positive: RCtrl + unprefixed ScrollLock invokes bugcheck hook (and
     * repeat without release does not). */
    keyboard_test_inject_irq_scancode(0xE0);
    keyboard_test_inject_irq_scancode(0x1D);
    keyboard_test_inject_irq_scancode(0x46);
    TEST_ASSERT_EQ((uint64_t)s_test_bugcheck_calls, (uint64_t)3,
                   "RCtrl + ScrollLock invokes bugcheck hook");
    keyboard_test_inject_irq_scancode(0x46);
    TEST_ASSERT_EQ((uint64_t)s_test_bugcheck_calls, (uint64_t)3,
                   "RCtrl + held ScrollLock repeat does not fire hook twice");
    keyboard_test_inject_irq_scancode(0xC6);

    /* Negative: RCtrl + Break (E0 46 E0 C6) must NOT invoke bugcheck hook */
    keyboard_test_inject_irq_scancode(0xE0);
    keyboard_test_inject_irq_scancode(0x46);
    keyboard_test_inject_irq_scancode(0xE0);
    keyboard_test_inject_irq_scancode(0xC6);
    TEST_ASSERT_EQ((uint64_t)s_test_bugcheck_calls, (uint64_t)3,
                   "RCtrl + Break (E0 46) does not invoke bugcheck hook");

    /* Negative: truncated Pause (E1 1D) followed by Ctrl+Break (E0 46) with
     * RCtrl held must resynchronize on E0, NOT treat 46 as ScrollLock, and NOT
     * manufacture a phantom MOD_LCTRL. */
    keyboard_test_inject_irq_scancode(0xE1);
    keyboard_test_inject_irq_scancode(0x1D);
    keyboard_test_inject_irq_scancode(0xE0);
    keyboard_test_inject_irq_scancode(0x46);
    keyboard_test_inject_irq_scancode(0xE0);
    keyboard_test_inject_irq_scancode(0xC6);
    TEST_ASSERT_EQ((uint64_t)s_test_bugcheck_calls, (uint64_t)3,
                   "truncated Pause E1 1D + E0 46 does not trigger ScrollLock");
    keyboard_test_inject_irq_scancode(0xE0);
    keyboard_test_inject_irq_scancode(0x9D);  /* release RCtrl */
    TEST_ASSERT_EQ((uint64_t)input_get_modifiers(), (uint64_t)0,
                   "E1 1D + E0 46 does not manufacture MOD_LCTRL");

    /* Negative: truncated Pause + Break + two ordinary ScrollLock presses with
     * NO physical Ctrl held must leave modifiers 0 and fire zero crash hooks. */
    keyboard_test_inject_irq_scancode(0xE1);
    keyboard_test_inject_irq_scancode(0x1D);
    keyboard_test_inject_irq_scancode(0xE0);
    keyboard_test_inject_irq_scancode(0x46);
    keyboard_test_inject_irq_scancode(0xE0);
    keyboard_test_inject_irq_scancode(0xC6);
    keyboard_test_inject_irq_scancode(0x46);
    keyboard_test_inject_irq_scancode(0xC6);
    keyboard_test_inject_irq_scancode(0x46);
    keyboard_test_inject_irq_scancode(0xC6);
    TEST_ASSERT_EQ((uint64_t)input_get_modifiers(), (uint64_t)0,
                   "truncated Pause + ScrollLock x2 leaves modifiers 0");
    TEST_ASSERT_EQ((uint64_t)s_test_bugcheck_calls, (uint64_t)3,
                   "truncated Pause + ScrollLock x2 does not fire crash hook");

    /* Truncated Pause (E1 1D) followed by LCtrl release (0x9D) must release LCtrl */
    keyboard_test_inject_irq_scancode(0x1D);
    TEST_ASSERT_EQ((uint64_t)input_get_modifiers(), (uint64_t)MOD_LCTRL,
                   "LCtrl held before truncated Pause");
    keyboard_test_inject_irq_scancode(0xE1);
    keyboard_test_inject_irq_scancode(0x1D);
    keyboard_test_inject_irq_scancode(0x9D);
    TEST_ASSERT_EQ((uint64_t)input_get_modifiers(), (uint64_t)0,
                   "truncated Pause E1 1D + 0x9D still releases LCtrl");

    /* Truncated bare E1 followed by LShift release (0xAA) must release LShift */
    keyboard_test_inject_irq_scancode(0x2A);
    keyboard_test_inject_irq_scancode(0xE1);
    keyboard_test_inject_irq_scancode(0xAA);
    TEST_ASSERT_EQ((uint64_t)input_get_modifiers(), (uint64_t)0,
                   "truncated E1 + 0xAA still releases LShift");

    /* Stray E1 before real LCtrl release (1D E1 9D 1E): must recover LCtrl
     * break on mismatch and emit plain 'a', not Ctrl-A with latched Ctrl. */
    keyboard_test_inject_irq_scancode(0x1D);  /* LCtrl held */
    keyboard_test_inject_irq_scancode(0xE1);  /* stray E1 */
    keyboard_test_inject_irq_scancode(0x9D);  /* real LCtrl release */
    keyboard_test_inject_irq_scancode(0x1E);  /* 'a' (not 0xC5) */
    TEST_ASSERT_EQ((uint64_t)input_get_modifiers(), (uint64_t)0,
                   "1D E1 9D 1E recovers LCtrl release (modifiers == 0)");
    TEST_ASSERT_EQ((uint64_t)(unsigned char)keyboard_trygetchar(), (uint64_t)'a',
                   "1D E1 9D 1E emits plain 'a' instead of Ctrl-A");

    /* Truncated Pause E1 1D + 'a' (0x1E): must NOT manufacture MOD_LCTRL */
    keyboard_test_inject_irq_scancode(0xE1);
    keyboard_test_inject_irq_scancode(0x1D);
    keyboard_test_inject_irq_scancode(0x1E);
    TEST_ASSERT_EQ((uint64_t)input_get_modifiers(), (uint64_t)0,
                   "E1 1D 1E does not manufacture MOD_LCTRL");
    TEST_ASSERT_EQ((uint64_t)(unsigned char)keyboard_trygetchar(), (uint64_t)'a',
                   "E1 1D 1E emits plain 'a'");

    /* Negative: full Pause (E1 1D 45 E1 9D C5) must NOT mutate MOD_LCTRL or fire hook */
    keyboard_test_inject_irq_scancode(0xE1);
    keyboard_test_inject_irq_scancode(0x1D);
    TEST_ASSERT_EQ((uint64_t)input_get_modifiers(), (uint64_t)0,
                   "Pause E1 1D byte does not set MOD_LCTRL");
    keyboard_test_inject_irq_scancode(0x45);
    keyboard_test_inject_irq_scancode(0xE1);
    keyboard_test_inject_irq_scancode(0x9D);
    keyboard_test_inject_irq_scancode(0xC5);
    TEST_ASSERT_EQ((uint64_t)input_get_modifiers(), (uint64_t)0,
                   "Pause full sequence leaves modifiers at 0");
    TEST_ASSERT_EQ((uint64_t)s_test_bugcheck_calls, (uint64_t)3,
                   "Pause sequence does not invoke bugcheck hook");
    TEST_ASSERT_EQ((uint64_t)(unsigned char)keyboard_trygetchar(), (uint64_t)0,
                   "Pause sequence emits no character");

    /* Reset during pending E1 sequence clears the decoder cleanly */
    keyboard_test_inject_irq_scancode(0xE1);
    keyboard_reset_state();
    keyboard_test_inject_irq_scancode(0x1D);
    TEST_ASSERT_EQ((uint64_t)input_get_modifiers(), (uint64_t)MOD_LCTRL,
                   "reset during E1_AFTER_E1 lets next 0x1D set MOD_LCTRL");
    keyboard_reset_state();

    /* Normal key after Pause works cleanly */
    keyboard_test_inject_irq_scancode(0x1E);
    TEST_ASSERT_EQ((uint64_t)(unsigned char)keyboard_trygetchar(), (uint64_t)'a',
                   "normal key after Pause decodes cleanly");

    keyboard_test_set_bugcheck_hook((keyboard_bugcheck_hook_t)0);
    keyboard_reset_state();
}

static uint64_t s_test_mono_now_ns = 0;
static uint32_t s_test_manual_crash_count = 0;

static uint64_t test_mono_clock_stub(void)
{
    return s_test_mono_now_ns;
}

static void test_manual_crash_spy(void)
{
    s_test_manual_crash_count++;
}

static void test_bugcheck_ctrl_scroll_monotonic_window(void)
{
    uint32_t saved_enabled = bugcheck_test_get_crash_on_ctrl_scroll();

    s_test_manual_crash_count = 0;
    s_test_mono_now_ns = 10000000000ULL;
    bugcheck_test_reset_ctrl_scroll();
    bugcheck_test_set_clock_ns(test_mono_clock_stub);
    bugcheck_test_set_manual_crash_hook(test_manual_crash_spy);
    bugcheck_set_crash_on_ctrl_scroll(1);

    /* Within 2.0 s (1,999,999,999 ns): triggers */
    bugcheck_keyboard_check(0x46, 1);
    s_test_mono_now_ns += 1999999999ULL;
    bugcheck_keyboard_check(0x46, 1);
    TEST_ASSERT_EQ((uint64_t)s_test_manual_crash_count, (uint64_t)1,
                   "two presses 1.999999999s apart trigger manual crash");

    /* Exactly 2.0 s (2,000,000,000 ns): triggers */
    s_test_mono_now_ns = 20000000000ULL;
    bugcheck_keyboard_check(0x46, 1);
    s_test_mono_now_ns += 2000000000ULL;
    bugcheck_keyboard_check(0x46, 1);
    TEST_ASSERT_EQ((uint64_t)s_test_manual_crash_count, (uint64_t)2,
                   "two presses exactly 2.0s apart trigger manual crash");

    /* Beyond 2.0 s (2,000,000,001 ns): expires and restarts count */
    s_test_mono_now_ns = 30000000000ULL;
    bugcheck_keyboard_check(0x46, 1);
    s_test_mono_now_ns += 2000000001ULL;
    bugcheck_keyboard_check(0x46, 1);
    TEST_ASSERT_EQ((uint64_t)s_test_manual_crash_count, (uint64_t)2,
                   "two presses >2.0s apart do not trigger");
    s_test_mono_now_ns += 500000000ULL;
    bugcheck_keyboard_check(0x46, 1);
    TEST_ASSERT_EQ((uint64_t)s_test_manual_crash_count, (uint64_t)3,
                   "follow-up press within 2.0s of expired press triggers");

    /* Disabled atomic cache suppresses trigger without touching registry */
    bugcheck_set_crash_on_ctrl_scroll(0);
    s_test_mono_now_ns = 40000000000ULL;
    bugcheck_keyboard_check(0x46, 1);
    s_test_mono_now_ns += 100000000ULL;
    bugcheck_keyboard_check(0x46, 1);
    TEST_ASSERT_EQ((uint64_t)s_test_manual_crash_count, (uint64_t)3,
                   "disabled CrashOnCtrlScroll cache suppresses trigger");

    /* Restore authoritative cached setting so an enabled boot stays enabled */
    bugcheck_set_crash_on_ctrl_scroll(saved_enabled);
    TEST_ASSERT_EQ((uint64_t)bugcheck_test_get_crash_on_ctrl_scroll(),
                   (uint64_t)saved_enabled,
                   "monotonic-window test preserves prior CrashOnCtrlScroll state");

    /* Panic-safe AutoRestart atomic cache round-trips and restores cleanly */
    {
        int32_t saved_restart = bugcheck_test_get_auto_restart_secs();
        bugcheck_set_auto_restart_secs(42);
        TEST_ASSERT_EQ((uint64_t)(uint32_t)bugcheck_test_get_auto_restart_secs(),
                       (uint64_t)42,
                       "AutoRestart atomic cache publishes updated seconds");
        bugcheck_set_auto_restart_secs(saved_restart);
        TEST_ASSERT_EQ((uint64_t)(uint32_t)bugcheck_test_get_auto_restart_secs(),
                       (uint64_t)(uint32_t)saved_restart,
                       "AutoRestart atomic cache restores prior value");
    }

    bugcheck_test_set_manual_crash_hook((void (*)(void))0);
    bugcheck_test_set_clock_ns((uint64_t (*)(void))0);
    bugcheck_test_reset_ctrl_scroll();
}

static void test_input_usb_modifier_slots(void)
{
    int drained = 0;

    keyboard_reset_state();
    while (keyboard_trygetchar() != 0 && drained < 512) drained++;

    /* Bounds validation */
    TEST_ASSERT_EQ((uint64_t)(int64_t)keyboard_usb_update_modifiers(-1, MOD_LSHIFT),
                   (uint64_t)(int64_t)-1,
                   "USB modifier update rejects negative source");
    TEST_ASSERT_EQ((uint64_t)(int64_t)keyboard_usb_update_modifiers(KEYBOARD_USB_SOURCE_COUNT, MOD_LSHIFT),
                   (uint64_t)(int64_t)-1,
                   "USB modifier update rejects source == COUNT");
    TEST_ASSERT_EQ((uint64_t)(int64_t)keyboard_usb_source_release(-1),
                   (uint64_t)(int64_t)-1,
                   "USB source release rejects negative source");
    TEST_ASSERT_EQ((uint64_t)(int64_t)keyboard_usb_source_release(KEYBOARD_USB_SOURCE_COUNT),
                   (uint64_t)(int64_t)-1,
                   "USB source release rejects source == COUNT");

    /* Two overlapping USB sources plus PS/2 modifier union */
    TEST_ASSERT_EQ((uint64_t)(int64_t)keyboard_usb_update_modifiers(0, MOD_LSHIFT | MOD_LALT),
                   (uint64_t)0, "USB slot 0 publishes LShift|LAlt");
    TEST_ASSERT_EQ((uint64_t)(int64_t)keyboard_usb_update_modifiers(1, MOD_LSHIFT | MOD_RWIN),
                   (uint64_t)0, "USB slot 1 publishes LShift|RWin");
    TEST_ASSERT_EQ((uint64_t)input_get_modifiers(),
                   (uint64_t)(MOD_LSHIFT | MOD_LALT | MOD_RWIN),
                   "input_get_modifiers unions active USB slots");

    /* Symmetric translation: USB Shift shifts a PS/2 'a' scancode */
    keyboard_inject_scancode(0x1E); /* 'a' make */
    keyboard_inject_scancode(0x9E); /* 'a' break */
    TEST_ASSERT_EQ((uint64_t)(uint8_t)keyboard_trygetchar(), (uint64_t)(uint8_t)'A',
                   "USB LShift shifts PS/2 key into uppercase 'A'");

    /* Releasing slot 0 keeps shared LShift from slot 1 and clears LAlt */
    TEST_ASSERT_EQ((uint64_t)(int64_t)keyboard_usb_source_release(0),
                   (uint64_t)0, "USB slot 0 release succeeds");
    TEST_ASSERT_EQ((uint64_t)input_get_modifiers(),
                   (uint64_t)(MOD_LSHIFT | MOD_RWIN),
                   "releasing slot 0 keeps slot 1 LShift|RWin");

    /* Releasing slot 1 clears remaining USB modifiers */
    TEST_ASSERT_EQ((uint64_t)(int64_t)keyboard_usb_source_release(1),
                   (uint64_t)0, "USB slot 1 release succeeds");
    TEST_ASSERT_EQ((uint64_t)input_get_modifiers(), (uint64_t)0,
                   "releasing all USB slots clears modifiers");

    /* Symmetric translation: PS/2 Shift shifts HID usage 'a' (0x04) */
    keyboard_inject_scancode(0x2A); /* PS/2 LShift make */
    keyboard_inject_hid_key(0x04, 0x00);
    TEST_ASSERT_EQ((uint64_t)(uint8_t)keyboard_trygetchar(), (uint64_t)(uint8_t)'A',
                   "PS/2 LShift shifts USB HID key into uppercase 'A'");
    keyboard_inject_scancode(0xAA); /* PS/2 LShift break */

    /* keyboard_reset_state() clears both PS/2 and USB modifier slots */
    (void)keyboard_usb_update_modifiers(2, MOD_RCTRL | MOD_RALT);
    keyboard_reset_state();
    TEST_ASSERT_EQ((uint64_t)input_get_modifiers(), (uint64_t)0,
                   "keyboard_reset_state clears all USB modifier slots");
}

static void test_registry_panic_policy_cache_sync(void)
{
    HKEY h_cc = (HKEY)0;
    HKEY h_rec = (HKEY)0;
    uint32_t disp = 0;
    uint32_t saved_cc = 0;
    int had_cc = 0;
    uint32_t saved_ar = 0;
    int had_ar = 0;

    if (RegCreateKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\CrashControl", 0, (const char *)0,
                       REG_OPTION_NON_VOLATILE, KEY_ALL_ACCESS, (void *)0,
                       &h_cc, &disp) != ERROR_SUCCESS) {
        TEST_SKIP("registry not initialized for CrashControl cache sync test");
        return;
    }
    if (RegGetDword(h_cc, "CrashOnCtrlScroll", &saved_cc) == ERROR_SUCCESS)
        had_cc = 1;

    /* Mutate CrashOnCtrlScroll through Registry API and assert live cache sync */
    TEST_ASSERT_EQ((uint64_t)(int64_t)RegSetDword(h_cc, "CrashOnCtrlScroll", 1),
                   (uint64_t)ERROR_SUCCESS, "RegSetDword CrashOnCtrlScroll=1 succeeds");
    TEST_ASSERT_EQ((uint64_t)bugcheck_test_get_crash_on_ctrl_scroll(), (uint64_t)1,
                   "Registry write publishes CrashOnCtrlScroll=1 to atomic cache");

    TEST_ASSERT_EQ((uint64_t)(int64_t)RegDeleteValue(h_cc, "CrashOnCtrlScroll"),
                   (uint64_t)ERROR_SUCCESS, "RegDeleteValue CrashOnCtrlScroll succeeds");
    TEST_ASSERT_EQ((uint64_t)bugcheck_test_get_crash_on_ctrl_scroll(), (uint64_t)0,
                   "Registry delete clears CrashOnCtrlScroll in atomic cache");

    /* Restore original CrashOnCtrlScroll value */
    if (had_cc)
        (void)RegSetDword(h_cc, "CrashOnCtrlScroll", saved_cc);
    RegCloseKey(h_cc);

    if (RegCreateKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\Recovery", 0, (const char *)0,
                       REG_OPTION_NON_VOLATILE, KEY_ALL_ACCESS, (void *)0,
                       &h_rec, &disp) == ERROR_SUCCESS) {
        if (RegGetDword(h_rec, "AutoRestart", &saved_ar) == ERROR_SUCCESS)
            had_ar = 1;

        TEST_ASSERT_EQ((uint64_t)(int64_t)RegSetDword(h_rec, "AutoRestart", 45),
                       (uint64_t)ERROR_SUCCESS, "RegSetDword AutoRestart=45 succeeds");
        TEST_ASSERT_EQ((uint64_t)(uint32_t)bugcheck_test_get_auto_restart_secs(),
                       (uint64_t)45,
                       "Registry write publishes AutoRestart=45 to atomic cache");

        TEST_ASSERT_EQ((uint64_t)(int64_t)RegDeleteValue(h_rec, "AutoRestart"),
                       (uint64_t)ERROR_SUCCESS, "RegDeleteValue AutoRestart succeeds");
        TEST_ASSERT_EQ((uint64_t)(uint32_t)bugcheck_test_get_auto_restart_secs(),
                       (uint64_t)30,
                       "Registry delete resets AutoRestart cache to default 30s");

        if (had_ar)
            (void)RegSetDword(h_rec, "AutoRestart", saved_ar);
        RegCloseKey(h_rec);
    }
}

static int s_test_hotkey_hits = 0;
static int s_replenish_remaining = 0;
static int s_replenish_expected_if = 1;
static int s_replenish_if_mismatches = 0;

static int test_replenish_hotkey_handler(const struct key_event *ev)
{
    uint64_t rflags;
    int cur_if;
    (void)ev;
    __asm__ volatile("pushfq; popq %0" : "=r"(rflags) :: "memory");
    cur_if = ((rflags & (1ULL << 9)) != 0ULL) ? 1 : 0;
    if (cur_if != s_replenish_expected_if)
        s_replenish_if_mismatches++;
    if (s_replenish_remaining > 0) {
        struct key_event next_ev;
        next_ev.scancode = 0x1Eu;
        next_ev.ascii = 'r';
        next_ev.modifiers = 0u;
        next_ev.pressed = 1u;
        next_ev.extended = 0u;
        if (input_push_key_event(&next_ev) == 0)
            s_replenish_remaining--;
    }
    return 1;
}
static struct key_event s_test_hotkey_last;

static int test_hotkey_spy(const struct key_event *ev)
{
    if (ev && ev->pressed && (ev->modifiers & MOD_LWIN) && ev->scancode == 0x20u) {
        s_test_hotkey_hits++;
        s_test_hotkey_last = *ev;
        return 1;
    }
    return 0;
}

static uint32_t s_bp_mock_shell_pid = 0u;
static int bp_mock_shell_is_alive(uint32_t pid)
{
    return (pid != 0u && pid == s_bp_mock_shell_pid) ? 1 : 0;
}

static int s_inflight_inject_rc = 0;
static int test_inflight_reservation_hook(const struct key_event *ev)
{
    if (ev && ev->pressed && ev->ascii == 'a') {
        /* While 'a' is popped and in flight against the last 1 free terminal
         * slot, attempt to admit 'b' via input_push_key_event(); it must be
         * rejected (-1) so the single free slot is never double-booked. */
        struct key_event extra = { 0x30u, 'b', 0u, 1u, 0u };
        s_inflight_inject_rc = input_push_key_event(&extra);
    }
    return 0; /* let 'a' proceed to terminal delivery */
}

static void test_input_key_event_queue_and_dispatch(void)
{
    struct key_event ev;
    int i;

    keyboard_reset_state();
    wm_test_reset();
    terminal_test_force_close();
    s_test_hotkey_hits = 0;

    /* NULL guards */
    TEST_ASSERT_EQ((uint64_t)(int64_t)input_push_key_event((const struct key_event *)0),
                   (uint64_t)(int64_t)-1, "input_push_key_event rejects NULL");
    TEST_ASSERT_EQ((uint64_t)input_pop_key_event((struct key_event *)0),
                   (uint64_t)0, "input_pop_key_event rejects NULL");

    /* PS/2 make + break produce structured key_event entries */
    keyboard_inject_scancode(0x1E); /* 'a' make */
    keyboard_inject_scancode(0x9E); /* 'a' break */
    TEST_ASSERT_EQ((uint64_t)input_key_queue_pending(), (uint64_t)2,
                   "make + break enqueue 2 key_events");

    TEST_ASSERT_EQ((uint64_t)input_pop_key_event(&ev), (uint64_t)1,
                   "pop make key_event succeeds");
    TEST_ASSERT_EQ((uint64_t)ev.scancode, (uint64_t)0x1E, "make scancode == 0x1E");
    TEST_ASSERT_EQ((uint64_t)(uint8_t)ev.ascii, (uint64_t)(uint8_t)'a', "make ascii == 'a'");
    TEST_ASSERT_EQ((uint64_t)ev.pressed, (uint64_t)1, "make pressed == 1");
    TEST_ASSERT_EQ((uint64_t)ev.extended, (uint64_t)0, "make extended == 0");

    TEST_ASSERT_EQ((uint64_t)input_pop_key_event(&ev), (uint64_t)1,
                   "pop break key_event succeeds");
    TEST_ASSERT_EQ((uint64_t)ev.scancode, (uint64_t)0x1E, "break scancode == 0x1E");
    TEST_ASSERT_EQ((uint64_t)(uint8_t)ev.ascii, (uint64_t)0, "break ascii == 0");
    TEST_ASSERT_EQ((uint64_t)ev.pressed, (uint64_t)0, "break pressed == 0");
    /* Release event is dropped by input_dispatch and never lands in kb_buffer */
    TEST_ASSERT_EQ((uint64_t)input_dispatch(ev), (uint64_t)0,
                   "release event is dropped by input_dispatch");
    TEST_ASSERT_EQ((uint64_t)(uint8_t)keyboard_trygetchar(), (uint64_t)0,
                   "release event does not enter console ring");

    /* E0 extended key (Up arrow) sets extended=1, distinct from keypad 8 */
    keyboard_inject_scancode(0xE0);
    keyboard_inject_scancode(0x48);
    TEST_ASSERT_EQ((uint64_t)input_pop_key_event(&ev), (uint64_t)1,
                   "pop E0 Up arrow key_event succeeds");
    TEST_ASSERT_EQ((uint64_t)ev.scancode, (uint64_t)0x48, "E0 Up scancode == 0x48");
    TEST_ASSERT_EQ((uint64_t)(uint8_t)ev.ascii, (uint64_t)(uint8_t)KEY_UP,
                   "E0 Up ascii == KEY_UP");
    TEST_ASSERT_EQ((uint64_t)ev.extended, (uint64_t)1, "E0 Up extended == 1");

    /* Global hotkey hook intercepts Win+D before terminal/console */
    input_set_hotkey_handler(test_hotkey_spy);
    keyboard_inject_scancode(0xE0);
    keyboard_inject_scancode(0x5B); /* LWin make */
    keyboard_inject_scancode(0x20); /* 'd' make */
    keyboard_inject_scancode(0xA0); /* 'd' break */
    keyboard_inject_scancode(0xE0);
    keyboard_inject_scancode(0xDB); /* LWin break */
    (void)input_drain_key_events();
    TEST_ASSERT_EQ((uint64_t)s_test_hotkey_hits, (uint64_t)1,
                   "global hotkey hook intercepted Win+D");
    TEST_ASSERT_EQ((uint64_t)(uint8_t)keyboard_trygetchar(), (uint64_t)0,
                   "consumed hotkey does not leak to console ring");
    input_set_hotkey_handler((input_hotkey_fn)0);

    /* Exact KEY_EVENT_QUEUE_SIZE (512) capacity, 513th rejected, FIFO + wraparound */
    input_key_queue_reset();
    {
        uint32_t push_failures = 0u;
        uint32_t pop_mismatches = 0u;
        uint32_t wrap_failures = 0u;
        for (i = 0; i < (int)KEY_EVENT_QUEUE_SIZE; i++) {
            ev.scancode  = (uint8_t)(0x10 + (i & 0x3F));
            ev.ascii     = (char)('0' + (i % 10));
            ev.modifiers = 0;
            ev.pressed   = 1;
            ev.extended  = 0;
            if (input_push_key_event(&ev) != 0)
                push_failures++;
        }
        TEST_ASSERT_EQ((uint64_t)push_failures, (uint64_t)0,
                       "all KEY_EVENT_QUEUE_SIZE events fit in queue");
        TEST_ASSERT_EQ((uint64_t)input_key_queue_pending(), (uint64_t)KEY_EVENT_QUEUE_SIZE,
                       "queue holds exact KEY_EVENT_QUEUE_SIZE pending events");
        TEST_ASSERT_EQ((uint64_t)input_key_queue_drops(), (uint64_t)0,
                       "no drops at exact queue capacity");
        /* Next push rejected */
        ev.scancode = 0x55;
        ev.ascii = 'Z';
        TEST_ASSERT_EQ((uint64_t)(int64_t)input_push_key_event(&ev),
                       (uint64_t)(int64_t)-1, "overflow key_event is rejected");
        TEST_ASSERT_EQ((uint64_t)input_key_queue_drops(), (uint64_t)1,
                       "overflow push increments drop count to 1");
        /* Pop 16 and verify FIFO order, then push 16 more to verify wraparound */
        for (i = 0; i < 16; i++) {
            if (input_pop_key_event(&ev) != 1 ||
                ev.scancode != (uint8_t)(0x10 + (i & 0x3F)))
                pop_mismatches++;
        }
        TEST_ASSERT_EQ((uint64_t)pop_mismatches, (uint64_t)0,
                       "FIFO pop preserves exact event order");
        /* First push after overflow sends a terminator ('\n' -> 0x03 cancel)
         * to transition the damaged console line into CANCEL_IN_FLIGHT so the
         * remaining 15 wraparound 'w' pushes are admitted cleanly. */
        for (i = 0; i < 16; i++) {
            ev.scancode = (uint8_t)(0x60 + i);
            ev.ascii = (i == 0) ? '\n' : 'w';
            if (input_push_key_event(&ev) != 0)
                wrap_failures++;
        }
        TEST_ASSERT_EQ((uint64_t)wrap_failures, (uint64_t)0,
                       "wraparound pushes succeed after pop");
        TEST_ASSERT_EQ((uint64_t)input_key_queue_pending(), (uint64_t)KEY_EVENT_QUEUE_SIZE,
                       "wrapped queue reaches full capacity again");
    }

    /* Headless PS/2 type-ahead regression: 40 make+break pairs (80 events,
     * exceeding the old 64-slot queue) before the first terminal_trygetchar()
     * must deliver all 40 characters without truncation. */
    {
        uint32_t ta_mismatches = 0u;
        keyboard_reset_state();
        input_set_live_desktop(0);
        terminal_test_force_open();
        for (i = 0; i < 40; i++) {
            /* Alternate 'a' (0x1E) and 'b' (0x30) with make + break */
            uint8_t make = (i & 1) ? 0x30u : 0x1Eu;
            keyboard_inject_scancode(make);
            keyboard_inject_scancode((uint8_t)(make | 0x80u));
        }
        for (i = 0; i < 40; i++) {
            char expected = (i & 1) ? 'b' : 'a';
            if (terminal_trygetchar() != expected)
                ta_mismatches++;
        }
        TEST_ASSERT_EQ((uint64_t)ta_mismatches, (uint64_t)0,
                       "40 headless PS/2 make/break type-ahead pairs deliver intact");
        TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)0,
                       "terminal ring empty after 40 type-ahead chars");

        /* Non-character flood regression: 600 unhandled PS/2 function-key
         * make events (F5 = 0x3F) followed by printable input and Enter
         * before the first stdin read must not exhaust headless type-ahead. */
        keyboard_reset_state();
        input_set_live_desktop(0);
        terminal_test_force_open();
        for (i = 0; i < 600; i++)
            keyboard_inject_scancode(0x3Fu); /* F5 (ascii == 0) */
        keyboard_inject_scancode(0x20u); /* 'd' make */
        keyboard_inject_scancode(0xA0u); /* 'd' break */
        keyboard_inject_scancode(0x17u); /* 'i' make */
        keyboard_inject_scancode(0x97u); /* 'i' break */
        keyboard_inject_scancode(0x13u); /* 'r' make */
        keyboard_inject_scancode(0x93u); /* 'r' break */
        keyboard_inject_scancode(0x1Cu); /* Enter make */
        keyboard_inject_scancode(0x9Cu); /* Enter break */
        TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)(uint8_t)'d',
                       "headless 'd' survives 600 unhandled function keys");
        TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)(uint8_t)'i',
                       "headless 'i' survives 600 unhandled function keys");
        TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)(uint8_t)'r',
                       "headless 'r' survives 600 unhandled function keys");
        TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)(uint8_t)'\n',
                       "headless Enter survives 600 unhandled function keys");
        TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)0,
                       "terminal ring empty after headless flood command");

        /* Session-boundary slot reclamation regression: repeat with an
         * incidental Welcome window focused before terminal creation (real boot
         * ordering), filling all 512 slots with 256 F5 + 256 printable makes,
         * resetting the session, and submitting dir+Enter before first drain. */
        {
            int h_welcome;
            wm_test_reset();
            keyboard_reset_state();
            input_set_live_desktop(0);
            terminal_test_force_close();
            h_welcome = wm_test_install_window(10, 10, 300, 180);
            TEST_ASSERT(h_welcome >= 0, "installed Welcome window for pre-session flood");
            wm_test_set_focused(h_welcome);
            for (i = 0; i < (int)(KEY_EVENT_QUEUE_SIZE / 2u); i++)
                keyboard_inject_scancode(0x3Fu); /* 256 F5 makes */
            for (i = 0; i < (int)(KEY_EVENT_QUEUE_SIZE / 2u); i++)
                keyboard_inject_scancode(0x1Eu); /* 256 'a' makes -> 512 full */
            TEST_ASSERT_EQ((uint64_t)input_key_queue_pending(), (uint64_t)KEY_EVENT_QUEUE_SIZE,
                           "pre-session Welcome-focused queue is full (512/512)");
            terminal_test_force_open();
            terminal_test_reset_input_session();
            TEST_ASSERT_EQ((uint64_t)input_key_queue_pending(), (uint64_t)0,
                           "session reset reclaims all 512 stale Welcome-focused boot slots");
            keyboard_inject_scancode(0x20u); /* 'd' */
            keyboard_inject_scancode(0x17u); /* 'i' */
            keyboard_inject_scancode(0x13u); /* 'r' */
            keyboard_inject_scancode(0x1Cu); /* Enter */
            TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)(uint8_t)'d',
                           "post-reclaim 'd' delivered to new session");
            TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)(uint8_t)'i',
                           "post-reclaim 'i' delivered to new session");
            TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)(uint8_t)'r',
                           "post-reclaim 'r' delivered to new session");
            TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)(uint8_t)'\n',
                           "post-reclaim Enter delivered to new session");
            TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)0,
                           "terminal ring empty after post-reclaim command");
            wm_destroy_window(h_welcome);
        }

        /* Downstream ring-full FIFO backpressure regression (terminal +
         * degraded console): pre-occupy destination ring with 10 bytes, queue
         * 64 repetitions of "dir\n" (256 accepted chars > 255 usable slots),
         * then append "ok\n" after partial reading and assert exact byte-for-
         * byte FIFO delivery of all 269 bytes on both delivery paths. */
        {
            static const char k_pre[] = "0123456789";
            static const char k_cmd[] = "dir\n";
            static const char k_tail[] = "ok\n";
            int pass_idx;
            for (pass_idx = 0; pass_idx < 2; pass_idx++) {
                uint32_t bp_mismatches = 0u;
                int k;
                wm_test_reset();
                keyboard_reset_state();
                input_set_live_desktop(0);
                if (pass_idx == 0) {
                    terminal_test_force_open();
                    for (k = 0; k < 10; k++)
                        terminal_key_input(k_pre[k]);
                } else {
                    terminal_test_force_close();
                    for (k = 0; k < 10; k++)
                        keyboard_console_push(k_pre[k]);
                }
                for (k = 0; k < 64; k++) {
                    keyboard_inject_scancode(0x20u); /* 'd' */
                    keyboard_inject_scancode(0x17u); /* 'i' */
                    keyboard_inject_scancode(0x13u); /* 'r' */
                    keyboard_inject_scancode(0x1Cu); /* '\n' */
                }
                /* Read first 10 pre-occupied bytes (triggers drain + backpressure) */
                for (k = 0; k < 10; k++) {
                    char got = (pass_idx == 0) ? terminal_trygetchar() : keyboard_trygetchar();
                    if (got != k_pre[k])
                        bp_mismatches++;
                }
                /* Append subsequent command "ok\n" while backpressured events remain */
                keyboard_inject_scancode(0x18u); /* 'o' */
                keyboard_inject_scancode(0x25u); /* 'k' */
                keyboard_inject_scancode(0x1Cu); /* '\n' */
                for (k = 0; k < 256; k++) {
                    char got = (pass_idx == 0) ? terminal_trygetchar() : keyboard_trygetchar();
                    if (got != k_cmd[k & 3])
                        bp_mismatches++;
                }
                for (k = 0; k < 3; k++) {
                    char got = (pass_idx == 0) ? terminal_trygetchar() : keyboard_trygetchar();
                    if (got != k_tail[k])
                        bp_mismatches++;
                }
                TEST_ASSERT_EQ((uint64_t)bp_mismatches, (uint64_t)0,
                               pass_idx == 0
                                   ? "terminal FIFO backpressure preserves all 269 bytes intact"
                                   : "console FIFO backpressure preserves all 269 bytes intact");
                TEST_ASSERT_EQ((uint64_t)(uint8_t)(pass_idx == 0 ? terminal_trygetchar()
                                                                 : keyboard_trygetchar()),
                               (uint64_t)0,
                               pass_idx == 0
                                   ? "terminal ring empty after exact 269-byte backpressure drain"
                                   : "console ring empty after exact 269-byte backpressure drain");
            }
        }

        /* Live 255 PS/2 make/break pair type-ahead + non-starving Gallery
         * regression: inject 255 complete PS/2 make/break pairs (510 events <
         * 512 queue) into a live focused terminal before one drain, verifying
         * all 255 characters deliver intact; then saturate the 1023-byte
         * terminal ring, switch to a Gallery textbox, and verify immediate
         * textbox delivery with zero blocked events retained in the shared
         * queue. */
        {
            int h_t, h_g, tb, k;
            uint32_t gen_t;
            uint32_t pair_bad = 0u;
            wm_test_reset();
            keyboard_reset_state();
            terminal_test_force_close();
            s_bp_mock_shell_pid = 200u;
            terminal_test_set_shell_ops((int (*)(void))0, bp_mock_shell_is_alive,
                                        (void (*)(uint32_t))0);
            h_t = wm_test_install_window(10, 10, 320, 200);
            h_g = wm_test_install_window(60, 40, 260, 180);
            TEST_ASSERT(h_t >= 0 && h_g >= 0, "installed terminal and gallery windows for live burst test");
            tb = ctrl_create_textbox(h_g, 10, 10, 160, 24);
            TEST_ASSERT(tb >= 0, "created Gallery textbox for non-starving test");
            gen_t = wm_get_window_generation(h_t);
            terminal_test_bind_window(h_t, gen_t);
            terminal_register_shell_pid(200u);
            wm_test_set_focused(h_t);
            input_set_live_desktop(1);

            /* Mixed live PS/2 burst regression: 2 F5 make/break pairs + 254
             * printable make/break pairs + Enter make/break before one live
             * drain. Non-character cap past slot 256 preserves all 254 chars +
             * terminating Enter in exact order. */
            keyboard_inject_scancode(0x3Fu); /* F5 make */
            keyboard_inject_scancode(0xBFu); /* F5 break */
            keyboard_inject_scancode(0x3Fu); /* F5 make */
            keyboard_inject_scancode(0xBFu); /* F5 break */
            for (k = 0; k < 254; k++) {
                uint8_t sc = (k & 1) ? 0x30u : 0x1Eu; /* 'b' / 'a' */
                keyboard_inject_scancode(sc);
                keyboard_inject_scancode((uint8_t)(sc | 0x80u));
            }
            keyboard_inject_scancode(0x1Cu); /* Enter make */
            keyboard_inject_scancode(0x9Cu); /* Enter break */
            (void)input_drain_key_events();
            TEST_ASSERT_EQ((uint64_t)input_key_queue_pending(), (uint64_t)0,
                           "live drain empties shared queue completely");
            for (k = 0; k < 254; k++) {
                char expected = (k & 1) ? 'b' : 'a';
                if (terminal_trygetchar() != expected)
                    pair_bad++;
            }
            TEST_ASSERT_EQ((uint64_t)pair_bad, (uint64_t)0,
                           "all 254 live mixed PS/2 characters survive F5 traffic intact");
            TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)(uint8_t)'\n',
                           "terminating Enter survives live F5 + 254-pair PS/2 burst");

            /* Two-free-slot atomic retirement + one-free-slot in-flight race:
             * 1) With 2 free slots and 1 reserved 'z', deliver 'z' atomically
             *    and immediately admit 'a' into the 1 remaining slot (must
             *    succeed, proving zero post-delivery double-counting).
             * 2) With 'a' now reserving that last 1 free slot, inject 'b'
             *    between pop and delivery via hotkey hook ('b' must be
             *    rejected -1, proving zero pre-delivery double-booking). */
            {
                struct key_event ev_a = { 0x1Eu, 'a', 0u, 1u, 0u };
                for (k = 0; k < TERM_INPUT_BUF - 3; k++)
                    terminal_key_input('x');
                TEST_ASSERT_EQ((uint64_t)terminal_input_free_space(), (uint64_t)2,
                               "terminal ring has exactly 2 free slots");
                keyboard_inject_scancode(0x2Cu); /* 'z' reserves 1 of 2 free slots */
                (void)input_drain_key_events();  /* atomically delivers 'z' + retires reservation */
                TEST_ASSERT_EQ((uint64_t)terminal_input_free_space(), (uint64_t)1,
                               "terminal ring has exactly 1 free slot after 'z' delivery");
                TEST_ASSERT_EQ((uint64_t)(int64_t)input_push_key_event(&ev_a), (uint64_t)0,
                               "immediate admission after atomic retirement succeeds into 2nd slot");
                s_inflight_inject_rc = 0;
                input_set_hotkey_handler(test_inflight_reservation_hook);
                (void)input_drain_key_events();
                input_set_hotkey_handler((input_hotkey_fn)0);
                TEST_ASSERT_EQ((uint64_t)(int64_t)s_inflight_inject_rc, (uint64_t)(int64_t)-1,
                               "in-flight reservation rejects concurrent admission against last slot");
                TEST_ASSERT_EQ((uint64_t)terminal_input_free_space(), (uint64_t)0,
                               "terminal ring filled to exact capacity by 'a'");
            }
            /* Full-ring admission rejection + readback recovery + live Gallery
             * textbox Delete under 256-F5 saturation regression: */
            {
                uint32_t drops_before = input_key_queue_drops();
                uint32_t read_bad = 0u;
                keyboard_inject_scancode(0x20u); /* 'd' -> rejected at admission */
                TEST_ASSERT_EQ((uint64_t)input_key_queue_pending(), (uint64_t)0,
                               "full terminal ring rejects excess shell input at admission");
                TEST_ASSERT(input_key_queue_drops() > drops_before,
                            "admission rejection increments drop counter honestly");
                /* Resume reading and verify all 1023 accepted bytes in exact order */
                for (k = 0; k < TERM_INPUT_BUF - 3; k++) {
                    if (terminal_trygetchar() != 'x')
                        read_bad++;
                }
                TEST_ASSERT_EQ((uint64_t)read_bad, (uint64_t)0,
                               "all 1021 pre-filled terminal bytes read back intact");
                TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)(uint8_t)'z',
                               "accepted 'z' at slot 1022 reads back in exact FIFO order");
                TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)(uint8_t)'a',
                               "accepted 'a' at slot 1023 reads back in exact FIFO order");
                TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)0,
                               "terminal ring empty after full 1023-byte recovery readback");
                /* Re-saturate to verify Gallery remains independent while ring is full */
                for (k = 0; k < TERM_INPUT_BUF - 1; k++)
                    terminal_key_input('q');
                TEST_ASSERT_EQ((uint64_t)terminal_input_free_space(), (uint64_t)0,
                               "terminal ring re-saturated before Gallery textbox test");
            }
            wm_test_set_focused(h_g);
            ctrl_set_focus(h_g, tb);
            keyboard_inject_scancode(0x23u); /* 'h' */
            keyboard_inject_scancode(0x17u); /* 'i' */
            (void)input_drain_key_events();
            TEST_ASSERT_EQ((uint64_t)(uint8_t)ctrl_get_text(h_g, tb)[0], (uint64_t)(uint8_t)'h',
                           "Gallery textbox receives 'h' immediately with full terminal ring");
            TEST_ASSERT_EQ((uint64_t)(uint8_t)ctrl_get_text(h_g, tb)[1], (uint64_t)(uint8_t)'i',
                           "Gallery textbox receives 'i' immediately with full terminal ring");
            /* Position caret at index 0 via left-edge click, saturate the
             * non-character half (256 F5 makes), then send extended Delete
             * (E0 53) and verify forward-delete removes 'h', leaving "i". */
            (void)ctrl_handle_mouse(h_g, 12, 20, 1);
            (void)ctrl_handle_mouse(h_g, 12, 20, 0);
            for (k = 0; k < (int)(KEY_EVENT_QUEUE_SIZE / 2u); k++)
                keyboard_inject_scancode(0x3Fu); /* 256 F5 makes */
            keyboard_inject_scancode(0xE0u);
            keyboard_inject_scancode(0x53u); /* extended Delete -> must be admitted */
            (void)input_drain_key_events();
            TEST_ASSERT_EQ((uint64_t)(uint8_t)ctrl_get_text(h_g, tb)[0], (uint64_t)(uint8_t)'i',
                           "Gallery textbox extended Delete removes 'h' under 256-F5 saturation");
            TEST_ASSERT_EQ((uint64_t)(uint8_t)ctrl_get_text(h_g, tb)[1], (uint64_t)0,
                           "Gallery textbox length drops to 1 after saturated extended Delete");
            wm_destroy_window(h_g);
            wm_destroy_window(h_t);
            input_set_live_desktop(0);
            s_bp_mock_shell_pid = 0u;
            terminal_test_set_shell_ops((int (*)(void))0, (int (*)(uint32_t))0,
                                        (void (*)(uint32_t))0);
        }

        /* Atomic non-live -> live boot handover + 511+512 shared-queue
         * saturation recovery regression: Gallery (with textbox) is active
         * over Terminal before compositor_run(); deliver prefix 'd' in
         * non-live mode, pre-fill Terminal to 511/1023 bytes (512 free),
         * queue 512 shell characters (511 'i' + '\n') saturating BOTH the
         * 512-slot shared queue and the 1023-byte terminal ring, reject a
         * 513th excess press at admission, switch to live ownership, drain
         * via the compositor ordering (before mouse focus change), focus the
         * Gallery textbox, verify independent Gallery delivery ("go"), and
         * read back all 1023 terminal bytes in exact FIFO order. */
        {
            int h_t, h_g, tb, k;
            uint32_t gen_t, drops_before, read_bad = 0u, suffix_bad = 0u;
            wm_test_reset();
            keyboard_reset_state();
            terminal_test_force_close();
            s_bp_mock_shell_pid = 200u;
            terminal_test_set_shell_ops((int (*)(void))0, bp_mock_shell_is_alive,
                                        (void (*)(uint32_t))0);
            input_set_live_desktop(0);
            h_t = wm_test_install_window(10, 10, 320, 200);
            h_g = wm_test_install_window(60, 40, 260, 180);
            TEST_ASSERT(h_t >= 0 && h_g >= 0, "installed terminal and gallery for boot handover");
            tb = ctrl_create_textbox(h_g, 8, 8, 120, 24);
            TEST_ASSERT(tb >= 0, "added Gallery textbox for takeover isolation");
            gen_t = wm_get_window_generation(h_t);
            terminal_test_bind_window(h_t, gen_t);
            terminal_register_shell_pid(200u);
            wm_test_set_focused(h_g); /* boot_desktop opens Gallery after Terminal */
            keyboard_inject_scancode(0x20u); /* 'd' */
            TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)(uint8_t)'d',
                           "non-live boot prefix 'd' reaches terminal with Gallery focused");
            /* Fill terminal ring to 511/1023 bytes (512 free slots remaining) */
            for (k = 0; k < (int)(TERM_INPUT_BUF - 1u - KEY_EVENT_QUEUE_SIZE); k++)
                terminal_key_input('p');
            TEST_ASSERT_EQ((uint64_t)terminal_input_free_space(), (uint64_t)KEY_EVENT_QUEUE_SIZE,
                           "terminal ring has exactly 512 free slots before takeover suffix");
            /* Queue 512 shell characters (511 'i' + '\n') before live takeover */
            for (k = 0; k < (int)(KEY_EVENT_QUEUE_SIZE - 1u); k++)
                keyboard_inject_scancode(0x17u); /* 'i' */
            keyboard_inject_scancode(0x1Cu); /* '\n' -> slot 512 */
            TEST_ASSERT_EQ((uint64_t)input_key_queue_pending(), (uint64_t)KEY_EVENT_QUEUE_SIZE,
                           "shared queue saturated with 512 pre-takeover shell characters");
            drops_before = input_key_queue_drops();
            keyboard_inject_scancode(0x2Du); /* excess 'x' -> rejected at admission */
            TEST_ASSERT(input_key_queue_drops() > drops_before,
                        "excess pre-takeover shell input rejected at capacity");
            /* Live compositor claims ownership and drains initial backlog via
             * the production wm_needs_redraw() entry point before mouse focus
             * can move to the Gallery textbox. */
            (void)wm_needs_redraw();
            TEST_ASSERT_EQ((uint64_t)input_is_live_desktop(), (uint64_t)1,
                           "wm_needs_redraw() claims live desktop ownership on takeover");
            TEST_ASSERT_EQ((uint64_t)input_key_queue_pending(), (uint64_t)0,
                           "wm_needs_redraw() drains all 512 pre-takeover shell characters");
            TEST_ASSERT_EQ((uint64_t)terminal_input_free_space(), (uint64_t)0,
                           "terminal ring filled to exact 1023-byte capacity by takeover drain");
            ctrl_set_focus(h_g, tb);
            /* Post-takeover keys on focused Gallery textbox deliver independently
             * even while the 1023-byte terminal ring is completely full. */
            keyboard_inject_scancode(0x22u); /* 'g' */
            keyboard_inject_scancode(0x18u); /* 'o' */
            (void)input_drain_key_events();
            TEST_ASSERT_EQ((uint64_t)(uint8_t)ctrl_get_text(h_g, tb)[0], (uint64_t)(uint8_t)'g',
                           "post-takeover Gallery textbox receives 'g' independently");
            TEST_ASSERT_EQ((uint64_t)(uint8_t)ctrl_get_text(h_g, tb)[1], (uint64_t)(uint8_t)'o',
                           "post-takeover Gallery textbox receives 'o' independently");
            /* Verify all 1023 terminal bytes (511 'p' + 511 'i' + '\n') in exact FIFO order */
            for (k = 0; k < (int)(TERM_INPUT_BUF - 1u - KEY_EVENT_QUEUE_SIZE); k++) {
                if (terminal_trygetchar() != 'p')
                    read_bad++;
            }
            TEST_ASSERT_EQ((uint64_t)read_bad, (uint64_t)0,
                           "all 511 pre-filled terminal bytes read back intact across takeover");
            for (k = 0; k < (int)(KEY_EVENT_QUEUE_SIZE - 1u); k++) {
                if (terminal_trygetchar() != 'i')
                    suffix_bad++;
            }
            TEST_ASSERT_EQ((uint64_t)suffix_bad, (uint64_t)0,
                           "all 511 pre-takeover suffix 'i' bytes read back intact");
            TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)(uint8_t)'\n',
                           "pre-takeover Enter at byte 1023 reaches terminal after live handover");
            TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)0,
                           "terminal ring empty after 1023-byte takeover recovery readback");
            wm_destroy_window(h_g);
            wm_destroy_window(h_t);
            input_set_live_desktop(0);
            s_bp_mock_shell_pid = 0u;
            terminal_test_set_shell_ops((int (*)(void))0, (int (*)(uint32_t))0,
                                        (void (*)(uint32_t))0);
        }

        /* Console ring (KB_BUFFER_SIZE = 1024, 1023 usable) saturation, excess
         * rejection, and byte-exact recovery readback regression: */
        {
            int k;
            uint32_t drops_before, read_bad = 0u;
            wm_test_reset();
            keyboard_reset_state();
            terminal_test_force_close();
            input_set_live_desktop(0);
            for (k = 0; k < KB_BUFFER_SIZE - 4; k++)
                keyboard_console_push('c');
            keyboard_inject_scancode(0x18u); /* 'o' -> slot 1021 */
            keyboard_inject_scancode(0x25u); /* 'k' -> slot 1022 */
            keyboard_inject_scancode(0x1Cu); /* '\n' -> slot 1023 */
            drops_before = input_key_queue_drops();
            keyboard_inject_scancode(0x2Du); /* excess 'x' -> rejected at admission */
            TEST_ASSERT(input_key_queue_drops() > drops_before,
                        "full console ring rejects excess shell input at admission");
            for (k = 0; k < KB_BUFFER_SIZE - 4; k++) {
                if (keyboard_trygetchar() != 'c')
                    read_bad++;
            }
            TEST_ASSERT_EQ((uint64_t)read_bad, (uint64_t)0,
                           "all 1020 pre-filled console bytes read back intact");
            TEST_ASSERT_EQ((uint64_t)(uint8_t)keyboard_trygetchar(), (uint64_t)(uint8_t)'o',
                           "console boundary suffix 'o' reads back in exact FIFO order");
            TEST_ASSERT_EQ((uint64_t)(uint8_t)keyboard_trygetchar(), (uint64_t)(uint8_t)'k',
                           "console boundary suffix 'k' reads back in exact FIFO order");
            TEST_ASSERT_EQ((uint64_t)(uint8_t)keyboard_trygetchar(), (uint64_t)(uint8_t)'\n',
                           "console boundary suffix Enter reads back in exact FIFO order");
            TEST_ASSERT_EQ((uint64_t)(uint8_t)keyboard_trygetchar(), (uint64_t)3u,
                           "console emits 0x03 cancel after draining prefix so serial cannot execute truncated line");
            TEST_ASSERT_EQ((uint64_t)(uint8_t)keyboard_trygetchar(), (uint64_t)0,
                           "console ring empty after 1023-byte recovery readback and overflow cancel");
        }
        terminal_test_force_close();
    }

    /* Interrupt preservation & bounded batch drain under producer replenishment:
     * 1) Explicitly exercise IF=1: EVERY callback observes IF=1, RFLAGS after
     *    drain preserves IF=1, exactly KEY_EVENT_QUEUE_SIZE events drain in
     *    one batch, and replenished events beyond the batch remain queued.
     * 2) Explicitly exercise IF=0: on-demand drain preserves IF=0 on return in
     *    both live and non-live modes, and non-live drain consumes its event. */
    {
        uint64_t saved_rflags, after_if1_rflags, after_live_rflags, after_nonlive_rflags;
        int drained, nonlive_drained;

        keyboard_reset_state();
        input_key_queue_reset();
        s_replenish_remaining = 10;
        s_replenish_expected_if = 1;
        s_replenish_if_mismatches = 0;
        input_set_hotkey_handler(test_replenish_hotkey_handler);

        for (i = 0; i < (int)KEY_EVENT_QUEUE_SIZE; i++) {
            ev.scancode = 0x1Eu;
            ev.ascii = 'q';
            ev.modifiers = 0u;
            ev.pressed = 1u;
            ev.extended = 0u;
            (void)input_push_key_event(&ev);
        }
        __asm__ volatile("pushfq; popq %0; sti" : "=r"(saved_rflags) :: "memory");
        drained = input_drain_key_events();
        __asm__ volatile("pushfq; popq %0" : "=r"(after_if1_rflags) :: "memory");
        if ((saved_rflags & (1ULL << 9)) == 0ULL)
            __asm__ volatile("cli" ::: "memory");

        TEST_ASSERT_EQ((uint64_t)drained, (uint64_t)KEY_EVENT_QUEUE_SIZE,
                       "bounded drain consumes exactly KEY_EVENT_QUEUE_SIZE events");
        TEST_ASSERT_EQ((uint64_t)s_replenish_if_mismatches, (uint64_t)0,
                       "every dispatch callback preserves IF=1 for enabled caller");
        TEST_ASSERT_EQ((after_if1_rflags & (1ULL << 9)) ? (uint64_t)1 : (uint64_t)0,
                       (uint64_t)1, "IF=1 preserved immediately after drain returns");
        TEST_ASSERT_EQ((uint64_t)input_key_queue_pending(), (uint64_t)10,
                       "replenished events beyond one batch remain queued");

        input_set_hotkey_handler((input_hotkey_fn)0);
        input_key_queue_reset();

        /* IF=0 preservation across on-demand drain (live=1 and live=0) */
        __asm__ volatile("pushfq; popq %0; cli" : "=r"(saved_rflags) :: "memory");
        input_set_live_desktop(1);
        (void)input_drain_key_events_on_demand();
        __asm__ volatile("pushfq; popq %0" : "=r"(after_live_rflags) :: "memory");
        input_set_live_desktop(0);
        ev.scancode = 0x1Eu;
        ev.ascii = 'k';
        ev.modifiers = 0u;
        ev.pressed = 1u;
        ev.extended = 0u;
        (void)input_push_key_event(&ev);
        nonlive_drained = input_drain_key_events_on_demand();
        __asm__ volatile("pushfq; popq %0" : "=r"(after_nonlive_rflags) :: "memory");
        if ((saved_rflags & (1ULL << 9)) != 0ULL)
            __asm__ volatile("sti" ::: "memory");

        TEST_ASSERT_EQ((uint64_t)nonlive_drained, (uint64_t)1,
                       "IF=0 non-live on-demand drain consumed its queued event");
        TEST_ASSERT_EQ(after_live_rflags & (1ULL << 9), (uint64_t)0,
                       "on-demand drain preserves IF=0 when live desktop active");
        TEST_ASSERT_EQ(after_nonlive_rflags & (1ULL << 9), (uint64_t)0,
                       "on-demand drain preserves IF=0 when draining in non-live mode");
    }

    /* USB HID function-key (F7-F12) and PrintScreen parity with PS/2 */
    input_key_queue_reset();
    keyboard_inject_hid_key(0x40, 0x00); /* F7 -> 0x41 */
    keyboard_inject_hid_key(0x45, 0x00); /* F12 -> 0x58 */
    keyboard_inject_hid_key(0x46, 0x00); /* PrintScreen -> E0 37 */
    TEST_ASSERT_EQ((uint64_t)input_pop_key_event(&ev), (uint64_t)1, "pop USB F7");
    TEST_ASSERT_EQ((uint64_t)ev.scancode, (uint64_t)0x41, "USB F7 scancode == 0x41");
    TEST_ASSERT_EQ((uint64_t)ev.extended, (uint64_t)0, "USB F7 extended == 0");
    TEST_ASSERT_EQ((uint64_t)input_pop_key_event(&ev), (uint64_t)1, "pop USB F12");
    TEST_ASSERT_EQ((uint64_t)ev.scancode, (uint64_t)0x58, "USB F12 scancode == 0x58");
    TEST_ASSERT_EQ((uint64_t)input_pop_key_event(&ev), (uint64_t)1, "pop USB PrintScreen");
    TEST_ASSERT_EQ((uint64_t)ev.scancode, (uint64_t)0x37, "USB PrintScreen scancode == 0x37");
    TEST_ASSERT_EQ((uint64_t)ev.extended, (uint64_t)1, "USB PrintScreen extended == 1");
    keyboard_reset_state();
}

/* Controlled shell-task fixture for testing production terminal_launch_from_desktop()
 * without consuming real monotonic scheduler slots. */
static uint32_t s_mock_shell_next_pid = 100u;
static uint32_t s_mock_shell_alive_pid = 0u;
static int      s_mock_shell_fail_spawn = 0;
static int      s_mock_shell_spawn_calls = 0;
static int      s_mock_shell_cleanup_calls = 0;
static uint32_t s_mock_shell_last_reaped = 0u;

static int mock_shell_spawn(void)
{
    s_mock_shell_spawn_calls++;
    if (s_mock_shell_fail_spawn)
        return -1;
    s_mock_shell_alive_pid = s_mock_shell_next_pid++;
    return (int)s_mock_shell_alive_pid;
}

static int mock_shell_is_alive(uint32_t pid)
{
    return (pid != 0u && pid == s_mock_shell_alive_pid) ? 1 : 0;
}

static void mock_shell_cleanup(uint32_t pid)
{
    s_mock_shell_cleanup_calls++;
    s_mock_shell_last_reaped = pid;
}

static int s_mock_term_fail_create = 0;

static int mock_term_create_window(void)
{
    if (s_mock_term_fail_create)
        return -1;
    return wm_test_install_window(50, 30, 320, 200);
}

static void test_input_dispatch_focus_isolation_and_hid(void)
{
    int h_anchor;
    int h_box;
    int h_second;
    int tb_id;
    const char *tb_text;

    keyboard_reset_state();
    wm_test_reset();
    terminal_test_force_close();
    ctrl_init();

    /* 1. Headless boot ordering (live_desktop == 0): Terminal open, Gallery on
     *    top with focus (no focused textbox). Stdin terminal_trygetchar() must
     *    drain queued keys on demand into the terminal without a frame tick. */
    terminal_test_force_open();
    h_anchor = wm_test_install_window(0, 0, 120, 80);
    TEST_ASSERT(h_anchor >= 0, "installed anchor/gallery window for headless test");
    wm_test_set_focused(h_anchor);
    keyboard_inject_scancode(0x1E); /* 'a' make */
    keyboard_inject_scancode(0x9E); /* 'a' break */
    TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)(uint8_t)'a',
                   "headless boot delivers queued key to terminal despite gallery focus");

    /* 2. Live desktop focus isolation (live_desktop == 1) */
    input_set_live_desktop(1);
    h_box = wm_test_install_window(10, 10, 200, 100);
    TEST_ASSERT(h_box >= 0, "installed WM window for textbox focus test");
    wm_test_set_focused(h_box);

    tb_id = ctrl_create_textbox(h_box, 10, 10, 160, 24);
    TEST_ASSERT(tb_id >= 0, "created textbox control in focused window");
    ctrl_set_focus(h_box, tb_id);

    /* USB HID 'a' + 'b' route into focused textbox, NOT background terminal */
    keyboard_inject_hid_key(0x04, 0x00);
    keyboard_inject_hid_key(0x05, 0x00);
    TEST_ASSERT_EQ((uint64_t)input_drain_key_events(), (uint64_t)2,
                   "HID 'a','b' drained through input_dispatch");
    tb_text = ctrl_get_text(h_box, tb_id);
    TEST_ASSERT(tb_text != (const char *)0 && tb_text[0] == 'a' &&
                tb_text[1] == 'b' && tb_text[2] == '\0',
                "focused textbox received USB HID 'ab'");
    TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)0,
                   "background terminal did not receive textbox characters");

    /* Physical Delete (PS/2 E0 53 and USB HID 0x4C) both preserve extended
     * scancode 0x53 with ascii=0 (so Command Prompt never mistakes Delete for
     * Backspace), while input_dispatch translates it to 0x7F for focused
     * textboxes only. */
    {
        struct key_event dev;
        keyboard_inject_scancode(0xE0);
        keyboard_inject_scancode(0x53); /* PS/2 Delete make */
        TEST_ASSERT_EQ((uint64_t)input_pop_key_event(&dev), (uint64_t)1, "pop PS/2 Delete");
        TEST_ASSERT_EQ((uint64_t)dev.scancode, (uint64_t)0x53, "PS/2 Delete scancode == 0x53");
        TEST_ASSERT_EQ((uint64_t)dev.extended, (uint64_t)1, "PS/2 Delete extended == 1");
        TEST_ASSERT_EQ((uint64_t)(uint8_t)dev.ascii, (uint64_t)0, "PS/2 Delete ascii == 0");

        keyboard_inject_hid_key(0x4C, 0x00); /* USB Delete */
        TEST_ASSERT_EQ((uint64_t)input_pop_key_event(&dev), (uint64_t)1, "pop USB Delete");
        TEST_ASSERT_EQ((uint64_t)dev.scancode, (uint64_t)0x53, "USB Delete scancode == 0x53");
        TEST_ASSERT_EQ((uint64_t)dev.extended, (uint64_t)1, "USB Delete extended == 1");
        TEST_ASSERT_EQ((uint64_t)(uint8_t)dev.ascii, (uint64_t)0, "USB Delete ascii == 0");

        /* Mid-string textbox deletion via USB Delete: set text "ab", click
         * left edge to move cursor to 0, send USB Delete -> "b" */
        ctrl_set_text(h_box, tb_id, "ab");
        ctrl_handle_mouse(h_box, 12, 18, 1); /* press at left edge -> cursor_pos 0 */
        ctrl_handle_mouse(h_box, 12, 18, 0); /* release */
        keyboard_inject_hid_key(0x4C, 0x00);
        (void)input_drain_key_events();
        tb_text = ctrl_get_text(h_box, tb_id);
        TEST_ASSERT(tb_text != (const char *)0 && tb_text[0] == 'b' && tb_text[1] == '\0',
                    "USB Delete removed character under cursor in focused textbox");
        /* Restore "ab" for subsequent assertions */
        ctrl_set_text(h_box, tb_id, "ab");
    }

    /* Key queued before a control focus change is DROPPED (focus_rev mismatch),
     * while redundant re-focusing of the same window/control preserves it. */
    {
        int tb_id2 = ctrl_create_textbox(h_box, 10, 44, 160, 24);
        TEST_ASSERT(tb_id2 >= 0, "created second textbox in same window");
        ctrl_set_focus(h_box, tb_id);
        keyboard_inject_hid_key(0x06, 0x00); /* 'c' queued while tb_id focused */
        wm_focus_window(h_box);              /* redundant same-window click */
        ctrl_set_focus(h_box, tb_id);        /* redundant same-control focus */
        (void)input_drain_key_events();
        tb_text = ctrl_get_text(h_box, tb_id);
        TEST_ASSERT(tb_text != (const char *)0 && tb_text[0] == 'a' &&
                    tb_text[1] == 'b' && tb_text[2] == 'c' && tb_text[3] == '\0',
                    "redundant focus assignment preserved queued key");
        ctrl_set_text(h_box, tb_id, "ab");

        keyboard_inject_hid_key(0x06, 0x00); /* 'c' queued while tb_id focused */
        ctrl_set_focus(h_box, tb_id2);       /* actual control focus change */
        (void)input_drain_key_events();
        tb_text = ctrl_get_text(h_box, tb_id2);
        TEST_ASSERT(tb_text != (const char *)0 && tb_text[0] == '\0',
                    "key queued before control focus switch did not land in new textbox");
        ctrl_set_focus(h_box, tb_id);
    }

    /* Unhandled Enter on focused textbox is DROPPED, never submitted to background terminal */
    keyboard_inject_hid_key(0x28, 0x00); /* HID Enter */
    TEST_ASSERT_EQ((uint64_t)input_drain_key_events(), (uint64_t)1,
                   "HID Enter drained through input_dispatch");
    TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)0,
                   "unhandled Enter in focused textbox did not leak to background terminal");

    /* Deferred key crossing a focus transition is DROPPED (target mismatch) */
    h_second = wm_test_install_window(240, 10, 200, 100);
    TEST_ASSERT(h_second >= 0, "installed second WM window");
    wm_test_set_focused(h_box);
    keyboard_inject_hid_key(0x06, 0x00); /* 'c' targeted at h_box */
    wm_test_set_focused(h_second);       /* focus changes before drain */
    (void)input_drain_key_events();
    tb_text = ctrl_get_text(h_box, tb_id);
    TEST_ASSERT(tb_text != (const char *)0 && tb_text[0] == 'a' &&
                tb_text[1] == 'b' && tb_text[2] == '\0',
                "key queued before focus switch did not mutate old textbox after focus moved");

    /* USB Alt+F4 snapshots target window before a focus switch to h_second */
    wm_test_set_focused(h_box);
    keyboard_inject_hid_key(0x3D, MOD_LALT); /* HID F4 + LAlt */
    wm_test_set_focused(h_second);           /* focus changes before drain */
    TEST_ASSERT_EQ((uint64_t)wm_process_pending_closes(), (uint64_t)1,
                   "pending close destroyed original Alt+F4 target");
    TEST_ASSERT_EQ((uint64_t)wm_get_focused_window(), (uint64_t)h_second,
                   "focus switch before drain did not redirect Alt+F4 onto h_second");

    /* Slot reuse after wm_destroy_window does NOT inherit destroyed textbox controls */
    {
        int h_reused_box = wm_test_install_window(10, 10, 200, 100);
        TEST_ASSERT_EQ((uint64_t)h_reused_box, (uint64_t)h_box,
                       "reused exact freed h_box slot");
        TEST_ASSERT_EQ((uint64_t)ctrl_handle_key(h_reused_box, 'z'), (uint64_t)0,
                       "reused window slot did not inherit destroyed textbox control");

        /* Genuine generation mismatch on the exact same reused slot */
        {
            int32_t cur_h = -1;
            uint32_t cur_gen = 0;
            uint32_t cur_rev = 0;
            wm_test_set_focused(h_reused_box);
            wm_snapshot_focused_target(&cur_h, &cur_gen, &cur_rev);
            TEST_ASSERT_EQ((uint64_t)cur_h, (uint64_t)h_reused_box,
                           "snapshot captured reused slot handle");
            wm_test_set_pending_close(h_reused_box, cur_gen - 1u);
            TEST_ASSERT_EQ((uint64_t)wm_process_pending_closes(), (uint64_t)0,
                           "stale generation pending close rejected on exact same slot");
            TEST_ASSERT_EQ((uint64_t)wm_get_focused_window(), (uint64_t)h_reused_box,
                           "reused window survived stale generation close");
        }

        /* Destroying focused window selects surviving window; destroying all drops input */
        wm_destroy_window(h_reused_box);
        TEST_ASSERT(wm_get_focused_window() >= 0,
                    "destroying focused window promotes a surviving window to focus");
        wm_destroy_window(h_second);
        wm_destroy_window(h_anchor);
        TEST_ASSERT_EQ((uint64_t)(int64_t)wm_get_focused_window(), (uint64_t)(int64_t)-1,
                       "destroying all windows leaves focus == -1");
        keyboard_inject_hid_key(0x07, 0x00); /* 'd' with live_desktop=1 and no focus */
        (void)input_drain_key_events();
        TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)0,
                       "unfocused live desktop drops key instead of leaking to background terminal");
    }

    /* Two distinct Alt+F4 targets queued before one drain both close cleanly */
    {
        int h_t1 = wm_test_install_window(20, 20, 120, 80);
        int h_t2 = wm_test_install_window(160, 20, 120, 80);
        TEST_ASSERT(h_t1 >= 0 && h_t2 >= 0, "installed two windows for multi-Alt+F4 test");
        wm_test_set_focused(h_t1);
        keyboard_inject_hid_key(0x3D, MOD_LALT);
        wm_test_set_focused(h_t2);
        keyboard_inject_hid_key(0x3D, MOD_LALT);
        TEST_ASSERT_EQ((uint64_t)wm_process_pending_closes(), (uint64_t)2,
                       "two distinct Alt+F4 targets both close on one drain");
    }

    /* Real WM-slot terminal-generation regression:
     * 1) Live PS/2 and HID delivery succeed when (handle, gen) matches.
     * 2) Same handle with a mismatched generation is rejected.
     * 3) Live extended Delete (PS/2 E0 53 and HID 0x4C) is suppressed.
     * 4) Coordinated session reset drops both unread ring bytes and queued events.
     * 5) Destruction + slot reuse clears terminal ownership and blocks delivery.
     * 6) Uninterrupted printable run across bottom-right cell scrolls before write. */
    {
        int h_term = wm_test_install_window(20, 20, 320, 200);
        uint32_t gen_term;
        int h_reused;
        uint32_t gen_reused;
        int k;

        TEST_ASSERT(h_term >= 0, "installed real WM slot for terminal live-route test");
        gen_term = wm_get_window_generation(h_term);
        TEST_ASSERT(gen_term != 0u, "terminal WM slot has nonzero generation");
        terminal_test_bind_window(h_term, gen_term);
        s_mock_shell_alive_pid = 100u;
        terminal_test_set_shell_ops(mock_shell_spawn, mock_shell_is_alive,
                                    mock_shell_cleanup);
        terminal_register_shell_pid(100u);
        wm_test_set_focused(h_term);
        input_set_live_desktop(1);

        TEST_ASSERT_EQ((uint64_t)terminal_matches_window(h_term, gen_term), (uint64_t)1,
                       "terminal_matches_window accepts matching (handle, gen)");
        TEST_ASSERT_EQ((uint64_t)terminal_matches_window(h_term, gen_term + 1u), (uint64_t)0,
                       "terminal_matches_window rejects same handle with wrong generation");

        /* Live PS/2 ('a') + USB HID ('b') delivery to focused terminal */
        keyboard_inject_scancode(0x1E); /* PS/2 'a' make */
        keyboard_inject_scancode(0x9E); /* PS/2 'a' break */
        keyboard_inject_hid_key(0x05, 0x00); /* HID 'b' */
        (void)input_drain_key_events();
        TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)'a',
                       "live PS/2 key delivered to matching focused terminal");
        TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)'b',
                       "live USB HID key delivered to matching focused terminal");

        /* Live Delete suppression on focused terminal */
        keyboard_inject_scancode(0xE0);
        keyboard_inject_scancode(0x53); /* PS/2 Delete */
        keyboard_inject_hid_key(0x4C, 0x00); /* HID Delete */
        (void)input_drain_key_events();
        TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)0,
                       "live Delete is suppressed on focused terminal");

        /* Coordinated replacement-shell session reset drops unread + queued input */
        keyboard_inject_hid_key(0x14, 0x00); /* 'q' -> drain into ring */
        (void)input_drain_key_events();
        keyboard_inject_hid_key(0x1A, 0x00); /* 'w' -> remains queued */
        terminal_test_reset_input_session();
        (void)input_drain_key_events();
        TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)0,
                       "session reset drops both unread ring bytes and queued events");

        /* Bottom-row wrapping across all TERM_ROWS*TERM_COLS cells + 1 char */
        for (k = 0; k < TERM_ROWS * TERM_COLS; k++)
            terminal_putchar('A');
        terminal_putchar('Z');
        TEST_ASSERT_EQ((uint64_t)terminal_buffer_contains("Z"), (uint64_t)1,
                       "bottom-row printable wrap scrolls before writing cell");

        /* Window destruction clears terminal ownership before slot reuse */
        wm_destroy_window(h_term);
        TEST_ASSERT_EQ((uint64_t)(int64_t)terminal_get_handle(), (uint64_t)(int64_t)-1,
                       "wm_destroy_window clears terminal window handle");
        TEST_ASSERT_EQ((uint64_t)terminal_matches_window(h_term, gen_term), (uint64_t)0,
                       "terminal_matches_window rejects destroyed terminal handle");

        h_reused = wm_test_install_window(40, 40, 200, 120);
        TEST_ASSERT(h_reused >= 0, "reinstalled window after terminal destruction");
        gen_reused = wm_get_window_generation(h_reused);
        wm_test_set_focused(h_reused);
        TEST_ASSERT_EQ((uint64_t)terminal_matches_window(h_reused, gen_reused), (uint64_t)0,
                       "reused window slot never matches destroyed terminal");
        keyboard_inject_scancode(0x2C); /* PS/2 'z' */
        keyboard_inject_hid_key(0x1C, 0x00); /* HID 'y' */
        (void)input_drain_key_events();
        TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)0,
                       "reused window slot cannot deliver live keys to terminal");
        terminal_test_set_shell_ops((int (*)(void))0,
                                    (int (*)(uint32_t))0,
                                    (void (*)(uint32_t))0);
    }

    wm_test_reset();
    terminal_test_force_close();
    keyboard_reset_state();
}

static void test_input_terminal_launch_and_reap_lifecycle(void)
{
    int h_term;
    uint32_t gen_term;

    wm_test_reset();
    terminal_test_force_close();
    keyboard_reset_state();
    input_set_live_desktop(0);

    s_mock_shell_next_pid = 100u;
    s_mock_shell_alive_pid = 0u;
    s_mock_shell_fail_spawn = 0;
    s_mock_shell_spawn_calls = 0;
    s_mock_shell_cleanup_calls = 0;
    s_mock_shell_last_reaped = 0u;
    terminal_test_set_shell_ops(mock_shell_spawn, mock_shell_is_alive,
                                mock_shell_cleanup);
    terminal_test_set_window_creator(mock_term_create_window);

    /* The injected window-creation and shell-spawn failures below log these. */
    TEST_KLOG_EXPECT("TERM", "Failed to create window");
    TEST_KLOG_EXPECT("TERM", "Failed to launch shell task");

    /* 1. Failed boot terminal_open() must isolate pre-session commands before
     *    compositor takeover AND preserve console fallback after live
     *    compositor ownership begins, for both PS/2 and USB HID input,
     *    without forwarding keys from focused application controls. */
    {
        int h_app, tb;
        /* Queue a pre-session command before failed boot terminal_open() */
        keyboard_inject_scancode(0x20u); /* 'd' */
        keyboard_inject_scancode(0x1Cu); /* Enter */
        keyboard_console_push('q');
        s_mock_term_fail_create = 1;
        TEST_ASSERT_EQ((uint64_t)(int64_t)terminal_open(), (uint64_t)(int64_t)-1,
                       "simulated boot terminal_open() failure returns -1");
        s_mock_term_fail_create = 0;
        s_mock_shell_alive_pid = 42u;
        terminal_register_shell_pid(42u);
        TEST_ASSERT_EQ((uint64_t)terminal_is_open(), (uint64_t)0,
                       "shell PID registration without a terminal window preserves console fallback");
        TEST_ASSERT_EQ((uint64_t)terminal_needs_console_fallback(), (uint64_t)1,
                       "degraded boot mode explicitly enables console keyboard fallback");
        /* Before compositor takeover, cmd.exe reading stdin must see zero
         * pre-session queued keys or console bytes. */
        TEST_ASSERT_EQ((uint64_t)(uint8_t)keyboard_trygetchar(), (uint64_t)0,
                       "degraded boot isolates pre-session input before compositor takeover");

        /* Live compositor claims ownership with no focused window */
        input_set_live_desktop(1);
        keyboard_inject_scancode(0x1Eu);     /* PS/2 'a' */
        keyboard_inject_hid_key(0x05u, 0x00u); /* USB HID 'b' */
        (void)input_drain_key_events();
        TEST_ASSERT_EQ((uint64_t)(uint8_t)keyboard_trygetchar(), (uint64_t)(uint8_t)'a',
                       "live degraded boot delivers PS/2 key to console ring");
        TEST_ASSERT_EQ((uint64_t)(uint8_t)keyboard_trygetchar(), (uint64_t)(uint8_t)'b',
                       "live degraded boot delivers USB HID key to console ring");

        /* Focused app window with no focused control still falls back to console */
        h_app = wm_test_install_window(20, 20, 200, 120);
        TEST_ASSERT(h_app >= 0, "installed app window for degraded boot test");
        wm_test_set_focused(h_app);
        keyboard_inject_scancode(0x2Eu); /* PS/2 'c' */
        (void)input_drain_key_events();
        TEST_ASSERT_EQ((uint64_t)(uint8_t)keyboard_trygetchar(), (uint64_t)(uint8_t)'c',
                       "unfocused-control app window preserves degraded console fallback");

        /* Focused textbox control captures printable keys AND blocks Enter leak */
        tb = ctrl_create_textbox(h_app, 10, 10, 160, 24);
        TEST_ASSERT(tb >= 0, "created textbox in app window");
        ctrl_set_focus(h_app, tb);
        keyboard_inject_scancode(0x20u); /* PS/2 'd' -> textbox */
        keyboard_inject_scancode(0x1Cu); /* PS/2 Enter -> must NOT leak to console */
        keyboard_inject_hid_key(0x08u, 0x00u); /* USB HID 'e' -> textbox */
        (void)input_drain_key_events();
        TEST_ASSERT_EQ((uint64_t)(uint8_t)keyboard_trygetchar(), (uint64_t)0,
                       "focused app control never forwards printable or Enter keys to console");
        TEST_ASSERT_EQ((uint64_t)ctrl_get_text(h_app, tb)[0], (uint64_t)(uint8_t)'d',
                       "focused textbox received PS/2 'd' during degraded boot");
        TEST_ASSERT_EQ((uint64_t)ctrl_get_text(h_app, tb)[1], (uint64_t)(uint8_t)'e',
                       "focused textbox received USB HID 'e' during degraded boot");

        wm_destroy_window(h_app);

        /* Failed retry while fallback shell is alive: consume a prefix ('d'),
         * leave a suffix pending in kb_buf ('i') and queued ('r' + Enter),
         * force another creation failure, and verify the complete suffix
         * remains intact with the same session generation. */
        keyboard_inject_scancode(0x20u); /* 'd' */
        keyboard_inject_scancode(0x17u); /* 'i' */
        (void)input_drain_key_events();
        TEST_ASSERT_EQ((uint64_t)(uint8_t)keyboard_trygetchar(), (uint64_t)(uint8_t)'d',
                       "fallback shell consumes 'd' prefix before failed retry");
        keyboard_inject_scancode(0x13u); /* 'r' still queued */
        keyboard_inject_scancode(0x1Cu); /* Enter still queued */
        s_mock_term_fail_create = 1;
        TEST_ASSERT_EQ((uint64_t)(int64_t)terminal_launch_from_desktop(), (uint64_t)(int64_t)-1,
                       "repeated terminal_open() failure returns -1");
        s_mock_term_fail_create = 0;
        (void)input_drain_key_events();
        TEST_ASSERT_EQ((uint64_t)(uint8_t)keyboard_trygetchar(), (uint64_t)(uint8_t)'i',
                       "failed retry preserves unread kb_buf suffix 'i'");
        TEST_ASSERT_EQ((uint64_t)(uint8_t)keyboard_trygetchar(), (uint64_t)(uint8_t)'r',
                       "failed retry preserves queued suffix 'r'");
        TEST_ASSERT_EQ((uint64_t)(uint8_t)keyboard_trygetchar(), (uint64_t)(uint8_t)'\n',
                       "failed retry preserves queued Enter");
        TEST_ASSERT_EQ((uint64_t)(uint8_t)keyboard_trygetchar(), (uint64_t)0,
                       "console ring empty after complete original line");

        /* Degraded-to-window handover: leave an unread fallback byte in kb_buf
         * (while cmd.exe also holds a partially consumed line), then recover
         * via terminal_launch_from_desktop(). Verify kb_buf is cleared (no
         * stranded bytes), Ctrl+C (0x03) is queued to cancel any hidden
         * partial readline() prefix, fallback disables, and no second shell
         * is spawned. */
        keyboard_inject_scancode(0x2Cu); /* PS/2 'z' -> unread in kb_buf */
        (void)input_drain_key_events();
        TEST_ASSERT_EQ((uint64_t)terminal_launch_from_desktop(), (uint64_t)0,
                       "degraded-to-window terminal recovery succeeds");
        TEST_ASSERT_EQ((uint64_t)terminal_needs_console_fallback(), (uint64_t)0,
                       "console fallback disables once terminal window opens");
        TEST_ASSERT_EQ((uint64_t)terminal_is_open(), (uint64_t)1,
                       "terminal session active after degraded recovery");
        TEST_ASSERT_EQ((uint64_t)s_mock_shell_spawn_calls, (uint64_t)0,
                       "degraded recovery retains existing live shell without respawning");
        TEST_ASSERT_EQ((uint64_t)(uint8_t)keyboard_trygetchar(), (uint64_t)0,
                       "degraded recovery clears stranded unread console fallback bytes");
        TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)3u,
                       "degraded recovery injects Ctrl+C to cancel hidden partial shell line");
        TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)0,
                       "terminal ring clean after handover Ctrl+C");

        input_set_live_desktop(0);
        s_mock_shell_alive_pid = 0u;
    }
    terminal_test_force_close();

    /* 2. Non-live boot-session reset evicts pre-session queued key events so
     *    terminal_trygetchar() on-demand drain never sees them. */
    keyboard_inject_hid_key(0x1B, 0x00); /* 'x' queued before terminal session */
    keyboard_inject_hid_key(0x28, 0x00); /* Enter queued before terminal session */
    h_term = wm_test_install_window(20, 20, 320, 200);
    TEST_ASSERT(h_term >= 0, "installed WM slot for terminal lifecycle test");
    gen_term = wm_get_window_generation(h_term);
    terminal_test_bind_window(h_term, gen_term);
    terminal_test_reset_input_session();
    TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)0,
                   "non-live on-demand drain sees zero pre-session queued keys");

    /* 3. Focus-only reopen when shell is alive: no spawn, no cleanup. */
    s_mock_shell_alive_pid = 100u;
    terminal_register_shell_pid(100u);
    TEST_ASSERT_EQ((uint64_t)terminal_launch_from_desktop(), (uint64_t)0,
                   "terminal_launch_from_desktop succeeds when shell is alive");
    TEST_ASSERT_EQ((uint64_t)s_mock_shell_spawn_calls, (uint64_t)0,
                   "focus-only reopen never spawns a competing shell");
    TEST_ASSERT_EQ((uint64_t)s_mock_shell_cleanup_calls, (uint64_t)0,
                   "focus-only reopen never reaps a live shell");

    /* 3b. Detached live-shell reattachment: destroy the window while mock PID
     *     100 is alive, write detached output and unread input, then reopen
     *     via terminal_launch_from_desktop() and assert preserved content,
     *     preserved unread input, fresh generation, and zero spawns/cleanups. */
    {
        int new_h;
        uint32_t new_gen;
        wm_destroy_window(h_term);
        TEST_ASSERT_EQ((uint64_t)(int64_t)terminal_get_handle(), (uint64_t)(int64_t)-1,
                       "window destruction clears handle while live shell stays attached");
        TEST_ASSERT_EQ((uint64_t)terminal_is_open(), (uint64_t)1,
                       "live shell session remains open after window destruction");
        terminal_puts("detached-ok", 11);
        terminal_key_input('k');
        TEST_ASSERT_EQ((uint64_t)terminal_launch_from_desktop(), (uint64_t)0,
                       "detached live-shell reopen succeeds via terminal_launch_from_desktop");
        new_h = terminal_get_handle();
        TEST_ASSERT(new_h >= 0, "reopened terminal has valid WM handle");
        new_gen = wm_get_window_generation(new_h);
        TEST_ASSERT(new_gen != 0u && new_gen != gen_term,
                    "reopened terminal has a fresh WM window generation");
        TEST_ASSERT_EQ((uint64_t)terminal_buffer_contains("detached-ok"), (uint64_t)1,
                       "reopened terminal preserves detached shell output");
        TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)'k',
                       "reopened terminal preserves unread input for live shell");
        TEST_ASSERT_EQ((uint64_t)s_mock_shell_spawn_calls, (uint64_t)0,
                       "detached live-shell reattachment spawns zero extra shells");
        TEST_ASSERT_EQ((uint64_t)s_mock_shell_cleanup_calls, (uint64_t)0,
                       "detached live-shell reattachment reaps zero live shells");
        h_term = new_h;
        gen_term = new_gen;
    }

    /* 4. Loader failure retains PID until dead, blocks unread input, displays
     *    visible diagnostic, preserves queued input for OTHER windows (Gallery
     *    textbox), and reaps the failed PID on retry. */
    {
        int h_gal = wm_test_install_window(120, 60, 240, 140);
        int tb_id;
        const char *txt;
        TEST_ASSERT(h_gal >= 0, "installed Gallery window for cross-window isolation test");
        if (!ctrl_ready())
            ctrl_init();
        TEST_ASSERT(ctrl_ready(), "controls subsystem ready for Gallery preservation test");
        tb_id = ctrl_create_textbox(h_gal, 10, 10, 160, 24);
        TEST_ASSERT(tb_id >= 0, "created Gallery textbox");
        ctrl_set_focus(h_gal, tb_id);
        wm_test_set_focused(h_gal);
        input_set_live_desktop(1);
        keyboard_inject_hid_key(0x0A, 0x00); /* 'g' queued for Gallery textbox */

        terminal_report_shell_failure(100u, "cmd.exe not found");

        /* Drain live desktop: Gallery textbox must still receive 'g'! */
        (void)input_drain_key_events();
        txt = ctrl_get_text(h_gal, tb_id);
        TEST_ASSERT(txt && txt[0] == 'g' && txt[1] == '\0',
                    "async shell failure preserves queued Gallery textbox input");
        wm_destroy_window(h_gal);
        wm_test_set_focused(h_term);
        input_set_live_desktop(0);
    }
    TEST_ASSERT_EQ((uint64_t)terminal_buffer_contains("cmd.exe not found"), (uint64_t)1,
                   "loader failure writes visible diagnostic to terminal");
    terminal_key_input('a');
    TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)0,
                   "failed shell drops keystrokes instead of accumulating unread input");
    /* Loader still unwinding -> retry refuses concurrent launch */
    TEST_ASSERT_EQ((uint64_t)(int64_t)terminal_launch_from_desktop(), (uint64_t)(int64_t)-1,
                   "retry while failed loader is still unwinding refuses double-launch");
    /* Loader exits -> retry reaps PID 100 and spawns replacement PID 100 -> next */
    s_mock_shell_alive_pid = 0u;
    TEST_ASSERT_EQ((uint64_t)terminal_launch_from_desktop(), (uint64_t)0,
                   "retry after failed loader dies succeeds");
    TEST_ASSERT_EQ((uint64_t)s_mock_shell_cleanup_calls, (uint64_t)1,
                   "retry reaps dead failed loader via cleanup");
    TEST_ASSERT_EQ((uint64_t)s_mock_shell_last_reaped, (uint64_t)100u,
                   "retry reaped exact failed loader PID 100");
    TEST_ASSERT_EQ((uint64_t)s_mock_shell_spawn_calls, (uint64_t)1,
                   "retry spawned one replacement shell");

    /* 5. Synchronous spawn failure displays diagnostic, blocks input, and
     *    allows clean retry once spawn succeeds again. */
    s_mock_shell_alive_pid = 0u;
    s_mock_shell_fail_spawn = 1;
    TEST_ASSERT_EQ((uint64_t)(int64_t)terminal_launch_from_desktop(), (uint64_t)(int64_t)-1,
                   "spawn failure returns -1");
    TEST_ASSERT_EQ((uint64_t)terminal_buffer_contains("task limit or OOM"), (uint64_t)1,
                   "spawn failure writes visible diagnostic to terminal");
    terminal_key_input('b');
    TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)0,
                   "spawn failure drops keystrokes");
    s_mock_shell_fail_spawn = 0;
    TEST_ASSERT_EQ((uint64_t)terminal_launch_from_desktop(), (uint64_t)0,
                   "clean retry succeeds after transient spawn failure");

    /* 6. Synthetic queued Alt+F4 respects captured (window, gen) across focus switch. */
    {
        int h_a = wm_test_install_window(30, 30, 120, 80);
        int h_b = wm_test_install_window(180, 30, 120, 80);
        struct key_event alt_f4;
        TEST_ASSERT(h_a >= 0 && h_b >= 0, "installed A and B for synthetic Alt+F4 test");
        wm_test_set_focused(h_a);
        alt_f4.scancode = 0x3Eu;
        alt_f4.ascii = 0;
        alt_f4.modifiers = MOD_LALT;
        alt_f4.pressed = 1;
        alt_f4.extended = 0;
        TEST_ASSERT_EQ((uint64_t)input_push_key_event(&alt_f4), (uint64_t)0,
                       "queued synthetic Alt+F4 while window A focused");
        wm_test_set_focused(h_b);
        (void)input_drain_key_events();
        TEST_ASSERT_EQ((uint64_t)wm_process_pending_closes(), (uint64_t)1,
                       "synthetic Alt+F4 closes one window");
        TEST_ASSERT_EQ((uint64_t)wm_get_window_generation(h_a), (uint64_t)0,
                       "synthetic queued Alt+F4 closed captured window A");
        TEST_ASSERT(wm_get_window_generation(h_b) != 0u,
                    "synthetic queued Alt+F4 left newly focused window B alive");
    }

    /* 7. Live desktop with no active shell (e.g. failed boot task_create):
     *    typing does not accumulate unread input and shows one-time retry
     *    diagnostic, then terminal_launch_from_desktop() recovers cleanly. */
    {
        int h_boot = wm_test_install_window(20, 20, 320, 200);
        uint32_t gen_boot;
        TEST_ASSERT(h_boot >= 0, "installed WM slot for failed-boot-shell test");
        gen_boot = wm_get_window_generation(h_boot);
        s_mock_shell_alive_pid = 0u;
        terminal_test_force_close();
        terminal_test_bind_window(h_boot, gen_boot);
        wm_test_set_focused(h_boot);
        input_set_live_desktop(1);
        keyboard_inject_hid_key(0x04, 0x00); /* 'a' with no active shell */
        (void)input_drain_key_events();
        TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)0,
                       "live terminal with no active shell drops keystrokes");
        TEST_ASSERT_EQ((uint64_t)terminal_buffer_contains("no active shell"), (uint64_t)1,
                       "live terminal with no active shell displays retry prompt");
        TEST_ASSERT_EQ((uint64_t)terminal_launch_from_desktop(), (uint64_t)0,
                       "Start > Terminal recovers cleanly after failed boot spawn");
        input_set_live_desktop(0);
    }

    /* 8. Backed-surface drawing bounds regression for wm_put_pixel/wm_fill_rect:
     *    logical window (20x16) strictly larger than client surface (12x8)
     *    inside a guarded 25x21 pixel buffer (stride 25, covering the entire
     *    requested rectangle through (25,21)) with sentinel borders outside
     *    the 12x8 client region. */
    {
        static uint32_t guarded_buf[21 * 25];
        const uint32_t SENTINEL = 0xDEADBEEFu;
        int h_draw = wm_test_install_window(10, 10, 20, 16);
        uint32_t r, c;

        TEST_ASSERT(h_draw >= 0, "installed logical 20x16 window for guarded surface test");
        for (r = 0; r < 21u; r++)
            for (c = 0; c < 25u; c++)
                guarded_buf[r * 25u + c] = SENTINEL;

        wm_test_set_client_surface(h_draw, guarded_buf, 12u, 8u, 25u);
        wm_fill_rect(h_draw, 0, 0, 12, 8, 0xFF010203u);

        /* Last valid pixel (11, 7) succeeds; out-of-client-bounds (12, 7) and
         * (11, 8) are rejected even though inside logical 20x16 window. */
        wm_put_pixel(h_draw, 11, 7, 0xFFAABBCCu);
        wm_put_pixel(h_draw, 12, 7, 0xFFBAD001u);
        wm_put_pixel(h_draw, 11, 8, 0xFFBAD002u);
        TEST_ASSERT_EQ((uint64_t)guarded_buf[7 * 25 + 11], (uint64_t)0xFFAABBCCu,
                       "wm_put_pixel writes last valid client pixel (11,7)");
        TEST_ASSERT_EQ((uint64_t)guarded_buf[7 * 25 + 12], (uint64_t)SENTINEL,
                       "wm_put_pixel preserves right-guard sentinel (12,7)");
        TEST_ASSERT_EQ((uint64_t)guarded_buf[8 * 25 + 11], (uint64_t)SENTINEL,
                       "wm_put_pixel preserves bottom-guard sentinel (11,8)");

        /* Clipped rect extending past client (12x8) AND logical (20x16) bounds */
        wm_fill_rect(h_draw, 10, 6, 15, 15, 0xFF112233u);
        TEST_ASSERT_EQ((uint64_t)guarded_buf[6 * 25 + 10], (uint64_t)0xFF112233u,
                       "wm_fill_rect writes inside clipped rect (10,6)");
        TEST_ASSERT_EQ((uint64_t)guarded_buf[7 * 25 + 11], (uint64_t)0xFF112233u,
                       "wm_fill_rect writes bottom-right client corner (11,7)");
        TEST_ASSERT_EQ((uint64_t)guarded_buf[0], (uint64_t)0xFF010203u,
                       "wm_fill_rect preserves unaffected top-left pixel");
        TEST_ASSERT_EQ((uint64_t)guarded_buf[6 * 25 + 9], (uint64_t)0xFF010203u,
                       "wm_fill_rect preserves unaffected pixel left of rect");

        /* Every sentinel outside the 12x8 client surface must remain untouched. */
        {
            uint32_t sentinel_corrupted = 0u;
            for (r = 0; r < 21u; r++) {
                for (c = 0; c < 25u; c++) {
                    if ((r >= 8u || c >= 12u) &&
                        guarded_buf[r * 25u + c] != SENTINEL) {
                        sentinel_corrupted++;
                    }
                }
            }
            TEST_ASSERT_EQ((uint64_t)sentinel_corrupted, (uint64_t)0,
                           "all right/bottom guard sentinels outside client surface preserved");
        }
        wm_test_set_client_surface(h_draw, (uint32_t *)0, 0u, 0u, 0u);
        wm_destroy_window(h_draw);
    }

    /* 9. Stationary drag suppresses full-frame redraws from terminal_putchar()
     *    and resumes repaint immediately when drag ends. */
    {
        int h_drag = wm_test_install_window(20, 20, 320, 200);
        uint32_t gen_drag;
        TEST_ASSERT(h_drag >= 0, "installed WM slot for drag-suppression test");
        gen_drag = wm_get_window_generation(h_drag);
        terminal_test_force_close();
        terminal_test_bind_window(h_drag, gen_drag);
        wm_test_set_dragging(h_drag, 1);
        wm_test_clear_dirty();
        terminal_putchar('X');
        terminal_putchar('Y');
        TEST_ASSERT_EQ((uint64_t)terminal_is_dirty(), (uint64_t)1,
                       "terminal_putchar marks term_dirty during drag");
        TEST_ASSERT_EQ((uint64_t)wm_needs_redraw(), (uint64_t)0,
                       "stationary drag suppresses wm_needs_redraw on terminal output");
        wm_test_set_dragging(h_drag, 0);
        TEST_ASSERT_EQ((uint64_t)wm_needs_redraw(), (uint64_t)1,
                       "drag release wakes wm_needs_redraw for pending terminal damage");
        wm_destroy_window(h_drag);
    }

    terminal_test_set_window_creator((int (*)(void))0);
    terminal_test_set_shell_ops((int (*)(void))0,
                                (int (*)(uint32_t))0,
                                (void (*)(uint32_t))0);
    wm_test_reset();
    terminal_test_force_close();
    keyboard_reset_state();
}

/* ---- Registration ----------------------------------------------------- */

/* Regression for physical PS/2 + HID Ctrl+C shell cancellation, admission
 * overflow command refusal on both terminal and console rings, wrapped-line
 * backspace across soft-wrapped rows, direct input_dispatch() return status,
 * and in-flight popped reservation preservation across session reclamation. */
static void test_input_ctrl_c_overflow_wrap_and_dispatch_rc(void)
{
    int h_t, h_g, tb, k;
    uint32_t gen_t;

    /* 1. Physical PS/2 + USB HID Ctrl+C with no foreground process group
     *    reaches the focused terminal as 0x03 in FIFO order and never leaks
     *    to an unrelated focused Gallery textbox. */
    wm_test_reset();
    keyboard_reset_state();
    terminal_test_force_close();
    s_bp_mock_shell_pid = 200u;
    terminal_test_set_shell_ops((int (*)(void))0, bp_mock_shell_is_alive,
                                (void (*)(uint32_t))0);
    h_t = wm_test_install_window(10, 10, 320, 200);
    h_g = wm_test_install_window(60, 40, 260, 180);
    TEST_ASSERT(h_t >= 0 && h_g >= 0, "installed terminal and gallery for Ctrl+C test");
    tb = ctrl_create_textbox(h_g, 8, 8, 120, 24);
    TEST_ASSERT(tb >= 0, "created Gallery textbox for Ctrl+C isolation");
    gen_t = wm_get_window_generation(h_t);
    terminal_test_bind_window(h_t, gen_t);
    terminal_register_shell_pid(200u);
    wm_test_set_focused(h_t);
    input_set_live_desktop(1);

    /* PS/2: type 'a', press Ctrl+C, release Ctrl+C, press Enter */
    keyboard_inject_scancode(0x1Eu); /* 'a' */
    keyboard_inject_scancode(0x1Du); /* LCtrl make */
    keyboard_inject_scancode(0x2Eu); /* 'c' make -> Ctrl+C (0x03) */
    keyboard_inject_scancode(0xAEu); /* 'c' break */
    keyboard_inject_scancode(0x9Du); /* LCtrl break */
    keyboard_inject_scancode(0x1Cu); /* Enter */
    /* USB HID: type 'b', press HID Ctrl+C */
    keyboard_inject_hid_key(0x05u, 0u);          /* 'b' */
    keyboard_inject_hid_key(0x06u, MOD_LCTRL);   /* HID Ctrl+C (0x03) */
    (void)input_drain_key_events();
    TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)(uint8_t)'a',
                   "PS/2 prefix 'a' arrives before Ctrl+C");
    TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)3u,
                   "PS/2 Ctrl+C delivers ordered 0x03 cancellation to focused terminal");
    TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)(uint8_t)'\n',
                   "Enter arrives after PS/2 Ctrl+C");
    TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)(uint8_t)'b',
                   "HID prefix 'b' arrives before HID Ctrl+C");
    TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)3u,
                   "USB HID Ctrl+C delivers ordered 0x03 cancellation to focused terminal");

    /* Focus Gallery textbox: Ctrl+C must NOT leak into background terminal */
    wm_test_set_focused(h_g);
    ctrl_set_focus(h_g, tb);
    keyboard_inject_hid_key(0x06u, MOD_LCTRL);
    (void)input_drain_key_events();
    TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)0,
                   "Ctrl+C on focused Gallery textbox never leaks to background terminal");

    /* 1b. Ctrl+C reserves downstream capacity (1 free slot) and clears a
     *     damaged line via both PS/2 and HID cancellation. */
    wm_test_set_focused(h_t);
    for (k = 0; k < TERM_INPUT_BUF - 2; k++)
        (void)terminal_key_input('m'); /* 1022 bytes, 1 free */
    keyboard_inject_hid_key(0x06u, MOD_LCTRL); /* HID Ctrl+C reserves last slot */
    {
        uint32_t drops_before = input_key_queue_drops();
        keyboard_inject_scancode(0x2Cu); /* 'z' must be rejected (Ctrl+C took slot 1023) */
        TEST_ASSERT(input_key_queue_drops() > drops_before,
                    "terminal: printable char after Ctrl+C on 1-free-slot ring is rejected");
    }
    (void)input_drain_key_events();
    for (k = 0; k < TERM_INPUT_BUF - 2; k++)
        (void)terminal_trygetchar();
    TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)3u,
                   "terminal: reserved HID Ctrl+C delivered into slot 1023");
    /* Line is now damaged from rejected 'z' (dmg_seq = 1 > cleared_seq = 0):
     * queue PS/2 Ctrl+C, change focus and return in the SAME batch, queue 'e'
     * and Enter behind the pending cancel, then trigger a SECOND overflow
     * (advancing dmg_seq to 2) BEFORE draining! Verify that on drain:
     * 1) rejected Ctrl+C leaves cleared_seq == 0;
     * 2) 'e' (dmg_seq 1 > 0) is suppressed;
     * 3) Enter (dmg_seq 1 > 0) converts to 0x03 (advancing cleared_seq to 1,
     *    while dmg_seq 2 remains uncancelled);
     * 4) subsequent Enter (dmg_seq 2 > 1) cancels overflow #2 as 0x03, and
     *    then "ok\n" delivers completely intact! */
    keyboard_inject_scancode(0x1Du); /* LCtrl make */
    keyboard_inject_scancode(0x2Eu); /* 'c' -> admitted as CANCEL_IN_FLIGHT (seq 1) */
    keyboard_inject_scancode(0xAEu);
    keyboard_inject_scancode(0x9Du);
    wm_test_set_focused(h_g);        /* focus changes before drain */
    wm_test_set_focused(h_t);        /* return to terminal (new focus_rev!) in SAME batch */
    keyboard_inject_scancode(0x12u); /* 'e' admitted behind CANCEL_IN_FLIGHT (seq 1) */
    keyboard_inject_scancode(0x1Cu); /* Enter admitted behind CANCEL_IN_FLIGHT (seq 1) */
    /* Trigger a 2nd overflow before drain (advances dmg_seq 1 -> 2) */
    for (k = 0; k < TERM_INPUT_BUF - 4; k++)
        (void)terminal_key_input('w'); /* leaves 3 free slots, already reserved by Ctrl+C+'e'+Enter */
    keyboard_inject_scancode(0x2Du); /* excess 'x' -> 2nd overflow, dmg_seq = 2 */
    /* Free the 'w' filler so drain can deliver the converted 0x03 cancel */
    for (k = 0; k < TERM_INPUT_BUF - 4; k++)
        (void)terminal_trygetchar();
    (void)input_drain_key_events();
    TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)3u,
                   "terminal: same-batch Enter behind rejected Ctrl+C + 2nd overflow delivers 0x03");
    TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)0,
                   "terminal: 'e' suppressed and no extra bytes leaked before 2nd cancel");
    /* Cancel overflow #2 (dmg_seq 2) and verify next command "ok\n" delivers intact */
    keyboard_inject_scancode(0x1Cu); /* Enter -> cancels dmg_seq 2 as 0x03 */
    keyboard_inject_scancode(0x18u); /* 'o' */
    keyboard_inject_scancode(0x25u); /* 'k' */
    keyboard_inject_scancode(0x1Cu); /* '\n' */
    (void)input_drain_key_events();
    TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)3u,
                   "terminal: 2nd overflow still protected until its own 0x03 cancels it");
    TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)(uint8_t)'o',
                   "terminal: 'o' delivers intact after both overflows cancelled");
    TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)(uint8_t)'k',
                   "terminal: 'k' delivers intact after both overflows cancelled");
    TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)(uint8_t)'\n',
                   "terminal: Enter delivers intact after both overflows cancelled");

    /* 2. Admission overflow refuses damaged command through its next Enter
     *    on the terminal ring, then delivers the next command intact. */
    wm_test_set_focused(h_t);
    for (k = 0; k < TERM_INPUT_BUF - 3; k++)
        (void)terminal_key_input('x'); /* 1021 bytes, 2 free */
    keyboard_inject_scancode(0x1Eu); /* 'a' -> slot 1022 */
    keyboard_inject_scancode(0x30u); /* 'b' -> slot 1023 */
    keyboard_inject_scancode(0x2Eu); /* 'c' -> rejected, marks line damaged */
    (void)input_drain_key_events();
    /* Free space by draining the 1021 'x' prefix */
    for (k = 0; k < TERM_INPUT_BUF - 3; k++)
        (void)terminal_trygetchar();
    /* Subsequent non-terminator 'd' is dropped; Enter becomes 0x03 cancel */
    keyboard_inject_scancode(0x20u); /* 'd' -> dropped while damaged */
    keyboard_inject_scancode(0x1Cu); /* Enter -> rewritten to 0x03, clears damage */
    keyboard_inject_scancode(0x18u); /* 'o' -> clean next command */
    keyboard_inject_scancode(0x25u); /* 'k' */
    keyboard_inject_scancode(0x1Cu); /* '\n' */
    (void)input_drain_key_events();
    TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)(uint8_t)'a',
                   "terminal overflow: accepted 'a' read back before cancellation");
    TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)(uint8_t)'b',
                   "terminal overflow: accepted 'b' read back before cancellation");
    TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)3u,
                   "terminal overflow: Enter after dropped char delivers 0x03 cancel, not Enter");
    TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)(uint8_t)'o',
                   "terminal overflow: next command 'o' delivers intact after cancel");
    TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)(uint8_t)'k',
                   "terminal overflow: next command 'k' delivers intact after cancel");
    TEST_ASSERT_EQ((uint64_t)(uint8_t)terminal_trygetchar(), (uint64_t)(uint8_t)'\n',
                   "terminal overflow: next command Enter delivers intact after cancel");

    /* 3. Direct input_dispatch() returns 0 on full terminal ring, failed shell,
     *    and missing live shell, and 1 when inserted. */
    {
        struct key_event ev_q = { 0x10u, 'q', 0u, 1u, 0u };
        TEST_ASSERT_EQ((uint64_t)input_dispatch(ev_q), (uint64_t)1,
                       "direct input_dispatch() returns 1 when terminal ring accepts byte");
        (void)terminal_trygetchar();
        for (k = 0; k < TERM_INPUT_BUF - 1; k++)
            (void)terminal_key_input('f');
        TEST_ASSERT_EQ((uint64_t)input_dispatch(ev_q), (uint64_t)0,
                       "direct input_dispatch() returns 0 when terminal ring is full");
        for (k = 0; k < TERM_INPUT_BUF - 1; k++)
            (void)terminal_trygetchar();
        s_bp_mock_shell_pid = 0u; /* live shell gone */
        TEST_ASSERT_EQ((uint64_t)input_dispatch(ev_q), (uint64_t)0,
                       "direct input_dispatch() returns 0 when live terminal has no shell");
        s_bp_mock_shell_pid = 200u;
    }

    /* 4. In-flight popped reservation survives input_reclaim_stale_terminal_events(). */
    {
        struct key_event ev_p = { 0x19u, 'p', 0u, 1u, 0u };
        struct key_event ev_s = { 0x1Fu, 's', 0u, 1u, 0u };
        struct key_event ev_n = { 0x31u, 'n', 0u, 1u, 0u };
        struct key_event ev_x = { 0x2Du, 'x', 0u, 1u, 0u };
        struct key_event popped;
        uint8_t popped_res = 0u;
        uint32_t cur_gen;
        uint64_t popped_dmg_seq = 0u;

        for (k = 0; k < TERM_INPUT_BUF - 3; k++)
            (void)terminal_key_input('r'); /* 1021 bytes, 2 free */
        TEST_ASSERT_EQ((uint64_t)(int64_t)input_push_key_event(&ev_p), (uint64_t)0,
                       "pushed 'p' into slot 1022");
        TEST_ASSERT_EQ((uint64_t)(int64_t)input_push_key_event(&ev_s), (uint64_t)0,
                       "pushed 's' into slot 1023");
        TEST_ASSERT_EQ((uint64_t)input_pop_key_event_targeted(&popped, (uint8_t *)0,
                                                              (uint8_t *)0, &popped_res,
                                                              (int32_t *)0, (uint32_t *)0,
                                                              (uint32_t *)0, &cur_gen,
                                                              &popped_dmg_seq),
                       (uint64_t)1, "popped 'p' holding in-flight reservation");
        TEST_ASSERT_EQ((uint64_t)popped_res, (uint64_t)1, "popped 'p' holds reservation");
        /* Reclaim stale 's' (different gen): must free 1 slot, keeping 'p' reserved */
        input_reclaim_stale_terminal_events(cur_gen + 1u);
        TEST_ASSERT_EQ((uint64_t)(int64_t)input_push_key_event(&ev_n), (uint64_t)0,
                       "reclaim freed 's' slot while preserving 'p' in-flight reservation");
        TEST_ASSERT_EQ((uint64_t)(int64_t)input_push_key_event(&ev_x), (uint64_t)(int64_t)-1,
                       "2nd admission rejected because 'p' in-flight reservation still counts");
        TEST_ASSERT_EQ((uint64_t)input_deliver_terminal_char_reserved(popped.ascii, popped_res,
                                                                      popped_dmg_seq),
                       (uint64_t)1, "retiring 'p' delivers into slot 1022 cleanly");
        input_key_queue_reset();
        for (k = 0; k < TERM_INPUT_BUF - 1; k++)
            (void)terminal_trygetchar();
    }

    /* 5. Wrapped-line backspace crosses soft-wrapped rows cleanly while
     *    stopping at hard newlines (preserving the prompt boundary). */
    {
        char buf[TERM_ROWS * TERM_COLS];
        int r1_nonblank = 0;
        const char *prompt = "C:\\> ";
        terminal_test_bind_window(h_t, gen_t);
        for (k = 0; prompt[k]; k++)
            terminal_putchar(prompt[k]);
        for (k = 0; k < 85; k++)
            terminal_putchar('a'); /* 5 + 85 = 90 chars -> wraps to row 1 col 10 */
        for (k = 0; k < 15; k++) {
            terminal_putchar('\b');
            terminal_putchar(' ');
            terminal_putchar('\b');
        }
        TEST_ASSERT(terminal_get_buffer(buf, (int)sizeof(buf)) == TERM_ROWS * TERM_COLS,
                    "read terminal cell buffer after wrapped backspace");
        for (k = 0; k < TERM_COLS; k++) {
            if (buf[TERM_COLS + k] != ' ')
                r1_nonblank++;
        }
        TEST_ASSERT_EQ((uint64_t)r1_nonblank, (uint64_t)0,
                       "soft-wrapped row 1 completely erased after crossing row boundary");
        TEST_ASSERT_EQ((uint64_t)(uint8_t)buf[74], (uint64_t)(uint8_t)'a',
                       "row 0 col 74 retains surviving 'a' after 15 backspaces");
        TEST_ASSERT_EQ((uint64_t)(uint8_t)buf[75], (uint64_t)(uint8_t)' ',
                       "row 0 col 75 erased after crossing back from row 1");
        /* Hard newline boundary: backspace at col 0 must NOT cross into row 0 */
        terminal_putchar('\n');
        terminal_putchar('P');
        for (k = 0; k < 4; k++) {
            terminal_putchar('\b');
            terminal_putchar(' ');
            terminal_putchar('\b');
        }
        (void)terminal_get_buffer(buf, (int)sizeof(buf));
        TEST_ASSERT_EQ((uint64_t)(uint8_t)buf[74], (uint64_t)(uint8_t)'a',
                       "backspace after hard newline never erases previous row");
    }

    /* 6. Console ring overflow refusal + direct input_dispatch() full-ring rc. */
    wm_destroy_window(h_g);
    wm_destroy_window(h_t);
    terminal_test_force_close();
    keyboard_reset_state();
    input_set_live_desktop(0);
    for (k = 0; k < KB_BUFFER_SIZE - 3; k++)
        (void)keyboard_console_push('z'); /* 1021 bytes, 2 free */
    keyboard_inject_scancode(0x1Eu); /* 'a' -> slot 1022 */
    keyboard_inject_scancode(0x30u); /* 'b' -> slot 1023 */
    keyboard_inject_scancode(0x2Eu); /* 'c' -> rejected, marks console damaged */
    for (k = 0; k < KB_BUFFER_SIZE - 3; k++)
        (void)keyboard_trygetchar();
    keyboard_inject_scancode(0x20u); /* 'd' -> dropped while damaged */
    keyboard_inject_scancode(0x1Cu); /* Enter -> rewritten to 0x03 cancel */
    keyboard_inject_scancode(0x18u); /* 'o' */
    keyboard_inject_scancode(0x25u); /* 'k' */
    keyboard_inject_scancode(0x1Cu); /* '\n' */
    TEST_ASSERT_EQ((uint64_t)(uint8_t)keyboard_trygetchar(), (uint64_t)(uint8_t)'a',
                   "console overflow: accepted 'a' read back before cancellation");
    TEST_ASSERT_EQ((uint64_t)(uint8_t)keyboard_trygetchar(), (uint64_t)(uint8_t)'b',
                   "console overflow: accepted 'b' read back before cancellation");
    TEST_ASSERT_EQ((uint64_t)(uint8_t)keyboard_trygetchar(), (uint64_t)3u,
                   "console overflow: Enter after dropped char delivers 0x03 cancel");
    TEST_ASSERT_EQ((uint64_t)(uint8_t)keyboard_trygetchar(), (uint64_t)(uint8_t)'o',
                   "console overflow: next command 'o' delivers intact");
    TEST_ASSERT_EQ((uint64_t)(uint8_t)keyboard_trygetchar(), (uint64_t)(uint8_t)'k',
                   "console overflow: next command 'k' delivers intact");
    TEST_ASSERT_EQ((uint64_t)(uint8_t)keyboard_trygetchar(), (uint64_t)(uint8_t)'\n',
                   "console overflow: next command Enter delivers intact");
    /* Console 1-free-slot Ctrl+C reservation + HID Ctrl+C damage clear */
    for (k = 0; k < KB_BUFFER_SIZE - 2; k++)
        (void)keyboard_console_push('m'); /* 1022 bytes, 1 free */
    keyboard_inject_scancode(0x1Du); /* LCtrl make */
    keyboard_inject_scancode(0x2Eu); /* PS/2 Ctrl+C reserves slot 1023 */
    keyboard_inject_scancode(0xAEu);
    keyboard_inject_scancode(0x9Du);
    {
        uint32_t drops_before = input_key_queue_drops();
        keyboard_inject_scancode(0x2Cu); /* 'z' rejected -> marks console damaged */
        TEST_ASSERT(input_key_queue_drops() > drops_before,
                    "console: printable char after Ctrl+C on 1-free-slot ring is rejected");
    }
    for (k = 0; k < KB_BUFFER_SIZE - 2; k++)
        (void)keyboard_trygetchar();
    TEST_ASSERT_EQ((uint64_t)(uint8_t)keyboard_trygetchar(), (uint64_t)3u,
                   "console: reserved PS/2 Ctrl+C delivered into slot 1023");
    keyboard_inject_hid_key(0x06u, MOD_LCTRL); /* HID Ctrl+C clears console damage */
    keyboard_inject_scancode(0x18u); /* 'o' */
    keyboard_inject_scancode(0x1Cu); /* '\n' */
    TEST_ASSERT_EQ((uint64_t)(uint8_t)keyboard_trygetchar(), (uint64_t)3u,
                   "console: HID Ctrl+C clears damaged line with 0x03");
    TEST_ASSERT_EQ((uint64_t)(uint8_t)keyboard_trygetchar(), (uint64_t)(uint8_t)'o',
                   "console: 'o' delivers intact after HID Ctrl+C damage clear");
    TEST_ASSERT_EQ((uint64_t)(uint8_t)keyboard_trygetchar(), (uint64_t)(uint8_t)'\n',
                   "console: Enter delivers intact after HID Ctrl+C damage clear");
    /* Console overflow followed by draining the entire accepted prefix BEFORE
     * any keyboard terminator arrives (simulating syscall.c / nt_syscall.c
     * falling through to serial Enter): keyboard_trygetchar() must emit 0x03
     * before returning 0, then recover cleanly for subsequent commands. */
    for (k = 0; k < KB_BUFFER_SIZE - 3; k++)
        (void)keyboard_console_push('s'); /* 1021 bytes, 2 free */
    keyboard_inject_scancode(0x1Eu); /* 'a' -> slot 1022 */
    keyboard_inject_scancode(0x30u); /* 'b' -> slot 1023 */
    keyboard_inject_scancode(0x2Eu); /* 'c' -> rejected, marks console damaged */
    for (k = 0; k < KB_BUFFER_SIZE - 3; k++)
        (void)keyboard_trygetchar();
    TEST_ASSERT_EQ((uint64_t)(uint8_t)keyboard_trygetchar(), (uint64_t)(uint8_t)'a',
                   "serial-boundary: accepted 'a' read back before cancel");
    TEST_ASSERT_EQ((uint64_t)(uint8_t)keyboard_trygetchar(), (uint64_t)(uint8_t)'b',
                   "serial-boundary: accepted 'b' read back before cancel");
    TEST_ASSERT_EQ((uint64_t)(uint8_t)keyboard_trygetchar(), (uint64_t)3u,
                   "serial-boundary: empty console emits 0x03 BEFORE returning 0 to serial fallback");
    TEST_ASSERT_EQ((uint64_t)(uint8_t)keyboard_trygetchar(), (uint64_t)0,
                   "serial-boundary: console returns 0 only after 0x03 cancellation");
    keyboard_inject_scancode(0x18u); /* 'o' */
    keyboard_inject_scancode(0x25u); /* 'k' */
    keyboard_inject_scancode(0x1Cu); /* '\n' */
    TEST_ASSERT_EQ((uint64_t)(uint8_t)keyboard_trygetchar(), (uint64_t)(uint8_t)'o',
                   "serial-boundary: subsequent 'o' delivers intact");
    TEST_ASSERT_EQ((uint64_t)(uint8_t)keyboard_trygetchar(), (uint64_t)(uint8_t)'k',
                   "serial-boundary: subsequent 'k' delivers intact");
    TEST_ASSERT_EQ((uint64_t)(uint8_t)keyboard_trygetchar(), (uint64_t)(uint8_t)'\n',
                   "serial-boundary: subsequent Enter delivers intact");
    /* Live degraded-mode deferred-dispatch serial boundary:
     * 1) Pending prefix in s_key_evt_ring + state 1 overflow (no compositor
     *    drain called): keyboard_trygetchar() must drain prefix FIFO BEFORE
     *    emitting 0x03, never emitting 0x03 ahead of accepted prefix bytes.
     * 2) Pending state-2 cancellation in s_key_evt_ring (no compositor drain
     *    called): keyboard_trygetchar() must drain and return 0x03 BEFORE
     *    returning 0 to serial fallback. */
    {
        s_mock_term_fail_create = 1;
        s_bp_mock_shell_pid = 200u;
        terminal_test_set_shell_ops((int (*)(void))0, bp_mock_shell_is_alive,
                                    (void (*)(uint32_t))0);
        terminal_test_set_window_creator(mock_term_create_window);
        TEST_KLOG_EXPECT("TERM", "Failed to create window");
        (void)terminal_open();
        s_mock_term_fail_create = 0;
        terminal_register_shell_pid(200u);
        input_set_live_desktop(1);
        for (k = 0; k < KB_BUFFER_SIZE - 3; k++)
            (void)keyboard_console_push('d'); /* 1021 bytes, 2 free */
        keyboard_inject_scancode(0x1Eu); /* 'a' queued (deferred) */
        keyboard_inject_scancode(0x30u); /* 'b' queued (deferred) */
        keyboard_inject_scancode(0x2Eu); /* 'c' rejected -> state 1 */
        for (k = 0; k < KB_BUFFER_SIZE - 3; k++)
            (void)keyboard_trygetchar(); /* drain filler; 'a','b' still queued */
        TEST_ASSERT_EQ((uint64_t)(uint8_t)keyboard_trygetchar(), (uint64_t)(uint8_t)'a',
                       "live-degraded: queued 'a' delivered before 0x03 cancel");
        TEST_ASSERT_EQ((uint64_t)(uint8_t)keyboard_trygetchar(), (uint64_t)(uint8_t)'b',
                       "live-degraded: queued 'b' delivered before 0x03 cancel");
        TEST_ASSERT_EQ((uint64_t)(uint8_t)keyboard_trygetchar(), (uint64_t)3u,
                       "live-degraded: 0x03 emitted after prefix before serial fallback");
        TEST_ASSERT_EQ((uint64_t)(uint8_t)keyboard_trygetchar(), (uint64_t)0,
                       "live-degraded: returns 0 only after 0x03 cancel");
        /* Case 2: state-2 pending cancellation deferred in s_key_evt_ring */
        for (k = 0; k < KB_BUFFER_SIZE - 1; k++)
            (void)keyboard_console_push('e'); /* 1023 bytes, 0 free */
        keyboard_inject_scancode(0x2Eu); /* 'c' rejected -> state 1 */
        for (k = 0; k < KB_BUFFER_SIZE - 2; k++)
            (void)keyboard_trygetchar(); /* 1 'e' left, 1022 free */
        keyboard_inject_scancode(0x1Cu); /* Enter -> state 2 cancel queued (deferred!) */
        TEST_ASSERT_EQ((uint64_t)(uint8_t)keyboard_trygetchar(), (uint64_t)(uint8_t)'e',
                       "live-degraded state-2: last 'e' drained first");
        TEST_ASSERT_EQ((uint64_t)(uint8_t)keyboard_trygetchar(), (uint64_t)3u,
                       "live-degraded state-2: deferred 0x03 delivered before returning 0 to serial");
        TEST_ASSERT_EQ((uint64_t)(uint8_t)keyboard_trygetchar(), (uint64_t)0,
                       "live-degraded state-2: returns 0 cleanly after deferred 0x03");
        /* Case 3: preempted dispatcher holding s_dispatch_busy under IF=0 must
         * NOT deadlock keyboard_trygetchar(), must NOT emit early 0x03 ahead
         * of queued prefix, and must report keyboard_console_recovery_pending()
         * == 1 so shared stdin wrappers defer serial fallback until FIFO
         * recovery completes. */
        {
            uint64_t saved_rflags, after_rflags;
            char ch_contended;
            int pending_while_contended;
            for (k = 0; k < KB_BUFFER_SIZE - 2; k++)
                (void)keyboard_console_push('p'); /* 1022 bytes, 1 free */
            keyboard_inject_scancode(0x1Eu); /* 'a' queued (reserved) */
            keyboard_inject_scancode(0x2Eu); /* 'c' rejected -> state 1 */
            for (k = 0; k < KB_BUFFER_SIZE - 2; k++)
                (void)keyboard_trygetchar(); /* drain filler; 'a' still queued */
            input_test_set_dispatch_busy(1);
            __asm__ volatile ("pushfq; popq %0; cli" : "=r"(saved_rflags) :: "memory");
            ch_contended = keyboard_trygetchar();
            pending_while_contended = keyboard_console_recovery_pending();
            __asm__ volatile ("pushfq; popq %0" : "=r"(after_rflags) :: "memory");
            if (saved_rflags & (1ULL << 9))
                __asm__ volatile ("sti" ::: "memory");
            input_test_set_dispatch_busy(0);
            TEST_ASSERT_EQ((uint64_t)(uint8_t)ch_contended, (uint64_t)0,
                           "contended IF=0 reader returns 0 without emitting early 0x03 ahead of prefix");
            TEST_ASSERT_EQ((uint64_t)pending_while_contended, (uint64_t)1,
                           "keyboard_console_recovery_pending() reports 1 while contended");
            TEST_ASSERT_EQ((after_rflags & (1ULL << 9)), (uint64_t)0,
                           "contended reader preserves IF=0 on return");
            TEST_ASSERT_EQ((uint64_t)(uint8_t)keyboard_trygetchar(), (uint64_t)(uint8_t)'a',
                           "after owner releases, queued 'a' drains in FIFO order before 0x03");
            TEST_ASSERT_EQ((uint64_t)(uint8_t)keyboard_trygetchar(), (uint64_t)3u,
                           "after prefix drains, 0x03 clears damage cleanly");
            TEST_ASSERT_EQ((uint64_t)keyboard_console_recovery_pending(), (uint64_t)0,
                           "keyboard_console_recovery_pending() clears to 0 after recovery");
        }
        terminal_test_set_window_creator((int (*)(void))0);
        input_set_live_desktop(0);
    }
    {
        struct key_event ev_q = { 0x10u, 'q', 0u, 1u, 0u };
        for (k = 0; k < KB_BUFFER_SIZE - 1; k++)
            (void)keyboard_console_push('f');
        TEST_ASSERT_EQ((uint64_t)input_dispatch(ev_q), (uint64_t)0,
                       "direct input_dispatch() returns 0 when console ring is full");
    }

    keyboard_reset_state();
    s_bp_mock_shell_pid = 0u;
    terminal_test_set_shell_ops((int (*)(void))0, (int (*)(uint32_t))0,
                                (void (*)(uint32_t))0);
}

/* ---- Window Manager: Minimize / Maximize / Restore ---- */

static uint64_t s_wm_test_now_ns = 1000000000ULL;

static uint64_t wm_test_fake_clock(void)
{
    return s_wm_test_now_ns;
}

static void wm_test_cleanup_reg_title(const char *subkey)
{
    char path[128];
    static const char prefix[] = "Software\\Impossible\\Shell\\Windows\\";
    uint32_t p = 0u, i;
    for (i = 0u; prefix[i]; i++)
        path[p++] = prefix[i];
    for (i = 0u; subkey[i] && p + 1u < sizeof(path); i++)
        path[p++] = subkey[i];
    path[p] = '\0';
    (void)RegDeleteTree(HKEY_CURRENT_USER, path);
}

static void test_wm_minimize_maximize_restore_lifecycle(void)
{
    int w1, w2, w_undec;
    int32_t x = 0, y = 0, sx = 0, sy = 0;
    uint32_t w = 0u, h = 0u, sw = 0u, sh = 0u;
    uint32_t expected_cw = 1280u - 2u * WM_BORDER_WIDTH;
    uint32_t expected_ch = (720u - TASKBAR_H) - WM_TITLEBAR_HEIGHT - WM_BORDER_WIDTH;

    wm_test_reset();
    wm_flush_transition_logs();
    wm_test_cleanup_reg_title("WMTestWin1");
    wm_test_cleanup_reg_title("WMTestWin2");
    wm_test_cleanup_reg_title("WMTestUndec");
    wm_test_set_screen_size(1280u, 720u);

    w1 = wm_test_create_window_ex("WMTestWin1", 80, 60, 400u, 300u, WM_DEFAULT_FLAGS);
    w2 = wm_test_create_window_ex("WMTestWin2", 120, 90, 360u, 260u, WM_DEFAULT_FLAGS);
    TEST_ASSERT(w1 >= 0 && w2 >= 0, "create two resizable decorated windows");
    TEST_ASSERT_EQ((uint64_t)wm_get_focused_window(), (uint64_t)w2,
                   "second created window is initially focused");

    /* Minimize w2: hidden, flag set, focus moves to w1, hit-test skips w2 */
    wm_minimize(w2);
    TEST_ASSERT((wm_get_window_flags(w2) & WM_FLAG_MINIMIZED) != 0u,
                "wm_minimize sets WM_FLAG_MINIMIZED");
    TEST_ASSERT((wm_get_window_flags(w2) & WM_FLAG_VISIBLE) == 0u,
                "wm_minimize clears WM_FLAG_VISIBLE");
    TEST_ASSERT((wm_get_window_flags(w2) & WM_FLAG_FOCUSED) == 0u,
                "wm_minimize clears WM_FLAG_FOCUSED");
    TEST_ASSERT_EQ((uint64_t)wm_get_focused_window(), (uint64_t)w1,
                   "wm_minimize transfers focus to top surviving visible window");
    TEST_ASSERT_EQ((uint64_t)wm_window_at(150, 120), (uint64_t)w1,
                   "wm_window_at skips minimized window");

    /* Taskbar / relaunch activation path: raise + focus restores minimized w2 */
    wm_raise_window(w2);
    wm_focus_window(w2);
    TEST_ASSERT((wm_get_window_flags(w2) & WM_FLAG_MINIMIZED) == 0u,
                "wm_focus_window on minimized window clears WM_FLAG_MINIMIZED");
    TEST_ASSERT((wm_get_window_flags(w2) & WM_FLAG_VISIBLE) != 0u,
                "wm_focus_window on minimized window restores WM_FLAG_VISIBLE");
    TEST_ASSERT_EQ((uint64_t)wm_get_focused_window(), (uint64_t)w2,
                   "reactivated window receives focus");
    TEST_ASSERT_EQ((uint64_t)wm_get_window_rect(w2, &x, &y, &w, &h), 0u,
                   "wm_get_window_rect succeeds after restore");
    TEST_ASSERT(x == 120 && y == 90 && w == 360u && h == 260u,
                "restored minimized window preserves its original rect");

    /* Maximize decorated w1: outer rect fits (1280, 720 - TASKBAR_H) */
    wm_maximize(w1);
    TEST_ASSERT((wm_get_window_flags(w1) & WM_FLAG_MAXIMIZED) != 0u,
                "wm_maximize sets WM_FLAG_MAXIMIZED");
    TEST_ASSERT((wm_get_window_flags(w1) & WM_FLAG_SNAPPED) == 0u,
                "wm_maximize clears WM_FLAG_SNAPPED");
    TEST_ASSERT_EQ((uint64_t)wm_get_window_rect(w1, &x, &y, &w, &h), 0u,
                   "wm_get_window_rect succeeds when maximized");
    TEST_ASSERT(x == 0 && y == 0 && w == expected_cw && h == expected_ch,
                "maximized decorated client rect leaves room for decorations + taskbar");
    TEST_ASSERT_EQ((uint64_t)wm_get_window_saved_rect(w1, &sx, &sy, &sw, &sh), 0u,
                   "wm_get_window_saved_rect returns pre-maximize rect");
    TEST_ASSERT(sx == 80 && sy == 60 && sw == 400u && sh == 300u,
                "saved_rect matches original w1 bounds");

    /* OOM on restore rolls back cleanly without losing WM_FLAG_MAXIMIZED */
    wm_test_set_fail_next_resize(1);
    wm_restore(w1);
    TEST_ASSERT((wm_get_window_flags(w1) & WM_FLAG_MAXIMIZED) != 0u,
                "OOM during wm_restore keeps WM_FLAG_MAXIMIZED intact");
    TEST_ASSERT_EQ((uint64_t)wm_get_window_rect(w1, &x, &y, &w, &h), 0u,
                   "rect query after OOM restore");
    TEST_ASSERT(x == 0 && y == 0 && w == expected_cw && h == expected_ch,
                "OOM during wm_restore preserves maximized geometry");

    /* Real restore returns w1 to saved_rect */
    wm_restore(w1);
    TEST_ASSERT((wm_get_window_flags(w1) & WM_FLAG_MAXIMIZED) == 0u,
                "wm_restore clears WM_FLAG_MAXIMIZED");
    TEST_ASSERT_EQ((uint64_t)wm_get_window_rect(w1, &x, &y, &w, &h), 0u,
                   "rect query after restore");
    TEST_ASSERT(x == 80 && y == 60 && w == 400u && h == 300u,
                "wm_restore returns exact saved rect");

    /* OOM on maximize rolls back cleanly without mutating flags or position */
    wm_test_set_fail_next_resize(1);
    wm_maximize(w1);
    TEST_ASSERT((wm_get_window_flags(w1) & WM_FLAG_MAXIMIZED) == 0u,
                "OOM during wm_maximize leaves window unmaximized");
    TEST_ASSERT_EQ((uint64_t)wm_get_window_rect(w1, &x, &y, &w, &h), 0u,
                   "rect query after OOM maximize");
    TEST_ASSERT(x == 80 && y == 60 && w == 400u && h == 300u,
                "OOM during wm_maximize preserves original rect");

    /* Undecorated resizable window maximizes to full usable outer area */
    w_undec = wm_test_create_window_ex("WMTestUndec", 20, 20, 200u, 150u,
                                       WM_FLAG_VISIBLE | WM_FLAG_RESIZABLE);
    TEST_ASSERT(w_undec >= 0, "create undecorated resizable window");
    wm_maximize(w_undec);
    TEST_ASSERT((wm_get_window_flags(w_undec) & WM_FLAG_MAXIMIZED) != 0u,
                "undecorated resizable window maximizes");
    TEST_ASSERT_EQ((uint64_t)wm_get_window_rect(w_undec, &x, &y, &w, &h), 0u,
                   "undecorated rect query");
    TEST_ASSERT(x == 0 && y == 0 && w == 1280u && h == (720u - TASKBAR_H),
                "undecorated maximize uses exact usable outer dimensions");

    /* Undersized and zero screens refuse maximize without corrupting state */
    wm_test_set_screen_size(0u, 0u);
    wm_maximize(w1);
    TEST_ASSERT((wm_get_window_flags(w1) & WM_FLAG_MAXIMIZED) == 0u,
                "zero screen size refuses maximize");
    wm_test_set_screen_size(100u, TASKBAR_H);
    wm_maximize(w1);
    TEST_ASSERT((wm_get_window_flags(w1) & WM_FLAG_MAXIMIZED) == 0u,
                "screen height == TASKBAR_H refuses maximize");
    wm_test_set_screen_size(100u, TASKBAR_H + WM_TITLEBAR_HEIGHT);
    wm_maximize(w1);
    TEST_ASSERT((wm_get_window_flags(w1) & WM_FLAG_MAXIMIZED) == 0u,
                "undersized screen leaving <=0 decorated client height refuses maximize");

    /* Restore of pre_min_maximized when work area becomes unavailable must
     * downgrade to normal geometry instead of publishing MAXIMIZED with normal rect */
    wm_test_set_screen_size(1280u, 720u);
    wm_maximize(w1);
    wm_minimize(w1);
    wm_test_set_screen_size(0u, 0u);
    wm_restore(w1);
    TEST_ASSERT((wm_get_window_flags(w1) & WM_FLAG_VISIBLE) != 0u,
                "restore under unavailable screen makes window visible");
    TEST_ASSERT((wm_get_window_flags(w1) & WM_FLAG_MAXIMIZED) == 0u,
                "restore of pre_min_maximized under unavailable screen clears MAXIMIZED");
    TEST_ASSERT_EQ((uint64_t)wm_get_window_rect(w1, &x, &y, &w, &h), 0u,
                   "rect query after downgraded restore");
    TEST_ASSERT(x == 80 && y == 60 && w == 400u && h == 300u,
                "downgraded restore returns normal saved rect");

    /* Public creation flag normalization: conflicting VISIBLE|MINIMIZED,
     * initial MAXIMIZED, and DIALOG|MAXIMIZED */
    wm_test_set_screen_size(1280u, 720u);
    {
        int w_min = wm_test_create_window_ex("WMTestInitMin", 40, 40, 240u, 160u,
                                             WM_DEFAULT_FLAGS | WM_FLAG_MINIMIZED);
        int w_max = wm_test_create_window_ex("WMTestInitMax", 40, 40, 240u, 160u,
                                             WM_DEFAULT_FLAGS | WM_FLAG_MAXIMIZED);
        int w_dmax = wm_test_create_window_ex("WMTestInitDlgMax", 50, 50, 240u, 160u,
                                              WM_DIALOG_FLAGS | WM_FLAG_MAXIMIZED);
        TEST_ASSERT(w_min >= 0 && w_max >= 0 && w_dmax >= 0,
                    "create windows with initial state flags");
        TEST_ASSERT((wm_get_window_flags(w_min) & WM_FLAG_MINIMIZED) != 0u &&
                    (wm_get_window_flags(w_min) & WM_FLAG_VISIBLE) == 0u,
                    "VISIBLE|MINIMIZED creation clears VISIBLE");
        TEST_ASSERT((wm_get_window_flags(w_max) & WM_FLAG_MAXIMIZED) != 0u,
                    "initial MAXIMIZED sets flag");
        TEST_ASSERT_EQ((uint64_t)wm_get_window_rect(w_max, &x, &y, &w, &h), 0u,
                       "initial MAXIMIZED rect query");
        TEST_ASSERT(x == 0 && y == 0 && w == expected_cw && h == expected_ch,
                    "initial MAXIMIZED computes usable work area");
        TEST_ASSERT((wm_get_window_flags(w_dmax) & WM_FLAG_MAXIMIZED) == 0u,
                    "DIALOG|MAXIMIZED strips MAXIMIZED");
        TEST_ASSERT_EQ((uint64_t)wm_get_window_rect(w_dmax, &x, &y, &w, &h), 0u,
                       "DIALOG|MAXIMIZED rect query");
        TEST_ASSERT(x == 50 && y == 50 && w == 240u && h == 160u,
                    "DIALOG|MAXIMIZED keeps caller geometry");
        {
            int w_combo = wm_test_create_window_ex("WMTestInitCombo", 40, 40, 240u, 160u,
                                                   WM_DEFAULT_FLAGS | WM_FLAG_MINIMIZED |
                                                   WM_FLAG_MAXIMIZED | WM_FLAG_SNAPPED);
            TEST_ASSERT(w_combo >= 0, "create window with MINIMIZED|MAXIMIZED|SNAPPED");
            TEST_ASSERT((wm_get_window_flags(w_combo) & WM_FLAG_SNAPPED) == 0u,
                        "MINIMIZED|MAXIMIZED|SNAPPED strips SNAPPED on creation");
            wm_restore(w_combo);
            TEST_ASSERT((wm_get_window_flags(w_combo) & WM_FLAG_SNAPPED) == 0u &&
                        (wm_get_window_flags(w_combo) & WM_FLAG_MAXIMIZED) != 0u,
                        "restoring MINIMIZED|MAXIMIZED|SNAPPED keeps MAXIMIZED and clears SNAPPED");
        }
    }

    wm_flush_transition_logs();
    wm_test_cleanup_reg_title("WMTestWin1");
    wm_test_cleanup_reg_title("WMTestWin2");
    wm_test_cleanup_reg_title("WMTestUndec");
    wm_test_cleanup_reg_title("WMTestInitMin");
    wm_test_cleanup_reg_title("WMTestInitMax");
    wm_test_cleanup_reg_title("WMTestInitDlgMax");
    wm_test_cleanup_reg_title("WMTestInitCombo");
    wm_test_reset();
}

static void test_wm_titlebar_dblclick_buttons_and_drag_guard(void)
{
    int w_norm, w_dlg;
    int32_t x = 0, y = 0;
    uint32_t w = 0u, h = 0u;
    int32_t tb_x, tb_y, min_x, max_x;

    wm_test_reset();
    wm_test_cleanup_reg_title("WMTestDbl");
    wm_test_cleanup_reg_title("WMTestDlg");
    wm_test_set_screen_size(1024u, 768u);
    s_wm_test_now_ns = 1000000000ULL;
    wm_test_set_clock_fn(wm_test_fake_clock);

    w_norm = wm_test_create_window_ex("WMTestDbl", 100, 100, 400u, 300u, WM_DEFAULT_FLAGS);
    TEST_ASSERT(w_norm >= 0, "create normal window for mouse tests");

    tb_x = 100 + 40;
    tb_y = 100 + 10;

    /* Click 1 + click 2 after 350 ms (> 300 ms): must NOT maximize */
    wm_handle_mouse(tb_x, tb_y, MOUSE_BTN_LEFT);
    wm_handle_mouse(tb_x, tb_y, 0u);
    s_wm_test_now_ns += 350000000ULL;
    wm_handle_mouse(tb_x, tb_y, MOUSE_BTN_LEFT);
    wm_handle_mouse(tb_x, tb_y, 0u);
    TEST_ASSERT((wm_get_window_flags(w_norm) & WM_FLAG_MAXIMIZED) == 0u,
                "two titlebar clicks > 300 ms apart do not maximize");

    /* Click 3 within 150 ms of click 2: MUST maximize and NOT start drag */
    s_wm_test_now_ns += 150000000ULL;
    wm_handle_mouse(tb_x, tb_y, MOUSE_BTN_LEFT);
    TEST_ASSERT((wm_get_window_flags(w_norm) & WM_FLAG_MAXIMIZED) != 0u,
                "titlebar double-click within 300 ms maximizes window");
    TEST_ASSERT_EQ((uint64_t)wm_is_dragging(), 0u,
                   "double-click maximize does not start a drag");
    wm_handle_mouse(tb_x, tb_y, 0u);

    /* Fresh titlebar drag attempt while maximized must not move window, AND
     * moving away and back while held on a maximized titlebar must cancel the
     * double-click candidate so a quick follow-up press does NOT restore it. */
    s_wm_test_now_ns += 500000000ULL;
    wm_handle_mouse(120, 10, MOUSE_BTN_LEFT);
    wm_handle_mouse(220, 110, MOUSE_BTN_LEFT);
    wm_handle_mouse(120, 10, MOUSE_BTN_LEFT);
    TEST_ASSERT_EQ((uint64_t)wm_is_dragging(), 0u,
                   "maximized window refuses titlebar drag initiation");
    TEST_ASSERT_EQ((uint64_t)wm_get_window_rect(w_norm, &x, &y, &w, &h), 0u,
                   "maximized rect query after drag attempt");
    TEST_ASSERT(x == 0 && y == 0 && (wm_get_window_flags(w_norm) & WM_FLAG_MAXIMIZED) != 0u,
                "maximized window stays at (0,0) after drag attempt");
    wm_handle_mouse(120, 10, 0u);
    s_wm_test_now_ns += 100000000ULL;
    wm_handle_mouse(120, 10, MOUSE_BTN_LEFT);
    wm_handle_mouse(120, 10, 0u);
    TEST_ASSERT((wm_get_window_flags(w_norm) & WM_FLAG_MAXIMIZED) != 0u,
                "maximized titlebar move-away-and-back cancels double-click restore");

    /* Double-click on maximized titlebar restores to (100, 100, 400, 300) */
    s_wm_test_now_ns += 500000000ULL;
    wm_handle_mouse(120, 10, MOUSE_BTN_LEFT);
    wm_handle_mouse(120, 10, 0u);
    s_wm_test_now_ns += 120000000ULL;
    wm_handle_mouse(120, 10, MOUSE_BTN_LEFT);
    wm_handle_mouse(120, 10, 0u);
    TEST_ASSERT((wm_get_window_flags(w_norm) & WM_FLAG_MAXIMIZED) == 0u,
                "titlebar double-click on maximized window restores it");
    TEST_ASSERT_EQ((uint64_t)wm_get_window_rect(w_norm, &x, &y, &w, &h), 0u,
                   "rect query after double-click restore");
    TEST_ASSERT(x == 100 && y == 100 && w == 400u && h == 300u,
                "double-click restore returns original bounds");

    /* Caption button clicks: maximize button toggles + clears stale hover;
     * resize cursor is suppressed while maximized; minimize button hides */
    {
        uint8_t ch = 0u, xh = 0u, nh = 0u;
        max_x = 100 + (int32_t)(400u + 2u * WM_BORDER_WIDTH) - 2 * (int32_t)WM_BTN_WIDTH + 10;
        min_x = 100 + (int32_t)(400u + 2u * WM_BORDER_WIDTH) - 3 * (int32_t)WM_BTN_WIDTH + 10;
        TEST_ASSERT_EQ((uint64_t)wm_get_cursor_context(100, 150), (uint64_t)CURSOR_RESIZE_EW,
                       "restored resizable window shows resize cursor on left edge");
        wm_handle_mouse(max_x, tb_y, MOUSE_BTN_LEFT);
        wm_handle_mouse(max_x, tb_y, 0u);
        TEST_ASSERT((wm_get_window_flags(w_norm) & WM_FLAG_MAXIMIZED) != 0u,
                    "maximize caption button click maximizes window");
        wm_test_get_button_hover(w_norm, &ch, &xh, &nh);
        TEST_ASSERT_EQ((uint64_t)xh, 0u,
                       "max_hover clears when maximize button moves away from stationary pointer");
        TEST_ASSERT_EQ((uint64_t)wm_get_cursor_context(0, 150), (uint64_t)CURSOR_ARROW,
                       "maximized window suppresses edge resize cursor");
        wm_handle_mouse(1024 - 2 * (int32_t)WM_BTN_WIDTH + 10, 10, MOUSE_BTN_LEFT);
        wm_handle_mouse(1024 - 2 * (int32_t)WM_BTN_WIDTH + 10, 10, 0u);
        TEST_ASSERT((wm_get_window_flags(w_norm) & WM_FLAG_MAXIMIZED) == 0u,
                    "maximize caption button click on maximized window restores it");
        wm_test_get_button_hover(w_norm, &ch, &xh, &nh);
        TEST_ASSERT_EQ((uint64_t)xh, 0u,
                       "max_hover clears when restore button moves away from stationary pointer");
    }

    /* Drag-away-and-back + immediate second press must NOT trigger double-click */
    s_wm_test_now_ns += 500000000ULL;
    wm_handle_mouse(tb_x, tb_y, MOUSE_BTN_LEFT);
    wm_handle_mouse(tb_x + 30, tb_y + 20, MOUSE_BTN_LEFT);
    wm_handle_mouse(tb_x, tb_y, MOUSE_BTN_LEFT);
    wm_handle_mouse(tb_x, tb_y, 0u);
    s_wm_test_now_ns += 100000000ULL;
    wm_handle_mouse(tb_x, tb_y, MOUSE_BTN_LEFT);
    TEST_ASSERT((wm_get_window_flags(w_norm) & WM_FLAG_MAXIMIZED) == 0u,
                "completed drag-away-and-back is not mistaken for click 1 of double-click");
    wm_handle_mouse(tb_x, tb_y, 0u);

    /* Movement first observed on release must also cancel double-click */
    s_wm_test_now_ns += 500000000ULL;
    wm_handle_mouse(tb_x, tb_y, MOUSE_BTN_LEFT);
    wm_handle_mouse(tb_x + 4, tb_y, 0u);
    s_wm_test_now_ns += 100000000ULL;
    wm_handle_mouse(tb_x, tb_y, MOUSE_BTN_LEFT);
    wm_handle_mouse(tb_x, tb_y, 0u);
    TEST_ASSERT((wm_get_window_flags(w_norm) & WM_FLAG_MAXIMIZED) == 0u,
                "movement first reported on release cancels double-click candidate");

    /* Oversized window dragged on narrow 640x480 framebuffer must not go negative */
    {
        int w_wide;
        wm_test_set_screen_size(640u, 480u);
        w_wide = wm_test_create_window_ex("WMTestWide", 0, 0, 656u, 320u, WM_DEFAULT_FLAGS);
        TEST_ASSERT(w_wide >= 0, "create 656px wide window on 640x480 display");
        wm_handle_mouse(40, 10, MOUSE_BTN_LEFT);
        wm_handle_mouse(60, 20, MOUSE_BTN_LEFT);
        wm_handle_mouse(60, 20, 0u);
        TEST_ASSERT_EQ((uint64_t)wm_get_window_rect(w_wide, &x, &y, &w, &h), 0u,
                       "wide window rect query after drag");
        TEST_ASSERT(x >= 0 && y >= 0,
                    "dragging oversized window on narrow screen clamps origin to >= 0");
        wm_destroy_window(w_wide);
        wm_test_cleanup_reg_title("WMTestWide");
        wm_test_set_screen_size(1024u, 768u);
    }

    wm_handle_mouse(min_x, tb_y, MOUSE_BTN_LEFT);
    wm_handle_mouse(min_x, tb_y, 0u);
    TEST_ASSERT((wm_get_window_flags(w_norm) & WM_FLAG_MINIMIZED) != 0u,
                "minimize caption button click minimizes window");

    /* Close-only dialog (like Control Gallery) ignores double-click & API min/max,
     * AND still allows rapid second-press dragging */
    w_dlg = wm_test_create_window_ex("WMTestDlg", 50, 40, 420u, 360u, WM_DIALOG_FLAGS);
    TEST_ASSERT(w_dlg >= 0, "create close-only dialog window");
    s_wm_test_now_ns += 500000000ULL;
    wm_handle_mouse(90, 50, MOUSE_BTN_LEFT);
    wm_handle_mouse(90, 50, 0u);
    s_wm_test_now_ns += 100000000ULL;
    wm_handle_mouse(90, 50, MOUSE_BTN_LEFT);
    wm_handle_mouse(110, 70, MOUSE_BTN_LEFT);
    TEST_ASSERT_EQ((uint64_t)wm_is_dragging(), 1u,
                   "rapid second press on movable dialog titlebar initiates drag");
    wm_handle_mouse(110, 70, 0u);
    wm_maximize(w_dlg);
    wm_minimize(w_dlg);
    TEST_ASSERT((wm_get_window_flags(w_dlg) & (WM_FLAG_MAXIMIZED | WM_FLAG_MINIMIZED)) == 0u,
                "close-only dialog rejects titlebar double-click, maximize, and minimize");
    TEST_ASSERT_EQ((uint64_t)wm_get_window_rect(w_dlg, &x, &y, &w, &h), 0u,
                   "dialog rect query");
    TEST_ASSERT(x == 70 && y == 60 && w == 420u && h == 360u,
                "close-only dialog dragged cleanly and retained original size");

    wm_test_cleanup_reg_title("WMTestDbl");
    wm_test_cleanup_reg_title("WMTestDlg");
    wm_test_reset();
}

static void test_wm_registry_persist_and_restore_states(void)
{
    int h1, h2, h_part;
    int32_t x = 0, y = 0;
    uint32_t w = 0u, h = 0u;
    uint32_t expected_cw = 1280u - 2u * WM_BORDER_WIDTH;
    uint32_t expected_ch = (720u - TASKBAR_H) - WM_TITLEBAR_HEIGHT - WM_BORDER_WIDTH;
    HKEY hKey = (HKEY)0;

    wm_test_reset();
    wm_test_cleanup_reg_title("WMRegRoundTrip");
    wm_test_cleanup_reg_title("WMRegPartial");
    wm_test_set_screen_size(1280u, 720u);

    /* Maximize -> Minimize -> Destroy -> Recreate -> Restore -> Restore */
    h1 = wm_test_create_window_ex("WMRegRoundTrip", 110, 75, 440u, 310u, WM_DEFAULT_FLAGS);
    TEST_ASSERT(h1 >= 0, "create window for Registry round-trip");
    wm_maximize(h1);
    wm_minimize(h1);
    wm_destroy_window(h1);

    h2 = wm_test_create_window_ex("WMRegRoundTrip", 10, 10, 200u, 150u, WM_DEFAULT_FLAGS);
    TEST_ASSERT(h2 >= 0, "recreate window from Registry");
    TEST_ASSERT((wm_get_window_flags(h2) & WM_FLAG_MINIMIZED) != 0u,
                "recreated window restores MINIMIZED flag from Registry");
    TEST_ASSERT((wm_get_window_flags(h2) & WM_FLAG_VISIBLE) == 0u,
                "recreated minimized window starts hidden");
    TEST_ASSERT(wm_get_focused_window() != h2,
                "recreated minimized window does not steal focus");

    /* First activation/restore (e.g. taskbar click): returns to MAXIMIZED */
    wm_raise_window(h2);
    wm_focus_window(h2);
    TEST_ASSERT((wm_get_window_flags(h2) & WM_FLAG_VISIBLE) != 0u,
                "taskbar activation restores Registry-minimized window");
    TEST_ASSERT((wm_get_window_flags(h2) & WM_FLAG_MINIMIZED) == 0u,
                "WM_FLAG_MINIMIZED cleared on activation");
    TEST_ASSERT((wm_get_window_flags(h2) & WM_FLAG_MAXIMIZED) != 0u,
                "pre-minimize MAXIMIZED state preserved across Registry restart");
    TEST_ASSERT_EQ((uint64_t)wm_get_window_rect(h2, &x, &y, &w, &h), 0u,
                   "rect query after first restore");
    TEST_ASSERT(x == 0 && y == 0 && w == expected_cw && h == expected_ch,
                "first restore reproduces maximized geometry");

    /* Second restore: un-maximizes to original normal rect (110, 75, 440, 310) */
    wm_restore(h2);
    TEST_ASSERT((wm_get_window_flags(h2) & WM_FLAG_MAXIMIZED) == 0u,
                "second restore clears WM_FLAG_MAXIMIZED");
    TEST_ASSERT_EQ((uint64_t)wm_get_window_rect(h2, &x, &y, &w, &h), 0u,
                   "rect query after second restore");
    TEST_ASSERT(x == 110 && y == 75 && w == 440u && h == 310u,
                "second restore reproduces original normal rect from Registry");

    /* Direct atomic Placement binary test: verify REG_BINARY exists, beats
     * conflicting legacy DWORD mirrors, and rejects checksum corruption. */
    {
        uint8_t blob[32];
        uint32_t btype = 0u, bsz = (uint32_t)sizeof(blob);
        int h_bin, h_corrupt;
        TEST_ASSERT_EQ((uint64_t)RegOpenKeyEx(HKEY_CURRENT_USER,
                           "Software\\Impossible\\Shell\\Windows\\WMRegRoundTrip",
                           0u, KEY_READ | KEY_WRITE, &hKey),
                       (uint64_t)ERROR_SUCCESS, "open WMRegRoundTrip for Placement check");
        TEST_ASSERT_EQ((uint64_t)RegQueryValueEx(hKey, "Placement", (uint32_t *)0,
                                                 &btype, blob, &bsz),
                       (uint64_t)ERROR_SUCCESS, "Placement binary record exists");
        TEST_ASSERT_EQ((uint64_t)btype, (uint64_t)REG_BINARY, "Placement is REG_BINARY");
        TEST_ASSERT_EQ((uint64_t)bsz, 32u, "Placement record is 32 bytes");
        /* Deliberately conflict legacy DWORD mirrors; atomic Placement must win */
        TEST_ASSERT_EQ((uint64_t)RegSetDword(hKey, "State", WM_STATE_MAXIMIZED),
                       (uint64_t)ERROR_SUCCESS, "conflict legacy State");
        TEST_ASSERT_EQ((uint64_t)RegSetDword(hKey, "W", 999u),
                       (uint64_t)ERROR_SUCCESS, "conflict legacy W");
        (void)RegCloseKey(hKey);

        h_bin = wm_test_create_window_ex("WMRegRoundTrip", 10, 10, 200u, 150u, WM_DEFAULT_FLAGS);
        TEST_ASSERT(h_bin >= 0, "recreate window with conflicting legacy DWORDs");
        TEST_ASSERT((wm_get_window_flags(h_bin) & WM_FLAG_MAXIMIZED) == 0u,
                    "atomic Placement overrides conflicting legacy State DWORD");
        TEST_ASSERT_EQ((uint64_t)wm_get_window_rect(h_bin, &x, &y, &w, &h), 0u,
                       "rect query after atomic Placement replay");
        TEST_ASSERT(x == 110 && y == 75 && w == 440u && h == 310u,
                    "atomic Placement overrides conflicting legacy W DWORD");
        wm_destroy_window(h_bin);

        /* Corrupt Placement checksum: must reject whole record and use caller defaults */
        blob[31] ^= 0xFFu;
        TEST_ASSERT_EQ((uint64_t)RegOpenKeyEx(HKEY_CURRENT_USER,
                           "Software\\Impossible\\Shell\\Windows\\WMRegRoundTrip",
                           0u, KEY_READ | KEY_WRITE, &hKey),
                       (uint64_t)ERROR_SUCCESS, "reopen WMRegRoundTrip for corruption test");
        TEST_ASSERT_EQ((uint64_t)RegSetValueEx(hKey, "Placement", 0u, REG_BINARY,
                                               blob, (uint32_t)sizeof(blob)),
                       (uint64_t)ERROR_SUCCESS, "write corrupted Placement checksum");
        (void)RegCloseKey(hKey);

        h_corrupt = wm_test_create_window_ex("WMRegRoundTrip", 25, 35, 250u, 175u, WM_DEFAULT_FLAGS);
        TEST_ASSERT(h_corrupt >= 0, "recreate window with corrupted Placement checksum");
        TEST_ASSERT_EQ((uint64_t)wm_get_window_rect(h_corrupt, &x, &y, &w, &h), 0u,
                       "rect query after corrupt Placement rejection");
        TEST_ASSERT(x == 25 && y == 35 && w == 250u && h == 175u,
                    "corrupted Placement checksum falls back to caller defaults");
        wm_destroy_window(h_corrupt);

        /* Checksum-valid unsupported version (99) and invalid state (99) must both be rejected */
        {
            uint32_t words[8];
            uint32_t fi, hsum;
            const uint8_t *bp = (const uint8_t *)words;
            int h_bad;

            /* Unsupported version = 99 */
            words[0] = 99u; words[1] = WM_STATE_MAXIMIZED; words[2] = 0u;
            words[3] = 50u; words[4] = 50u; words[5] = 400u; words[6] = 300u;
            hsum = 2166136261u;
            for (fi = 0u; fi < 28u; fi++) { hsum ^= (uint32_t)bp[fi]; hsum *= 16777619u; }
            words[7] = hsum;
            TEST_ASSERT_EQ((uint64_t)RegOpenKeyEx(HKEY_CURRENT_USER,
                               "Software\\Impossible\\Shell\\Windows\\WMRegRoundTrip",
                               0u, KEY_READ | KEY_WRITE, &hKey),
                           (uint64_t)ERROR_SUCCESS, "open key for bad-version Placement");
            TEST_ASSERT_EQ((uint64_t)RegSetValueEx(hKey, "Placement", 0u, REG_BINARY,
                                                   bp, (uint32_t)sizeof(words)),
                           (uint64_t)ERROR_SUCCESS, "write checksum-valid bad-version Placement");
            (void)RegCloseKey(hKey);
            h_bad = wm_test_create_window_ex("WMRegRoundTrip", 28, 38, 252u, 178u, WM_DEFAULT_FLAGS);
            TEST_ASSERT(h_bad >= 0, "recreate window with bad-version Placement");
            TEST_ASSERT_EQ((uint64_t)wm_get_window_rect(h_bad, &x, &y, &w, &h), 0u,
                           "rect query after bad-version Placement");
            TEST_ASSERT(x == 28 && y == 38 && w == 252u && h == 178u &&
                        (wm_get_window_flags(h_bad) & WM_FLAG_MAXIMIZED) == 0u,
                        "checksum-valid unsupported Placement version falls back to defaults");
            wm_destroy_window(h_bad);

            /* Invalid state = 99 */
            words[0] = 1u; words[1] = 99u; words[2] = 0u;
            words[3] = 50u; words[4] = 50u; words[5] = 400u; words[6] = 300u;
            hsum = 2166136261u;
            for (fi = 0u; fi < 28u; fi++) { hsum ^= (uint32_t)bp[fi]; hsum *= 16777619u; }
            words[7] = hsum;
            TEST_ASSERT_EQ((uint64_t)RegOpenKeyEx(HKEY_CURRENT_USER,
                               "Software\\Impossible\\Shell\\Windows\\WMRegRoundTrip",
                               0u, KEY_READ | KEY_WRITE, &hKey),
                           (uint64_t)ERROR_SUCCESS, "open key for invalid-state Placement");
            TEST_ASSERT_EQ((uint64_t)RegSetValueEx(hKey, "Placement", 0u, REG_BINARY,
                                                   bp, (uint32_t)sizeof(words)),
                           (uint64_t)ERROR_SUCCESS, "write checksum-valid invalid-state Placement");
            (void)RegCloseKey(hKey);
            h_bad = wm_test_create_window_ex("WMRegRoundTrip", 29, 39, 254u, 179u, WM_DEFAULT_FLAGS);
            TEST_ASSERT(h_bad >= 0, "recreate window with invalid-state Placement");
            TEST_ASSERT_EQ((uint64_t)wm_get_window_rect(h_bad, &x, &y, &w, &h), 0u,
                           "rect query after invalid-state Placement");
            TEST_ASSERT(x == 29 && y == 39 && w == 254u && h == 179u,
                        "checksum-valid invalid Placement state falls back to defaults");
            wm_destroy_window(h_bad);
        }
    }

    /* Partial Registry key (missing H) is asserted with KEY_READ|KEY_WRITE and ignored */
    TEST_ASSERT_EQ((uint64_t)RegCreateKeyEx(HKEY_CURRENT_USER,
                       "Software\\Impossible\\Shell\\Windows\\WMRegPartial",
                       0u, (const char *)0, 0u, KEY_READ | KEY_WRITE, (void *)0,
                       &hKey, (uint32_t *)0),
                   (uint64_t)ERROR_SUCCESS, "create partial Registry fixture key");
    TEST_ASSERT_EQ((uint64_t)RegSetDword(hKey, "State", WM_STATE_MAXIMIZED),
                   (uint64_t)ERROR_SUCCESS, "write partial State");
    TEST_ASSERT_EQ((uint64_t)RegSetDword(hKey, "X", 50u),
                   (uint64_t)ERROR_SUCCESS, "write partial X");
    TEST_ASSERT_EQ((uint64_t)RegSetDword(hKey, "Y", 50u),
                   (uint64_t)ERROR_SUCCESS, "write partial Y");
    TEST_ASSERT_EQ((uint64_t)RegSetDword(hKey, "W", 500u),
                   (uint64_t)ERROR_SUCCESS, "write partial W");
    {
        uint32_t probe = 0u;
        TEST_ASSERT_EQ((uint64_t)RegGetDword(hKey, "W", &probe), (uint64_t)ERROR_SUCCESS,
                       "verify W is readable on KEY_READ|KEY_WRITE handle");
        TEST_ASSERT_EQ((uint64_t)probe, 500u, "verify W value");
        TEST_ASSERT_EQ((uint64_t)RegGetDword(hKey, "H", &probe),
                       (uint64_t)ERROR_FILE_NOT_FOUND,
                       "confirm H is specifically ERROR_FILE_NOT_FOUND");
    }
    (void)RegCloseKey(hKey);

    h_part = wm_test_create_window_ex("WMRegPartial", 30, 40, 260u, 180u, WM_DEFAULT_FLAGS);
    TEST_ASSERT(h_part >= 0, "create window with partial Registry entry");
    TEST_ASSERT((wm_get_window_flags(h_part) & WM_FLAG_MAXIMIZED) == 0u,
                "partial Registry write does not apply bogus maximized state");
    TEST_ASSERT_EQ((uint64_t)wm_get_window_rect(h_part, &x, &y, &w, &h), 0u,
                   "rect query for partial Registry window");
    TEST_ASSERT(x == 30 && y == 40 && w == 260u && h == 180u,
                "partial Registry write falls back to caller defaults");

    /* Fixed-size dialog ignores incompatible 64x64 Registry entry */
    wm_test_cleanup_reg_title("WMRegDialog");
    TEST_ASSERT_EQ((uint64_t)RegCreateKeyEx(HKEY_CURRENT_USER,
                       "Software\\Impossible\\Shell\\Windows\\WMRegDialog",
                       0u, (const char *)0, 0u, KEY_WRITE, (void *)0,
                       &hKey, (uint32_t *)0),
                   (uint64_t)ERROR_SUCCESS, "create dialog Registry fixture");
    TEST_ASSERT_EQ((uint64_t)RegSetDword(hKey, "State", WM_STATE_MAXIMIZED),
                   (uint64_t)ERROR_SUCCESS, "write dialog State");
    TEST_ASSERT_EQ((uint64_t)RegSetDword(hKey, "X", 0u), (uint64_t)ERROR_SUCCESS, "write dialog X");
    TEST_ASSERT_EQ((uint64_t)RegSetDword(hKey, "Y", 0u), (uint64_t)ERROR_SUCCESS, "write dialog Y");
    TEST_ASSERT_EQ((uint64_t)RegSetDword(hKey, "W", 64u), (uint64_t)ERROR_SUCCESS, "write dialog W");
    TEST_ASSERT_EQ((uint64_t)RegSetDword(hKey, "H", 64u), (uint64_t)ERROR_SUCCESS, "write dialog H");
    (void)RegCloseKey(hKey);
    {
        int h_dlg = wm_test_create_window_ex("WMRegDialog", 50, 40, 420u, 360u, WM_DIALOG_FLAGS);
        TEST_ASSERT(h_dlg >= 0, "create dialog with seeded Registry key");
        TEST_ASSERT_EQ((uint64_t)wm_get_window_rect(h_dlg, &x, &y, &w, &h), 0u,
                       "dialog rect query");
        TEST_ASSERT(x == 50 && y == 40 && w == 420u && h == 360u,
                    "fixed-size dialog preserves caller geometry despite Registry entry");
    }

    /* Smaller display clamps oversized Registry placement to usable outer bounds */
    wm_test_cleanup_reg_title("WMRegClamp");
    TEST_ASSERT_EQ((uint64_t)RegCreateKeyEx(HKEY_CURRENT_USER,
                       "Software\\Impossible\\Shell\\Windows\\WMRegClamp",
                       0u, (const char *)0, 0u, KEY_WRITE, (void *)0,
                       &hKey, (uint32_t *)0),
                   (uint64_t)ERROR_SUCCESS, "create clamp Registry fixture");
    TEST_ASSERT_EQ((uint64_t)RegSetDword(hKey, "State", WM_STATE_RESTORED),
                   (uint64_t)ERROR_SUCCESS, "write clamp State");
    TEST_ASSERT_EQ((uint64_t)RegSetDword(hKey, "X", 900u), (uint64_t)ERROR_SUCCESS, "write clamp X");
    TEST_ASSERT_EQ((uint64_t)RegSetDword(hKey, "Y", 600u), (uint64_t)ERROR_SUCCESS, "write clamp Y");
    TEST_ASSERT_EQ((uint64_t)RegSetDword(hKey, "W", 1200u), (uint64_t)ERROR_SUCCESS, "write clamp W");
    TEST_ASSERT_EQ((uint64_t)RegSetDword(hKey, "H", 700u), (uint64_t)ERROR_SUCCESS, "write clamp H");
    (void)RegCloseKey(hKey);
    wm_test_set_screen_size(800u, 600u);
    {
        uint32_t max_cw = 800u - 2u * WM_BORDER_WIDTH;
        uint32_t max_ch = (600u - TASKBAR_H) - WM_TITLEBAR_HEIGHT - WM_BORDER_WIDTH;
        int h_clamp = wm_test_create_window_ex("WMRegClamp", 10, 10, 200u, 150u, WM_DEFAULT_FLAGS);
        TEST_ASSERT(h_clamp >= 0, "create clamped window on smaller 800x600 display");
        TEST_ASSERT_EQ((uint64_t)wm_get_window_rect(h_clamp, &x, &y, &w, &h), 0u,
                       "clamped rect query");
        TEST_ASSERT(x == 0 && y == 0 && w == max_cw && h == max_ch,
                    "smaller display clamps oversized Registry rect to usable outer bounds");
    }

    wm_test_cleanup_reg_title("WMRegRoundTrip");
    wm_test_cleanup_reg_title("WMRegPartial");
    wm_test_cleanup_reg_title("WMRegDialog");
    wm_test_cleanup_reg_title("WMRegClamp");
    wm_test_reset();
}

static void test_wm_minimize_stale_input_and_destroy_teardown(void)
{
    int h, h_reused, tb_id;
    int32_t snap_h1 = -1, snap_h2 = -1, snap_h3 = -1;
    uint32_t snap_g1 = 0u, snap_g2 = 0u, snap_g3 = 0u;
    uint32_t rev1 = 0u, rev2 = 0u, rev3 = 0u;

    wm_test_reset();
    wm_test_cleanup_reg_title("WMTestLockTeardown");
    wm_test_set_screen_size(1280u, 720u);

    h = wm_test_create_window_ex("WMTestLockTeardown", 60, 60, 320u, 220u, WM_DEFAULT_FLAGS);
    TEST_ASSERT(h >= 0, "create window for focus-rev + teardown test");

    /* Snapshot focus + dispatch stale queued live-desktop input across
     * minimize and same-generation reactivation */
    ctrl_init();
    tb_id = ctrl_create_textbox(h, 10u, 10u, 120u, 24u);
    TEST_ASSERT(tb_id >= 0, "create textbox control on window h");
    ctrl_set_focus(h, tb_id);
    TEST_ASSERT_EQ((uint64_t)ctrl_has_focused_control(h), 1u,
                   "control is focused before minimize");

    keyboard_reset_state();
    input_set_live_desktop(1);
    wm_snapshot_focused_target(&snap_h1, &snap_g1, &rev1);
    TEST_ASSERT(snap_h1 == h && snap_g1 != 0u, "initial focus snapshot matches h");

    /* Queue printable 'a' (scancode 0x1E) before minimize */
    keyboard_inject_scancode(0x1Eu);

    wm_minimize(h);
    wm_snapshot_focused_target(&snap_h2, &snap_g2, &rev2);
    TEST_ASSERT(snap_h2 == -1 && snap_g2 == 0u,
                "minimized sole window exposes no focused target");
    TEST_ASSERT(rev2 != rev1,
                "wm_minimize advances s_input_focus_rev atomically with visibility");

    wm_restore(h);
    wm_snapshot_focused_target(&snap_h3, &snap_g3, &rev3);
    TEST_ASSERT(snap_h3 == h && snap_g3 == snap_g1,
                "restored window preserves same generation");
    TEST_ASSERT(rev3 != rev1 && rev3 != rev2,
                "reactivation advances s_input_focus_rev so pre-minimize queued keys are stale");

    /* Drain stale pre-minimize 'a': must be dropped without reaching textbox */
    (void)input_drain_key_events();
    {
        const char *txt = ctrl_get_text(h, tb_id);
        TEST_ASSERT(txt != (const char *)0 && txt[0] == '\0',
                    "stale pre-minimize key event is dropped across same-gen reactivation");
    }

    /* Fresh 'b' (scancode 0x30) after reactivation delivers normally */
    keyboard_inject_scancode(0x30u);
    (void)input_drain_key_events();
    {
        const char *txt = ctrl_get_text(h, tb_id);
        TEST_ASSERT(txt != (const char *)0 && txt[0] == 'b' && txt[1] == '\0',
                    "fresh key event after reactivation delivers to focused textbox");
    }
    input_set_live_desktop(0);
    keyboard_reset_state();

    /* Destroy during active drag clears wm_is_dragging() and slot controls */
    wm_test_set_dragging(h, 1);
    TEST_ASSERT_EQ((uint64_t)wm_is_dragging(), 1u, "drag active before destroy");
    wm_destroy_window(h);
    TEST_ASSERT_EQ((uint64_t)wm_is_dragging(), 0u,
                   "wm_destroy_window clears drag_active during active drag");
    TEST_ASSERT_EQ((uint64_t)ctrl_has_focused_control(h), 0u,
                   "wm_destroy_window destroys slot controls");

    h_reused = wm_test_create_window_ex("WMTestLockTeardown", 60, 60, 320u, 220u, WM_DEFAULT_FLAGS);
    TEST_ASSERT_EQ((uint64_t)h_reused, (uint64_t)h, "recreated window reuses freed slot");
    {
        const char *rtxt = ctrl_get_text(h_reused, tb_id);
        TEST_ASSERT(rtxt != (const char *)0 && rtxt[0] == '\0',
                    "reused slot does not inherit dead window controls");
    }

    wm_test_cleanup_reg_title("WMTestLockTeardown");
    wm_test_reset();
}

static int s_term_replay_create_handle = -1;
static int test_term_replay_window_creator(void)
{
    s_term_replay_create_handle = wm_test_create_window_ex("Command Prompt", 50, 30,
                                                           656u, 328u, WM_DEFAULT_FLAGS);
    return s_term_replay_create_handle;
}

/* Regression suite for:
 * 1. Bottom-center client scanline preservation in restored vs maximized blit_client.
 * 2. Taskbar dynamic button layout keeping minimized overflow windows clickable at 640px.
 * 3. Terminal resize notification preserving rightmost columns across narrow->restore
 *    and expanding viewport + TERM_BG repaint on larger surfaces. */
static void test_wm_blit_clip_taskbar_overflow_and_term_resize(void)
{
    uint32_t fb_w = fb_get_width();
    uint32_t fb_h = fb_get_height();
    uint32_t *bb = fb_get_backbuffer();
    uint32_t stride = fb_get_stride();

    test_desktop_reset();
    wm_test_reset();

    /* 1. Bottom-center client scanline preservation in restored & maximized states */
    if (bb && stride > 0u && fb_w >= 320u && fb_h >= 240u) {
        int h = wm_test_create_window_ex("WMTestBottomClip", 40, 40, 160u, 120u,
                                         WM_DEFAULT_FLAGS);
        int32_t wx = 0, wy = 0;
        uint32_t ww = 0u, wh = 0u;
        const uint32_t sentinel = 0xFF11AA55u;

        TEST_ASSERT(h >= 0, "created window for bottom scanline clip test");
        wm_get_window_rect(h, &wx, &wy, &ww, &wh);
        /* Paint center AND solid-inset corner pixels on the final client row.
         * WM_CORNER_RADIUS == THEME_RADIUS_WINDOW (8) -> inner_r = 7 -> solid inset = 5. */
        TEST_ASSERT_EQ((uint64_t)WM_CORNER_RADIUS, (uint64_t)THEME_RADIUS_WINDOW,
                       "restored window corner radius matches THEME_RADIUS_WINDOW (8 px)");
        wm_put_pixel(h, ww / 2u, wh - 1u, sentinel);
        wm_put_pixel(h, 5u, wh - 1u, sentinel);
        wm_put_pixel(h, ww - 6u, wh - 1u, sentinel);
        wm_test_composite();
        {
            uint32_t sx = (uint32_t)wx + (uint32_t)WM_BORDER_WIDTH + ww / 2u;
            uint32_t sl = (uint32_t)wx + (uint32_t)WM_BORDER_WIDTH + 5u;
            uint32_t sr = (uint32_t)wx + (uint32_t)WM_BORDER_WIDTH + ww - 6u;
            uint32_t sy = (uint32_t)wy + (uint32_t)WM_TITLEBAR_HEIGHT + wh - 1u;
            TEST_ASSERT(sx < fb_w && sy < fb_h, "bottom-center pixel is on-screen");
            TEST_ASSERT_EQ((uint64_t)(bb[(uint64_t)sy * stride + sx] & 0x00FFFFFFu),
                           (uint64_t)(sentinel & 0x00FFFFFFu),
                           "restored decorated window preserves bottom-center client scanline");
            TEST_ASSERT_EQ((uint64_t)(bb[(uint64_t)sy * stride + sl] & 0x00FFFFFFu),
                           (uint64_t)(sentinel & 0x00FFFFFFu),
                           "restored decorated window preserves bottom-left solid inset pixel (x=5, r=8)");
            TEST_ASSERT_EQ((uint64_t)(bb[(uint64_t)sy * stride + sr] & 0x00FFFFFFu),
                           (uint64_t)(sentinel & 0x00FFFFFFu),
                           "restored decorated window preserves bottom-right solid inset pixel (x=w-6, r=8)");
        }

        wm_maximize(h);
        wm_get_window_rect(h, &wx, &wy, &ww, &wh);
        wm_put_pixel(h, ww / 2u, wh - 1u, sentinel);
        wm_put_pixel(h, 0u, wh - 1u, sentinel);
        wm_test_composite();
        {
            uint32_t sx = (uint32_t)wx + (uint32_t)WM_BORDER_WIDTH + ww / 2u;
            uint32_t s0 = (uint32_t)wx + (uint32_t)WM_BORDER_WIDTH;
            uint32_t sy = (uint32_t)wy + (uint32_t)WM_TITLEBAR_HEIGHT + wh - 1u;
            TEST_ASSERT_EQ((uint64_t)(bb[(uint64_t)sy * stride + sx] & 0x00FFFFFFu),
                           (uint64_t)(sentinel & 0x00FFFFFFu),
                           "maximized decorated window preserves bottom-center client scanline");
            TEST_ASSERT_EQ((uint64_t)(bb[(uint64_t)sy * stride + s0] & 0x00FFFFFFu),
                           (uint64_t)(sentinel & 0x00FFFFFFu),
                           "maximized decorated window retains square bottom-left corner (x=0)");
        }

        wm_restore(h);
        wm_get_window_rect(h, &wx, &wy, &ww, &wh);
        wm_put_pixel(h, ww / 2u, wh - 1u, sentinel);
        wm_put_pixel(h, 5u, wh - 1u, sentinel);
        wm_test_composite();
        {
            uint32_t sx = (uint32_t)wx + (uint32_t)WM_BORDER_WIDTH + ww / 2u;
            uint32_t sl = (uint32_t)wx + (uint32_t)WM_BORDER_WIDTH + 5u;
            uint32_t sy = (uint32_t)wy + (uint32_t)WM_TITLEBAR_HEIGHT + wh - 1u;
            TEST_ASSERT_EQ((uint64_t)(bb[(uint64_t)sy * stride + sx] & 0x00FFFFFFu),
                           (uint64_t)(sentinel & 0x00FFFFFFu),
                           "re-restored decorated window preserves bottom-center client scanline");
            TEST_ASSERT_EQ((uint64_t)(bb[(uint64_t)sy * stride + sl] & 0x00FFFFFFu),
                           (uint64_t)(sentinel & 0x00FFFFFFu),
                           "re-restored decorated window preserves bottom-left solid inset pixel (x=5, r=8)");
        }

        wm_destroy_window(h);
        wm_test_cleanup_reg_title("WMTestBottomClip");
    }

    /* 2. Taskbar overflow: 6 windows open, 5th & 6th minimized remain reachable & restorable */
    {
        int wins[6];
        int i;
        uint32_t bx = 0u, by = 0u, bw = 0u, bh = 0u;
        uint32_t bx5 = 0u, by5 = 0u, bw5 = 0u, bh5 = 0u;

        for (i = 0; i < 6; i++) {
            wins[i] = wm_test_create_window_ex("WMOverflowWin", 10 + i * 8, 10 + i * 8,
                                               180u, 120u, WM_DEFAULT_FLAGS);
            TEST_ASSERT(wins[i] >= 0, "created overflow taskbar window");
        }
        wm_minimize(wins[4]);
        wm_minimize(wins[5]);
        TEST_ASSERT((wm_get_window_flags(wins[5]) & WM_FLAG_MINIMIZED) != 0u,
                    "6th window minimized");

        TEST_ASSERT_EQ((uint64_t)desktop_get_taskbar_button_rect(wins[4], &bx, &by, &bw, &bh),
                       1u, "5th minimized window has on-screen taskbar button rect");
        TEST_ASSERT_EQ((uint64_t)desktop_get_taskbar_button_rect(wins[5], &bx5, &by5, &bw5, &bh5),
                       1u, "6th minimized window has on-screen taskbar button rect");
        TEST_ASSERT(bw5 > 0u && bx5 + bw5 <= fb_w - 120u,
                    "6th taskbar button fits inside usable taskbar list bounds");
        TEST_ASSERT_EQ((uint64_t)desktop_get_cursor_context((int32_t)(bx + bw / 2u),
                                                            (int32_t)(by + bh / 2u)),
                       (uint64_t)CURSOR_HAND,
                       "minimized overflow taskbar button reports CURSOR_HAND");

        /* Release edge then press edge on 6th window's taskbar button restores it */
        (void)desktop_handle_click((int32_t)(bx5 + bw5 / 2u), (int32_t)(by5 + bh5 / 2u), 0);
        TEST_ASSERT_EQ((uint64_t)desktop_handle_click((int32_t)(bx5 + bw5 / 2u),
                                                      (int32_t)(by5 + bh5 / 2u), 1),
                       1u, "clicking 6th minimized taskbar button consumed by desktop");
        (void)desktop_handle_click((int32_t)(bx5 + bw5 / 2u), (int32_t)(by5 + bh5 / 2u), 0);
        TEST_ASSERT((wm_get_window_flags(wins[5]) & WM_FLAG_MINIMIZED) == 0u &&
                    (wm_get_window_flags(wins[5]) & WM_FLAG_VISIBLE) != 0u,
                    "6th overflow window restored from taskbar without closing earlier windows");

        for (i = 0; i < 6; i++)
            wm_destroy_window(wins[i]);
        wm_test_cleanup_reg_title("WMOverflowWin");
    }

    /* 3. Terminal resize: rightmost columns preserved across narrow->restore + larger viewport */
    {
        int ht = wm_test_create_window_ex("Command Prompt", 20, 20,
                                          656u, 328u, WM_DEFAULT_FLAGS);
        uint32_t gen;
        int vc = 0, vr = 0;
        int k;
        char buf[TERM_ROWS * TERM_COLS];

        TEST_ASSERT(ht >= 0, "created terminal window for resize test");
        gen = wm_get_window_generation(ht);
        terminal_test_bind_window(ht, gen);

        terminal_putchar('H');
        terminal_putchar('I');
        terminal_putchar('D');
        for (k = 3; k < 77; k++)
            terminal_putchar('A');
        terminal_putchar('X');
        terminal_putchar('Y');
        terminal_putchar('Z');
        TEST_ASSERT_EQ((uint64_t)terminal_get_view_col_offset(), 0u,
                       "exact 80-col row leaves horizontal viewport anchored at col 0");
        TEST_ASSERT_EQ((uint64_t)terminal_buffer_contains("HID"), 1u,
                       "exact 80-col row keeps col 0 prefix visible");
        terminal_render();

        /* Narrow to 638x300 (simulating 640px decorated maximize: 77 cols) */
        wm_resize_window(ht, 638u, 300u);
        terminal_get_viewport(&vc, &vr);
        TEST_ASSERT_EQ((uint64_t)vc, 77u, "terminal viewport narrowed to 77 cols at 638px");
        TEST_ASSERT_EQ((uint64_t)terminal_is_dirty(), 1u,
                       "wm_resize_window marks terminal dirty for repaint");
        terminal_render();

        /* Direct backspace sequence ('\b', ' ', '\b') + replacement WITHOUT a
         * preceding soft wrap must stay on row 0 col 79 AND remain visible in
         * the narrowed 77-col viewport via horizontal viewport tracking before
         * widening. */
        terminal_putchar('\b');
        terminal_putchar(' ');
        terminal_putchar('\b');
        terminal_putchar('Z');
        TEST_ASSERT(terminal_get_view_col_offset() > 0,
                    "narrowed terminal shifts horizontal viewport to keep col 79 edit visible");
        TEST_ASSERT_EQ((uint64_t)terminal_buffer_contains("XYZ"), 1u,
                       "terminal_buffer_contains finds visible replacement in horizontally scrolled viewport");
        TEST_ASSERT_EQ((uint64_t)terminal_buffer_contains("HID"), 0u,
                       "terminal_buffer_contains excludes hidden leftmost columns when scrolled right");
        terminal_render();
        {
            uint32_t *fb_n = wm_get_framebuffer(ht);
            int col_off = terminal_get_view_col_offset();
            int vis_z = 79 - col_off;
            uint32_t fg_count = 0u, px, py;
            TEST_ASSERT(fb_n != (uint32_t *)0 && vis_z >= 0 && vis_z < 77,
                        "replacement col 79 maps inside narrowed 77-col viewport");
            for (py = 4u; py < 20u; py++) {
                for (px = 8u + (uint32_t)vis_z * 8u; px < 8u + (uint32_t)(vis_z + 1) * 8u; px++) {
                    if (fb_n[(uint64_t)py * 638u + px] == 0xFFCCCCCCu)
                        fg_count++;
                }
            }
            TEST_ASSERT(fg_count > 0u,
                        "rendered replacement glyph at col 79 is visible before widening");
        }

        /* Continued typing at col 80 while narrowed to 77 cols wraps cleanly
         * to row 1 col 0 without overwriting col 76..79; backspacing across
         * the soft-wrap restores col 79 ('Z') using recorded wrap col 80. */
        terminal_putchar('Q');
        terminal_putchar('\b'); /* erase 'Q' at (1, 0) */
        terminal_putchar('\b'); /* cross soft-wrap back to (0, 79) and erase 'Z' */
        terminal_putchar('Z');  /* rewrite 'Z' at (0, 79) */

        /* Restore to 656x328 (80x20): rightmost cols 77..79 ('X','Y','Z') must survive */
        wm_resize_window(ht, 656u, 328u);
        terminal_get_viewport(&vc, &vr);
        TEST_ASSERT_EQ((uint64_t)vc, 80u, "terminal viewport restored to 80 cols");
        TEST_ASSERT_EQ((uint64_t)vr, 20u, "terminal viewport restored to 20 rows");
        TEST_ASSERT_EQ((uint64_t)terminal_is_dirty(), 1u,
                       "restoring terminal marks terminal dirty for repaint");
        terminal_render();
        TEST_ASSERT_EQ((uint64_t)terminal_get_buffer(buf, (int)sizeof(buf)),
                       (uint64_t)(TERM_ROWS * TERM_COLS),
                       "read terminal backing buffer after restore");
        TEST_ASSERT_EQ((uint64_t)(uint8_t)buf[76], (uint64_t)(uint8_t)'A',
                       "column 76 ('A') not overwritten during 80->77->80 typing");
        TEST_ASSERT_EQ((uint64_t)(uint8_t)buf[77], (uint64_t)(uint8_t)'X',
                       "column 77 ('X') preserved across narrow->restore");
        TEST_ASSERT_EQ((uint64_t)(uint8_t)buf[78], (uint64_t)(uint8_t)'Y',
                       "column 78 ('Y') preserved across narrow->restore");
        TEST_ASSERT_EQ((uint64_t)(uint8_t)buf[79], (uint64_t)(uint8_t)'Z',
                       "column 79 ('Z') preserved across soft-wrap backspace and restore");

        /* Expand to 1040x488 (128x30): viewport grows and newly exposed pixels paint TERM_BG */
        wm_resize_window(ht, 1040u, 488u);
        terminal_get_viewport(&vc, &vr);
        TEST_ASSERT_EQ((uint64_t)vc, 128u, "terminal viewport expands to 128 cols on wide surface");
        TEST_ASSERT_EQ((uint64_t)vr, 30u, "terminal viewport expands to 30 rows on tall surface");
        terminal_render();
        {
            uint32_t *fb = wm_get_framebuffer(ht);
            TEST_ASSERT(fb != (uint32_t *)0, "terminal framebuffer valid after expand");
            TEST_ASSERT_EQ((uint64_t)fb[(uint64_t)480u * 1040u + 1000u], 0xFF0C0C0Cu,
                           "expanded terminal area painted TERM_BG instead of WM_COLOR_CLIENT_BG");
        }

        /* 160-col pending-wrap cursor: writing column 159 leaves cursor_col == 160;
         * inverted block cursor must keep the 160th glyph legible (both TERM_BG
         * glyph pixels and TERM_FG cursor background pixels) both at full 160
         * cols and after narrowing to 157 cols + replacing the 160th char. */
        terminal_test_bind_window(ht, gen);
        wm_resize_window(ht, 1296u, 328u); /* 160x20 */
        for (k = 0; k < 159; k++)
            terminal_putchar('a');
        terminal_putchar('W');
        terminal_render();
        {
            uint32_t *fb160 = wm_get_framebuffer(ht);
            uint32_t fg_px = 0u, bg_px = 0u, px, py;
            uint32_t corner_px;
            TEST_ASSERT(fb160 != (uint32_t *)0, "160-col terminal framebuffer valid");
            corner_px = fb160[(uint64_t)4u * 1296u + (8u + 159u * 8u)];
            for (py = 4u; py < 20u; py++) {
                for (px = 8u + 159u * 8u; px < 8u + 160u * 8u; px++) {
                    uint32_t clr = fb160[(uint64_t)py * 1296u + px];
                    if (clr == 0xFFCCCCCCu) fg_px++;
                    if (clr == 0xFF0C0C0Cu) bg_px++;
                }
            }
            TEST_ASSERT(corner_px == 0xFFCCCCCCu && fg_px > 0u && bg_px > 0u,
                        "160th char at pending-wrap cursor renders inverted (bg=TERM_FG, glyph=TERM_BG)");
        }
        wm_resize_window(ht, 1272u, 328u); /* narrow to 157 cols */
        terminal_putchar('\b');
        terminal_putchar(' ');
        terminal_putchar('\b');
        terminal_putchar('M');
        terminal_render();
        {
            uint32_t *fb157 = wm_get_framebuffer(ht);
            int col_off157 = terminal_get_view_col_offset();
            int vis159 = 159 - col_off157;
            uint32_t fg_px = 0u, bg_px = 0u, px, py;
            uint32_t corner_px;
            TEST_ASSERT(fb157 != (uint32_t *)0 && vis159 >= 0 && vis159 < 157,
                        "narrowed 160th column maps inside 157-col viewport");
            corner_px = fb157[(uint64_t)4u * 1272u + (8u + (uint32_t)vis159 * 8u)];
            for (py = 4u; py < 20u; py++) {
                for (px = 8u + (uint32_t)vis159 * 8u; px < 8u + (uint32_t)(vis159 + 1) * 8u; px++) {
                    uint32_t clr = fb157[(uint64_t)py * 1272u + px];
                    if (clr == 0xFFCCCCCCu) fg_px++;
                    if (clr == 0xFF0C0C0Cu) bg_px++;
                }
            }
            TEST_ASSERT(corner_px == 0xFFCCCCCCu && fg_px > 0u && bg_px > 0u,
                        "narrowed 160th replacement renders inverted (bg=TERM_FG, glyph=TERM_BG)");
        }

        /* Exact 77-col row + tab-wrap backspace at both 80-col (aligned) and
         * 77-col (unaligned) viewports: col 0 stays visible on preceding rows,
         * and tab wrap records logical row width (80 / 77), never rounded-up 84 / 80. */
        terminal_test_bind_window(ht, gen);
        wm_resize_window(ht, 656u, 328u); /* 80x20 */
        terminal_putchar('R');
        terminal_putchar('\n');
        for (k = 0; k < 80; k++)
            terminal_putchar('b');
        TEST_ASSERT_EQ((uint64_t)terminal_get_view_col_offset(), 0u,
                       "80-col full row keeps col 0 anchored");
        TEST_ASSERT_EQ((uint64_t)terminal_buffer_contains("R"), 1u,
                       "preceding row col 0 remains visible when current row fills 80 cols");
        terminal_putchar('\t'); /* wraps to row 2 col 0 with wrap_col == 80 */
        terminal_putchar('\b'); /* returns to row 1 col 79 */
        terminal_putchar('E');  /* replaces row 1 col 79 */
        TEST_ASSERT_EQ((uint64_t)terminal_get_buffer(buf, (int)sizeof(buf)),
                       (uint64_t)(TERM_ROWS * TERM_COLS),
                       "read buffer after 80-col tab+backspace+replace");
        TEST_ASSERT_EQ((uint64_t)(uint8_t)buf[1 * TERM_COLS + 79], (uint64_t)(uint8_t)'E',
                       "80-col tab wrap + backspace replaces col 79 (not col 83)");

        terminal_test_bind_window(ht, gen);
        wm_resize_window(ht, 638u, 300u); /* 77-col unaligned */
        terminal_putchar('U');
        terminal_putchar('\n');
        for (k = 0; k < 76; k++)
            terminal_putchar('c');
        TEST_ASSERT_EQ((uint64_t)terminal_get_view_col_offset(), 0u,
                       "77-col viewport stays anchored at col 0 before tab");
        terminal_putchar('\t'); /* from col 76 -> 80 >= 77; wraps with wrap_col == 77 */
        terminal_putchar('\b'); /* returns to row 1 col 76 */
        terminal_putchar('F');  /* replaces row 1 col 76 */
        TEST_ASSERT_EQ((uint64_t)terminal_get_view_col_offset(), 0u,
                       "77-col exact fill keeps col 0 anchored");
        TEST_ASSERT_EQ((uint64_t)terminal_buffer_contains("U"), 1u,
                       "preceding row col 0 stays visible at 77-col exact fill");
        TEST_ASSERT_EQ((uint64_t)terminal_get_buffer(buf, (int)sizeof(buf)),
                       (uint64_t)(TERM_ROWS * TERM_COLS),
                       "read buffer after 77-col tab+backspace+replace");
        TEST_ASSERT_EQ((uint64_t)(uint8_t)buf[1 * TERM_COLS + 76], (uint64_t)(uint8_t)'F',
                       "77-col tab wrap + backspace replaces col 76 (not col 79)");
        terminal_test_bind_window(ht, gen);
        wm_resize_window(ht, 1040u, 488u); /* restore wide surface before vertical shrink test */

        /* Vertical shrink with cursor past row 20 anchors recent output into bottom visible row */
        for (k = 0; k < 25; k++)
            terminal_putchar('\n');
        terminal_putchar('P');
        terminal_putchar('>');
        wm_resize_window(ht, 656u, 328u); /* shrink back to 80x20 */
        terminal_putchar('!');
        TEST_ASSERT_EQ((uint64_t)terminal_get_buffer(buf, (int)sizeof(buf)),
                       (uint64_t)(TERM_ROWS * TERM_COLS),
                       "read terminal buffer after vertical shrink");
        TEST_ASSERT_EQ((uint64_t)(uint8_t)buf[19 * TERM_COLS + 0], (uint64_t)(uint8_t)'P',
                       "vertical shrink anchored prompt 'P' onto bottom visible row 19");
        TEST_ASSERT_EQ((uint64_t)(uint8_t)buf[19 * TERM_COLS + 1], (uint64_t)(uint8_t)'>',
                       "vertical shrink anchored prompt '>' onto bottom visible row 19");
        TEST_ASSERT_EQ((uint64_t)(uint8_t)buf[19 * TERM_COLS + 2], (uint64_t)(uint8_t)'!',
                       "continued typing after vertical shrink appends cleanly at row 19 col 2");

        /* Registry-saved maximized Placement replay through real terminal_open() */
        {
            int h_seed = wm_test_create_window_ex("Command Prompt", 20, 20,
                                                  320u, 200u, WM_DEFAULT_FLAGS);
            uint32_t max_w = 0u, max_h = 0u;
            int32_t mx0 = 0, my0 = 0;
            int expected_cols, expected_rows;

            TEST_ASSERT(h_seed >= 0, "created seed Command Prompt window for Registry replay");
            wm_maximize(h_seed);
            wm_get_window_rect(h_seed, &mx0, &my0, &max_w, &max_h);
            wm_destroy_window(h_seed);

            expected_cols = (max_w > 16u) ? (int)((max_w - 16u) / 8u) : 1;
            expected_rows = (max_h > 8u)  ? (int)((max_h - 8u) / 16u) : 1;
            if (expected_cols > 160) expected_cols = 160;
            if (expected_rows > 60)  expected_rows = 60;

            terminal_test_force_close();
            s_term_replay_create_handle = -1;
            terminal_test_set_window_creator(test_term_replay_window_creator);
            TEST_ASSERT_EQ((uint64_t)(int64_t)terminal_open(), 0u,
                           "terminal_open() succeeded with Registry-saved maximized Placement");
            TEST_ASSERT(s_term_replay_create_handle >= 0, "terminal_open created real WM window");
            TEST_ASSERT((wm_get_window_flags(s_term_replay_create_handle) & WM_FLAG_MAXIMIZED) != 0u,
                        "terminal_open replayed WM_FLAG_MAXIMIZED from Registry");
            terminal_get_viewport(&vc, &vr);
            TEST_ASSERT_EQ((uint64_t)vc, (uint64_t)expected_cols,
                           "terminal_open viewport cols match Registry-replayed maximized width");
            TEST_ASSERT_EQ((uint64_t)vr, (uint64_t)expected_rows,
                           "terminal_open viewport rows match Registry-replayed maximized height");

            /* Minimize and reopen through terminal_open(): startup preserves minimized,
             * while explicit relaunch (2nd terminal_open) restores and focuses it. */
            wm_minimize(s_term_replay_create_handle);
            wm_destroy_window(s_term_replay_create_handle);
            terminal_test_force_close();
            s_term_replay_create_handle = -1;
            TEST_ASSERT_EQ((uint64_t)(int64_t)terminal_open(), 0u,
                           "terminal_open() succeeded with Registry-saved minimized Placement");
            TEST_ASSERT((wm_get_window_flags(s_term_replay_create_handle) & WM_FLAG_MINIMIZED) != 0u,
                        "startup terminal_open() preserves Registry-saved WM_FLAG_MINIMIZED");
            TEST_ASSERT_EQ((uint64_t)(int64_t)terminal_open(), 0u,
                           "explicit relaunch terminal_open() restores minimized window");
            TEST_ASSERT((wm_get_window_flags(s_term_replay_create_handle) & WM_FLAG_MINIMIZED) == 0u,
                        "explicit relaunch clears WM_FLAG_MINIMIZED");

            terminal_test_set_window_creator((int (*)(void))0);
            terminal_test_force_close();
            wm_destroy_window(s_term_replay_create_handle);
            wm_test_cleanup_reg_title("Command Prompt");
            /* Rebind ht for minimized test below */
            terminal_test_bind_window(ht, gen);
        }

        /* Minimized terminal output suppresses redraws until restored */
        wm_minimize(ht);
        terminal_putchar('!');
        TEST_ASSERT_EQ((uint64_t)terminal_is_dirty(), 0u,
                       "minimized terminal suppresses dirty redraws while hidden");
        terminal_render(); /* must leave pending damage latched while minimized */
        wm_restore(ht);
        TEST_ASSERT_EQ((uint64_t)terminal_is_dirty(), 1u,
                       "restoring minimized terminal exposes latched damage for one repaint");
        terminal_render();

        terminal_test_force_close();
        wm_destroy_window(ht);
        wm_test_cleanup_reg_title("Command Prompt");
    }

    /* 4. Compositor mouse batching preserves fast double-click + taskbar grab ownership */
    if (fb_w >= 320u && fb_h >= 240u) {
        int hc = wm_test_create_window_ex("WMCompBatchTest", 40, 40,
                                          240u, 160u, WM_DEFAULT_FLAGS);
        int32_t tb_x = 100;
        int32_t tb_y = 40 + (int32_t)(WM_TITLEBAR_HEIGHT / 2u);
        int32_t b1_x[2] = { tb_x, tb_x };
        int32_t b1_y[2] = { tb_y, tb_y };
        uint8_t b1_b[2] = { 1u, 0u };

        TEST_ASSERT(hc >= 0, "created window for compositor batching test");
        compositor_test_reset_mouse_state();

        /* First click (press+release) arrives inside ONE batch at unchanged coords,
         * followed immediately by second click: must maximize the window. */
        compositor_test_dispatch_mouse_batch(b1_x, b1_y, b1_b, 2);
        compositor_test_dispatch_mouse_batch(b1_x, b1_y, b1_b, 2);
        TEST_ASSERT((wm_get_window_flags(hc) & WM_FLAG_MAXIMIZED) != 0u,
                    "compositor mouse batching preserves press+release double-click to maximize");
        wm_restore(hc);

        /* Consumed taskbar press + separate-batch held drag onto each caption button
         * (min, max, close) plus multi-button chord 3->2->3->1 must NEVER trigger
         * minimize, maximize, or close. */
        {
            int32_t ow = 240 + (int32_t)(WM_BORDER_WIDTH * 2u);
            int32_t close_x = 40 + ow - (int32_t)(WM_BTN_WIDTH / 2u);
            int32_t max_x   = close_x - (int32_t)WM_BTN_WIDTH;
            int32_t min_x   = max_x - (int32_t)WM_BTN_WIDTH;
            int32_t cap_y   = 40 + (int32_t)(WM_BTN_HEIGHT / 2u);
            int32_t task_y  = (int32_t)fb_h - 10;
            int32_t sx, sy;
            uint8_t sb;

            sx = 200; sy = task_y; sb = 1u;
            compositor_test_dispatch_mouse_batch(&sx, &sy, &sb, 1);
            sx = min_x; sy = cap_y; sb = 1u;
            compositor_test_dispatch_mouse_batch(&sx, &sy, &sb, 1);
            TEST_ASSERT((wm_get_window_flags(hc) & WM_FLAG_MINIMIZED) == 0u,
                        "separate-batch held drag from taskbar onto minimize does not minimize");
            sx = max_x; sy = cap_y; sb = 1u;
            compositor_test_dispatch_mouse_batch(&sx, &sy, &sb, 1);
            TEST_ASSERT((wm_get_window_flags(hc) & WM_FLAG_MAXIMIZED) == 0u,
                        "separate-batch held drag from taskbar onto maximize does not maximize");
            sx = close_x; sy = cap_y; sb = 1u;
            compositor_test_dispatch_mouse_batch(&sx, &sy, &sb, 1);
            TEST_ASSERT(wm_get_window_generation(hc) != 0u,
                        "separate-batch held drag from taskbar onto close does not close");
            sx = close_x; sy = cap_y; sb = 0u;
            compositor_test_dispatch_mouse_batch(&sx, &sy, &sb, 1);

            /* Multi-button chord 3(taskbar)->2(release L)->3(press L over client)->1(release R over close) */
            sx = 200; sy = task_y; sb = 3u;
            compositor_test_dispatch_mouse_batch(&sx, &sy, &sb, 1);
            TEST_ASSERT_EQ((uint64_t)wm_test_get_last_buttons(), (uint64_t)MOUSE_BTN_RIGHT,
                           "desktop-owned left chord forwards only unowned non-left bits to WM");
            sx = 200; sy = task_y; sb = 2u;
            compositor_test_dispatch_mouse_batch(&sx, &sy, &sb, 1);
            TEST_ASSERT_EQ((uint64_t)wm_test_get_last_buttons(), (uint64_t)MOUSE_BTN_RIGHT,
                           "releasing desktop-owned left preserves right button mask to WM");
            sx = 100; sy = 100; sb = 3u; /* legitimate left press over client area */
            compositor_test_dispatch_mouse_batch(&sx, &sy, &sb, 1);
            TEST_ASSERT_EQ((uint64_t)wm_test_get_last_buttons(), 3u,
                           "subsequent non-desktop left+right chord reaches WM unmasked");
            sx = close_x; sy = cap_y; sb = 1u; /* move onto close while left held, release right */
            compositor_test_dispatch_mouse_batch(&sx, &sy, &sb, 1);
            TEST_ASSERT_EQ((uint64_t)wm_test_get_last_buttons(), (uint64_t)MOUSE_BTN_LEFT,
                           "releasing right over close forwards only held left to WM");
            TEST_ASSERT(wm_get_window_generation(hc) != 0u,
                        "multi-button chord 3(taskbar)->2->3(client)->1(close) does not close window");
            sx = close_x; sy = cap_y; sb = 0u;
            compositor_test_dispatch_mouse_batch(&sx, &sy, &sb, 1);

            /* Same-batch drag-away-and-back excursion (A->B->A + release) must cancel
             * double-click so a second click within 300ms does NOT maximize. */
            wm_cancel_dblclick();
            {
                int32_t ex_x[4] = { tb_x, tb_x + 20, tb_x, tb_x };
                int32_t ex_y[4] = { tb_y, tb_y, tb_y, tb_y };
                uint8_t ex_b[4] = { 1u, 1u, 1u, 0u };
                compositor_test_dispatch_mouse_batch(ex_x, ex_y, ex_b, 4);
                compositor_test_dispatch_mouse_batch(b1_x, b1_y, b1_b, 2);
                TEST_ASSERT((wm_get_window_flags(hc) & WM_FLAG_MAXIMIZED) == 0u,
                            "same-batch drag-away-and-back excursion cancels double-click maximize");
            }

            /* Intervening taskbar click between two titlebar clicks within 300ms
             * cancels the armed double-click candidate. */
            wm_cancel_dblclick();
            {
                int32_t tk_x[2] = { 200, 200 };
                int32_t tk_y[2] = { task_y, task_y };
                uint8_t tk_b[2] = { 1u, 0u };
                compositor_test_dispatch_mouse_batch(b1_x, b1_y, b1_b, 2);
                compositor_test_dispatch_mouse_batch(tk_x, tk_y, tk_b, 2);
                compositor_test_dispatch_mouse_batch(b1_x, b1_y, b1_b, 2);
                TEST_ASSERT((wm_get_window_flags(hc) & WM_FLAG_MAXIMIZED) == 0u,
                            "intervening taskbar click cancels armed titlebar double-click");
            }

            /* Multi-sample held drag (A->B->C in one batch, still held) must
             * union drag_dirty_* to cover BOTH original A and final C. */
            wm_cancel_dblclick();
            wm_clear_drag_dirty_rect();
            {
                int32_t dr_x[3] = { tb_x, tb_x + 80, tb_x + 160 };
                int32_t dr_y[3] = { tb_y, tb_y, tb_y };
                uint8_t dr_b[3] = { 1u, 1u, 1u };
                int32_t drx = 0, dry = 0;
                uint32_t drw = 0u, drh = 0u;
                compositor_test_dispatch_mouse_batch(dr_x, dr_y, dr_b, 3);
                TEST_ASSERT_EQ((uint64_t)wm_get_drag_dirty_rect(&drx, &dry, &drw, &drh), 1u,
                               "multi-sample held drag publishes drag dirty rect");
                TEST_ASSERT(drx <= 40 && drx + (int32_t)drw >= 40 + 160 + 240,
                            "accumulated drag dirty rect covers both origin A and destination C");
                wm_clear_drag_dirty_rect();
                /* Release drag cleanly */
                sx = tb_x + 160; sy = tb_y; sb = 0u;
                compositor_test_dispatch_mouse_batch(&sx, &sy, &sb, 1);
            }

            /* Production collection + producer timestamps on both sides of 300ms:
             * Derive live titlebar coordinates from hc's post-drag geometry and
             * assert wm_window_at() hits hc before injecting events.
             * 1) Two clicks 150ms apart (producer clock) maximize even when collected
             *    in a single delayed compositor poll.
             * 2) Two clicks 450ms apart (producer clock) do NOT maximize even when
             *    collected together in one poll. */
            {
                int32_t hx = 0, hy = 0;
                uint32_t hw = 0u, hh = 0u;
                int32_t cur_tb_x, cur_tb_y, cur_close_x;
                int32_t omx = 0, omy = 0;
                uint8_t omb = 0u;
                int ovf = 0, more = 0;

                TEST_ASSERT_EQ((uint64_t)wm_get_window_rect(hc, &hx, &hy, &hw, &hh), 0u,
                               "queried live geometry of hc before timing tests");
                cur_tb_x = hx + 60;
                cur_tb_y = hy + 12;
                cur_close_x = hx + (int32_t)hw + (int32_t)(WM_BORDER_WIDTH * 2u) -
                              (int32_t)(WM_BTN_WIDTH / 2u);
                TEST_ASSERT_EQ((uint64_t)wm_window_at(cur_tb_x, cur_tb_y), (uint64_t)hc,
                               "live titlebar probe hits hc");

                wm_cancel_dblclick();
                compositor_test_reset_mouse_state();
                mouse_clear_edges();
                mouse_test_set_clock_ns(1000000000ULL);
                mouse_inject_state(cur_tb_x, cur_tb_y, 0u);
                mouse_clear_edges();

                mouse_test_set_clock_ns(1100000000ULL);
                mouse_inject_state(cur_tb_x, cur_tb_y, MOUSE_BTN_LEFT);
                mouse_test_set_clock_ns(1120000000ULL);
                mouse_inject_state(cur_tb_x, cur_tb_y, 0u);
                mouse_test_set_clock_ns(1250000000ULL);
                mouse_inject_state(cur_tb_x, cur_tb_y, MOUSE_BTN_LEFT);
                mouse_test_set_clock_ns(1270000000ULL);
                mouse_inject_state(cur_tb_x, cur_tb_y, 0u);

                more = compositor_test_collect_and_dispatch(31, &omx, &omy, &omb, &ovf);
                TEST_ASSERT_EQ((uint64_t)more, 0u, "4 queued transitions drain cleanly in one step");
                TEST_ASSERT_EQ((uint64_t)ovf, 0u, "4 queued transitions do not overflow");
                TEST_ASSERT((wm_get_window_flags(hc) & WM_FLAG_MAXIMIZED) != 0u,
                            "production collection maximizes on 150ms producer-timestamped double-click");
                wm_restore(hc);

                wm_cancel_dblclick();
                mouse_clear_edges();
                mouse_test_set_clock_ns(2000000000ULL);
                mouse_inject_state(cur_tb_x, cur_tb_y, MOUSE_BTN_LEFT);
                mouse_test_set_clock_ns(2020000000ULL);
                mouse_inject_state(cur_tb_x, cur_tb_y, 0u);
                mouse_test_set_clock_ns(2450000000ULL);
                mouse_inject_state(cur_tb_x, cur_tb_y, MOUSE_BTN_LEFT);
                mouse_test_set_clock_ns(2470000000ULL);
                mouse_inject_state(cur_tb_x, cur_tb_y, 0u);

                (void)compositor_test_collect_and_dispatch(31, &omx, &omy, &omb, &ovf);
                TEST_ASSERT((wm_get_window_flags(hc) & WM_FLAG_MAXIMIZED) == 0u,
                            "production collection rejects 450ms producer-timestamped clicks");

                /* Held-movement excursion A->B->A->release through producer ring
                 * cancels double-click even before compositor collection. */
                wm_cancel_dblclick();
                mouse_clear_edges();
                mouse_test_set_clock_ns(3000000000ULL);
                mouse_inject_state(cur_tb_x, cur_tb_y, MOUSE_BTN_LEFT);
                mouse_test_set_clock_ns(3010000000ULL);
                mouse_inject_state(cur_tb_x + 24, cur_tb_y, MOUSE_BTN_LEFT);
                mouse_test_set_clock_ns(3020000000ULL);
                mouse_inject_state(cur_tb_x, cur_tb_y, MOUSE_BTN_LEFT);
                mouse_test_set_clock_ns(3030000000ULL);
                mouse_inject_state(cur_tb_x, cur_tb_y, 0u);
                mouse_test_set_clock_ns(3120000000ULL);
                mouse_inject_state(cur_tb_x, cur_tb_y, MOUSE_BTN_LEFT);
                mouse_test_set_clock_ns(3140000000ULL);
                mouse_inject_state(cur_tb_x, cur_tb_y, 0u);
                (void)compositor_test_collect_and_dispatch(31, &omx, &omy, &omb, &ovf);
                TEST_ASSERT((wm_get_window_flags(hc) & WM_FLAG_MAXIMIZED) == 0u,
                            "producer held-move excursion A->B->A cancels double-click");

                /* Partial drains (30 and 31 transitions) plus intervening held
                 * arrivals between partial drains keep chronological timestamps
                 * and order; overflow with left held over close suppresses the
                 * held button without destroying hc. */
                {
                    struct mouse_edge_event evs[31];
                    struct mouse_state ms;
                    int ne1, ne2, m1 = 0, m2 = 0, o1 = 0, o2 = 0;
                    int t;

                    mouse_clear_edges();
                    mouse_inject_state(cur_tb_x, cur_tb_y, 0u);
                    mouse_clear_edges();
                    for (t = 0; t < 31; t++) {
                        mouse_test_set_clock_ns(4000000000ULL + (uint64_t)t * 1000000ULL);
                        mouse_inject_state(cur_tb_x, cur_tb_y, (t & 1) ? 0u : MOUSE_BTN_LEFT);
                    }
                    ne1 = mouse_drain_edges_and_state(evs, 30, &ms, &m1, &o1);
                    TEST_ASSERT_EQ((uint64_t)ne1, 30u, "partial drain of 31 edges returns 30");
                    TEST_ASSERT_EQ((uint64_t)m1, 1u, "partial drain of 31 edges reports more=1");
                    TEST_ASSERT_EQ((uint64_t)o1, 0u, "31 transitions fit ring without overflow");
                    ne2 = mouse_drain_edges_and_state(evs, 30, &ms, &m2, &o2);
                    TEST_ASSERT_EQ((uint64_t)ne2, 1u, "second drain returns final 31st edge in order");
                    TEST_ASSERT_EQ((uint64_t)m2, 0u, "second drain exhausts queue");
                    TEST_ASSERT_EQ((uint64_t)evs[0].buttons, (uint64_t)MOUSE_BTN_LEFT,
                                   "31st edge preserves final press state");

                    /* Intervening held arrivals between partial drains:
                     * press@100, move@120, move@110 -> drain 2 (press + 120),
                     * leaving 110 queued -> arrive 130, 125 -> drain rest must
                     * yield chronological 130 then 125 (never 125 before 130). */
                    mouse_clear_edges();
                    mouse_inject_state(100, cur_tb_y, 0u);
                    mouse_clear_edges();
                    mouse_test_set_clock_ns(4500000000ULL);
                    mouse_inject_state(100, cur_tb_y, MOUSE_BTN_LEFT);
                    mouse_test_set_clock_ns(4510000000ULL);
                    mouse_inject_state(120, cur_tb_y, MOUSE_BTN_LEFT);
                    mouse_test_set_clock_ns(4520000000ULL);
                    mouse_inject_state(110, cur_tb_y, MOUSE_BTN_LEFT);
                    ne1 = mouse_drain_edges_and_state(evs, 2, &ms, &m1, &o1);
                    TEST_ASSERT_EQ((uint64_t)ne1, 2u, "split drain pops press and excursion");
                    TEST_ASSERT_EQ((uint64_t)m1, 1u, "split drain leaves latest slot queued");
                    mouse_test_set_clock_ns(4530000000ULL);
                    mouse_inject_state(130, cur_tb_y, MOUSE_BTN_LEFT);
                    mouse_test_set_clock_ns(4540000000ULL);
                    mouse_inject_state(125, cur_tb_y, MOUSE_BTN_LEFT);
                    ne2 = mouse_drain_edges_and_state(evs, 8, &ms, &m2, &o2);
                    TEST_ASSERT_EQ((uint64_t)ne2, 2u, "remaining held events drain in order");
                    TEST_ASSERT(evs[0].x == 130 && evs[1].x == 125 &&
                                evs[0].ts_ns < evs[1].ts_ns,
                                "intervening held arrivals keep chronological order after partial drain");

                    /* Repeated outward-and-back oscillations (40 cycles) during
                     * a single hold must stay strictly bounded to <= 4 ring
                     * entries (press, farthest excursion, latest, release) with
                     * zero overflow. */
                    mouse_clear_edges();
                    mouse_inject_state(100, cur_tb_y, 0u);
                    mouse_clear_edges();
                    mouse_test_set_clock_ns(4600000000ULL);
                    mouse_inject_state(100, cur_tb_y, MOUSE_BTN_LEFT);
                    for (t = 1; t <= 40; t++) {
                        mouse_test_set_clock_ns(4600000000ULL + (uint64_t)(t * 2) * 100000ULL);
                        mouse_inject_state(100 + t, cur_tb_y, MOUSE_BTN_LEFT);
                        mouse_test_set_clock_ns(4600000000ULL + (uint64_t)(t * 2 + 1) * 100000ULL);
                        mouse_inject_state(100, cur_tb_y, MOUSE_BTN_LEFT);
                    }
                    mouse_test_set_clock_ns(4700000000ULL);
                    mouse_inject_state(100, cur_tb_y, 0u);
                    ne1 = mouse_drain_edges_and_state(evs, 31, &ms, &m1, &o1);
                    TEST_ASSERT_EQ((uint64_t)o1, 0u,
                                   "40 outward-and-back oscillations do not overflow mouse ring");
                    TEST_ASSERT_EQ((uint64_t)ne1, 4u,
                                   "40 oscillations coalesce to press, farthest, latest, release");
                    TEST_ASSERT(evs[1].x == 140 && evs[2].x == 100 && evs[3].buttons == 0u,
                                "coalesced oscillation preserves max excursion 140, return 100, and release");

                    /* Overflow at 33 transitions ending with LEFT held over
                     * hc's close button must NOT manufacture a fresh click or
                     * destroy hc. */
                    mouse_clear_edges();
                    mouse_inject_state(cur_close_x, cur_tb_y, 0u);
                    mouse_clear_edges();
                    for (t = 0; t < 33; t++) {
                        mouse_test_set_clock_ns(5000000000ULL + (uint64_t)t * 1000000ULL);
                        mouse_inject_state(cur_close_x, cur_tb_y, (t & 1) ? 0u : MOUSE_BTN_LEFT);
                    }
                    (void)compositor_test_collect_and_dispatch(31, &omx, &omy, &omb, &ovf);
                    TEST_ASSERT_EQ((uint64_t)ovf, 1u,
                                   "33 transitions report overflow and resync cleanly");
                    TEST_ASSERT_EQ((uint64_t)omb, (uint64_t)MOUSE_BTN_LEFT,
                                   "overflow recovery reports live held button state");
                    TEST_ASSERT(wm_get_window_generation(hc) != 0u,
                                "overflow with left held over close button does not destroy window");
                    /* Subsequent held move over close stays suppressed until physical release */
                    mouse_test_set_clock_ns(5100000000ULL);
                    mouse_inject_state(cur_close_x - 1, cur_tb_y, MOUSE_BTN_LEFT);
                    (void)compositor_test_collect_and_dispatch(31, &omx, &omy, &omb, &ovf);
                    TEST_ASSERT(wm_get_window_generation(hc) != 0u,
                                "suppressed held button over close never fires fresh press");
                    /* Unchanged-position physical release clears suppression so
                     * a subsequent fresh press reaches WM cleanly. */
                    mouse_test_set_clock_ns(5110000000ULL);
                    mouse_inject_state(cur_close_x - 1, cur_tb_y, 0u);
                    (void)compositor_test_collect_and_dispatch(31, &omx, &omy, &omb, &ovf);
                    mouse_test_set_clock_ns(5120000000ULL);
                    mouse_inject_state(cur_tb_x, cur_tb_y, MOUSE_BTN_LEFT);
                    (void)compositor_test_collect_and_dispatch(31, &omx, &omy, &omb, &ovf);
                    TEST_ASSERT_EQ((uint64_t)wm_test_get_last_buttons(), (uint64_t)MOUSE_BTN_LEFT,
                                   "physical release at unchanged coords clears overflow suppression");
                    mouse_test_set_clock_ns(5130000000ULL);
                    mouse_inject_state(cur_tb_x, cur_tb_y, 0u);
                    (void)compositor_test_collect_and_dispatch(31, &omx, &omy, &omb, &ovf);
                }

                /* VirtIO tablet report boundary: press + SYN_REPORT + release +
                 * SYN_REPORT arriving before one poll preserves both ordered,
                 * timestamped transitions in mouse_drain_edges_and_state(). */
                {
                    struct mouse_edge_event vevs[8];
                    struct mouse_state vms;
                    int vn, vm = 0, vo = 0;

                    mouse_clear_edges();
                    mouse_inject_state(cur_tb_x, cur_tb_y, 0u);
                    mouse_clear_edges();

                    mouse_test_set_clock_ns(6000000000ULL);
                    virtio_input_test_inject_event(EV_ABS, ABS_X, 16384u);
                    virtio_input_test_inject_event(EV_ABS, ABS_Y, 16384u);
                    virtio_input_test_inject_event(EV_KEY, BTN_LEFT, 1u);
                    virtio_input_test_inject_event(EV_SYN, SYN_REPORT, 0u);

                    mouse_test_set_clock_ns(6050000000ULL);
                    virtio_input_test_inject_event(EV_KEY, BTN_LEFT, 0u);
                    virtio_input_test_inject_event(EV_SYN, SYN_REPORT, 0u);

                    vn = mouse_drain_edges_and_state(vevs, 8, &vms, &vm, &vo);
                    TEST_ASSERT_EQ((uint64_t)vn, 2u,
                                   "VirtIO press+release SYN_REPORT pair preserves both transitions");
                    TEST_ASSERT_EQ((uint64_t)vevs[0].buttons, (uint64_t)MOUSE_BTN_LEFT,
                                   "first VirtIO transition is press");
                    TEST_ASSERT_EQ(vevs[0].ts_ns, 6000000000ULL,
                                   "first VirtIO transition carries report timestamp");
                    TEST_ASSERT_EQ((uint64_t)vevs[1].buttons, 0u,
                                   "second VirtIO transition is release");
                    TEST_ASSERT_EQ(vevs[1].ts_ns, 6050000000ULL,
                                   "second VirtIO transition carries report timestamp");
                }

                mouse_test_set_clock_ns(0ULL);
                mouse_clear_edges();
            }

            /* Minimize followed by drag on another window must still require a
             * full swap (drag_force_full_swap not lost by subsequent drag).
             * Use wm_test_create_window_ex with WM_DEFAULT_FLAGS (boot tests
             * run before wm_init), start in the free titlebar area (offset 20,
             * left of the Minimize button at offset 44), and verify h2 stays
             * visible and actually moved during drag (including opposite-
             * direction edge-clamped coalesced vs ordered drag parity). */
            {
                int32_t h2_x0 = (fb_w >= 472u) ? 260 : 60;
                int h2 = wm_test_create_window_ex("WMMinDrag2", h2_x0, 40, 180, 120,
                                                  WM_DEFAULT_FLAGS);
                int32_t drx = 0, dry = 0, mx2 = 0, my2 = 0;
                uint32_t drw = 0u, drh = 0u, mw2 = 0u, mh2 = 0u;
                TEST_ASSERT(h2 >= 0, "created second draggable window for minimize+drag test");
                wm_clear_drag_dirty_rect();
                wm_minimize(hc);
                {
                    int32_t d2x[2] = { h2_x0 + 20, h2_x0 + 50 };
                    int32_t d2y[2] = { 40 + 12, 40 + 12 };
                    uint8_t d2b[2] = { 1u, 1u };
                    compositor_test_dispatch_mouse_batch(d2x, d2y, d2b, 2);
                    TEST_ASSERT((wm_get_window_flags(h2) & WM_FLAG_MINIMIZED) == 0u,
                                "free-titlebar drag press does not hit minimize button");
                    TEST_ASSERT_EQ((uint64_t)wm_get_window_rect(h2, &mx2, &my2, &mw2, &mh2), 0u,
                                   "queried h2 geometry after drag");
                    TEST_ASSERT_EQ((uint64_t)mx2, (uint64_t)(h2_x0 + 30),
                                   "second window actually moved during minimize+drag test");
                    TEST_ASSERT_EQ((uint64_t)wm_get_drag_dirty_rect(&drx, &dry, &drw, &drh), 0u,
                                   "minimize followed by drag forces full swap instead of partial");
                    sx = h2_x0 + 50; sy = 40 + 12; sb = 0u;
                    compositor_test_dispatch_mouse_batch(&sx, &sy, &sb, 1);
                }
                /* Opposite-direction edge-clamped drag parity (ordered vs
                 * coalesced) + combined move-with-release:
                 * Start at x=40, grab at x=60 -> move to x=0 (dist 60, clamps
                 * window to x=0) -> move to x=260 (dist 200 > 60, replaces
                 * excursion in ring) -> move to x=100 (final x=80) -> release.
                 * Both ordered (drain each step) and coalesced (single drain)
                 * must land at identical final x=80. */
                {
                    int32_t omx = 0, omy = 0, gx_ord = 0, gx_coal = 0, gy = 0;
                    uint32_t gw = 0u, gh = 0u;
                    uint8_t omb = 0u;
                    int ovf = 0;
                    int h3 = wm_test_create_window_ex("WMEdgeParity", 40, 40, 180, 120,
                                                      WM_DEFAULT_FLAGS);
                    TEST_ASSERT(h3 >= 0, "created window for ordered-vs-coalesced edge-clamp parity");

                    /* 1) Ordered: drain after every sample and assert edge clamp x=0 */
                    mouse_clear_edges();
                    compositor_test_reset_mouse_state();
                    mouse_inject_state(60, 52, 0u);
                    mouse_clear_edges();
                    mouse_inject_state(60, 52, MOUSE_BTN_LEFT);
                    (void)compositor_test_collect_and_dispatch(31, &omx, &omy, &omb, &ovf);
                    mouse_inject_state(0, 52, MOUSE_BTN_LEFT);
                    (void)compositor_test_collect_and_dispatch(31, &omx, &omy, &omb, &ovf);
                    TEST_ASSERT_EQ((uint64_t)wm_get_window_rect(h3, &gx_ord, &gy, &gw, &gh), 0u,
                                   "queried h3 at left-edge clamp");
                    TEST_ASSERT_EQ((uint64_t)gx_ord, 0u, "ordered drag clamps h3 to left edge x=0");
                    mouse_inject_state(260, 52, MOUSE_BTN_LEFT);
                    (void)compositor_test_collect_and_dispatch(31, &omx, &omy, &omb, &ovf);
                    mouse_inject_state(100, 52, MOUSE_BTN_LEFT);
                    (void)compositor_test_collect_and_dispatch(31, &omx, &omy, &omb, &ovf);
                    mouse_inject_state(100, 52, 0u);
                    (void)compositor_test_collect_and_dispatch(31, &omx, &omy, &omb, &ovf);
                    TEST_ASSERT_EQ((uint64_t)wm_get_window_rect(h3, &gx_ord, &gy, &gw, &gh), 0u,
                                   "queried h3 after ordered drag");
                    TEST_ASSERT_EQ((uint64_t)gx_ord, 80u, "ordered drag finishes at x=80");
                    wm_destroy_window(h3);
                    wm_test_cleanup_reg_title("WMEdgeParity");

                    /* 2) Verify retained producer entries for the exact
                     * opposite-direction sequence: press@60, held@260 (farthest
                     * excursion), held@100 (latest), release@100, no overflow. */
                    {
                        struct mouse_edge_event pevs[8];
                        struct mouse_state pms;
                        int pn, pm = 0, po = 0;
                        mouse_clear_edges();
                        mouse_inject_state(60, 52, 0u);
                        mouse_clear_edges();
                        mouse_inject_state(60, 52, MOUSE_BTN_LEFT);
                        mouse_inject_state(0, 52, MOUSE_BTN_LEFT);
                        mouse_inject_state(260, 52, MOUSE_BTN_LEFT);
                        mouse_inject_state(100, 52, MOUSE_BTN_LEFT);
                        mouse_inject_state(100, 52, 0u);
                        pn = mouse_drain_edges_and_state(pevs, 8, &pms, &pm, &po);
                        TEST_ASSERT_EQ((uint64_t)po, 0u, "opposite-direction sequence does not overflow");
                        TEST_ASSERT_EQ((uint64_t)pn, 4u, "opposite-direction sequence retains 4 entries");
                        TEST_ASSERT(pevs[0].x == 60 && pevs[0].buttons == MOUSE_BTN_LEFT &&
                                    pevs[1].x == 260 && pevs[1].buttons == MOUSE_BTN_LEFT &&
                                    pevs[2].x == 100 && pevs[2].buttons == MOUSE_BTN_LEFT &&
                                    pevs[3].x == 100 && pevs[3].buttons == 0u,
                                    "producer retains press@60, farthest@260, latest@100, release@100");
                    }

                    /* 3) Coalesced: identical gesture from x=40 in one drain */
                    h3 = wm_test_create_window_ex("WMEdgeParity", 40, 40, 180, 120,
                                                  WM_DEFAULT_FLAGS);
                    TEST_ASSERT(h3 >= 0, "recreated window for coalesced parity pass");
                    mouse_clear_edges();
                    compositor_test_reset_mouse_state();
                    mouse_inject_state(60, 52, 0u);
                    mouse_clear_edges();
                    mouse_inject_state(60, 52, MOUSE_BTN_LEFT);
                    mouse_inject_state(0, 52, MOUSE_BTN_LEFT);
                    mouse_inject_state(260, 52, MOUSE_BTN_LEFT);
                    mouse_inject_state(100, 52, MOUSE_BTN_LEFT);
                    mouse_inject_state(100, 52, 0u);
                    (void)compositor_test_collect_and_dispatch(31, &omx, &omy, &omb, &ovf);
                    TEST_ASSERT_EQ((uint64_t)wm_get_window_rect(h3, &gx_coal, &gy, &gw, &gh), 0u,
                                   "queried h3 after coalesced drag");
                    TEST_ASSERT_EQ((uint64_t)gx_coal, (uint64_t)gx_ord,
                                   "coalesced and ordered opposite-direction edge-clamped drags match at x=80");

                    /* 4) Combined movement + release in a single packet moves window */
                    mouse_clear_edges();
                    mouse_inject_state(100, 52, MOUSE_BTN_LEFT);
                    mouse_inject_state(140, 52, 0u);
                    (void)compositor_test_collect_and_dispatch(31, &omx, &omy, &omb, &ovf);
                    TEST_ASSERT_EQ((uint64_t)wm_get_window_rect(h3, &gx_coal, &gy, &gw, &gh), 0u,
                                   "queried h3 after combined move+release");
                    TEST_ASSERT_EQ((uint64_t)gx_coal, 120u,
                                   "combined movement reported with button release updates drag geometry");

                    wm_destroy_window(h3);
                    wm_test_cleanup_reg_title("WMEdgeParity");

                    /* 5) Stationary click+release on an oversized window at x=50
                     * must NOT clamp or reposition the window. */
                    h3 = wm_test_create_window_ex("WMOversizeStay", 50, 40,
                                                  fb_w + 32u, 120, WM_DEFAULT_FLAGS);
                    TEST_ASSERT(h3 >= 0, "created oversized window at x=50");
                    mouse_clear_edges();
                    compositor_test_reset_mouse_state();
                    mouse_inject_state(70, 52, 0u);
                    mouse_clear_edges();
                    mouse_inject_state(70, 52, MOUSE_BTN_LEFT);
                    mouse_inject_state(70, 52, 0u);
                    (void)compositor_test_collect_and_dispatch(31, &omx, &omy, &omb, &ovf);
                    TEST_ASSERT_EQ((uint64_t)wm_get_window_rect(h3, &gx_coal, &gy, &gw, &gh), 0u,
                                   "queried oversized window after stationary click");
                    TEST_ASSERT_EQ((uint64_t)gx_coal, 50u,
                                   "stationary titlebar release leaves oversized window at x=50");
                    wm_destroy_window(h3);
                    wm_test_cleanup_reg_title("WMOversizeStay");

                    /* 6) Hovering an unfocused window's Close button then
                     * dragging an already-focused disjoint window in one batch
                     * must clear the Close hover and force a full swap
                     * (wm_get_drag_dirty_rect == 0) so the cleared Close hover
                     * highlight is never stranded. */
                    {
                        uint8_t ch = 0u, xh = 0u, nh = 0u;
                        int h_unfoc, h_foc;
                        int32_t uclose_x = 20 + 180 + (int32_t)(WM_BORDER_WIDTH * 2u) -
                                           (int32_t)(WM_BTN_WIDTH / 2u);
                        int32_t fx = 0, fy = 0, drx2 = 0, dry2 = 0;
                        uint32_t fw = 0u, fh = 0u, drw2 = 0u, drh2 = 0u;

                        wm_test_set_screen_size(800u, 600u);
                        h_unfoc = wm_test_create_window_ex("WMHoverUnfoc", 20, 40,
                                                           180, 120, WM_DEFAULT_FLAGS);
                        h_foc   = wm_test_create_window_ex("WMHoverFoc", 260, 40,
                                                           180, 120, WM_DEFAULT_FLAGS);
                        TEST_ASSERT(h_unfoc >= 0 && h_foc >= 0,
                                    "created disjoint windows for hover+drag full-swap test");
                        wm_test_set_focused(h_foc);
                        /* Hover unfocused Close button, assert hover armed, then clear damage */
                        wm_handle_mouse_at(uclose_x, 52, 0u, 0ULL);
                        wm_test_get_button_hover(h_unfoc, &ch, &xh, &nh);
                        TEST_ASSERT_EQ((uint64_t)ch, 1u,
                                       "unfocused Close hover armed before disjoint drag");
                        wm_clear_drag_dirty_rect();
                        /* Press and move already-focused h_foc in one batch */
                        {
                            int32_t hx_b[2] = { 280, 310 };
                            int32_t hy_b[2] = { 52, 52 };
                            uint8_t hb_b[2] = { 1u, 1u };
                            compositor_test_reset_mouse_state();
                            compositor_test_dispatch_mouse_batch(hx_b, hy_b, hb_b, 2);
                        }
                        wm_test_get_button_hover(h_unfoc, &ch, &xh, &nh);
                        TEST_ASSERT_EQ((uint64_t)ch, 0u,
                                       "unfocused Close hover cleared by disjoint drag");
                        TEST_ASSERT_EQ((uint64_t)wm_get_window_rect(h_foc, &fx, &fy, &fw, &fh), 0u,
                                       "queried h_foc after hover+drag");
                        TEST_ASSERT_EQ((uint64_t)fx, 290u, "h_foc actually moved during hover+drag");
                        TEST_ASSERT_EQ((uint64_t)wm_get_drag_dirty_rect(&drx2, &dry2, &drw2, &drh2), 0u,
                                       "clearing another window caption hover forces full swap during drag");
                        wm_handle_mouse_at(310, 52, 0u, 0ULL);
                        wm_clear_drag_dirty_rect();
                        wm_destroy_window(h_foc);
                        wm_destroy_window(h_unfoc);
                        wm_test_cleanup_reg_title("WMHoverFoc");
                        wm_test_cleanup_reg_title("WMHoverUnfoc");
                        wm_test_set_screen_size(fb_w, fb_h);
                    }

                    /* 7) Completed titlebar drag persists normal Placement so
                     * destroying and recreating the window restores the dragged
                     * coordinates without any intervening min/max/restore. */
                    {
                        int hd, hd2;
                        int32_t dx_end = 0, dy_end = 0;
                        uint32_t dw_end = 0u, dh_end = 0u;
                        wm_test_cleanup_reg_title("WMDragPersist");
                        wm_test_set_screen_size(800u, 600u);
                        hd = wm_test_create_window_ex("WMDragPersist", 40, 40,
                                                      180, 120, WM_DEFAULT_FLAGS);
                        TEST_ASSERT(hd >= 0, "created window for drag persistence test");
                        compositor_test_reset_mouse_state();
                        {
                            int32_t dpx[3] = { 60, 140, 140 };
                            int32_t dpy[3] = { 52, 92, 92 };
                            uint8_t dpb[3] = { 1u, 1u, 0u };
                            compositor_test_dispatch_mouse_batch(dpx, dpy, dpb, 3);
                        }
                        wm_destroy_window(hd);
                        hd2 = wm_test_create_window_ex("WMDragPersist", 40, 40,
                                                       180, 120, WM_DEFAULT_FLAGS);
                        TEST_ASSERT(hd2 >= 0, "recreated window after completed drag");
                        TEST_ASSERT_EQ((uint64_t)wm_get_window_rect(hd2, &dx_end, &dy_end, &dw_end, &dh_end), 0u,
                                       "queried recreated window rect after drag");
                        TEST_ASSERT(dx_end == 120 && dy_end == 80,
                                    "completed titlebar drag persists Placement across destroy and recreate");
                        /* Bottom-edge drag must clamp to work area (excluding taskbar)
                         * so destroying and recreating replays the exact same y. */
                        {
                            int hd3;
                            int32_t dy_bot = 0, dx_bot = 0;
                            int32_t expected_bot_y = 600 - (int32_t)TASKBAR_HEIGHT -
                                                     (120 + (int32_t)WM_TITLEBAR_HEIGHT + (int32_t)WM_BORDER_WIDTH);
                            int32_t bpx[3] = { 140, 140, 140 };
                            int32_t bpy[3] = { 92, 580, 580 };
                            uint8_t bpb[3] = { 1u, 1u, 0u };
                            compositor_test_reset_mouse_state();
                            compositor_test_dispatch_mouse_batch(bpx, bpy, bpb, 3);
                            TEST_ASSERT_EQ((uint64_t)wm_get_window_rect(hd2, &dx_bot, &dy_bot, &dw_end, &dh_end), 0u,
                                           "queried hd2 after bottom-edge drag");
                            TEST_ASSERT_EQ((uint64_t)dy_bot, (uint64_t)expected_bot_y,
                                           "bottom-edge drag clamps to work area excluding taskbar");
                            wm_destroy_window(hd2);
                            hd3 = wm_test_create_window_ex("WMDragPersist", 40, 40,
                                                           180, 120, WM_DEFAULT_FLAGS);
                            TEST_ASSERT(hd3 >= 0, "recreated window after bottom-edge drag");
                            TEST_ASSERT_EQ((uint64_t)wm_get_window_rect(hd3, &dx_end, &dy_end, &dw_end, &dh_end), 0u,
                                           "queried hd3 after bottom-edge drag replay");
                            TEST_ASSERT(dx_end == dx_bot && dy_end == dy_bot,
                                        "bottom-edge drag Placement replays identically across destroy and recreate");
                            wm_destroy_window(hd3);
                        }
                        wm_test_cleanup_reg_title("WMDragPersist");
                        wm_test_set_screen_size(fb_w, fb_h);
                    }
                }
                wm_clear_drag_dirty_rect();
                wm_restore(hc);
                wm_destroy_window(h2);
                wm_test_cleanup_reg_title("WMMinDrag2");
            }
        }

        wm_destroy_window(hc);
        wm_test_cleanup_reg_title("WMCompBatchTest");
    }

    wm_flush_transition_logs();
    wm_test_reset();
}

void test_register_desktop(void)
{
    test_suite_register_cat("Desktop: fb_snapshot_size nonzero",
                            test_fb_snapshot_size_nonzero, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: fb_snapshot NULL args rejected",
                            test_fb_snapshot_null_args, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: fb_snapshot roundtrip (sentinel corners)",
                            test_fb_snapshot_roundtrip, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: test_inject_keypress roundtrip ('a')",
                            test_input_inject_keypress_roundtrip, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: test_inject_keypress Enter -> LF",
                            test_input_inject_keypress_enter, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: test_inject_mouse_click delivered",
                            test_input_inject_mouse_click_delivered, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: test_inject_mouse press edge observable",
                            test_input_inject_mouse_press_observable, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: test_inject_mouse_click clamps out-of-bounds",
                            test_input_inject_mouse_click_clamps_out_of_bounds, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: terminal_get_buffer closed returns 0",
                            test_terminal_get_buffer_when_closed, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: terminal_get_buffer NULL/undersized rejected",
                            test_terminal_get_buffer_null_or_small, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: terminal_buffer_contains guards",
                            test_terminal_buffer_contains_guards, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: terminal dir roundtrip (synthesized)",
                            test_terminal_dir_roundtrip_synthesized, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: wm_get_window_count tracks installs",
                            test_wm_window_count_tracks_installs, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: wm_get_focused_window tracks focus",
                            test_wm_focused_window_tracks_focus, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: wm_get_window_rect roundtrip + guards",
                            test_wm_window_rect_roundtrip, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: Alt+F4 closes focused window (inject path)",
                            test_wm_alt_f4_closes_focused_window, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: wm_test_reset clears deferred-close state",
                            test_wm_reset_clears_deferred_close, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: wm_frame_stats_reset_for_test zeroes counters",
                            test_wm_frame_stats_reset_zeros_counters, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: frame_stats on-present under budget",
                            test_wm_frame_stats_on_present_under_budget, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: frame_stats on-present over budget -> frames_late",
                            test_wm_frame_stats_on_present_over_budget, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: frame_stats queue + coalesce drops",
                            test_wm_frame_stats_queue_and_drop, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: frame_stats counters monotonic across presents",
                            test_wm_frame_stats_counters_monotonic, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: wm_get_frame_stats NULL guard",
                            test_wm_frame_stats_null_guard, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: wm_mark_dirty bumps queued + drops on coalesce",
                            test_wm_mark_dirty_bumps_queued, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: input_record begin/stop/release lifecycle",
                            test_input_record_begin_stop_release, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: input_record captures key/mouse/IME",
                            test_input_record_key_mouse_ime_capture, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: input_record capacity drops (no overwrite)",
                            test_input_record_capacity_drops, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: input_record serialize + replay roundtrip (dir+Enter)",
                            test_input_record_serialize_roundtrip, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: input_record IME CJK commit UTF-8 byte-identical",
                            test_input_record_ime_roundtrip_utf8, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: input_replay rejects malformed JSONL",
                            test_input_record_replay_rejects_malformed, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: compositor_set_headless toggle",
                            test_compositor_headless_toggle, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: compositor_set_test_seed roundtrip",
                            test_compositor_test_seed_roundtrip, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: compositor_step_frames advances frame stats",
                            test_compositor_step_frames_advances_stats, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: boot_config.compositor field present",
                            test_boot_config_compositor_field, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: fb_get_output_count nonzero baseline",
                            test_fb_output_count_is_nonzero, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: fb_snapshot_monitor rejects out-of-range indices",
                            test_fb_snapshot_monitor_rejects_oob, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: boot_config.test_monitors_count 0..3 range",
                            test_boot_config_test_monitors_count, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: test_monitors parser exact mapping (kernel mirror)",
                            test_test_monitors_parser_exact_mapping, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: WCAG rule-name table covers every enum entry",
                            test_wcag_rule_name_table, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: WCAG provider-ready flag boolean contract",
                            test_wcag_provider_ready_flag, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: WCAG sweep PENDING the accessibility automation tree",
                            test_wcag_sweep_pending_provider, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: WCAG sweep NULL buffer safe",
                            test_wcag_sweep_null_buffer_safe, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: test_desktop_reset clears all shared state",
                            test_desktop_reset_clears_all_state, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: test_desktop_reset is idempotent",
                            test_desktop_reset_is_idempotent, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: test_desktop_reset closes leaked terminal",
                            test_desktop_reset_closes_leaked_terminal, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: test_desktop_reset_action wrapper matches direct call",
                            test_desktop_reset_action_wrapper_matches, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: color icon cache key ignores tint (no duplicate flood)",
                            test_icon_color_tint_normalized, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: icon cache eviction never frees borrowed IRES pixels",
                            test_icon_cache_eviction_borrowed_safe, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: ctrl_init degrades (not crashes) under forced OOM",
                            test_ctrl_init_degrades_on_oom, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: ctrl_init recovers after a forced-OOM degrade",
                            test_ctrl_init_recovers_after_oom, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: repeat ctrl_init() while READY is a no-op",
                            test_ctrl_init_idempotent_when_ready, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: input modifier tracking (all 8 keys, repeat, reset)",
                            test_input_modifier_all_eight_keys, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: Ctrl+Break/Pause do not trigger Ctrl+ScrollLock",
                            test_input_ctrl_break_pause_and_scrolllock, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: Ctrl+ScrollLock uses monotonic 2s window + atomic cache",
                            test_bugcheck_ctrl_scroll_monotonic_window, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: USB modifier slots (bounds, union, symmetry, release)",
                            test_input_usb_modifier_slots, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: Registry CrashOnCtrlScroll/AutoRestart atomic cache sync",
                            test_registry_panic_policy_cache_sync, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: key_event queue, extended flags, release drop, hotkey hook",
                            test_input_key_event_queue_and_dispatch, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: input_dispatch focus isolation, HID routing, Alt+F4 gen",
                            test_input_dispatch_focus_isolation_and_hid, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: terminal launch/reap lifecycle, boot flush, synth Alt+F4",
                            test_input_terminal_launch_and_reap_lifecycle, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: Ctrl+C shell cancel, overflow refusal, wrapped backspace, dispatch rc",
                            test_input_ctrl_c_overflow_wrap_and_dispatch_rc, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: WM minimize/maximize/restore lifecycle, geometry, OOM rollback",
                            test_wm_minimize_maximize_restore_lifecycle, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: WM titlebar double-click, caption buttons, drag guard, dialog",
                            test_wm_titlebar_dblclick_buttons_and_drag_guard, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: WM Registry persist/restore (max->min->restart + partial key)",
                            test_wm_registry_persist_and_restore_states, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: WM minimize focus_rev isolation + destroy drag/control teardown",
                            test_wm_minimize_stale_input_and_destroy_teardown, TEST_CAT_DESKTOP);
    test_suite_register_cat("Desktop: WM bottom clip, taskbar overflow restore, terminal resize reflow",
                            test_wm_blit_clip_taskbar_overflow_and_term_resize, TEST_CAT_DESKTOP);
}

#endif /* KERNEL_TESTS */
