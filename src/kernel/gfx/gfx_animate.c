/* ============================================================================
 * gfx_animate.c : Core 16.16 fixed-point tween engine
 *
 * Pure integer interpolation over caller-owned gfx_tween_t state.
 * No floating point, no heap allocation, no global mutable state.
 * ============================================================================ */

#include "kernel/gfx/gfx_animate.h"

#define GFX_I32_MAX ((int64_t)__INT32_MAX__)
#define GFX_I32_MIN (-GFX_I32_MAX - 1)

/* Exact floor((delta * eased) / 2^16) in 64-bit integer arithmetic:
 * |delta| <= 2^32 - 1 and |eased| <= 2^31, so |prod| <= 2^63 - 2^31 fits
 * int64_t without overflow. Adding 2^63 in uint64_t maps [-2^63, 2^63-1]
 * to [0, 2^64-1], so logical shift right by 16 minus 2^47 gives exact
 * floor division with no signed-shift UB and compiles to imul + sar. */
static int64_t fixed16_floor_mul(int64_t delta, int32_t eased)
{
    int64_t prod = delta * (int64_t)eased;
    uint64_t biased = (uint64_t)prod + (1ull << 63);
    return (int64_t)(biased >> GFX_FIXED_SHIFT) - (1ll << (63 - GFX_FIXED_SHIFT));
}

static int32_t clamp_i32(int64_t v)
{
    if (v > GFX_I32_MAX) return (int32_t)GFX_I32_MAX;
    if (v < GFX_I32_MIN) return (int32_t)GFX_I32_MIN;
    return (int32_t)v;
}

void gfx_tween_start(gfx_tween_t *tw, int32_t from, int32_t to,
                     uint32_t duration_ms, gfx_ease_fn easing)
{
    if (!tw) return;
    tw->from = from;
    tw->to = to;
    tw->current = from;
    tw->duration_ms = duration_ms;
    tw->elapsed_ms = 0;
    tw->easing = easing;
    tw->on_complete = NULL;
    tw->userdata = NULL;
    tw->active = 1;
}

void gfx_tween_update(gfx_tween_t *tw, uint32_t delta_ms)
{
    if (!tw || !tw->active) return;

    if (tw->elapsed_ms >= tw->duration_ms ||
        delta_ms >= tw->duration_ms - tw->elapsed_ms) {
        void (*cb)(void *ud) = tw->on_complete;
        void *ud = tw->userdata;
        tw->elapsed_ms = tw->duration_ms;
        tw->current = tw->to;
        tw->active = 0;
        if (cb) cb(ud);
        return;
    }

    tw->elapsed_ms += delta_ms;
    int32_t t = (int32_t)(((uint64_t)tw->elapsed_ms << GFX_FIXED_SHIFT) / tw->duration_ms);
    int32_t eased = tw->easing ? tw->easing(t) : t;
    int64_t delta = (int64_t)tw->to - (int64_t)tw->from;
    int64_t step = fixed16_floor_mul(delta, eased);
    tw->current = clamp_i32((int64_t)tw->from + step);
}

int32_t gfx_tween_value(const gfx_tween_t *tw)
{
    return tw ? tw->current : 0;
}

int gfx_tween_active(const gfx_tween_t *tw)
{
    return (tw && tw->active) ? 1 : 0;
}
