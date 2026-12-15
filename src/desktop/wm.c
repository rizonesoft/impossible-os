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
#include "ui_access.h"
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
#include "kernel/klog.h"
#include "kernel/mm/memops.h"
#include "kernel/ob/ob_info_file.h"
#include "kernel/sched/seqlock.h"
#include "kernel/sched/spinlock.h"
#include "kernel/sched/task.h"
#include "kernel/sched/workqueue.h"
#include "kernel/time/mono_clock.h"
#include "desktop/desktop.h"
#include "registry.h"

/* ---- Internal state ---- */

struct wm_window windows[WM_MAX_WINDOWS];
static int focused_window = -1;
static uint8_t wm_ready = 0;

/* Previous mouse button state for edge detection */
static uint8_t prev_buttons = 0;

/* Titlebar double-click tracking */
static int      s_last_tb_click_handle = -1;
static uint32_t s_last_tb_click_gen    = 0u;
static uint64_t s_last_tb_click_ns     = 0ULL;
static int32_t  s_last_tb_click_x      = 0;
static int32_t  s_last_tb_click_y      = 0;
static uint8_t  s_tb_click_down        = 0u;

#ifdef KERNEL_TESTS
static uint8_t  s_test_screen_override = 0u;
static uint32_t s_test_screen_w        = 0u;
static uint32_t s_test_screen_h        = 0u;
static uint64_t (*s_test_clock_fn)(void) = (uint64_t (*)(void))0;
static int      s_test_fail_next_resize = 0;
#endif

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
static uint8_t  drag_force_full_swap = 0;

/* ---- Helpers ---- */

static void end_drag(struct wm_window *w)
{
    if (!w->dragging) return;
    w->dragging = 0;
    drag_active = 0;
    /* Retain accumulated drag_dirty_* until presentation calls
     * wm_clear_drag_dirty_rect() so two consecutive drags in one batch
     * never discard the first drag's footprint before swap. */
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

static void reset_dblclick_state(void)
{
    s_last_tb_click_handle = -1;
    s_last_tb_click_gen    = 0u;
    s_last_tb_click_ns     = 0ULL;
    s_last_tb_click_x      = 0;
    s_last_tb_click_y      = 0;
    s_tb_click_down        = 0u;
}

static uint32_t wm_screen_width(void)
{
#ifdef KERNEL_TESTS
    if (s_test_screen_override)
        return s_test_screen_w;
#endif
    return fb_get_width();
}

static uint32_t wm_screen_height(void)
{
#ifdef KERNEL_TESTS
    if (s_test_screen_override)
        return s_test_screen_h;
#endif
    return fb_get_height();
}

static uint64_t wm_now_ns(void)
{
#ifdef KERNEL_TESTS
    if (s_test_clock_fn)
        return s_test_clock_fn();
#endif
    return mono_ns();
}

/* Shared transition eligibility helpers: used by caption hit tests,
 * titlebar double-click, public transition APIs, and Registry replay. */
static int wm_flags_can_minimize(uint32_t flags)
{
    return (flags & WM_FLAG_DIALOG) == 0u;
}

static int wm_flags_can_maximize(uint32_t flags)
{
    return (flags & WM_FLAG_DIALOG) == 0u &&
           (flags & WM_FLAG_RESIZABLE) != 0u;
}

static int wm_can_minimize(const struct wm_window *w)
{
    return w->active && !w->closing && wm_flags_can_minimize(w->flags);
}

static int wm_can_maximize(const struct wm_window *w)
{
    return w->active && !w->closing && wm_flags_can_maximize(w->flags);
}

/* Compute usable outer work-area size (full screen minus taskbar).
 * Returns 1 on success, 0 if framebuffer dimensions are unavailable or
 * cannot accommodate the taskbar. */
static int wm_compute_usable_outer(uint32_t *out_w, uint32_t *out_h)
{
    uint32_t sw = wm_screen_width();
    uint32_t sh = wm_screen_height();

    if (sw == 0u || sh <= (uint32_t)TASKBAR_H)
        return 0;
    *out_w = sw;
    *out_h = sh - (uint32_t)TASKBAR_H;
    return 1;
}

/* Convert a desired outer (decoration-inclusive) size into client-area
 * dimensions. Returns 1 if the resulting client area is at least 1x1,
 * 0 if decorations would consume or exceed the outer size. */
static int wm_outer_to_client(uint32_t flags, uint32_t ow, uint32_t oh,
                              uint32_t *out_cw, uint32_t *out_ch)
{
    if (flags & WM_FLAG_DECORATED) {
        uint32_t dx = 2u * (uint32_t)WM_BORDER_WIDTH;
        uint32_t dy = (uint32_t)WM_TITLEBAR_HEIGHT + (uint32_t)WM_BORDER_WIDTH;
        if (ow <= dx || oh <= dy)
            return 0;
        *out_cw = ow - dx;
        *out_ch = oh - dy;
        return 1;
    }
    if (ow == 0u || oh == 0u)
        return 0;
    *out_cw = ow;
    *out_ch = oh;
    return 1;
}

static uint32_t wm_client_to_outer_w(uint32_t flags, uint32_t cw)
{
    if (flags & WM_FLAG_DECORATED)
        return cw + 2u * (uint32_t)WM_BORDER_WIDTH;
    return cw;
}

static uint32_t wm_client_to_outer_h(uint32_t flags, uint32_t ch)
{
    if (flags & WM_FLAG_DECORATED)
        return ch + (uint32_t)WM_TITLEBAR_HEIGHT + (uint32_t)WM_BORDER_WIDTH;
    return ch;
}

/* Build sanitized HKCU\Software\Impossible\Shell\Windows\{title} subkey path.
 * Returns 1 if a non-empty key path was produced, 0 otherwise. */
static int wm_build_reg_path(const char *title, char *out, uint32_t out_sz)
{
    static const char prefix[] = "Software\\Impossible\\Shell\\Windows\\";
    uint32_t pos = 0u;
    uint32_t i;
    int has_visible = 0;

    if (!title || !title[0] || out_sz < sizeof(prefix) + 2u)
        return 0;

    for (i = 0u; prefix[i]; i++)
        out[pos++] = prefix[i];

    for (i = 0u; title[i] && pos + 1u < out_sz; i++) {
        unsigned char ch = (unsigned char)title[i];
        if (ch < 0x20u || ch > 0x7Eu)
            continue;
        if (ch == '\\' || ch == '/')
            ch = '_';
        if (ch != ' ')
            has_visible = 1;
        out[pos++] = (char)ch;
    }
    out[pos] = '\0';
    return has_visible;
}

/* Atomic versioned Registry placement record (REG_BINARY "Placement").
 * Written as one value so an interrupted overwrite never mixes a new state
 * with an old rectangle or loses pre_min_maximized. */
#define WM_REG_PLACEMENT_VERSION 1u

struct wm_reg_placement {
    uint32_t version;
    uint32_t state;
    uint32_t pre_min_maximized;
    int32_t  x;
    int32_t  y;
    uint32_t w;
    uint32_t h;
    uint32_t checksum;
};

static uint32_t wm_reg_placement_checksum(const struct wm_reg_placement *p)
{
    uint32_t h = 2166136261u;
    const uint8_t *bytes = (const uint8_t *)p;
    uint32_t i;
    uint32_t len = (uint32_t)((const uint8_t *)&p->checksum - bytes);
    for (i = 0u; i < len; i++) {
        h ^= (uint32_t)bytes[i];
        h *= 16777619u;
    }
    return h;
}

/* Persist window state + normal restore rect to Registry (called OUTSIDE
 * s_close_lock because Registry writes can dispatch notifications). */
static void wm_persist_window_state(const char *title, uint32_t state,
                                    uint8_t pre_min_maximized,
                                    int32_t nx, int32_t ny,
                                    uint32_t nw, uint32_t nh)
{
    char path[128];
    HKEY hKey = (HKEY)0;
    struct wm_reg_placement rec;

    if (!wm_build_reg_path(title, path, (uint32_t)sizeof(path)))
        return;

    if (RegCreateKeyEx(HKEY_CURRENT_USER, path, 0u, (const char *)0, 0u,
                       KEY_WRITE, (void *)0, &hKey, (uint32_t *)0) != ERROR_SUCCESS)
        return;

    {
        uint8_t *rp = (uint8_t *)&rec;
        uint32_t zi;
        for (zi = 0u; zi < (uint32_t)sizeof(rec); zi++)
            rp[zi] = 0u;
    }
    rec.version = WM_REG_PLACEMENT_VERSION;
    rec.state = state;
    rec.pre_min_maximized = pre_min_maximized ? 1u : 0u;
    rec.x = nx;
    rec.y = ny;
    rec.w = nw;
    rec.h = nh;
    rec.checksum = wm_reg_placement_checksum(&rec);

    /* Commit the atomic binary record first; mirror individual DWORDs for
     * inspection and legacy readers only if the atomic commit succeeded. */
    if (RegSetValueEx(hKey, "Placement", 0u, REG_BINARY,
                      (const uint8_t *)&rec, (uint32_t)sizeof(rec)) == ERROR_SUCCESS) {
        (void)RegSetDword(hKey, "X", (uint32_t)nx);
        (void)RegSetDword(hKey, "Y", (uint32_t)ny);
        (void)RegSetDword(hKey, "W", nw);
        (void)RegSetDword(hKey, "H", nh);
        (void)RegSetDword(hKey, "PreMinMaximized", rec.pre_min_maximized);
        (void)RegSetDword(hKey, "State", state);
    }
    (void)RegCloseKey(hKey);
}

/* Load persisted window state + normal rect from Registry. Prefers the atomic
 * versioned "Placement" binary record when present (rejecting corrupt/wrong
 * records outright), and falls back to requiring all 5 legacy DWORDs
 * (State, X, Y, W, H) when "Placement" is absent. Fixed-size dialogs skip
 * Registry replay; non-resizable windows preserve caller dimensions. */
static int wm_load_window_state(const char *title, uint32_t flags,
                                uint32_t caller_w, uint32_t caller_h,
                                int32_t *out_x, int32_t *out_y,
                                uint32_t *out_w, uint32_t *out_h,
                                uint32_t *out_state, uint8_t *out_pre_min_max)
{
    char path[128];
    HKEY hKey = (HKEY)0;
    uint32_t state = 0u, rx = 0u, ry = 0u, rw = 0u, rh = 0u, pre_max = 0u;
    int32_t sx, sy;
    uint32_t uw = 0u, uh = 0u;
    struct wm_reg_placement rec;
    uint32_t rec_type = 0u;
    uint32_t rec_sz = (uint32_t)sizeof(rec);
    long qrc;

    /* Close-only dialogs keep fixed caller geometry and visibility. */
    if (flags & WM_FLAG_DIALOG)
        return 0;

    if (!wm_build_reg_path(title, path, (uint32_t)sizeof(path)))
        return 0;

    if (RegOpenKeyEx(HKEY_CURRENT_USER, path, 0u, KEY_READ, &hKey) != ERROR_SUCCESS)
        return 0;

    qrc = RegQueryValueEx(hKey, "Placement", (uint32_t *)0, &rec_type,
                          (uint8_t *)&rec, &rec_sz);
    if (qrc == ERROR_SUCCESS) {
        (void)RegCloseKey(hKey);
        if (rec_type != REG_BINARY || rec_sz != (uint32_t)sizeof(rec) ||
            rec.version != WM_REG_PLACEMENT_VERSION ||
            rec.checksum != wm_reg_placement_checksum(&rec))
            return 0;
        state = rec.state;
        pre_max = rec.pre_min_maximized;
        sx = rec.x;
        sy = rec.y;
        rw = rec.w;
        rh = rec.h;
    } else if (qrc == ERROR_FILE_NOT_FOUND) {
        if (RegGetDword(hKey, "State", &state) != ERROR_SUCCESS ||
            RegGetDword(hKey, "X", &rx) != ERROR_SUCCESS ||
            RegGetDword(hKey, "Y", &ry) != ERROR_SUCCESS ||
            RegGetDword(hKey, "W", &rw) != ERROR_SUCCESS ||
            RegGetDword(hKey, "H", &rh) != ERROR_SUCCESS) {
            (void)RegCloseKey(hKey);
            return 0;
        }
        if (RegGetDword(hKey, "PreMinMaximized", &pre_max) != ERROR_SUCCESS)
            pre_max = 0u;
        (void)RegCloseKey(hKey);
        sx = (int32_t)rx;
        sy = (int32_t)ry;
    } else {
        (void)RegCloseKey(hKey);
        return 0;
    }

    if (state > WM_STATE_MAXIMIZED)
        return 0;

    /* Non-resizable windows preserve caller dimensions (only X/Y and eligible
     * state are replayed). */
    if (!(flags & WM_FLAG_RESIZABLE)) {
        rw = caller_w;
        rh = caller_h;
    }

    if (rw < 32u || rh < 32u || rw > 16384u || rh > 16384u)
        return 0;

    if (wm_compute_usable_outer(&uw, &uh)) {
        uint32_t max_cw = 0u, max_ch = 0u;
        if (!wm_outer_to_client(flags, uw, uh, &max_cw, &max_ch))
            return 0;
        if (flags & WM_FLAG_RESIZABLE) {
            if (rw > max_cw) rw = max_cw;
            if (rh > max_ch) rh = max_ch;
        }
        {
            uint32_t ow = wm_client_to_outer_w(flags, rw);
            uint32_t oh = wm_client_to_outer_h(flags, rh);
            int32_t max_x = (uw > ow) ? (int32_t)(uw - ow) : 0;
            int32_t max_y = (uh > oh) ? (int32_t)(uh - oh) : 0;
            if (sx < 0) sx = 0;
            if (sy < 0) sy = 0;
            if (sx > max_x) sx = max_x;
            if (sy > max_y) sy = max_y;
        }
    } else {
        if (sx < 0) sx = 0;
        if (sy < 0) sy = 0;
    }

    if (state == WM_STATE_MAXIMIZED && !wm_flags_can_maximize(flags))
        state = WM_STATE_RESTORED;
    if (state == WM_STATE_MINIMIZED && !wm_flags_can_minimize(flags))
        state = WM_STATE_RESTORED;

    *out_x = sx;
    *out_y = sy;
    *out_w = rw;
    *out_h = rh;
    *out_state = state;
    *out_pre_min_max = (pre_max != 0u && wm_flags_can_maximize(flags)) ? 1u : 0u;
    return 1;
}

/* Deferred transition logging ring (emitted on sys_wq outside the compositor
 * input and presentation path so slow serial/disk logging never stalls frames). */
#define WM_TLOG_RING_SIZE 16u
#define WM_TLOG_MINIMIZE  0u
#define WM_TLOG_MAXIMIZE  1u
#define WM_TLOG_RESTORE   2u

struct wm_tlog_entry {
    int32_t  handle;
    uint8_t  kind;
    int32_t  x;
    int32_t  y;
    uint32_t w;
    uint32_t h;
};

static spinlock_t           s_tlog_lock = SPINLOCK_INIT;
static struct wm_tlog_entry s_tlog_ring[WM_TLOG_RING_SIZE];
static uint32_t             s_tlog_head = 0u;
static uint32_t             s_tlog_tail = 0u;
static uint32_t             s_tlog_count = 0u;
static uint8_t              s_tlog_scheduled = 0u;
static work_item_t          s_tlog_work_item;

static void wm_emit_tlog_entry(const struct wm_tlog_entry *e)
{
    if (e->kind == WM_TLOG_MINIMIZE) {
        klog(LOG_INFO, "wm",
             "[wm] window %d: minimize -> saved rect [%d %d %u %u]",
             (int64_t)e->handle, (int64_t)e->x, (int64_t)e->y,
             (uint64_t)e->w, (uint64_t)e->h);
    } else if (e->kind == WM_TLOG_MAXIMIZE) {
        klog(LOG_INFO, "wm",
             "[wm] window %d: maximize -> saved rect [%d %d %u %u]",
             (int64_t)e->handle, (int64_t)e->x, (int64_t)e->y,
             (uint64_t)e->w, (uint64_t)e->h);
    } else {
        klog(LOG_INFO, "wm",
             "[wm] window %d: restore -> rect [%d %d %u %u]",
             (int64_t)e->handle, (int64_t)e->x, (int64_t)e->y,
             (uint64_t)e->w, (uint64_t)e->h);
    }
}

void wm_flush_transition_logs(void)
{
    for (;;) {
        struct wm_tlog_entry e;
        uint64_t tflags;
        int have = 0;

        spin_lock_irqsave(&s_tlog_lock, &tflags);
        if (s_tlog_count > 0u) {
            e = s_tlog_ring[s_tlog_head];
            s_tlog_head = (s_tlog_head + 1u) % WM_TLOG_RING_SIZE;
            s_tlog_count--;
            have = 1;
        }
        spin_unlock_irqrestore(&s_tlog_lock, tflags);

        if (!have)
            break;
        wm_emit_tlog_entry(&e);
    }
}

static void wm_transition_log_work(void *arg)
{
    struct wm_tlog_entry e;
    uint64_t tflags;
    int have = 0;
    int more = 0;

    (void)arg;

    /* Emit at most ONE entry per sys_wq turn so other shared workqueue
     * consumers (e.g. NIC RX) interleave fairly; re-enqueue at the tail
     * if additional entries remain. */
    spin_lock_irqsave(&s_tlog_lock, &tflags);
    if (s_tlog_count > 0u) {
        e = s_tlog_ring[s_tlog_head];
        s_tlog_head = (s_tlog_head + 1u) % WM_TLOG_RING_SIZE;
        s_tlog_count--;
        have = 1;
        more = (s_tlog_count > 0u) ? 1 : 0;
        if (!more)
            s_tlog_scheduled = 0u;
    } else {
        s_tlog_scheduled = 0u;
    }
    spin_unlock_irqrestore(&s_tlog_lock, tflags);

    if (have)
        wm_emit_tlog_entry(&e);

    if (more) {
        if (!sys_wq ||
            workqueue_enqueue_item(sys_wq, &s_tlog_work_item,
                                   wm_transition_log_work, (void *)0) == 0) {
            spin_lock_irqsave(&s_tlog_lock, &tflags);
            s_tlog_scheduled = 0u;
            spin_unlock_irqrestore(&s_tlog_lock, tflags);
        }
    }
}

static void wm_queue_transition_log(int handle, uint8_t kind,
                                    int32_t x, int32_t y,
                                    uint32_t w, uint32_t h)
{
    uint64_t tflags;
    int schedule = 0;

    spin_lock_irqsave(&s_tlog_lock, &tflags);
    if (s_tlog_count == WM_TLOG_RING_SIZE) {
        s_tlog_head = (s_tlog_head + 1u) % WM_TLOG_RING_SIZE;
        s_tlog_count--;
    }
    s_tlog_ring[s_tlog_tail].handle = (int32_t)handle;
    s_tlog_ring[s_tlog_tail].kind = kind;
    s_tlog_ring[s_tlog_tail].x = x;
    s_tlog_ring[s_tlog_tail].y = y;
    s_tlog_ring[s_tlog_tail].w = w;
    s_tlog_ring[s_tlog_tail].h = h;
    s_tlog_tail = (s_tlog_tail + 1u) % WM_TLOG_RING_SIZE;
    s_tlog_count++;
    if (!s_tlog_scheduled && sys_wq) {
        s_tlog_scheduled = 1u;
        schedule = 1;
    }
    spin_unlock_irqrestore(&s_tlog_lock, tflags);

    /* Caller-owned static work_item_t: never consumes a shared WQ pool node
     * and cannot fail from pool exhaustion. */
    if (schedule &&
        workqueue_enqueue_item(sys_wq, &s_tlog_work_item,
                               wm_transition_log_work, (void *)0) == 0) {
        spin_lock_irqsave(&s_tlog_lock, &tflags);
        s_tlog_scheduled = 0u;
        spin_unlock_irqrestore(&s_tlog_lock, tflags);
    }
}

/* Weak animation hooks -- no-ops until animation engine overrides them. */
__attribute__((weak)) void wm_anim_minimize(int handle, int32_t tx, int32_t ty,
                                            uint32_t tw, uint32_t th)
{
    (void)handle; (void)tx; (void)ty; (void)tw; (void)th;
}

__attribute__((weak)) void wm_anim_maximize(int handle)
{
    (void)handle;
}

__attribute__((weak)) void wm_anim_restore(int handle)
{
    (void)handle;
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
    if (!wm_can_maximize(w))
        return 0;
    int32_t btn_x = w->x + (int32_t)outer_width(w) - 2 * (int32_t)WM_BTN_WIDTH;
    int32_t btn_y = w->y;
    return mx >= btn_x && mx < btn_x + (int32_t)WM_BTN_WIDTH &&
           my >= btn_y && my < btn_y + (int32_t)WM_BTN_HEIGHT;
}

/* Compute minimize button X coordinate so hit testing and drawing share one layout */
static int32_t min_button_x(const struct wm_window *w)
{
    int32_t slots = wm_can_maximize(w) ? 3 : 2;
    return w->x + (int32_t)outer_width(w) - slots * (int32_t)WM_BTN_WIDTH;
}

/* Check if a screen coordinate is in the minimize button */
static int in_min_button(const struct wm_window *w, int32_t mx, int32_t my)
{
    if (!(w->flags & WM_FLAG_DECORATED))
        return 0;
    if (!wm_can_minimize(w))
        return 0;
    int32_t btn_x = min_button_x(w);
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
    wm_clear_drag_dirty_rect();
    prev_buttons = 0;
    reset_dblclick_state();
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
    char title_buf[WM_TITLE_MAX];
    int32_t init_x = x, init_y = y;
    uint32_t init_w = width, init_h = height;
    int32_t saved_x = x, saved_y = y;
    uint32_t saved_w = width, saved_h = height;
    uint32_t init_flags = flags;
    uint8_t pre_min_max = 0u;
    int32_t rx = 0, ry = 0;
    uint32_t rw = 0u, rh = 0u, rstate = WM_STATE_RESTORED;
    uint8_t rpre_min_max = 0u;

    if (!wm_ready || width == 0u || height == 0u ||
        width > 16384u || height > 16384u)
        return -1;

    /* Find a free slot (never reuse a slot with a pinned resize in flight) */
    for (i = 0; i < WM_MAX_WINDOWS; i++) {
        if (!windows[i].active && !windows[i].closing &&
            !windows[i].resize_pin)
            break;
    }
    if (i >= WM_MAX_WINDOWS)
        return -1;

    str_copy(title_buf, title ? title : "Window", WM_TITLE_MAX);

    /* Read persisted state + normal rect from Registry (if present and valid). */
    if (wm_load_window_state(title_buf, init_flags, width, height,
                             &rx, &ry, &rw, &rh, &rstate, &rpre_min_max)) {
        saved_x = rx;
        saved_y = ry;
        saved_w = rw;
        saved_h = rh;
        if (rstate == WM_STATE_MAXIMIZED && wm_flags_can_maximize(init_flags)) {
            uint32_t uw = 0u, uh = 0u, mcw = 0u, mch = 0u;
            if (wm_compute_usable_outer(&uw, &uh) &&
                wm_outer_to_client(init_flags, uw, uh, &mcw, &mch)) {
                init_x = 0;
                init_y = 0;
                init_w = mcw;
                init_h = mch;
                init_flags |= WM_FLAG_MAXIMIZED;
                init_flags &= ~(WM_FLAG_MINIMIZED | WM_FLAG_SNAPPED);
            } else {
                init_x = rx;
                init_y = ry;
                init_w = rw;
                init_h = rh;
                init_flags &= ~(WM_FLAG_MINIMIZED | WM_FLAG_MAXIMIZED | WM_FLAG_SNAPPED);
            }
        } else if (rstate == WM_STATE_MINIMIZED && wm_flags_can_minimize(init_flags)) {
            uint32_t uw = 0u, uh = 0u, mcw = 0u, mch = 0u;
            pre_min_max = (rpre_min_max && wm_flags_can_maximize(init_flags)) ? 1u : 0u;
            if (pre_min_max && wm_compute_usable_outer(&uw, &uh) &&
                wm_outer_to_client(init_flags, uw, uh, &mcw, &mch)) {
                init_x = 0;
                init_y = 0;
                init_w = mcw;
                init_h = mch;
                init_flags |= (WM_FLAG_MINIMIZED | WM_FLAG_MAXIMIZED);
                init_flags &= ~(WM_FLAG_VISIBLE | WM_FLAG_SNAPPED);
            } else {
                init_x = rx;
                init_y = ry;
                init_w = rw;
                init_h = rh;
                init_flags |= WM_FLAG_MINIMIZED;
                init_flags &= ~(WM_FLAG_VISIBLE | WM_FLAG_MAXIMIZED | WM_FLAG_SNAPPED);
            }
        } else {
            init_x = rx;
            init_y = ry;
            init_w = rw;
            init_h = rh;
            init_flags &= ~(WM_FLAG_MINIMIZED | WM_FLAG_MAXIMIZED | WM_FLAG_SNAPPED);
        }
    } else {
        /* Normalize caller-supplied state flags using the same eligibility
         * and work-area rules as Registry replay so conflicting flags
         * (e.g. VISIBLE | MINIMIZED or DIALOG | MAXIMIZED) never leak. */
        if (!wm_flags_can_minimize(init_flags))
            init_flags &= ~WM_FLAG_MINIMIZED;
        if (!wm_flags_can_maximize(init_flags))
            init_flags &= ~(WM_FLAG_MAXIMIZED | WM_FLAG_SNAPPED);
        if (init_flags & WM_FLAG_MINIMIZED) {
            init_flags &= ~WM_FLAG_VISIBLE;
            if (init_flags & WM_FLAG_MAXIMIZED) {
                uint32_t uw = 0u, uh = 0u, mcw = 0u, mch = 0u;
                init_flags &= ~WM_FLAG_SNAPPED;
                if (wm_compute_usable_outer(&uw, &uh) &&
                    wm_outer_to_client(init_flags, uw, uh, &mcw, &mch)) {
                    init_x = 0;
                    init_y = 0;
                    init_w = mcw;
                    init_h = mch;
                    pre_min_max = 1u;
                } else {
                    init_flags &= ~WM_FLAG_MAXIMIZED;
                    pre_min_max = 0u;
                }
            }
        } else if (init_flags & WM_FLAG_MAXIMIZED) {
            uint32_t uw = 0u, uh = 0u, mcw = 0u, mch = 0u;
            if (wm_compute_usable_outer(&uw, &uh) &&
                wm_outer_to_client(init_flags, uw, uh, &mcw, &mch)) {
                init_x = 0;
                init_y = 0;
                init_w = mcw;
                init_h = mch;
                init_flags &= ~WM_FLAG_SNAPPED;
            } else {
                init_flags &= ~WM_FLAG_MAXIMIZED;
            }
        }
    }

    w = &windows[i];

    if (gfx_surface_create_ex(&w->client, init_w, init_h)) {
        /* If maximized/persisted surface allocation failed, fall back to caller size
         * with normalized non-maximized flags. */
        if (init_w == width && init_h == height)
            return -1;
        if (gfx_surface_create_ex(&w->client, width, height))
            return -1;
        init_x = x;
        init_y = y;
        init_w = width;
        init_h = height;
        saved_x = x;
        saved_y = y;
        saved_w = width;
        saved_h = height;
        init_flags = flags & ~(WM_FLAG_MAXIMIZED | WM_FLAG_SNAPPED);
        if (!wm_flags_can_minimize(init_flags))
            init_flags &= ~WM_FLAG_MINIMIZED;
        if (init_flags & WM_FLAG_MINIMIZED)
            init_flags &= ~WM_FLAG_VISIBLE;
        pre_min_max = 0u;
    }
    gfx_clear(&w->client, WM_COLOR_CLIENT_BG);

    w->x = init_x;
    w->y = init_y;
    w->width = init_w;
    w->height = init_h;
    w->saved_x = saved_x;
    w->saved_y = saved_y;
    w->saved_w = saved_w;
    w->saved_h = saved_h;
    w->saved_valid = 1u;
    w->pre_min_maximized = pre_min_max;
    w->flags = init_flags & ~WM_FLAG_FOCUSED;
    w->dragging = 0;
    w->close_hover = 0;
    w->min_hover = 0;
    w->max_hover = 0;
    w->mica_color = 0;
    str_copy(w->title, title_buf, WM_TITLE_MAX);
    w->accessible_desc[0] = '\0';
    w->inventory_id[0] = '\0';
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
        w->resize_pin = 0u;
        w->client_deferred_free = 0u;
        w->active = 1;
        spin_unlock_irqrestore(&s_close_lock, cflags);
    }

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

    /* Auto-focus only if visible and not minimized */
    if ((w->flags & WM_FLAG_VISIBLE) && !(w->flags & WM_FLAG_MINIMIZED))
        wm_focus_window((int)i);

    /* Marked first: a rebuild already running elsewhere makes the one below a no-op, and a
     * hidden or minimized window has no focus change to publish it later. */
    ui_access_mark_dirty((int32_t)i);
    if (ui_access_ready())
        ui_access_rebuild_window((int32_t)i);

    mark_dirty();
    return (int)i;
}

/* Pick the highest-z active, non-closing, visible, non-minimized window
 * excluding `exclude_handle`. Caller must hold s_close_lock. */
static int wm_pick_top_visible_locked(int exclude_handle)
{
    uint32_t i;
    int best = -1;
    int32_t best_z = -1;

    for (i = 0; i < WM_MAX_WINDOWS; i++) {
        if ((int)i == exclude_handle)
            continue;
        if (windows[i].active && !windows[i].closing &&
            (windows[i].flags & WM_FLAG_VISIBLE) &&
            !(windows[i].flags & WM_FLAG_MINIMIZED) &&
            windows[i].z_order > best_z) {
            best_z = windows[i].z_order;
            best = (int)i;
        }
    }
    return best;
}

/* Set focused_window to `new_focus` (-1 or a valid visible slot) and update
 * WM_FLAG_FOCUSED + s_input_focus_rev. Caller must hold s_close_lock. */
static void wm_apply_focus_locked(int new_focus)
{
    uint32_t i;

    for (i = 0; i < WM_MAX_WINDOWS; i++)
        windows[i].flags &= ~WM_FLAG_FOCUSED;
    if (new_focus >= 0 && new_focus < WM_MAX_WINDOWS)
        windows[new_focus].flags |= WM_FLAG_FOCUSED;
    if (focused_window != new_focus) {
        int had_prev_focus = (focused_window >= 0);
        focused_window = new_focus;
        s_input_focus_rev++;
        if (had_prev_focus)
            drag_force_full_swap = 1u;
    }
}

/* Complete teardown for a slot already transitioned to closing=1 under
 * s_close_lock. Retires controls, surfaces, and terminal handle BEFORE
 * publishing active=0 so the handle cannot be reused mid-teardown, then
 * selects the top surviving visible window as the new focus target. */
static void wm_finish_destroy_slot(int handle, int sync_uia)
{
    struct wm_window *w = &windows[handle];
    gfx_surface_t old_client = {0};
    gfx_surface_t old_shadow = {0};
    gfx_surface_t zero_surf = {0};
    uint64_t cflags;

    end_drag(w);
    if (s_last_tb_click_handle == handle)
        reset_dblclick_state();
    ctrl_destroy_all(handle);
    gallery_on_window_destroyed(handle);
    terminal_on_window_destroyed(handle, w->generation);

    spin_lock_irqsave(&s_close_lock, &cflags);
    if (w->resize_pin) {
        /* An unlocked resize copy holds a local snapshot of w->client;
         * transfer free responsibility to its unpin path and detach here. */
        w->client = zero_surf;
        w->client_deferred_free = 1u;
    } else {
        old_client = w->client;
        w->client = zero_surf;
    }
    old_shadow = w->shadow.mask;
    w->shadow.mask = zero_surf;
    w->flags &= ~WM_FLAG_FOCUSED;
    w->close_hover = 0;
    w->min_hover = 0;
    w->max_hover = 0;
    w->saved_valid = 0;
    w->pre_min_maximized = 0;
    w->active = 0;
    w->closing = 0;
    if (focused_window == handle) {
        int best = wm_pick_top_visible_locked(handle);
        wm_apply_focus_locked(best);
    }
    spin_unlock_irqrestore(&s_close_lock, cflags);

    gfx_surface_destroy_ex(&old_client);
    gfx_surface_destroy_ex(&old_shadow);

    if (sync_uia && ui_access_ready()) {
        ui_access_mark_retirement_dirty();
        (void)ui_access_rebuild_tree_quiet();
    } else {
        ui_access_mark_retirement_dirty();
    }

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

    wm_finish_destroy_slot(handle, 1);
}

/* ============================================================================
 * Manipulation
 * ============================================================================ */

void wm_move_window(int handle, int32_t x, int32_t y)
{
    uint64_t cflags;

    if (handle < 0 || handle >= WM_MAX_WINDOWS)
        return;

    spin_lock_irqsave(&s_close_lock, &cflags);
    if (!windows[handle].active || windows[handle].closing) {
        spin_unlock_irqrestore(&s_close_lock, cflags);
        return;
    }
    windows[handle].x = x;
    windows[handle].y = y;
    spin_unlock_irqrestore(&s_close_lock, cflags);
    ui_access_mark_dirty((int32_t)handle);
    mark_dirty();
}

/* Allocate a replacement surface and copy the preserved intersection from
 * pinned `src` OUTSIDE s_close_lock using bulk memcpy_fast(). Initializes ONLY
 * newly exposed right/bottom strips (skips clearing entirely when shrinking).
 * Returns 1 on success, 0 on invalid bounds or allocation failure. */
static int wm_prepare_resize_copy(const gfx_surface_t *src,
                                  uint32_t src_w, uint32_t src_h,
                                  uint32_t dst_w, uint32_t dst_h,
                                  gfx_surface_t *out)
{
    uint32_t copy_w, copy_h, row, col;

    if (!src || !src->pixels || dst_w == 0u || dst_h == 0u ||
        dst_w > 16384u || dst_h > 16384u)
        return 0;
#ifdef KERNEL_TESTS
    if (s_test_fail_next_resize) {
        s_test_fail_next_resize = 0;
        return 0;
    }
#endif
    if (gfx_surface_create_ex(out, dst_w, dst_h))
        return 0;

    copy_w = dst_w < src_w ? dst_w : src_w;
    copy_h = dst_h < src_h ? dst_h : src_h;
    if (copy_w > src->width) copy_w = src->width;
    if (copy_h > src->height) copy_h = src->height;

    for (row = 0u; row < copy_h; row++) {
        uint32_t *dst_row = &out->pixels[row * dst_w];
        if (copy_w > 0u) {
            memcpy_fast(dst_row, &src->pixels[row * src->stride],
                        (size_t)copy_w * sizeof(uint32_t));
        }
        for (col = copy_w; col < dst_w; col++)
            dst_row[col] = WM_COLOR_CLIENT_BG;
    }
    for (row = copy_h; row < dst_h; row++) {
        uint32_t *dst_row = &out->pixels[row * dst_w];
        for (col = 0u; col < dst_w; col++)
            dst_row[col] = WM_COLOR_CLIENT_BG;
    }
    return 1;
}

/* O(1) surface pointer swap under s_close_lock (zero pixel loops under lock). */
static void wm_swap_surface_locked(struct wm_window *w,
                                   const gfx_surface_t *replacement,
                                   uint32_t width, uint32_t height,
                                   gfx_surface_t *out_old_client,
                                   gfx_surface_t *out_old_shadow)
{
    gfx_surface_t zero_surf = {0};

    *out_old_client = w->client;
    *out_old_shadow = w->shadow.mask;
    w->client = *replacement;
    w->shadow.mask = zero_surf;
    w->acrylic_dirty = 1;
    w->width = width;
    w->height = height;
}

static int wm_resize_window_gen(int handle, uint32_t expected_gen,
                                uint32_t width, uint32_t height)
{
    struct wm_window *w;
    gfx_surface_t src = {0};
    gfx_surface_t replacement = {0};
    gfx_surface_t old_client = {0};
    gfx_surface_t old_shadow = {0};
    uint32_t committed_gen = 0u;
    uint32_t src_w = 0u, src_h = 0u;
    uint8_t deferred_free = 0u;
    uint64_t cflags;

    if (handle < 0 || handle >= WM_MAX_WINDOWS)
        return 0;

    w = &windows[handle];
    spin_lock_irqsave(&s_close_lock, &cflags);
    if (!w->active || w->closing || !w->client.pixels || w->resize_pin ||
        (expected_gen != 0u && w->generation != expected_gen)) {
        spin_unlock_irqrestore(&s_close_lock, cflags);
        return 0;
    }
    if (w->width == width && w->height == height) {
        spin_unlock_irqrestore(&s_close_lock, cflags);
        return 1;
    }
    w->resize_pin = 1u;
    w->client_deferred_free = 0u;
    src = w->client;
    src_w = w->width;
    src_h = w->height;
    spin_unlock_irqrestore(&s_close_lock, cflags);

    if (!wm_prepare_resize_copy(&src, src_w, src_h, width, height, &replacement)) {
        spin_lock_irqsave(&s_close_lock, &cflags);
        w->resize_pin = 0u;
        deferred_free = w->client_deferred_free;
        w->client_deferred_free = 0u;
        spin_unlock_irqrestore(&s_close_lock, cflags);
        if (deferred_free)
            gfx_surface_destroy_ex(&src);
        return 0;
    }

    spin_lock_irqsave(&s_close_lock, &cflags);
    w->resize_pin = 0u;
    deferred_free = w->client_deferred_free;
    w->client_deferred_free = 0u;
    if (deferred_free || !w->active || w->closing || !w->client.pixels ||
        w->width != src_w || w->height != src_h ||
        (expected_gen != 0u && w->generation != expected_gen)) {
        spin_unlock_irqrestore(&s_close_lock, cflags);
        gfx_surface_destroy_ex(&replacement);
        if (deferred_free)
            gfx_surface_destroy_ex(&src);
        return 0;
    }
    wm_swap_surface_locked(w, &replacement, width, height,
                           &old_client, &old_shadow);
    committed_gen = w->generation;
    spin_unlock_irqrestore(&s_close_lock, cflags);

    gfx_surface_destroy_ex(&old_client);
    gfx_surface_destroy_ex(&old_shadow);
    terminal_on_window_resized(handle, committed_gen, width, height);

    ui_access_mark_dirty((int32_t)handle);
    mark_dirty();
    return 1;
}

void wm_resize_window(int handle, uint32_t width, uint32_t height)
{
    uint64_t cflags;
    uint32_t gen = 0u;

    if (handle < 0 || handle >= WM_MAX_WINDOWS)
        return;
    spin_lock_irqsave(&s_close_lock, &cflags);
    if (windows[handle].active && !windows[handle].closing)
        gen = windows[handle].generation;
    spin_unlock_irqrestore(&s_close_lock, cflags);
    if (gen == 0u)
        return;
    (void)wm_resize_window_gen(handle, gen, width, height);
}

static void wm_raise_window_locked(int handle)
{
    int32_t max_z = -1;
    uint32_t i;

    for (i = 0; i < WM_MAX_WINDOWS; i++) {
        if (windows[i].active && windows[i].z_order > max_z)
            max_z = windows[i].z_order;
    }
    windows[handle].z_order = max_z + 1;
}

void wm_raise_window(int handle)
{
    uint64_t cflags;

    if (handle < 0 || handle >= WM_MAX_WINDOWS)
        return;
    spin_lock_irqsave(&s_close_lock, &cflags);
    if (!windows[handle].active || windows[handle].closing) {
        spin_unlock_irqrestore(&s_close_lock, cflags);
        return;
    }
    wm_raise_window_locked(handle);
    spin_unlock_irqrestore(&s_close_lock, cflags);
    mark_dirty();
}

void wm_focus_window(int handle)
{
    uint64_t cflags;
    int new_focus;
    int needs_restore = 0;

    spin_lock_irqsave(&s_close_lock, &cflags);
    if (handle >= 0 && handle < WM_MAX_WINDOWS &&
        windows[handle].active && !windows[handle].closing &&
        (windows[handle].flags & WM_FLAG_MINIMIZED)) {
        needs_restore = 1;
    }
    if (needs_restore) {
        spin_unlock_irqrestore(&s_close_lock, cflags);
        wm_restore(handle);
        return;
    }

    new_focus = focused_window;
    if (handle >= 0 && handle < WM_MAX_WINDOWS &&
        windows[handle].active && !windows[handle].closing &&
        (windows[handle].flags & WM_FLAG_VISIBLE)) {
        new_focus = handle;
    } else if (handle < 0) {
        new_focus = -1;
    }

    wm_apply_focus_locked(new_focus);
    spin_unlock_irqrestore(&s_close_lock, cflags);

    ui_access_mark_dirty(-1);
    mark_dirty();
}

void wm_minimize(int handle)
{
    struct wm_window *w;
    uint64_t cflags;
    char title_copy[WM_TITLE_MAX];
    int32_t sx = 0, sy = 0;
    uint32_t sw = 0u, sh = 0u;
    uint8_t pre_min_max = 0u;
    uint32_t scr_h;

    if (handle < 0 || handle >= WM_MAX_WINDOWS)
        return;

    w = &windows[handle];
    spin_lock_irqsave(&s_close_lock, &cflags);
    if (!wm_can_minimize(w) || (w->flags & WM_FLAG_MINIMIZED)) {
        spin_unlock_irqrestore(&s_close_lock, cflags);
        return;
    }

    if (!(w->flags & (WM_FLAG_MAXIMIZED | WM_FLAG_SNAPPED)) || !w->saved_valid) {
        w->saved_x = w->x;
        w->saved_y = w->y;
        w->saved_w = w->width;
        w->saved_h = w->height;
        w->saved_valid = 1u;
    }
    w->pre_min_maximized = (w->flags & WM_FLAG_MAXIMIZED) ? 1u : 0u;
    w->flags |= WM_FLAG_MINIMIZED;
    w->flags &= ~(WM_FLAG_VISIBLE | WM_FLAG_FOCUSED);
    w->close_hover = 0;
    w->min_hover = 0;
    w->max_hover = 0;

    if (focused_window == handle) {
        int best = wm_pick_top_visible_locked(handle);
        wm_apply_focus_locked(best);
    }

    sx = w->saved_x;
    sy = w->saved_y;
    sw = w->saved_w;
    sh = w->saved_h;
    pre_min_max = w->pre_min_maximized;
    str_copy(title_copy, w->title, WM_TITLE_MAX);
    spin_unlock_irqrestore(&s_close_lock, cflags);

    end_drag(w);
    if (s_last_tb_click_handle == handle)
        reset_dblclick_state();

    scr_h = wm_screen_height();
    drag_force_full_swap = 1u;
    wm_anim_minimize(handle, 0,
                     (int32_t)(scr_h > (uint32_t)TASKBAR_H ? scr_h - (uint32_t)TASKBAR_H : 0u),
                     48u, (uint32_t)TASKBAR_H);
    wm_persist_window_state(title_copy, WM_STATE_MINIMIZED, pre_min_max,
                            sx, sy, sw, sh);
    wm_queue_transition_log(handle, WM_TLOG_MINIMIZE, sx, sy, sw, sh);
    ui_access_mark_dirty(-1);
    mark_dirty();
}

void wm_maximize(int handle)
{
    struct wm_window *w;
    uint64_t cflags;
    uint32_t uw = 0u, uh = 0u, cw = 0u, ch = 0u;
    uint32_t gen = 0u;
    int32_t old_x = 0, old_y = 0;
    uint32_t old_w = 0u, old_h = 0u;
    uint32_t snap_flags = 0u;
    int32_t sx, sy;
    uint32_t sw, sh;
    char title_copy[WM_TITLE_MAX];
    gfx_surface_t src = {0};
    gfx_surface_t replacement = {0};
    gfx_surface_t old_client = {0};
    gfx_surface_t old_shadow = {0};
    int need_alloc = 0;
    uint8_t deferred_free = 0u;

    if (handle < 0 || handle >= WM_MAX_WINDOWS)
        return;

    w = &windows[handle];
    spin_lock_irqsave(&s_close_lock, &cflags);
    if (!wm_can_maximize(w) || w->resize_pin || !w->client.pixels ||
        ((w->flags & WM_FLAG_MAXIMIZED) && !(w->flags & WM_FLAG_MINIMIZED))) {
        spin_unlock_irqrestore(&s_close_lock, cflags);
        return;
    }
    gen = w->generation;
    snap_flags = w->flags;
    old_x = w->x;
    old_y = w->y;
    old_w = w->width;
    old_h = w->height;
    if (!wm_compute_usable_outer(&uw, &uh) ||
        !wm_outer_to_client(snap_flags, uw, uh, &cw, &ch)) {
        spin_unlock_irqrestore(&s_close_lock, cflags);
        return;
    }
    need_alloc = !(old_w == cw && old_h == ch);
    if (need_alloc) {
        w->resize_pin = 1u;
        w->client_deferred_free = 0u;
        src = w->client;
    }
    spin_unlock_irqrestore(&s_close_lock, cflags);

    end_drag(w);

    if (need_alloc && !wm_prepare_resize_copy(&src, old_w, old_h, cw, ch, &replacement)) {
        spin_lock_irqsave(&s_close_lock, &cflags);
        w->resize_pin = 0u;
        deferred_free = w->client_deferred_free;
        w->client_deferred_free = 0u;
        spin_unlock_irqrestore(&s_close_lock, cflags);
        if (deferred_free)
            gfx_surface_destroy_ex(&src);
        return;
    }

    spin_lock_irqsave(&s_close_lock, &cflags);
    if (need_alloc) {
        w->resize_pin = 0u;
        deferred_free = w->client_deferred_free;
        w->client_deferred_free = 0u;
    }
    if (deferred_free || !wm_can_maximize(w) || w->generation != gen ||
        w->flags != snap_flags || !w->client.pixels ||
        w->x != old_x || w->y != old_y ||
        w->width != old_w || w->height != old_h) {
        spin_unlock_irqrestore(&s_close_lock, cflags);
        if (need_alloc) {
            gfx_surface_destroy_ex(&replacement);
            if (deferred_free)
                gfx_surface_destroy_ex(&src);
        }
        return;
    }
    if (need_alloc) {
        wm_swap_surface_locked(w, &replacement, cw, ch,
                               &old_client, &old_shadow);
    }
    if (!(w->flags & (WM_FLAG_MAXIMIZED | WM_FLAG_SNAPPED)) || !w->saved_valid) {
        w->saved_x = old_x;
        w->saved_y = old_y;
        w->saved_w = old_w;
        w->saved_h = old_h;
        w->saved_valid = 1u;
    }
    w->x = 0;
    w->y = 0;
    w->pre_min_maximized = 0u;
    w->close_hover = 0;
    w->min_hover = 0;
    w->max_hover = 0;
    w->acrylic_dirty = 1;
    w->flags |= (WM_FLAG_MAXIMIZED | WM_FLAG_VISIBLE);
    w->flags &= ~(WM_FLAG_MINIMIZED | WM_FLAG_SNAPPED);
    wm_raise_window_locked(handle);
    wm_apply_focus_locked(handle);
    sx = w->saved_x;
    sy = w->saved_y;
    sw = w->saved_w;
    sh = w->saved_h;
    str_copy(title_copy, w->title, WM_TITLE_MAX);
    spin_unlock_irqrestore(&s_close_lock, cflags);

    if (need_alloc) {
        gfx_surface_destroy_ex(&old_client);
        gfx_surface_destroy_ex(&old_shadow);
        terminal_on_window_resized(handle, gen, cw, ch);
    }

    drag_force_full_swap = 1u;
    wm_anim_maximize(handle);
    wm_persist_window_state(title_copy, WM_STATE_MAXIMIZED, 0u,
                            sx, sy, sw, sh);
    wm_queue_transition_log(handle, WM_TLOG_MAXIMIZE, sx, sy, sw, sh);
    ui_access_mark_dirty(-1);
    mark_dirty();
}

void wm_restore(int handle)
{
    struct wm_window *w;
    uint64_t cflags;
    char title_copy[WM_TITLE_MAX];
    int32_t nx, ny;
    uint32_t nw, nh;
    int32_t log_x = 0, log_y = 0;
    uint32_t log_w = 0u, log_h = 0u;
    uint32_t new_state = WM_STATE_RESTORED;
    uint32_t gen = 0u;
    uint32_t snap_flags = 0u;
    uint8_t snap_pre_min_max = 0u;
    uint8_t snap_saved_valid = 0u;
    int32_t snap_sx = 0, snap_sy = 0, snap_x = 0, snap_y = 0;
    uint32_t snap_sw = 0u, snap_sh = 0u, snap_w = 0u, snap_h = 0u;
    gfx_surface_t src = {0};
    gfx_surface_t replacement = {0};
    gfx_surface_t old_client = {0};
    gfx_surface_t old_shadow = {0};
    uint8_t deferred_free = 0u;

    if (handle < 0 || handle >= WM_MAX_WINDOWS)
        return;

    w = &windows[handle];
    spin_lock_irqsave(&s_close_lock, &cflags);
    if (!w->active || w->closing || w->resize_pin || !w->client.pixels) {
        spin_unlock_irqrestore(&s_close_lock, cflags);
        return;
    }
    gen = w->generation;
    snap_flags = w->flags;
    snap_pre_min_max = w->pre_min_maximized;
    snap_saved_valid = w->saved_valid;
    snap_sx = w->saved_x;
    snap_sy = w->saved_y;
    snap_sw = w->saved_w;
    snap_sh = w->saved_h;
    snap_x = w->x;
    snap_y = w->y;
    snap_w = w->width;
    snap_h = w->height;

    if (snap_flags & WM_FLAG_MINIMIZED) {
        uint32_t uw = 0u, uh = 0u, cw = 0u, ch = 0u;
        int restore_max = (snap_pre_min_max != 0u) &&
                          wm_flags_can_maximize(snap_flags) &&
                          wm_compute_usable_outer(&uw, &uh) &&
                          wm_outer_to_client(snap_flags, uw, uh, &cw, &ch);
        int32_t tx = restore_max ? 0 : (snap_saved_valid && !(snap_flags & WM_FLAG_SNAPPED) ? snap_sx : snap_x);
        int32_t ty = restore_max ? 0 : (snap_saved_valid && !(snap_flags & WM_FLAG_SNAPPED) ? snap_sy : snap_y);
        uint32_t tw = restore_max ? cw : (snap_saved_valid && !(snap_flags & WM_FLAG_SNAPPED) ? snap_sw : snap_w);
        uint32_t th = restore_max ? ch : (snap_saved_valid && !(snap_flags & WM_FLAG_SNAPPED) ? snap_sh : snap_h);
        int need_alloc = (tw != snap_w || th != snap_h);

        if (need_alloc) {
            w->resize_pin = 1u;
            w->client_deferred_free = 0u;
            src = w->client;
        }
        spin_unlock_irqrestore(&s_close_lock, cflags);

        if (need_alloc && !wm_prepare_resize_copy(&src, snap_w, snap_h, tw, th, &replacement)) {
            spin_lock_irqsave(&s_close_lock, &cflags);
            w->resize_pin = 0u;
            deferred_free = w->client_deferred_free;
            w->client_deferred_free = 0u;
            spin_unlock_irqrestore(&s_close_lock, cflags);
            if (deferred_free)
                gfx_surface_destroy_ex(&src);
            return;
        }

        spin_lock_irqsave(&s_close_lock, &cflags);
        if (need_alloc) {
            w->resize_pin = 0u;
            deferred_free = w->client_deferred_free;
            w->client_deferred_free = 0u;
        }
        if (deferred_free || !w->active || w->closing || w->generation != gen ||
            w->flags != snap_flags || !w->client.pixels ||
            w->x != snap_x || w->y != snap_y ||
            w->width != snap_w || w->height != snap_h ||
            w->pre_min_maximized != snap_pre_min_max ||
            w->saved_valid != snap_saved_valid ||
            w->saved_x != snap_sx || w->saved_y != snap_sy ||
            w->saved_w != snap_sw || w->saved_h != snap_sh) {
            spin_unlock_irqrestore(&s_close_lock, cflags);
            if (need_alloc) {
                gfx_surface_destroy_ex(&replacement);
                if (deferred_free)
                    gfx_surface_destroy_ex(&src);
            }
            return;
        }
        if (need_alloc) {
            wm_swap_surface_locked(w, &replacement, tw, th,
                                   &old_client, &old_shadow);
        }
        w->x = tx;
        w->y = ty;
        w->close_hover = 0;
        w->min_hover = 0;
        w->max_hover = 0;
        if (restore_max) {
            w->flags &= ~(WM_FLAG_MINIMIZED | WM_FLAG_SNAPPED);
            w->flags |= (WM_FLAG_VISIBLE | WM_FLAG_MAXIMIZED);
            nx = w->saved_valid ? w->saved_x : w->x;
            ny = w->saved_valid ? w->saved_y : w->y;
            nw = w->saved_valid ? w->saved_w : w->width;
            nh = w->saved_valid ? w->saved_h : w->height;
            new_state = WM_STATE_MAXIMIZED;
        } else {
            w->flags &= ~(WM_FLAG_MINIMIZED | WM_FLAG_MAXIMIZED);
            w->flags |= WM_FLAG_VISIBLE;
            nx = w->x;
            ny = w->y;
            nw = w->width;
            nh = w->height;
            new_state = WM_STATE_RESTORED;
        }
        w->pre_min_maximized = 0u;
        w->acrylic_dirty = 1;
        wm_raise_window_locked(handle);
        wm_apply_focus_locked(handle);
        log_x = w->x;
        log_y = w->y;
        log_w = w->width;
        log_h = w->height;
        str_copy(title_copy, w->title, WM_TITLE_MAX);
        spin_unlock_irqrestore(&s_close_lock, cflags);

        if (need_alloc) {
            gfx_surface_destroy_ex(&old_client);
            gfx_surface_destroy_ex(&old_shadow);
            terminal_on_window_resized(handle, gen, tw, th);
        }

        drag_force_full_swap = 1u;
        wm_anim_restore(handle);
        wm_persist_window_state(title_copy, new_state, 0u, nx, ny, nw, nh);
        wm_queue_transition_log(handle, WM_TLOG_RESTORE, log_x, log_y, log_w, log_h);
        ui_access_mark_dirty(-1);
        mark_dirty();
        return;
    }

    if (snap_flags & (WM_FLAG_MAXIMIZED | WM_FLAG_SNAPPED)) {
        int need_alloc = !(snap_w == snap_sw && snap_h == snap_sh);

        if (!snap_saved_valid) {
            spin_unlock_irqrestore(&s_close_lock, cflags);
            return;
        }
        if (need_alloc) {
            w->resize_pin = 1u;
            w->client_deferred_free = 0u;
            src = w->client;
        }
        spin_unlock_irqrestore(&s_close_lock, cflags);

        end_drag(w);

        if (need_alloc && !wm_prepare_resize_copy(&src, snap_w, snap_h, snap_sw, snap_sh, &replacement)) {
            spin_lock_irqsave(&s_close_lock, &cflags);
            w->resize_pin = 0u;
            deferred_free = w->client_deferred_free;
            w->client_deferred_free = 0u;
            spin_unlock_irqrestore(&s_close_lock, cflags);
            if (deferred_free)
                gfx_surface_destroy_ex(&src);
            return;
        }

        spin_lock_irqsave(&s_close_lock, &cflags);
        if (need_alloc) {
            w->resize_pin = 0u;
            deferred_free = w->client_deferred_free;
            w->client_deferred_free = 0u;
        }
        if (deferred_free || !w->active || w->closing || w->generation != gen ||
            w->flags != snap_flags || !w->client.pixels ||
            w->width != snap_w || w->height != snap_h ||
            w->saved_valid != snap_saved_valid ||
            w->saved_x != snap_sx || w->saved_y != snap_sy ||
            w->saved_w != snap_sw || w->saved_h != snap_sh) {
            spin_unlock_irqrestore(&s_close_lock, cflags);
            if (need_alloc) {
                gfx_surface_destroy_ex(&replacement);
                if (deferred_free)
                    gfx_surface_destroy_ex(&src);
            }
            return;
        }
        if (need_alloc) {
            wm_swap_surface_locked(w, &replacement, snap_sw, snap_sh,
                                   &old_client, &old_shadow);
        }
        w->x = snap_sx;
        w->y = snap_sy;
        w->close_hover = 0;
        w->min_hover = 0;
        w->max_hover = 0;
        w->flags &= ~(WM_FLAG_MAXIMIZED | WM_FLAG_SNAPPED);
        w->acrylic_dirty = 1;
        nx = w->x;
        ny = w->y;
        nw = w->width;
        nh = w->height;
        str_copy(title_copy, w->title, WM_TITLE_MAX);
        spin_unlock_irqrestore(&s_close_lock, cflags);

        if (need_alloc) {
            gfx_surface_destroy_ex(&old_client);
            gfx_surface_destroy_ex(&old_shadow);
            terminal_on_window_resized(handle, gen, snap_sw, snap_sh);
        }

        drag_force_full_swap = 1u;
        wm_anim_restore(handle);
        wm_persist_window_state(title_copy, WM_STATE_RESTORED, 0u,
                                nx, ny, nw, nh);
        wm_queue_transition_log(handle, WM_TLOG_RESTORE, nx, ny, nw, nh);
        ui_access_mark_dirty(-1);
        mark_dirty();
        return;
    }

    spin_unlock_irqrestore(&s_close_lock, cflags);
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

int wm_get_window_saved_rect(int handle, int32_t *x, int32_t *y,
                             uint32_t *w, uint32_t *h)
{
    if (!x || !y || !w || !h)
        return -2;
    if (handle < 0 || handle >= WM_MAX_WINDOWS || !windows[handle].active ||
        !windows[handle].saved_valid)
        return -1;
    *x = windows[handle].saved_x;
    *y = windows[handle].saved_y;
    *w = windows[handle].saved_w;
    *h = windows[handle].saved_h;
    return 0;
}

uint32_t wm_get_window_flags(int handle)
{
    if (handle < 0 || handle >= WM_MAX_WINDOWS || !windows[handle].active)
        return 0u;
    return windows[handle].flags;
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

int wm_bump_input_focus_if_active(int32_t handle, uint32_t gen)
{
    uint64_t cflags;
    int bumped = 0;

    if (gen == 0u || handle < 0 || handle >= WM_MAX_WINDOWS)
        return 0;

    spin_lock_irqsave(&s_close_lock, &cflags);
    if (focused_window == (int)handle &&
        windows[handle].active && !windows[handle].closing &&
        (windows[handle].flags & WM_FLAG_VISIBLE) &&
        !(windows[handle].flags & WM_FLAG_MINIMIZED) &&
        windows[handle].generation == gen) {
        s_input_focus_rev++;
        bumped = 1;
    }
    spin_unlock_irqrestore(&s_close_lock, cflags);
    return bumped;
}

int wm_snapshot_window(int handle, uint32_t expected_gen, wm_window_snapshot_t *out)
{
    uint64_t cflags;
    struct wm_window *w;

    if (!out)
        return -2;
    if (handle < 0 || handle >= WM_MAX_WINDOWS)
        return -1;

    w = &windows[handle];
    spin_lock_irqsave(&s_close_lock, &cflags);
    if (!w->active || w->closing || w->generation == 0u ||
        (expected_gen != 0u && w->generation != expected_gen)) {
        spin_unlock_irqrestore(&s_close_lock, cflags);
        return -1;
    }
    out->handle = (int32_t)handle;
    out->generation = w->generation;
    out->x = w->x;
    out->y = w->y;
    out->width = w->width;
    out->height = w->height;
    out->flags = w->flags;
    str_copy(out->title, w->title, WM_TITLE_MAX);
    str_copy(out->accessible_desc, w->accessible_desc, WM_ACCESSIBLE_DESC_MAX);
    str_copy(out->inventory_id, w->inventory_id, WM_INVENTORY_ID_MAX);
    spin_unlock_irqrestore(&s_close_lock, cflags);
    return 0;
}

int wm_set_window_accessible_metadata(int handle, const char *description,
                                      const char *inventory_id)
{
    uint64_t cflags;
    struct wm_window *w;

    if (handle < 0 || handle >= WM_MAX_WINDOWS)
        return -1;
    if (!ui_access_inventory_id_fits(inventory_id))
        return -1;

    w = &windows[handle];
    spin_lock_irqsave(&s_close_lock, &cflags);
    if (!w->active || w->closing) {
        spin_unlock_irqrestore(&s_close_lock, cflags);
        return -1;
    }
    str_copy(w->accessible_desc, description ? description : "", WM_ACCESSIBLE_DESC_MAX);
    str_copy(w->inventory_id, inventory_id ? inventory_id : "", WM_INVENTORY_ID_MAX);
    spin_unlock_irqrestore(&s_close_lock, cflags);
    ui_access_mark_dirty((int32_t)handle);
    return 0;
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
        windows[focused_window].active && !windows[focused_window].closing &&
        (windows[focused_window].flags & WM_FLAG_VISIBLE) &&
        !(windows[focused_window].flags & WM_FLAG_MINIMIZED)) {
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
            wm_finish_destroy_slot((int)i, 0);
            destroyed++;
        }
    }
    if (destroyed > 0 && ui_access_ready())
        ui_access_flush_dirty_quiet();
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

        if (ev.pressed && ctrl_char != 0) {
            int key_rc = ctrl_handle_key_for(focused, focused_gen, cur_focus_rev, ctrl_char);

            if (key_rc == CTRL_KEY_STALE)
                return 0;
            if (key_rc)
                return 1;
        }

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
        focused >= 0 && ev.pressed && ctrl_char != 0) {
        int key_rc = ctrl_handle_key_for(focused, focused_gen, cur_focus_rev, ctrl_char);

        if (key_rc == CTRL_KEY_STALE)
            return 0;
        if (key_rc)
            return 1;
    }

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

int wm_test_create_window_ex(const char *title, int32_t x, int32_t y,
                             uint32_t width, uint32_t height, uint32_t flags)
{
    uint8_t saved = wm_ready;
    wm_ready = 1;
    int handle = wm_create_window(title, x, y, width, height, flags);
    wm_ready = saved;
    return handle;
}

void wm_test_set_screen_size(uint32_t width, uint32_t height)
{
    if (width == 0u && height == 0u) {
        s_test_screen_override = 1u;
        s_test_screen_w = 0u;
        s_test_screen_h = 0u;
    } else {
        s_test_screen_override = 1u;
        s_test_screen_w = width;
        s_test_screen_h = height;
    }
}

void wm_test_set_clock_fn(uint64_t (*fn)(void))
{
    s_test_clock_fn = fn;
}

void wm_test_set_fail_next_resize(int fail)
{
    s_test_fail_next_resize = fail ? 1 : 0;
}

void wm_test_get_button_hover(int handle, uint8_t *close_h,
                              uint8_t *max_h, uint8_t *min_h)
{
    if (handle < 0 || handle >= WM_MAX_WINDOWS || !windows[handle].active) {
        if (close_h) *close_h = 0u;
        if (max_h) *max_h = 0u;
        if (min_h) *min_h = 0u;
        return;
    }
    if (close_h) *close_h = windows[handle].close_hover;
    if (max_h) *max_h = windows[handle].max_hover;
    if (min_h) *min_h = windows[handle].min_hover;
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
        windows[i].resize_pin = 0u;
        windows[i].client_deferred_free = 0u;
        gfx_surface_destroy_ex(&windows[i].client);
        gfx_surface_destroy_ex(&windows[i].shadow.mask);
        windows[i].flags = 0;
        windows[i].x = 0;
        windows[i].y = 0;
        windows[i].width = 0;
        windows[i].height = 0;
        windows[i].saved_x = 0;
        windows[i].saved_y = 0;
        windows[i].saved_w = 0;
        windows[i].saved_h = 0;
        windows[i].saved_valid = 0;
        windows[i].pre_min_maximized = 0;
        windows[i].z_order = 0;
        windows[i].dragging = 0;
        windows[i].close_hover = 0;
        windows[i].min_hover = 0;
        windows[i].max_hover = 0;
        windows[i].title[0] = '\0';
    }
    focused_window = -1;
    wm_clear_drag_dirty_rect();
    prev_buttons = 0;
    reset_dblclick_state();
    s_test_screen_override = 0u;
    s_test_screen_w = 0u;
    s_test_screen_h = 0u;
    s_test_clock_fn = (uint64_t (*)(void))0;
    s_test_fail_next_resize = 0;
    {
        uint64_t tflags;
        spin_lock_irqsave(&s_tlog_lock, &tflags);
        s_tlog_head = 0u;
        s_tlog_tail = 0u;
        s_tlog_count = 0u;
        spin_unlock_irqrestore(&s_tlog_lock, tflags);
    }
    __atomic_store_n(&s_pending_close_count, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&s_live_desktop, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&s_hotkey_handler, (input_hotkey_fn)0, __ATOMIC_RELEASE);
}

int wm_test_install_window(int32_t x, int32_t y, uint32_t w, uint32_t h)
{
    uint32_t i;
    for (i = 0; i < WM_MAX_WINDOWS; i++) {
        if (!windows[i].active && !windows[i].closing && !windows[i].resize_pin) {
            uint64_t cflags;
            windows[i].x = x;
            windows[i].y = y;
            windows[i].width = w;
            windows[i].height = h;
            windows[i].saved_x = x;
            windows[i].saved_y = y;
            windows[i].saved_w = w;
            windows[i].saved_h = h;
            windows[i].saved_valid = 1u;
            windows[i].pre_min_maximized = 0u;
            gfx_surface_destroy_ex(&windows[i].client);
            gfx_surface_destroy_ex(&windows[i].shadow.mask);
            windows[i].flags = WM_FLAG_VISIBLE | WM_FLAG_DECORATED;
            windows[i].z_order = (int32_t)i;
            windows[i].dragging = 0;
            windows[i].close_hover = 0;
            windows[i].min_hover = 0;
            windows[i].max_hover = 0;
            str_copy(windows[i].title, "test", WM_TITLE_MAX);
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
    int maximized = (w->flags & WM_FLAG_MAXIMIZED) != 0;
    uint32_t corner_r = maximized ? 0u : (uint32_t)WM_CORNER_RADIUS;

    /* Safety: skip if window position is off-screen */
    if (w->x < -2 || w->y < -2)
        return;

    gfx_surface_init(&scr, fb_get_backbuffer(),
                     fb_get_width(), fb_get_height(), fb_get_stride());

    /* ---- 1. Drop shadow (dropped when maximized per shell.md#window-chrome) ---- */
    if (!maximized) {
        gfx_cached_shadow(&w->shadow, &scr, w->x, w->y,
                        ow, oh,
                        focused ? 10 : 5,
                        corner_r,
                        0, focused ? 3 : 2,
                        focused ? 0x78000000 : 0x40000000);
    }

    /* ---- 2 & 3. Border + Body fill ----
     * Maximized windows have square corners and blit_client() immediately
     * overwrites the full client rectangle, so draw ONLY the 1 px outer
     * border strips instead of filling the full client area twice. */
    {
        uint32_t border_color = focused ? WM_COLOR_BORDER_ACTIVE
                                        : WM_COLOR_BORDER_INACTIVE;
        if (maximized) {
            if (ow > 0u && oh > 0u) {
                gfx_fill_rect(&scr, (uint32_t)w->x, (uint32_t)w->y,
                              ow, 1u, border_color);
                gfx_fill_rect(&scr, (uint32_t)w->x, (uint32_t)(w->y + (int32_t)oh - 1),
                              ow, 1u, border_color);
                gfx_fill_rect(&scr, (uint32_t)w->x, (uint32_t)w->y,
                              1u, oh, border_color);
                gfx_fill_rect(&scr, (uint32_t)(w->x + (int32_t)ow - 1), (uint32_t)w->y,
                              1u, oh, border_color);
            }
        } else {
            /* Rounded border + inset body fill for restored windows */
            gfx_fill_rounded_rect(&scr,
                                  (uint32_t)w->x, (uint32_t)w->y,
                                  ow, oh,
                                  corner_r, border_color);
            if (ow > 2 && oh > 2) {
                uint32_t inner_r = (corner_r > 1) ? corner_r - 1 : 0;
                gfx_fill_rounded_rect(&scr,
                                      (uint32_t)(w->x + 1), (uint32_t)(w->y + 1),
                                      ow - 2, oh - 2,
                                      inner_r, WM_COLOR_CLIENT_BG);
            }
        }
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
        uint32_t inner_r = (corner_r > 1) ? corner_r - 1 : 0;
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
            /* Don't overlap buttons -- share eligibility with hit tests */
            int32_t num_btns = 1 + (wm_can_minimize(w) ? 1 : 0) +
                               (wm_can_maximize(w) ? 1 : 0);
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
                if (corner_r > 0u) {
                    /* Rounded rect for entire button, then square off all
                     * corners except top-right to match window chrome shape */
                    gfx_fill_rounded_rect(&scr, (uint32_t)bx, (uint32_t)btn_y,
                                          WM_BTN_WIDTH, (uint32_t)btn_h,
                                          corner_r, WM_COLOR_CLOSE_HOVER_BG);
                    /* Square off left side (covers top-left + bottom-left corners) */
                    gfx_fill_rect(&scr, (uint32_t)bx, (uint32_t)btn_y,
                                  corner_r, (uint32_t)btn_h,
                                  WM_COLOR_CLOSE_HOVER_BG);
                    /* Square off bottom-right corner */
                    gfx_fill_rect(&scr, (uint32_t)(bx + (int32_t)WM_BTN_WIDTH - (int32_t)corner_r),
                                  (uint32_t)(btn_y + btn_h - (int32_t)corner_r),
                                  corner_r, corner_r,
                                  WM_COLOR_CLOSE_HOVER_BG);
                } else {
                    gfx_fill_rect(&scr, (uint32_t)bx, (uint32_t)btn_y,
                                  WM_BTN_WIDTH, (uint32_t)btn_h,
                                  WM_COLOR_CLOSE_HOVER_BG);
                }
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

        /* Maximize button -- only for maximize-eligible windows */
        if (wm_can_maximize(w)) {
            int32_t bx = w->x + (int32_t)ow - 2 * (int32_t)WM_BTN_WIDTH;

            if (w->max_hover) {
                gfx_fill_rect_alpha(&scr, (uint32_t)bx, (uint32_t)btn_y,
                                    WM_BTN_WIDTH, (uint32_t)btn_h,
                                    WM_COLOR_BTN_HOVER_BG);
            }

            /* □ maximize glyph or two-offset-squares restore glyph */
            {
                int32_t cx = bx + ((int32_t)WM_BTN_WIDTH - 10) / 2;
                int32_t cy = btn_y + (btn_h - 10) / 2;
                if (maximized) {
                    /* Front square (8x8 at bottom-left) */
                    gfx_draw_line(&scr, cx, cy + 2, cx + 7, cy + 2, 1, glyph_color);
                    gfx_draw_line(&scr, cx, cy + 9, cx + 7, cy + 9, 1, glyph_color);
                    gfx_draw_line(&scr, cx, cy + 2, cx, cy + 9, 1, glyph_color);
                    gfx_draw_line(&scr, cx + 7, cy + 2, cx + 7, cy + 9, 1, glyph_color);
                    /* Back square top + right edges (offset +2,-2) */
                    gfx_draw_line(&scr, cx + 2, cy, cx + 9, cy, 1, glyph_color);
                    gfx_draw_line(&scr, cx + 9, cy, cx + 9, cy + 7, 1, glyph_color);
                    gfx_draw_line(&scr, cx + 2, cy, cx + 2, cy + 2, 1, glyph_color);
                    gfx_draw_line(&scr, cx + 7, cy + 7, cx + 9, cy + 7, 1, glyph_color);
                } else {
                    gfx_draw_line(&scr, cx, cy, cx + 9, cy, 1, glyph_color);
                    gfx_draw_line(&scr, cx, cy + 9, cx + 9, cy + 9, 1, glyph_color);
                    gfx_draw_line(&scr, cx, cy, cx, cy + 9, 1, glyph_color);
                    gfx_draw_line(&scr, cx + 9, cy, cx + 9, cy + 9, 1, glyph_color);
                }
            }
        }

        /* Minimize button -- only for minimize-eligible windows */
        if (wm_can_minimize(w)) {
            int32_t bx = min_button_x(w);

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
    uint32_t inner_r = 0u;
    uint32_t top_h = w->height;

    /* Safety: skip if client area starts at negative coordinates */
    if (cx < 0 || cy < 0 || w->width == 0u || w->height == 0u || !w->client.pixels)
        return;

    /* For decorated non-maximized windows, blit the full client height while
     * clipping ONLY the bottom-left and bottom-right pixels outside the rounded
     * inner corner contour (preserving all bottom-center client scanlines). */
    if ((w->flags & WM_FLAG_DECORATED) && !(w->flags & WM_FLAG_MAXIMIZED)) {
        inner_r = (WM_CORNER_RADIUS > 1) ? (uint32_t)(WM_CORNER_RADIUS - 1) : 0u;
        if (inner_r > 0u && w->height > inner_r)
            top_h = w->height - inner_r;
        else
            inner_r = 0u;
    }

    /* Fast row-level copy for the unclipped upper body */
    fb_blit((uint32_t)cx, (uint32_t)cy,
            w->client.pixels, w->width, top_h, w->client.stride);

    /* Clipped bottom corner rows: match gfx_fill_rounded_rect's half-pixel
     * center coverage (dy = 2*(r - edge) - 1, inset = r - floor(sqrt(4*r^2 - dy^2)/2))
     * so every solid interior client pixel is blitted without overwriting AA corners. */
    if (inner_r > 0u) {
        uint32_t i;
        for (i = 0u; i < inner_r; i++) {
            uint32_t row = top_h + i;
            uint32_t edge = (inner_r - 1u) - i;
            uint32_t dy = 2u * (inner_r - edge) - 1u;
            uint32_t rem = 4u * inner_r * inner_r - dy * dy;
            uint32_t half_dx = inner_r;
            uint32_t inset;

            while (half_dx > 0u && (4u * half_dx * half_dx > rem))
                half_dx--;
            inset = inner_r - half_dx;
            if (inset * 2u < w->width) {
                fb_blit((uint32_t)cx + inset,
                        (uint32_t)cy + row,
                        &w->client.pixels[(uint64_t)row * w->client.stride + inset],
                        w->width - inset * 2u, 1u, w->client.stride);
            }
        }
    }
}

/* Sort order for compositing -- sort active windows by z_order, ascending */
static void get_sorted_order(int *order, int *count)
{
    int n = 0;
    uint32_t i;
    int j, k;

    /* Collect active visible non-minimized window indices */
    for (i = 0; i < WM_MAX_WINDOWS; i++) {
        if (windows[i].active && (windows[i].flags & WM_FLAG_VISIBLE) &&
            !(windows[i].flags & WM_FLAG_MINIMIZED))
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

        /* Repair side borders after blit_client for rounded restored windows.
         * Maximized windows draw exact 1 px outer border strips that
         * blit_client never overwrites, so skip redundant side repaints. */
        if ((w->flags & WM_FLAG_DECORATED) && !(w->flags & WM_FLAG_MAXIMIZED)) {
            uint32_t ow2 = outer_width(w);
            int focused2 = (w->flags & WM_FLAG_FOCUSED) != 0;
            uint32_t bc = focused2 ? WM_COLOR_BORDER_ACTIVE
                                   : WM_COLOR_BORDER_INACTIVE;
            uint32_t eff_r = (w->flags & WM_FLAG_MAXIMIZED) ? 0u : (uint32_t)WM_CORNER_RADIUS;
            uint32_t border_h = (w->height > eff_r)
                              ? (w->height - eff_r + (uint32_t)WM_BORDER_WIDTH)
                              : (uint32_t)WM_BORDER_WIDTH;
            /* Left border (client area portion) */
            fb_fill_rect((uint32_t)w->x,
                         (uint32_t)(w->y + (int32_t)WM_TITLEBAR_HEIGHT),
                         1, border_h, bc);
            /* Right border (client area portion) */
            fb_fill_rect((uint32_t)(w->x + (int32_t)ow2 - 1),
                         (uint32_t)(w->y + (int32_t)WM_TITLEBAR_HEIGHT),
                         1, border_h, bc);
        }
    }

    /* Draw taskbar on top of everything */
    desktop_draw_taskbar();

    /* Draw start menu if open (overlays taskbar) */
    desktop_draw_start_menu();

    /* Drain any pending semantic mutations quietly (1 atomic load when clean;
     * zero work on paint-only frames and zero synchronous serial I/O). */
    if (ui_access_ready())
        ui_access_flush_dirty_quiet();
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

static void wm_refresh_caption_hover(int32_t mx, int32_t my)
{
    uint32_t i;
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
            /* A caption hover change on a non-dragged window lies outside any
             * active partial-drag rectangle; force a full swap so stale button
             * highlights on another window are always erased. */
            if (!windows[i].dragging)
                drag_force_full_swap = 1;
            mark_dirty();
        }
    }
}

#ifdef KERNEL_TESTS
static uint8_t s_wm_test_last_buttons = 0u;

uint8_t wm_test_get_last_buttons(void)
{
    return s_wm_test_last_buttons;
}
#endif

/* Returns 1 when the event was delivered to a window's controls, 0 when it was not. */
static int wm_route_mouse(int32_t mx, int32_t my, uint8_t buttons, uint64_t event_ns)
{
    int delivered = 0;
    uint8_t left_pressed  = (buttons & MOUSE_BTN_LEFT) &&
                            !(prev_buttons & MOUSE_BTN_LEFT);
    uint8_t left_released = !(buttons & MOUSE_BTN_LEFT) &&
                            (prev_buttons & MOUSE_BTN_LEFT);
    uint8_t left_held     = (buttons & MOUSE_BTN_LEFT);
    uint32_t i;

#ifdef KERNEL_TESTS
    s_wm_test_last_buttons = buttons;
#endif
    prev_buttons = buttons;

    /* Cancel a pending titlebar double-click candidate on ANY pointer movement
     * while the button is held or at release, independent of whether a drag
     * started (covers both maximized windows and movement first reported on
     * release). */
    if (s_tb_click_down) {
        if (mx != s_last_tb_click_x || my != s_last_tb_click_y) {
            reset_dblclick_state();
        } else if (left_released || !left_held) {
            s_tb_click_down = 0u;
        }
    }

    /* Handle active drag BEFORE refreshing caption hover so drag samples sort
     * the window stack once against the updated geometry (never twice). */
    for (i = 0; i < WM_MAX_WINDOWS; i++) {
        if (windows[i].active && windows[i].dragging) {
            if (left_held || left_released) {
                int32_t new_x = mx - windows[i].drag_offset_x;
                int32_t new_y = my - windows[i].drag_offset_y;

                /* Record old rect BEFORE moving */
                int32_t  old_x = windows[i].x;
                int32_t  old_y = windows[i].y;
                uint32_t ow_px = outer_width(&windows[i]);
                uint32_t oh_px = outer_height(&windows[i]);

                /* Any pointer/window movement during a drag cancels the
                 * pending titlebar double-click candidate so a completed drag
                 * (even drag-away-and-back) is never mistaken for click 1. */
                if (new_x != old_x || new_y != old_y ||
                    mx != s_last_tb_click_x || my != s_last_tb_click_y) {
                    reset_dblclick_state();
                }

                /* Only clamp/move when the pointer actually moved away from
                 * the current anchored position: a completely stationary
                 * press+release on an oversized window at a nonzero origin
                 * must leave the window stationary. */
                if (new_x != old_x || new_y != old_y) {
                    int32_t ow = (int32_t)ow_px;
                    int32_t oh = (int32_t)oh_px;
                    int32_t sw = (int32_t)wm_screen_width();
                    int32_t sh = (int32_t)wm_screen_height();
                    uint32_t uw = 0u, uh = 0u;
                    int32_t bound_w = sw;
                    int32_t bound_h = sh;
                    int32_t max_x, max_y;

                    if (wm_compute_usable_outer(&uw, &uh)) {
                        bound_w = (int32_t)uw;
                        bound_h = (int32_t)uh;
                    }
                    max_x = (bound_w > ow) ? (bound_w - ow) : 0;
                    max_y = (bound_h > oh) ? (bound_h - oh) : 0;

                    if (new_x > max_x)         new_x = max_x;
                    if (new_y > max_y)         new_y = max_y;
                    if (new_x < 0)             new_x = 0;
                    if (new_y < 0)             new_y = 0;

                    /* Commit drag coordinates atomically under s_close_lock so
                     * concurrent wm_snapshot_window() callers never observe a torn
                     * (new_x, old_y) pair. Keep dirty-region math outside the lock. */
                    {
                        uint64_t dflags;
                        int committed_drag = 0;
                        spin_lock_irqsave(&s_close_lock, &dflags);
                        if (windows[i].active && !windows[i].closing &&
                            windows[i].dragging) {
                            windows[i].x = new_x;
                            windows[i].y = new_y;
                            committed_drag = 1;
                        }
                        spin_unlock_irqrestore(&s_close_lock, dflags);
                        if (!committed_drag)
                            continue;
                    }

                    if (new_x != old_x || new_y != old_y) {
                        ui_access_mark_dirty((int32_t)i);
                        windows[i].drag_moved = 1u;
                        /* Compute union of old and new rects as dirty region.
                         * Expand by shadow margin (blur radius + y-offset) so the
                         * shadow doesn't leave trails outside the dirty rect. */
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

                        if (drag_dirty_w > 0u && drag_dirty_h > 0u) {
                            int32_t cur_r = drag_dirty_x + (int32_t)drag_dirty_w;
                            int32_t cur_b = drag_dirty_y + (int32_t)drag_dirty_h;
                            if (drag_dirty_x < min_x) min_x = drag_dirty_x;
                            if (drag_dirty_y < min_y) min_y = drag_dirty_y;
                            if (cur_r > max_r) max_r = cur_r;
                            if (cur_b > max_b) max_b = cur_b;
                        }

                        drag_active  = 1;
                        drag_dirty_x = min_x;
                        drag_dirty_y = min_y;
                        drag_dirty_w = (uint32_t)(max_r - min_x);
                        drag_dirty_h = (uint32_t)(max_b - min_y);
                        mark_dirty();
                    }
                }

                /* Recompute caption hover once against the updated window
                 * geometry so a large drag step across the old Close rect
                 * never leaves a stale caption hover highlight. */
                wm_refresh_caption_hover(mx, my);
            }
            if (left_released) {
                uint8_t moved = windows[i].drag_moved;
                uint32_t wflags = windows[i].flags;
                int32_t px = windows[i].x;
                int32_t py = windows[i].y;
                uint32_t pw = windows[i].width;
                uint32_t ph = windows[i].height;
                char title_copy[64];
                str_copy(title_copy, windows[i].title, WM_TITLE_MAX);

                windows[i].drag_moved = 0u;
                end_drag(&windows[i]);
                /* Dialog: re-snapshot acrylic at new position */
                if (wflags & WM_FLAG_DIALOG)
                    windows[i].acrylic_dirty = 1;
                mark_dirty();
                /* Persist completed titlebar move for normal windows outside
                 * s_close_lock so recreation restores the dragged position. */
                if (moved && !(wflags & (WM_FLAG_MAXIMIZED | WM_FLAG_MINIMIZED | WM_FLAG_DIALOG))) {
                    wm_persist_window_state(title_copy, WM_STATE_RESTORED, 0u,
                                            px, py, pw, ph);
                }
            }
            return delivered;
        }
    }

    /* ---- Update button hover state (non-drag path) ----
     * Track which caption button the cursor is over (if any).
     * This drives the hover highlight rendering in draw_decorations(). */
    wm_refresh_caption_hover(mx, my);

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
                reset_dblclick_state();
                wm_destroy_window(handle);
                return delivered;
            }

            /* Minimize button click */
            if (in_min_button(w, mx, my)) {
                reset_dblclick_state();
                wm_minimize(handle);
                return delivered;
            }

            /* Maximize / restore button click */
            if (in_max_button(w, mx, my)) {
                reset_dblclick_state();
                if (w->flags & WM_FLAG_MAXIMIZED)
                    wm_restore(handle);
                else
                    wm_maximize(handle);
                wm_refresh_caption_hover(mx, my);
                return delivered;
            }

            /* Title bar click: double-click within 300 ms toggles maximize/restore
             * on maximize-eligible windows; single click (and rapid clicks on
             * non-maximizable movable windows like dialogs) starts drag when
             * movable and not maximized. */
            if (in_titlebar(w, mx, my)) {
                if (wm_can_maximize(w)) {
                    uint64_t now_ns = (event_ns != 0ULL) ? event_ns : wm_now_ns();
                    int32_t dx = mx - s_last_tb_click_x;
                    int32_t dy = my - s_last_tb_click_y;
                    if (dx < 0) dx = -dx;
                    if (dy < 0) dy = -dy;

                    if (s_last_tb_click_handle == handle &&
                        s_last_tb_click_gen == w->generation &&
                        now_ns >= s_last_tb_click_ns &&
                        (now_ns - s_last_tb_click_ns) <= (uint64_t)WM_DBLCLICK_MS * 1000000ULL &&
                        dx <= 8 && dy <= 8) {
                        reset_dblclick_state();
                        if (w->flags & WM_FLAG_MAXIMIZED)
                            wm_restore(handle);
                        else
                            wm_maximize(handle);
                        wm_refresh_caption_hover(mx, my);
                        return delivered;
                    }

                    s_last_tb_click_handle = handle;
                    s_last_tb_click_gen = w->generation;
                    s_last_tb_click_ns = now_ns;
                    s_last_tb_click_x = mx;
                    s_last_tb_click_y = my;
                    s_tb_click_down = 1u;
                } else {
                    reset_dblclick_state();
                }

                if ((w->flags & WM_FLAG_MOVABLE) && !(w->flags & WM_FLAG_MAXIMIZED)) {
                    w->dragging = 1;
                    w->drag_moved = 0u;
                    w->drag_offset_x = mx - w->x;
                    w->drag_offset_y = my - w->y;
                }
                return delivered;
            }

            reset_dblclick_state();

            /* Client area click -- dispatch to controls */
            {
                int32_t cx = mx - (w->x + (int32_t)WM_BORDER_WIDTH);
                int32_t cy = my - (w->y + (int32_t)WM_TITLEBAR_HEIGHT);
                if (cx >= 0 && cy >= 0 &&
                    (uint32_t)cx < w->width &&
                    (uint32_t)cy < w->height)
                {
                    ctrl_handle_mouse(handle, cx, cy, buttons);
                    delivered = 1;
                }
            }
        } else {
            reset_dblclick_state();
        }
    }

    /* Also dispatch hover/drag events to controls for the focused visible window */
    if (!left_pressed) {
        for (i = 0; i < WM_MAX_WINDOWS; i++) {
            if (!windows[i].active ||
                !(windows[i].flags & WM_FLAG_FOCUSED) ||
                !(windows[i].flags & WM_FLAG_VISIBLE) ||
                (windows[i].flags & WM_FLAG_MINIMIZED))
                continue;
            {
                struct wm_window *w = &windows[i];
                int32_t cx = mx - (w->x + (int32_t)WM_BORDER_WIDTH);
                int32_t cy = my - (w->y + (int32_t)WM_TITLEBAR_HEIGHT);
                ctrl_handle_mouse((int)i, cx, cy, buttons);
                delivered = 1;
            }
            break;
        }
    }
    return delivered;
}

void wm_handle_mouse_at(int32_t mx, int32_t my, uint8_t buttons, uint64_t event_ns)
{
    /* Title bars, caption buttons, drags and the desktop are not controls: whatever was under
     * the pointer no longer is. */
    if (!wm_route_mouse(mx, my, buttons, event_ns))
        ctrl_pointer_enters_window(-1);
}

void wm_handle_mouse(int32_t mx, int32_t my, uint8_t buttons)
{
    wm_handle_mouse_at(mx, my, buttons, 0ULL);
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

    /* Resize edges/corners (only for resizable non-maximized windows) */
    if ((w->flags & WM_FLAG_RESIZABLE) && !(w->flags & WM_FLAG_MAXIMIZED)) {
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

void wm_cancel_dblclick(void)
{
    s_last_tb_click_handle = -1;
    s_last_tb_click_gen = 0u;
    s_last_tb_click_ns = 0ULL;
    s_tb_click_down = 0u;
}

void wm_cancel_drag(void)
{
    uint32_t i;
    for (i = 0; i < WM_MAX_WINDOWS; i++) {
        if (windows[i].active && windows[i].dragging) {
            end_drag(&windows[i]);
            if (windows[i].flags & WM_FLAG_DIALOG)
                windows[i].acrylic_dirty = 1;
            mark_dirty();
        }
    }
}

int wm_get_drag_dirty_rect(int32_t *out_x, int32_t *out_y,
                            uint32_t *out_w, uint32_t *out_h)
{
    if (!drag_active || drag_force_full_swap || drag_dirty_w == 0 || drag_dirty_h == 0)
        return 0;
    *out_x = drag_dirty_x;
    *out_y = drag_dirty_y;
    *out_w = drag_dirty_w;
    *out_h = drag_dirty_h;
    return 1;
}

void wm_clear_drag_dirty_rect(void)
{
    drag_dirty_x = 0;
    drag_dirty_y = 0;
    drag_dirty_w = 0u;
    drag_dirty_h = 0u;
    drag_force_full_swap = 0u;
}

#ifdef KERNEL_TESTS
void wm_test_composite(void)
{
    uint8_t prev_ready = wm_ready;
    wm_ready = 1u;
    wm_composite();
    wm_ready = prev_ready;
}
#endif
