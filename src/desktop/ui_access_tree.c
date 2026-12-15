/* ============================================================================
 * ui_access_tree.c -- Canonical UI Accessibility Semantic Node Tree
 *
 * Maintains an SMP-safe, generation-bound semantic tree of desktop windows,
 * common controls, registered text surfaces (e.g. Command Prompt), and custom
 * subtrees (menus, list rows, tree items, child windows).
 *
 * Lock discipline:
 *   - Rebuilds are serialized via an atomic busy flag (s_uia_rebuild_busy)
 *     rather than holding a spinlock across external callbacks, so reentrant
 *     rebuilds fail safely without deadlocking and IRQs stay enabled during
 *     WM/control/provider snapshots.
 *   - Registered text-surface providers carry an in_flight refcount, retiring
 *     flag, monotonic reg_gen, and deferred self-retirement/replacement state
 *     so callback-context unregister/replace completes without deadlocking,
 *     while cross-CPU teardown drains in-flight callbacks before returning.
 *   - Staged construction uses an O(1) ID->slot hash table and per-parent
 *     tail slot index so wide flat subtrees rebuild in O(N) time.
 *   - Pool exhaustion aborts cleanly without replacing the last coherent tree.
 *   - All klog() calls run outside spinlocks.
 * ============================================================================ */

#include "ui_access.h"
#include "desktop/controls.h"
#include "desktop/wm.h"
#include "kernel/atomic.h"
#include "kernel/klog.h"
#include "kernel/mm/pmm.h"
#include "kernel/sched/event.h"
#include "kernel/sched/irql.h"
#include "kernel/sched/spinlock.h"
#include "kernel/sched/task.h"
#include "kernel/smp.h"
#include "libc/string.h"

/* ---- Internal state layout (frame-backed via pmm_alloc_pages_hhdm) ---- */

#define UIA_INIT_UNINIT       0
#define UIA_INIT_INITIALIZING 1
#define UIA_INIT_READY        2

#define UIA_ID_MAP_CAP        4096u /* >= 2 * UI_ACCESS_MAX_NODES: simultaneous full replacement fits */
#define UIA_ID_HASH_CAP       8192u /* power of two = 2 * UIA_ID_MAP_CAP for O(1) identity lookup */
#define UIA_ID_HASH_MASK      (UIA_ID_HASH_CAP - 1u)
#define UIA_STAGE_HASH_CAP    4096u /* power of two, at least twice UI_ACCESS_MAX_NODES */
#define UIA_STAGE_HASH_MASK   (UIA_STAGE_HASH_CAP - 1u)

typedef struct {
    uint8_t         in_use;
    ui_owner_kind_t owner_kind;
    int32_t         window_handle;
    uint32_t        window_gen;
    int32_t         item_id;
    uint32_t        item_gen;
    ui_node_id_t    node_id;
} uia_id_entry_t;

typedef struct uia_drain_group {
    event_t                  ev;
    atomic_t                 remaining;
    uint8_t                  use_ev;
} uia_drain_group_t;

typedef struct uia_drain_waiter {
    uia_drain_group_t       *group;
    struct uia_drain_waiter *next;
} uia_drain_waiter_t;

typedef struct uia_active_cb {
    int32_t               slot;
    uint32_t              cpu;
    struct thread        *thread;
    struct uia_active_cb *prev;
    struct uia_active_cb *next;
} uia_active_cb_t;

typedef struct {
    uint8_t                     active;
    uint8_t                     retiring;
    uint8_t                     deferred_remove;
    uint8_t                     pending_replace;
    uint32_t                    in_flight;
    uint32_t                    reg_gen;
    int32_t                     window_handle;
    uint32_t                    window_gen;
    ui_text_surface_provider_fn fn;
    ui_text_surface_range_fn    range_fn;
    void                       *ctx;
    ui_text_surface_provider_fn pending_fn;
    ui_text_surface_range_fn    pending_range_fn;
    void                       *pending_ctx;
    uint32_t                    pending_reg_gen;
    uia_drain_waiter_t         *waiters;
} uia_text_provider_t;

typedef struct {
    int32_t                    handle;
    uint32_t                   gen;
    int32_t                    x;
    int32_t                    y;
    uint32_t                   w;
    uint32_t                   h;
    uint32_t                   flags;
    char                       title[WM_TITLE_MAX];
    char                       accessible_desc[WM_ACCESSIBLE_DESC_MAX];
    char                       inventory_id[WM_INVENTORY_ID_MAX];
    uint8_t                    has_controls;
    struct ctrl_window         controls;
    uint32_t                   ctrl_focus_claim_rev;
    uint32_t                   ctrl_rev;
    uint8_t                    has_text_surface;
    uint8_t                    text_provider_failed;
    uint32_t                   text_reg_gen;
    ui_text_surface_snapshot_t text_snap;
} uia_win_stage_t;

/* What a node carries beside its published form. Custom nodes use the owner, publish and
 * declared fields; window nodes keep the claim and content revisions they were built from;
 * control nodes keep whether they hold their window's keyboard focus. */
typedef struct {
    int32_t  owner_x;
    int32_t  owner_y;
    uint32_t owner_w;
    uint32_t owner_h;
    uint32_t ctrl_focus_claim_rev;
    uint32_t publish_seq;
    uint8_t  has_owner_geom;
    uint8_t  declared_visible;
    uint8_t  declared_unavailable;
    uint8_t  keyboard_focus;
    uint32_t win_ctrl_rev;
    uint32_t win_flags;
} uia_custom_meta_t;

/* One complete tree: the node pool with its O(1) indexes. The state holds two, the live one
 * readers see and the stage one a rebuild fills; publishing swaps the pointers. Slots are
 * handed out lowest first, so every slot in use is below slot_hi and a refresh costs what
 * the tree holds, never the pool's capacity (both run with interrupts disabled). */
typedef struct {
    ui_node_t           nodes[UI_ACCESS_MAX_NODES];
    uia_custom_meta_t   meta[UI_ACCESS_MAX_NODES];
    int16_t             last_child[UI_ACCESS_MAX_NODES];
    ui_node_id_t        hash_id[UIA_STAGE_HASH_CAP];
    int16_t             hash_slot[UIA_STAGE_HASH_CAP];
    int16_t             win_slot[WM_MAX_WINDOWS];
    uint32_t            free_hint;    /* no free slot below this index */
    uint32_t            slot_hi;      /* one past the highest slot in use */
    uint32_t            node_count;
    uint32_t            custom_count; /* nodes owned by UI_OWNER_CUSTOM */
} uia_tree_t;

/* Every window, its controls and its text surface, plus the desktop root, always fit beside
 * a full set of custom nodes, so a rebuild can always publish what the WM shows. */
_Static_assert(1u + (uint32_t)WM_MAX_WINDOWS * (2u + (uint32_t)CTRL_MAX_PER_WINDOW) +
                   UI_ACCESS_MAX_CUSTOM_NODES <= UI_ACCESS_MAX_NODES,
               "custom nodes must leave room for every window, control and text surface");
_Static_assert(UIA_STAGE_HASH_CAP > UI_ACCESS_MAX_NODES, "id hash must exceed the node pool");
_Static_assert(UIA_ID_MAP_CAP >= 2u * UI_ACCESS_MAX_NODES,
               "id map must hold a full replacement of the tree");

typedef struct {
    uia_tree_t          trees[2];
    uia_tree_t         *live;
    uia_tree_t         *stage;
    uia_id_entry_t      id_map[UIA_ID_MAP_CAP];
    int16_t             id_hash_slot[UIA_ID_HASH_CAP];
    uint8_t             id_map_pinned[UIA_ID_MAP_CAP];
    uint32_t            id_map_free_cursor;
    uint32_t            id_map_scan_cursor;
    uia_text_provider_t text_providers[UI_ACCESS_MAX_TEXT_PROVIDERS];
    uia_win_stage_t     stage_wins[WM_MAX_WINDOWS];
    ui_node_t           custom_saved[UI_ACCESS_MAX_CUSTOM_NODES];
    uia_custom_meta_t   custom_saved_meta[UI_ACCESS_MAX_CUSTOM_NODES];
    ui_node_t           dest_custom_saved[UI_ACCESS_MAX_CUSTOM_NODES];
    uia_custom_meta_t   dest_custom_saved_meta[UI_ACCESS_MAX_CUSTOM_NODES];
    ui_node_t           dest_saved_text_surf;
    ui_node_id_t        trav_stack[UI_ACCESS_MAX_NODES];
    ui_node_id_t        child_buf[UI_ACCESS_MAX_NODES];
    uint32_t            tree_rev;
    uint32_t            custom_publish_seq;
    uint32_t            publish_epoch;      /* refreshes published so far */
    uint32_t            next_node_id;
    uint32_t            next_prov_gen;
    uia_active_cb_t    *active_cbs;
    ui_node_id_t        focused_node_id;
    /* The custom node each window's app last declared focused; the last entry is the desktop's.
     * It outlives a spell of being hidden or unavailable, and a later control focus claim in
     * the same window supersedes it. */
    ui_node_id_t        declared_focus[WM_MAX_WINDOWS + 1];
    uint32_t            window_builds;
    uint64_t            idle_flush_ns;
    int32_t             active_foc_wh;
    uint32_t            active_foc_gen;
    uint32_t            active_foc_rev;
} uia_state_t;

static atomic_t     s_uia_init_state = ATOMIC_INIT(UIA_INIT_UNINIT);
static atomic_t     s_uia_rebuild_busy = ATOMIC_INIT(0);
#define UIA_DIRTY_FULL_BIT   (1ULL << 32)
#define UIA_DIRTY_RETIRE_BIT (1ULL << 33)
static volatile uint64_t s_uia_dirty_bits = 0ULL;
static uia_state_t *s_uia = (uia_state_t *)0;
static uintptr_t    s_uia_phys = 0;
static uint64_t     s_uia_pages = 0;
static spinlock_t   s_uia_lock = SPINLOCK_INIT;

void ui_access_mark_dirty(int32_t window_handle)
{
    uint64_t bit = (window_handle < 0 || window_handle >= WM_MAX_WINDOWS)
                       ? UIA_DIRTY_FULL_BIT
                       : (1ULL << (uint32_t)window_handle);
    (void)__atomic_or_fetch(&s_uia_dirty_bits, bit, __ATOMIC_RELEASE);
}

void ui_access_mark_retirement_dirty(void)
{
    (void)__atomic_or_fetch(&s_uia_dirty_bits,
                            UIA_DIRTY_FULL_BIT | UIA_DIRTY_RETIRE_BIT,
                            __ATOMIC_RELEASE);
}

/* Report an ID no live node has: retired (stale) or never handed out (unknown). */
static int uia_report_missing(const char *op, ui_node_id_t id, ui_node_id_t next_id)
{
    int stale = (id < next_id);

    klog(LOG_WARN, "UIA", "%s: %s node id=%u", op, stale ? "stale" : "unknown", (uint64_t)id);
    return stale ? UI_ACCESS_ERR_STALE_HANDLE : UI_ACCESS_ERR_NOT_FOUND;
}

/* ---- String helpers ---- */

static void uia_str_copy(char *dst, const char *src, uint32_t max_len)
{
    uint32_t i = 0;

    if (!dst || max_len == 0u)
        return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    while (i + 1u < max_len && src[i] != '\0') {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static void uia_format_window_fallback_name(int32_t handle, char *out, uint32_t max_len)
{
    static const char prefix[] = "Window ";
    char digits[16];
    uint32_t p = 0;
    uint32_t d = 0;
    uint32_t val = (handle >= 0) ? (uint32_t)handle : 0u;

    if (!out || max_len == 0u)
        return;
    while (prefix[p] != '\0' && p + 1u < max_len) {
        out[p] = prefix[p];
        p++;
    }
    if (val == 0u) {
        digits[d++] = '0';
    } else {
        while (val > 0u && d < sizeof(digits)) {
            digits[d++] = (char)('0' + (val % 10u));
            val /= 10u;
        }
    }
    while (d > 0u && p + 1u < max_len) {
        out[p++] = digits[--d];
    }
    out[p] = '\0';
}

static void uia_id_hash_clear_locked(void)
{
    uint32_t i;

    for (i = 0; i < UIA_ID_HASH_CAP; i++)
        s_uia->id_hash_slot[i] = -1;
    s_uia->id_map_free_cursor = 0u;
    s_uia->id_map_scan_cursor = 0u;
}

static uint32_t uia_id_key_hash(ui_owner_kind_t kind, int32_t wh, uint32_t wgen,
                                int32_t item_id, uint32_t item_gen)
{
    uint32_t h = ((uint32_t)kind * 2654435761u) ^
                 ((uint32_t)wh * 2246822519u) ^
                 (wgen * 3266489917u) ^
                 ((uint32_t)item_id * 668265263u) ^
                 (item_gen * 374761393u);
    h ^= h >> 16;
    h *= 0x7FEB352Du;
    h ^= h >> 15;
    return h & UIA_ID_HASH_MASK;
}

static int uia_id_hash_find_locked(ui_owner_kind_t kind, int32_t wh, uint32_t wgen,
                                   int32_t item_id, uint32_t item_gen)
{
    uint32_t idx = uia_id_key_hash(kind, wh, wgen, item_id, item_gen);
    uint32_t step;

    for (step = 0; step < UIA_ID_HASH_CAP; step++) {
        uint32_t pos = (idx + step) & UIA_ID_HASH_MASK;
        int16_t slot = s_uia->id_hash_slot[pos];
        const uia_id_entry_t *e;
        if (slot < 0)
            return -1;
        e = &s_uia->id_map[slot];
        if (e->in_use &&
            e->owner_kind == kind &&
            e->window_handle == wh &&
            e->window_gen == wgen &&
            e->item_id == item_id &&
            e->item_gen == item_gen) {
            return (int)slot;
        }
    }
    return -1;
}

static void uia_id_hash_insert_locked(int map_slot)
{
    const uia_id_entry_t *e = &s_uia->id_map[map_slot];
    uint32_t idx = uia_id_key_hash(e->owner_kind, e->window_handle, e->window_gen,
                                   e->item_id, e->item_gen);
    uint32_t step;

    for (step = 0; step < UIA_ID_HASH_CAP; step++) {
        uint32_t pos = (idx + step) & UIA_ID_HASH_MASK;
        if (s_uia->id_hash_slot[pos] < 0 || s_uia->id_hash_slot[pos] == (int16_t)map_slot) {
            s_uia->id_hash_slot[pos] = (int16_t)map_slot;
            return;
        }
    }
}

/* Shift-delete open-addressing removal so zero tombstones ever accumulate. */
static void uia_id_hash_remove_locked(int map_slot)
{
    const uia_id_entry_t *e = &s_uia->id_map[map_slot];
    uint32_t idx = uia_id_key_hash(e->owner_kind, e->window_handle, e->window_gen,
                                   e->item_id, e->item_gen);
    uint32_t step;
    uint32_t hole = UIA_ID_HASH_CAP;

    for (step = 0; step < UIA_ID_HASH_CAP; step++) {
        uint32_t pos = (idx + step) & UIA_ID_HASH_MASK;
        int16_t s = s_uia->id_hash_slot[pos];
        if (s < 0)
            return;
        if (s == (int16_t)map_slot) {
            hole = pos;
            break;
        }
    }
    if (hole >= UIA_ID_HASH_CAP)
        return;

    for (;;) {
        uint32_t scan = (hole + 1u) & UIA_ID_HASH_MASK;
        uint32_t moved = 0u;
        while (s_uia->id_hash_slot[scan] >= 0) {
            int16_t ss = s_uia->id_hash_slot[scan];
            const uia_id_entry_t *se = &s_uia->id_map[ss];
            uint32_t shome = uia_id_key_hash(se->owner_kind, se->window_handle, se->window_gen,
                                             se->item_id, se->item_gen);
            if (((hole - shome) & UIA_ID_HASH_MASK) < ((scan - shome) & UIA_ID_HASH_MASK)) {
                s_uia->id_hash_slot[hole] = ss;
                hole = scan;
                moved = 1u;
                break;
            }
            scan = (scan + 1u) & UIA_ID_HASH_MASK;
        }
        if (!moved) {
            s_uia->id_hash_slot[hole] = -1;
            return;
        }
    }
}

/* ---- Live & Stage O(1) ID->slot hash + tail helpers (caller holds s_uia_lock) ---- */

static uint32_t uia_hash_id(ui_node_id_t id)
{
    uint32_t x = id;
    x ^= x >> 16;
    x *= 0x7FEB352Du;
    x ^= x >> 15;
    return x & UIA_STAGE_HASH_MASK;
}

static void uia_hash_insert_into(ui_node_id_t *h_id, int16_t *h_slot, ui_node_id_t id, int slot)
{
    uint32_t idx;
    uint32_t step;

    if (id == UI_NODE_ID_NONE || slot < 0)
        return;
    idx = uia_hash_id(id);
    for (step = 0; step < UIA_STAGE_HASH_CAP; step++) {
        uint32_t pos = (idx + step) & UIA_STAGE_HASH_MASK;
        if (h_slot[pos] < 0 || h_id[pos] == id) {
            h_id[pos] = id;
            h_slot[pos] = (int16_t)slot;
            return;
        }
    }
}

static void uia_hash_remove_from(ui_node_id_t *h_id, int16_t *h_slot, ui_node_id_t id)
{
    uint32_t idx;
    uint32_t step;
    uint32_t hole = UIA_STAGE_HASH_CAP;

    if (id == UI_NODE_ID_NONE)
        return;
    idx = uia_hash_id(id);
    for (step = 0; step < UIA_STAGE_HASH_CAP; step++) {
        uint32_t pos = (idx + step) & UIA_STAGE_HASH_MASK;
        if (h_slot[pos] < 0)
            return;
        if (h_id[pos] == id) {
            hole = pos;
            break;
        }
    }
    if (hole >= UIA_STAGE_HASH_CAP)
        return;

    for (;;) {
        uint32_t scan = (hole + 1u) & UIA_STAGE_HASH_MASK;
        uint32_t moved = 0u;
        while (h_slot[scan] >= 0) {
            uint32_t shome = uia_hash_id(h_id[scan]);
            if (((hole - shome) & UIA_STAGE_HASH_MASK) < ((scan - shome) & UIA_STAGE_HASH_MASK)) {
                h_id[hole] = h_id[scan];
                h_slot[hole] = h_slot[scan];
                hole = scan;
                moved = 1u;
                break;
            }
            scan = (scan + 1u) & UIA_STAGE_HASH_MASK;
        }
        if (!moved) {
            h_id[hole] = UI_NODE_ID_NONE;
            h_slot[hole] = -1;
            return;
        }
    }
}

static int uia_hash_find_in(const ui_node_t *pool, const ui_node_id_t *h_id,
                            const int16_t *h_slot, ui_node_id_t id)
{
    uint32_t idx;
    uint32_t step;

    if (id == UI_NODE_ID_NONE)
        return -1;
    idx = uia_hash_id(id);
    for (step = 0; step < UIA_STAGE_HASH_CAP; step++) {
        uint32_t pos = (idx + step) & UIA_STAGE_HASH_MASK;
        int16_t s = h_slot[pos];
        if (s < 0)
            return -1;
        if (h_id[pos] == id) {
            if (pool[s].active && pool[s].id == id)
                return (int)s;
            return -1;
        }
    }
    return -1;
}

static void uia_stage_index_insert_locked(ui_node_id_t id, int slot)
{
    uia_hash_insert_into(s_uia->stage->hash_id, s_uia->stage->hash_slot, id, slot);
    if (slot >= 0 && s_uia->stage->nodes[slot].owner_kind == UI_OWNER_WINDOW) {
        int32_t wh = s_uia->stage->nodes[slot].window_handle;
        if (wh >= 0 && wh < WM_MAX_WINDOWS)
            s_uia->stage->win_slot[wh] = (int16_t)slot;
    }
}

static int uia_stage_find_slot_locked(ui_node_id_t id)
{
    return uia_hash_find_in(s_uia->stage->nodes, s_uia->stage->hash_id,
                            s_uia->stage->hash_slot, id);
}

static int uia_live_find_slot_locked(ui_node_id_t id)
{
    return uia_hash_find_in(s_uia->live->nodes, s_uia->live->hash_id,
                            s_uia->live->hash_slot, id);
}

static int uia_live_hash_contains_locked(ui_node_id_t id)
{
    return (uia_live_find_slot_locked(id) >= 0) ? 1 : 0;
}

/* O(1) child attachment in the stage tree using its last_child[]. */
static void uia_stage_attach_child_locked(int parent_slot, int child_slot)
{
    ui_node_t *parent = &s_uia->stage->nodes[parent_slot];
    ui_node_t *child = &s_uia->stage->nodes[child_slot];
    int16_t tail_slot = s_uia->stage->last_child[parent_slot];

    child->parent_id = parent->id;
    child->next_sibling_id = UI_NODE_ID_NONE;
    child->prev_sibling_id = UI_NODE_ID_NONE;

    if (parent->first_child_id == UI_NODE_ID_NONE || tail_slot < 0) {
        parent->first_child_id = child->id;
        child->sibling_index = 0u;
    } else {
        s_uia->stage->nodes[tail_slot].next_sibling_id = child->id;
        child->prev_sibling_id = s_uia->stage->nodes[tail_slot].id;
        child->sibling_index = s_uia->stage->nodes[tail_slot].sibling_index + 1u;
    }
    s_uia->stage->last_child[parent_slot] = (int16_t)child_slot;
    parent->child_count++;
    uia_stage_index_insert_locked(child->id, child_slot);
}

/* Attach a window under the desktop in handle order, ahead of the desktop's custom nodes, so
 * refreshing one window leaves the order a full rebuild gives. */
static void uia_stage_attach_window_locked(int wslot)
{
    uia_tree_t *t = s_uia->stage;
    ui_node_t *pool = t->nodes;
    ui_node_t *win = &pool[wslot];
    int16_t tail = t->last_child[0];
    int at = -1;
    uint32_t idx;
    ui_node_id_t cur;

    if (tail >= 0 && (pool[tail].owner_kind != UI_OWNER_WINDOW ||
                      pool[tail].window_handle > win->window_handle)) {
        for (cur = pool[0].first_child_id; cur != UI_NODE_ID_NONE; cur = pool[at].next_sibling_id) {
            at = uia_stage_find_slot_locked(cur);
            if (at < 0 || pool[at].owner_kind != UI_OWNER_WINDOW ||
                pool[at].window_handle > win->window_handle)
                break;
        }
    }
    if (at < 0) {
        uia_stage_attach_child_locked(0, wslot);
        return;
    }

    win->parent_id = pool[0].id;
    win->next_sibling_id = pool[at].id;
    win->prev_sibling_id = pool[at].prev_sibling_id;
    if (win->prev_sibling_id == UI_NODE_ID_NONE) {
        pool[0].first_child_id = win->id;
    } else {
        int prev = uia_stage_find_slot_locked(win->prev_sibling_id);
        if (prev >= 0)
            pool[prev].next_sibling_id = win->id;
    }
    pool[at].prev_sibling_id = win->id;
    pool[0].child_count++;
    uia_stage_index_insert_locked(win->id, wslot);
    idx = pool[at].sibling_index;
    win->sibling_index = idx;
    while (at >= 0) {
        pool[at].sibling_index = ++idx;
        cur = pool[at].next_sibling_id;
        at = (cur != UI_NODE_ID_NONE) ? uia_stage_find_slot_locked(cur) : -1;
    }
}

/* ---- Pool-parameterized O(1) tree helpers (caller holds s_uia_lock) ---- */

/* The tree a pool belongs to: every pool passed around here is the live or the stage one. */
static uia_tree_t *uia_tree_of(const ui_node_t *pool)
{
    return (pool == s_uia->stage->nodes) ? s_uia->stage : s_uia->live;
}

static int uia_find_slot_in(const ui_node_t *pool, ui_node_id_t id)
{
    const uia_tree_t *t = uia_tree_of(pool);

    return uia_hash_find_in(t->nodes, t->hash_id, t->hash_slot, id);
}

/* Lowest free slot first, which keeps the slots in use packed below slot_hi. */
static int uia_alloc_slot_in(const ui_node_t *pool)
{
    uia_tree_t *t = uia_tree_of(pool);
    uint32_t idx;

    for (idx = t->free_hint; idx < UI_ACCESS_MAX_NODES; idx++) {
        if (!pool[idx].active) {
            t->free_hint = idx + 1u;
            if (idx + 1u > t->slot_hi)
                t->slot_hi = idx + 1u;
            return (int)idx;
        }
    }
    t->free_hint = UI_ACCESS_MAX_NODES;
    return -1;
}

/* Return a slot whose node was just deactivated. */
static void uia_free_slot_in(uia_tree_t *t, int slot)
{
    if ((uint32_t)slot < t->free_hint)
        t->free_hint = (uint32_t)slot;
    while (t->slot_hi > 0u && !t->nodes[t->slot_hi - 1u].active)
        t->slot_hi--;
}

static int uia_find_slot_locked(ui_node_id_t id)
{
    return uia_find_slot_in(s_uia->live->nodes, id);
}

static int uia_alloc_slot_locked(void)
{
    return uia_alloc_slot_in(s_uia->live->nodes);
}

static ui_node_id_t uia_alloc_id_locked(void)
{
    ui_node_id_t id = s_uia->next_node_id++;
    if (id == UI_NODE_ID_NONE || id == UI_NODE_ID_ROOT) {
        s_uia->next_node_id = UI_NODE_ID_ROOT + 1u;
        id = s_uia->next_node_id++;
    }
    return id;
}

static uint32_t uia_alloc_prov_gen_locked(void)
{
    uint32_t g = ++s_uia->next_prov_gen;
    if (g == 0u)
        g = ++s_uia->next_prov_gen;
    return g;
}

static void uia_pin_identity_locked(ui_owner_kind_t kind,
                                    int32_t window_handle,
                                    uint32_t window_gen,
                                    int32_t item_id,
                                    uint32_t item_gen)
{
    int slot;

    if (kind == UI_OWNER_ROOT)
        return;
    slot = uia_id_hash_find_locked(kind, window_handle, window_gen, item_id, item_gen);
    if (slot >= 0)
        s_uia->id_map_pinned[slot] = 1u;
}

/* Resolve or allocate a stable ID in O(1) via id_hash_slot. Preserves id_map_scan_cursor
 * across rebuilds and uses the live tree hash for O(1) reclamation membership checks on both
 * rebuild and non-rebuild paths. */
static ui_node_id_t uia_resolve_stable_id_locked(ui_owner_kind_t kind,
                                                 int32_t window_handle,
                                                 uint32_t window_gen,
                                                 int32_t item_id,
                                                 uint32_t item_gen,
                                                 int use_pins,
                                                 const ui_node_t *extra_pool)
{
    int existing;
    int free_slot = -1;
    uint32_t step;

    if (kind == UI_OWNER_ROOT)
        return UI_NODE_ID_ROOT;

    existing = uia_id_hash_find_locked(kind, window_handle, window_gen, item_id, item_gen);
    if (existing >= 0) {
        if (use_pins)
            s_uia->id_map_pinned[existing] = 1u;
        return s_uia->id_map[existing].node_id;
    }

    if (s_uia->id_map_free_cursor < UIA_ID_MAP_CAP) {
        uint32_t idx = s_uia->id_map_free_cursor;
        if (!s_uia->id_map[idx].in_use) {
            free_slot = (int)idx;
            s_uia->id_map_free_cursor = idx + 1u;
        }
    }

    if (free_slot < 0) {
        uint32_t start = s_uia->id_map_scan_cursor % UIA_ID_MAP_CAP;
        for (step = 0; step < UIA_ID_MAP_CAP; step++) {
            uint32_t idx = (start + step) % UIA_ID_MAP_CAP;
            uia_id_entry_t *cand = &s_uia->id_map[idx];
            if (!cand->in_use) {
                free_slot = (int)idx;
                s_uia->id_map_scan_cursor = (idx + 1u) % UIA_ID_MAP_CAP;
                break;
            }
            if (use_pins && s_uia->id_map_pinned[idx])
                continue;
            if (uia_live_hash_contains_locked(cand->node_id))
                continue;
            if (extra_pool && uia_stage_find_slot_locked(cand->node_id) >= 0)
                continue;
            uia_id_hash_remove_locked((int)idx);
            cand->in_use = 0;
            free_slot = (int)idx;
            s_uia->id_map_scan_cursor = (idx + 1u) % UIA_ID_MAP_CAP;
            break;
        }
    }

    if (free_slot < 0)
        return UI_NODE_ID_NONE;

    {
        ui_node_id_t new_id = uia_alloc_id_locked();
        uia_id_entry_t *e = &s_uia->id_map[free_slot];
        e->in_use = 1;
        e->owner_kind = kind;
        e->window_handle = window_handle;
        e->window_gen = window_gen;
        e->item_id = item_id;
        e->item_gen = item_gen;
        e->node_id = new_id;
        uia_id_hash_insert_locked(free_slot);
        if (use_pins)
            s_uia->id_map_pinned[free_slot] = 1u;
        return new_id;
    }
}

static int uia_would_cycle_in(const ui_node_t *pool, ui_node_id_t node_id,
                              ui_node_id_t new_parent_id)
{
    ui_node_id_t cur = new_parent_id;
    uint32_t guard = 0;

    if (node_id == UI_NODE_ID_NONE)
        return 0;
    while (cur != UI_NODE_ID_NONE && guard < UI_ACCESS_MAX_NODES) {
        int slot;
        if (cur == node_id)
            return 1;
        slot = uia_find_slot_in(pool, cur);
        if (slot < 0)
            break;
        cur = pool[slot].parent_id;
        guard++;
    }
    return 0;
}

static void uia_detach_from_parent_in(ui_node_t *pool, int child_slot)
{
    ui_node_t *child = &pool[child_slot];
    int16_t *last_arr = uia_tree_of(pool)->last_child;
    int parent_slot;
    ui_node_t *parent;
    ui_node_id_t cur;
    uint32_t idx;

    if (child->parent_id == UI_NODE_ID_NONE)
        return;

    parent_slot = uia_find_slot_in(pool, child->parent_id);
    if (parent_slot >= 0) {
        int prev_slot = -1;
        parent = &pool[parent_slot];
        if (child->prev_sibling_id != UI_NODE_ID_NONE) {
            prev_slot = uia_find_slot_in(pool, child->prev_sibling_id);
            if (prev_slot >= 0)
                pool[prev_slot].next_sibling_id = child->next_sibling_id;
        } else if (parent->first_child_id == child->id) {
            parent->first_child_id = child->next_sibling_id;
        }
        if (child->next_sibling_id != UI_NODE_ID_NONE) {
            int ns = uia_find_slot_in(pool, child->next_sibling_id);
            if (ns >= 0)
                pool[ns].prev_sibling_id = child->prev_sibling_id;
        } else if (last_arr[parent_slot] == (int16_t)child_slot) {
            last_arr[parent_slot] = (int16_t)prev_slot;
        }
        if (parent->child_count > 0u)
            parent->child_count--;

        /* Update sibling_index ONLY for siblings following the detached child. */
        cur = child->next_sibling_id;
        idx = child->sibling_index;
        while (cur != UI_NODE_ID_NONE && idx < UI_ACCESS_MAX_NODES) {
            int cs = uia_find_slot_in(pool, cur);
            if (cs < 0)
                break;
            pool[cs].sibling_index = idx++;
            cur = pool[cs].next_sibling_id;
        }
    }

    child->parent_id = UI_NODE_ID_NONE;
    child->prev_sibling_id = UI_NODE_ID_NONE;
    child->next_sibling_id = UI_NODE_ID_NONE;
    child->sibling_index = 0u;
}

static void uia_attach_child_in(ui_node_t *pool, int parent_slot, int child_slot)
{
    ui_node_t *parent = &pool[parent_slot];
    ui_node_t *child = &pool[child_slot];
    int16_t *last_arr = uia_tree_of(pool)->last_child;
    int16_t tail_slot = last_arr[parent_slot];

    child->parent_id = parent->id;
    child->next_sibling_id = UI_NODE_ID_NONE;
    child->prev_sibling_id = UI_NODE_ID_NONE;

    if (parent->first_child_id == UI_NODE_ID_NONE || tail_slot < 0) {
        parent->first_child_id = child->id;
        child->sibling_index = 0u;
    } else {
        pool[tail_slot].next_sibling_id = child->id;
        child->prev_sibling_id = pool[tail_slot].id;
        child->sibling_index = pool[tail_slot].sibling_index + 1u;
    }
    last_arr[parent_slot] = (int16_t)child_slot;
    parent->child_count++;
}

static void uia_init_root_in(ui_node_t *pool, uint32_t *out_count)
{
    ui_node_t *root = &pool[0];

    memset(root, 0, sizeof(*root));
    root->id = UI_NODE_ID_ROOT;
    root->parent_id = UI_NODE_ID_NONE;
    root->first_child_id = UI_NODE_ID_NONE;
    root->next_sibling_id = UI_NODE_ID_NONE;
    root->prev_sibling_id = UI_NODE_ID_NONE;
    root->role = UI_ROLE_DESKTOP;
    root->states = UI_STATE_VISIBLE | UI_STATE_ENABLED;
    root->actions = UI_ACTION_NONE;
    root->tab_index = -1;
    uia_str_copy(root->name, "Desktop", UI_ACCESS_NAME_MAX);
    uia_str_copy(root->description, "Impossible OS Desktop", UI_ACCESS_DESC_MAX);
    root->inventory_id[0] = '\0';
    root->owner_kind = UI_OWNER_ROOT;
    root->window_handle = -1;
    root->item_id = -1;
    root->active = 1;
    *out_count = 1u;
}

/* Empty a tree down to its desktop root. Only slots that were in use are touched. */
static void uia_tree_reset_locked(uia_tree_t *t)
{
    uint32_t i;

    for (i = 0; i < t->slot_hi; i++)
        t->nodes[i].active = 0;
    memset(t->hash_id, 0, sizeof(t->hash_id));
    memset(t->hash_slot, 0xFF, sizeof(t->hash_slot));
    memset(t->last_child, 0xFF, sizeof(t->last_child));
    memset(t->win_slot, 0xFF, sizeof(t->win_slot));
    t->custom_count = 0u;
    uia_init_root_in(t->nodes, &t->node_count);
    memset(&t->meta[0], 0, sizeof(t->meta[0]));
    uia_hash_insert_into(t->hash_id, t->hash_slot, UI_NODE_ID_ROOT, 0);
    t->free_hint = 1u;
    t->slot_hi = 1u;
}

/* First-use state of a zeroed uia_state_t. */
static void uia_live_init_locked(void)
{
    s_uia->live = &s_uia->trees[0];
    s_uia->stage = &s_uia->trees[1];
    uia_tree_reset_locked(s_uia->live);
    uia_tree_reset_locked(s_uia->stage);
    memset(s_uia->declared_focus, 0, sizeof(s_uia->declared_focus));
    s_uia->active_foc_wh = -1;
    s_uia->active_foc_gen = 0u;
}

/* Copy the live tree into the stage tree, used slots only. */
static void uia_clone_live_to_stage_locked(void)
{
    const uia_tree_t *src = s_uia->live;
    uia_tree_t *dst = s_uia->stage;
    uint32_t i;

    for (i = src->slot_hi; i < dst->slot_hi; i++)
        dst->nodes[i].active = 0;
    memcpy(dst->nodes, src->nodes, src->slot_hi * sizeof(src->nodes[0]));
    memcpy(dst->meta, src->meta, src->slot_hi * sizeof(src->meta[0]));
    memcpy(dst->last_child, src->last_child, sizeof(dst->last_child));
    memcpy(dst->hash_id, src->hash_id, sizeof(dst->hash_id));
    memcpy(dst->hash_slot, src->hash_slot, sizeof(dst->hash_slot));
    memcpy(dst->win_slot, src->win_slot, sizeof(dst->win_slot));
    dst->free_hint = src->free_hint;
    dst->slot_hi = src->slot_hi;
    dst->node_count = src->node_count;
    dst->custom_count = src->custom_count;
}

static void uia_publish_stage_locked(void)
{
    uia_tree_t *t = s_uia->live;

    s_uia->live = s_uia->stage;
    s_uia->stage = t;
    __atomic_fetch_add(&s_uia->publish_epoch, 1u, __ATOMIC_RELEASE);
}

static void uia_deactivate_subtree_in(ui_node_t *pool, uint32_t *count,
                                      ui_node_id_t root_id)
{
    uint32_t sp = 0;
    uia_tree_t *t = uia_tree_of(pool);

    s_uia->trav_stack[sp++] = root_id;
    while (sp > 0u) {
        ui_node_id_t cur = s_uia->trav_stack[--sp];
        int slot = uia_find_slot_in(pool, cur);
        ui_node_id_t ch;
        uint32_t guard = 0;

        if (slot < 0)
            continue;
        ch = pool[slot].first_child_id;
        while (ch != UI_NODE_ID_NONE && guard < UI_ACCESS_MAX_NODES) {
            int cs = uia_find_slot_in(pool, ch);
            if (cs < 0)
                break;
            if (sp < UI_ACCESS_MAX_NODES)
                s_uia->trav_stack[sp++] = ch;
            ch = pool[cs].next_sibling_id;
            guard++;
        }
        uia_hash_remove_from(t->hash_id, t->hash_slot, cur);
        if (pool[slot].owner_kind == UI_OWNER_WINDOW &&
            pool[slot].window_handle >= 0 && pool[slot].window_handle < WM_MAX_WINDOWS &&
            t->win_slot[pool[slot].window_handle] == (int16_t)slot) {
            t->win_slot[pool[slot].window_handle] = -1;
        }
        if (pool[slot].owner_kind == UI_OWNER_CUSTOM && t->custom_count > 0u)
            t->custom_count--;
        t->last_child[slot] = -1;
        pool[slot].active = 0;
        uia_free_slot_in(t, slot);
        if (*count > 0u)
            (*count)--;
    }
}

/* Collect custom nodes from `pool` starting at `start_id` in exact parent-before-child
 * preorder directly into caller-provided `out_nodes`/`out_meta` using O(1) slot lookup. */
static uint32_t uia_collect_custom_preorder_locked(const ui_node_t *pool,
                                                   ui_node_id_t start_id,
                                                   int filter_window,
                                                   int32_t target_wh,
                                                   uint32_t win_count,
                                                   ui_node_t *out_nodes,
                                                   uia_custom_meta_t *out_meta)
{
    uint32_t sp = 0u;
    uint32_t saved_count = 0u;

    if (uia_find_slot_in(pool, start_id) < 0)
        return 0u;

    s_uia->trav_stack[sp++] = start_id;
    while (sp > 0u) {
        ui_node_id_t cur = s_uia->trav_stack[--sp];
        int slot = uia_find_slot_in(pool, cur);
        const ui_node_t *n;
        ui_node_id_t ch;
        uint32_t ch_cnt = 0u;
        uint32_t k;

        if (slot < 0)
            continue;
        n = &pool[slot];

        if (n->owner_kind == UI_OWNER_CUSTOM) {
            int keep = 1;
            if (filter_window && n->window_handle != target_wh)
                keep = 0;
            if (keep && n->window_handle >= 0) {
                int alive = 0;
                for (k = 0; k < win_count; k++) {
                    if (s_uia->stage_wins[k].handle == n->window_handle &&
                        s_uia->stage_wins[k].gen == n->window_gen) {
                        alive = 1;
                        break;
                    }
                }
                if (!alive)
                    keep = 0;
            }
            if (keep && saved_count < UI_ACCESS_MAX_CUSTOM_NODES) {
                out_nodes[saved_count] = *n;
                out_meta[saved_count] = s_uia->live->meta[slot];
                saved_count++;
            }
        }

        ch = n->first_child_id;
        while (ch != UI_NODE_ID_NONE && ch_cnt < UI_ACCESS_MAX_NODES) {
            int cs = uia_find_slot_in(pool, ch);
            if (cs < 0)
                break;
            s_uia->child_buf[ch_cnt++] = ch;
            ch = pool[cs].next_sibling_id;
        }
        while (ch_cnt > 0u) {
            ch_cnt--;
            if (sp < UI_ACCESS_MAX_NODES)
                s_uia->trav_stack[sp++] = s_uia->child_buf[ch_cnt];
        }
    }
    return saved_count;
}

/* Walk ancestor chain of `id` in `pool` to find its owning window node (if any).
 * Returns 1 if inside a window (writing handle & gen), 0 if root-owned, -1 on broken chain. */
static int uia_find_owning_window_in(const ui_node_t *pool, ui_node_id_t id,
                                     int32_t *out_wh, uint32_t *out_gen)
{
    ui_node_id_t cur = id;
    uint32_t guard = 0u;

    while (cur != UI_NODE_ID_NONE && guard < UI_ACCESS_MAX_NODES) {
        int slot = uia_find_slot_in(pool, cur);
        const ui_node_t *n;
        if (slot < 0)
            return -1;
        n = &pool[slot];
        if (n->owner_kind == UI_OWNER_WINDOW) {
            if (out_wh) *out_wh = n->window_handle;
            if (out_gen) *out_gen = n->window_gen;
            return 1;
        }
        if (n->owner_kind == UI_OWNER_ROOT) {
            if (out_wh) *out_wh = -1;
            if (out_gen) *out_gen = 0u;
            return 0;
        }
        cur = n->parent_id;
        guard++;
    }
    return -1;
}

static int uia_node_ancestors_visible_and_active_in(const ui_node_t *pool,
                                                    ui_node_id_t id,
                                                    int32_t foc_wh,
                                                    uint32_t foc_gen)
{
    ui_node_id_t cur = id;
    uint32_t guard = 0u;
    int saw_window = 0;

    while (cur != UI_NODE_ID_NONE && guard < UI_ACCESS_MAX_NODES) {
        int slot = uia_find_slot_in(pool, cur);
        const ui_node_t *n;
        if (slot < 0)
            return 0;
        n = &pool[slot];
        if (!(n->states & UI_STATE_VISIBLE) ||
            (n->states & (UI_STATE_OFFSCREEN | UI_STATE_UNAVAILABLE | UI_STATE_MINIMIZED)))
            return 0;
        if (n->owner_kind == UI_OWNER_WINDOW) {
            saw_window = 1;
            if (n->window_handle != foc_wh || n->window_gen != foc_gen)
                return 0;
        }
        cur = n->parent_id;
        guard++;
    }
    return saw_window ? 1 : (foc_wh < 0);
}

static ui_node_id_t *uia_declared_focus_entry(int32_t window_handle)
{
    if (window_handle >= 0 && window_handle < WM_MAX_WINDOWS)
        return &s_uia->declared_focus[window_handle];
    return &s_uia->declared_focus[WM_MAX_WINDOWS];
}

static ui_node_id_t uia_declared_focus_in(const ui_node_t *pool, int32_t foc_wh,
                                          uint32_t foc_gen, int active_wslot)
{
    const uia_tree_t *t = uia_tree_of(pool);
    ui_node_id_t id = *uia_declared_focus_entry(foc_wh);
    int slot = (id != UI_NODE_ID_NONE) ? uia_find_slot_in(pool, id) : -1;

    if (slot < 0 || pool[slot].owner_kind != UI_OWNER_CUSTOM ||
        !(pool[slot].states & UI_STATE_ENABLED))
        return UI_NODE_ID_NONE;
    if (active_wslot >= 0 &&
        (int32_t)(t->meta[slot].ctrl_focus_claim_rev -
                  t->meta[active_wslot].ctrl_focus_claim_rev) < 0)
        return UI_NODE_ID_NONE;
    return uia_node_ancestors_visible_and_active_in(pool, id, foc_wh, foc_gen)
               ? id : UI_NODE_ID_NONE;
}

/* Unified global focus reconciler: ensures at most ONE node in `pool` has
 * UI_STATE_FOCUSED, the active visible WM window has UI_STATE_ACTIVE, and
 * `*out_focused_id` always agrees with the tree's focused bit. */
static void uia_reconcile_global_focus_in(ui_node_t *pool,
                                          int32_t foc_wh,
                                          uint32_t foc_gen,
                                          ui_node_id_t preferred_focus_id,
                                          ui_node_id_t *out_focused_id)
{
    const uint32_t hi = uia_tree_of(pool)->slot_hi;
    uint32_t i;
    int active_wslot = -1;
    ui_node_id_t winner = UI_NODE_ID_NONE;

    for (i = 0; i < hi; i++) {
        if (!pool[i].active)
            continue;
        pool[i].states &= ~(UI_STATE_FOCUSED | UI_STATE_ACTIVE);
        if (foc_wh >= 0 &&
            pool[i].owner_kind == UI_OWNER_WINDOW &&
            pool[i].window_handle == foc_wh &&
            pool[i].window_gen == foc_gen &&
            (pool[i].states & UI_STATE_VISIBLE) &&
            !(pool[i].states & UI_STATE_MINIMIZED)) {
            active_wslot = (int)i;
        }
    }

    if (active_wslot >= 0)
        pool[active_wslot].states |= UI_STATE_ACTIVE;

    /* 1. The custom node the active window's app declared focused, unless a control in that
     *    window claimed focus after it was published. */
    winner = uia_declared_focus_in(pool, foc_wh, foc_gen, active_wslot);

    /* 2. preferred_focus_id if eligible and inside active window (or root when no active win).
     *    Never a custom node: only what its app last declared, step 1, gives one focus. */
    if (winner == UI_NODE_ID_NONE && preferred_focus_id != UI_NODE_ID_NONE) {
        int pslot = uia_find_slot_in(pool, preferred_focus_id);
        if (pslot >= 0 && pool[pslot].owner_kind != UI_OWNER_CUSTOM &&
            (pool[pslot].states & UI_STATE_ENABLED) &&
            uia_node_ancestors_visible_and_active_in(pool, preferred_focus_id,
                                                     foc_wh, foc_gen)) {
            winner = preferred_focus_id;
        }
    }

    /* 3. The control holding the active window's keyboard focus. Keys reach it even when the
     *    window has shrunk past it, so it is reported focused while offscreen. */
    if (winner == UI_NODE_ID_NONE && active_wslot >= 0) {
        for (i = 0; i < hi; i++) {
            if (pool[i].active &&
                pool[i].owner_kind == UI_OWNER_CONTROL &&
                pool[i].window_handle == foc_wh &&
                pool[i].window_gen == foc_gen &&
                uia_tree_of(pool)->meta[i].keyboard_focus) {
                winner = pool[i].id;
                break;
            }
        }
    }

    /* 4. A visible text surface in that window, else the active window node itself. */
    if (winner == UI_NODE_ID_NONE && active_wslot >= 0) {
        for (i = 0; i < hi; i++) {
            const ui_node_t *n = &pool[i];
            if (n->active &&
                n->owner_kind == UI_OWNER_TEXT_SURFACE &&
                n->window_handle == foc_wh &&
                n->window_gen == foc_gen &&
                (n->states & UI_STATE_VISIBLE) &&
                !(n->states & UI_STATE_UNAVAILABLE)) {
                winner = n->id;
                break;
            }
        }
        if (winner == UI_NODE_ID_NONE)
            winner = pool[active_wslot].id;
    }

    if (winner != UI_NODE_ID_NONE) {
        int wslot = uia_find_slot_in(pool, winner);
        if (wslot >= 0)
            pool[wslot].states |= UI_STATE_FOCUSED;
        else
            winner = UI_NODE_ID_NONE;
    }

    if (out_focused_id)
        *out_focused_id = winner;
}

/* ---- Control -> semantic node mapping ---- */

static ui_role_t uia_role_for_control(enum ctrl_type type)
{
    switch (type) {
    case CTRL_BUTTON:    return UI_ROLE_BUTTON;
    case CTRL_LABEL:     return UI_ROLE_LABEL;
    case CTRL_TEXTBOX:   return UI_ROLE_TEXTBOX;
    case CTRL_SCROLLBAR: return UI_ROLE_SCROLLBAR;
    default:             return UI_ROLE_NONE;
    }
}

static void uia_populate_control_node(ui_node_t *node,
                                      const uia_win_stage_t *ws,
                                      const struct control *c,
                                      int win_is_focused,
                                      int focused_ctrl_id,
                                      uint32_t focus_rev)
{
    int32_t client_x = ws->x;
    int32_t client_y = ws->y;
    ui_state_t st = UI_STATE_NONE;
    ui_action_t act = UI_ACTION_NONE;
    int win_visible = ((ws->flags & WM_FLAG_VISIBLE) && !(ws->flags & WM_FLAG_MINIMIZED));
    int can_focus = (ctrl_is_focusable(c) && win_visible);
    int in_client = (c->x < ws->w && c->y < ws->h && c->w > 0u && c->h > 0u);

    if (ws->flags & WM_FLAG_DECORATED) {
        client_x += (int32_t)WM_BORDER_WIDTH;
        client_y += (int32_t)WM_TITLEBAR_HEIGHT;
    }

    node->role = uia_role_for_control(c->type);
    node->x = client_x + (int32_t)c->x;
    node->y = client_y + (int32_t)c->y;
    node->w = c->w;
    node->h = c->h;
    ctrl_resolve_colors(c, &node->fg_color, &node->bg_color);
    /* No keyboard Tab traversal exists in ctrl_handle_key yet; report -1 honestly. */
    node->tab_index = -1;
    uia_str_copy(node->inventory_id, c->inventory_id, UI_ACCESS_INVENTORY_MAX);
    node->focus_rev = focus_rev;
    uia_str_copy(node->description, c->description, UI_ACCESS_DESC_MAX);

    if ((c->state & CTRL_STATE_VISIBLE) && win_visible && in_client) {
        st |= UI_STATE_VISIBLE;
    } else {
        st |= UI_STATE_OFFSCREEN;
    }
    if (c->state & CTRL_STATE_ENABLED)
        st |= UI_STATE_ENABLED;
    if (c->state & CTRL_STATE_HOVERED)
        st |= UI_STATE_HOVERED;
    if (c->state & CTRL_STATE_PRESSED)
        st |= UI_STATE_PRESSED;
    if (can_focus) {
        st |= UI_STATE_FOCUSABLE;
        act |= UI_ACTION_FOCUS;
    }

    /* Single source of truth for accessible name (including scrollbar orientation defaults). */
    (void)ctrl_resolve_accessible_name(c, node->name, UI_ACCESS_NAME_MAX);

    switch (c->type) {
    case CTRL_BUTTON:
        if (c->state & CTRL_STATE_ENABLED)
            act |= UI_ACTION_PRESS;
        node->value.kind = UI_VALUE_NONE;
        break;

    case CTRL_LABEL:
        node->value.kind = UI_VALUE_TEXT;
        uia_str_copy(node->value.text, c->data.label.text, UI_ACCESS_VALUE_MAX);
        break;

    case CTRL_TEXTBOX:
        if (c->state & CTRL_STATE_ENABLED)
            act |= UI_ACTION_SET_VALUE;
        node->value.kind = UI_VALUE_TEXT;
        node->value.caret_pos = c->data.textbox.cursor_pos;
        uia_str_copy(node->value.text, c->data.textbox.text, UI_ACCESS_VALUE_MAX);
        break;

    case CTRL_SCROLLBAR:
        if (c->state & CTRL_STATE_ENABLED)
            act |= UI_ACTION_SCROLL | UI_ACTION_SET_VALUE;
        node->value.kind = UI_VALUE_RANGE;
        node->value.int_val = (int64_t)c->data.scrollbar.position;
        node->value.min_val = 0;
        node->value.max_val = (int64_t)c->data.scrollbar.max_value;
        node->value.page_size = (int64_t)c->data.scrollbar.page_size;
        break;

    default:
        break;
    }

    if (win_is_focused &&
        can_focus &&
        c->id == focused_ctrl_id &&
        (c->state & CTRL_STATE_FOCUSED)) {
        st |= UI_STATE_FOCUSED;
    }

    node->states = st;
    node->actions = act;
}

/* ---- Snapshot a single window outside s_uia_lock ---- */

static void uia_push_active_cb_locked(uia_active_cb_t *cb, int32_t slot)
{
    cb->slot = slot;
    cb->cpu = smp_cpu_id();
    cb->thread = thread_current();
    cb->prev = (uia_active_cb_t *)0;
    cb->next = s_uia->active_cbs;
    if (s_uia->active_cbs)
        s_uia->active_cbs->prev = cb;
    s_uia->active_cbs = cb;
}

static void uia_pop_active_cb_locked(uia_active_cb_t *cb)
{
    if (cb->prev)
        cb->prev->next = cb->next;
    else if (s_uia->active_cbs == cb)
        s_uia->active_cbs = cb->next;
    if (cb->next)
        cb->next->prev = cb->prev;
    cb->prev = (uia_active_cb_t *)0;
    cb->next = (uia_active_cb_t *)0;
}

static uia_drain_waiter_t *uia_finish_provider_cb_locked(int prov_idx, uia_active_cb_t *cb)
{
    uia_text_provider_t *p = &s_uia->text_providers[prov_idx];
    uia_drain_waiter_t *wake_list = (uia_drain_waiter_t *)0;

    uia_pop_active_cb_locked(cb);
    if (p->in_flight > 0u)
        p->in_flight--;

    if (p->in_flight == 0u) {
        int32_t wh = p->window_handle;
        if (p->deferred_remove) {
            p->active = 0u;
            p->retiring = 0u;
            p->deferred_remove = 0u;
            p->pending_replace = 0u;
            p->fn = (ui_text_surface_provider_fn)0;
            p->range_fn = (ui_text_surface_range_fn)0;
            p->ctx = (void *)0;
            p->reg_gen = 0u;
            ui_access_mark_dirty(wh);
        } else if (p->pending_replace) {
            p->fn = p->pending_fn;
            p->range_fn = p->pending_range_fn;
            p->ctx = p->pending_ctx;
            p->reg_gen = p->pending_reg_gen;
            p->pending_replace = 0u;
            p->pending_fn = (ui_text_surface_provider_fn)0;
            p->pending_range_fn = (ui_text_surface_range_fn)0;
            p->pending_ctx = (void *)0;
            p->retiring = 0u;
            ui_access_mark_dirty(wh);
        }
        wake_list = p->waiters;
        p->waiters = (uia_drain_waiter_t *)0;
    }
    return wake_list;
}

static void uia_wake_drain_waiters(uia_drain_waiter_t *wake_list)
{
    /* Decrement each detached waiter's completion group once; only the final
     * decrement signals the event, and never touches `g` afterward. */
    while (wake_list) {
        uia_drain_waiter_t *next = wake_list->next;
        uia_drain_group_t *g = wake_list->group;
        uint8_t use_ev = g->use_ev;
        if (atomic_dec_and_test(&g->remaining)) {
            if (use_ev)
                event_set(&g->ev);
        }
        wake_list = next;
    }
}

static int uia_snapshot_one_window(int32_t h, uia_win_stage_t *ws)
{
    uint32_t wgen = wm_get_window_generation(h);
    wm_window_snapshot_t wsnap;
    uint64_t lflags;
    int prov_idx = -1;
    uint32_t prov_gen = 0u;
    ui_text_surface_provider_fn prov_fn = (ui_text_surface_provider_fn)0;
    void *prov_ctx = (void *)0;
    uint32_t i;

    if (wgen == 0u)
        return -1;
    if (wm_snapshot_window(h, wgen, &wsnap) != 0)
        return -1;

    memset(ws, 0, sizeof(*ws));
    ws->handle = h;
    ws->gen = wsnap.generation;
    ws->x = wsnap.x;
    ws->y = wsnap.y;
    ws->w = wsnap.width;
    ws->h = wsnap.height;
    ws->flags = wsnap.flags;
    uia_str_copy(ws->title, wsnap.title, WM_TITLE_MAX);
    uia_str_copy(ws->accessible_desc, wsnap.accessible_desc, WM_ACCESSIBLE_DESC_MAX);
    uia_str_copy(ws->inventory_id, wsnap.inventory_id, WM_INVENTORY_ID_MAX);

    ws->ctrl_rev = ctrl_get_window_revision(h, wgen);
    if (ctrl_snapshot_window(h, wgen, &ws->controls) == 0)
        ws->has_controls = 1;
    ws->ctrl_focus_claim_rev = ctrl_get_window_focus_claim_rev(h, wgen);

    /* Acquire provider in_flight refcount under s_uia_lock, invoke OUTSIDE lock. */
    uia_active_cb_t active_cb;
    spin_lock_irqsave(&s_uia_lock, &lflags);
    for (i = 0; i < UI_ACCESS_MAX_TEXT_PROVIDERS; i++) {
        uia_text_provider_t *p = &s_uia->text_providers[i];
        if (p->active && !p->retiring &&
            p->window_handle == h && p->window_gen == wgen && p->fn) {
            p->in_flight++;
            prov_idx = (int)i;
            prov_gen = p->reg_gen;
            prov_fn = p->fn;
            prov_ctx = p->ctx;
            uia_push_active_cb_locked(&active_cb, (int32_t)i);
            break;
        }
    }
    spin_unlock_irqrestore(&s_uia_lock, lflags);

    if (prov_idx >= 0 && prov_fn) {
        int cb_rc = prov_fn(h, wgen, &ws->text_snap, prov_ctx);
        uia_drain_waiter_t *wake_list;

        spin_lock_irqsave(&s_uia_lock, &lflags);
        wake_list = uia_finish_provider_cb_locked(prov_idx, &active_cb);
        {
            uia_text_provider_t *p = &s_uia->text_providers[prov_idx];
            /* Only record snapshot if this exact registration is still active and unretired. */
            if (p->active && !p->retiring && p->reg_gen == prov_gen) {
                ws->text_reg_gen = prov_gen;
                if (cb_rc == 0)
                    ws->has_text_surface = 1;
                else
                    ws->text_provider_failed = 1;
            }
        }
        spin_unlock_irqrestore(&s_uia_lock, lflags);
        uia_wake_drain_waiters(wake_list);
    }

    if (wm_get_window_generation(h) != wgen)
        return -1;

    return 0;
}

static int uia_revalidate_window_snapshot(const uia_win_stage_t *ws)
{
    wm_window_snapshot_t wsnap;

    if (wm_snapshot_window(ws->handle, ws->gen, &wsnap) != 0)
        return -1;
    if (wsnap.x != ws->x || wsnap.y != ws->y ||
        wsnap.width != ws->w || wsnap.height != ws->h ||
        wsnap.flags != ws->flags) {
        return -1;
    }
    return 0;
}

/* ---- Build one window's subtree into the stage tree (caller holds s_uia_lock) ---- */

static int uia_provider_still_matches_locked(int32_t handle, uint32_t wgen, uint32_t reg_gen)
{
    uint32_t i;

    if (reg_gen == 0u)
        return 0;
    for (i = 0; i < UI_ACCESS_MAX_TEXT_PROVIDERS; i++) {
        const uia_text_provider_t *p = &s_uia->text_providers[i];
        if (p->active && !p->retiring &&
            p->window_handle == handle &&
            p->window_gen == wgen &&
            p->reg_gen == reg_gen) {
            return 1;
        }
    }
    return 0;
}

static int uia_find_prev_text_surface_locked(int32_t handle, uint32_t gen, uint32_t reg_gen)
{
    int16_t wslot;
    ui_node_id_t ch;
    uint32_t guard = 0u;

    if (handle < 0 || handle >= WM_MAX_WINDOWS || gen == 0u)
        return -1;
    wslot = s_uia->live->win_slot[handle];
    if (wslot < 0 || !s_uia->live->nodes[wslot].active ||
        s_uia->live->nodes[wslot].owner_kind != UI_OWNER_WINDOW ||
        s_uia->live->nodes[wslot].window_handle != handle ||
        s_uia->live->nodes[wslot].window_gen != gen) {
        return -1;
    }
    ch = s_uia->live->nodes[wslot].first_child_id;
    while (ch != UI_NODE_ID_NONE && guard < UI_ACCESS_MAX_NODES) {
        int cs = uia_find_slot_locked(ch);
        const ui_node_t *n;
        if (cs < 0)
            break;
        n = &s_uia->live->nodes[cs];
        if (n->owner_kind == UI_OWNER_TEXT_SURFACE &&
            n->window_handle == handle &&
            n->window_gen == gen &&
            n->item_gen == reg_gen) {
            return cs;
        }
        ch = n->next_sibling_id;
        guard++;
    }
    return -1;
}

static int uia_build_window_in_stage_locked(const uia_win_stage_t *ws,
                                            int32_t foc_wh,
                                            uint32_t foc_gen,
                                            uint32_t foc_rev,
                                            ui_node_id_t *io_preferred_focus)
{
    int wslot = uia_alloc_slot_in(s_uia->stage->nodes);
    ui_node_t *wn;
    ui_node_id_t wid;
    ui_state_t wst = UI_STATE_ENABLED;
    ui_action_t wact = UI_ACTION_FOCUS | UI_ACTION_CLOSE;
    int win_visible = ((ws->flags & WM_FLAG_VISIBLE) && !(ws->flags & WM_FLAG_MINIMIZED));
    int win_is_focused = (ws->handle == foc_wh && ws->gen == foc_gen && win_visible);
    ui_node_id_t child_focused_id = UI_NODE_ID_NONE;

    if (wslot < 0)
        return UI_ACCESS_ERR_NO_SPACE;

    wid = uia_resolve_stable_id_locked(UI_OWNER_WINDOW,
                                       ws->handle, ws->gen, -1, 0u,
                                       1, s_uia->stage->nodes);
    if (wid == UI_NODE_ID_NONE)
        return UI_ACCESS_ERR_NO_SPACE;

    wn = &s_uia->stage->nodes[wslot];
    memset(wn, 0, sizeof(*wn));
    wn->id = wid;
    wn->role = (ws->flags & WM_FLAG_DIALOG) ? UI_ROLE_DIALOG : UI_ROLE_WINDOW;
    if (win_visible)
        wst |= UI_STATE_VISIBLE | UI_STATE_FOCUSABLE;
    else
        wst |= UI_STATE_OFFSCREEN;
    if (ws->flags & WM_FLAG_MINIMIZED)
        wst |= UI_STATE_MINIMIZED;
    if (ws->flags & WM_FLAG_MAXIMIZED)
        wst |= UI_STATE_MAXIMIZED;

    /* Match WM minimize/maximize/restore eligibility (wm.c:161-169, independent of DECORATED). */
    if (!(ws->flags & WM_FLAG_DIALOG)) {
        if (ws->flags & WM_FLAG_MINIMIZED)
            wact |= UI_ACTION_RESTORE;
        else
            wact |= UI_ACTION_MINIMIZE;
        if (ws->flags & WM_FLAG_RESIZABLE) {
            if (ws->flags & WM_FLAG_MAXIMIZED)
                wact |= UI_ACTION_RESTORE;
            else
                wact |= UI_ACTION_MAXIMIZE;
        }
    } else if (ws->flags & WM_FLAG_MINIMIZED) {
        wact |= UI_ACTION_RESTORE;
    }

    wn->states = wst;
    wn->actions = wact;
    wn->x = ws->x;
    wn->y = ws->y;
    if (ws->flags & WM_FLAG_DECORATED) {
        wn->w = ws->w + 2u * WM_BORDER_WIDTH;
        wn->h = ws->h + WM_TITLEBAR_HEIGHT + WM_BORDER_WIDTH;
    } else {
        wn->w = ws->w;
        wn->h = ws->h;
    }
    /* WM computes active Mica titlebar colors dynamically; report 0 (unavailable) until WM snapshot supplies them. */
    wn->fg_color = 0u;
    wn->bg_color = 0u;
    wn->tab_index = -1;
    if (ws->title[0] != '\0')
        uia_str_copy(wn->name, ws->title, UI_ACCESS_NAME_MAX);
    else
        uia_format_window_fallback_name(ws->handle, wn->name, UI_ACCESS_NAME_MAX);
    uia_str_copy(wn->description, ws->accessible_desc, UI_ACCESS_DESC_MAX);
    uia_str_copy(wn->inventory_id, ws->inventory_id, UI_ACCESS_INVENTORY_MAX);
    wn->owner_kind = UI_OWNER_WINDOW;
    wn->window_handle = ws->handle;
    wn->window_gen = ws->gen;
    wn->item_id = -1;
    wn->item_gen = 0u;
    wn->focus_rev = foc_rev;
    wn->active = 1;
    s_uia->stage->node_count++;
    s_uia->window_builds++;
    {
        uia_custom_meta_t *wm = &s_uia->stage->meta[wslot];
        memset(wm, 0, sizeof(*wm));
        wm->ctrl_focus_claim_rev = ws->ctrl_focus_claim_rev;
        wm->win_ctrl_rev = ws->ctrl_rev;
        wm->win_flags = ws->flags;
    }
    uia_stage_attach_window_locked(wslot);

    /* Publish controls under this window */
    if (ws->has_controls) {
        int cidx;
        for (cidx = 0; cidx < ws->controls.count && cidx < CTRL_MAX_PER_WINDOW; cidx++) {
            const struct control *c = &ws->controls.controls[cidx];
            int cslot;
            ui_node_id_t cid;
            ui_node_t *cn;

            if (c->type == CTRL_NONE)
                continue;
            cslot = uia_alloc_slot_in(s_uia->stage->nodes);
            if (cslot < 0)
                return UI_ACCESS_ERR_NO_SPACE;
            cid = uia_resolve_stable_id_locked(UI_OWNER_CONTROL,
                                               ws->handle, ws->gen,
                                               c->id, c->generation,
                                               1, s_uia->stage->nodes);
            if (cid == UI_NODE_ID_NONE)
                return UI_ACCESS_ERR_NO_SPACE;
            cn = &s_uia->stage->nodes[cslot];
            memset(cn, 0, sizeof(*cn));
            cn->id = cid;
            cn->owner_kind = UI_OWNER_CONTROL;
            cn->window_handle = ws->handle;
            cn->window_gen = ws->gen;
            cn->item_id = c->id;
            cn->item_gen = c->generation;
            cn->active = 1;
            uia_populate_control_node(cn, ws, c, win_is_focused,
                                      ws->controls.focused_id, foc_rev);
            memset(&s_uia->stage->meta[cslot], 0, sizeof(s_uia->stage->meta[cslot]));
            s_uia->stage->meta[cslot].keyboard_focus =
                ((cn->states & UI_STATE_FOCUSABLE) && c->id == ws->controls.focused_id &&
                 (c->state & CTRL_STATE_FOCUSED)) ? 1u : 0u;
            s_uia->stage->node_count++;
            uia_stage_attach_child_locked(wslot, cslot);
            if ((cn->states & UI_STATE_FOCUSED) && child_focused_id == UI_NODE_ID_NONE)
                child_focused_id = cn->id;
        }
    }

    /* Publish registered text surface only if this exact registration is still live at commit. */
    if (ws->has_text_surface &&
        uia_provider_still_matches_locked(ws->handle, ws->gen, ws->text_reg_gen)) {
        int tslot = uia_alloc_slot_in(s_uia->stage->nodes);
        ui_node_id_t tid;
        ui_node_t *tn;
        const ui_text_surface_snapshot_t *ts = &ws->text_snap;
        ui_state_t tst = UI_STATE_ENABLED | UI_STATE_FOCUSABLE | UI_STATE_MULTI_LINE;

        if (tslot < 0)
            return UI_ACCESS_ERR_NO_SPACE;
        tid = uia_resolve_stable_id_locked(UI_OWNER_TEXT_SURFACE,
                                           ws->handle, ws->gen, 0, ws->text_reg_gen,
                                           1, s_uia->stage->nodes);
        if (tid == UI_NODE_ID_NONE)
            return UI_ACCESS_ERR_NO_SPACE;

        tn = &s_uia->stage->nodes[tslot];
        memset(tn, 0, sizeof(*tn));
        tn->id = tid;
        tn->role = UI_ROLE_TEXT_SURFACE;
        if (win_visible)
            tst |= UI_STATE_VISIBLE;
        else
            tst |= UI_STATE_OFFSCREEN;
        if (ts->readonly)
            tst |= UI_STATE_READONLY;
        if (win_is_focused && child_focused_id == UI_NODE_ID_NONE &&
            (tst & UI_STATE_VISIBLE)) {
            child_focused_id = tn->id;
        }
        tn->states = tst;
        tn->actions = UI_ACTION_FOCUS | (ts->readonly ? 0u : UI_ACTION_SET_VALUE);
        tn->x = ts->x;
        tn->y = ts->y;
        tn->w = ts->w;
        tn->h = ts->h;
        tn->fg_color = ts->fg_color;
        tn->bg_color = ts->bg_color;
        tn->tab_index = -1;
        uia_str_copy(tn->name, ts->name[0] ? ts->name : "Text Surface",
                     UI_ACCESS_NAME_MAX);
        uia_str_copy(tn->description, ts->description, UI_ACCESS_DESC_MAX);
        uia_str_copy(tn->inventory_id, ts->inventory_id, UI_ACCESS_INVENTORY_MAX);
        tn->value.kind = UI_VALUE_TEXT;
        tn->value.caret_row = ts->caret_row;
        tn->value.caret_col = ts->caret_col;
        tn->value.text_row_offset = ts->row_offset;
        tn->value.int_val = (int32_t)ts->rows;
        tn->value.max_val = (int32_t)ts->cols;
        uia_str_copy(tn->value.text, ts->text, UI_ACCESS_VALUE_MAX);
        tn->owner_kind = UI_OWNER_TEXT_SURFACE;
        tn->window_handle = ws->handle;
        tn->window_gen = ws->gen;
        tn->item_id = 0;
        tn->item_gen = ws->text_reg_gen;
        tn->focus_rev = foc_rev;
        tn->active = 1;
        s_uia->stage->node_count++;
        uia_stage_attach_child_locked(wslot, tslot);
    } else if (ws->text_provider_failed &&
               uia_provider_still_matches_locked(ws->handle, ws->gen, ws->text_reg_gen)) {
        int prev_tslot = uia_find_prev_text_surface_locked(ws->handle, ws->gen,
                                                           ws->text_reg_gen);
        if (prev_tslot >= 0) {
            int tslot = uia_alloc_slot_in(s_uia->stage->nodes);
            if (tslot < 0)
                return UI_ACCESS_ERR_NO_SPACE;
            s_uia->stage->nodes[tslot] = s_uia->live->nodes[prev_tslot];
            s_uia->stage->nodes[tslot].first_child_id = UI_NODE_ID_NONE;
            s_uia->stage->nodes[tslot].next_sibling_id = UI_NODE_ID_NONE;
            s_uia->stage->nodes[tslot].prev_sibling_id = UI_NODE_ID_NONE;
            s_uia->stage->nodes[tslot].child_count = 0u;
            s_uia->stage->nodes[tslot].sibling_index = 0u;
            s_uia->stage->nodes[tslot].states &= ~(UI_STATE_VISIBLE | UI_STATE_FOCUSED);
            s_uia->stage->nodes[tslot].states |= UI_STATE_UNAVAILABLE | UI_STATE_OFFSCREEN;
            s_uia->stage->nodes[tslot].tab_index = -1;
            s_uia->stage->nodes[tslot].focus_rev = foc_rev;
            s_uia->stage->nodes[tslot].active = 1;
            s_uia->stage->node_count++;
            uia_stage_attach_child_locked(wslot, tslot);
        }
    }

    if (win_is_focused && io_preferred_focus)
        *io_preferred_focus = (child_focused_id != UI_NODE_ID_NONE) ? child_focused_id : wn->id;

    return UI_ACCESS_OK;
}

static int uia_find_window_slot_in(const ui_node_t *pool,
                                   int32_t window_handle,
                                   uint32_t window_gen)
{
    uint32_t i;

    if (window_handle < 0 || window_gen == 0u)
        return -1;
    if (pool == s_uia->stage->nodes && window_handle < WM_MAX_WINDOWS) {
        int16_t s = s_uia->stage->win_slot[window_handle];
        if (s >= 0 && pool[s].active && pool[s].owner_kind == UI_OWNER_WINDOW &&
            pool[s].window_handle == window_handle && pool[s].window_gen == window_gen) {
            return (int)s;
        }
    }
    for (i = 0; i < uia_tree_of(pool)->slot_hi; i++) {
        if (pool[i].active &&
            pool[i].owner_kind == UI_OWNER_WINDOW &&
            pool[i].window_handle == window_handle &&
            pool[i].window_gen == window_gen) {
            return (int)i;
        }
    }
    return -1;
}

static void uia_apply_effective_custom_state(ui_node_t *cn,
                                             const uia_custom_meta_t *meta,
                                             const ui_node_t *pn,
                                             int geom_mismatch)
{
    int parent_vis = (pn != (const ui_node_t *)0 &&
                      (pn->states & UI_STATE_VISIBLE) != 0u &&
                      (pn->states & (UI_STATE_OFFSCREEN | UI_STATE_UNAVAILABLE | UI_STATE_MINIMIZED)) == 0u);
    int parent_unavail = (pn != (const ui_node_t *)0 &&
                          (pn->states & UI_STATE_UNAVAILABLE) != 0u);

    if (geom_mismatch || meta->declared_unavailable || parent_unavail) {
        cn->states &= ~(UI_STATE_VISIBLE | UI_STATE_FOCUSED);
        cn->states |= UI_STATE_UNAVAILABLE | UI_STATE_OFFSCREEN;
    } else if (meta->declared_visible && parent_vis) {
        cn->states |= UI_STATE_VISIBLE;
        cn->states &= ~(UI_STATE_OFFSCREEN | UI_STATE_UNAVAILABLE);
    } else {
        cn->states &= ~(UI_STATE_VISIBLE | UI_STATE_FOCUSED | UI_STATE_UNAVAILABLE);
        cn->states |= UI_STATE_OFFSCREEN;
    }
}

static int uia_reattach_custom_list_in_stage_locked(const ui_node_t *saved_list,
                                                    const uia_custom_meta_t *saved_meta,
                                                    uint32_t custom_count,
                                                    uint32_t snap_publish_seq)
{
    uint32_t i;

    for (i = 0; i < custom_count; i++) {
        const ui_node_t *saved = &saved_list[i];
        uia_custom_meta_t meta = saved_meta[i];
        int pslot = uia_stage_find_slot_locked(saved->parent_id);
        int cslot;
        ui_node_t *cn;
        const ui_node_t *pn;
        int geom_mismatch = 0;

        if (pslot < 0)
            continue;
        cslot = uia_alloc_slot_in(s_uia->stage->nodes);
        if (cslot < 0)
            return UI_ACCESS_ERR_NO_SPACE;
        cn = &s_uia->stage->nodes[cslot];
        *cn = *saved;
        cn->first_child_id = UI_NODE_ID_NONE;
        cn->next_sibling_id = UI_NODE_ID_NONE;
        cn->prev_sibling_id = UI_NODE_ID_NONE;
        cn->child_count = 0u;
        cn->sibling_index = 0u;
        cn->active = 1;

        /* Reconcile custom descendant screen geometry against the owning window geometry
         * captured when the custom node was published. If a concurrent upsert postdates
         * this rebuild's WM snapshot with different bounds, abort so stale bounds never
         * overwrite fresh custom geometry. */
        if (cn->window_handle >= 0 && cn->window_gen != 0u) {
            int new_wslot = uia_find_window_slot_in(s_uia->stage->nodes,
                                                    cn->window_handle, cn->window_gen);
            if (new_wslot >= 0) {
                const ui_node_t *nw = &s_uia->stage->nodes[new_wslot];
                if (meta.has_owner_geom) {
                    if (meta.publish_seq > snap_publish_seq &&
                        (nw->x != meta.owner_x || nw->y != meta.owner_y ||
                         nw->w != meta.owner_w || nw->h != meta.owner_h)) {
                        return UI_ACCESS_ERR_STALE_HANDLE;
                    }
                    cn->x += (nw->x - meta.owner_x);
                    cn->y += (nw->y - meta.owner_y);
                    meta.owner_x = nw->x;
                    meta.owner_y = nw->y;
                    if (nw->w != meta.owner_w || nw->h != meta.owner_h)
                        geom_mismatch = 1;
                } else {
                    meta.owner_x = nw->x;
                    meta.owner_y = nw->y;
                    meta.owner_w = nw->w;
                    meta.owner_h = nw->h;
                    meta.has_owner_geom = 1u;
                }
            }
        }

        /* Recompute effective visibility/availability from provider-declared visibility and
         * parent effective visibility (handles minimize/restore and text-surface recovery). */
        pn = &s_uia->stage->nodes[pslot];
        uia_apply_effective_custom_state(cn, &meta, pn, geom_mismatch);

        s_uia->stage->meta[cslot] = meta;
        s_uia->stage->node_count++;
        s_uia->stage->custom_count++;
        uia_stage_attach_child_locked(pslot, cslot);
    }
    return UI_ACCESS_OK;
}

/* ---- Public lifecycle ---- */

void ui_access_init(void)
{
    const uint32_t bytes = (uint32_t)sizeof(uia_state_t);
    uintptr_t phys = 0;
    uint64_t pages = 0;
    uia_state_t *st;

    if (atomic_cmpxchg(&s_uia_init_state, UIA_INIT_UNINIT,
                       UIA_INIT_INITIALIZING) != UIA_INIT_UNINIT)
        return;

    st = (uia_state_t *)pmm_alloc_pages_hhdm(bytes, &phys, &pages);
    if (!st) {
        klog(LOG_ERROR, "UIA", "failed to allocate semantic tree pool (%u bytes)",
             (uint64_t)bytes);
        atomic_set(&s_uia_init_state, UIA_INIT_UNINIT);
        return;
    }

    memset(st, 0, bytes);
    st->next_node_id = UI_NODE_ID_ROOT + 1u;
    st->next_prov_gen = 0u;
    st->active_cbs = (uia_active_cb_t *)0;
    s_uia_phys = phys;
    s_uia_pages = pages;
    s_uia = st;

    {
        uint64_t flags;
        spin_lock_irqsave(&s_uia_lock, &flags);
        uia_id_hash_clear_locked();
        uia_live_init_locked();
        spin_unlock_irqrestore(&s_uia_lock, flags);
    }

    atomic_set(&s_uia_init_state, UIA_INIT_READY);
    klog(LOG_INFO, "UIA", "semantic tree initialized (max_nodes=%u)",
         (uint64_t)UI_ACCESS_MAX_NODES);
}

int ui_access_ready(void)
{
    return atomic_read(&s_uia_init_state) == UIA_INIT_READY;
}

#ifdef KERNEL_TESTS
static void (*s_test_upsert_hook)(void);

void ui_access_test_set_upsert_hook(void (*hook)(void))
{
    s_test_upsert_hook = hook;
}

void ui_access_test_reset(void)
{
    uint64_t flags;

    if (!ui_access_ready()) {
        ui_access_init();
        if (!ui_access_ready())
            return;
    }

    spin_lock_irqsave(&s_uia_lock, &flags);
    memset(s_uia, 0, sizeof(*s_uia));
    __atomic_store_n(&s_uia_dirty_bits, 0ULL, __ATOMIC_RELEASE);
    s_uia->next_node_id = UI_NODE_ID_ROOT + 1u;
    s_uia->next_prov_gen = 0u;
    s_uia->active_cbs = (uia_active_cb_t *)0;
    uia_id_hash_clear_locked();
    uia_live_init_locked();
    spin_unlock_irqrestore(&s_uia_lock, flags);
    atomic_set(&s_uia_rebuild_busy, 0);
}

uint32_t ui_access_test_slot_span(void)
{
    uint64_t flags;
    uint32_t span;

    if (!ui_access_ready())
        return 0u;
    spin_lock_irqsave(&s_uia_lock, &flags);
    span = s_uia->live->slot_hi;
    spin_unlock_irqrestore(&s_uia_lock, flags);
    return span;
}

uint32_t ui_access_test_provider_waiter_count(int32_t window_handle)
{
    uint64_t flags;
    uint32_t i;
    uint32_t count = 0u;

    if (!ui_access_ready())
        return 0u;

    spin_lock_irqsave(&s_uia_lock, &flags);
    for (i = 0; i < UI_ACCESS_MAX_TEXT_PROVIDERS; i++) {
        uia_text_provider_t *p = &s_uia->text_providers[i];
        if (p->active && p->window_handle == window_handle) {
            uia_drain_waiter_t *w = p->waiters;
            while (w) {
                count++;
                w = w->next;
            }
        }
    }
    spin_unlock_irqrestore(&s_uia_lock, flags);
    return count;
}
#endif

/* ---- Text-surface provider registration (with callback-safe deferred retirement) ---- */

static int uia_caller_cb_context_locked(KIRQL caller_irql, int32_t *out_innermost_slot)
{
    uint32_t cpu;
    struct thread *cur;
    uia_active_cb_t *cb;

    if (out_innermost_slot)
        *out_innermost_slot = -1;
    /* Nested interrupts (>= DISPATCH_LEVEL at entry, sampled BEFORE spin_lock_irqsave)
     * or APs never impersonate a callback thread. */
    if (caller_irql >= DISPATCH_LEVEL)
        return 0;
    cpu = smp_cpu_id();
    cur = thread_current();
    /* active_cbs is pushed LIFO at head, so the first match for (cpu, cur) is the
     * innermost executing callback; any deeper match is an outer ancestor callback. */
    for (cb = s_uia->active_cbs; cb; cb = cb->next) {
        if (cb->cpu == cpu && cb->slot >= 0 && cb->slot < (int32_t)UI_ACCESS_MAX_TEXT_PROVIDERS) {
            if (cb->thread == (struct thread *)0 || cur == cb->thread) {
                if (out_innermost_slot)
                    *out_innermost_slot = cb->slot;
                return 1;
            }
        }
    }
    return 0;
}

static int uia_can_block_wait(KIRQL caller_irql)
{
    return (smp_cpu_id() == 0u &&
            caller_irql < DISPATCH_LEVEL &&
            thread_current() != (struct thread *)0) ? 1 : 0;
}

int ui_access_register_text_provider(int32_t window_handle, uint32_t window_gen,
                                     ui_text_surface_provider_fn fn,
                                     ui_text_surface_range_fn range_fn, void *ctx)
{
    KIRQL caller_irql;
    uint64_t flags;
    uint32_t i;
    int free_slot = -1;
    int replace_slot = -1;
    int waited_to_replace = 0;

    if (!ui_access_ready())
        return UI_ACCESS_ERR_NOT_READY;
    if (window_handle < 0 || window_gen == 0u || !fn)
        return UI_ACCESS_ERR_INVALID;

    /* Registration / replacement is a passive-level thread API; reject interrupt contexts. */
    caller_irql = KeGetCurrentIrql();
    if (caller_irql >= DISPATCH_LEVEL)
        return UI_ACCESS_ERR_INVALID;

    for (;;) {
        if (wm_get_window_generation(window_handle) != window_gen)
            return UI_ACCESS_ERR_STALE_HANDLE;
        spin_lock_irqsave(&s_uia_lock, &flags);
        free_slot = -1;
        replace_slot = -1;
        for (i = 0; i < UI_ACCESS_MAX_TEXT_PROVIDERS; i++) {
            uia_text_provider_t *p = &s_uia->text_providers[i];
            if (p->active && p->window_handle == window_handle &&
                p->window_gen == window_gen) {
                replace_slot = (int)i;
                break;
            }
            if (!p->active && !p->retiring && p->in_flight == 0u && free_slot < 0)
                free_slot = (int)i;
        }
        if (replace_slot >= 0) {
            uia_text_provider_t *p = &s_uia->text_providers[replace_slot];
            if (p->in_flight > 0u) {
                int32_t innermost_slot = -1;
                int in_cb = uia_caller_cb_context_locked(caller_irql, &innermost_slot);
                /* Callback-context self-replacement: defer swap ONLY for the innermost
                 * executing callback; never mutate an outer ancestor or sibling provider. */
                if (in_cb && innermost_slot == replace_slot) {
                    /* A requested removal is final for this registration: whoever asked for it
                     * may be waiting to free the context, so the callback cannot revive it. */
                    if (p->deferred_remove) {
                        spin_unlock_irqrestore(&s_uia_lock, flags);
                        return UI_ACCESS_ERR_STALE_HANDLE;
                    }
                    p->retiring = 1u;
                    p->pending_replace = 1u;
                    p->pending_fn = fn;
                    p->pending_range_fn = range_fn;
                    p->pending_ctx = ctx;
                    p->pending_reg_gen = uia_alloc_prov_gen_locked();
                    spin_unlock_irqrestore(&s_uia_lock, flags);
                    return UI_ACCESS_OK;
                }
                /* Reject cross-provider / outer-provider blocking replacement from inside
                 * an active callback before mutating target state. */
                if (in_cb) {
                    spin_unlock_irqrestore(&s_uia_lock, flags);
                    return UI_ACCESS_ERR_INVALID;
                }
                /* A removal asked for while this waits wins; one already pending is followed by
                 * a fresh registration. */
                waited_to_replace = !p->deferred_remove;
                p->retiring = 1u;
                {
                    uia_drain_group_t group;
                    uia_drain_waiter_t waiter;
                    int can_block = uia_can_block_wait(caller_irql);

                    atomic_set(&group.remaining, 1);
                    group.use_ev = can_block ? 1u : 0u;
                    if (can_block)
                        event_init(&group.ev, "uia_prov_wait", EVENT_MANUAL_RESET, 0);
                    waiter.group = &group;
                    waiter.next = p->waiters;
                    p->waiters = &waiter;
                    spin_unlock_irqrestore(&s_uia_lock, flags);
                    if (can_block) {
                        event_wait(&group.ev);
                    } else {
                        while (atomic_read(&group.remaining) > 0)
                            __builtin_ia32_pause();
                    }
                }
                continue;
            }
            p->fn = fn;
            p->range_fn = range_fn;
            p->ctx = ctx;
            p->reg_gen = uia_alloc_prov_gen_locked();
            p->retiring = 0u;
            p->deferred_remove = 0u;
            p->pending_replace = 0u;
            spin_unlock_irqrestore(&s_uia_lock, flags);
            ui_access_mark_dirty(window_handle);
            return UI_ACCESS_OK;
        }
        if (waited_to_replace) {
            spin_unlock_irqrestore(&s_uia_lock, flags);
            return UI_ACCESS_ERR_STALE_HANDLE;
        }
        if (free_slot < 0) {
            spin_unlock_irqrestore(&s_uia_lock, flags);
            klog(LOG_WARN, "UIA", "text provider table full (wh=%d gen=%u)",
                 (int64_t)window_handle, (uint64_t)window_gen);
            return UI_ACCESS_ERR_NO_SPACE;
        }
        s_uia->text_providers[free_slot].active = 1u;
        s_uia->text_providers[free_slot].retiring = 0u;
        s_uia->text_providers[free_slot].deferred_remove = 0u;
        s_uia->text_providers[free_slot].pending_replace = 0u;
        s_uia->text_providers[free_slot].in_flight = 0u;
        s_uia->text_providers[free_slot].reg_gen = uia_alloc_prov_gen_locked();
        s_uia->text_providers[free_slot].window_handle = window_handle;
        s_uia->text_providers[free_slot].window_gen = window_gen;
        s_uia->text_providers[free_slot].fn = fn;
        s_uia->text_providers[free_slot].range_fn = range_fn;
        s_uia->text_providers[free_slot].ctx = ctx;
        spin_unlock_irqrestore(&s_uia_lock, flags);
        /* The window may have closed since the check above, its own removal finding nothing. */
        if (wm_get_window_generation(window_handle) != window_gen) {
            (void)ui_access_retire_text_provider_async(window_handle, window_gen);
            return UI_ACCESS_ERR_STALE_HANDLE;
        }
        ui_access_mark_dirty(window_handle);
        return UI_ACCESS_OK;
    }
}

int ui_access_read_text_range(ui_node_id_t node_id,
                              uint32_t start_row, uint32_t row_count,
                              char *out_buf, uint32_t out_cap,
                              uint32_t *out_len,
                              uint32_t *out_caret_row,
                              uint32_t *out_caret_col,
                              uint32_t *out_total_rows)
{
    uint64_t flags;
    int slot;
    int32_t wh = -1;
    uint32_t wgen = 0u;
    int prov_idx = -1;
    ui_text_surface_range_fn rfn = (ui_text_surface_range_fn)0;
    void *rctx = (void *)0;
    uint32_t i;
    int rc;

    uia_active_cb_t active_cb;
    uia_drain_waiter_t *wake_list;

    if (!ui_access_ready())
        return UI_ACCESS_ERR_NOT_READY;
    if (node_id == UI_NODE_ID_NONE)
        klog(LOG_WARN, "UIA", "read_text_range: invalid node id=0");
    if (!out_buf || out_cap == 0u || node_id == UI_NODE_ID_NONE)
        return UI_ACCESS_ERR_INVALID;

    spin_lock_irqsave(&s_uia_lock, &flags);
    slot = uia_find_slot_locked(node_id);
    if (slot < 0) {
        ui_node_id_t next_id = s_uia->next_node_id;
        spin_unlock_irqrestore(&s_uia_lock, flags);
        return uia_report_missing("read_text_range", node_id, next_id);
    }
    if (s_uia->live->nodes[slot].owner_kind != UI_OWNER_TEXT_SURFACE) {
        spin_unlock_irqrestore(&s_uia_lock, flags);
        return UI_ACCESS_ERR_INVALID;
    }
    wh = s_uia->live->nodes[slot].window_handle;
    wgen = s_uia->live->nodes[slot].window_gen;
    {
        uint32_t node_pgen = s_uia->live->nodes[slot].item_gen;
        int live_provider_found = 0;
        for (i = 0; i < UI_ACCESS_MAX_TEXT_PROVIDERS; i++) {
            uia_text_provider_t *p = &s_uia->text_providers[i];
            if (p->active && !p->retiring &&
                p->window_handle == wh && p->window_gen == wgen) {
                if (p->reg_gen != node_pgen) {
                    spin_unlock_irqrestore(&s_uia_lock, flags);
                    return UI_ACCESS_ERR_STALE_HANDLE;
                }
                live_provider_found = 1;
                if (p->range_fn) {
                    p->in_flight++;
                    prov_idx = (int)i;
                    rfn = p->range_fn;
                    rctx = p->ctx;
                    uia_push_active_cb_locked(&active_cb, (int32_t)i);
                }
                break;
            }
        }
        if (prov_idx < 0) {
            uint32_t total_rows;
            uint32_t effective_rows;
            uint32_t inline_off;
            uint32_t avail_rows;
            uint32_t take_rows;
            uint32_t rel_start;
            uint32_t cur_line = 0u;
            uint32_t pos = 0u;
            uint32_t needed = 0u;
            uint32_t r;
            const char *src;

            /* Never serve cached inline text after provider retirement or while unavailable. */
            if (!live_provider_found ||
                (s_uia->live->nodes[slot].states & UI_STATE_UNAVAILABLE) != 0u) {
                spin_unlock_irqrestore(&s_uia_lock, flags);
                return UI_ACCESS_ERR_NOT_FOUND;
            }
            src = s_uia->live->nodes[slot].value.text;
            total_rows = (uint32_t)s_uia->live->nodes[slot].value.int_val;
            effective_rows = (total_rows > 0u) ? total_rows : (src[0] ? 1u : 0u);
            inline_off = s_uia->live->nodes[slot].value.text_row_offset;
            if (out_caret_row) *out_caret_row = s_uia->live->nodes[slot].value.caret_row;
            if (out_caret_col) *out_caret_col = s_uia->live->nodes[slot].value.caret_col;
            if (out_total_rows) *out_total_rows = effective_rows;

            if (row_count == 0u) {
                out_buf[0] = '\0';
                if (out_len) *out_len = 0u;
                spin_unlock_irqrestore(&s_uia_lock, flags);
                return UI_ACCESS_OK;
            }
            if (start_row >= effective_rows || start_row < inline_off) {
                out_buf[0] = '\0';
                if (out_len) *out_len = 0u;
                spin_unlock_irqrestore(&s_uia_lock, flags);
                return UI_ACCESS_ERR_NOT_FOUND;
            }
            avail_rows = effective_rows - start_row;
            take_rows = (row_count < avail_rows) ? row_count : avail_rows;
            rel_start = start_row - inline_off;

            while (cur_line < rel_start) {
                if (*src == '\0') {
                    spin_unlock_irqrestore(&s_uia_lock, flags);
                    return UI_ACCESS_ERR_NOT_FOUND;
                }
                if (*src == '\n')
                    cur_line++;
                src++;
            }
            for (r = 0u; r < take_rows; r++) {
                while (*src != '\0' && *src != '\n') {
                    if (pos + 1u < out_cap)
                        out_buf[pos++] = *src;
                    needed++;
                    src++;
                }
                if (r + 1u < take_rows) {
                    if (*src != '\n') {
                        spin_unlock_irqrestore(&s_uia_lock, flags);
                        return UI_ACCESS_ERR_NOT_FOUND;
                    }
                    src++;
                    if (pos + 1u < out_cap)
                        out_buf[pos++] = '\n';
                    needed++;
                }
            }
            out_buf[pos] = '\0';
            if (needed > pos) {
                if (out_len) *out_len = needed;
                spin_unlock_irqrestore(&s_uia_lock, flags);
                return UI_ACCESS_ERR_NO_SPACE;
            }
            if (out_len) *out_len = pos;
            spin_unlock_irqrestore(&s_uia_lock, flags);
            return UI_ACCESS_OK;
        }
    }
    spin_unlock_irqrestore(&s_uia_lock, flags);

    rc = rfn(wh, wgen, start_row, row_count, out_buf, out_cap,
             out_len, out_caret_row, out_caret_col, out_total_rows, rctx);

    spin_lock_irqsave(&s_uia_lock, &flags);
    wake_list = uia_finish_provider_cb_locked(prov_idx, &active_cb);
    spin_unlock_irqrestore(&s_uia_lock, flags);
    uia_wake_drain_waiters(wake_list);
    if (rc == 0)
        return UI_ACCESS_OK;
    if (rc == UI_ACCESS_ERR_NO_SPACE)
        return UI_ACCESS_ERR_NO_SPACE;
    return UI_ACCESS_ERR_NOT_FOUND;
}

int ui_access_retire_text_provider_async(int32_t window_handle, uint32_t window_gen)
{
    uint64_t flags;
    uint32_t i;

    if (!ui_access_ready())
        return UI_ACCESS_ERR_NOT_READY;

    spin_lock_irqsave(&s_uia_lock, &flags);
    for (i = 0; i < UI_ACCESS_MAX_TEXT_PROVIDERS; i++) {
        uia_text_provider_t *p = &s_uia->text_providers[i];
        if (p->active && p->window_handle == window_handle &&
            (window_gen == 0u || p->window_gen == window_gen)) {
            p->retiring = 1u;
            p->pending_replace = 0u;
            if (p->in_flight > 0u) {
                p->deferred_remove = 1u;
            } else {
                p->active = 0u;
                p->retiring = 0u;
                p->deferred_remove = 0u;
                p->fn = (ui_text_surface_provider_fn)0;
                p->range_fn = (ui_text_surface_range_fn)0;
                p->ctx = (void *)0;
                p->reg_gen = 0u;
                ui_access_mark_dirty(window_handle);
            }
        }
    }
    spin_unlock_irqrestore(&s_uia_lock, flags);
    return UI_ACCESS_OK;
}

int ui_access_unregister_text_provider(int32_t window_handle, uint32_t window_gen)
{
    KIRQL caller_irql;
    uint64_t flags;
    uint32_t i;

    if (!ui_access_ready())
        return UI_ACCESS_ERR_NOT_READY;

    /* Sample IRQL BEFORE spin_lock_irqsave so spinlock's DISPATCH_LEVEL raise does not mask it.
     * Reject elevated IRQL BEFORE mutating any registration so synchronous teardown never
     * returns while a cross-CPU callback still holds the caller's context. */
    caller_irql = KeGetCurrentIrql();
    if (caller_irql >= DISPATCH_LEVEL) {
        klog(LOG_WARN, "UIA", "unregister text provider rejected at IRQL=%u (wh=%d)",
             (uint64_t)caller_irql, (int64_t)window_handle);
        return UI_ACCESS_ERR_INVALID;
    }

    /* Range reads acquire provider references independently of s_uia_rebuild_busy, so
     * wildcard teardown (window_gen == 0) can match multiple simultaneously in-flight
     * generations on a reused window handle. Attach one link per in-flight slot to a
     * shared completion group under the initial lock so teardown waits for ALL of them. */
    {
        uia_drain_group_t group;
        uia_drain_waiter_t links[UI_ACCESS_MAX_TEXT_PROVIDERS];
        int can_block = uia_can_block_wait(caller_irql);
        uint32_t wait_count = 0u;

        spin_lock_irqsave(&s_uia_lock, &flags);
        {
            int32_t innermost_slot = -1;
            int in_cb = uia_caller_cb_context_locked(caller_irql, &innermost_slot);
            /* Pre-scan BEFORE mutating any slot: synchronous teardown from inside an
             * active callback permits deferred self-retirement ONLY for the innermost
             * executing callback; every other matching registration (idle, in-flight on
             * another CPU, or an outer ancestor callback) is rejected unconditionally. */
            if (in_cb) {
                for (i = 0; i < UI_ACCESS_MAX_TEXT_PROVIDERS; i++) {
                    uia_text_provider_t *p = &s_uia->text_providers[i];
                    if (p->active && p->window_handle == window_handle &&
                        (window_gen == 0u || p->window_gen == window_gen) &&
                        (int32_t)i != innermost_slot) {
                        spin_unlock_irqrestore(&s_uia_lock, flags);
                        return UI_ACCESS_ERR_INVALID;
                    }
                }
            }
            for (i = 0; i < UI_ACCESS_MAX_TEXT_PROVIDERS; i++) {
                uia_text_provider_t *p = &s_uia->text_providers[i];
                if (p->active && p->window_handle == window_handle &&
                    (window_gen == 0u || p->window_gen == window_gen)) {
                    p->retiring = 1u;
                    p->pending_replace = 0u;
                    if (p->in_flight > 0u) {
                        p->deferred_remove = 1u;
                        if (!in_cb || (int32_t)i != innermost_slot) {
                            links[wait_count].group = &group;
                            links[wait_count].next = p->waiters;
                            p->waiters = &links[wait_count];
                            wait_count++;
                        }
                    } else {
                        p->active = 0u;
                        p->retiring = 0u;
                        p->deferred_remove = 0u;
                        p->fn = (ui_text_surface_provider_fn)0;
                        p->range_fn = (ui_text_surface_range_fn)0;
                        p->ctx = (void *)0;
                        p->reg_gen = 0u;
                        ui_access_mark_dirty(window_handle);
                    }
                }
            }
            if (wait_count > 0u) {
                atomic_set(&group.remaining, (int32_t)wait_count);
                group.use_ev = can_block ? 1u : 0u;
                if (can_block)
                    event_init(&group.ev, "uia_unreg_wait", EVENT_MANUAL_RESET, 0);
            }
        }
        spin_unlock_irqrestore(&s_uia_lock, flags);

        if (wait_count > 0u) {
            if (can_block) {
                event_wait(&group.ev);
            } else {
                while (atomic_read(&group.remaining) > 0)
                    __builtin_ia32_pause();
            }
        }
    }
    return UI_ACCESS_OK;
}

/* ---- Full & per-window tree rebuild ---- */

static uint32_t uia_rebuild_tree_impl(int quiet, int *out_ok)
{
    uint64_t lflags;
    int32_t foc_wh = -1;
    uint32_t foc_gen = 0u;
    uint32_t foc_rev = 0u;
    uint32_t win_count = 0u;
    uint32_t custom_count = 0u;
    int h;
    int attempt;
    uint32_t i;
    int cidx;
    int build_rc = UI_ACCESS_OK;
    ui_node_id_t preferred_focus = UI_NODE_ID_NONE;
    ui_node_id_t stage_focused_id = UI_NODE_ID_NONE;
    uint32_t out_nodes;
    uint32_t out_rev;
    uint32_t snap_publish_seq = 0u;

    if (out_ok)
        *out_ok = 0;
    if (atomic_read(&s_uia_init_state) == UIA_INIT_UNINIT)
        ui_access_init();
    if (!ui_access_ready())
        return 0u;

    if (atomic_cmpxchg(&s_uia_rebuild_busy, 0, 1) != 0) {
        /* Do not arm UIA_DIRTY_FULL_BIT on recursive provider calls (preserves
         * partial-rebuild provider isolation); genuine lifecycle retirements
         * already armed UIA_DIRTY_RETIRE_BIT before entering. */
        spin_lock_irqsave(&s_uia_lock, &lflags);
        out_nodes = s_uia->live->node_count;
        spin_unlock_irqrestore(&s_uia_lock, lflags);
        if (!quiet)
            klog(LOG_WARN, "UIA", "reentrant tree rebuild skipped");
        return out_nodes;
    }

    /* Consume pending dirty bits now that we own s_uia_rebuild_busy so mutations
     * arriving during capture re-arm cleanly without clearing an outer owner's bits. */
    (void)__atomic_exchange_n(&s_uia_dirty_bits, 0ULL, __ATOMIC_ACQ_REL);

    /* 1. Capture coherent WM focus + complete window membership + controls + text surfaces
     * OUTSIDE s_uia_lock. Validate focus_rev, ctrl_rev, ALL window slot generations (catching
     * failed captures, new windows, destroys, and handle reuse), and every window's bounds/flags.
     * If still incoherent after the final attempt, ABORT and preserve the previous revision. */
    {
        int coherent = 0;
        uint32_t pre_gens[WM_MAX_WINDOWS];
        for (attempt = 0; attempt < 3; attempt++) {
            int32_t post_foc_wh = -1;
            uint32_t post_foc_gen = 0u;
            uint32_t post_foc_rev = 0u;
            uint32_t pre_ctrl_rev = ctrl_get_revision();
            int capture_failed = 0;

            snap_publish_seq = __atomic_load_n(&s_uia->custom_publish_seq, __ATOMIC_ACQUIRE);

            win_count = 0u;
            wm_snapshot_focused_target(&foc_wh, &foc_gen, &foc_rev);
            for (h = 0; h < WM_MAX_WINDOWS; h++) {
                pre_gens[h] = wm_get_window_generation(h);
                if (pre_gens[h] == 0u)
                    continue;
                if (uia_snapshot_one_window(h, &s_uia->stage_wins[win_count]) == 0 &&
                    s_uia->stage_wins[win_count].gen == pre_gens[h]) {
                    win_count++;
                } else {
                    capture_failed = 1;
                    break;
                }
            }

            wm_snapshot_focused_target(&post_foc_wh, &post_foc_gen, &post_foc_rev);
            coherent = (!capture_failed &&
                        post_foc_wh == foc_wh && post_foc_gen == foc_gen &&
                        post_foc_rev == foc_rev &&
                        ctrl_get_revision() == pre_ctrl_rev);
            if (coherent) {
                for (h = 0; h < WM_MAX_WINDOWS; h++) {
                    if (wm_get_window_generation(h) != pre_gens[h]) {
                        coherent = 0;
                        break;
                    }
                }
            }
            if (coherent) {
                for (i = 0; i < win_count; i++) {
                    if (uia_revalidate_window_snapshot(&s_uia->stage_wins[i]) != 0) {
                        coherent = 0;
                        break;
                    }
                }
            }
            if (coherent)
                break;
        }
        if (!coherent) {
            spin_lock_irqsave(&s_uia_lock, &lflags);
            out_nodes = s_uia->live->node_count;
            out_rev = s_uia->tree_rev;
            spin_unlock_irqrestore(&s_uia_lock, lflags);
            atomic_set(&s_uia_rebuild_busy, 0);
            ui_access_mark_dirty(-1);
            if (!quiet) {
                klog(LOG_WARN, "UIA",
                     "tree rebuild aborted (incoherent snapshot after retries); preserved rev=%u",
                     (uint64_t)out_rev);
            }
            return out_nodes;
        }
    }

    /* 2. Build into the stage tree under s_uia_lock in O(N), then commit atomically. */
    spin_lock_irqsave(&s_uia_lock, &lflags);

    /* Reject an obsolete capture whose focus revision predates a newer live publication
     * (e.g. a focused custom child published on another CPU between validation and lock). */
    if (s_uia->active_foc_rev != 0u &&
        (int32_t)(foc_rev - s_uia->active_foc_rev) < 0) {
        out_nodes = s_uia->live->node_count;
        spin_unlock_irqrestore(&s_uia_lock, lflags);
        atomic_set(&s_uia_rebuild_busy, 0);
        ui_access_mark_dirty(-1);
        return out_nodes;
    }

    custom_count = uia_collect_custom_preorder_locked(s_uia->live->nodes, UI_NODE_ID_ROOT,
                                                      0, -1, win_count,
                                                      s_uia->custom_saved,
                                                      s_uia->custom_saved_meta);

    memset(s_uia->id_map_pinned, 0, sizeof(s_uia->id_map_pinned));
    for (i = 0; i < win_count; i++) {
        const uia_win_stage_t *ws = &s_uia->stage_wins[i];
        uia_pin_identity_locked(UI_OWNER_WINDOW, ws->handle, ws->gen, -1, 0u);
        if (ws->has_controls) {
            for (cidx = 0; cidx < ws->controls.count && cidx < CTRL_MAX_PER_WINDOW; cidx++) {
                const struct control *c = &ws->controls.controls[cidx];
                if (c->type != CTRL_NONE) {
                    uia_pin_identity_locked(UI_OWNER_CONTROL, ws->handle, ws->gen,
                                            c->id, c->generation);
                }
            }
        }
        if ((ws->has_text_surface || ws->text_provider_failed) && ws->text_reg_gen != 0u) {
            uia_pin_identity_locked(UI_OWNER_TEXT_SURFACE, ws->handle, ws->gen,
                                    0, ws->text_reg_gen);
        }
    }
    for (i = 0; i < custom_count; i++) {
        const ui_node_t *cn = &s_uia->custom_saved[i];
        uia_pin_identity_locked(cn->owner_kind, cn->window_handle, cn->window_gen,
                                cn->item_id, cn->item_gen);
    }

    uia_tree_reset_locked(s_uia->stage);

    for (i = 0; i < win_count; i++) {
        build_rc = uia_build_window_in_stage_locked(&s_uia->stage_wins[i],
                                                    foc_wh, foc_gen, foc_rev,
                                                    &preferred_focus);
        if (build_rc != UI_ACCESS_OK)
            break;
    }

    if (build_rc == UI_ACCESS_OK) {
        build_rc = uia_reattach_custom_list_in_stage_locked(s_uia->custom_saved,
                                                            s_uia->custom_saved_meta,
                                                            custom_count, snap_publish_seq);
    }

    if (build_rc == UI_ACCESS_OK) {
        uia_reconcile_global_focus_in(s_uia->stage->nodes, foc_wh, foc_gen,
                                      preferred_focus, &stage_focused_id);
        uia_publish_stage_locked();
        s_uia->focused_node_id = stage_focused_id;
        s_uia->active_foc_wh = foc_wh;
        s_uia->active_foc_gen = foc_gen;
        s_uia->active_foc_rev = foc_rev;
        s_uia->tree_rev++;
    }

    /* Rebuild-scoped pins always clear at transaction end. */
    memset(s_uia->id_map_pinned, 0, sizeof(s_uia->id_map_pinned));
    out_nodes = s_uia->live->node_count;
    out_rev = s_uia->tree_rev;
    spin_unlock_irqrestore(&s_uia_lock, lflags);
    atomic_set(&s_uia_rebuild_busy, 0);

    if (build_rc != UI_ACCESS_OK) {
        /* Preserve pending work so freeing capacity later recovers via dirty flush. */
        ui_access_mark_dirty(-1);
        if (!quiet) {
            klog(LOG_WARN, "UIA", "tree rebuild aborted (pool exhausted); preserved rev=%u nodes=%u",
                 (uint64_t)out_rev, (uint64_t)out_nodes);
        }
    } else {
        if (out_ok)
            *out_ok = 1;
        if (!quiet) {
            klog(LOG_INFO, "UIA", "tree rebuild nodes=%u rev=%u",
                 (uint64_t)out_nodes, (uint64_t)out_rev);
        }
    }
    return out_nodes;
}

uint32_t ui_access_rebuild_tree(void)
{
    int ok = 0;
    uint32_t n = uia_rebuild_tree_impl(0, &ok);
    if (ok && (__atomic_load_n(&s_uia_dirty_bits, __ATOMIC_ACQUIRE) & UIA_DIRTY_RETIRE_BIT) != 0ULL) {
        ui_access_flush_dirty_quiet();
        n = ui_access_get_node_count();
    }
    return n;
}

uint32_t ui_access_rebuild_tree_quiet(void)
{
    int ok = 0;
    uint32_t n = uia_rebuild_tree_impl(1, &ok);
    if (ok && (__atomic_load_n(&s_uia_dirty_bits, __ATOMIC_ACQUIRE) & UIA_DIRTY_RETIRE_BIT) != 0ULL) {
        ui_access_flush_dirty_quiet();
        n = ui_access_get_node_count();
    }
    return n;
}

/* Whether the focused window is already published as it was just captured, so refreshing
 * another window (a busy background terminal) leaves its subtree alone. A pending dirty mark
 * covers what the revisions below do not: its caption, metadata and text provider. */
static int uia_dest_unchanged_locked(const uia_win_stage_t *ws, uint32_t foc_rev)
{
    int wslot = uia_find_window_slot_in(s_uia->live->nodes, ws->handle, ws->gen);
    const uia_custom_meta_t *m;
    const ui_node_t *n;
    uint32_t ow = ws->w;
    uint32_t oh = ws->h;

    if ((__atomic_load_n(&s_uia_dirty_bits, __ATOMIC_ACQUIRE) &
         (UIA_DIRTY_FULL_BIT | (1ULL << (uint32_t)ws->handle))) != 0ULL)
        return 0;
    if (wslot < 0 || s_uia->active_foc_wh != ws->handle ||
        s_uia->active_foc_gen != ws->gen || s_uia->active_foc_rev != foc_rev)
        return 0;
    if (ws->flags & WM_FLAG_DECORATED) {
        ow += 2u * WM_BORDER_WIDTH;
        oh += WM_TITLEBAR_HEIGHT + WM_BORDER_WIDTH;
    }
    m = &s_uia->live->meta[wslot];
    n = &s_uia->live->nodes[wslot];
    return (m->win_ctrl_rev == ws->ctrl_rev && m->win_flags == ws->flags &&
            m->ctrl_focus_claim_rev == ws->ctrl_focus_claim_rev &&
            n->x == ws->x && n->y == ws->y && n->w == ow && n->h == oh) ? 1 : 0;
}

static uint32_t uia_rebuild_window_impl(int32_t window_handle, int quiet, int *out_ok)
{
    uint64_t lflags;
    int32_t foc_wh = -1;
    uint32_t foc_gen = 0u;
    uint32_t foc_rev = 0u;
    int has_live_win = 0;
    uint32_t custom_count = 0u;
    uint32_t i;
    int cidx;
    int old_wslot = -1;
    int build_rc = UI_ACCESS_OK;
    ui_node_id_t preferred_focus = UI_NODE_ID_NONE;
    ui_node_id_t stage_focused_id = UI_NODE_ID_NONE;
    uint32_t out_nodes;
    uint32_t out_rev;
    uint32_t snap_publish_seq = 0u;

    if (out_ok)
        *out_ok = 0;
    if (window_handle < 0)
        return uia_rebuild_tree_impl(quiet, out_ok);

    if (atomic_read(&s_uia_init_state) == UIA_INIT_UNINIT)
        ui_access_init();
    if (!ui_access_ready())
        return 0u;

    if (atomic_cmpxchg(&s_uia_rebuild_busy, 0, 1) != 0) {
        spin_lock_irqsave(&s_uia_lock, &lflags);
        out_nodes = s_uia->live->node_count;
        spin_unlock_irqrestore(&s_uia_lock, lflags);
        if (!quiet) {
            klog(LOG_WARN, "UIA", "reentrant window rebuild skipped (wh=%d)",
                 (int64_t)window_handle);
        }
        return out_nodes;
    }

    if (window_handle >= 0 && window_handle < WM_MAX_WINDOWS) {
        (void)__atomic_and_fetch(&s_uia_dirty_bits, ~(1ULL << (uint32_t)window_handle),
                                 __ATOMIC_ACQ_REL);
    }

    /* 1. Capture ONLY target window + current WM focus OUTSIDE s_uia_lock with bounded
     * 3-attempt coherence validation (aborting on final mismatch). Unrelated windows'
     * text providers are NEVER invoked; if focus transferred to another window B, capture
     * B's WM rect/flags + read-only controls into stage_wins[1] so we can rebuild B's
     * window/controls/cached-text-surface transactionally through the shared builder. */
    {
        int attempt;
        int coherent = 0;
        int has_dest_win = 0;
        uint32_t dest_custom_count = 0u;
        int dest_has_saved_text = 0;
        int32_t old_dest_x = 0, old_dest_y = 0;
        uint32_t old_dest_w = 0u, old_dest_h = 0u;
        uia_win_stage_t *dest_ws = &s_uia->stage_wins[1];

        for (attempt = 0; attempt < 3; attempt++) {
            int32_t post_foc_wh = -1;
            uint32_t post_foc_gen = 0u;
            uint32_t post_foc_rev = 0u;
            uint32_t pre_wgen = wm_get_window_generation(window_handle);
            uint32_t pre_win_ctrl_rev = ctrl_get_window_revision(window_handle, pre_wgen);
            uint32_t pre_dest_ctrl_rev = 0u;
            int capture_failed = 0;

            snap_publish_seq = __atomic_load_n(&s_uia->custom_publish_seq, __ATOMIC_ACQUIRE);

            has_live_win = 0;
            has_dest_win = 0;
            memset(dest_ws, 0, sizeof(*dest_ws));
            wm_snapshot_focused_target(&foc_wh, &foc_gen, &foc_rev);
            if (pre_wgen != 0u) {
                if (uia_snapshot_one_window(window_handle, &s_uia->stage_wins[0]) == 0 &&
                    s_uia->stage_wins[0].gen == pre_wgen) {
                    has_live_win = 1;
                } else {
                    capture_failed = 1;
                }
            }

            if (!capture_failed && foc_wh >= 0 && foc_wh != window_handle && foc_gen != 0u) {
                wm_window_snapshot_t dsnap;
                pre_dest_ctrl_rev = ctrl_get_window_revision(foc_wh, foc_gen);
                if (wm_snapshot_window(foc_wh, foc_gen, &dsnap) == 0) {
                    dest_ws->handle = foc_wh;
                    dest_ws->gen = dsnap.generation;
                    dest_ws->x = dsnap.x;
                    dest_ws->y = dsnap.y;
                    dest_ws->w = dsnap.width;
                    dest_ws->h = dsnap.height;
                    dest_ws->flags = dsnap.flags;
                    uia_str_copy(dest_ws->title, dsnap.title, WM_TITLE_MAX);
                    uia_str_copy(dest_ws->accessible_desc, dsnap.accessible_desc,
                                 WM_ACCESSIBLE_DESC_MAX);
                    uia_str_copy(dest_ws->inventory_id, dsnap.inventory_id,
                                 WM_INVENTORY_ID_MAX);
                    if (ctrl_snapshot_window(foc_wh, foc_gen, &dest_ws->controls) == 0)
                        dest_ws->has_controls = 1;
                    dest_ws->ctrl_rev = pre_dest_ctrl_rev;
                    dest_ws->ctrl_focus_claim_rev =
                        ctrl_get_window_focus_claim_rev(foc_wh, foc_gen);
                    has_dest_win = 1;
                } else {
                    capture_failed = 1;
                }
            }

            wm_snapshot_focused_target(&post_foc_wh, &post_foc_gen, &post_foc_rev);
            coherent = (!capture_failed &&
                        post_foc_wh == foc_wh && post_foc_gen == foc_gen &&
                        post_foc_rev == foc_rev &&
                        ctrl_get_window_revision(window_handle, pre_wgen) == pre_win_ctrl_rev &&
                        (!has_dest_win ||
                         ctrl_get_window_revision(foc_wh, foc_gen) == pre_dest_ctrl_rev));
            if (coherent && has_live_win) {
                if (uia_revalidate_window_snapshot(&s_uia->stage_wins[0]) != 0)
                    coherent = 0;
            } else if (coherent && !has_live_win) {
                if (wm_get_window_generation(window_handle) != 0u)
                    coherent = 0;
            }
            if (coherent && has_dest_win) {
                if (uia_revalidate_window_snapshot(dest_ws) != 0)
                    coherent = 0;
            }
            if (coherent)
                break;
        }
        if (!coherent) {
            spin_lock_irqsave(&s_uia_lock, &lflags);
            out_nodes = s_uia->live->node_count;
            out_rev = s_uia->tree_rev;
            spin_unlock_irqrestore(&s_uia_lock, lflags);
            atomic_set(&s_uia_rebuild_busy, 0);
            ui_access_mark_dirty(window_handle);
            if (!quiet) {
                klog(LOG_WARN, "UIA",
                     "window rebuild aborted (wh=%d incoherent after retries); preserved rev=%u",
                     (int64_t)window_handle, (uint64_t)out_rev);
            }
            return out_nodes;
        }

        /* 2. Clone the live tree to the stage tree, replace target window A's subtree (and
         *    reconcile focused destination window B via the shared builder without invoking
         *    B's text provider), then commit atomically. */
        spin_lock_irqsave(&s_uia_lock, &lflags);

        if (s_uia->active_foc_rev != 0u &&
            (int32_t)(foc_rev - s_uia->active_foc_rev) < 0) {
            out_nodes = s_uia->live->node_count;
            spin_unlock_irqrestore(&s_uia_lock, lflags);
            atomic_set(&s_uia_rebuild_busy, 0);
            ui_access_mark_dirty(window_handle);
            return out_nodes;
        }

        uia_clone_live_to_stage_locked();
        preferred_focus = s_uia->focused_node_id;
        if (has_dest_win && uia_dest_unchanged_locked(dest_ws, foc_rev))
            has_dest_win = 0;

        if (window_handle >= 0 && window_handle < WM_MAX_WINDOWS) {
            int16_t ws_idx = s_uia->stage->win_slot[window_handle];
            if (ws_idx >= 0 && s_uia->stage->nodes[ws_idx].active &&
                s_uia->stage->nodes[ws_idx].owner_kind == UI_OWNER_WINDOW &&
                s_uia->stage->nodes[ws_idx].window_handle == window_handle) {
                old_wslot = (int)ws_idx;
            }
        }

        if (has_live_win && old_wslot >= 0) {
            custom_count = uia_collect_custom_preorder_locked(
                s_uia->live->nodes, s_uia->stage->nodes[old_wslot].id, 1, window_handle, 1u,
                s_uia->custom_saved, s_uia->custom_saved_meta);
        }

        /* Find any existing window slot for destination B in O(1) via stage_win_slot,
         * save its validated cached text surface and custom descendants directly. */
        {
            int old_dest_wslot = -1;
            if (has_dest_win) {
                if (foc_wh >= 0 && foc_wh < WM_MAX_WINDOWS) {
                    int16_t ds_idx = s_uia->stage->win_slot[foc_wh];
                    if (ds_idx >= 0 && s_uia->stage->nodes[ds_idx].active &&
                        s_uia->stage->nodes[ds_idx].owner_kind == UI_OWNER_WINDOW &&
                        s_uia->stage->nodes[ds_idx].window_handle == foc_wh) {
                        old_dest_wslot = (int)ds_idx;
                    }
                }
                if (old_dest_wslot >= 0 &&
                    s_uia->stage->nodes[old_dest_wslot].window_gen == foc_gen) {
                    old_dest_x = s_uia->stage->nodes[old_dest_wslot].x;
                    old_dest_y = s_uia->stage->nodes[old_dest_wslot].y;
                    old_dest_w = s_uia->stage->nodes[old_dest_wslot].w;
                    old_dest_h = s_uia->stage->nodes[old_dest_wslot].h;
                    dest_custom_count = uia_collect_custom_preorder_locked(
                        s_uia->live->nodes, s_uia->stage->nodes[old_dest_wslot].id, 1, foc_wh, 2u,
                        s_uia->dest_custom_saved, s_uia->dest_custom_saved_meta);
                    /* Preserve B's cached text surface by inspecting B's direct children via O(1)
                     * slot lookups (never scanning all 1,280 nodes). */
                    {
                        ui_node_id_t ch = s_uia->live->nodes[old_dest_wslot].first_child_id;
                        uint32_t guard = 0u;
                        while (ch != UI_NODE_ID_NONE && guard < UI_ACCESS_MAX_NODES) {
                            int cs = uia_find_slot_locked(ch);
                            const ui_node_t *tn;
                            if (cs < 0)
                                break;
                            tn = &s_uia->live->nodes[cs];
                            if (tn->owner_kind == UI_OWNER_TEXT_SURFACE &&
                                tn->window_handle == foc_wh &&
                                tn->window_gen == foc_gen &&
                                uia_provider_still_matches_locked(foc_wh, foc_gen, tn->item_gen)) {
                                s_uia->dest_saved_text_surf = *tn;
                                dest_has_saved_text = 1;
                                break;
                            }
                            ch = tn->next_sibling_id;
                            guard++;
                        }
                    }
                }
            }

            /* Pin A and B surviving identities in O(1); untouched windows are already
             * protected from reclamation by the live hash. */
            memset(s_uia->id_map_pinned, 0, sizeof(s_uia->id_map_pinned));
            if (has_live_win) {
                const uia_win_stage_t *ws = &s_uia->stage_wins[0];
                uia_pin_identity_locked(UI_OWNER_WINDOW, ws->handle, ws->gen, -1, 0u);
                if (ws->has_controls) {
                    for (cidx = 0; cidx < ws->controls.count && cidx < CTRL_MAX_PER_WINDOW; cidx++) {
                        const struct control *c = &ws->controls.controls[cidx];
                        if (c->type != CTRL_NONE) {
                            uia_pin_identity_locked(UI_OWNER_CONTROL, ws->handle, ws->gen,
                                                    c->id, c->generation);
                        }
                    }
                }
                if ((ws->has_text_surface || ws->text_provider_failed) && ws->text_reg_gen != 0u) {
                    uia_pin_identity_locked(UI_OWNER_TEXT_SURFACE, ws->handle, ws->gen,
                                            0, ws->text_reg_gen);
                }
                for (i = 0; i < custom_count; i++) {
                    const ui_node_t *cn = &s_uia->custom_saved[i];
                    uia_pin_identity_locked(cn->owner_kind, cn->window_handle, cn->window_gen,
                                            cn->item_id, cn->item_gen);
                }
            }
            if (has_dest_win) {
                uia_pin_identity_locked(UI_OWNER_WINDOW, dest_ws->handle, dest_ws->gen, -1, 0u);
                if (dest_ws->has_controls) {
                    for (cidx = 0; cidx < dest_ws->controls.count && cidx < CTRL_MAX_PER_WINDOW; cidx++) {
                        const struct control *c = &dest_ws->controls.controls[cidx];
                        if (c->type != CTRL_NONE) {
                            uia_pin_identity_locked(UI_OWNER_CONTROL, dest_ws->handle, dest_ws->gen,
                                                    c->id, c->generation);
                        }
                    }
                }
                if (dest_has_saved_text) {
                    uia_pin_identity_locked(UI_OWNER_TEXT_SURFACE, foc_wh, foc_gen,
                                            0, s_uia->dest_saved_text_surf.item_gen);
                }
                for (i = 0; i < dest_custom_count; i++) {
                    const ui_node_t *cn = &s_uia->dest_custom_saved[i];
                    uia_pin_identity_locked(cn->owner_kind, cn->window_handle, cn->window_gen,
                                            cn->item_id, cn->item_gen);
                }
            }

            /* Release both A's old slots and B's old slots BEFORE rebuilding either subtree.
             * Stage hash, tail slots, and window-slot index are maintained incrementally above. */
            if (old_wslot >= 0) {
                ui_node_id_t old_wid = s_uia->stage->nodes[old_wslot].id;
                uia_detach_from_parent_in(s_uia->stage->nodes, old_wslot);
                uia_deactivate_subtree_in(s_uia->stage->nodes, &s_uia->stage->node_count, old_wid);
            }
            if (old_dest_wslot >= 0) {
                ui_node_id_t old_dwid = s_uia->stage->nodes[old_dest_wslot].id;
                uia_detach_from_parent_in(s_uia->stage->nodes, old_dest_wslot);
                uia_deactivate_subtree_in(s_uia->stage->nodes, &s_uia->stage->node_count, old_dwid);
            }
        }

        /* Rebuild destination window B via the shared builder (reconciling actions, bounds,
         * all controls, cached validated text surface visibility, and custom descendants). */
        if (has_dest_win) {
            preferred_focus = UI_NODE_ID_NONE;
            build_rc = uia_build_window_in_stage_locked(dest_ws, foc_wh, foc_gen, foc_rev,
                                                        &preferred_focus);
            if (build_rc == UI_ACCESS_OK && dest_has_saved_text) {
                int dwslot = uia_find_window_slot_in(s_uia->stage->nodes, foc_wh, foc_gen);
                if (dwslot >= 0) {
                    int tslot = uia_alloc_slot_in(s_uia->stage->nodes);
                    if (tslot < 0) {
                        build_rc = UI_ACCESS_ERR_NO_SPACE;
                    } else {
                        ui_node_t *tn = &s_uia->stage->nodes[tslot];
                        int dvis = ((dest_ws->flags & WM_FLAG_VISIBLE) &&
                                    !(dest_ws->flags & WM_FLAG_MINIMIZED));
                        uint32_t new_dw = (dest_ws->flags & WM_FLAG_DECORATED)
                                              ? (dest_ws->w + 2u * WM_BORDER_WIDTH) : dest_ws->w;
                        uint32_t new_dh = (dest_ws->flags & WM_FLAG_DECORATED)
                                              ? (dest_ws->h + WM_TITLEBAR_HEIGHT + WM_BORDER_WIDTH)
                                              : dest_ws->h;
                        *tn = s_uia->dest_saved_text_surf;
                        tn->first_child_id = UI_NODE_ID_NONE;
                        tn->next_sibling_id = UI_NODE_ID_NONE;
                        tn->prev_sibling_id = UI_NODE_ID_NONE;
                        tn->child_count = 0u;
                        tn->sibling_index = 0u;
                        /* Translate cached screen origin on move; mark unavailable on resize. */
                        tn->x += (dest_ws->x - old_dest_x);
                        tn->y += (dest_ws->y - old_dest_y);
                        if (new_dw != old_dest_w || new_dh != old_dest_h) {
                            tn->states &= ~(UI_STATE_VISIBLE | UI_STATE_FOCUSED);
                            tn->states |= UI_STATE_UNAVAILABLE | UI_STATE_OFFSCREEN;
                        } else if (!(tn->states & UI_STATE_UNAVAILABLE)) {
                            if (dvis) {
                                tn->states |= UI_STATE_VISIBLE;
                                tn->states &= ~UI_STATE_OFFSCREEN;
                            } else {
                                tn->states &= ~UI_STATE_VISIBLE;
                                tn->states |= UI_STATE_OFFSCREEN;
                            }
                        }
                        tn->focus_rev = foc_rev;
                        tn->active = 1;
                        s_uia->stage->node_count++;
                        uia_stage_attach_child_locked(dwslot, tslot);
                        /* If B had no focused control, prefer its visible text surface over window. */
                        if (dvis && !(tn->states & UI_STATE_UNAVAILABLE) &&
                            preferred_focus == s_uia->stage->nodes[dwslot].id) {
                            preferred_focus = tn->id;
                        }
                    }
                }
            }
            if (build_rc == UI_ACCESS_OK && dest_custom_count > 0u) {
                build_rc = uia_reattach_custom_list_in_stage_locked(s_uia->dest_custom_saved,
                                                                    s_uia->dest_custom_saved_meta,
                                                                    dest_custom_count,
                                                                    snap_publish_seq);
            }
        }
    }

    if (build_rc == UI_ACCESS_OK && has_live_win) {
        build_rc = uia_build_window_in_stage_locked(&s_uia->stage_wins[0],
                                                    foc_wh, foc_gen, foc_rev,
                                                    &preferred_focus);
        if (build_rc == UI_ACCESS_OK) {
            build_rc = uia_reattach_custom_list_in_stage_locked(s_uia->custom_saved,
                                                                s_uia->custom_saved_meta,
                                                                custom_count, snap_publish_seq);
        }
    }

    if (build_rc == UI_ACCESS_OK) {
        uia_reconcile_global_focus_in(s_uia->stage->nodes, foc_wh, foc_gen,
                                      preferred_focus, &stage_focused_id);
        uia_publish_stage_locked();
        s_uia->focused_node_id = stage_focused_id;
        s_uia->active_foc_wh = foc_wh;
        s_uia->active_foc_gen = foc_gen;
        s_uia->active_foc_rev = foc_rev;
        s_uia->tree_rev++;
    }

    memset(s_uia->id_map_pinned, 0, sizeof(s_uia->id_map_pinned));
    out_nodes = s_uia->live->node_count;
    out_rev = s_uia->tree_rev;
    spin_unlock_irqrestore(&s_uia_lock, lflags);
    atomic_set(&s_uia_rebuild_busy, 0);

    if (build_rc != UI_ACCESS_OK) {
        ui_access_mark_dirty(window_handle);
        if (!quiet) {
            klog(LOG_WARN, "UIA", "window rebuild aborted (wh=%d pool exhausted); preserved rev=%u",
                 (int64_t)window_handle, (uint64_t)out_rev);
        }
    } else if (out_ok) {
        *out_ok = 1;
    }
    return out_nodes;
}

uint32_t ui_access_rebuild_window(int32_t window_handle)
{
    int ok = 0;
    uint32_t n = uia_rebuild_window_impl(window_handle, 0, &ok);
    if (ok && (__atomic_load_n(&s_uia_dirty_bits, __ATOMIC_ACQUIRE) & UIA_DIRTY_RETIRE_BIT) != 0ULL) {
        ui_access_flush_dirty_quiet();
        n = ui_access_get_node_count();
    }
    return n;
}

void ui_access_flush_dirty_quiet(void)
{
    int iter;
    /* Single acquire load fast path: zero atomic RMW or lock traffic on clean frames. */
    if (__atomic_load_n(&s_uia_dirty_bits, __ATOMIC_ACQUIRE) == 0ULL)
        return;
    if (!ui_access_ready())
        return;
    for (iter = 0; iter < 2; iter++) {
        uint64_t bits = __atomic_load_n(&s_uia_dirty_bits, __ATOMIC_ACQUIRE);
        uint32_t mask;
        int ok = 0;
        if (bits == 0ULL)
            return;
        mask = (uint32_t)(bits & 0xFFFFFFFFULL);
        if ((bits & (UIA_DIRTY_FULL_BIT | UIA_DIRTY_RETIRE_BIT)) != 0ULL ||
            (mask & (mask - 1u)) != 0u) {
            (void)uia_rebuild_tree_impl(1, &ok);
        } else {
            int32_t wh = 0;
            while (wh < WM_MAX_WINDOWS && ((mask >> (uint32_t)wh) & 1u) == 0u)
                wh++;
            if (wh < WM_MAX_WINDOWS)
                (void)uia_rebuild_window_impl(wh, 1, &ok);
            else
                (void)uia_rebuild_tree_impl(1, &ok);
        }
        /* Stop immediately on busy/aborted rebuild so pending bits stay armed
         * for the owning rebuild or next capacity-freeing flush. */
        if (!ok)
            return;
        if (__atomic_load_n(&s_uia_dirty_bits, __ATOMIC_ACQUIRE) == 0ULL)
            return;
    }
}

#define UIA_IDLE_FLUSH_NS 16000000ULL    /* one 60 Hz frame */

void ui_access_flush_dirty_idle(uint64_t now_ns)
{
    if (__atomic_load_n(&s_uia_dirty_bits, __ATOMIC_ACQUIRE) == 0ULL || !ui_access_ready())
        return;
    /* Only the compositor thread reads or writes the timestamp. */
    if (s_uia->idle_flush_ns != 0ULL && now_ns - s_uia->idle_flush_ns < UIA_IDLE_FLUSH_NS)
        return;
    s_uia->idle_flush_ns = now_ns;
    ui_access_flush_dirty_quiet();
}

uint32_t ui_access_test_window_builds(void)
{
    return ui_access_ready() ? __atomic_load_n(&s_uia->window_builds, __ATOMIC_RELAXED) : 0u;
}

/* ---- Node lookup & traversal ---- */

int ui_access_get_node(ui_node_id_t id, ui_node_t *out)
{
    uint64_t flags;
    int slot;
    ui_node_id_t next_id;

    if (!ui_access_ready())
        return UI_ACCESS_ERR_NOT_READY;
    if (!out || id == UI_NODE_ID_NONE) {
        klog(LOG_WARN, "UIA", "invalid node lookup id=%u", (uint64_t)id);
        return UI_ACCESS_ERR_INVALID;
    }

    spin_lock_irqsave(&s_uia_lock, &flags);
    slot = uia_find_slot_locked(id);
    if (slot >= 0) {
        *out = s_uia->live->nodes[slot];
        spin_unlock_irqrestore(&s_uia_lock, flags);
        return UI_ACCESS_OK;
    }
    next_id = s_uia->next_node_id;
    spin_unlock_irqrestore(&s_uia_lock, flags);

    return uia_report_missing("get_node", id, next_id);
}

ui_node_id_t ui_access_get_root_id(void)
{
    return ui_access_ready() ? UI_NODE_ID_ROOT : UI_NODE_ID_NONE;
}

int ui_access_get_children_ids(ui_node_id_t parent_id, ui_node_id_t *out_ids,
                               uint32_t max_ids, uint32_t *out_count)
{
    uint64_t flags;
    int pslot;
    ui_node_id_t cur;
    uint32_t count = 0;
    uint32_t guard = 0;
    ui_node_id_t next_id;

    if (!ui_access_ready())
        return UI_ACCESS_ERR_NOT_READY;
    if (parent_id == UI_NODE_ID_NONE)
        klog(LOG_WARN, "UIA", "get_children_ids: invalid node id=0");
    if (parent_id == UI_NODE_ID_NONE || !out_count || (max_ids > 0u && !out_ids))
        return UI_ACCESS_ERR_INVALID;

    spin_lock_irqsave(&s_uia_lock, &flags);
    pslot = uia_find_slot_locked(parent_id);
    if (pslot < 0) {
        next_id = s_uia->next_node_id;
        spin_unlock_irqrestore(&s_uia_lock, flags);
        return uia_report_missing("get_children_ids", parent_id, next_id);
    }

    cur = s_uia->live->nodes[pslot].first_child_id;
    while (cur != UI_NODE_ID_NONE && guard < UI_ACCESS_MAX_NODES) {
        int cs = uia_find_slot_locked(cur);
        if (cs < 0)
            break;
        if (count < max_ids)
            out_ids[count] = cur;
        count++;
        cur = s_uia->live->nodes[cs].next_sibling_id;
        guard++;
    }
    spin_unlock_irqrestore(&s_uia_lock, flags);

    *out_count = count;
    return UI_ACCESS_OK;
}

ui_node_id_t ui_access_find_window_node(int32_t window_handle, uint32_t window_gen)
{
    uint64_t flags;
    uint32_t i;

    if (!ui_access_ready() || window_handle < 0)
        return UI_NODE_ID_NONE;

    spin_lock_irqsave(&s_uia_lock, &flags);
    for (i = 0; i < s_uia->live->slot_hi; i++) {
        const ui_node_t *n = &s_uia->live->nodes[i];
        if (n->active &&
            n->owner_kind == UI_OWNER_WINDOW &&
            n->window_handle == window_handle &&
            (window_gen == 0u || n->window_gen == window_gen)) {
            ui_node_id_t id = n->id;
            spin_unlock_irqrestore(&s_uia_lock, flags);
            return id;
        }
    }
    spin_unlock_irqrestore(&s_uia_lock, flags);
    return UI_NODE_ID_NONE;
}

ui_node_id_t ui_access_find_control_node(int32_t window_handle, uint32_t window_gen,
                                         int32_t ctrl_id, uint32_t ctrl_gen)
{
    uint64_t flags;
    uint32_t i;

    if (!ui_access_ready() || window_handle < 0 || ctrl_id < 0)
        return UI_NODE_ID_NONE;

    spin_lock_irqsave(&s_uia_lock, &flags);
    for (i = 0; i < s_uia->live->slot_hi; i++) {
        const ui_node_t *n = &s_uia->live->nodes[i];
        if (n->active &&
            n->owner_kind == UI_OWNER_CONTROL &&
            n->window_handle == window_handle &&
            (window_gen == 0u || n->window_gen == window_gen) &&
            n->item_id == ctrl_id &&
            (ctrl_gen == 0u || n->item_gen == ctrl_gen)) {
            ui_node_id_t id = n->id;
            spin_unlock_irqrestore(&s_uia_lock, flags);
            return id;
        }
    }
    spin_unlock_irqrestore(&s_uia_lock, flags);
    return UI_NODE_ID_NONE;
}

ui_node_id_t ui_access_find_text_surface_node(int32_t window_handle, uint32_t window_gen)
{
    uint64_t flags;
    uint32_t i;

    if (!ui_access_ready() || window_handle < 0)
        return UI_NODE_ID_NONE;

    spin_lock_irqsave(&s_uia_lock, &flags);
    for (i = 0; i < s_uia->live->slot_hi; i++) {
        const ui_node_t *n = &s_uia->live->nodes[i];
        if (n->active &&
            n->owner_kind == UI_OWNER_TEXT_SURFACE &&
            n->window_handle == window_handle &&
            (window_gen == 0u || n->window_gen == window_gen)) {
            ui_node_id_t id = n->id;
            spin_unlock_irqrestore(&s_uia_lock, flags);
            return id;
        }
    }
    spin_unlock_irqrestore(&s_uia_lock, flags);
    return UI_NODE_ID_NONE;
}

ui_node_id_t ui_access_get_focused_node_id(void)
{
    uint64_t flags;
    ui_node_id_t id;

    if (!ui_access_ready())
        return UI_NODE_ID_NONE;

    spin_lock_irqsave(&s_uia_lock, &flags);
    id = s_uia->focused_node_id;
    spin_unlock_irqrestore(&s_uia_lock, flags);
    return id;
}

uint32_t ui_access_get_tree_revision(void)
{
    uint64_t flags;
    uint32_t rev;

    if (!ui_access_ready())
        return 0u;

    spin_lock_irqsave(&s_uia_lock, &flags);
    rev = s_uia->tree_rev;
    spin_unlock_irqrestore(&s_uia_lock, flags);
    return rev;
}

uint32_t ui_access_get_node_count(void)
{
    uint64_t flags;
    uint32_t cnt;

    if (!ui_access_ready())
        return 0u;

    spin_lock_irqsave(&s_uia_lock, &flags);
    cnt = s_uia->live->node_count;
    spin_unlock_irqrestore(&s_uia_lock, flags);
    return cnt;
}

uint32_t ui_access_snapshot_all(ui_node_t *out_nodes, uint32_t max_nodes,
                                uint32_t *out_rev)
{
    uint64_t flags;
    uint32_t copied = 0;
    uint32_t i;

    if (!ui_access_ready()) {
        if (out_rev)
            *out_rev = 0u;
        return 0u;
    }

    spin_lock_irqsave(&s_uia_lock, &flags);
    if (out_rev)
        *out_rev = s_uia->tree_rev;
    if (out_nodes && max_nodes > 0u) {
        for (i = 0; i < s_uia->live->slot_hi && copied < max_nodes; i++) {
            if (s_uia->live->nodes[i].active)
                out_nodes[copied++] = s_uia->live->nodes[i];
        }
    }
    spin_unlock_irqrestore(&s_uia_lock, flags);
    return copied;
}

/* ---- Custom / subtree node management ---- */

#define UIA_FOCUS_GATE_STATES (UI_STATE_VISIBLE | UI_STATE_ENABLED | UI_STATE_OFFSCREEN | \
                               UI_STATE_UNAVAILABLE | UI_STATE_MINIMIZED)

int ui_access_upsert_node(const ui_node_desc_t *desc, ui_node_id_t *out_id)
{
    uint64_t flags;
    int32_t foc_wh = -1;
    uint32_t foc_gen = 0u;
    uint32_t foc_rev = 0u;
    int pslot;
    int32_t owner_wh = -1;
    uint32_t owner_gen = 0u;
    int has_owner_win;
    uia_custom_meta_t cmeta;
    ui_node_id_t id;
    int slot;
    int was_existing = 0;
    int reparented = 0;
    ui_state_t prev_gate = UI_STATE_NONE;
    ui_node_id_t *declared;
    ui_node_t *n;
    ui_node_id_t preferred_focus;

    if (!ui_access_ready())
        return UI_ACCESS_ERR_NOT_READY;
    if (!desc || desc->parent_id == UI_NODE_ID_NONE ||
        !ui_access_inventory_id_fits(desc->inventory_id) ||
        desc->role <= UI_ROLE_NONE || desc->role >= UI_ROLE_COUNT ||
        (desc->owner_kind != UI_OWNER_NONE && desc->owner_kind != UI_OWNER_CUSTOM)) {
        klog(LOG_WARN, "UIA", "upsert rejected: invalid descriptor");
        return UI_ACCESS_ERR_INVALID;
    }

    /* Capture live owning window geometry & per-window focus claim rev ONCE outside
     * s_uia_lock using an atomic wm_snapshot_window() copy so post-move/post-resize
     * upserts bind to the descriptor's coherent WM geometry without tearing or rebinding.
     * Recording pub_seq_before guarantees an older parent sample can never invalidate a
     * descendant published concurrently after this snapshot. */
    uint32_t pub_seq_before = __atomic_load_n(&s_uia->custom_publish_seq, __ATOMIC_ACQUIRE);
    uint32_t epoch_before = __atomic_load_n(&s_uia->publish_epoch, __ATOMIC_ACQUIRE);
    int32_t shift_x = 0;
    int32_t shift_y = 0;
    int stale_size = 0;
    memset(&cmeta, 0, sizeof(cmeta));
    cmeta.declared_visible = (desc->states & UI_STATE_VISIBLE) ? 1u : 0u;
    cmeta.declared_unavailable = (desc->states & UI_STATE_UNAVAILABLE) ? 1u : 0u;
    if (desc->window_handle >= 0 && desc->window_gen != 0u) {
        wm_window_snapshot_t wsnap;
        cmeta.ctrl_focus_claim_rev =
            ctrl_get_window_focus_claim_rev(desc->window_handle, desc->window_gen);
        if (wm_snapshot_window(desc->window_handle, desc->window_gen, &wsnap) == 0) {
            cmeta.owner_x = wsnap.x;
            cmeta.owner_y = wsnap.y;
            if (wsnap.flags & WM_FLAG_DECORATED) {
                cmeta.owner_w = wsnap.width + 2u * WM_BORDER_WIDTH;
                cmeta.owner_h = wsnap.height + WM_TITLEBAR_HEIGHT + WM_BORDER_WIDTH;
            } else {
                cmeta.owner_w = wsnap.width;
                cmeta.owner_h = wsnap.height;
            }
            cmeta.has_owner_geom = 1u;
        }
    }

    wm_snapshot_focused_target(&foc_wh, &foc_gen, &foc_rev);

#ifdef KERNEL_TESTS
    if (s_test_upsert_hook) {
        void (*hook)(void) = s_test_upsert_hook;
        s_test_upsert_hook = (void (*)(void))0;
        hook();
    }
#endif

    spin_lock_irqsave(&s_uia_lock, &flags);
    pslot = uia_find_slot_locked(desc->parent_id);
    if (pslot < 0) {
        ui_node_id_t next_id = s_uia->next_node_id;
        spin_unlock_irqrestore(&s_uia_lock, flags);
        klog(LOG_WARN, "UIA", "upsert rejected: invalid parent=%u",
             (uint64_t)desc->parent_id);
        return (desc->parent_id < next_id)
                   ? UI_ACCESS_ERR_STALE_HANDLE : UI_ACCESS_ERR_NOT_FOUND;
    }

    /* Validate custom window_handle/window_gen against owning window ancestor. */
    has_owner_win = uia_find_owning_window_in(s_uia->live->nodes, desc->parent_id,
                                              &owner_wh, &owner_gen);
    if (has_owner_win < 0 ||
        (has_owner_win == 1 && (desc->window_handle != owner_wh || desc->window_gen != owner_gen)) ||
        (has_owner_win == 0 && (desc->window_handle != -1 || desc->window_gen != 0u))) {
        spin_unlock_irqrestore(&s_uia_lock, flags);
        klog(LOG_WARN, "UIA", "upsert rejected: mismatched window ownership parent=%u",
             (uint64_t)desc->parent_id);
        return UI_ACCESS_ERR_INVALID;
    }
    /* The tree still shows the window but the WM has retired it: nothing may be published. */
    if (has_owner_win == 1 && !cmeta.has_owner_geom) {
        spin_unlock_irqrestore(&s_uia_lock, flags);
        klog(LOG_WARN, "UIA", "upsert rejected: retired window wh=%d gen=%u",
             (int64_t)desc->window_handle, (uint64_t)desc->window_gen);
        return UI_ACCESS_ERR_STALE_HANDLE;
    }

    /* A refresh published since the window was sampled may already show its new bounds, with no
     * further refresh due. Settle against what it published, as a refresh would: follow a move,
     * and hold the node back after a resize until its app describes it for the new size. If that
     * refresh was the older of the two, the one still pending puts the node right. */
    if (has_owner_win == 1 &&
        __atomic_load_n(&s_uia->publish_epoch, __ATOMIC_ACQUIRE) != epoch_before) {
        int16_t ws = (desc->window_handle < WM_MAX_WINDOWS)
                         ? s_uia->live->win_slot[desc->window_handle] : (int16_t)-1;

        if (ws >= 0 && s_uia->live->nodes[ws].active &&
            s_uia->live->nodes[ws].owner_kind == UI_OWNER_WINDOW &&
            s_uia->live->nodes[ws].window_gen == desc->window_gen) {
            const ui_node_t *wn = &s_uia->live->nodes[ws];

            shift_x = wn->x - cmeta.owner_x;
            shift_y = wn->y - cmeta.owner_y;
            cmeta.owner_x = wn->x;
            cmeta.owner_y = wn->y;
            stale_size = (wn->w != cmeta.owner_w || wn->h != cmeta.owner_h);
        }
    }

    id = uia_resolve_stable_id_locked(UI_OWNER_CUSTOM, desc->window_handle,
                                      desc->window_gen, desc->item_id, desc->item_gen,
                                      0, (const ui_node_t *)0);
    if (id == UI_NODE_ID_NONE) {
        spin_unlock_irqrestore(&s_uia_lock, flags);
        klog(LOG_WARN, "UIA", "upsert rejected: id map exhausted");
        return UI_ACCESS_ERR_NO_SPACE;
    }

    slot = uia_find_slot_locked(id);
    if (slot >= 0) {
        was_existing = 1;
        if (uia_would_cycle_in(s_uia->live->nodes, id, desc->parent_id)) {
            spin_unlock_irqrestore(&s_uia_lock, flags);
            klog(LOG_WARN, "UIA", "upsert rejected: cycle node=%u parent=%u",
                 (uint64_t)id, (uint64_t)desc->parent_id);
            return UI_ACCESS_ERR_CYCLE;
        }
        n = &s_uia->live->nodes[slot];
        prev_gate = n->states & UIA_FOCUS_GATE_STATES;
        if (n->parent_id != desc->parent_id) {
            reparented = 1;
            uia_detach_from_parent_in(s_uia->live->nodes, slot);
            uia_attach_child_in(s_uia->live->nodes, pslot, slot);
        }
    } else {
        slot = (s_uia->live->custom_count < UI_ACCESS_MAX_CUSTOM_NODES) ? uia_alloc_slot_locked() : -1;
        if (slot < 0) {
            spin_unlock_irqrestore(&s_uia_lock, flags);
            klog(LOG_WARN, "UIA", "upsert rejected: custom node limit reached (%u)",
                 (uint64_t)UI_ACCESS_MAX_CUSTOM_NODES);
            return UI_ACCESS_ERR_NO_SPACE;
        }
        n = &s_uia->live->nodes[slot];
        memset(n, 0, sizeof(*n));
        n->id = id;
        n->first_child_id = UI_NODE_ID_NONE;
        n->next_sibling_id = UI_NODE_ID_NONE;
        n->prev_sibling_id = UI_NODE_ID_NONE;
        n->active = 1;
        s_uia->live->node_count++;
        s_uia->live->custom_count++;
        uia_hash_insert_into(s_uia->live->hash_id, s_uia->live->hash_slot, id, slot);
        uia_attach_child_in(s_uia->live->nodes, pslot, slot);
    }

    n->owner_kind = UI_OWNER_CUSTOM;
    n->window_handle = desc->window_handle;
    n->window_gen = desc->window_gen;
    n->item_id = desc->item_id;
    n->item_gen = desc->item_gen;
    n->role = desc->role;
    n->states = desc->states;
    n->actions = desc->actions;
    n->x = desc->x + shift_x;
    n->y = desc->y + shift_y;
    n->w = desc->w;
    n->h = desc->h;
    n->fg_color = desc->fg_color;
    n->bg_color = desc->bg_color;
    n->tab_index = desc->tab_index;
    n->focus_rev = foc_rev;
    {
        uint32_t pseq = s_uia->custom_publish_seq + 1u;
        if (pseq == 0u)
            pseq = 1u;
        __atomic_store_n(&s_uia->custom_publish_seq, pseq, __ATOMIC_RELEASE);
        cmeta.publish_seq = pseq;
    }
    s_uia->live->meta[slot] = cmeta;
    declared = uia_declared_focus_entry(desc->window_handle);
    if (desc->states & UI_STATE_FOCUSED) {
        int dslot = (*declared != id) ? uia_find_slot_locked(*declared) : -1;
        int32_t claim_age = (dslot >= 0)
            ? (int32_t)(cmeta.ctrl_focus_claim_rev - s_uia->live->meta[dslot].ctrl_focus_claim_rev) : 0;

        /* A declaration sampled before the remembered one was made does not replace it. */
        if (dslot < 0 || claim_age > 0 ||
            (claim_age == 0 && (int32_t)(foc_rev - s_uia->live->nodes[dslot].focus_rev) >= 0))
            *declared = id;
    } else if (*declared == id)
        *declared = UI_NODE_ID_NONE;
    uia_apply_effective_custom_state(n, &cmeta, &s_uia->live->nodes[pslot], stale_size);
    /* Propagate effective visibility/availability to all custom descendants in preorder
     * so hiding, marking unavailable, restoring, or reparenting a parent takes effect
     * immediately without waiting for a rebuild. */
    {
        uint32_t sp = 0u;
        ui_node_id_t ch = n->first_child_id;
        uint32_t ch_cnt = 0u;
        while (ch != UI_NODE_ID_NONE && ch_cnt < UI_ACCESS_MAX_NODES) {
            int cs = uia_find_slot_locked(ch);
            if (cs < 0)
                break;
            s_uia->child_buf[ch_cnt++] = ch;
            ch = s_uia->live->nodes[cs].next_sibling_id;
        }
        while (ch_cnt > 0u) {
            ch_cnt--;
            if (sp < UI_ACCESS_MAX_NODES)
                s_uia->trav_stack[sp++] = s_uia->child_buf[ch_cnt];
        }
        while (sp > 0u) {
            ui_node_id_t cur_id = s_uia->trav_stack[--sp];
            int cslot_i = uia_find_slot_locked(cur_id);
            int pslot_i;
            if (cslot_i < 0)
                continue;
            pslot_i = uia_find_slot_locked(s_uia->live->nodes[cslot_i].parent_id);
            if (pslot_i >= 0 && s_uia->live->nodes[cslot_i].owner_kind == UI_OWNER_CUSTOM) {
                ui_node_t *cn_i = &s_uia->live->nodes[cslot_i];
                const uia_custom_meta_t *cm_i = &s_uia->live->meta[cslot_i];
                int desc_geom_mismatch = 0;
                if (cm_i->has_owner_geom && cn_i->window_handle >= 0 &&
                    cn_i->window_handle < WM_MAX_WINDOWS && cn_i->window_gen != 0u) {
                    if (cmeta.has_owner_geom &&
                        cn_i->window_handle == n->window_handle &&
                        cn_i->window_gen == n->window_gen) {
                        if ((int32_t)(cm_i->publish_seq - pub_seq_before) <= 0 &&
                            (cm_i->owner_w != cmeta.owner_w ||
                             cm_i->owner_h != cmeta.owner_h)) {
                            desc_geom_mismatch = 1;
                        }
                    } else {
                        int16_t wslot_i = s_uia->live->win_slot[cn_i->window_handle];
                        if (wslot_i >= 0 && s_uia->live->nodes[wslot_i].active &&
                            s_uia->live->nodes[wslot_i].owner_kind == UI_OWNER_WINDOW &&
                            s_uia->live->nodes[wslot_i].window_gen == cn_i->window_gen &&
                            (s_uia->live->nodes[wslot_i].w != cm_i->owner_w ||
                             s_uia->live->nodes[wslot_i].h != cm_i->owner_h)) {
                            desc_geom_mismatch = 1;
                        }
                    }
                }
                uia_apply_effective_custom_state(cn_i, cm_i,
                                                 &s_uia->live->nodes[pslot_i], desc_geom_mismatch);
            }
            ch = s_uia->live->nodes[cslot_i].first_child_id;
            ch_cnt = 0u;
            while (ch != UI_NODE_ID_NONE && ch_cnt < UI_ACCESS_MAX_NODES) {
                int cs = uia_find_slot_locked(ch);
                if (cs < 0)
                    break;
                s_uia->child_buf[ch_cnt++] = ch;
                ch = s_uia->live->nodes[cs].next_sibling_id;
            }
            while (ch_cnt > 0u) {
                ch_cnt--;
                if (sp < UI_ACCESS_MAX_NODES)
                    s_uia->trav_stack[sp++] = s_uia->child_buf[ch_cnt];
            }
        }
    }
    uia_str_copy(n->name, desc->name, UI_ACCESS_NAME_MAX);
    uia_str_copy(n->description, desc->description, UI_ACCESS_DESC_MAX);
    uia_str_copy(n->inventory_id, desc->inventory_id, UI_ACCESS_INVENTORY_MAX);
    if (desc->value)
        n->value = *desc->value;
    else
        memset(&n->value, 0, sizeof(n->value));

    /* Guard against a delayed upsert rolling back a newer focus publication:
     * if another CPU already published a strictly newer foc_rev, reconcile
     * against the live tree's newer focus target instead of our stale sample. */
    {
        int stale_focus = (s_uia->active_foc_rev != 0u &&
                           (int32_t)(foc_rev - s_uia->active_foc_rev) < 0);
        int32_t eff_foc_wh = stale_focus ? s_uia->active_foc_wh : foc_wh;
        uint32_t eff_foc_gen = stale_focus ? s_uia->active_foc_gen : foc_gen;
        uint32_t eff_foc_rev = stale_focus ? s_uia->active_foc_rev : foc_rev;

        /* Fast path: while the WM focus target is unchanged, inserting an unfocused node, or
         * updating an unfocused leaf in place without changing what makes a node focusable,
         * cannot alter existing focus or active window state, avoiding O(N) pool scans. */
        if (!(desc->states & UI_STATE_FOCUSED) && s_uia->focused_node_id != id &&
            (!was_existing ||
             (!reparented && n->first_child_id == UI_NODE_ID_NONE &&
              (n->states & UIA_FOCUS_GATE_STATES) == prev_gate)) &&
            eff_foc_wh == s_uia->active_foc_wh && eff_foc_gen == s_uia->active_foc_gen) {
            n->states &= ~(UI_STATE_FOCUSED | UI_STATE_ACTIVE);
        } else {
            /* Reconcile global focus so background/hidden custom upserts never steal focus,
             * and hiding the previously focused custom node restores focus to the active window. */
            preferred_focus = s_uia->focused_node_id;
            if (preferred_focus == n->id)
                preferred_focus = UI_NODE_ID_NONE;    /* what it declared now decides */
            uia_reconcile_global_focus_in(s_uia->live->nodes, eff_foc_wh, eff_foc_gen,
                                          preferred_focus, &s_uia->focused_node_id);
            s_uia->active_foc_wh = eff_foc_wh;
            s_uia->active_foc_gen = eff_foc_gen;
            s_uia->active_foc_rev = eff_foc_rev;
        }
    }

    s_uia->tree_rev++;
    if (out_id)
        *out_id = id;
    spin_unlock_irqrestore(&s_uia_lock, flags);
    return UI_ACCESS_OK;
}

int ui_access_remove_subtree(ui_node_id_t node_id)
{
    uint64_t flags;
    int32_t foc_wh = -1;
    uint32_t foc_gen = 0u;
    uint32_t foc_rev = 0u;
    int slot;

    if (!ui_access_ready())
        return UI_ACCESS_ERR_NOT_READY;
    if (node_id == UI_NODE_ID_NONE || node_id == UI_NODE_ID_ROOT) {
        klog(LOG_WARN, "UIA", "remove_subtree rejected for node=%u", (uint64_t)node_id);
        return UI_ACCESS_ERR_INVALID;
    }

    wm_snapshot_focused_target(&foc_wh, &foc_gen, &foc_rev);

    spin_lock_irqsave(&s_uia_lock, &flags);
    slot = uia_find_slot_locked(node_id);
    if (slot < 0) {
        ui_node_id_t next_id = s_uia->next_node_id;
        spin_unlock_irqrestore(&s_uia_lock, flags);
        return uia_report_missing("remove_subtree", node_id, next_id);
    }
    if (s_uia->live->nodes[slot].owner_kind != UI_OWNER_CUSTOM) {
        spin_unlock_irqrestore(&s_uia_lock, flags);
        klog(LOG_WARN, "UIA", "remove_subtree rejected for canonical node=%u", (uint64_t)node_id);
        return UI_ACCESS_ERR_INVALID;
    }
    uia_detach_from_parent_in(s_uia->live->nodes, slot);
    uia_deactivate_subtree_in(s_uia->live->nodes, &s_uia->live->node_count, node_id);
    {
        int stale_focus = (s_uia->active_foc_rev != 0u &&
                           (int32_t)(foc_rev - s_uia->active_foc_rev) < 0);
        int32_t eff_foc_wh = stale_focus ? s_uia->active_foc_wh : foc_wh;
        uint32_t eff_foc_gen = stale_focus ? s_uia->active_foc_gen : foc_gen;
        uint32_t eff_foc_rev = stale_focus ? s_uia->active_foc_rev : foc_rev;
        uia_reconcile_global_focus_in(s_uia->live->nodes, eff_foc_wh, eff_foc_gen,
                                      s_uia->focused_node_id, &s_uia->focused_node_id);
        s_uia->active_foc_wh = eff_foc_wh;
        s_uia->active_foc_gen = eff_foc_gen;
        s_uia->active_foc_rev = eff_foc_rev;
    }
    s_uia->tree_rev++;
    spin_unlock_irqrestore(&s_uia_lock, flags);
    return UI_ACCESS_OK;
}

/* ---- Role helper ---- */

const char *ui_role_name(ui_role_t role)
{
    switch (role) {
    case UI_ROLE_DESKTOP:      return "desktop";
    case UI_ROLE_WINDOW:       return "window";
    case UI_ROLE_DIALOG:       return "dialog";
    case UI_ROLE_CHILD_WINDOW: return "child_window";
    case UI_ROLE_PANE:         return "pane";
    case UI_ROLE_BUTTON:       return "button";
    case UI_ROLE_LABEL:        return "label";
    case UI_ROLE_TEXTBOX:      return "textbox";
    case UI_ROLE_SCROLLBAR:    return "scrollbar";
    case UI_ROLE_CHECKBOX:     return "checkbox";
    case UI_ROLE_MENU:         return "menu";
    case UI_ROLE_MENU_ITEM:    return "menu_item";
    case UI_ROLE_LIST:         return "list";
    case UI_ROLE_LIST_ITEM:    return "list_item";
    case UI_ROLE_TREE:         return "tree";
    case UI_ROLE_TREE_ITEM:    return "tree_item";
    case UI_ROLE_TEXT_SURFACE: return "text_surface";
    default:                   return "none";
    }
}
