/* ============================================================================
 * ui_access.h -- UI Accessibility, Semantic Node Tree, and Provider API
 *
 * Canonical semantic tree turning windows, controls, text surfaces, menus,
 * lists, and trees into accessible UI objects with stable generation-bound
 * node IDs, roles, states, values, action descriptors, screen bounds, and
 * optional Win11 parity inventory IDs.
 *
 * Consumers:
 *   - WCAG 2.2 sweep (include/kernel/test/wcag.h, uint32_t node_id)
 *   - Win11 parity inventory layout check (inventory_id + bounds + order)
 *   - Screen readers, automation transport, and Win32k UIA/MSAA bridge
 * ============================================================================ */

#pragma once

#include "kernel/types.h"

/* ---- Limits ---- */

#define UI_ACCESS_MAX_NODES          1984u
/* Custom nodes have a limit of their own, so they can never crowd out a window, a control
 * or a text surface (ui_access_tree.c asserts the sum). */
#define UI_ACCESS_MAX_CUSTOM_NODES   895u
#define UI_ACCESS_MAX_TEXT_PROVIDERS 32u
#define UI_ACCESS_NAME_MAX           128u
#define UI_ACCESS_DESC_MAX           128u
#define UI_ACCESS_VALUE_MAX          256u
#define UI_ACCESS_INVENTORY_MAX      201u   /* the inventory schema allows 200 characters */

/* Whether an inventory ID fits whole: a cut one would name another record. NULL is none. */
static inline int ui_access_inventory_id_fits(const char *id)
{
    uint32_t n = 0u;

    while (id && id[n] != '\0') {
        if (++n >= UI_ACCESS_INVENTORY_MAX)
            return 0;
    }
    return 1;
}

/* ---- Stable node IDs (width matches wcag_finding_t.node_id) ---- */

typedef uint32_t ui_node_id_t;

#define UI_NODE_ID_NONE 0u
#define UI_NODE_ID_ROOT 1u

/* ---- Error codes ---- */

typedef enum {
    UI_ACCESS_OK               =  0,
    UI_ACCESS_ERR_INVALID      = -1, /* NULL pointer or invalid argument */
    UI_ACCESS_ERR_NOT_FOUND    = -2, /* unknown / never-issued node ID */
    UI_ACCESS_ERR_STALE_HANDLE = -3, /* retired ID or generation mismatch */
    UI_ACCESS_ERR_NO_SPACE     = -4, /* node or provider pool exhausted */
    UI_ACCESS_ERR_UNSUPPORTED  = -5, /* unsupported action or operation */
    UI_ACCESS_ERR_CYCLE        = -6, /* parent/child cycle rejected */
    UI_ACCESS_ERR_NOT_READY    = -7, /* ui_access_init() not ready (OOM) */
} ui_access_err_t;

/* ---- Semantic roles ---- */

typedef enum {
    UI_ROLE_NONE         = 0,
    UI_ROLE_DESKTOP      = 1,
    UI_ROLE_WINDOW       = 2,
    UI_ROLE_DIALOG       = 3,
    UI_ROLE_CHILD_WINDOW = 4,
    UI_ROLE_PANE         = 5,
    UI_ROLE_BUTTON       = 6,
    UI_ROLE_LABEL        = 7,
    UI_ROLE_TEXTBOX      = 8,
    UI_ROLE_SCROLLBAR    = 9,
    UI_ROLE_CHECKBOX     = 10,
    UI_ROLE_MENU         = 11,
    UI_ROLE_MENU_ITEM    = 12,
    UI_ROLE_LIST         = 13,
    UI_ROLE_LIST_ITEM    = 14,
    UI_ROLE_TREE         = 15,
    UI_ROLE_TREE_ITEM    = 16,
    UI_ROLE_TEXT_SURFACE = 17,
    UI_ROLE_COUNT        = 18,
} ui_role_t;

/* ---- Semantic state bitmask ---- */

typedef uint32_t ui_state_t;

#define UI_STATE_NONE       0u
#define UI_STATE_VISIBLE    (1u << 0)
#define UI_STATE_ENABLED    (1u << 1)
#define UI_STATE_FOCUSABLE  (1u << 2)
#define UI_STATE_FOCUSED    (1u << 3)
#define UI_STATE_HOVERED    (1u << 4)
#define UI_STATE_PRESSED    (1u << 5)
#define UI_STATE_CHECKED    (1u << 6)
#define UI_STATE_SELECTED   (1u << 7)
#define UI_STATE_EXPANDED   (1u << 8)
#define UI_STATE_COLLAPSED  (1u << 9)
#define UI_STATE_READONLY   (1u << 10)
#define UI_STATE_MINIMIZED  (1u << 11)
#define UI_STATE_MAXIMIZED  (1u << 12)
#define UI_STATE_OFFSCREEN  (1u << 13)
#define UI_STATE_MODAL       (1u << 14)
#define UI_STATE_MULTI_LINE  (1u << 15)
#define UI_STATE_ACTIVE      (1u << 16)
#define UI_STATE_UNAVAILABLE (1u << 17)

/* ---- Action descriptor bitmask ---- */

typedef uint32_t ui_action_t;

#define UI_ACTION_NONE      0u
#define UI_ACTION_PRESS     (1u << 0)
#define UI_ACTION_FOCUS     (1u << 1)
#define UI_ACTION_SET_VALUE (1u << 2)
#define UI_ACTION_TOGGLE    (1u << 3)
#define UI_ACTION_SELECT    (1u << 4)
#define UI_ACTION_EXPAND    (1u << 5)
#define UI_ACTION_COLLAPSE  (1u << 6)
#define UI_ACTION_SCROLL    (1u << 7)
#define UI_ACTION_CLOSE     (1u << 8)
#define UI_ACTION_MINIMIZE  (1u << 9)
#define UI_ACTION_MAXIMIZE  (1u << 10)
#define UI_ACTION_RESTORE   (1u << 11)

/* ---- Value descriptor ---- */

typedef enum {
    UI_VALUE_NONE  = 0,
    UI_VALUE_TEXT  = 1,
    UI_VALUE_INT   = 2,
    UI_VALUE_RANGE = 3,
    UI_VALUE_BOOL  = 4,
} ui_value_kind_t;

typedef struct {
    ui_value_kind_t kind;
    int64_t         int_val;
    int64_t         min_val;
    int64_t         max_val;
    int64_t         page_size;
    uint32_t        caret_pos;
    uint32_t        caret_row;
    uint32_t        caret_col;
    uint32_t        text_row_offset;
    char            text[UI_ACCESS_VALUE_MAX];
} ui_value_t;

/* ---- Owner identity (generation-bound stable ID key) ---- */

typedef enum {
    UI_OWNER_NONE         = 0,
    UI_OWNER_ROOT         = 1,
    UI_OWNER_WINDOW       = 2,
    UI_OWNER_CONTROL      = 3,
    UI_OWNER_TEXT_SURFACE = 4,
    UI_OWNER_CUSTOM       = 5,
} ui_owner_kind_t;

/* ---- Semantic node ---- */

typedef struct {
    ui_node_id_t    id;
    ui_node_id_t    parent_id;
    ui_node_id_t    first_child_id;
    ui_node_id_t    next_sibling_id;
    ui_node_id_t    prev_sibling_id;
    uint32_t        child_count;
    uint32_t        sibling_index;

    ui_role_t       role;
    ui_state_t      states;
    ui_action_t     actions;

    int32_t         x;
    int32_t         y;
    uint32_t        w;
    uint32_t        h;

    uint32_t        fg_color;
    uint32_t        bg_color;
    int32_t         tab_index;     /* >= 0 if tab-reachable, -1 otherwise */

    char            name[UI_ACCESS_NAME_MAX];
    char            description[UI_ACCESS_DESC_MAX];
    char            inventory_id[UI_ACCESS_INVENTORY_MAX]; /* owned copy; empty if none */
    ui_value_t      value;

    /* Owner identity and coherence metadata */
    ui_owner_kind_t owner_kind;
    int32_t         window_handle;
    uint32_t        window_gen;
    int32_t         item_id;
    uint32_t        item_gen;
    uint32_t        focus_rev;
    uint8_t         active;
} ui_node_t;

/* ---- Descriptor for upserting custom/subtree nodes (menus, lists, trees, child windows) ---- */

typedef struct {
    ui_node_id_t    parent_id;
    ui_owner_kind_t owner_kind;
    int32_t         window_handle;
    uint32_t        window_gen;
    int32_t         item_id;
    uint32_t        item_gen;
    ui_role_t       role;
    ui_state_t      states;
    ui_action_t     actions;
    int32_t         x;
    int32_t         y;
    uint32_t        w;
    uint32_t        h;
    uint32_t        fg_color;
    uint32_t        bg_color;
    int32_t         tab_index;
    const char     *name;
    const char     *description;
    const char     *inventory_id;
    const ui_value_t *value;
} ui_node_desc_t;

/* ---- Text-surface provider contract (e.g. Command Prompt terminal grid) ---- */

typedef struct {
    char        name[UI_ACCESS_NAME_MAX];
    char        description[UI_ACCESS_DESC_MAX];
    char        inventory_id[UI_ACCESS_INVENTORY_MAX];
    int32_t     x;
    int32_t     y;
    uint32_t    w;
    uint32_t    h;
    uint32_t    fg_color;
    uint32_t    bg_color;
    uint32_t    caret_row;
    uint32_t    caret_col;
    uint32_t    rows;
    uint32_t    cols;
    uint32_t    row_offset;
    uint8_t     readonly;
    char        text[UI_ACCESS_VALUE_MAX];
} ui_text_surface_snapshot_t;

/* Optional range-based text callback for full-viewport retrieval beyond
 * UI_ACCESS_VALUE_MAX without silent truncation. Invoked outside s_uia_lock.
 * Return 0 on complete copy, UI_ACCESS_ERR_NO_SPACE when out_cap is too small
 * (with *out_len set to the exact required byte length excluding NUL), or a
 * negative error code when the requested range is unavailable. */
typedef int (*ui_text_surface_range_fn)(int32_t window_handle,
                                        uint32_t window_gen,
                                        uint32_t start_row,
                                        uint32_t row_count,
                                        char *out_buf,
                                        uint32_t out_cap,
                                        uint32_t *out_len,
                                        uint32_t *out_caret_row,
                                        uint32_t *out_caret_col,
                                        uint32_t *out_total_rows,
                                        void *ctx);

/* Provider callback invoked WITHOUT holding the UIA tree lock so the provider
 * can acquire its own lock (e.g. term_grid_lock), copy a coherent snapshot,
 * and release its lock before UIA publishes the node. Return 0 on success. */
typedef int (*ui_text_surface_provider_fn)(int32_t window_handle,
                                           uint32_t window_gen,
                                           ui_text_surface_snapshot_t *out,
                                           void *ctx);

/* ---- Lifecycle ---- */

void ui_access_init(void);
int  ui_access_ready(void);

#ifdef KERNEL_TESTS
void ui_access_test_reset(void);
uint32_t ui_access_test_provider_waiter_count(int32_t window_handle);
/* One past the highest node slot in use: what a window refresh copies. */
uint32_t ui_access_test_slot_span(void);
/* Windows built by refreshes since start: an unchanged focused window adds none. */
uint32_t ui_access_test_window_builds(void);
/* Runs once, between an upsert's window snapshot and its publication. */
void ui_access_test_set_upsert_hook(void (*hook)(void));
#endif

/* ---- Tree rebuild & synchronization ---- */

/* Rebuild the canonical semantic tree from live WM windows, controls, and
 * registered text-surface providers. Preserves stable node IDs for surviving
 * (window_handle, window_gen, item_id, item_gen) identities, retires destroyed
 * nodes so stale IDs return UI_ACCESS_ERR_STALE_HANDLE, and reconciles focus
 * against the active visible WM window. Returns total active node count. */
uint32_t ui_access_rebuild_tree(void);

/* Coalesced frame-critical rebuild: identical semantics without synchronous
 * serial logging (used by wm_process_pending_closes inside presentation budget). */
uint32_t ui_access_rebuild_tree_quiet(void);

/* Lock-free, IRQ-safe dirty notification for semantic state mutations.
 * Pass window_handle >= 0 for a single-window mutation, or < 0 for a full
 * desktop/focus/lifecycle rebuild. Drained quietly by ui_access_flush_dirty_quiet(). */
void ui_access_mark_dirty(int32_t window_handle);

/* Mark a lifecycle window retirement dirty (distinguished from recursive
 * provider rebuild requests so partial rebuilds drain genuine retirements
 * without breaking provider isolation). */
void ui_access_mark_retirement_dirty(void);

/* Drain any pending dirty semantic mutations quietly (zero work when clean;
 * zero synchronous serial logging). Re-arms pending flags if busy/incoherent. */
void ui_access_flush_dirty_quiet(void);

/* The same drain for a compositor loop turn that repaints nothing, at most once a frame.
 * Called by the compositor thread only. */
void ui_access_flush_dirty_idle(uint64_t now_ns);

/* Rebuild/refresh a single window subtree (or full tree if window_handle < 0). */
uint32_t ui_access_rebuild_window(int32_t window_handle);

/* ---- Node lookup & traversal ---- */

int          ui_access_get_node(ui_node_id_t id, ui_node_t *out);
ui_node_id_t ui_access_get_root_id(void);
ui_node_id_t ui_access_find_window_node(int32_t window_handle, uint32_t window_gen);
ui_node_id_t ui_access_find_control_node(int32_t window_handle, uint32_t window_gen,
                                         int32_t ctrl_id, uint32_t ctrl_gen);
ui_node_id_t ui_access_find_text_surface_node(int32_t window_handle, uint32_t window_gen);
ui_node_id_t ui_access_get_focused_node_id(void);
uint32_t     ui_access_get_node_count(void);
uint32_t     ui_access_get_tree_revision(void);
int          ui_access_get_children_ids(ui_node_id_t parent_id,
                                        ui_node_id_t *out_ids,
                                        uint32_t max_ids,
                                        uint32_t *out_count);

/* ---- Custom / subtree node management ---- */

int ui_access_upsert_node(const ui_node_desc_t *desc, ui_node_id_t *out_id);
int ui_access_remove_subtree(ui_node_id_t node_id);

/* ---- Text-surface provider registration ---- */

/* fn, range_fn (NULL when the surface has no range reads) and ctx register and are replaced
 * together, so a callback never runs with another registration's context. Re-registering from
 * inside the provider's own callback fails with UI_ACCESS_ERR_STALE_HANDLE once its removal
 * has been requested. */
int  ui_access_register_text_provider(int32_t window_handle, uint32_t window_gen,
                                      ui_text_surface_provider_fn fn,
                                      ui_text_surface_range_fn range_fn, void *ctx);
/* Read text rows [start_row, start_row + row_count) from a live text-surface node.
 * Returns UI_ACCESS_OK on complete copy, UI_ACCESS_ERR_NO_SPACE if out_cap is too
 * small (setting *out_len to the exact required byte length excluding NUL), or
 * UI_ACCESS_ERR_NOT_FOUND / UI_ACCESS_ERR_STALE_HANDLE if retired or out of range. */
int  ui_access_read_text_range(ui_node_id_t node_id,
                               uint32_t start_row, uint32_t row_count,
                               char *out_buf, uint32_t out_cap,
                               uint32_t *out_len,
                               uint32_t *out_caret_row,
                               uint32_t *out_caret_col,
                               uint32_t *out_total_rows);
/* Passive-level synchronous teardown: rejects IRQL >= DISPATCH_LEVEL and cross-provider
 * callback contexts before modifying registration (UI_ACCESS_ERR_INVALID). Returns
 * UI_ACCESS_OK once all matching cross-CPU in-flight callbacks have drained (or after
 * scheduling deferred self-retirement if called from within the provider's own callback). */
int  ui_access_unregister_text_provider(int32_t window_handle, uint32_t window_gen);

/* Non-blocking asynchronous retirement: safe from any IRQL and from inside any provider
 * callback. Immediately frees idle matching slots (and marks dirty) or marks in-flight
 * slots for deferred retirement when their active callbacks finish. For callers whose
 * provider context outlives registration (e.g., static/global window teardown). */
int  ui_access_retire_text_provider_async(int32_t window_handle, uint32_t window_gen);

/* ---- Role helper ---- */

const char *ui_role_name(ui_role_t role);
