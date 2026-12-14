/* ============================================================================
 * wm.c -- Stacking window manager
 *
 * Manages overlapping windows with per-window framebuffers.  Each window has
 * its own pixel buffer for its client area.  The compositor paints all windows
 * onto the screen back buffer in z-order (painter's algorithm), then the
 * caller calls fb_swap() to present.
 *
 * Always-full-redraw compositing: every frame redraws the entire screen
 * (wallpaper → windows → taskbar → start menu).  VBE page flipping ensures
 * tear-free presentation.  This is correct by construction -- no partial-
 * repaint edge cases that cause wallpaper bleed-through.
 *
 * Features:
 *   - Window creation/destruction with dynamic framebuffer allocation
 *   - Title bar decorations with close button
 *   - Mouse-driven window dragging via title bar
 *   - Z-order stacking with bring-to-front on click
 *   - Focus tracking (active window has highlighted title bar)
 *   - Dirty-flag compositing (only redraws when needed)
 * ============================================================================ */

#include "desktop/wm.h"
#include "desktop/controls.h"
#include "desktop/gallery.h"
#include "desktop/terminal.h"
#include "kernel/drivers/framebuffer.h"
#include "kernel/drivers/keyboard.h"
#include "kernel/input.h"
#include "kernel/ipc/pgroup.h"
#include "kernel/ipc/signal.h"
#include "desktop/font.h"
#include "font_mgr.h"
#include "gfx.h"
#include "kernel/drivers/mouse.h"
#include "kernel/etw.h"
#include "kernel/ob/ob_info_file.h"
#include "kernel/sched/seqlock.h"
#include "kernel/sched/spinlock.h"
#include "kernel/sched/task.h"
#include "desktop/desktop.h"

/* ---- Internal state ---- */

struct wm_window windows[WM_MAX_WINDOWS];
static int focused_window = -1;
static uint8_t wm_ready = 0;

/* Previous mouse button state for edge detection */
static uint8_t prev_buttons = 0;

/* Dirty flag -- when set, the compositor will redraw on next call */
static volatile uint8_t needs_redraw = 1;

/* Deferred close request (per-window generation-checked) + global hotkey hook + dispatch lock */
static volatile uint32_t s_pending_close_count = 0;
static uint32_t s_next_window_gen = 0;
static uint32_t s_input_focus_rev = 0;
static spinlock_t s_close_lock = SPINLOCK_INIT;
/* Consumer-side input dispatch serialization: atomic busy flag (NOT a CLI/STI
 * spinlock) so incoming IF is preserved for both IF=0 (INT 0x80) and IF=1
 * callers, interrupts remain enabled during 512-event drains, and preemption
 * cannot strand an owner. */
static volatile uint32_t s_dispatch_busy = 0u;
static volatile uint8_t s_live_desktop = 0;
static input_hotkey_fn s_hotkey_handler = (input_hotkey_fn)0;

/* ---- Drag dirty-rect tracking ---- */
/* During a drag, we track the union of old + new window rects so that
 * main.c can call fb_swap_rect() on just the dirty region instead of
 * fb_swap() for the entire screen. */
static uint8_t  drag_active = 0;     /* 1 while any window is being dragged */
static int32_t  drag_dirty_x = 0;
static int32_t  drag_dirty_y = 0;
static uint32_t drag_dirty_w = 0;
static uint32_t drag_dirty_h = 0;

/* ---- Helpers ---- */

static void end_drag(struct wm_window *w)
{
    if (!w->dragging) return;
    w->dragging = 0;
    drag_active = 0;
    drag_dirty_x = drag_dirty_y = 0;
    drag_dirty_w = drag_dirty_h = 0;
    /* If terminal output arrived while dragging suppressed terminal_render(),
     * schedule an immediate repaint now that the drag ended. */
    if (terminal_is_dirty())
        wm_mark_dirty();
}

static void str_copy(char *dst, const char *src, uint32_t max)
{
    uint32_t i;
    for (i = 0; i < max - 1 && src[i]; i++)
        dst[i] = src[i];
    dst[i] = '\0';
}

/* Public entry point: every external or internal WM-state mutation
 * routes through here so the frame-stats oracle sees the queue. The
 * read-and-set of needs_redraw uses __atomic_exchange_n so two CPUs
 * racing into wm_mark_dirty() cannot both observe a clean (0) prior
 * state -- exactly one wins the "first mark" and the other records
 * a drop. Codex [H] review: the prior draft read `needs_redraw`
 * and then wrote it in two distinct volatile accesses, allowing
 * concurrent callers to miss drops and the compositor's flag clear
 * to overwrite a concurrent mark.
 *
 * Codex [H] review of section 10 also required routing all compositor
 * mutations (create/destroy/move/resize/raise/focus, plus the drag
 * and hover paths) through this single counted entry point instead
 * of a bypass `static void mark_dirty()` helper. */
void wm_mark_dirty(void)
{
    uint8_t was_dirty = __atomic_exchange_n(&needs_redraw,
                                            (uint8_t)1,
                                            __ATOMIC_SEQ_CST);
    wm_frame_stats_on_mark_dirty((int)was_dirty);
}

/* Silent variant: compositor-internal repaint requests (e.g., after
 * wm_process_pending_closes() tears a window down). Does not advance
 * the frame-stats oracle so frames_queued reflects real external
 * invalidations only. Same atomic publish semantics as wm_mark_dirty
 * so the compositor's atomic-exchange consumer never loses this
 * mark to a concurrent reader/writer. */
void wm_mark_dirty_internal(void)
{
    __atomic_store_n(&needs_redraw, (uint8_t)1, __ATOMIC_SEQ_CST);
}

/* Backwards-compatible alias for the pre-section-10 static helper
 * name so existing call sites inside wm.c (create/destroy/move/
 * resize/raise/focus/drag/hover) keep the same short spelling
 * while routing through the counted public entry point. Static +
 * inline to keep the original calling convention and avoid churn
 * in ~9 unrelated call sites. */
static inline void mark_dirty(void) { wm_mark_dirty(); }

int wm_needs_redraw(void)
{
    /* Live compositor_run() is the sole caller of wm_needs_redraw(). Claim
     * exclusive desktop input ownership on first entry via
     * input_set_live_desktop(1) so an in-flight on-demand stdin drain cannot
     * overlap the transition, then drain queued keyboard events BEFORE
     * wm_handle_mouse() and gallery_render(). */
    if (!__atomic_load_n(&s_live_desktop, __ATOMIC_ACQUIRE))
        input_set_live_desktop(1);

    input_drain_key_events();
    if (__atomic_load_n(&s_pending_close_count, __ATOMIC_ACQUIRE) > 0u)
        return 1;
    /* Exclude pending terminal damage while dragging suppresses
     * terminal_render() so a stationary drag never spins full frames;
     * end_drag() marks dirty on drag release. */
    if (!drag_active && terminal_is_dirty())
        return 1;
    return (int)__atomic_load_n(&needs_redraw, __ATOMIC_SEQ_CST);
}

/* Get the total outer width/height including decorations */
static uint32_t outer_width(const struct wm_window *w)
{
    if (w->flags & WM_FLAG_DECORATED)
        return w->width + 2 * WM_BORDER_WIDTH;
    return w->width;
}

static uint32_t outer_height(const struct wm_window *w)
{
    if (w->flags & WM_FLAG_DECORATED)
        return w->height + WM_TITLEBAR_HEIGHT + WM_BORDER_WIDTH;
    return w->height;
}

/* Get client area origin relative to window outer position */
static int32_t client_x(const struct wm_window *w)
{
    if (w->flags & WM_FLAG_DECORATED)
        return w->x + (int32_t)WM_BORDER_WIDTH;
    return w->x;
}

static int32_t client_y(const struct wm_window *w)
{
    if (w->flags & WM_FLAG_DECORATED)
        return w->y + (int32_t)WM_TITLEBAR_HEIGHT;
    return w->y;
}

/* Check if a screen coordinate is in the title bar */
static int in_titlebar(const struct wm_window *w, int32_t mx, int32_t my)
{
    if (!(w->flags & WM_FLAG_DECORATED))
        return 0;
    return mx >= w->x && mx < w->x + (int32_t)outer_width(w) &&
           my >= w->y && my < w->y + (int32_t)WM_TITLEBAR_HEIGHT;
}

/* Check if a screen coordinate is in the close button (rightmost 46px) */
static int in_close_button(const struct wm_window *w, int32_t mx, int32_t my)
{
    if (!(w->flags & WM_FLAG_DECORATED))
        return 0;
    int32_t btn_x = w->x + (int32_t)outer_width(w) - (int32_t)WM_BTN_WIDTH;
    int32_t btn_y = w->y;
    return mx >= btn_x && mx < btn_x + (int32_t)WM_BTN_WIDTH &&
           my >= btn_y && my < btn_y + (int32_t)WM_BTN_HEIGHT;
}

/* Check if a screen coordinate is in the maximize button (2nd from right) */
static int in_max_button(const struct wm_window *w, int32_t mx, int32_t my)
{
    if (!(w->flags & WM_FLAG_DECORATED))
        return 0;
    if (w->flags & WM_FLAG_DIALOG)
        return 0;  /* dialogs have no max button */
    int32_t btn_x = w->x + (int32_t)outer_width(w) - 2 * (int32_t)WM_BTN_WIDTH;
    int32_t btn_y = w->y;
    return mx >= btn_x && mx < btn_x + (int32_t)WM_BTN_WIDTH &&
           my >= btn_y && my < btn_y + (int32_t)WM_BTN_HEIGHT;
}

/* Check if a screen coordinate is in the minimize button (3rd from right) */
static int in_min_button(const struct wm_window *w, int32_t mx, int32_t my)
{
    if (!(w->flags & WM_FLAG_DECORATED))
        return 0;
    if (w->flags & WM_FLAG_DIALOG)
        return 0;  /* dialogs have no min button */
    int32_t btn_x = w->x + (int32_t)outer_width(w) - 3 * (int32_t)WM_BTN_WIDTH;
    int32_t btn_y = w->y;
    return mx >= btn_x && mx < btn_x + (int32_t)WM_BTN_WIDTH &&
           my >= btn_y && my < btn_y + (int32_t)WM_BTN_HEIGHT;
}

/* Check if a screen coordinate is anywhere in the window (outer bounds) */
static int in_window(const struct wm_window *w, int32_t mx, int32_t my)
{
    return mx >= w->x && mx < w->x + (int32_t)outer_width(w) &&
           my >= w->y && my < w->y + (int32_t)outer_height(w);
}

/* ============================================================================
 * Lifecycle
 * ============================================================================ */

void wm_init(void)
{
    uint32_t i;

    for (i = 0; i < WM_MAX_WINDOWS; i++) {
        end_drag(&windows[i]);
        windows[i].active = 0;
        gfx_surface_destroy_ex(&windows[i].client);
        gfx_surface_destroy_ex(&windows[i].shadow.mask);
        windows[i].dragging = 0;
    }

    focused_window = -1;
    prev_buttons = 0;
    __atomic_store_n(&needs_redraw, (uint8_t)1, __ATOMIC_SEQ_CST);
    wm_ready = 1;

    /* Register the `\ObjectManager\FrameStats` info-file. Idempotent
     * against re-init in tests. The info-file registry lives in the
     * Object Manager (Phase 2) which is up by the time wm_init runs
     * in Phase 3. */
    wm_framestats_register_info_file();

    /* Lock the framebuffer console -- all text output now goes to serial only.
     * The compositor exclusively owns the back buffer from this point. */
    fb_lock_compositor();
}

/* ============================================================================
 * Window management
 * ============================================================================ */

int wm_create_window(const char *title, int32_t x, int32_t y,
                     uint32_t width, uint32_t height, uint32_t flags)
{
    uint32_t i;
    struct wm_window *w;
    int32_t max_z = -1;

    if (!wm_ready)
        return -1;

    /* Find a free slot */
    for (i = 0; i < WM_MAX_WINDOWS; i++) {
        if (!windows[i].active)
            break;
    }
    if (i >= WM_MAX_WINDOWS)
        return -1;

    w = &windows[i];

    if (gfx_surface_create_ex(&w->client, width, height)) return -1;
    gfx_clear(&w->client, WM_COLOR_CLIENT_BG);

    w->x = x;
    w->y = y;
    w->width = width;
    w->height = height;
    w->flags = flags;
    w->dragging = 0;
    {
        uint64_t cflags;
        spin_lock_irqsave(&s_close_lock, &cflags);
        s_next_window_gen++;
        if (s_next_window_gen == 0)
            s_next_window_gen = 1;
        w->generation = s_next_window_gen;
        w->closing = 0;
        w->close_requested = 0;
        w->close_req_gen = 0;
        w->active = 1;
        spin_unlock_irqrestore(&s_close_lock, cflags);
    }

    str_copy(w->title, title ? title : "Window", WM_TITLE_MAX);

    /* Place on top of all existing windows */
    {
        uint32_t j;
        for (j = 0; j < WM_MAX_WINDOWS; j++) {
            if (windows[j].active && windows[j].z_order > max_z)
                max_z = windows[j].z_order;
        }
    }
    w->z_order = max_z + 1;

    w->acrylic_dirty = 1;

    /* Auto-focus */
    wm_focus_window((int)i);

    mark_dirty();
    return (int)i;
}

/* Complete teardown for a slot already transitioned to closing=1 under
 * s_close_lock. Retires controls, surfaces, and terminal handle BEFORE
 * publishing active=0 so the handle cannot be reused mid-teardown, then
 * selects the top surviving window as the new focus target. */
static void wm_finish_destroy_slot(int handle)
{
    struct wm_window *w = &windows[handle];
    uint64_t cflags;
    uint32_t i;
    int best = -1;
    int32_t best_z = -1;

    end_drag(w);
    ctrl_destroy_all(handle);
    gfx_surface_destroy_ex(&w->client);
    gfx_surface_destroy_ex(&w->shadow.mask);
    gallery_on_window_destroyed(handle);
    terminal_on_window_destroyed(handle, w->generation);

    spin_lock_irqsave(&s_close_lock, &cflags);
    w->flags &= ~WM_FLAG_FOCUSED;
    w->active = 0;
    w->closing = 0;
    if (focused_window == handle) {
        for (i = 0; i < WM_MAX_WINDOWS; i++) {
            if (windows[i].active && !windows[i].closing &&
                windows[i].z_order > best_z) {
                best_z = windows[i].z_order;
                best = (int)i;
            }
        }
        for (i = 0; i < WM_MAX_WINDOWS; i++)
            windows[i].flags &= ~WM_FLAG_FOCUSED;
        if (best >= 0)
            windows[best].flags |= WM_FLAG_FOCUSED;
        focused_window = best;
        s_input_focus_rev++;
    }
    spin_unlock_irqrestore(&s_close_lock, cflags);

    mark_dirty();
}

void wm_destroy_window(int handle)
{
    struct wm_window *w;
    uint64_t cflags;

    if (handle < 0 || handle >= WM_MAX_WINDOWS)
        return;

    w = &windows[handle];
    spin_lock_irqsave(&s_close_lock, &cflags);
    if (!w->active || w->closing) {
        spin_unlock_irqrestore(&s_close_lock, cflags);
        return;
    }
    w->closing = 1;
    if (w->close_requested) {
        w->close_requested = 0;
        w->close_req_gen = 0;
        if (__atomic_load_n(&s_pending_close_count, __ATOMIC_RELAXED) > 0u)
            (void)__atomic_sub_fetch(&s_pending_close_count, 1u, __ATOMIC_RELEASE);
    }
    spin_unlock_irqrestore(&s_close_lock, cflags);

    wm_finish_destroy_slot(handle);
}

/* ============================================================================
 * Manipulation
 * ============================================================================ */

void wm_move_window(int handle, int32_t x, int32_t y)
{
    if (handle < 0 || handle >= WM_MAX_WINDOWS)
        return;
    if (!windows[handle].active)
        return;

    windows[handle].x = x;
    windows[handle].y = y;
    mark_dirty();
}

void wm_resize_window(int handle, uint32_t width, uint32_t height)
{
    struct wm_window *w;
    gfx_surface_t replacement;

    if (handle < 0 || handle >= WM_MAX_WINDOWS)
        return;

    w = &windows[handle];
    if (!w->active)
        return;

    if (!w->client.pixels || gfx_surface_create_ex(&replacement, width, height)) return;
    gfx_clear(&replacement, WM_COLOR_CLIENT_BG);

    /* Copy old content (limited to intersection) */
    {
        uint32_t copy_w = width < w->width ? width : w->width;
        uint32_t copy_h = height < w->height ? height : w->height;
        uint32_t row, col;
        for (row = 0; row < copy_h; row++) {
            for (col = 0; col < copy_w; col++) {
                replacement.pixels[row * width + col] = w->client.pixels[row * w->client.stride + col];
            }
        }
    }

    gfx_surface_destroy_ex(&w->client);
    gfx_surface_destroy_ex(&w->shadow.mask);
    w->client = replacement;
    w->acrylic_dirty = 1;
    w->width = width;
    w->height = height;

    mark_dirty();
}

void wm_raise_window(int handle)
{
    int32_t max_z = -1;
    uint32_t i;

    if (handle < 0 || handle >= WM_MAX_WINDOWS)
        return;
    if (!windows[handle].active)
        return;

    for (i = 0; i < WM_MAX_WINDOWS; i++) {
        if (windows[i].active && windows[i].z_order > max_z)
            max_z = windows[i].z_order;
    }

    windows[handle].z_order = max_z + 1;
    mark_dirty();
}

void wm_focus_window(int handle)
{
    uint32_t i;
    uint64_t cflags;
    int new_focus;

    spin_lock_irqsave(&s_close_lock, &cflags);
    new_focus = focused_window;
    if (handle >= 0 && handle < WM_MAX_WINDOWS &&
        windows[handle].active && !windows[handle].closing) {
        new_focus = handle;
    } else if (handle < 0) {
        new_focus = -1;
    }

    /* Remove focus from all and apply new_focus */
    for (i = 0; i < WM_MAX_WINDOWS; i++)
        windows[i].flags &= ~WM_FLAG_FOCUSED;
    if (new_focus >= 0)
        windows[new_focus].flags |= WM_FLAG_FOCUSED;

    /* Advance focus revision ONLY when the effective focused window changes so
     * clicking inside an already-focused window never drops in-flight keys. */
    if (focused_window != new_focus) {
        focused_window = new_focus;
        s_input_focus_rev++;
    }
    spin_unlock_irqrestore(&s_close_lock, cflags);

    mark_dirty();
}

/* ============================================================================
 * Client-area drawing helpers
 * ============================================================================ */

uint32_t *wm_get_framebuffer(int handle)
{
    if (handle < 0 || handle >= WM_MAX_WINDOWS)
        return (uint32_t *)0;
    if (!windows[handle].active)
        return (uint32_t *)0;
    return windows[handle].client.pixels;
}

uint32_t wm_get_client_width(int handle)
{
    if (handle < 0 || handle >= WM_MAX_WINDOWS || !windows[handle].active)
        return 0;
    return windows[handle].width;
}

uint32_t wm_get_client_height(int handle)
{
    if (handle < 0 || handle >= WM_MAX_WINDOWS || !windows[handle].active)
        return 0;
    return windows[handle].height;
}

/* ---- Introspection (desktop UI test framework section 8) ------------ */

int wm_get_window_count(void)
{
    int count = 0;
    uint32_t i;
    for (i = 0; i < WM_MAX_WINDOWS; i++)
        if (windows[i].active)
            count++;
    return count;
}

int wm_get_focused_window(void)
{
    /* focused_window is the single source of truth; the WM_FLAG_FOCUSED
     * bit is maintained in parallel for the compositor. A stale handle
     * (focused_window set but the slot is no longer active) returns -1
     * so callers never operate on a destroyed window. */
    if (focused_window < 0 || focused_window >= WM_MAX_WINDOWS)
        return -1;
    if (!windows[focused_window].active)
        return -1;
    return focused_window;
}

int wm_get_window_rect(int handle, int32_t *x, int32_t *y,
                       uint32_t *w, uint32_t *h)
{
    if (!x || !y || !w || !h)
        return -2;
    if (handle < 0 || handle >= WM_MAX_WINDOWS || !windows[handle].active)
        return -1;
    *x = windows[handle].x;
    *y = windows[handle].y;
    *w = windows[handle].width;
    *h = windows[handle].height;
    return 0;
}

/* Per-window generation-checked deferred close state (s_pending_close_count
 * and per-slot close_requested / close_req_gen under s_close_lock) declared
 * above; compositor_run() drains keyboard input via wm_needs_redraw() before
 * and after wm_handle_mouse() (both pre-render). */

/* ---- Frame timing + drop oracle (desktop UI test section 10) -------- */

/* 60 Hz frame budget in nanoseconds: 1,000,000,000 / 60 = 16,666,667.
 * Presents that complete after this budget count as late. */
#define WM_FRAME_BUDGET_NS 16666667ULL

/* Seqlock-protected stats so cross-thread readers (tests, namespace
 * pseudo-file, ETW consumers) never observe a torn snapshot while a
 * compositor / input / window-manipulation thread is mid-update.
 * Codex [H] review of section 10 required using the kernel's real
 * seqlock_t primitive (spinlock-backed writer exclusion + IRQ-safe
 * flag save/restore) instead of the prior hand-rolled counter, which
 * allowed two concurrent writers to corrupt the counter and leave
 * readers spinning on an odd sequence forever. */
static seqlock_t s_frame_lock = SEQLOCK_INIT;
static struct wm_frame_stats s_frame_stats = {0};

/* Pin the on-wire schema pinned in kernel/etw.h to the C struct size.
 * A mismatch here is a silent reader/writer ABI drift: consumers of
 * ETW_EVT_WM_FRAME_PRESENTED or the FrameStats pseudo-file would parse
 * a different byte count than the kernel writes. */
_Static_assert(sizeof(struct wm_frame_stats) == ETW_WM_FRAME_STATS_SIZE,
               "wm_frame_stats size drifted; bump ETW_WM_FRAME_STATS_LAYOUT_VERSION");

void wm_get_frame_stats(struct wm_frame_stats *out)
{
    uint64_t seq;
    if (!out)
        return;
    do {
        seq = seqlock_read_begin(&s_frame_lock);
        *out = s_frame_stats;
    } while (seqlock_read_retry(&s_frame_lock, seq));
}

/* ob_info_file callback for `\ObjectManager\FrameStats`. Snapshots the
 * current counters via wm_get_frame_stats (seqlock-coherent), then
 * memcpy-slices the requested [offset, offset+size) window into the
 * caller buffer. ob_info_file_read already enforced `offset < size`
 * and clamped `size` to not read past the declared file size, so we
 * only need to return the clamped byte count here. */
static int32_t wm_framestats_info_read(uint8_t *buf, uint32_t size,
                                       uint32_t offset)
{
    if (!buf)
        return -1;
    struct wm_frame_stats snap;
    wm_get_frame_stats(&snap);
    const uint8_t *src = (const uint8_t *)&snap;
    for (uint32_t i = 0; i < size; i++)
        buf[i] = src[offset + i];
    return (int32_t)size;
}

void wm_framestats_register_info_file(void)
{
    /* Idempotent against the KERNEL_TESTS reset path: ob_info_file
     * registration fails -1 on a duplicate name, which is how we
     * detect "already registered" without exposing another query
     * surface. A second register from a late phase therefore no-ops
     * silently, which is what a boot-phase-3 retry wants. */
    (void)ob_info_file_register("FrameStats", wm_framestats_info_read,
                                (uint32_t)sizeof(struct wm_frame_stats));
}

void wm_frame_stats_on_mark_dirty(int was_already_dirty)
{
    seqlock_write_lock(&s_frame_lock);
    s_frame_stats.frames_queued++;
    if (was_already_dirty)
        s_frame_stats.frames_dropped++;
    seqlock_write_unlock(&s_frame_lock);
}

void wm_frame_stats_on_present(uint64_t vsync_ns, uint64_t present_ns)
{
    uint64_t elapsed = (present_ns >= vsync_ns)
                       ? (present_ns - vsync_ns) : 0ULL;
    int late = (elapsed > WM_FRAME_BUDGET_NS) ? 1 : 0;
    struct wm_frame_stats snapshot;

    seqlock_write_lock(&s_frame_lock);
    s_frame_stats.frames_presented++;
    s_frame_stats.last_vsync_qpc   = vsync_ns;
    s_frame_stats.last_present_qpc = present_ns;
    if (late)
        s_frame_stats.frames_late++;
    /* Capture a stable snapshot INSIDE the writer critical section so
     * the ETW emit below operates on a coherent view of the present
     * that just completed. Codex [M] review: previously we passed
     * `&s_frame_stats` out through the unlock boundary, and
     * etw_emit_kernel_event copied it later under s_etw_lock with no
     * serialization against a concurrent mark_dirty writer, allowing
     * the WM_FRAME_PRESENTED payload to include updates from AFTER
     * the reported present. */
    snapshot = s_frame_stats;
    seqlock_write_unlock(&s_frame_lock);

    /* ETW emit: walk every running session and write a
     * WM_FRAME_PRESENTED record with the captured snapshot. No-op
     * when no session is active so the compositor hot path stays
     * under a single s_etw_lock acquire in the idle case. */
    etw_emit_wm_frame_presented(&snapshot);
}

#ifdef KERNEL_TESTS
void wm_frame_stats_reset_for_test(void)
{
    seqlock_write_lock(&s_frame_lock);
    s_frame_stats.frames_presented  = 0;
    s_frame_stats.frames_queued     = 0;
    s_frame_stats.frames_late       = 0;
    s_frame_stats.frames_dropped    = 0;
    s_frame_stats.last_vsync_qpc    = 0;
    s_frame_stats.last_present_qpc  = 0;
    seqlock_write_unlock(&s_frame_lock);
}
#endif

uint32_t wm_get_window_generation(int handle)
{
    uint64_t cflags;
    uint32_t gen = 0;

    if (handle < 0 || handle >= WM_MAX_WINDOWS)
        return 0;
    spin_lock_irqsave(&s_close_lock, &cflags);
    if (windows[handle].active && !windows[handle].closing)
        gen = windows[handle].generation;
    spin_unlock_irqrestore(&s_close_lock, cflags);
    return gen;
}

void wm_bump_input_focus_rev(void)
{
    uint64_t cflags;

    spin_lock_irqsave(&s_close_lock, &cflags);
    s_input_focus_rev++;
    spin_unlock_irqrestore(&s_close_lock, cflags);
}

void wm_snapshot_focused_target(int32_t *out_handle, uint32_t *out_gen,
                                uint32_t *out_focus_rev)
{
    uint64_t cflags;
    int32_t h = -1;
    uint32_t gen = 0;
    uint32_t rev;

    spin_lock_irqsave(&s_close_lock, &cflags);
    if (focused_window >= 0 && focused_window < WM_MAX_WINDOWS &&
        windows[focused_window].active && !windows[focused_window].closing) {
        h = (int32_t)focused_window;
        gen = windows[focused_window].generation;
    }
    rev = s_input_focus_rev;
    spin_unlock_irqrestore(&s_close_lock, cflags);

    if (out_handle) *out_handle = h;
    if (out_gen) *out_gen = gen;
    if (out_focus_rev) *out_focus_rev = rev;
}

static void wm_close_window_if_gen(int handle, uint32_t gen)
{
    uint64_t cflags;

    if (handle < 0 || handle >= WM_MAX_WINDOWS || gen == 0u)
        return;

    spin_lock_irqsave(&s_close_lock, &cflags);
    if (windows[handle].active && !windows[handle].closing &&
        windows[handle].generation == gen) {
        if (!windows[handle].close_requested) {
            windows[handle].close_requested = 1;
            (void)__atomic_add_fetch(&s_pending_close_count, 1u, __ATOMIC_RELEASE);
        }
        windows[handle].close_req_gen = gen;
    }
    spin_unlock_irqrestore(&s_close_lock, cflags);
}

void wm_close_focused_window(void)
{
    /* IRQ-safe enqueue: record per-window (close_requested, close_req_gen)
     * under s_close_lock so duplicate Alt+F4 presses for the same window
     * coalesce cleanly while distinct targets never overwrite each other. */
    uint64_t cflags;
    int h;

    spin_lock_irqsave(&s_close_lock, &cflags);
    h = focused_window;
    if (h >= 0 && h < WM_MAX_WINDOWS && windows[h].active && !windows[h].closing) {
        if (!windows[h].close_requested) {
            windows[h].close_requested = 1;
            (void)__atomic_add_fetch(&s_pending_close_count, 1u, __ATOMIC_RELEASE);
        }
        windows[h].close_req_gen = windows[h].generation;
    }
    spin_unlock_irqrestore(&s_close_lock, cflags);
}

int wm_process_pending_closes(void)
{
    uint32_t i;
    int destroyed = 0;

    /* Fast path: avoid 32 lock acquisitions per frame when no close is pending. */
    if (__atomic_load_n(&s_pending_close_count, __ATOMIC_ACQUIRE) == 0u)
        return 0;

    /* Drain all per-window pending close requests. Atomically validate each
     * window's generation and transition to closing=1 under s_close_lock so
     * no concurrent lifecycle caller can reuse the slot mid-teardown. */
    for (i = 0; i < WM_MAX_WINDOWS; i++) {
        uint64_t cflags;
        int claimed = 0;

        if (__atomic_load_n(&s_pending_close_count, __ATOMIC_ACQUIRE) == 0u)
            break;

        spin_lock_irqsave(&s_close_lock, &cflags);
        if (windows[i].close_requested) {
            uint32_t req_gen = windows[i].close_req_gen;
            windows[i].close_requested = 0;
            windows[i].close_req_gen = 0;
            if (__atomic_load_n(&s_pending_close_count, __ATOMIC_RELAXED) > 0u)
                (void)__atomic_sub_fetch(&s_pending_close_count, 1u, __ATOMIC_RELEASE);
            if (windows[i].active && !windows[i].closing &&
                windows[i].generation == req_gen) {
                windows[i].closing = 1;
                claimed = 1;
            }
        }
        spin_unlock_irqrestore(&s_close_lock, cflags);

        if (claimed) {
            wm_finish_destroy_slot((int)i);
            destroyed++;
        }
    }
    return destroyed;
}

/* ---- Unified key event dispatch pipeline ---- */

static inline uint64_t wm_read_rflags(void)
{
    uint64_t r;
    __asm__ volatile("pushfq; popq %0" : "=r"(r) :: "memory");
    return r;
}

static int input_dispatch_tryacquire(void)
{
    return (__atomic_exchange_n(&s_dispatch_busy, 1u, __ATOMIC_ACQUIRE) == 0u) ? 1 : 0;
}

static void input_dispatch_acquire(void)
{
    while (!input_dispatch_tryacquire()) {
        if ((wm_read_rflags() & (1ULL << 9)) != 0ULL)
            yield();
        else
            __asm__ volatile("pause" ::: "memory");
    }
}

static void input_dispatch_release(void)
{
    __atomic_store_n(&s_dispatch_busy, 0u, __ATOMIC_RELEASE);
}

void input_set_live_desktop(int live)
{
    input_dispatch_acquire();
    __atomic_store_n(&s_live_desktop, live ? 1u : 0u, __ATOMIC_RELEASE);
    input_dispatch_release();
}

int input_is_live_desktop(void)
{
    return (int)__atomic_load_n(&s_live_desktop, __ATOMIC_ACQUIRE);
}

void input_set_hotkey_handler(input_hotkey_fn fn)
{
    __atomic_store_n(&s_hotkey_handler, fn, __ATOMIC_RELEASE);
}

static int wm_deliver_terminal_char(char c, uint8_t *inout_reserved,
                                    uint64_t damage_seq)
{
    if (inout_reserved && *inout_reserved) {
        uint8_t res = *inout_reserved;
        int rc = input_deliver_terminal_char_reserved(c, res, damage_seq);
        *inout_reserved = 0u;
        return rc;
    }
    return terminal_key_input(c);
}

static int wm_deliver_console_char(char c, uint8_t *inout_reserved,
                                   uint64_t damage_seq)
{
    if (inout_reserved && *inout_reserved) {
        uint8_t res = *inout_reserved;
        int rc = input_deliver_console_char_reserved(c, res, damage_seq);
        *inout_reserved = 0u;
        return rc;
    }
    return keyboard_console_push(c);
}

static int input_dispatch_core(struct key_event ev,
                               uint8_t has_target,
                               uint8_t captured_live,
                               uint8_t *inout_reserved,
                               int32_t target_window,
                               uint32_t target_gen,
                               uint32_t target_focus_rev,
                               uint32_t target_term_session_gen,
                               uint64_t damage_seq)
{
    input_hotkey_fn hk;
    int32_t focused = -1;
    uint32_t focused_gen = 0;
    uint32_t cur_focus_rev = 0;
    uint8_t live = __atomic_load_n(&s_live_desktop, __ATOMIC_ACQUIRE);
    uint8_t event_live = has_target ? captured_live : live;
    char ctrl_char = ev.ascii;

    /* Preserve extended Delete (PS/2 E0 53 / USB 0x4C) as ascii=0 so Command
     * Prompt never mistakes Delete for Backspace (0x7F); translate it to 0x7F
     * ONLY for ctrl_handle_key() textbox mid-string deletion. */
    if (ev.pressed && ev.extended && ev.scancode == 0x53u && ctrl_char == 0)
        ctrl_char = (char)0x7F;

    /* Stage 1: Global hotkeys (extensible hook for section 4 + built-in
     * Alt+F4 and Ctrl+C for direct/synthetic callers). */
    hk = __atomic_load_n(&s_hotkey_handler, __ATOMIC_ACQUIRE);
    if (hk && hk(&ev))
        return 1;

    if (ev.pressed && !ev.extended && (ev.modifiers & MOD_ALT) &&
        ev.scancode == 0x3Eu) {
        if (has_target)
            wm_close_window_if_gen((int)target_window, target_gen);
        else
            wm_close_focused_window();
        return 1;
    }

    if (ev.pressed && ev.ascii == 3) {
        uint32_t fg_pgid = 0u;
        if (!has_target && pgroup_foreground_snapshot(&fg_pgid)) {
            signal_send_group(fg_pgid, SIGINT);
            return 1;
        }
        /* No foreground process group (or queued cancellation event from PS/2
         * or HID): fall through to normal focused-terminal / console routing
         * so cmd.exe's readline() receives 0x03 in FIFO order without leaking
         * to unrelated focused application controls. */
    }

    wm_snapshot_focused_target(&focused, &focused_gen, &cur_focus_rev);

    if (event_live) {
        /* Live desktop: never let a queued key cross a window focus, control
         * focus, or textbox caret transition, or leak when no window has focus
         * (except degraded boot console fallback when boot terminal_open()
         * failed while a live shell is running). Reject stale targets before
         * any fallback or control lookup. */
        if (has_target) {
            if (focused != target_window ||
                focused_gen != target_gen || cur_focus_rev != target_focus_rev)
                return 0;
        }
        if (focused < 0) {
            if (ev.pressed && ev.ascii != 0 && terminal_needs_console_fallback()) {
                if (has_target &&
                    target_term_session_gen != terminal_get_input_session_gen())
                    return 0;
                return wm_deliver_console_char(ev.ascii, inout_reserved, damage_seq);
            }
            return 0;
        }

        if (ev.pressed && ctrl_char != 0 && ctrl_handle_key(focused, ctrl_char))
            return 1;

        if (terminal_matches_window(focused, focused_gen)) {
            if (has_target &&
                target_term_session_gen != terminal_get_input_session_gen())
                return 0;
            if (ev.pressed && ev.ascii != 0)
                return wm_deliver_terminal_char(ev.ascii, inout_reserved, damage_seq);
            return 0;
        }

        if (ev.pressed && ev.ascii != 0 && terminal_needs_console_fallback() &&
            !ctrl_has_focused_control(focused)) {
            if (has_target &&
                target_term_session_gen != terminal_get_input_session_gen())
                return 0;
            return wm_deliver_console_char(ev.ascii, inout_reserved, damage_seq);
        }
        return 0;
    }

    /* Non-live-desktop mode (or queued boot events captured before live
     * compositor takeover): capture-time reserved shell characters route
     * directly to their validated downstream shell destination without being
     * intercepted by a control focused after capture; unreserved events allow
     * a focused control to consume printable/delete input if present. */
    if (!(inout_reserved && *inout_reserved) &&
        focused >= 0 && ev.pressed && ctrl_char != 0 &&
        ctrl_handle_key(focused, ctrl_char))
        return 1;

    if (ev.pressed && ev.ascii != 0) {
        if (has_target &&
            target_term_session_gen != terminal_get_input_session_gen())
            return 0;
        if (terminal_is_open())
            return wm_deliver_terminal_char(ev.ascii, inout_reserved, damage_seq);
        return wm_deliver_console_char(ev.ascii, inout_reserved, damage_seq);
    }

    return 0;
}

int input_dispatch(struct key_event ev)
{
    int rc;

    input_dispatch_acquire();
    rc = input_dispatch_core(ev, 0u, 0u, (uint8_t *)0, -1, 0u, 0u, 0u, 0u);
    input_dispatch_release();
    return rc;
}

static int input_drain_key_events_locked(void)
{
    struct key_event ev;
    uint8_t has_target = 0;
    uint8_t captured_live = 0;
    uint8_t counts_as_shell_char = 0;
    int32_t target_window = -1;
    uint32_t target_gen = 0;
    uint32_t target_focus_rev = 0;
    uint32_t target_term_session_gen = 0;
    uint64_t damage_seq = 0;
    uint32_t budget = KEY_EVENT_QUEUE_SIZE;
    int count = 0;

    /* Bound each drain batch to KEY_EVENT_QUEUE_SIZE so a concurrent producer
     * cannot starve the compositor or shell consumer indefinitely. Pop before
     * dispatching, and retire shell capacity reservations atomically with
     * downstream ring insertion (or here if dropped without delivery). */
    while (budget-- > 0u &&
           input_pop_key_event_targeted(&ev, &has_target, &captured_live,
                                        &counts_as_shell_char,
                                        &target_window, &target_gen,
                                        &target_focus_rev,
                                        &target_term_session_gen,
                                        &damage_seq)) {
        (void)input_dispatch_core(ev, has_target, captured_live,
                                  &counts_as_shell_char,
                                  target_window, target_gen,
                                  target_focus_rev, target_term_session_gen,
                                  damage_seq);
        if (counts_as_shell_char)
            input_release_shell_char_reservation(counts_as_shell_char, damage_seq);
        count++;
    }
    return count;
}

int input_drain_key_events(void)
{
    int count;

    /* Serialize consumer pop + dispatch without masking or altering IF; only
     * leaf queue/focus/ring locks mask IRQs briefly. */
    input_dispatch_acquire();
    count = input_drain_key_events_locked();
    input_dispatch_release();
    return count;
}

int input_try_drain_key_events(void)
{
    int count;

    if (!input_dispatch_tryacquire())
        return -1;
    count = input_drain_key_events_locked();
    input_dispatch_release();
    return count;
}

#ifdef KERNEL_TESTS
void input_test_set_dispatch_busy(int busy)
{
    __atomic_store_n(&s_dispatch_busy, busy ? 1 : 0, __ATOMIC_RELEASE);
}
#endif

int input_drain_key_events_on_demand(void)
{
    int count = 0;

    /* Fast path: when live compositor owns dispatch, return immediately
     * without touching s_dispatch_busy or altering incoming IF (e.g. INT 0x80). */
    if (__atomic_load_n(&s_live_desktop, __ATOMIC_ACQUIRE))
        return 0;

    /* If entered with IF clear (e.g. INT 0x80 SYS_READ) and another consumer
     * is already draining (possibly preempted on this CPU), use non-blocking
     * trylock so we can never deadlock or alter IF. */
    if ((wm_read_rflags() & (1ULL << 9)) == 0ULL) {
        if (!input_dispatch_tryacquire())
            return 0;
    } else {
        input_dispatch_acquire();
    }

    if (!__atomic_load_n(&s_live_desktop, __ATOMIC_ACQUIRE))
        count = input_drain_key_events_locked();
    input_dispatch_release();
    return count;
}

#ifdef KERNEL_TESTS
/* Use actual client storage in the pre-desktop test phase. */
int wm_test_create_window(uint32_t width, uint32_t height)
{
    uint8_t saved = wm_ready;
    wm_ready = 1;
    int handle = wm_create_window("test", 0, 0, width, height,
                                  WM_FLAG_VISIBLE | WM_FLAG_DECORATED | WM_FLAG_MOVABLE);
    wm_ready = saved;
    return handle;
}

void wm_test_reset(void)
{
    uint32_t i;
    for (i = 0; i < WM_MAX_WINDOWS; i++) {
        end_drag(&windows[i]);
        ctrl_destroy_all((int)i);
        windows[i].active = 0;
        windows[i].closing = 0;
        windows[i].close_requested = 0;
        windows[i].close_req_gen = 0;
        gfx_surface_destroy_ex(&windows[i].client);
        gfx_surface_destroy_ex(&windows[i].shadow.mask);
        windows[i].flags = 0;
        windows[i].x = 0;
        windows[i].y = 0;
        windows[i].width = 0;
        windows[i].height = 0;
        windows[i].z_order = 0;
        windows[i].dragging = 0;
    }
    focused_window = -1;
    __atomic_store_n(&s_pending_close_count, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&s_live_desktop, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&s_hotkey_handler, (input_hotkey_fn)0, __ATOMIC_RELEASE);
}

int wm_test_install_window(int32_t x, int32_t y, uint32_t w, uint32_t h)
{
    uint32_t i;
    for (i = 0; i < WM_MAX_WINDOWS; i++) {
        if (!windows[i].active && !windows[i].closing) {
            uint64_t cflags;
            windows[i].x = x;
            windows[i].y = y;
            windows[i].width = w;
            windows[i].height = h;
            gfx_surface_destroy_ex(&windows[i].client);
            gfx_surface_destroy_ex(&windows[i].shadow.mask);
            windows[i].flags = WM_FLAG_VISIBLE | WM_FLAG_DECORATED;
            windows[i].z_order = (int32_t)i;
            windows[i].dragging = 0;
            spin_lock_irqsave(&s_close_lock, &cflags);
            s_next_window_gen++;
            if (s_next_window_gen == 0)
                s_next_window_gen = 1;
            windows[i].generation = s_next_window_gen;
            windows[i].closing = 0;
            windows[i].close_requested = 0;
            windows[i].close_req_gen = 0;
            windows[i].active = 1;
            spin_unlock_irqrestore(&s_close_lock, cflags);
            return (int)i;
        }
    }
    return -1;
}

void wm_test_set_client_surface(int handle, uint32_t *pixels,
                                uint32_t width, uint32_t height,
                                uint32_t stride)
{
    if (handle < 0 || handle >= WM_MAX_WINDOWS || !windows[handle].active)
        return;
    gfx_surface_destroy_ex(&windows[handle].client);
    if (pixels) {
        gfx_surface_init(&windows[handle].client, pixels, width, height, stride);
    }
}

void wm_test_set_dragging(int handle, int dragging)
{
    if (handle < 0 || handle >= WM_MAX_WINDOWS || !windows[handle].active)
        return;
    if (dragging) {
        windows[handle].dragging = 1;
        drag_active = 1;
    } else {
        end_drag(&windows[handle]);
    }
}

void wm_test_clear_dirty(void)
{
    __atomic_store_n(&needs_redraw, (uint8_t)0, __ATOMIC_SEQ_CST);
}

void wm_test_set_focused(int handle)
{
    uint32_t i;
    uint64_t cflags;
    spin_lock_irqsave(&s_close_lock, &cflags);
    if (handle < 0 || handle >= WM_MAX_WINDOWS ||
        !windows[handle].active || windows[handle].closing) {
        spin_unlock_irqrestore(&s_close_lock, cflags);
        return;
    }
    for (i = 0; i < WM_MAX_WINDOWS; i++)
        windows[i].flags &= ~WM_FLAG_FOCUSED;
    windows[handle].flags |= WM_FLAG_FOCUSED;
    if (focused_window != handle) {
        focused_window = handle;
        s_input_focus_rev++;
    }
    spin_unlock_irqrestore(&s_close_lock, cflags);
}

void wm_test_set_pending_close(int handle, uint32_t gen)
{
    uint64_t cflags;
    if (handle < 0 || handle >= WM_MAX_WINDOWS)
        return;
    spin_lock_irqsave(&s_close_lock, &cflags);
    if (!windows[handle].close_requested) {
        windows[handle].close_requested = 1;
        (void)__atomic_add_fetch(&s_pending_close_count, 1u, __ATOMIC_RELEASE);
    }
    windows[handle].close_req_gen = gen;
    spin_unlock_irqrestore(&s_close_lock, cflags);
}
#endif

void wm_put_pixel(int handle, uint32_t x, uint32_t y, uint32_t color)
{
    struct wm_window *w;

    if (handle < 0 || handle >= WM_MAX_WINDOWS)
        return;
    w = &windows[handle];
    if (!w->active || !w->client.pixels ||
        x >= w->width || y >= w->height ||
        x >= w->client.width || y >= w->client.height)
        return;

    w->client.pixels[y * w->client.stride + x] = color;
}

void wm_fill_rect(int handle, uint32_t x, uint32_t y,
                  uint32_t w_size, uint32_t h_size, uint32_t color)
{
    struct wm_window *win;
    uint32_t row, col;
    uint32_t x1, y1;
    uint32_t max_w, max_h;

    if (handle < 0 || handle >= WM_MAX_WINDOWS)
        return;
    win = &windows[handle];
    if (!win->active || !win->client.pixels)
        return;

    max_w = (win->width < win->client.width) ? win->width : win->client.width;
    max_h = (win->height < win->client.height) ? win->height : win->client.height;
    x1 = (x + w_size > max_w) ? max_w : x + w_size;
    y1 = (y + h_size > max_h) ? max_h : y + h_size;

    for (row = y; row < y1; row++) {
        for (col = x; col < x1; col++) {
            win->client.pixels[row * win->client.stride + col] = color;
        }
    }
}

/* ============================================================================
 * Compositing
 * ============================================================================ */

/* Draw the title bar and border decorations directly to the screen fb.
 * Windows 11 style: rounded corners, centered title,
 * right-aligned flat caption buttons (minimize, maximize, close).
 *
 * Rendering order matters:
 *   1. Shadow (behind everything)
 *   2. Border fill (full rounded rect in border color)
 *   3. Body fill (inset 1px -- covers interior, leaves 1px border visible)
 *   4. Title bar (painted over top portion of body)
 *   5. Title text
 *   6. Caption buttons
 *
 * NOTE: gfx_fill_rounded_rect requires alpha 0xFF to hit the opaque fast
 * path.  Alpha 0x00 is treated as fully transparent and renders nothing.
 * fb_put_pixel/fb_fill_rect write directly (no alpha check).
 */
static void draw_decorations(struct wm_window *w)
{
    gfx_surface_t scr;
    uint32_t ow = outer_width(w);
    uint32_t oh = outer_height(w);
    int focused = (w->flags & WM_FLAG_FOCUSED) != 0;

    /* Safety: skip if window position is off-screen */
    if (w->x < -2 || w->y < -2)
        return;

    gfx_surface_init(&scr, fb_get_backbuffer(),
                     fb_get_width(), fb_get_height(), fb_get_stride());

    /* ---- 1. Drop shadow ---- */
    gfx_cached_shadow(&w->shadow, &scr, w->x, w->y,
                    ow, oh,
                    focused ? 10 : 5,
                    WM_CORNER_RADIUS,
                    0, focused ? 3 : 2,
                    focused ? 0x78000000 : 0x40000000);

    /* ---- 2. Border (filled rounded rect in border color) ----
     * gfx_draw_rounded_rect is broken (it does a full fill), so we draw
     * the border as a filled rounded rect and let the body fill erase
     * the interior, leaving a 1px border visible at the edges. */
    {
        uint32_t border_color = focused ? WM_COLOR_BORDER_ACTIVE
                                        : WM_COLOR_BORDER_INACTIVE;
        gfx_fill_rounded_rect(&scr,
                              (uint32_t)w->x, (uint32_t)w->y,
                              ow, oh,
                              WM_CORNER_RADIUS, border_color);
    }

    /* ---- 3. Body fill (inset 1px from border) ----
     * Solid CLIENT_BG for all windows (including dialogs). */
    if (ow > 2 && oh > 2) {
        uint32_t inner_r = (WM_CORNER_RADIUS > 1) ? WM_CORNER_RADIUS - 1 : 0;
        gfx_fill_rounded_rect(&scr,
                              (uint32_t)(w->x + 1), (uint32_t)(w->y + 1),
                              ow - 2, oh - 2,
                              inner_r, WM_COLOR_CLIENT_BG);
    }

    /* ---- 4. Title bar -- Win11-style Mica ----
     *
     * Active:   wallpaper sample → 50% desaturate → scale luminance to 38.
     *           Proportional scaling preserves the hue while guaranteeing
     *           the bar is always dark and the tint is always visible.
     *
     * Inactive: flat neutral gray (WM_COLOR_TITLEBAR_INACTIVE), no Mica.
     *           Always lighter than the active bar -- no wallpaper tint.
     */
    {
        uint32_t inner_r = (WM_CORNER_RADIUS > 1) ? WM_CORNER_RADIUS - 1 : 0;
        uint32_t tb_color;

        /* Cache the desaturated wallpaper sample (shared across focus states,
         * resampled when window moves or wallpaper changes). */
        if (w->mica_color == 0 || w->acrylic_dirty) {
            gfx_surface_t wp;
            if (desktop_get_wallpaper_surface(&wp) == 0) {
                int32_t cx = w->x + (int32_t)(ow / 2);
                int32_t cy = w->y + (int32_t)(WM_TITLEBAR_HEIGHT / 2);
                uint32_t sr = 0, sg = 0, sb = 0, cnt = 0;
                int32_t offsets[] = { -60, -30, 0, 30, 60 };
                uint32_t oi;
                for (oi = 0; oi < 5; oi++) {
                    int32_t sx = cx + offsets[oi];
                    if (sx >= 0 && (uint32_t)sx < wp.width &&
                        cy >= 0 && (uint32_t)cy < wp.height) {
                        uint32_t px = wp.pixels[(uint32_t)cy * wp.stride + (uint32_t)sx];
                        sr += (px >> 16) & 0xFF;
                        sg += (px >>  8) & 0xFF;
                        sb +=  px        & 0xFF;
                        cnt++;
                    }
                }
                if (cnt > 0) {
                    sr /= cnt; sg /= cnt; sb /= cnt;
                    /* 65% desaturation -- 35% of original hue preserved */
                    uint32_t gray = (77 * sr + 150 * sg + 29 * sb) >> 8;
                    sr = (sr * 89 + gray * 166) / 255;
                    sg = (sg * 89 + gray * 166) / 255;
                    sb = (sb * 89 + gray * 166) / 255;
                    ((struct wm_window *)w)->mica_color =
                        0xFF000000 | (sr << 16) | (sg << 8) | sb;
                }
            }
            if (w->mica_color == 0)
                ((struct wm_window *)w)->mica_color = 0xFF262626;
            ((struct wm_window *)w)->acrylic_dirty = 0;
        }

        if (focused) {
            /* Active: scale mica sample to fixed dark luminance.
             * Proportional scaling preserves hue ratios (the tint)
             * while clamping brightness so the bar is always darker
             * than the inactive bar and the tint is always visible. */
            uint32_t mr = (w->mica_color >> 16) & 0xFF;
            uint32_t mg = (w->mica_color >>  8) & 0xFF;
            uint32_t mb =  w->mica_color        & 0xFF;
            uint32_t lum = (77 * mr + 150 * mg + 29 * mb) >> 8;
            uint32_t target = 20;   /* near-black, subtle tint */

            if (lum > 5) {
                mr = mr * target / lum;
                mg = mg * target / lum;
                mb = mb * target / lum;
                if (mr > 255) mr = 255;
                if (mg > 255) mg = 255;
                if (mb > 255) mb = 255;
            } else {
                /* Near-black wallpaper -- neutral dark fallback */
                mr = mg = mb = target;
            }
            tb_color = 0xFF000000 | (mr << 16) | (mg << 8) | mb;
        } else {
            /* Inactive: flat neutral gray, no wallpaper tint.
             * Always lighter than the active Mica bar. */
            tb_color = WM_COLOR_TITLEBAR_INACTIVE;
        }

        /* Rounded rect for the top corners */
        gfx_fill_rounded_rect(&scr,
                              (uint32_t)(w->x + 1), (uint32_t)(w->y + 1),
                              ow - 2, WM_TITLEBAR_HEIGHT - 1,
                              inner_r, tb_color);
        /* Flat rect below the corners to fill the rest of the title bar */
        if (WM_TITLEBAR_HEIGHT > WM_CORNER_RADIUS) {
            gfx_fill_rect(&scr,
                          (uint32_t)(w->x + 1),
                          (uint32_t)(w->y + 1 + (int32_t)inner_r),
                          ow - 2, WM_TITLEBAR_HEIGHT - 1 - inner_r,
                          tb_color);
        }
    }

    /* ---- 5. Centered title text ---- */
    {
        ttf_font_t *tf = ttf_get(FONT_UI_BOLD, 14);
        if (tf) {
            uint32_t title_color = focused ? WM_COLOR_TITLE_TEXT
                                           : WM_COLOR_TITLE_INACTIVE;
            int32_t tw = ttf_measure_width(tf, w->title);
            int32_t tx = w->x + ((int32_t)ow - tw) / 2;
            /* Don't overlap buttons -- dialogs have 1 button, normal have 3 */
            int32_t num_btns = (w->flags & WM_FLAG_DIALOG) ? 1 : 3;
            int32_t max_x = w->x + (int32_t)ow - num_btns * (int32_t)WM_BTN_WIDTH - 4;
            if (tx + tw > max_x)
                tx = max_x - tw;
            if (tx < w->x + 12)
                tx = w->x + 12;
            int32_t ty = w->y + ((int32_t)WM_TITLEBAR_HEIGHT - 14) / 2;
            ttf_draw_string(&scr, tf, tx, ty, w->title, title_color);
        }
    }

    /* ---- 6. Caption buttons (right-aligned: −, □, ×) ---- */
    {
        int32_t btn_y = w->y;
        int32_t btn_h = (int32_t)WM_BTN_HEIGHT;
        uint32_t glyph_color = focused ? WM_COLOR_BTN_GLYPH
                                        : WM_COLOR_BTN_GLYPH_DIM;

        /* Close button (rightmost) -- flat rect, red hover */
        {
            int32_t bx = w->x + (int32_t)ow - (int32_t)WM_BTN_WIDTH;

            if (w->close_hover) {
                /* Rounded rect for entire button, then square off all
                 * corners except top-right to match window chrome shape */
                gfx_fill_rounded_rect(&scr, (uint32_t)bx, (uint32_t)btn_y,
                                      WM_BTN_WIDTH, (uint32_t)btn_h,
                                      WM_CORNER_RADIUS, WM_COLOR_CLOSE_HOVER_BG);
                /* Square off left side (covers top-left + bottom-left corners) */
                gfx_fill_rect(&scr, (uint32_t)bx, (uint32_t)btn_y,
                              WM_CORNER_RADIUS, (uint32_t)btn_h,
                              WM_COLOR_CLOSE_HOVER_BG);
                /* Square off bottom-right corner */
                gfx_fill_rect(&scr, (uint32_t)(bx + (int32_t)WM_BTN_WIDTH - (int32_t)WM_CORNER_RADIUS),
                              (uint32_t)(btn_y + btn_h - (int32_t)WM_CORNER_RADIUS),
                              WM_CORNER_RADIUS, WM_CORNER_RADIUS,
                              WM_COLOR_CLOSE_HOVER_BG);
                glyph_color = 0xFFFFFFFF;
            }

            /* × glyph */
            {
                int32_t cx = bx + ((int32_t)WM_BTN_WIDTH - 10) / 2;
                int32_t cy = btn_y + (btn_h - 10) / 2;
                gfx_draw_line(&scr, cx, cy, cx + 9, cy + 9, 1, glyph_color);
                gfx_draw_line(&scr, cx + 9, cy, cx, cy + 9, 1, glyph_color);
            }
        }

        glyph_color = focused ? WM_COLOR_BTN_GLYPH : WM_COLOR_BTN_GLYPH_DIM;

        /* Maximize button -- skip for dialogs */
        if (!(w->flags & WM_FLAG_DIALOG)) {
            int32_t bx = w->x + (int32_t)ow - 2 * (int32_t)WM_BTN_WIDTH;

            if (w->max_hover) {
                gfx_fill_rect_alpha(&scr, (uint32_t)bx, (uint32_t)btn_y,
                                    WM_BTN_WIDTH, (uint32_t)btn_h,
                                    WM_COLOR_BTN_HOVER_BG);
            }

            /* □ glyph */
            {
                int32_t cx = bx + ((int32_t)WM_BTN_WIDTH - 10) / 2;
                int32_t cy = btn_y + (btn_h - 10) / 2;
                gfx_draw_line(&scr, cx, cy, cx + 9, cy, 1, glyph_color);
                gfx_draw_line(&scr, cx, cy + 9, cx + 9, cy + 9, 1, glyph_color);
                gfx_draw_line(&scr, cx, cy, cx, cy + 9, 1, glyph_color);
                gfx_draw_line(&scr, cx + 9, cy, cx + 9, cy + 9, 1, glyph_color);
            }
        }

        /* Minimize button -- skip for dialogs */
        if (!(w->flags & WM_FLAG_DIALOG)) {
            int32_t bx = w->x + (int32_t)ow - 3 * (int32_t)WM_BTN_WIDTH;

            if (w->min_hover) {
                gfx_fill_rect_alpha(&scr, (uint32_t)bx, (uint32_t)btn_y,
                                    WM_BTN_WIDTH, (uint32_t)btn_h,
                                    WM_COLOR_BTN_HOVER_BG);
            }

            /* − glyph */
            {
                int32_t cx = bx + ((int32_t)WM_BTN_WIDTH - 10) / 2;
                int32_t cy = btn_y + btn_h / 2;
                gfx_draw_line(&scr, cx, cy, cx + 9, cy, 1, glyph_color);
            }
        }
    }
}

/* Blit a window's client-area framebuffer to the screen */
static void blit_client(const struct wm_window *w)
{
    int32_t cx = client_x(w);
    int32_t cy = client_y(w);
    uint32_t blit_h = w->height;

    /* Safety: skip if client area starts at negative coordinates */
    if (cx < 0 || cy < 0)
        return;

    /* For decorated windows, reduce blit height by the corner radius
     * so the pre-drawn rounded decoration corners at the bottom are
     * not overwritten by the flat rectangular client blit. */
    if ((w->flags & WM_FLAG_DECORATED) && blit_h > WM_CORNER_RADIUS)
        blit_h -= WM_CORNER_RADIUS;

    /* Use fb_blit for fast row-level copy */
    fb_blit((uint32_t)cx, (uint32_t)cy,
            w->client.pixels, w->width, blit_h, w->client.stride);
}

/* Sort order for compositing -- sort active windows by z_order, ascending */
static void get_sorted_order(int *order, int *count)
{
    int n = 0;
    uint32_t i;
    int j, k;

    /* Collect active window indices */
    for (i = 0; i < WM_MAX_WINDOWS; i++) {
        if (windows[i].active && (windows[i].flags & WM_FLAG_VISIBLE))
            order[n++] = (int)i;
    }

    /* Insertion sort by z_order */
    for (j = 1; j < n; j++) {
        int key = order[j];
        int32_t key_z = windows[key].z_order;
        k = j - 1;
        while (k >= 0 && windows[order[k]].z_order > key_z) {
            order[k + 1] = order[k];
            k--;
        }
        order[k + 1] = key;
    }

    *count = n;
}

void wm_composite(void)
{
    int order[WM_MAX_WINDOWS];
    int count = 0;
    int i;

    if (!wm_ready)
        return;

    /* Only redraw if something changed. Atomic exchange(0) atomically
     * reads the prior dirty state and clears it, so a concurrent
     * wm_mark_dirty() on another CPU cannot have its new mark
     * clobbered by a delayed `needs_redraw = 0` store. Codex [H]
     * review: the prior volatile read + distinct store allowed
     * mark-vs-clear races to silently drop a repaint request. */
    if (!__atomic_exchange_n(&needs_redraw, (uint8_t)0, __ATOMIC_SEQ_CST))
        return;

    /* Get sorted windows (bottom to top) */
    get_sorted_order(order, &count);

    /* ---- Always full redraw ----
     * Repaint the entire screen every frame.  VBE page flipping ensures
     * tear-free presentation (the host display never reads a half-drawn
     * frame).  This avoids all the subtle edge cases of partial repaints
     * (wallpaper bleed-through, cursor residue, z-order overlap misses). */

    /* Draw desktop wallpaper (or fallback gradient) */
    desktop_draw_wallpaper();

    /* Draw desktop icons (Computer, Recycle Bin, Control Deck) */
    desktop_draw_icons();

    /* Paint each window (painter's algorithm -- back to front) */
    for (i = 0; i < count; i++) {
        struct wm_window *w = &windows[order[i]];

        if (w->flags & WM_FLAG_DECORATED)
            draw_decorations(w);

        blit_client(w);

        /* Repair side borders after blit_client.
         * blit_client clips bottom rows so bottom corners are already
         * preserved from draw_decorations.  Just repair the side borders
         * which blit_client may have partially overwritten. */
        if (w->flags & WM_FLAG_DECORATED) {
            uint32_t ow2 = outer_width(w);
            int focused2 = (w->flags & WM_FLAG_FOCUSED) != 0;
            uint32_t bc = focused2 ? WM_COLOR_BORDER_ACTIVE
                                   : WM_COLOR_BORDER_INACTIVE;
            /* Left border (client area portion) */
            fb_fill_rect((uint32_t)w->x,
                         (uint32_t)(w->y + (int32_t)WM_TITLEBAR_HEIGHT),
                         1, w->height - WM_CORNER_RADIUS + WM_BORDER_WIDTH, bc);
            /* Right border (client area portion) */
            fb_fill_rect((uint32_t)(w->x + (int32_t)ow2 - 1),
                         (uint32_t)(w->y + (int32_t)WM_TITLEBAR_HEIGHT),
                         1, w->height - WM_CORNER_RADIUS + WM_BORDER_WIDTH, bc);
        }
    }

    /* Draw taskbar on top of everything */
    desktop_draw_taskbar();

    /* Draw start menu if open (overlays taskbar) */
    desktop_draw_start_menu();
}

/* ============================================================================
 * Input dispatching
 * ============================================================================ */

int wm_window_at(int32_t x, int32_t y)
{
    int order[WM_MAX_WINDOWS];
    int count = 0;
    int i;

    get_sorted_order(order, &count);

    /* Search from top to bottom (highest z-order first) */
    for (i = count - 1; i >= 0; i--) {
        if (in_window(&windows[order[i]], x, y))
            return order[i];
    }

    return -1;
}

void wm_handle_mouse(int32_t mx, int32_t my, uint8_t buttons)
{
    uint8_t left_pressed  = (buttons & MOUSE_BTN_LEFT) &&
                            !(prev_buttons & MOUSE_BTN_LEFT);
    uint8_t left_released = !(buttons & MOUSE_BTN_LEFT) &&
                            (prev_buttons & MOUSE_BTN_LEFT);
    uint8_t left_held     = (buttons & MOUSE_BTN_LEFT);
    uint32_t i;

    prev_buttons = buttons;

    /* ---- Update button hover state ----
     * Track which caption button the cursor is over (if any).
     * This drives the hover highlight rendering in draw_decorations(). */
    {
        int top = wm_window_at(mx, my);
        for (i = 0; i < WM_MAX_WINDOWS; i++) {
            if (!windows[i].active)
                continue;
            uint8_t ch = ((int)i == top) && in_close_button(&windows[i], mx, my);
            uint8_t xh = ((int)i == top) && in_max_button(&windows[i], mx, my);
            uint8_t nh = ((int)i == top) && in_min_button(&windows[i], mx, my);
            if (ch != windows[i].close_hover ||
                xh != windows[i].max_hover ||
                nh != windows[i].min_hover) {
                windows[i].close_hover = ch;
                windows[i].max_hover   = xh;
                windows[i].min_hover   = nh;
                mark_dirty();
            }
        }
    }

    /* Handle active drag */
    for (i = 0; i < WM_MAX_WINDOWS; i++) {
        if (windows[i].active && windows[i].dragging) {
            if (left_held) {
                int32_t new_x = mx - windows[i].drag_offset_x;
                int32_t new_y = my - windows[i].drag_offset_y;

                /* Record old rect BEFORE moving */
                int32_t  old_x = windows[i].x;
                int32_t  old_y = windows[i].y;
                uint32_t ow_px = outer_width(&windows[i]);
                uint32_t oh_px = outer_height(&windows[i]);

                /* Clamp so the window stays fully on-screen */
                int32_t ow = (int32_t)ow_px;
                int32_t oh = (int32_t)oh_px;
                int32_t sw = (int32_t)fb_get_width();
                int32_t sh = (int32_t)fb_get_height();

                if (new_x < 0)             new_x = 0;
                if (new_y < 0)             new_y = 0;
                if (new_x + ow > sw)       new_x = sw - ow;
                if (new_y + oh > sh)       new_y = sh - oh;

                /* Move window */
                windows[i].x = new_x;
                windows[i].y = new_y;

                /* Recalculate drag offset after clamping.
                 * Without this, dragging into an edge makes the offset
                 * stale -- when the cursor reverses direction the window
                 * jumps by the accumulated clamped distance. */
                windows[i].drag_offset_x = mx - new_x;
                windows[i].drag_offset_y = my - new_y;

                /* Compute union of old and new rects as dirty region.
                 * Expand by shadow margin (blur radius + y-offset) so the
                 * shadow doesn't leave trails outside the dirty rect. */
                {
                    int32_t shadow_margin = 10 * 4 + 3;  /* radius*4 + max offset */
                    int32_t min_x = old_x < new_x ? old_x : new_x;
                    int32_t min_y = old_y < new_y ? old_y : new_y;
                    int32_t max_r = (old_x + ow) > (new_x + ow)
                                  ? (old_x + ow) : (new_x + ow);
                    int32_t max_b = (old_y + oh) > (new_y + oh)
                                  ? (old_y + oh) : (new_y + oh);
                    /* Expand for shadow */
                    min_x -= shadow_margin;
                    min_y -= shadow_margin;
                    max_r += shadow_margin;
                    max_b += shadow_margin;
                    /* Clamp to screen */
                    if (min_x < 0) min_x = 0;
                    if (min_y < 0) min_y = 0;
                    if (max_r > sw) max_r = sw;
                    if (max_b > sh) max_b = sh;

                    drag_active  = 1;
                    drag_dirty_x = min_x;
                    drag_dirty_y = min_y;
                    drag_dirty_w = (uint32_t)(max_r - min_x);
                    drag_dirty_h = (uint32_t)(max_b - min_y);
                }

                mark_dirty();
            }
            if (left_released) {
                end_drag(&windows[i]);
                /* Dialog: re-snapshot acrylic at new position */
                if (windows[i].flags & WM_FLAG_DIALOG)
                    windows[i].acrylic_dirty = 1;
                mark_dirty();
            }
            return;
        }
    }

    /* Handle new clicks */
    if (left_pressed) {
        int handle = wm_window_at(mx, my);

        if (handle >= 0) {
            struct wm_window *w = &windows[handle];

            /* Raise and focus */
            wm_raise_window(handle);
            wm_focus_window(handle);

            /* Close button click */
            if (in_close_button(w, mx, my)) {
                wm_destroy_window(handle);
                return;
            }

            /* Minimize button click (no-op for now -- will hide window) */
            if (in_min_button(w, mx, my)) {
                /* TODO: wm_minimize(handle); */
                return;
            }

            /* Maximize button click (no-op for now -- will toggle maximize) */
            if (in_max_button(w, mx, my)) {
                /* TODO: wm_maximize(handle); */
                return;
            }

            /* Title bar drag (only if not on a button) */
            if (in_titlebar(w, mx, my) && (w->flags & WM_FLAG_MOVABLE)) {
                w->dragging = 1;
                w->drag_offset_x = mx - w->x;
                w->drag_offset_y = my - w->y;
                return;
            }

            /* Client area click -- dispatch to controls */
            {
                int32_t cx = mx - (w->x + (int32_t)WM_BORDER_WIDTH);
                int32_t cy = my - (w->y + (int32_t)WM_TITLEBAR_HEIGHT);
                if (cx >= 0 && cy >= 0 &&
                    (uint32_t)cx < w->width &&
                    (uint32_t)cy < w->height)
                {
                    ctrl_handle_mouse(handle, cx, cy, buttons);
                }
            }
        }
    }

    /* Also dispatch hover/drag events to controls for the focused window */
    if (!left_pressed) {
        for (i = 0; i < WM_MAX_WINDOWS; i++) {
            if (!windows[i].active || !(windows[i].flags & WM_FLAG_FOCUSED))
                continue;
            {
                struct wm_window *w = &windows[i];
                int32_t cx = mx - (w->x + (int32_t)WM_BORDER_WIDTH);
                int32_t cy = my - (w->y + (int32_t)WM_TITLEBAR_HEIGHT);
                ctrl_handle_mouse((int)i, cx, cy, buttons);
            }
            break;
        }
    }
}

/* ============================================================================
 * Cursor context -- determine cursor shape from pointer position
 * ============================================================================ */

#include "cursor.h"

cursor_shape_t wm_get_cursor_context(int32_t mx, int32_t my)
{
    uint32_t i;

    /* If any window is being dragged, show move cursor */
    for (i = 0; i < WM_MAX_WINDOWS; i++) {
        if (windows[i].active && windows[i].dragging)
            return CURSOR_MOVE;
    }

    /* Find topmost window under cursor */
    int handle = wm_window_at(mx, my);
    if (handle < 0)
        return CURSOR_ARROW;  /* Desktop/wallpaper */

    const struct wm_window *w = &windows[handle];
    int32_t ow = (int32_t)outer_width(w);
    int32_t oh = (int32_t)outer_height(w);

    /* Caption buttons → hand */
    if (in_close_button(w, mx, my) ||
        in_max_button(w, mx, my) ||
        in_min_button(w, mx, my))
        return CURSOR_HAND;

    /* Resize edges/corners (only for resizable windows) */
    if (w->flags & WM_FLAG_RESIZABLE) {
        int32_t M = WM_RESIZE_MARGIN;

        /* Distances from each edge */
        int near_left   = (mx >= w->x      && mx < w->x + M);
        int near_right  = (mx >= w->x + ow - M && mx < w->x + ow);
        int near_top    = (my >= w->y      && my < w->y + M);
        int near_bottom = (my >= w->y + oh - M && my < w->y + oh);

        /* Corners first (5×5 corner zones) */
        if (near_top && near_left)     return CURSOR_RESIZE_NWSE;
        if (near_bottom && near_right) return CURSOR_RESIZE_NWSE;
        if (near_top && near_right)    return CURSOR_RESIZE_NESW;
        if (near_bottom && near_left)  return CURSOR_RESIZE_NESW;

        /* Edges */
        if (near_top || near_bottom)   return CURSOR_RESIZE_NS;
        if (near_left || near_right)   return CURSOR_RESIZE_EW;
    }

    /* Title bar (not close button -- already checked above) */
    if (in_titlebar(w, mx, my))
        return CURSOR_ARROW;

    /* Client area -- default arrow (widgets can override in future) */
    return CURSOR_ARROW;
}

/* ============================================================================
 * Drag dirty-rect query API (used by main.c for fb_swap_rect during drag)
 * ============================================================================ */

int wm_is_dragging(void)
{
    return drag_active;
}

int wm_get_drag_dirty_rect(int32_t *out_x, int32_t *out_y,
                            uint32_t *out_w, uint32_t *out_h)
{
    if (!drag_active || drag_dirty_w == 0 || drag_dirty_h == 0)
        return 0;
    *out_x = drag_dirty_x;
    *out_y = drag_dirty_y;
    *out_w = drag_dirty_w;
    *out_h = drag_dirty_h;
    return 1;
}
