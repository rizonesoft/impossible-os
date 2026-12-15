/* ============================================================================
 * controls.h -- Common Controls library
 *
 * Reusable GUI controls (Button, Label, TextBox, ScrollBar) that draw into
 * per-window framebuffers via the window manager.  Modelled after Windows
 * Common Controls -- each control has a type, position, size, and state.
 *
 * Usage:
 *   1. Create a window via wm_create_window()
 *   2. Create controls with ctrl_create_button() etc., passing the WM handle
 *   3. Call ctrl_draw_all(handle) each frame to render controls
 *   4. Call ctrl_handle_mouse() / ctrl_handle_key() from your input handler
 *   5. Call ctrl_destroy_all(handle) when the window is destroyed
 * ============================================================================ */

#pragma once

#include "kernel/types.h"
#include "desktop/wm.h"       /* WM_INVENTORY_ID_MAX */

/* ---- Limits ---- */

#define CTRL_MAX_PER_WINDOW  32
#define CTRL_TEXT_MAX        128
#define CTRL_ACCESS_NAME_MAX 64
#define CTRL_ACCESS_DESC_MAX 64
#define CTRL_MAX_WINDOWS     32  /* matches WM_MAX_WINDOWS */

/* ---- Control types ---- */

enum ctrl_type {
    CTRL_NONE = 0,
    CTRL_BUTTON,
    CTRL_LABEL,
    CTRL_TEXTBOX,
    CTRL_SCROLLBAR
};

/* ---- Control state flags ---- */

#define CTRL_STATE_VISIBLE   0x01
#define CTRL_STATE_ENABLED   0x02
#define CTRL_STATE_FOCUSED   0x04
#define CTRL_STATE_HOVERED   0x08
#define CTRL_STATE_PRESSED   0x10

/* ---- Scrollbar orientation ---- */

#define CTRL_SCROLLBAR_VERT  0
#define CTRL_SCROLLBAR_HORIZ 1

/* ---- Callback type ---- */

typedef void (*ctrl_click_fn)(int ctrl_id, int window_handle);

/* ---- Control color scheme ---- */

/* Windows 11 Dark Theme -- neutral grays, accent blue */
#define CTRL_COLOR_BG          0xFF2D2D2D   /* button/control surface    */
#define CTRL_COLOR_BG_HOVER    0xFF3D3D3D   /* hover lift                */
#define CTRL_COLOR_BG_PRESSED  0xFF1A1A1A   /* pressed dim               */
#define CTRL_COLOR_BG_DISABLED 0xFF252525   /* disabled muted            */
#define CTRL_COLOR_BORDER      0xFF454545   /* control border (subtle)   */
#define CTRL_COLOR_TEXT        0xFFFFFFFF   /* primary text              */
#define CTRL_COLOR_TEXT_DIM    0xFF9B9B9B   /* secondary/disabled text   */
#define CTRL_COLOR_CURSOR      0xFF60CDFF   /* accent blue cursor        */
#define CTRL_COLOR_TEXTBOX_BG  0xFF1A1A1A   /* input field background    */
#define CTRL_COLOR_SCROLL_BG   0xFF252525   /* scrollbar track           */
#define CTRL_COLOR_SCROLL_THUMB 0xFF4A4A4A  /* scrollbar thumb           */
#define CTRL_COLOR_SCROLL_HOVER 0xFF5A5A5A  /* scrollbar thumb hover     */

/* ---- Control struct ---- */

struct control {
    enum ctrl_type type;
    int            id;              /* unique ID within the window */
    uint32_t       generation;      /* monotonic per-control generation */
    int            window_handle;   /* owning WM window handle */
    uint32_t       x, y, w, h;     /* position/size in client area */
    uint32_t       state;           /* CTRL_STATE_* flags */
    char           accessible_name[CTRL_ACCESS_NAME_MAX];
    char           description[CTRL_ACCESS_DESC_MAX];
    char           inventory_id[WM_INVENTORY_ID_MAX]; /* Win11 inventory record; empty if none */

    /* Type-specific data */
    union {
        /* Button */
        struct {
            char         text[CTRL_TEXT_MAX];
            ctrl_click_fn on_click;
        } button;

        /* Label */
        struct {
            char     text[CTRL_TEXT_MAX];
            uint32_t fg_color;
        } label;

        /* TextBox */
        struct {
            char     text[CTRL_TEXT_MAX];
            uint32_t cursor_pos;    /* cursor index in text[] */
            uint32_t text_len;      /* current string length */
            uint32_t scroll_offset; /* first visible char index */
        } textbox;

        /* ScrollBar */
        struct {
            uint8_t  orientation;   /* CTRL_SCROLLBAR_VERT / HORIZ */
            uint32_t position;      /* current scroll position */
            uint32_t max_value;     /* maximum scroll value */
            uint32_t page_size;     /* visible page size (for thumb sizing) */
            uint8_t  dragging;      /* 1 if thumb is being dragged */
            int32_t  drag_offset;   /* mouse offset from thumb top during drag */
        } scrollbar;
    } data;
};

/* ---- Per-window control storage ---- */

struct ctrl_window {
    struct control controls[CTRL_MAX_PER_WINDOW];
    int            count;           /* number of active controls */
    int            focused_id;      /* ID of focused control (-1 = none) */
    uint32_t       focus_claim_rev; /* per-window monotonic claim counter (supersedes custom focus) */
    uint8_t        active;          /* 1 if this slot is in use */
    int            window_handle;   /* matching WM window handle */
    uint32_t       window_gen;      /* bound WM window generation */
};

/* ---- Lifecycle ---- */

/* Initialize the controls subsystem (call once at boot, after pmm_init).
 * The window pool is frame-backed (see TODO-33 s13); allocation failure
 * degrades rather than halts -- ctrl_ready() reports the outcome. */
void ctrl_init(void);

/* Returns 1 if the window pool allocated successfully and controls can be
 * created; 0 if ctrl_init() degraded (OOM) or has not run yet. Callers
 * that create UI at boot (e.g. gallery_open()) must check this before
 * treating control creation as authoritative -- ctrl_create_*() already
 * returns -1 per-call when degraded, but a caller that ignores every
 * individual return value needs one place to check readiness up front. */
int ctrl_ready(void);

#ifdef KERNEL_TESTS
/* Test-only: free the window pool and reset to uninitialized so a test can
 * drive ctrl_init()'s OOM path via pmm_alloc_fail_next(). */
void ctrl_test_reset_for_fault_injection(void);
/* Test-only: runs once, between measuring a textbox click and moving its caret. */
void ctrl_test_set_click_hook(void (*hook)(void));
#endif

/* Create controls -- returns control ID (>= 0) or -1 on failure */
int ctrl_create_button(int window_handle, uint32_t x, uint32_t y,
                       uint32_t w, uint32_t h, const char *text,
                       ctrl_click_fn on_click);

int ctrl_create_label(int window_handle, uint32_t x, uint32_t y,
                      uint32_t w, uint32_t h, const char *text,
                      uint32_t fg_color);

int ctrl_create_textbox(int window_handle, uint32_t x, uint32_t y,
                        uint32_t w, uint32_t h);

int ctrl_create_scrollbar(int window_handle, uint32_t x, uint32_t y,
                          uint32_t w, uint32_t h, uint8_t orientation,
                          uint32_t max_value, uint32_t page_size);

/* Destroy a single control */
void ctrl_destroy(int window_handle, int ctrl_id);

/* Destroy all controls for a window */
void ctrl_destroy_all(int window_handle);

/* ---- Drawing ---- */

/* Draw a single control into its window's framebuffer */
void ctrl_draw(int window_handle, int ctrl_id);

/* Draw all controls for a window */
void ctrl_draw_all(int window_handle);

/* ---- Event routing ---- */

/* Handle a mouse event in the window's client area.
 * (cx, cy) are in client-area coordinates.
 * Returns 1 if a control consumed the event, 0 otherwise. */
int ctrl_handle_mouse(int window_handle, int32_t cx, int32_t cy,
                      uint8_t buttons);

/* The mouse reports to this window from now on (-1: to no window's controls, as over a title
 * bar or the desktop). Ends the hover of the window it reported to before. */
void ctrl_pointer_enters_window(int window_handle);

/* Handle a keyboard event for the focused control in this window.
 * Returns 1 if a control consumed the key, 0 otherwise. */
int ctrl_handle_key(int window_handle, char key);

/* Handle a key captured for the target wm_snapshot_focused_target() reported. The target is
 * compared again under the lock the edit is made under, so a key never edits a control or a
 * caret position that took over after it was captured. Returns CTRL_KEY_STALE in that case:
 * the key belongs to nobody now and must not be delivered elsewhere. */
#define CTRL_KEY_STALE (-1)
int ctrl_handle_key_for(int window_handle, uint32_t window_gen, uint32_t focus_rev, char key);

/* Returns 1 if the window currently has a focused control, 0 otherwise. */
int ctrl_has_focused_control(int window_handle);

/* ---- Accessors ---- */

/* Get/set label text */
void ctrl_set_text(int window_handle, int ctrl_id, const char *text);
const char *ctrl_get_text(int window_handle, int ctrl_id);

/* Get/set scrollbar position */
void ctrl_set_scroll_pos(int window_handle, int ctrl_id, uint32_t pos);
uint32_t ctrl_get_scroll_pos(int window_handle, int ctrl_id);

/* Copy a control's text safely under s_ctrl_lock into caller buffer.
 * Returns length written, or -1 if control not found or invalid buffer. */
int ctrl_copy_text(int window_handle, int ctrl_id,
                   char *out_buf, uint32_t buf_size);

/* Set focus to a specific control */
void ctrl_set_focus(int window_handle, int ctrl_id);

/* Enable or disable a control (0 = disabled, 1 = enabled) */
void ctrl_set_enabled(int window_handle, int ctrl_id, int enabled);

/* ---- Accessibility & semantic metadata (provider-backed via ui_access) ---- */

/* Set explicit accessible name (e.g. for TextBox/ScrollBar whose value changes
 * independently of its identity). Returns 0 on success, -1 if not found. */
int ctrl_set_accessible_name(int window_handle, int ctrl_id, const char *name);

/* Set optional accessible description. Returns 0 on success, -1 if not found. */
int ctrl_set_description(int window_handle, int ctrl_id, const char *desc);

/* Set optional Win11 parity inventory record ID (must be static-lifetime ASCII
 * string, or NULL to clear). Returns 0 on success, -1 if not found. */
int ctrl_set_inventory_id(int window_handle, int ctrl_id, const char *inventory_id);

/* Return the monotonic generation of a control, or 0 if invalid/destroyed. */
uint32_t ctrl_get_generation(int window_handle, int ctrl_id);

/* Provider-backed accessible name and role helpers (upgrade of TODO-05 s8).
 * Name resolves explicit accessible_name first, else button/label text, else
 * role default; returns length written or -1 on error. Role returns ui_role_t
 * (0 / UI_ROLE_NONE if not found). */
int ctrl_get_accessible_name(int window_handle, int ctrl_id,
                             char *out_buf, uint32_t buf_size);
int ctrl_get_accessible_role(int window_handle, int ctrl_id);

/* Copy an active window's controls into `out` (returns 0 on success, -1 if
 * no active controls for (window_handle, window_gen)). Requires window_gen != 0. */
int ctrl_snapshot_window(int window_handle, uint32_t window_gen,
                         struct ctrl_window *out);

/* Shared focus-eligibility predicate used by ctrl_set_focus, ctrl_handle_mouse,
 * ctrl_has_focused_control, and ui_access_tree.c so input routing and UIA agree. */
int ctrl_is_focusable(const struct control *c);

/* Monotonic control-pool mutation revision incremented under s_ctrl_lock on
 * every create, destroy, focus, enable, text, scroll, or metadata change. */
uint32_t ctrl_get_revision(void);

/* Generation-bound per-window control mutation revision (validates single-window
 * UIA refreshes without unrelated third-window activity invalidating them). */
uint32_t ctrl_get_window_revision(int window_handle, uint32_t window_gen);

/* Read-only per-window focus claim revision (incremented on every explicit focus
 * assignment or focusable control click in that window, without disturbing WM's
 * queued-input focus revision when focused_id is unchanged). */
uint32_t ctrl_get_window_focus_claim_rev(int window_handle, uint32_t window_gen);

/* Shared canonical metadata/color resolvers used by both ctrl_get_accessible_name,
 * control renderers, and ui_access_tree.c so helpers, pixels, and UIA nodes agree. */
int  ctrl_resolve_accessible_name(const struct control *c, char *out_buf, uint32_t buf_size);
void ctrl_resolve_colors(const struct control *c, uint32_t *out_fg, uint32_t *out_bg);
