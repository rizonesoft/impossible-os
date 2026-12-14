/* ============================================================================
 * gfx_animate.h : Core 16.16 fixed-point tween engine
 *
 * Caller-owned time-based interpolation using integer-only 16.16 fixed-point
 * arithmetic (no FPU/SSE, no heap allocation, no global mutable state).
 *
 * Concurrency and ownership contract:
 *   - Independent gfx_tween_t instances share no mutable state and may be
 *     updated concurrently on different CPUs.
 *   - All operations on a single gfx_tween_t instance (gfx_tween_start,
 *     gfx_tween_update, gfx_tween_value, gfx_tween_active, callback/userdata
 *     installation, and cancellation) require exclusive caller serialization.
 *   - gfx_tween_update() sets current = to and active = 0 and snapshots
 *     on_complete/userdata before invoking on_complete(userdata), so the
 *     callback may safely inspect active == 0 or restart the tween via
 *     gfx_tween_start(). Higher-level managers (anim_mgr) must serialize
 *     per-tween access without holding spinlocks across on_complete.
 * ============================================================================ */

#pragma once

#include "kernel/types.h"

#define GFX_FIXED_SHIFT 16
#define GFX_FIXED_ONE   (1 << GFX_FIXED_SHIFT)

/* 16.16 fixed-point easing function: t in [0, GFX_FIXED_ONE], result in 16.16
 * (may overshoot > GFX_FIXED_ONE or undershoot < 0 for back/bounce curves). */
typedef int32_t (*gfx_ease_fn)(int32_t t);

typedef struct {
    int32_t from;
    int32_t to;
    int32_t current;
    uint32_t duration_ms;
    uint32_t elapsed_ms;
    gfx_ease_fn easing;
    void (*on_complete)(void *ud);
    void *userdata;
    uint8_t active;
} gfx_tween_t;

/* Initialize all fields of a tween and mark it active at `from`.
 * Sets on_complete = NULL and userdata = NULL; callers install callbacks
 * after gfx_tween_start() and before the first gfx_tween_update().
 * A NULL easing pointer defaults to linear interpolation. */
void gfx_tween_start(gfx_tween_t *tw, int32_t from, int32_t to,
                     uint32_t duration_ms, gfx_ease_fn easing);

/* Advance an active tween by delta_ms milliseconds and update tw->current.
 * Uses floor-rounded 16.16 fixed-point arithmetic matching arithmetic right
 * shift semantics. When elapsed reaches duration_ms (including duration_ms == 0),
 * snaps current = to, clears active = 0, and invokes on_complete once. */
void gfx_tween_update(gfx_tween_t *tw, uint32_t delta_ms);

/* Return the tween's current interpolated value, or 0 if tw is NULL. */
int32_t gfx_tween_value(const gfx_tween_t *tw);

/* Return 1 if tw is non-NULL and active, 0 otherwise. */
int gfx_tween_active(const gfx_tween_t *tw);
