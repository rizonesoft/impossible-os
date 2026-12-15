/* ============================================================================
 * controls.c -- Common Controls library
 *
 * Implements reusable GUI controls: Button, Label, TextBox, ScrollBar.
 * Each control draws into a per-window framebuffer via the WM drawing API.
 *
 * Controls are stored per-window in a static array (CTRL_MAX_PER_WINDOW per
 * window).  Event routing dispatches mouse clicks and keyboard input to the
 * appropriate control based on hit-testing and focus tracking.
 * ============================================================================ */

#include "desktop/controls.h"
#include "ui_access.h"
#include "desktop/wm.h"
#include "desktop/font.h"       /* bitmap font -- kept as fallback */
#include "font_mgr.h"            /* TrueType fonts -- primary rendering */
#include "kernel/drivers/framebuffer.h"
#include "kernel/mm/pmm.h"      /* pmm_alloc_pages_hhdm -- frame-backed window pool */
#include "kernel/klog.h"
#include "libc/string.h"        /* memset -- zero the frame-backed window pool */
#include "kernel/atomic.h"      /* atomic_t -- concurrency-safe ctrl_init() */
#include "kernel/sched/spinlock.h" /* s_ctrl_lock -- tear-free snapshots & mutations */

/* ---- Per-window control storage ----
 *
 * Frame-backed (TODO-33 s13): was `static struct ctrl_window
 * ctrl_windows[CTRL_MAX_WINDOWS]` (180,736 bytes of .bss). Every access
 * site already uses ctrl_windows[i]/&ctrl_windows[i], which is identical
 * syntax whether ctrl_windows is an array or a pointer, so the only real
 * changes are the declaration, explicit-byte-count allocation in
 * ctrl_init(), and a guard at the two lookup entry points.
 *
 * ctrl_init_state makes initialization concurrency-safe even though the
 * one production call site (boot_desktop.c) is BSP-only today: two CPUs
 * both observing ctrl_windows == NULL and both entering
 * pmm_alloc_pages_hhdm() would double-allocate and publish mismatched
 * phys/pages metadata against each other. The CAS makes exactly one
 * caller the allocator; atomic_set's release semantics on the READY
 * transition make every write below it (cw's contents,
 * ctrl_windows_phys/pages, the ctrl_windows pointer itself) visible to
 * any CPU that acquire-reads CTRL_INIT_READY before touching
 * ctrl_windows. This closes only the ctrl-vs-ctrl race: the PMM bitmap
 * itself has no internal SMP lock, so a concurrent UNRELATED PMM caller
 * is still a live, separately-tracked PMM bitmap locking gap. */
#define CTRL_INIT_UNINIT       0
#define CTRL_INIT_INITIALIZING 1
#define CTRL_INIT_READY        2
static atomic_t ctrl_init_state = ATOMIC_INIT(CTRL_INIT_UNINIT);

static struct ctrl_window *ctrl_windows;
static uint32_t ctrl_win_claim_gen[CTRL_MAX_WINDOWS];
static uint32_t ctrl_win_claim_rev[CTRL_MAX_WINDOWS];

static uint32_t ctrl_get_claim_rev_locked(int window_handle, uint32_t window_gen)
{
    if (window_handle >= 0 && window_handle < CTRL_MAX_WINDOWS && window_gen != 0u &&
        ctrl_win_claim_gen[window_handle] == window_gen)
        return ctrl_win_claim_rev[window_handle];
    return 0u;
}

static uint32_t ctrl_bump_claim_rev_locked(int window_handle, uint32_t window_gen)
{
    if (window_handle < 0 || window_handle >= CTRL_MAX_WINDOWS || window_gen == 0u)
        return 0u;
    if (ctrl_win_claim_gen[window_handle] != window_gen) {
        ctrl_win_claim_gen[window_handle] = window_gen;
        ctrl_win_claim_rev[window_handle] = 0u;
    }
    ctrl_win_claim_rev[window_handle]++;
    return ctrl_win_claim_rev[window_handle];
}

/* Retire keys captured for the previous focus or caret. Called with s_ctrl_lock held, in the
 * same critical section as the change, so no key can be captured under the old revision once
 * the new target is in place. Lock order: s_ctrl_lock, then the WM's s_close_lock; every
 * ctrl_* entry already reads the WM generation, so none is called with s_close_lock held. */
static void ctrl_bump_input_focus_locked(int window_handle, uint32_t window_gen)
{
    if (window_gen == 0u)
        return;
    (void)wm_bump_input_focus_if_active((int32_t)window_handle, window_gen);
}
static uintptr_t           ctrl_windows_phys;
static uint64_t            ctrl_windows_pages;
static spinlock_t          s_ctrl_lock = SPINLOCK_INIT;
static uint32_t            s_ctrl_rev = 1u;
static uint32_t            ctrl_win_rev_gen[CTRL_MAX_WINDOWS];
static uint32_t            ctrl_win_rev[CTRL_MAX_WINDOWS];

static void ctrl_bump_win_rev_locked(int window_handle, uint32_t window_gen)
{
    uint32_t next = s_ctrl_rev + 1u;
    if (next == 0u)
        next = 1u;
    __atomic_store_n(&s_ctrl_rev, next, __ATOMIC_RELEASE);
    if (window_handle >= 0 && window_handle < CTRL_MAX_WINDOWS && window_gen != 0u) {
        if (ctrl_win_rev_gen[window_handle] != window_gen) {
            ctrl_win_rev_gen[window_handle] = window_gen;
            ctrl_win_rev[window_handle] = 1u;
        } else {
            uint32_t wn = ctrl_win_rev[window_handle] + 1u;
            if (wn == 0u)
                wn = 1u;
            ctrl_win_rev[window_handle] = wn;
        }
    }
    if (window_handle >= 0 && window_handle < CTRL_MAX_WINDOWS)
        ui_access_mark_dirty((int32_t)window_handle);
}

uint32_t ctrl_get_revision(void)
{
    return __atomic_load_n(&s_ctrl_rev, __ATOMIC_ACQUIRE);
}

uint32_t ctrl_get_window_revision(int window_handle, uint32_t window_gen)
{
    uint64_t flags;
    uint32_t rev = 0u;

    if (window_handle < 0 || window_handle >= CTRL_MAX_WINDOWS || window_gen == 0u)
        return 0u;
    spin_lock_irqsave(&s_ctrl_lock, &flags);
    if (ctrl_win_rev_gen[window_handle] == window_gen)
        rev = ctrl_win_rev[window_handle];
    spin_unlock_irqrestore(&s_ctrl_lock, flags);
    return rev;
}

int ctrl_is_focusable(const struct control *c)
{
    if (!c)
        return 0;
    if (c->type != CTRL_BUTTON && c->type != CTRL_TEXTBOX && c->type != CTRL_SCROLLBAR)
        return 0;
    return ((c->state & CTRL_STATE_VISIBLE) && (c->state & CTRL_STATE_ENABLED)) ? 1 : 0;
}

/* Shared overflow-safe scrollbar thumb geometry helper (widened 64-bit arithmetic). */
static int ctrl_scrollbar_thumb_metrics(const struct control *c,
                                        uint32_t *out_track_len,
                                        uint32_t *out_thumb_len,
                                        uint32_t *out_thumb_pos)
{
    uint32_t dim;
    uint32_t track_len;
    uint32_t thumb_len;
    uint32_t thumb_pos = 0u;
    uint64_t max_v;
    uint64_t page_v;
    uint64_t total;

    if (!c || c->type != CTRL_SCROLLBAR)
        return -1;
    dim = (c->data.scrollbar.orientation == CTRL_SCROLLBAR_VERT) ? c->h : c->w;
    if (dim <= 4u)
        return -1;
    track_len = dim - 4u;

    max_v = (uint64_t)c->data.scrollbar.max_value;
    page_v = (uint64_t)c->data.scrollbar.page_size;
    total = max_v + page_v;

    if (page_v > 0u && total > 0u) {
        uint64_t tl = ((uint64_t)track_len * page_v) / total;
        thumb_len = (tl > (uint64_t)track_len) ? track_len : (uint32_t)tl;
    } else {
        thumb_len = track_len / 4u;
    }
    if (thumb_len < 16u)
        thumb_len = 16u;
    if (thumb_len > track_len)
        thumb_len = track_len;

    if (max_v > 0u && track_len > thumb_len) {
        uint64_t pos_v = (uint64_t)c->data.scrollbar.position;
        if (pos_v > max_v)
            pos_v = max_v;
        thumb_pos = (uint32_t)((pos_v * (uint64_t)(track_len - thumb_len)) / max_v);
    }

    if (out_track_len) *out_track_len = track_len;
    if (out_thumb_len) *out_thumb_len = thumb_len;
    if (out_thumb_pos) *out_thumb_pos = thumb_pos;
    return 0;
}

/* ---- Helpers ---- */

static uint32_t ctrl_strlen(const char *s)
{
    uint32_t n = 0;
    while (s[n]) n++;
    return n;
}

static void ctrl_strcpy(char *dst, const char *src, uint32_t max)
{
    uint32_t i;
    for (i = 0; i < max - 1 && src[i]; i++)
        dst[i] = src[i];
    dst[i] = '\0';
}

static uint32_t s_next_ctrl_gen = 1u;

static uint32_t next_ctrl_generation(void)
{
    uint32_t g = __atomic_fetch_add(&s_next_ctrl_gen, 1u, __ATOMIC_RELAXED);
    if (g == 0u)
        g = __atomic_fetch_add(&s_next_ctrl_gen, 1u, __ATOMIC_RELAXED);
    return g;
}

/* Find a ctrl_window for a WM handle (caller must hold s_ctrl_lock).
 * Only retires slots whose generation is strictly older than a live generation
 * (live_gen > slot_gen), or synthetic gen-0 slots once a live WM window takes
 * the handle. A stale caller carrying live_gen == 0 or live_gen < slot_gen is
 * rejected WITHOUT mutating an existing live slot. */
static struct ctrl_window *get_ctrl_window_locked(int window_handle, uint32_t live_gen)
{
    uint32_t i;

    if (atomic_read(&ctrl_init_state) != CTRL_INIT_READY || !ctrl_windows)
        return (struct ctrl_window *)0;

    for (i = 0; i < CTRL_MAX_WINDOWS; i++) {
        if (ctrl_windows[i].active &&
            ctrl_windows[i].window_handle == window_handle) {
            uint32_t slot_gen = ctrl_windows[i].window_gen;
            if (slot_gen != live_gen) {
                if ((slot_gen != 0u && live_gen > slot_gen) ||
                    (slot_gen == 0u && live_gen != 0u)) {
                    ctrl_windows[i].active = 0;
                    ctrl_windows[i].count = 0;
                    ctrl_windows[i].focused_id = -1;
                    ctrl_windows[i].window_gen = 0u;
                }
                return (struct ctrl_window *)0;
            }
            return &ctrl_windows[i];
        }
    }

    return (struct ctrl_window *)0;
}

static struct ctrl_window *get_or_create_ctrl_window_locked(int window_handle,
                                                            uint32_t live_gen)
{
    uint32_t i;
    struct ctrl_window *cw;

    cw = get_ctrl_window_locked(window_handle, live_gen);
    if (cw)
        return cw;

    if (atomic_read(&ctrl_init_state) != CTRL_INIT_READY || !ctrl_windows)
        return (struct ctrl_window *)0;

    /* Do not allocate a duplicate slot if a newer generation already owns this handle. */
    for (i = 0; i < CTRL_MAX_WINDOWS; i++) {
        if (ctrl_windows[i].active &&
            ctrl_windows[i].window_handle == window_handle)
            return (struct ctrl_window *)0;
    }

    /* Allocate a new slot */
    for (i = 0; i < CTRL_MAX_WINDOWS; i++) {
        if (!ctrl_windows[i].active) {
            cw = &ctrl_windows[i];
            cw->active = 1;
            cw->window_handle = window_handle;
            cw->window_gen = live_gen;
            cw->count = 0;
            cw->focused_id = -1;
            /* Bind claim history to (window_handle, live_gen): reset for a new window
             * generation, preserve across destroy+recreate within the same live window. */
            if (window_handle >= 0 && window_handle < CTRL_MAX_WINDOWS && live_gen != 0u) {
                if (ctrl_win_claim_gen[window_handle] != live_gen) {
                    ctrl_win_claim_gen[window_handle] = live_gen;
                    ctrl_win_claim_rev[window_handle] = 0u;
                }
                cw->focus_claim_rev = ctrl_win_claim_rev[window_handle];
            } else {
                cw->focus_claim_rev = 0u;
            }
            return cw;
        }
    }

    return (struct ctrl_window *)0;
}

/* Find a control by ID in a ctrl_window */
static struct control *find_control(struct ctrl_window *cw, int ctrl_id)
{
    int i;

    for (i = 0; i < cw->count; i++) {
        if (cw->controls[i].id == ctrl_id &&
            cw->controls[i].type != CTRL_NONE)
            return &cw->controls[i];
    }

    return (struct control *)0;
}

/* Allocate a new control slot */
static struct control *alloc_control(struct ctrl_window *cw, int window_handle)
{
    struct control *c;

    if (cw->count >= CTRL_MAX_PER_WINDOW)
        return (struct control *)0;

    c = &cw->controls[cw->count];
    memset(c, 0, sizeof(*c));
    c->id = cw->count;
    c->generation = next_ctrl_generation();
    c->window_handle = window_handle;
    c->state = CTRL_STATE_VISIBLE | CTRL_STATE_ENABLED;
    cw->count++;

    return c;
}

/* Check if point (px, py) is inside control c */
static int ctrl_hit_test(const struct control *c, int32_t px, int32_t py)
{
    return px >= (int32_t)c->x && px < (int32_t)(c->x + c->w) &&
           py >= (int32_t)c->y && py < (int32_t)(c->y + c->h);
}

/* Draw text centered in a rectangle, clipped to bounds */
static void draw_text_centered(int handle, uint32_t rx, uint32_t ry,
                                uint32_t rw, uint32_t rh,
                                const char *text, uint32_t fg, uint32_t bg)
{
    uint32_t *fb = wm_get_framebuffer(handle);
    uint32_t cw = wm_get_client_width(handle);
    uint32_t ch = wm_get_client_height(handle);
    int px_size = 14;
    ttf_font_t *f;
    int tw;
    uint32_t tx, ty;
    gfx_surface_t ws;

    (void)bg;  /* TTF uses alpha blending, no explicit bg */

    if (!fb || !cw || !ch) return;

    f = ttf_get(FONT_UI, px_size);
    if (!f) return;

    tw = ttf_measure_width(f, text);
    tx = ((uint32_t)tw < rw) ? rx + (rw - (uint32_t)tw) / 2 : rx + 2;
    ty = (uint32_t)px_size < rh ? ry + (rh - (uint32_t)px_size) / 2 : ry;

    gfx_surface_init(&ws, fb, cw, ch, cw);
    ttf_draw_string(&ws, f, (int32_t)tx, (int32_t)ty, text, (gfx_color_t)fg);
}

/* Draw text left-aligned in a rectangle */
static void draw_text_left(int handle, uint32_t rx, uint32_t ry,
                            uint32_t rh, const char *text, uint32_t len,
                            uint32_t fg, uint32_t bg)
{
    uint32_t *fb = wm_get_framebuffer(handle);
    uint32_t cw = wm_get_client_width(handle);
    uint32_t ch = wm_get_client_height(handle);
    int px_size = 14;
    ttf_font_t *f;
    uint32_t ty;
    gfx_surface_t ws;
    char buf[256];
    uint32_t i;

    (void)bg;

    if (!fb || !cw || !ch) return;

    f = ttf_get(FONT_UI, px_size);
    if (!f) return;

    /* Copy text with length limit */
    for (i = 0; i < len && i < 255; i++)
        buf[i] = text[i];
    buf[i] = '\0';

    ty = (uint32_t)px_size < rh ? ry + (rh - (uint32_t)px_size) / 2 : ry;

    gfx_surface_init(&ws, fb, cw, ch, cw);
    ttf_draw_string(&ws, f, (int32_t)rx, (int32_t)ty, buf, (gfx_color_t)fg);
}

/* ---- Initialization ---- */

void ctrl_init(void)
{
    /* Explicit byte count -- sizeof(ctrl_windows) would silently collapse
     * to the size of a pointer now that this is frame-backed, not a BSS
     * array (TODO-33 s13). */
    const uint32_t bytes =
        (uint32_t)((uint64_t)CTRL_MAX_WINDOWS * sizeof(struct ctrl_window));
    uintptr_t phys = 0;
    uint64_t  pages = 0;
    struct ctrl_window *cw;
    uint32_t i;

    /* Only the CAS winner allocates. A loser (already INITIALIZING or
     * READY, from another CPU or a repeat call) returns immediately --
     * idempotent, and safe under concurrent callers. */
    if (atomic_cmpxchg(&ctrl_init_state, CTRL_INIT_UNINIT,
                       CTRL_INIT_INITIALIZING) != CTRL_INIT_UNINIT)
        return;

    cw = (struct ctrl_window *)pmm_alloc_pages_hhdm(bytes, &phys, &pages);
    if (!cw) {
        /* Degraded, not fatal: the window-control gallery is diagnostic
         * UI, not load-bearing. Every ctrl_create_*() call already
         * returns -1 while ctrl_windows is NULL (via the two lookup
         * guards below); ctrl_ready() lets a caller that ignores
         * per-call return values (e.g. gallery_open()) check up front
         * instead of reporting a false success. Back to UNINIT (not a
         * terminal failed state) so a later retry -- e.g. after other
         * boot-time allocations free up -- can still succeed. */
        klog(LOG_ERROR, "ctrl",
             "controls: failed to allocate window pool (%u bytes) -- controls degraded",
             (uint64_t)bytes);
        atomic_set(&ctrl_init_state, CTRL_INIT_UNINIT);
        return;
    }
    memset(cw, 0, bytes);
    for (i = 0; i < CTRL_MAX_WINDOWS; i++)
        cw[i].focused_id = -1;   /* -1 != memset's zero */

    ctrl_windows_phys  = phys;
    ctrl_windows_pages = pages;
    ctrl_windows       = cw;     /* publication word before the release below */
    atomic_set(&ctrl_init_state, CTRL_INIT_READY);
}

int ctrl_ready(void)
{
    return atomic_read(&ctrl_init_state) == CTRL_INIT_READY;
}

#ifdef KERNEL_TESTS
static void (*s_test_click_hook)(void);

void ctrl_test_set_click_hook(void (*hook)(void))
{
    s_test_click_hook = hook;
}

/* Test-only: free the window pool and reset to uninitialized so a test can
 * exercise ctrl_init()'s OOM path via pmm_alloc_fail_next(), then
 * re-initialize for real afterward. Never called outside KERNEL_TESTS.
 *
 * Un-publish BEFORE freeing -- the mirror image of ctrl_init()'s publish
 * order (state stored LAST). Teardown must un-publish FIRST: once
 * ctrl_init_state is UNINIT, ctrl_ready() and the two lookup guards
 * refuse before ctrl_windows is ever touched, so nothing can observe
 * READY while the frames underneath it are being freed. */
void ctrl_test_reset_for_fault_injection(void)
{
    uint64_t flags;
    uintptr_t phys;
    uint64_t  pages;
    int       had_pool;

    spin_lock_irqsave(&s_ctrl_lock, &flags);
    phys = ctrl_windows_phys;
    pages = ctrl_windows_pages;
    had_pool = (ctrl_windows != (struct ctrl_window *)0);

    ctrl_windows       = (struct ctrl_window *)0;
    ctrl_windows_phys  = 0;
    ctrl_windows_pages = 0;
    atomic_set(&ctrl_init_state, CTRL_INIT_UNINIT);
    spin_unlock_irqrestore(&s_ctrl_lock, flags);

    if (had_pool)
        pmm_free_contiguous(phys, pages);
}
#endif

/* ============================================================================
 * Control creation
 * ============================================================================ */

int ctrl_create_button(int window_handle, uint32_t x, uint32_t y,
                       uint32_t w, uint32_t h, const char *text,
                       ctrl_click_fn on_click)
{
    uint32_t live_gen = wm_get_window_generation(window_handle);
    uint64_t flags;
    struct ctrl_window *cw;
    struct control *c;
    int id = -1;

    spin_lock_irqsave(&s_ctrl_lock, &flags);
    cw = get_or_create_ctrl_window_locked(window_handle, live_gen);
    if (cw) {
        c = alloc_control(cw, window_handle);
        if (c) {
            c->type = CTRL_BUTTON;
            c->x = x;
            c->y = y;
            c->w = w;
            c->h = h;
            ctrl_strcpy(c->data.button.text, text ? text : "Button", CTRL_TEXT_MAX);
            c->data.button.on_click = on_click;
            id = c->id;
            ctrl_bump_win_rev_locked(window_handle, live_gen);
        }
    }
    spin_unlock_irqrestore(&s_ctrl_lock, flags);
    return id;
}

int ctrl_create_label(int window_handle, uint32_t x, uint32_t y,
                      uint32_t w, uint32_t h, const char *text,
                      uint32_t fg_color)
{
    uint32_t live_gen = wm_get_window_generation(window_handle);
    uint64_t flags;
    struct ctrl_window *cw;
    struct control *c;
    int id = -1;

    spin_lock_irqsave(&s_ctrl_lock, &flags);
    cw = get_or_create_ctrl_window_locked(window_handle, live_gen);
    if (cw) {
        c = alloc_control(cw, window_handle);
        if (c) {
            c->type = CTRL_LABEL;
            c->x = x;
            c->y = y;
            c->w = w;
            c->h = h;
            ctrl_strcpy(c->data.label.text, text ? text : "", CTRL_TEXT_MAX);
            c->data.label.fg_color = fg_color;
            id = c->id;
            ctrl_bump_win_rev_locked(window_handle, live_gen);
        }
    }
    spin_unlock_irqrestore(&s_ctrl_lock, flags);
    return id;
}

int ctrl_create_textbox(int window_handle, uint32_t x, uint32_t y,
                        uint32_t w, uint32_t h)
{
    uint32_t live_gen = wm_get_window_generation(window_handle);
    uint64_t flags;
    struct ctrl_window *cw;
    struct control *c;
    int id = -1;

    spin_lock_irqsave(&s_ctrl_lock, &flags);
    cw = get_or_create_ctrl_window_locked(window_handle, live_gen);
    if (cw) {
        c = alloc_control(cw, window_handle);
        if (c) {
            c->type = CTRL_TEXTBOX;
            c->x = x;
            c->y = y;
            c->w = w;
            c->h = h;
            c->data.textbox.text[0] = '\0';
            c->data.textbox.cursor_pos = 0;
            c->data.textbox.text_len = 0;
            c->data.textbox.scroll_offset = 0;
            id = c->id;
            ctrl_bump_win_rev_locked(window_handle, live_gen);
        }
    }
    spin_unlock_irqrestore(&s_ctrl_lock, flags);
    return id;
}

int ctrl_create_scrollbar(int window_handle, uint32_t x, uint32_t y,
                          uint32_t w, uint32_t h, uint8_t orientation,
                          uint32_t max_value, uint32_t page_size)
{
    uint32_t live_gen = wm_get_window_generation(window_handle);
    uint64_t flags;
    struct ctrl_window *cw;
    struct control *c;
    int id = -1;

    spin_lock_irqsave(&s_ctrl_lock, &flags);
    cw = get_or_create_ctrl_window_locked(window_handle, live_gen);
    if (cw) {
        c = alloc_control(cw, window_handle);
        if (c) {
            c->type = CTRL_SCROLLBAR;
            c->x = x;
            c->y = y;
            c->w = w;
            c->h = h;
            c->data.scrollbar.orientation = orientation;
            c->data.scrollbar.position = 0;
            c->data.scrollbar.max_value = max_value;
            c->data.scrollbar.page_size = page_size;
            c->data.scrollbar.dragging = 0;
            c->data.scrollbar.drag_offset = 0;
            id = c->id;
            ctrl_bump_win_rev_locked(window_handle, live_gen);
        }
    }
    spin_unlock_irqrestore(&s_ctrl_lock, flags);
    return id;
}

/* ============================================================================
 * Destruction
 * ============================================================================ */

void ctrl_destroy(int window_handle, int ctrl_id)
{
    uint32_t live_gen = wm_get_window_generation(window_handle);
    uint64_t flags;
    struct ctrl_window *cw;
    struct control *c;
    int focus_cleared = 0;

    spin_lock_irqsave(&s_ctrl_lock, &flags);
    cw = get_ctrl_window_locked(window_handle, live_gen);
    if (cw) {
        c = find_control(cw, ctrl_id);
        if (c) {
            c->type = CTRL_NONE;
            c->state = 0u;
            if (cw->focused_id == ctrl_id) {
                cw->focused_id = -1;
                focus_cleared = 1;
            }
            ctrl_bump_win_rev_locked(window_handle, live_gen);
        }
    }
    if (focus_cleared)
        ctrl_bump_input_focus_locked(window_handle, live_gen);
    spin_unlock_irqrestore(&s_ctrl_lock, flags);
}

void ctrl_destroy_all(int window_handle)
{
    uint64_t flags;
    uint32_t i;
    int had_focus = 0;
    uint32_t destroyed_gen = 0u;

    if (atomic_read(&ctrl_init_state) != CTRL_INIT_READY)
        return;

    spin_lock_irqsave(&s_ctrl_lock, &flags);
    if (ctrl_windows) {
        for (i = 0; i < CTRL_MAX_WINDOWS; i++) {
            if (ctrl_windows[i].active &&
                ctrl_windows[i].window_handle == window_handle) {
                destroyed_gen = ctrl_windows[i].window_gen;
                if (ctrl_windows[i].focused_id >= 0) {
                    had_focus = 1;
                }
                ctrl_windows[i].active = 0;
                ctrl_windows[i].count = 0;
                ctrl_windows[i].focused_id = -1;
                ctrl_windows[i].focus_claim_rev = 0u;
                ctrl_windows[i].window_gen = 0u;
                ctrl_bump_win_rev_locked(window_handle, destroyed_gen);
                break;
            }
        }
    }
    if (had_focus)
        ctrl_bump_input_focus_locked(window_handle, destroyed_gen);
    spin_unlock_irqrestore(&s_ctrl_lock, flags);
}

/* ============================================================================
 * Drawing -- each control type has its own draw function
 * ============================================================================ */

static void draw_button(struct control *c)
{
    uint32_t bg = 0u;
    uint32_t fg = 0u;
    int handle = c->window_handle;

    /* Choose rendered foreground and background from the shared color resolver. */
    ctrl_resolve_colors(c, &fg, &bg);

    /* Background fill */
    wm_fill_rect(handle, c->x, c->y, c->w, c->h, bg);

    /* Border */
    {
        uint32_t bx, by;
        /* Top and bottom edges */
        for (bx = c->x; bx < c->x + c->w; bx++) {
            wm_put_pixel(handle, bx, c->y, CTRL_COLOR_BORDER);
            wm_put_pixel(handle, bx, c->y + c->h - 1, CTRL_COLOR_BORDER);
        }
        /* Left and right edges */
        for (by = c->y; by < c->y + c->h; by++) {
            wm_put_pixel(handle, c->x, by, CTRL_COLOR_BORDER);
            wm_put_pixel(handle, c->x + c->w - 1, by, CTRL_COLOR_BORDER);
        }
    }

    /* Subtle top highlight for 3D effect */
    {
        uint32_t hx;
        uint32_t highlight = (c->state & CTRL_STATE_PRESSED) ? 0x00101020
                                                              : 0x003A3A5C;
        for (hx = c->x + 1; hx < c->x + c->w - 1; hx++) {
            wm_put_pixel(handle, hx, c->y + 1, highlight);
        }
    }

    /* Centered text */
    draw_text_centered(handle, c->x, c->y, c->w, c->h,
                       c->data.button.text, fg, bg);
}

static void draw_label(struct control *c)
{
    int handle = c->window_handle;
    uint32_t fg = c->data.label.fg_color;
    uint32_t *fb = wm_get_framebuffer(handle);
    uint32_t cw = wm_get_client_width(handle);
    uint32_t ch = wm_get_client_height(handle);
    int px_size = 14;
    ttf_font_t *f;
    gfx_surface_t ws;

    if (!fb || !cw || !ch) return;

    f = ttf_get(FONT_UI, px_size);
    if (!f) return;

    gfx_surface_init(&ws, fb, cw, ch, cw);

    /* Vertically center text in control height */
    {
        uint32_t ty = (uint32_t)px_size < c->h
                    ? c->y + (c->h - (uint32_t)px_size) / 2
                    : c->y;
        ttf_draw_string(&ws, f, (int32_t)c->x, (int32_t)ty,
                        c->data.label.text, (gfx_color_t)fg);
    }
}

/* Shared measured textbox viewport calculation: returns how many characters
 * starting at `scroll_offset` fit inside `avail_px` using actual TTF advances
 * (falling back to `avg_cw` when no TTF font is loaded). */
/* O(N) single-pass proportional-font textbox metrics: computes cumulative widths
 * and adjacent pair kerning once (at most 2*N glyph visits) so viewport scrolling,
 * caret placement, and click hit-testing all run in O(N) arithmetic with zero
 * repeated prefix measurements. */
typedef struct {
    int32_t cum_w[CTRL_TEXT_MAX];
    int32_t kern[CTRL_TEXT_MAX];
    uint32_t len;
} ctrl_tb_metrics_t;

static void ctrl_textbox_measure_linear(ttf_font_t *f, const char *text,
                                        uint32_t text_len, uint32_t avg_cw,
                                        ctrl_tb_metrics_t *out)
{
    uint32_t i;
    int32_t prev_single = 0;

    if (text_len >= CTRL_TEXT_MAX)
        text_len = CTRL_TEXT_MAX - 1u;
    out->len = text_len;
    out->cum_w[0] = 0;
    out->kern[0] = 0;
    if (!f) {
        for (i = 0; i < text_len; i++) {
            out->kern[i] = 0;
            out->cum_w[i + 1u] = (int32_t)((i + 1u) * avg_cw);
        }
        return;
    }
    for (i = 0; i < text_len; i++) {
        char s1[2];
        int32_t sw;
        int32_t kv = 0;
        s1[0] = text[i];
        s1[1] = '\0';
        sw = (int32_t)ttf_measure_width(f, s1);
        if (sw < 0)
            sw = 0;
        if (i > 0u) {
            char s2[3];
            int32_t pw;
            s2[0] = text[i - 1u];
            s2[1] = text[i];
            s2[2] = '\0';
            pw = (int32_t)ttf_measure_width(f, s2);
            if (pw >= prev_single)
                kv = pw - prev_single - sw;
        }
        out->kern[i] = kv;
        out->cum_w[i + 1u] = out->cum_w[i] + sw + kv;
        prev_single = sw;
    }
}

/* Exact measured width of substring text[lo..hi) in O(1) using precomputed metrics. */
static int32_t ctrl_textbox_sub_width(const ctrl_tb_metrics_t *m, uint32_t lo, uint32_t hi)
{
    int32_t w;
    if (hi <= lo || lo >= m->len)
        return 0;
    if (hi > m->len)
        hi = m->len;
    w = m->cum_w[hi] - m->cum_w[lo] - m->kern[lo];
    return (w > 0) ? w : 0;
}

static uint32_t ctrl_textbox_visible_len_metrics(const ctrl_tb_metrics_t *m,
                                                 uint32_t scroll_offset,
                                                 uint32_t avail_px)
{
    uint32_t hi;
    if (scroll_offset >= m->len || avail_px == 0u)
        return 0u;
    hi = scroll_offset;
    while (hi < m->len && ctrl_textbox_sub_width(m, scroll_offset, hi + 1u) <= (int32_t)avail_px)
        hi++;
    return hi - scroll_offset;
}

static void draw_textbox(struct control *c)
{
    int handle = c->window_handle;
    uint32_t focused = (c->state & CTRL_STATE_FOCUSED);
    uint32_t border_color = focused ? CTRL_COLOR_CURSOR : CTRL_COLOR_BORDER;
    uint32_t bg = CTRL_COLOR_TEXTBOX_BG;
    uint32_t raw_avail = (c->w > 8u) ? (c->w - 8u) : 0u;
    /* Reserve 1px for the vertical caret when focused so exact-width text never hides it. */
    uint32_t avail_px = (focused && raw_avail > 1u) ? (raw_avail - 1u) : raw_avail;
    uint32_t draw_len;
    int px_size = 14;
    ttf_font_t *f = ttf_get(FONT_UI, px_size);
    uint32_t avg_cw = 7;
    uint32_t text_h = (uint32_t)px_size;
    ctrl_tb_metrics_t metrics;

    /* Background fill */
    wm_fill_rect(handle, c->x, c->y, c->w, c->h, bg);

    /* Border */
    {
        uint32_t bx, by;
        for (bx = c->x; bx < c->x + c->w; bx++) {
            wm_put_pixel(handle, bx, c->y, border_color);
            wm_put_pixel(handle, bx, c->y + c->h - 1, border_color);
        }
        for (by = c->y; by < c->y + c->h; by++) {
            wm_put_pixel(handle, c->x, by, border_color);
            wm_put_pixel(handle, c->x + c->w - 1, by, border_color);
        }
    }

    /* Single O(N) measurement pass for viewport scroll, visible length, and caret X. */
    ctrl_textbox_measure_linear(f, c->data.textbox.text, c->data.textbox.text_len,
                                avg_cw, &metrics);

    if (c->data.textbox.scroll_offset > metrics.len)
        c->data.textbox.scroll_offset = metrics.len;
    if (c->data.textbox.cursor_pos < c->data.textbox.scroll_offset) {
        c->data.textbox.scroll_offset = c->data.textbox.cursor_pos;
    }
    while (c->data.textbox.scroll_offset > 0u) {
        uint32_t cand = c->data.textbox.scroll_offset - 1u;
        if (ctrl_textbox_sub_width(&metrics, cand, metrics.len) > (int32_t)avail_px ||
            ctrl_textbox_sub_width(&metrics, cand, c->data.textbox.cursor_pos) > (int32_t)avail_px)
            break;
        c->data.textbox.scroll_offset = cand;
    }
    while (c->data.textbox.scroll_offset < c->data.textbox.cursor_pos &&
           ctrl_textbox_sub_width(&metrics, c->data.textbox.scroll_offset,
                                  c->data.textbox.cursor_pos) > (int32_t)avail_px) {
        c->data.textbox.scroll_offset++;
    }

    draw_len = ctrl_textbox_visible_len_metrics(&metrics, c->data.textbox.scroll_offset, avail_px);

    if (draw_len > 0) {
        draw_text_left(handle, c->x + 4, c->y, c->h,
                       c->data.textbox.text + c->data.textbox.scroll_offset,
                       draw_len, CTRL_COLOR_TEXT, bg);
    }

    /* Draw cursor using O(1) precomputed TTF position */
    if (focused) {
        uint32_t cursor_x = c->x + 4u +
            (uint32_t)ctrl_textbox_sub_width(&metrics, c->data.textbox.scroll_offset,
                                             c->data.textbox.cursor_pos);
        uint32_t cursor_y = c->y + (c->h > text_h ? (c->h - text_h) / 2 : 0);
        uint32_t cy;

        if (cursor_x < c->x + c->w - 4) {
            for (cy = cursor_y; cy < cursor_y + text_h; cy++) {
                wm_put_pixel(handle, cursor_x, cy, CTRL_COLOR_CURSOR);
            }
        }
    }
}

static void draw_scrollbar(struct control *c)
{
    int handle = c->window_handle;
    uint32_t thumb_pos, thumb_len, track_len;
    uint32_t thumb_color;

    /* Track background */
    wm_fill_rect(handle, c->x, c->y, c->w, c->h, CTRL_COLOR_SCROLL_BG);

    /* Border */
    {
        uint32_t bx, by;
        for (bx = c->x; bx < c->x + c->w; bx++) {
            wm_put_pixel(handle, bx, c->y, CTRL_COLOR_BORDER);
            wm_put_pixel(handle, bx, c->y + c->h - 1, CTRL_COLOR_BORDER);
        }
        for (by = c->y; by < c->y + c->h; by++) {
            wm_put_pixel(handle, c->x, by, CTRL_COLOR_BORDER);
            wm_put_pixel(handle, c->x + c->w - 1, by, CTRL_COLOR_BORDER);
        }
    }

    /* Calculate thumb position and size */
    if (c->data.scrollbar.max_value == 0)
        return;

    {
        uint32_t track_bg = 0u;
        ctrl_resolve_colors(c, &thumb_color, &track_bg);
        (void)track_bg;
    }

    if (ctrl_scrollbar_thumb_metrics(c, &track_len, &thumb_len, &thumb_pos) != 0)
        return;

    if (c->data.scrollbar.orientation == CTRL_SCROLLBAR_VERT) {
        wm_fill_rect(handle,
                     c->x + 2, c->y + 2 + thumb_pos,
                     c->w - 4, thumb_len,
                     thumb_color);
    } else {
        wm_fill_rect(handle,
                     c->x + 2 + thumb_pos, c->y + 2,
                     thumb_len, c->h - 4,
                     thumb_color);
    }
}

/* ---- Public draw functions ---- */

static void ctrl_sync_textbox_scroll_locked(int window_handle, uint32_t live_gen,
                                            int ctrl_id, uint32_t ctrl_gen,
                                            uint32_t scroll_offset)
{
    uint64_t flags;
    struct ctrl_window *cw;
    struct control *c;

    spin_lock_irqsave(&s_ctrl_lock, &flags);
    cw = get_ctrl_window_locked(window_handle, live_gen);
    if (cw) {
        c = find_control(cw, ctrl_id);
        if (c && c->type == CTRL_TEXTBOX && c->generation == ctrl_gen)
            c->data.textbox.scroll_offset = scroll_offset;
    }
    spin_unlock_irqrestore(&s_ctrl_lock, flags);
}

void ctrl_draw(int window_handle, int ctrl_id)
{
    uint32_t live_gen = wm_get_window_generation(window_handle);
    uint64_t flags;
    struct ctrl_window *cw;
    struct control *c;
    struct control copy;
    int valid = 0;

    spin_lock_irqsave(&s_ctrl_lock, &flags);
    cw = get_ctrl_window_locked(window_handle, live_gen);
    if (cw) {
        c = find_control(cw, ctrl_id);
        if (c && c->type != CTRL_NONE && (c->state & CTRL_STATE_VISIBLE)) {
            copy = *c;
            valid = 1;
        }
    }
    spin_unlock_irqrestore(&s_ctrl_lock, flags);

    if (!valid)
        return;

    switch (copy.type) {
    case CTRL_BUTTON:    draw_button(&copy);    break;
    case CTRL_LABEL:     draw_label(&copy);     break;
    case CTRL_TEXTBOX:
        draw_textbox(&copy);
        ctrl_sync_textbox_scroll_locked(window_handle, live_gen,
                                        copy.id, copy.generation,
                                        copy.data.textbox.scroll_offset);
        break;
    case CTRL_SCROLLBAR: draw_scrollbar(&copy); break;
    default: break;
    }
}

void ctrl_draw_all(int window_handle)
{
    uint32_t live_gen = wm_get_window_generation(window_handle);
    int i;

    for (i = 0; i < CTRL_MAX_PER_WINDOW; i++) {
        uint64_t flags;
        struct ctrl_window *cw;
        struct control copy;
        int valid = 0;
        int done = 0;

        spin_lock_irqsave(&s_ctrl_lock, &flags);
        cw = get_ctrl_window_locked(window_handle, live_gen);
        if (!cw || i >= cw->count) {
            done = 1;
        } else if (cw->controls[i].type != CTRL_NONE &&
                   (cw->controls[i].state & CTRL_STATE_VISIBLE)) {
            copy = cw->controls[i];
            valid = 1;
        }
        spin_unlock_irqrestore(&s_ctrl_lock, flags);

        if (done)
            break;
        if (!valid)
            continue;

        switch (copy.type) {
        case CTRL_BUTTON:    draw_button(&copy);    break;
        case CTRL_LABEL:     draw_label(&copy);     break;
        case CTRL_TEXTBOX:
            draw_textbox(&copy);
            ctrl_sync_textbox_scroll_locked(window_handle, live_gen,
                                            copy.id, copy.generation,
                                            copy.data.textbox.scroll_offset);
            break;
        case CTRL_SCROLLBAR: draw_scrollbar(&copy); break;
        default: break;
        }
    }
}

/* ============================================================================
 * Event routing
 * ============================================================================ */

/* Previous button state for edge detection */
static uint8_t ctrl_prev_buttons = 0;
static int     ctrl_pointer_window = -1;      /* window the mouse last reached, under s_ctrl_lock */

/* The mouse now reports to WINDOW_HANDLE, so the window it reported to before gets no event
 * that would end its hover: end it here, or that control looks, and reads, as under the pointer
 * for as long as its window stays in the background. */
void ctrl_pointer_enters_window(int window_handle)
{
    uint64_t flags;
    uint32_t i;
    int j, left = 0;

    spin_lock_irqsave(&s_ctrl_lock, &flags);
    if (ctrl_pointer_window != window_handle) {
        for (i = 0; ctrl_windows && i < CTRL_MAX_WINDOWS; i++) {
            struct ctrl_window *cw = &ctrl_windows[i];

            if (!cw->active || cw->window_handle != ctrl_pointer_window)
                continue;
            for (j = 0; j < cw->count; j++) {
                if (cw->controls[j].state & (CTRL_STATE_HOVERED | CTRL_STATE_PRESSED)) {
                    cw->controls[j].state &= ~(CTRL_STATE_HOVERED | CTRL_STATE_PRESSED);
                    left = 1;
                }
            }
            if (left)
                ctrl_bump_win_rev_locked(cw->window_handle, cw->window_gen);
            break;
        }
        ctrl_pointer_window = window_handle;
    }
    spin_unlock_irqrestore(&s_ctrl_lock, flags);
    if (left)
        wm_mark_dirty();
}

int ctrl_handle_mouse(int window_handle, int32_t cx, int32_t cy,
                      uint8_t buttons)
{
    uint32_t live_gen = wm_get_window_generation(window_handle);
    uint64_t flags;
    struct ctrl_window *cw;
    uint8_t left_now = buttons & 0x01;
    uint8_t left_pressed;
    uint8_t left_released;
    int i;
    int consumed = 0;
    int dirty = 0;
    int clicked_btn_id = -1;
    uint32_t clicked_btn_gen = 0u;
    ctrl_click_fn click_cb = (ctrl_click_fn)0;
    int hit_tb_id = -1;
    uint32_t hit_tb_gen = 0u;
    uint32_t hit_tb_claim = 0u;
    uint32_t hit_tb_avail_px = 0u;
    int32_t hit_tb_rel_x = 0;
    uint32_t hit_tb_scroll = 0u;
    uint32_t hit_tb_len = 0u;
    uint32_t hit_tb_cursor = 0u;
    char hit_tb_text[CTRL_TEXT_MAX];

    ctrl_pointer_enters_window(window_handle);

    spin_lock_irqsave(&s_ctrl_lock, &flags);
    left_pressed = left_now && !(ctrl_prev_buttons & 0x01);
    left_released = !left_now && (ctrl_prev_buttons & 0x01);
    ctrl_prev_buttons = buttons;

    cw = get_ctrl_window_locked(window_handle, live_gen);
    if (!cw) {
        spin_unlock_irqrestore(&s_ctrl_lock, flags);
        return 0;
    }

    /* Handle scrollbar dragging first (only while enabled and visible) */
    for (i = 0; i < cw->count; i++) {
        struct control *c = &cw->controls[i];
        if (c->type != CTRL_SCROLLBAR || !c->data.scrollbar.dragging)
            continue;
        if (!(c->state & CTRL_STATE_ENABLED) || !(c->state & CTRL_STATE_VISIBLE)) {
            c->data.scrollbar.dragging = 0;
            ctrl_bump_win_rev_locked(window_handle, live_gen);
            continue;
        }

        if (left_now) {
            uint32_t track_len = 0u, thumb_len = 0u, thumb_pos_cur = 0u;
            int32_t pos_px;

            if (ctrl_scrollbar_thumb_metrics(c, &track_len, &thumb_len, &thumb_pos_cur) == 0) {
                if (c->data.scrollbar.orientation == CTRL_SCROLLBAR_VERT)
                    pos_px = cy - (int32_t)(c->y + 2) - c->data.scrollbar.drag_offset;
                else
                    pos_px = cx - (int32_t)(c->x + 2) - c->data.scrollbar.drag_offset;

                if (pos_px < 0) pos_px = 0;
                if ((uint32_t)pos_px > track_len - thumb_len)
                    pos_px = (int32_t)(track_len - thumb_len);

                if (track_len > thumb_len) {
                    c->data.scrollbar.position =
                        (uint32_t)(((uint64_t)(uint32_t)pos_px *
                                    (uint64_t)c->data.scrollbar.max_value) /
                                   (uint64_t)(track_len - thumb_len));
                    ctrl_bump_win_rev_locked(window_handle, live_gen);
                }
            }

            dirty = 1;
            consumed = 1;
            spin_unlock_irqrestore(&s_ctrl_lock, flags);
            wm_mark_dirty();
            return consumed;
        }

        if (left_released) {
            /* The drag ends here; what the pointer is over now is settled below. */
            c->data.scrollbar.dragging = 0;
            ctrl_bump_win_rev_locked(window_handle, live_gen);
            consumed = 1;
            dirty = 1;
            break;
        }
    }

    /* Select the single top-most visible hit target (highest draw index) before
     * mutating hover, focus, or press state so overlapping controls never leak
     * a pressed bit or overwrite a pending click callback. */
    {
        int top_hit = -1;
        for (i = cw->count - 1; i >= 0; i--) {
            struct control *c = &cw->controls[i];
            if (c->type != CTRL_NONE && (c->state & CTRL_STATE_VISIBLE) &&
                ctrl_hit_test(c, cx, cy)) {
                top_hit = i;
                break;
            }
        }

        for (i = 0; i < cw->count; i++) {
            struct control *c = &cw->controls[i];
            if (c->type == CTRL_NONE || !(c->state & CTRL_STATE_VISIBLE))
                continue;
            if (i == top_hit) {
                if (!(c->state & CTRL_STATE_HOVERED)) {
                    c->state |= CTRL_STATE_HOVERED;
                    ctrl_bump_win_rev_locked(window_handle, live_gen);
                    dirty = 1;
                }
            } else if (c->state & (CTRL_STATE_HOVERED | CTRL_STATE_PRESSED)) {
                c->state &= ~(CTRL_STATE_HOVERED | CTRL_STATE_PRESSED);
                ctrl_bump_win_rev_locked(window_handle, live_gen);
                dirty = 1;
            }
        }

        if (top_hit >= 0 && left_pressed) {
            struct control *c = &cw->controls[top_hit];
            if (ctrl_is_focusable(c)) {
                int j;
                int was_focused = (c->state & CTRL_STATE_FOCUSED) ? 1 : 0;
                consumed = 1;

                if (cw->focused_id != c->id) {
                    cw->focused_id = c->id;
                    ctrl_bump_input_focus_locked(window_handle, live_gen);
                }
                /* Always advance this window's semantic focus claim rev so clicking a live
                 * control supersedes custom-node focus without dropping queued keys on
                 * redundant same-control clicks. */
                cw->focus_claim_rev = ctrl_bump_claim_rev_locked(window_handle, live_gen);
                ctrl_bump_win_rev_locked(window_handle, live_gen);

                for (j = 0; j < cw->count; j++) {
                    if (cw->controls[j].id == c->id)
                        cw->controls[j].state |= CTRL_STATE_FOCUSED;
                    else
                        cw->controls[j].state &= ~CTRL_STATE_FOCUSED;
                }

                switch (c->type) {
                case CTRL_BUTTON:
                    c->state |= CTRL_STATE_PRESSED;
                    clicked_btn_id = c->id;
                    clicked_btn_gen = c->generation;
                    click_cb = c->data.button.on_click;
                    ctrl_bump_win_rev_locked(window_handle, live_gen);
                    dirty = 1;
                    break;

                case CTRL_TEXTBOX:
                    /* Capture textbox-specific snapshot using the viewport width that was
                     * actually displayed BEFORE focus changed (unfocused uses full raw_a,
                     * focused reserves 1px for caret). */
                    hit_tb_id = c->id;
                    hit_tb_gen = c->generation;
                    hit_tb_claim = cw->focus_claim_rev;
                    {
                        uint32_t raw_a = (c->w > 8u) ? (c->w - 8u) : 0u;
                        hit_tb_avail_px = (was_focused && raw_a > 1u) ? (raw_a - 1u) : raw_a;
                    }
                    hit_tb_rel_x = cx - (int32_t)(c->x + 4);
                    if (hit_tb_rel_x < 0) hit_tb_rel_x = 0;
                    hit_tb_scroll = c->data.textbox.scroll_offset;
                    hit_tb_len = c->data.textbox.text_len;
                    hit_tb_cursor = c->data.textbox.cursor_pos;
                    ctrl_strcpy(hit_tb_text, c->data.textbox.text, CTRL_TEXT_MAX);
                    dirty = 1;
                    break;

                case CTRL_SCROLLBAR:
                {
                    uint32_t track_len = 0u, thumb_len = 0u, thumb_pos = 0u;
                    int on_thumb = 0;

                    if (ctrl_scrollbar_thumb_metrics(c, &track_len, &thumb_len, &thumb_pos) == 0) {
                        if (c->data.scrollbar.orientation == CTRL_SCROLLBAR_VERT) {
                            int32_t thumb_top = (int32_t)(c->y + 2 + thumb_pos);
                            if (cy >= thumb_top && cy < thumb_top + (int32_t)thumb_len) {
                                on_thumb = 1;
                                c->data.scrollbar.drag_offset = cy - thumb_top;
                            }
                        } else {
                            int32_t thumb_left = (int32_t)(c->x + 2 + thumb_pos);
                            if (cx >= thumb_left && cx < thumb_left + (int32_t)thumb_len) {
                                on_thumb = 1;
                                c->data.scrollbar.drag_offset = cx - thumb_left;
                            }
                        }

                        if (on_thumb) {
                            c->data.scrollbar.dragging = 1;
                            ctrl_bump_win_rev_locked(window_handle, live_gen);
                        } else {
                            int32_t p = (c->data.scrollbar.orientation == CTRL_SCROLLBAR_VERT)
                                            ? (cy - (int32_t)(c->y + 2) - (int32_t)(thumb_len / 2u))
                                            : (cx - (int32_t)(c->x + 2) - (int32_t)(thumb_len / 2u));
                            if (p < 0) p = 0;
                            if ((uint32_t)p > track_len - thumb_len)
                                p = (int32_t)(track_len - thumb_len);
                            if (track_len > thumb_len) {
                                c->data.scrollbar.position =
                                    (uint32_t)(((uint64_t)(uint32_t)p *
                                                (uint64_t)c->data.scrollbar.max_value) /
                                               (uint64_t)(track_len - thumb_len));
                                ctrl_bump_win_rev_locked(window_handle, live_gen);
                            }
                        }
                    }

                    dirty = 1;
                    break;
                }

                default:
                    break;
                }
            }
        }
    }
    spin_unlock_irqrestore(&s_ctrl_lock, flags);

    /* Linear O(N) proportional TTF glyph hit-testing limited to the exact displayed viewport
     * substring; acquires font lazily only on an actual textbox hit. */
    if (hit_tb_id >= 0) {
        uint32_t char_pos = hit_tb_scroll;
        ttf_font_t *tbf = ttf_get(FONT_UI, 14);
        ctrl_tb_metrics_t tbm;
        uint32_t vis_len;
        uint32_t vis_end;

        ctrl_textbox_measure_linear(tbf, hit_tb_text, hit_tb_len, 7u, &tbm);
        vis_len = ctrl_textbox_visible_len_metrics(&tbm, hit_tb_scroll, hit_tb_avail_px);
        vis_end = hit_tb_scroll + vis_len;
        if (hit_tb_scroll < vis_end) {
            uint32_t best = hit_tb_scroll;
            uint32_t k;
            int32_t prev_w = 0;
            for (k = hit_tb_scroll; k < vis_end; k++) {
                int32_t w = ctrl_textbox_sub_width(&tbm, hit_tb_scroll, k + 1u);
                if (w < prev_w)
                    w = prev_w;
                if (hit_tb_rel_x < prev_w + (w - prev_w) / 2) {
                    best = k;
                    break;
                }
                best = k + 1u;
                prev_w = w;
            }
            char_pos = best;
        }
        if (char_pos > vis_end)
            char_pos = vis_end;

        {
            uint32_t post_gen;

#ifdef KERNEL_TESTS
            if (s_test_click_hook) {
                void (*hook)(void) = s_test_click_hook;
                s_test_click_hook = (void (*)(void))0;
                hook();
            }
#endif
            post_gen = wm_get_window_generation(window_handle);
            spin_lock_irqsave(&s_ctrl_lock, &flags);
            if (post_gen == live_gen) {
                cw = get_ctrl_window_locked(window_handle, post_gen);
                /* A later focus claim owns the keys queued since: this click is history. */
                if (cw && cw->focused_id == hit_tb_id && cw->focus_claim_rev == hit_tb_claim) {
                    struct control *tc = find_control(cw, hit_tb_id);
                    /* Validate THIS textbox's own content/caret/viewport (unrelated control
                     * mutations in the pool never discard a valid click on this textbox). */
                    if (tc && tc->type == CTRL_TEXTBOX && tc->generation == hit_tb_gen &&
                        tc->data.textbox.text_len == hit_tb_len &&
                        tc->data.textbox.scroll_offset == hit_tb_scroll &&
                        tc->data.textbox.cursor_pos == hit_tb_cursor &&
                        memcmp(tc->data.textbox.text, hit_tb_text, hit_tb_len) == 0) {
                        if (char_pos > tc->data.textbox.text_len)
                            char_pos = tc->data.textbox.text_len;
                        if (tc->data.textbox.cursor_pos != char_pos) {
                            tc->data.textbox.cursor_pos = char_pos;
                            ctrl_bump_input_focus_locked(window_handle, live_gen);
                            ctrl_bump_win_rev_locked(window_handle, live_gen);
                        }
                    }
                }
            }
            spin_unlock_irqrestore(&s_ctrl_lock, flags);
        }
    }

    if (dirty)
        wm_mark_dirty();

    if (clicked_btn_id >= 0) {
        if (click_cb)
            click_cb(clicked_btn_id, window_handle);

        /* Revalidate window + control identity under lock before clearing PRESSED. */
        {
            uint32_t post_gen = wm_get_window_generation(window_handle);
            spin_lock_irqsave(&s_ctrl_lock, &flags);
            if (post_gen == live_gen) {
                cw = get_ctrl_window_locked(window_handle, post_gen);
                if (cw) {
                    struct control *bc = find_control(cw, clicked_btn_id);
                    if (bc && bc->generation == clicked_btn_gen) {
                        bc->state &= ~CTRL_STATE_PRESSED;
                        ctrl_bump_win_rev_locked(window_handle, live_gen);
                    }
                }
            }
            spin_unlock_irqrestore(&s_ctrl_lock, flags);
            wm_mark_dirty();
        }
    }

    return consumed;
}

int ctrl_has_focused_control(int window_handle)
{
    uint32_t live_gen = wm_get_window_generation(window_handle);
    uint64_t flags;
    struct ctrl_window *cw;
    int has_focus = 0;

    spin_lock_irqsave(&s_ctrl_lock, &flags);
    cw = get_ctrl_window_locked(window_handle, live_gen);
    if (cw && cw->focused_id >= 0 && ctrl_is_focusable(find_control(cw, cw->focused_id)))
        has_focus = 1;
    spin_unlock_irqrestore(&s_ctrl_lock, flags);
    return has_focus;
}

static int ctrl_key_to_focused(int window_handle, uint32_t live_gen,
                               const uint32_t *focus_rev, char key)
{
    uint64_t flags;
    struct ctrl_window *cw;
    struct control *c;
    uint32_t i;
    int handled = 0;
    int dirty = 0;

    spin_lock_irqsave(&s_ctrl_lock, &flags);
    if (focus_rev) {
        int32_t cur_wh;
        uint32_t cur_gen, cur_rev;

        /* Control focus and carets change, and advance this revision, under s_ctrl_lock. */
        wm_snapshot_focused_target(&cur_wh, &cur_gen, &cur_rev);
        if (cur_wh != window_handle || cur_gen != live_gen || cur_rev != *focus_rev) {
            spin_unlock_irqrestore(&s_ctrl_lock, flags);
            return CTRL_KEY_STALE;
        }
    }
    cw = get_ctrl_window_locked(window_handle, live_gen);
    if (cw && cw->focused_id >= 0) {
        c = find_control(cw, cw->focused_id);
        if (c && c->type == CTRL_TEXTBOX &&
            (c->state & CTRL_STATE_ENABLED) &&
            (c->state & CTRL_STATE_VISIBLE)) {
            switch (key) {
            case '\b':  /* Backspace */
                if (c->data.textbox.cursor_pos > 0) {
                    for (i = c->data.textbox.cursor_pos; i <= c->data.textbox.text_len; i++) {
                        c->data.textbox.text[i - 1] = c->data.textbox.text[i];
                    }
                    c->data.textbox.cursor_pos--;
                    c->data.textbox.text_len--;
                    dirty = 1;
                }
                handled = 1;
                break;

            case 0x7F:  /* Delete */
                if (c->data.textbox.cursor_pos < c->data.textbox.text_len) {
                    for (i = c->data.textbox.cursor_pos; i < c->data.textbox.text_len; i++) {
                        c->data.textbox.text[i] = c->data.textbox.text[i + 1];
                    }
                    c->data.textbox.text_len--;
                    dirty = 1;
                }
                handled = 1;
                break;

            default:
                if (key >= 32 && key <= 126) {
                    if (c->data.textbox.text_len < CTRL_TEXT_MAX - 1) {
                        for (i = c->data.textbox.text_len + 1;
                             i > c->data.textbox.cursor_pos; i--) {
                            c->data.textbox.text[i] = c->data.textbox.text[i - 1];
                        }
                        c->data.textbox.text[c->data.textbox.cursor_pos] = key;
                        c->data.textbox.cursor_pos++;
                        c->data.textbox.text_len++;
                        c->data.textbox.text[c->data.textbox.text_len] = '\0';
                        dirty = 1;
                    }
                    handled = 1;
                }
                break;
            }
        }
    }
    if (dirty)
        ctrl_bump_win_rev_locked(window_handle, live_gen);
    spin_unlock_irqrestore(&s_ctrl_lock, flags);

    if (dirty)
        wm_mark_dirty();
    return handled;
}

int ctrl_handle_key(int window_handle, char key)
{
    return ctrl_key_to_focused(window_handle, wm_get_window_generation(window_handle),
                               (const uint32_t *)0, key);
}

int ctrl_handle_key_for(int window_handle, uint32_t window_gen, uint32_t focus_rev, char key)
{
    return ctrl_key_to_focused(window_handle, window_gen, &focus_rev, key);
}

/* ============================================================================
 * Accessors
 * ============================================================================ */

void ctrl_set_text(int window_handle, int ctrl_id, const char *text)
{
    uint32_t live_gen = wm_get_window_generation(window_handle);
    uint64_t flags;
    struct ctrl_window *cw;
    struct control *c;
    int dirty = 0;

    if (!text)
        text = "";

    spin_lock_irqsave(&s_ctrl_lock, &flags);
    cw = get_ctrl_window_locked(window_handle, live_gen);
    if (cw) {
        c = find_control(cw, ctrl_id);
        if (c) {
            switch (c->type) {
            case CTRL_BUTTON:
                ctrl_strcpy(c->data.button.text, text, CTRL_TEXT_MAX);
                dirty = 1;
                break;
            case CTRL_LABEL:
                ctrl_strcpy(c->data.label.text, text, CTRL_TEXT_MAX);
                dirty = 1;
                break;
            case CTRL_TEXTBOX:
                ctrl_strcpy(c->data.textbox.text, text, CTRL_TEXT_MAX);
                c->data.textbox.text_len = ctrl_strlen(c->data.textbox.text);
                if (cw->focused_id == ctrl_id &&
                    c->data.textbox.cursor_pos != c->data.textbox.text_len)
                    ctrl_bump_input_focus_locked(window_handle, live_gen);
                c->data.textbox.cursor_pos = c->data.textbox.text_len;
                c->data.textbox.scroll_offset = 0u;
                dirty = 1;
                break;
            default:
                break;
            }
        }
    }
    if (dirty)
        ctrl_bump_win_rev_locked(window_handle, live_gen);
    spin_unlock_irqrestore(&s_ctrl_lock, flags);

    if (dirty)
        wm_mark_dirty();
}

int ctrl_copy_text(int window_handle, int ctrl_id,
                   char *out_buf, uint32_t buf_size)
{
    uint32_t live_gen = wm_get_window_generation(window_handle);
    uint64_t flags;
    struct ctrl_window *cw;
    struct control *c;
    const char *src = (const char *)0;
    uint32_t len = 0u;
    int rc = -1;

    if (!out_buf || buf_size == 0u)
        return -1;

    spin_lock_irqsave(&s_ctrl_lock, &flags);
    cw = get_ctrl_window_locked(window_handle, live_gen);
    if (cw) {
        c = find_control(cw, ctrl_id);
        if (c) {
            switch (c->type) {
            case CTRL_BUTTON:  src = c->data.button.text;  break;
            case CTRL_LABEL:   src = c->data.label.text;   break;
            case CTRL_TEXTBOX: src = c->data.textbox.text; break;
            default:           src = "";                   break;
            }
            while (len + 1u < buf_size && src[len] != '\0') {
                out_buf[len] = src[len];
                len++;
            }
            out_buf[len] = '\0';
            rc = (int)len;
        }
    }
    spin_unlock_irqrestore(&s_ctrl_lock, flags);
    return rc;
}

const char *ctrl_get_text(int window_handle, int ctrl_id)
{
    uint32_t live_gen = wm_get_window_generation(window_handle);
    uint64_t flags;
    struct ctrl_window *cw;
    struct control *c;
    const char *res = "";

    spin_lock_irqsave(&s_ctrl_lock, &flags);
    cw = get_ctrl_window_locked(window_handle, live_gen);
    if (cw) {
        c = find_control(cw, ctrl_id);
        if (c) {
            switch (c->type) {
            case CTRL_BUTTON:  res = c->data.button.text;  break;
            case CTRL_LABEL:   res = c->data.label.text;   break;
            case CTRL_TEXTBOX: res = c->data.textbox.text; break;
            default:           res = "";                   break;
            }
        }
    }
    spin_unlock_irqrestore(&s_ctrl_lock, flags);
    return res;
}

void ctrl_set_scroll_pos(int window_handle, int ctrl_id, uint32_t pos)
{
    uint32_t live_gen = wm_get_window_generation(window_handle);
    uint64_t flags;
    struct ctrl_window *cw;
    struct control *c;
    int dirty = 0;

    spin_lock_irqsave(&s_ctrl_lock, &flags);
    cw = get_ctrl_window_locked(window_handle, live_gen);
    if (cw) {
        c = find_control(cw, ctrl_id);
        if (c && c->type == CTRL_SCROLLBAR) {
            if (pos > c->data.scrollbar.max_value)
                pos = c->data.scrollbar.max_value;
            c->data.scrollbar.position = pos;
            ctrl_bump_win_rev_locked(window_handle, live_gen);
            dirty = 1;
        }
    }
    spin_unlock_irqrestore(&s_ctrl_lock, flags);

    if (dirty)
        wm_mark_dirty();
}

uint32_t ctrl_get_scroll_pos(int window_handle, int ctrl_id)
{
    uint32_t live_gen = wm_get_window_generation(window_handle);
    uint64_t flags;
    struct ctrl_window *cw;
    struct control *c;
    uint32_t pos = 0u;

    spin_lock_irqsave(&s_ctrl_lock, &flags);
    cw = get_ctrl_window_locked(window_handle, live_gen);
    if (cw) {
        c = find_control(cw, ctrl_id);
        if (c && c->type == CTRL_SCROLLBAR)
            pos = c->data.scrollbar.position;
    }
    spin_unlock_irqrestore(&s_ctrl_lock, flags);
    return pos;
}

void ctrl_set_focus(int window_handle, int ctrl_id)
{
    uint32_t live_gen = wm_get_window_generation(window_handle);
    uint64_t flags;
    struct ctrl_window *cw;
    struct control *target;
    int i;
    int changed = 0;
    int dirty = 0;

    spin_lock_irqsave(&s_ctrl_lock, &flags);
    cw = get_ctrl_window_locked(window_handle, live_gen);
    if (cw) {
        if (ctrl_id < 0) {
            if (cw->focused_id != -1) {
                cw->focused_id = -1;
                changed = 1;
                ctrl_bump_win_rev_locked(window_handle, live_gen);
            }
            for (i = 0; i < cw->count; i++)
                cw->controls[i].state &= ~CTRL_STATE_FOCUSED;
            dirty = 1;
        } else {
            target = find_control(cw, ctrl_id);
            if (ctrl_is_focusable(target)) {
                if (cw->focused_id != ctrl_id) {
                    cw->focused_id = ctrl_id;
                    changed = 1;
                }
                /* Always advance this window's semantic focus claim rev so explicit live
                 * control focus supersedes custom-node focus without dropping queued keys
                 * when focused_id did not change. */
                cw->focus_claim_rev = ctrl_bump_claim_rev_locked(window_handle, live_gen);
                ctrl_bump_win_rev_locked(window_handle, live_gen);
                for (i = 0; i < cw->count; i++) {
                    if (cw->controls[i].id == ctrl_id)
                        cw->controls[i].state |= CTRL_STATE_FOCUSED;
                    else
                        cw->controls[i].state &= ~CTRL_STATE_FOCUSED;
                }
                dirty = 1;
            }
        }
    }
    if (changed)
        ctrl_bump_input_focus_locked(window_handle, live_gen);
    spin_unlock_irqrestore(&s_ctrl_lock, flags);

    if (dirty)
        wm_mark_dirty();
}

void ctrl_set_enabled(int window_handle, int ctrl_id, int enabled)
{
    uint32_t live_gen = wm_get_window_generation(window_handle);
    uint64_t flags;
    struct ctrl_window *cw;
    int i;
    int dirty = 0;
    int focus_cleared = 0;

    spin_lock_irqsave(&s_ctrl_lock, &flags);
    cw = get_ctrl_window_locked(window_handle, live_gen);
    if (cw) {
        for (i = 0; i < cw->count; i++) {
            if (cw->controls[i].id == ctrl_id) {
                if (enabled) {
                    cw->controls[i].state |= CTRL_STATE_ENABLED;
                } else {
                    cw->controls[i].state &= ~CTRL_STATE_ENABLED;
                    if (cw->controls[i].type == CTRL_SCROLLBAR)
                        cw->controls[i].data.scrollbar.dragging = 0;
                    if (cw->focused_id == ctrl_id) {
                        cw->focused_id = -1;
                        cw->controls[i].state &= ~CTRL_STATE_FOCUSED;
                        focus_cleared = 1;
                    }
                }
                ctrl_bump_win_rev_locked(window_handle, live_gen);
                dirty = 1;
                break;
            }
        }
    }
    if (focus_cleared)
        ctrl_bump_input_focus_locked(window_handle, live_gen);
    spin_unlock_irqrestore(&s_ctrl_lock, flags);

    if (dirty)
        wm_mark_dirty();
}

/* ============================================================================
 * Accessibility & semantic metadata
 * ============================================================================ */

int ctrl_resolve_accessible_name(const struct control *c,
                                 char *out_buf, uint32_t buf_size)
{
    const char *src;
    uint32_t len = 0;

    if (!c || !out_buf || buf_size == 0u)
        return -1;

    /* Prefer explicit accessible_name (stable across textbox value edits);
     * fall back to static display text for buttons and labels, orientation-specific
     * default for scrollbars, and never textbox editable value. */
    if (c->accessible_name[0] != '\0') {
        src = c->accessible_name;
    } else if (c->type == CTRL_BUTTON && c->data.button.text[0] != '\0') {
        src = c->data.button.text;
    } else if (c->type == CTRL_LABEL && c->data.label.text[0] != '\0') {
        src = c->data.label.text;
    } else if (c->type == CTRL_SCROLLBAR) {
        src = (c->data.scrollbar.orientation == CTRL_SCROLLBAR_HORIZ)
                  ? "Horizontal ScrollBar" : "Vertical ScrollBar";
    } else {
        src = "";
    }

    while (len + 1u < buf_size && src[len] != '\0') {
        out_buf[len] = src[len];
        len++;
    }
    out_buf[len] = '\0';
    return (int)len;
}

void ctrl_resolve_colors(const struct control *c,
                         uint32_t *out_fg, uint32_t *out_bg)
{
    uint32_t fg = CTRL_COLOR_TEXT;
    uint32_t bg = CTRL_COLOR_BG;

    if (!c) {
        if (out_fg) *out_fg = 0u;
        if (out_bg) *out_bg = 0u;
        return;
    }

    switch (c->type) {
    case CTRL_BUTTON:
        if (!(c->state & CTRL_STATE_ENABLED)) {
            bg = CTRL_COLOR_BG_DISABLED;
            fg = CTRL_COLOR_TEXT_DIM;
        } else {
            fg = CTRL_COLOR_TEXT;
            if (c->state & CTRL_STATE_PRESSED)
                bg = CTRL_COLOR_BG_PRESSED;
            else if (c->state & CTRL_STATE_HOVERED)
                bg = CTRL_COLOR_BG_HOVER;
            else
                bg = CTRL_COLOR_BG;
        }
        break;
    case CTRL_LABEL:
        /* draw_label renders transparently over owner-painted surface; report 0 for unavailable bg. */
        fg = c->data.label.fg_color;
        bg = 0u;
        break;
    case CTRL_TEXTBOX:
        fg = CTRL_COLOR_TEXT;
        bg = CTRL_COLOR_TEXTBOX_BG;
        break;
    case CTRL_SCROLLBAR:
        fg = ((c->state & CTRL_STATE_HOVERED) || c->data.scrollbar.dragging)
             ? CTRL_COLOR_SCROLL_HOVER : CTRL_COLOR_SCROLL_THUMB;
        bg = CTRL_COLOR_SCROLL_BG;
        break;
    default:
        break;
    }

    if (out_fg) *out_fg = fg;
    if (out_bg) *out_bg = bg;
}

int ctrl_set_accessible_name(int window_handle, int ctrl_id, const char *name)
{
    uint32_t live_gen = wm_get_window_generation(window_handle);
    uint64_t flags;
    struct ctrl_window *cw;
    struct control *c;
    int rc = -1;

    spin_lock_irqsave(&s_ctrl_lock, &flags);
    cw = get_ctrl_window_locked(window_handle, live_gen);
    if (cw) {
        c = find_control(cw, ctrl_id);
        if (c) {
            if (name)
                ctrl_strcpy(c->accessible_name, name, CTRL_ACCESS_NAME_MAX);
            else
                c->accessible_name[0] = '\0';
            ctrl_bump_win_rev_locked(window_handle, live_gen);
            rc = 0;
        }
    }
    spin_unlock_irqrestore(&s_ctrl_lock, flags);
    return rc;
}

int ctrl_set_description(int window_handle, int ctrl_id, const char *desc)
{
    uint32_t live_gen = wm_get_window_generation(window_handle);
    uint64_t flags;
    struct ctrl_window *cw;
    struct control *c;
    int rc = -1;

    spin_lock_irqsave(&s_ctrl_lock, &flags);
    cw = get_ctrl_window_locked(window_handle, live_gen);
    if (cw) {
        c = find_control(cw, ctrl_id);
        if (c) {
            if (desc)
                ctrl_strcpy(c->description, desc, CTRL_ACCESS_DESC_MAX);
            else
                c->description[0] = '\0';
            ctrl_bump_win_rev_locked(window_handle, live_gen);
            rc = 0;
        }
    }
    spin_unlock_irqrestore(&s_ctrl_lock, flags);
    return rc;
}

int ctrl_set_inventory_id(int window_handle, int ctrl_id, const char *inventory_id)
{
    uint32_t live_gen = wm_get_window_generation(window_handle);
    uint64_t flags;
    struct ctrl_window *cw;
    struct control *c;
    int rc = -1;

    if (!ui_access_inventory_id_fits(inventory_id))
        return -1;

    spin_lock_irqsave(&s_ctrl_lock, &flags);
    cw = get_ctrl_window_locked(window_handle, live_gen);
    if (cw) {
        c = find_control(cw, ctrl_id);
        if (c) {
            ctrl_strcpy(c->inventory_id, inventory_id ? inventory_id : "", WM_INVENTORY_ID_MAX);
            ctrl_bump_win_rev_locked(window_handle, live_gen);
            rc = 0;
        }
    }
    spin_unlock_irqrestore(&s_ctrl_lock, flags);
    return rc;
}

uint32_t ctrl_get_generation(int window_handle, int ctrl_id)
{
    uint32_t live_gen = wm_get_window_generation(window_handle);
    uint64_t flags;
    struct ctrl_window *cw;
    struct control *c;
    uint32_t gen = 0u;

    spin_lock_irqsave(&s_ctrl_lock, &flags);
    cw = get_ctrl_window_locked(window_handle, live_gen);
    if (cw) {
        c = find_control(cw, ctrl_id);
        if (c)
            gen = c->generation;
    }
    spin_unlock_irqrestore(&s_ctrl_lock, flags);
    return gen;
}

int ctrl_get_accessible_role(int window_handle, int ctrl_id)
{
    uint32_t live_gen = wm_get_window_generation(window_handle);
    uint64_t flags;
    struct ctrl_window *cw;
    struct control *c;
    int role = (int)UI_ROLE_NONE;

    spin_lock_irqsave(&s_ctrl_lock, &flags);
    cw = get_ctrl_window_locked(window_handle, live_gen);
    if (cw) {
        c = find_control(cw, ctrl_id);
        if (c) {
            switch (c->type) {
            case CTRL_BUTTON:    role = (int)UI_ROLE_BUTTON;    break;
            case CTRL_LABEL:     role = (int)UI_ROLE_LABEL;     break;
            case CTRL_TEXTBOX:   role = (int)UI_ROLE_TEXTBOX;   break;
            case CTRL_SCROLLBAR: role = (int)UI_ROLE_SCROLLBAR; break;
            default:             role = (int)UI_ROLE_NONE;      break;
            }
        }
    }
    spin_unlock_irqrestore(&s_ctrl_lock, flags);
    return role;
}

int ctrl_get_accessible_name(int window_handle, int ctrl_id,
                             char *out_buf, uint32_t buf_size)
{
    uint32_t live_gen = wm_get_window_generation(window_handle);
    uint64_t flags;
    struct ctrl_window *cw;
    struct control *c;
    int rc = -1;

    if (!out_buf || buf_size == 0u)
        return -1;

    spin_lock_irqsave(&s_ctrl_lock, &flags);
    cw = get_ctrl_window_locked(window_handle, live_gen);
    if (cw) {
        c = find_control(cw, ctrl_id);
        if (c)
            rc = ctrl_resolve_accessible_name(c, out_buf, buf_size);
    }
    spin_unlock_irqrestore(&s_ctrl_lock, flags);
    return rc;
}

int ctrl_snapshot_window(int window_handle, uint32_t window_gen,
                         struct ctrl_window *out)
{
    uint64_t flags;
    uint32_t i;
    int rc = -1;

    if (!out || window_gen == 0u)
        return -1;
    if (atomic_read(&ctrl_init_state) != CTRL_INIT_READY)
        return -1;

    /* Pure read-only snapshot: never retires or mutates any slot, so a stale
     * generation sample from another CPU can never erase a replacement window's controls. */
    spin_lock_irqsave(&s_ctrl_lock, &flags);
    if (ctrl_windows) {
        for (i = 0; i < CTRL_MAX_WINDOWS; i++) {
            if (ctrl_windows[i].active &&
                ctrl_windows[i].window_handle == window_handle &&
                ctrl_windows[i].window_gen == window_gen) {
                memcpy(out, &ctrl_windows[i], sizeof(*out));
                rc = 0;
                break;
            }
        }
    }
    spin_unlock_irqrestore(&s_ctrl_lock, flags);
    return rc;
}

uint32_t ctrl_get_window_focus_claim_rev(int window_handle, uint32_t window_gen)
{
    uint64_t flags;
    uint32_t rev;

    if (window_gen == 0u || atomic_read(&ctrl_init_state) != CTRL_INIT_READY)
        return 0u;

    spin_lock_irqsave(&s_ctrl_lock, &flags);
    rev = ctrl_get_claim_rev_locked(window_handle, window_gen);
    spin_unlock_irqrestore(&s_ctrl_lock, flags);
    return rev;
}
