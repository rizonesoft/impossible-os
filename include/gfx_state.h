#pragma once

#include "gfx.h"

#define GFX_ONE 65536u
#define GFX_STATE_DEPTH 8u

typedef struct { int64_t x0, y0, x1, y1; } gfx_box_t;
typedef struct {
    gfx_box_t clip;
    int64_t tx, ty;
    uint32_t sx, sy;
} gfx_transform_t;

typedef struct gfx_state {
    gfx_surface_t target;
    gfx_dirty_tracker_t *dirty;
    gfx_transform_t current, saved[GFX_STATE_DEPTH];
    unsigned depth;
} gfx_state_t;

/* Initialize one stationary context per widget tree or Win32k DC on a plain
 * target. Draw through &dc.target. A popup pushes, intersects the parent clip,
 * translates into local coordinates, draws, then pops on every exit. Push and
 * pop copy one frame without allocation. Only pop after a successful push.
 * Overflow and underflow log an error and return -1 without changing state.
 *
 * State, backing storage and the optional initialized tracker must outlive all
 * draws. Serialize state and tracker access (including reads and reset) and
 * conflicting pixel access across views for the entire operation, including
 * snapshots. Independent contexts on disjoint storage can run concurrently.
 * Views are storage descriptors with fresh identity coordinates.
 *
 * fill_rect, fill_rect_alpha, draw_rect, fill_rounded_rect, draw_line, blit and blit_alpha
 * honor state. Other operations use plain targets. Each draw adds device
 * bounds of visible writes to the tracker. Pop never discards dirty pixels.
 * The existing tracker may combine bounds on overflow.
 *
 * Clips use half-open logical edges floored into device coordinates at the
 * time of set/intersect. Set replaces the clip within the target. Translation
 * uses current units. Q16 factors multiply the current positive scales,
 * truncating to Q16. Resulting scale must be in [1/65536,64], translation
 * within +/-2^30 device pixels. Invalid changes return -1 atomically.
 * Lines scale endpoints and use the larger axis for round pen widths,
 * with a one-pixel hairline for thickness 0. Maximum device radius is 2^24.
 * Blits sample the source cell whose mapped interval contains each pixel.
 * Partitioning is equivalent for immutable sources. Overlap reads a per-call
 * snapshot. Allocation failure logs an error and changes no pixels or damage. */
int gfx_state_init(gfx_state_t *dc, const gfx_surface_t *target, gfx_dirty_tracker_t *dirty);
int gfx_push_state(gfx_state_t *dc);
int gfx_pop_state(gfx_state_t *dc);
void gfx_set_clip_rect(gfx_state_t *dc, int32_t x, int32_t y, uint32_t w, uint32_t h);
void gfx_intersect_clip_rect(gfx_state_t *dc, int32_t x, int32_t y, uint32_t w, uint32_t h);
int gfx_translate(gfx_state_t *dc, int32_t x, int32_t y);
int gfx_scale_q16(gfx_state_t *dc, uint32_t sx, uint32_t sy);
