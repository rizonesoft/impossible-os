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
#include "desktop/wm.h"
#include "ui_access.h"
#include "desktop/font.h"       /* bitmap font -- kept as fallback */
#include "font_mgr.h"            /* TrueType fonts -- primary rendering */
#include "kernel/drivers/framebuffer.h"
#include "kernel/mm/pmm.h"      /* pmm_alloc_pages_hhdm -- frame-backed window pool */
#include "kernel/klog.h"
#include "libc/string.h"        /* memset -- zero the frame-backed window pool */
#include "kernel/atomic.h"      /* atomic_t -- concurrency-safe ctrl_init() */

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
static uintptr_t           ctrl_windows_phys;
static uint64_t            ctrl_windows_pages;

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

/* Find a ctrl_window for a WM handle, auto-retiring stale slots whose WM
 * window generation no longer matches (prevents handle reuse inheritance). */
static struct ctrl_window *get_ctrl_window(int window_handle)
{
    uint32_t i;
    uint32_t live_gen;

    if (atomic_read(&ctrl_init_state) != CTRL_INIT_READY)
        return (struct ctrl_window *)0;

    live_gen = wm_get_window_generation(window_handle);

    /* Look for existing slot */
    for (i = 0; i < CTRL_MAX_WINDOWS; i++) {
        if (ctrl_windows[i].active &&
            ctrl_windows[i].window_handle == window_handle) {
            if (ctrl_windows[i].window_gen != 0u &&
                live_gen != ctrl_windows[i].window_gen) {
                ctrl_windows[i].active = 0;
                ctrl_windows[i].count = 0;
                ctrl_windows[i].focused_id = -1;
                ctrl_windows[i].window_gen = 0u;
                return (struct ctrl_window *)0;
            }
            return &ctrl_windows[i];
        }
    }

    return (struct ctrl_window *)0;
}

static struct ctrl_window *get_or_create_ctrl_window(int window_handle)
{
    uint32_t i;
    struct ctrl_window *cw;

    cw = get_ctrl_window(window_handle);
    if (cw)
        return cw;

    if (atomic_read(&ctrl_init_state) != CTRL_INIT_READY)
        return (struct ctrl_window *)0;

    /* Allocate a new slot */
    for (i = 0; i < CTRL_MAX_WINDOWS; i++) {
        if (!ctrl_windows[i].active) {
            cw = &ctrl_windows[i];
            cw->active = 1;
            cw->window_handle = window_handle;
            cw->window_gen = wm_get_window_generation(window_handle);
            cw->count = 0;
            cw->focused_id = -1;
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
    uintptr_t phys = ctrl_windows_phys;
    uint64_t  pages = ctrl_windows_pages;
    int       had_pool = (ctrl_windows != (struct ctrl_window *)0);

    ctrl_windows       = (struct ctrl_window *)0;
    ctrl_windows_phys  = 0;
    ctrl_windows_pages = 0;
    atomic_set(&ctrl_init_state, CTRL_INIT_UNINIT);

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
    struct ctrl_window *cw = get_or_create_ctrl_window(window_handle);
    struct control *c;

    if (!cw)
        return -1;

    c = alloc_control(cw, window_handle);
    if (!c)
        return -1;

    c->type = CTRL_BUTTON;
    c->x = x;
    c->y = y;
    c->w = w;
    c->h = h;
    ctrl_strcpy(c->data.button.text, text ? text : "Button", CTRL_TEXT_MAX);
    c->data.button.on_click = on_click;

    return c->id;
}

int ctrl_create_label(int window_handle, uint32_t x, uint32_t y,
                      uint32_t w, uint32_t h, const char *text,
                      uint32_t fg_color)
{
    struct ctrl_window *cw = get_or_create_ctrl_window(window_handle);
    struct control *c;

    if (!cw)
        return -1;

    c = alloc_control(cw, window_handle);
    if (!c)
        return -1;

    c->type = CTRL_LABEL;
    c->x = x;
    c->y = y;
    c->w = w;
    c->h = h;
    ctrl_strcpy(c->data.label.text, text ? text : "", CTRL_TEXT_MAX);
    c->data.label.fg_color = fg_color;

    return c->id;
}

int ctrl_create_textbox(int window_handle, uint32_t x, uint32_t y,
                        uint32_t w, uint32_t h)
{
    struct ctrl_window *cw = get_or_create_ctrl_window(window_handle);
    struct control *c;

    if (!cw)
        return -1;

    c = alloc_control(cw, window_handle);
    if (!c)
        return -1;

    c->type = CTRL_TEXTBOX;
    c->x = x;
    c->y = y;
    c->w = w;
    c->h = h;
    c->data.textbox.text[0] = '\0';
    c->data.textbox.cursor_pos = 0;
    c->data.textbox.text_len = 0;
    c->data.textbox.scroll_offset = 0;

    return c->id;
}

int ctrl_create_scrollbar(int window_handle, uint32_t x, uint32_t y,
                          uint32_t w, uint32_t h, uint8_t orientation,
                          uint32_t max_value, uint32_t page_size)
{
    struct ctrl_window *cw = get_or_create_ctrl_window(window_handle);
    struct control *c;

    if (!cw)
        return -1;

    c = alloc_control(cw, window_handle);
    if (!c)
        return -1;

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

    return c->id;
}

/* ============================================================================
 * Destruction
 * ============================================================================ */

void ctrl_destroy(int window_handle, int ctrl_id)
{
    struct ctrl_window *cw = get_ctrl_window(window_handle);
    struct control *c;

    if (!cw)
        return;

    c = find_control(cw, ctrl_id);
    if (c)
        c->type = CTRL_NONE;
}

void ctrl_destroy_all(int window_handle)
{
    uint32_t i;

    if (atomic_read(&ctrl_init_state) != CTRL_INIT_READY)
        return;

    for (i = 0; i < CTRL_MAX_WINDOWS; i++) {
        if (ctrl_windows[i].active &&
            ctrl_windows[i].window_handle == window_handle) {
            ctrl_windows[i].active = 0;
            ctrl_windows[i].count = 0;
            ctrl_windows[i].focused_id = -1;
            ctrl_windows[i].window_gen = 0u;
            return;
        }
    }
}

/* ============================================================================
 * Drawing -- each control type has its own draw function
 * ============================================================================ */

static void draw_button(struct control *c)
{
    uint32_t bg;
    int handle = c->window_handle;

    /* Choose background based on state */
    if (!(c->state & CTRL_STATE_ENABLED)) {
        bg = CTRL_COLOR_BG_DISABLED;
    } else if (c->state & CTRL_STATE_PRESSED) {
        bg = CTRL_COLOR_BG_PRESSED;
    } else if (c->state & CTRL_STATE_HOVERED) {
        bg = CTRL_COLOR_BG_HOVER;
    } else {
        bg = CTRL_COLOR_BG;
    }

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
    {
        uint32_t fg = (c->state & CTRL_STATE_ENABLED) ? CTRL_COLOR_TEXT
                                                       : CTRL_COLOR_TEXT_DIM;
        draw_text_centered(handle, c->x, c->y, c->w, c->h,
                           c->data.button.text, fg, bg);
    }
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

static void draw_textbox(struct control *c)
{
    int handle = c->window_handle;
    uint32_t focused = (c->state & CTRL_STATE_FOCUSED);
    uint32_t border_color = focused ? CTRL_COLOR_CURSOR : CTRL_COLOR_BORDER;
    uint32_t bg = CTRL_COLOR_TEXTBOX_BG;
    uint32_t visible_chars;
    uint32_t draw_len;
    int px_size = 14;
    ttf_font_t *f = ttf_get(FONT_UI, px_size);
    /* Average char width for cursor positioning (monospace approximation) */
    uint32_t avg_cw = 7;  /* fallback */
    uint32_t text_h = (uint32_t)px_size;

    if (f) {
        int mw = ttf_measure_width(f, "ABCabc123");
        if (mw > 0) avg_cw = (uint32_t)mw / 9;
        if (avg_cw == 0) avg_cw = 7;
    }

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

    /* Text content area: 4px padding on each side */
    visible_chars = (c->w - 8) / avg_cw;
    if (visible_chars == 0)
        visible_chars = 1;

    /* Adjust scroll_offset to keep cursor visible */
    if (c->data.textbox.cursor_pos < c->data.textbox.scroll_offset) {
        c->data.textbox.scroll_offset = c->data.textbox.cursor_pos;
    }
    if (c->data.textbox.cursor_pos >= c->data.textbox.scroll_offset + visible_chars) {
        c->data.textbox.scroll_offset =
            c->data.textbox.cursor_pos - visible_chars + 1;
    }

    /* Draw visible text */
    draw_len = c->data.textbox.text_len - c->data.textbox.scroll_offset;
    if (draw_len > visible_chars)
        draw_len = visible_chars;

    if (draw_len > 0) {
        draw_text_left(handle, c->x + 4, c->y, c->h,
                       c->data.textbox.text + c->data.textbox.scroll_offset,
                       draw_len, CTRL_COLOR_TEXT, bg);
    }

    /* Draw cursor using TTF-measured position */
    if (focused) {
        /* Measure exact pixel width of text before cursor */
        uint32_t cursor_x = c->x + 4;
        if (f && c->data.textbox.cursor_pos > c->data.textbox.scroll_offset) {
            char tmp[256];
            uint32_t n = c->data.textbox.cursor_pos - c->data.textbox.scroll_offset;
            uint32_t ti;
            if (n > 255) n = 255;
            for (ti = 0; ti < n; ti++)
                tmp[ti] = c->data.textbox.text[c->data.textbox.scroll_offset + ti];
            tmp[n] = '\0';
            cursor_x += (uint32_t)ttf_measure_width(f, tmp);
        }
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

    thumb_color = (c->state & CTRL_STATE_HOVERED) || c->data.scrollbar.dragging
                  ? CTRL_COLOR_SCROLL_HOVER : CTRL_COLOR_SCROLL_THUMB;

    if (c->data.scrollbar.orientation == CTRL_SCROLLBAR_VERT) {
        /* Vertical scrollbar */
        track_len = c->h - 4;  /* 2px padding top/bottom */

        /* Thumb proportional to page_size / (max_value + page_size) */
        if (c->data.scrollbar.page_size > 0) {
            thumb_len = (track_len * c->data.scrollbar.page_size) /
                        (c->data.scrollbar.max_value + c->data.scrollbar.page_size);
        } else {
            thumb_len = track_len / 4;
        }
        if (thumb_len < 16)
            thumb_len = 16;
        if (thumb_len > track_len)
            thumb_len = track_len;

        /* Thumb position proportional to current position */
        if (c->data.scrollbar.max_value > 0) {
            thumb_pos = (c->data.scrollbar.position *
                         (track_len - thumb_len)) /
                        c->data.scrollbar.max_value;
        } else {
            thumb_pos = 0;
        }

        /* Draw thumb */
        wm_fill_rect(handle,
                     c->x + 2, c->y + 2 + thumb_pos,
                     c->w - 4, thumb_len,
                     thumb_color);
    } else {
        /* Horizontal scrollbar */
        track_len = c->w - 4;

        if (c->data.scrollbar.page_size > 0) {
            thumb_len = (track_len * c->data.scrollbar.page_size) /
                        (c->data.scrollbar.max_value + c->data.scrollbar.page_size);
        } else {
            thumb_len = track_len / 4;
        }
        if (thumb_len < 16)
            thumb_len = 16;
        if (thumb_len > track_len)
            thumb_len = track_len;

        if (c->data.scrollbar.max_value > 0) {
            thumb_pos = (c->data.scrollbar.position *
                         (track_len - thumb_len)) /
                        c->data.scrollbar.max_value;
        } else {
            thumb_pos = 0;
        }

        wm_fill_rect(handle,
                     c->x + 2 + thumb_pos, c->y + 2,
                     thumb_len, c->h - 4,
                     thumb_color);
    }
}

/* ---- Public draw functions ---- */

void ctrl_draw(int window_handle, int ctrl_id)
{
    struct ctrl_window *cw = get_ctrl_window(window_handle);
    struct control *c;

    if (!cw)
        return;

    c = find_control(cw, ctrl_id);
    if (!c || c->type == CTRL_NONE)
        return;
    if (!(c->state & CTRL_STATE_VISIBLE))
        return;

    switch (c->type) {
    case CTRL_BUTTON:    draw_button(c);    break;
    case CTRL_LABEL:     draw_label(c);     break;
    case CTRL_TEXTBOX:   draw_textbox(c);   break;
    case CTRL_SCROLLBAR: draw_scrollbar(c); break;
    default: break;
    }
}

void ctrl_draw_all(int window_handle)
{
    struct ctrl_window *cw = get_ctrl_window(window_handle);
    int i;

    if (!cw)
        return;

    for (i = 0; i < cw->count; i++) {
        if (cw->controls[i].type != CTRL_NONE &&
            (cw->controls[i].state & CTRL_STATE_VISIBLE)) {
            switch (cw->controls[i].type) {
            case CTRL_BUTTON:    draw_button(&cw->controls[i]);    break;
            case CTRL_LABEL:     draw_label(&cw->controls[i]);     break;
            case CTRL_TEXTBOX:   draw_textbox(&cw->controls[i]);   break;
            case CTRL_SCROLLBAR: draw_scrollbar(&cw->controls[i]); break;
            default: break;
            }
        }
    }
}

/* ============================================================================
 * Event routing
 * ============================================================================ */

/* Previous button state for edge detection */
static uint8_t ctrl_prev_buttons = 0;

int ctrl_handle_mouse(int window_handle, int32_t cx, int32_t cy,
                      uint8_t buttons)
{
    struct ctrl_window *cw = get_ctrl_window(window_handle);
    uint8_t left_now = buttons & 0x01;
    uint8_t left_pressed = left_now && !(ctrl_prev_buttons & 0x01);
    uint8_t left_released = !left_now && (ctrl_prev_buttons & 0x01);
    int i;
    int consumed = 0;

    ctrl_prev_buttons = buttons;

    if (!cw)
        return 0;

    /* Handle scrollbar dragging first */
    for (i = 0; i < cw->count; i++) {
        struct control *c = &cw->controls[i];
        if (c->type != CTRL_SCROLLBAR || !c->data.scrollbar.dragging)
            continue;

        if (left_now) {
            /* Update position based on mouse */
            uint32_t track_len, thumb_len;
            int32_t pos_px;

            if (c->data.scrollbar.orientation == CTRL_SCROLLBAR_VERT) {
                track_len = c->h - 4;
                if (c->data.scrollbar.page_size > 0) {
                    thumb_len = (track_len * c->data.scrollbar.page_size) /
                                (c->data.scrollbar.max_value +
                                 c->data.scrollbar.page_size);
                } else {
                    thumb_len = track_len / 4;
                }
                if (thumb_len < 16) thumb_len = 16;
                if (thumb_len > track_len) thumb_len = track_len;

                pos_px = cy - (int32_t)(c->y + 2) - c->data.scrollbar.drag_offset;
            } else {
                track_len = c->w - 4;
                if (c->data.scrollbar.page_size > 0) {
                    thumb_len = (track_len * c->data.scrollbar.page_size) /
                                (c->data.scrollbar.max_value +
                                 c->data.scrollbar.page_size);
                } else {
                    thumb_len = track_len / 4;
                }
                if (thumb_len < 16) thumb_len = 16;
                if (thumb_len > track_len) thumb_len = track_len;

                pos_px = cx - (int32_t)(c->x + 2) - c->data.scrollbar.drag_offset;
            }

            /* Convert pixel position to scroll value */
            if (pos_px < 0) pos_px = 0;
            if ((uint32_t)pos_px > track_len - thumb_len)
                pos_px = (int32_t)(track_len - thumb_len);

            if (track_len > thumb_len) {
                c->data.scrollbar.position =
                    ((uint32_t)pos_px * c->data.scrollbar.max_value) /
                    (track_len - thumb_len);
            }

            wm_mark_dirty();
            return 1;
        }

        if (left_released) {
            c->data.scrollbar.dragging = 0;
            return 1;
        }
    }

    /* Update hover state and handle clicks */
    for (i = 0; i < cw->count; i++) {
        struct control *c = &cw->controls[i];
        if (c->type == CTRL_NONE || !(c->state & CTRL_STATE_VISIBLE))
            continue;

        if (ctrl_hit_test(c, cx, cy)) {
            /* Hover */
            if (!(c->state & CTRL_STATE_HOVERED)) {
                c->state |= CTRL_STATE_HOVERED;
                wm_mark_dirty();
            }

            if (left_pressed) {
                consumed = 1;

                /* Set focus */
                if (cw->focused_id != c->id) {
                    cw->focused_id = c->id;
                    wm_bump_input_focus_rev();
                }

                /* Update focus state for all controls */
                {
                    int j;
                    for (j = 0; j < cw->count; j++) {
                        if (cw->controls[j].id == c->id)
                            cw->controls[j].state |= CTRL_STATE_FOCUSED;
                        else
                            cw->controls[j].state &= ~CTRL_STATE_FOCUSED;
                    }
                }

                switch (c->type) {
                case CTRL_BUTTON:
                    c->state |= CTRL_STATE_PRESSED;
                    wm_mark_dirty();

                    /* Invoke callback */
                    if (c->data.button.on_click)
                        c->data.button.on_click(c->id, window_handle);

                    c->state &= ~CTRL_STATE_PRESSED;
                    wm_mark_dirty();
                    break;

                case CTRL_TEXTBOX:
                {
                    /* Click to position cursor (TTF-based avg char width) */
                    int32_t rel_x = cx - (int32_t)(c->x + 4);
                    uint32_t char_pos;
                    uint32_t avg_cw = 7;
                    {
                        ttf_font_t *tbf = ttf_get(FONT_UI, 14);
                        if (tbf) {
                            int mw = ttf_measure_width(tbf, "ABCabc123");
                            if (mw > 0) avg_cw = (uint32_t)mw / 9;
                            if (avg_cw == 0) avg_cw = 7;
                        }
                    }

                    if (rel_x < 0) rel_x = 0;
                    char_pos = c->data.textbox.scroll_offset +
                               (uint32_t)rel_x / avg_cw;
                    if (char_pos > c->data.textbox.text_len)
                        char_pos = c->data.textbox.text_len;
                    if (c->data.textbox.cursor_pos != char_pos) {
                        c->data.textbox.cursor_pos = char_pos;
                        wm_bump_input_focus_rev();
                    }
                    wm_mark_dirty();
                    break;
                }

                case CTRL_SCROLLBAR:
                {
                    /* Start thumb drag or jump to position */
                    uint32_t track_len, thumb_len, thumb_pos;
                    int on_thumb = 0;

                    if (c->data.scrollbar.orientation == CTRL_SCROLLBAR_VERT) {
                        track_len = c->h - 4;
                        if (c->data.scrollbar.page_size > 0) {
                            thumb_len = (track_len *
                                         c->data.scrollbar.page_size) /
                                        (c->data.scrollbar.max_value +
                                         c->data.scrollbar.page_size);
                        } else {
                            thumb_len = track_len / 4;
                        }
                        if (thumb_len < 16) thumb_len = 16;
                        if (thumb_len > track_len) thumb_len = track_len;

                        if (c->data.scrollbar.max_value > 0) {
                            thumb_pos = (c->data.scrollbar.position *
                                         (track_len - thumb_len)) /
                                        c->data.scrollbar.max_value;
                        } else {
                            thumb_pos = 0;
                        }

                        /* Check if click is on thumb */
                        {
                            int32_t thumb_top = (int32_t)(c->y + 2 + thumb_pos);
                            if (cy >= thumb_top &&
                                cy < thumb_top + (int32_t)thumb_len) {
                                on_thumb = 1;
                                c->data.scrollbar.drag_offset =
                                    cy - thumb_top;
                            }
                        }
                    } else {
                        track_len = c->w - 4;
                        if (c->data.scrollbar.page_size > 0) {
                            thumb_len = (track_len *
                                         c->data.scrollbar.page_size) /
                                        (c->data.scrollbar.max_value +
                                         c->data.scrollbar.page_size);
                        } else {
                            thumb_len = track_len / 4;
                        }
                        if (thumb_len < 16) thumb_len = 16;
                        if (thumb_len > track_len) thumb_len = track_len;

                        if (c->data.scrollbar.max_value > 0) {
                            thumb_pos = (c->data.scrollbar.position *
                                         (track_len - thumb_len)) /
                                        c->data.scrollbar.max_value;
                        } else {
                            thumb_pos = 0;
                        }

                        {
                            int32_t thumb_left = (int32_t)(c->x + 2 + thumb_pos);
                            if (cx >= thumb_left &&
                                cx < thumb_left + (int32_t)thumb_len) {
                                on_thumb = 1;
                                c->data.scrollbar.drag_offset =
                                    cx - thumb_left;
                            }
                        }
                    }

                    if (on_thumb) {
                        c->data.scrollbar.dragging = 1;
                    } else {
                        /* Jump to click position */
                        uint32_t tl, thl;
                        int32_t p;

                        if (c->data.scrollbar.orientation ==
                            CTRL_SCROLLBAR_VERT) {
                            tl = c->h - 4;
                            thl = thumb_len;
                            p = cy - (int32_t)(c->y + 2) -
                                (int32_t)(thl / 2);
                        } else {
                            tl = c->w - 4;
                            thl = thumb_len;
                            p = cx - (int32_t)(c->x + 2) -
                                (int32_t)(thl / 2);
                        }

                        if (p < 0) p = 0;
                        if ((uint32_t)p > tl - thl)
                            p = (int32_t)(tl - thl);

                        if (tl > thl) {
                            c->data.scrollbar.position =
                                ((uint32_t)p * c->data.scrollbar.max_value) /
                                (tl - thl);
                        }
                    }

                    wm_mark_dirty();
                    break;
                }

                default:
                    break;
                }
            }
        } else {
            /* Mouse not over this control -- clear hover */
            if (c->state & CTRL_STATE_HOVERED) {
                c->state &= ~CTRL_STATE_HOVERED;
                c->state &= ~CTRL_STATE_PRESSED;
                wm_mark_dirty();
            }
        }
    }

    return consumed;
}

int ctrl_has_focused_control(int window_handle)
{
    struct ctrl_window *cw = get_ctrl_window(window_handle);
    if (!cw || cw->focused_id < 0)
        return 0;
    return find_control(cw, cw->focused_id) ? 1 : 0;
}

int ctrl_handle_key(int window_handle, char key)
{
    struct ctrl_window *cw = get_ctrl_window(window_handle);
    struct control *c;
    uint32_t i;

    if (!cw || cw->focused_id < 0)
        return 0;

    c = find_control(cw, cw->focused_id);
    if (!c)
        return 0;

    /* Only textboxes consume keyboard input */
    if (c->type != CTRL_TEXTBOX)
        return 0;

    switch (key) {
    case '\b':  /* Backspace */
        if (c->data.textbox.cursor_pos > 0) {
            /* Shift characters left */
            for (i = c->data.textbox.cursor_pos; i <= c->data.textbox.text_len; i++) {
                c->data.textbox.text[i - 1] = c->data.textbox.text[i];
            }
            c->data.textbox.cursor_pos--;
            c->data.textbox.text_len--;
            wm_mark_dirty();
        }
        return 1;

    case 0x7F:  /* Delete */
        if (c->data.textbox.cursor_pos < c->data.textbox.text_len) {
            for (i = c->data.textbox.cursor_pos; i < c->data.textbox.text_len; i++) {
                c->data.textbox.text[i] = c->data.textbox.text[i + 1];
            }
            c->data.textbox.text_len--;
            wm_mark_dirty();
        }
        return 1;

    default:
        /* Insert printable characters */
        if (key >= 32 && key <= 126) {
            if (c->data.textbox.text_len < CTRL_TEXT_MAX - 1) {
                /* Shift characters right to make room */
                for (i = c->data.textbox.text_len + 1;
                     i > c->data.textbox.cursor_pos; i--) {
                    c->data.textbox.text[i] = c->data.textbox.text[i - 1];
                }
                c->data.textbox.text[c->data.textbox.cursor_pos] = key;
                c->data.textbox.cursor_pos++;
                c->data.textbox.text_len++;
                c->data.textbox.text[c->data.textbox.text_len] = '\0';
                wm_mark_dirty();
            }
            return 1;
        }
        break;
    }

    return 0;
}

/* ============================================================================
 * Accessors
 * ============================================================================ */

void ctrl_set_text(int window_handle, int ctrl_id, const char *text)
{
    struct ctrl_window *cw = get_ctrl_window(window_handle);
    struct control *c;

    if (!cw)
        return;

    c = find_control(cw, ctrl_id);
    if (!c)
        return;

    switch (c->type) {
    case CTRL_BUTTON:
        ctrl_strcpy(c->data.button.text, text, CTRL_TEXT_MAX);
        break;
    case CTRL_LABEL:
        ctrl_strcpy(c->data.label.text, text, CTRL_TEXT_MAX);
        break;
    case CTRL_TEXTBOX:
        ctrl_strcpy(c->data.textbox.text, text, CTRL_TEXT_MAX);
        c->data.textbox.text_len = ctrl_strlen(c->data.textbox.text);
        c->data.textbox.cursor_pos = c->data.textbox.text_len;
        break;
    default:
        break;
    }

    wm_mark_dirty();
}

const char *ctrl_get_text(int window_handle, int ctrl_id)
{
    struct ctrl_window *cw = get_ctrl_window(window_handle);
    struct control *c;

    if (!cw)
        return "";

    c = find_control(cw, ctrl_id);
    if (!c)
        return "";

    switch (c->type) {
    case CTRL_BUTTON:  return c->data.button.text;
    case CTRL_LABEL:   return c->data.label.text;
    case CTRL_TEXTBOX: return c->data.textbox.text;
    default:           return "";
    }
}

void ctrl_set_scroll_pos(int window_handle, int ctrl_id, uint32_t pos)
{
    struct ctrl_window *cw = get_ctrl_window(window_handle);
    struct control *c;

    if (!cw)
        return;

    c = find_control(cw, ctrl_id);
    if (!c || c->type != CTRL_SCROLLBAR)
        return;

    if (pos > c->data.scrollbar.max_value)
        pos = c->data.scrollbar.max_value;
    c->data.scrollbar.position = pos;
    wm_mark_dirty();
}

uint32_t ctrl_get_scroll_pos(int window_handle, int ctrl_id)
{
    struct ctrl_window *cw = get_ctrl_window(window_handle);
    struct control *c;

    if (!cw)
        return 0;

    c = find_control(cw, ctrl_id);
    if (!c || c->type != CTRL_SCROLLBAR)
        return 0;

    return c->data.scrollbar.position;
}

void ctrl_set_focus(int window_handle, int ctrl_id)
{
    struct ctrl_window *cw = get_ctrl_window(window_handle);
    int i;

    if (!cw)
        return;

    if (cw->focused_id != ctrl_id) {
        cw->focused_id = ctrl_id;
        wm_bump_input_focus_rev();
    }

    for (i = 0; i < cw->count; i++) {
        if (cw->controls[i].id == ctrl_id)
            cw->controls[i].state |= CTRL_STATE_FOCUSED;
        else
            cw->controls[i].state &= ~CTRL_STATE_FOCUSED;
    }

    wm_mark_dirty();
}

void ctrl_set_enabled(int window_handle, int ctrl_id, int enabled)
{
    struct ctrl_window *cw = get_ctrl_window(window_handle);
    int i;

    if (!cw)
        return;

    for (i = 0; i < cw->count; i++) {
        if (cw->controls[i].id == ctrl_id) {
            if (enabled)
                cw->controls[i].state |= CTRL_STATE_ENABLED;
            else
                cw->controls[i].state &= ~CTRL_STATE_ENABLED;
            wm_mark_dirty();
            return;
        }
    }
}

/* ============================================================================
 * Accessibility & semantic metadata
 * ============================================================================ */

int ctrl_set_accessible_name(int window_handle, int ctrl_id, const char *name)
{
    struct ctrl_window *cw = get_ctrl_window(window_handle);
    struct control *c;

    if (!cw)
        return -1;
    c = find_control(cw, ctrl_id);
    if (!c)
        return -1;

    if (name)
        ctrl_strcpy(c->accessible_name, name, CTRL_ACCESS_NAME_MAX);
    else
        c->accessible_name[0] = '\0';
    return 0;
}

int ctrl_set_description(int window_handle, int ctrl_id, const char *desc)
{
    struct ctrl_window *cw = get_ctrl_window(window_handle);
    struct control *c;

    if (!cw)
        return -1;
    c = find_control(cw, ctrl_id);
    if (!c)
        return -1;

    if (desc)
        ctrl_strcpy(c->description, desc, CTRL_ACCESS_DESC_MAX);
    else
        c->description[0] = '\0';
    return 0;
}

int ctrl_set_inventory_id(int window_handle, int ctrl_id, const char *inventory_id)
{
    struct ctrl_window *cw = get_ctrl_window(window_handle);
    struct control *c;

    if (!cw)
        return -1;
    c = find_control(cw, ctrl_id);
    if (!c)
        return -1;

    c->inventory_id = inventory_id;
    return 0;
}

uint32_t ctrl_get_generation(int window_handle, int ctrl_id)
{
    struct ctrl_window *cw = get_ctrl_window(window_handle);
    struct control *c;

    if (!cw)
        return 0u;
    c = find_control(cw, ctrl_id);
    if (!c)
        return 0u;
    return c->generation;
}

int ctrl_get_accessible_role(int window_handle, int ctrl_id)
{
    struct ctrl_window *cw = get_ctrl_window(window_handle);
    struct control *c;

    if (!cw)
        return (int)UI_ROLE_NONE;
    c = find_control(cw, ctrl_id);
    if (!c)
        return (int)UI_ROLE_NONE;

    switch (c->type) {
    case CTRL_BUTTON:    return (int)UI_ROLE_BUTTON;
    case CTRL_LABEL:     return (int)UI_ROLE_LABEL;
    case CTRL_TEXTBOX:   return (int)UI_ROLE_TEXTBOX;
    case CTRL_SCROLLBAR: return (int)UI_ROLE_SCROLLBAR;
    default:             return (int)UI_ROLE_NONE;
    }
}

int ctrl_get_accessible_name(int window_handle, int ctrl_id,
                             char *out_buf, uint32_t buf_size)
{
    struct ctrl_window *cw = get_ctrl_window(window_handle);
    struct control *c;
    const char *src = (const char *)0;
    uint32_t len = 0;

    if (!out_buf || buf_size == 0u || !cw)
        return -1;
    c = find_control(cw, ctrl_id);
    if (!c)
        return -1;

    /* Prefer explicit accessible_name (stable across textbox value edits);
     * fall back to static display text for buttons and labels, never textbox value. */
    if (c->accessible_name[0] != '\0') {
        src = c->accessible_name;
    } else if (c->type == CTRL_BUTTON && c->data.button.text[0] != '\0') {
        src = c->data.button.text;
    } else if (c->type == CTRL_LABEL && c->data.label.text[0] != '\0') {
        src = c->data.label.text;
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

int ctrl_snapshot_window(int window_handle, uint32_t window_gen,
                         struct ctrl_window *out)
{
    struct ctrl_window *cw;

    if (!out)
        return -1;
    cw = get_ctrl_window(window_handle);
    if (!cw || !cw->active)
        return -1;
    if (window_gen != 0u && cw->window_gen != 0u && cw->window_gen != window_gen)
        return -1;

    memcpy(out, cw, sizeof(*out));
    return 0;
}
