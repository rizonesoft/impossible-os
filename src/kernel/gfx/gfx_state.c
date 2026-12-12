#include "gfx_internal.h"
#include "kernel/klog.h"

int gfx_state_init(gfx_state_t *dc, const gfx_surface_t *target, gfx_dirty_tracker_t *dirty)
{
    if (!dc || !target || target == &dc->target || target->state) return -1;
    gfx_surface_t view;
    if (gfx_surface_view(&view, target, 0, 0, target->width, target->height)) return -1;
    dc->target = view;
    dc->current = gfx_mapping(&view);
    dc->target.state = dc;
    dc->depth = 0;
    dc->dirty = dirty;
    return 0;
}

/* Test boots suppress GFX info during the suite. Publish the first push
 * alongside the allocator counters after presentation, outside drawing. */
static unsigned first_depth;

void gfx_state_report(void)
{
    unsigned depth = __atomic_load_n(&first_depth, __ATOMIC_RELAXED);
    if (depth && depth <= GFX_STATE_DEPTH &&
        __atomic_exchange_n(&first_depth, GFX_STATE_DEPTH + 1, __ATOMIC_RELAXED) == depth)
        klog(LOG_INFO, "GFX", "state push depth=%u", (uint64_t)depth);
}

int gfx_push_state(gfx_state_t *dc)
{
    if (dc->depth >= GFX_STATE_DEPTH) {
        klog(LOG_ERROR, "GFX", "state stack overflow");
        return -1;
    }
    dc->saved[dc->depth++] = dc->current;
    unsigned empty = 0;
    if (!__atomic_load_n(&first_depth, __ATOMIC_RELAXED))
        __atomic_compare_exchange_n(&first_depth, &empty, dc->depth, 0,
                                    __ATOMIC_RELAXED, __ATOMIC_RELAXED);
    return 0;
}

int gfx_pop_state(gfx_state_t *dc)
{
    if (!dc->depth) {
        klog(LOG_ERROR, "GFX", "state stack underflow");
        return -1;
    }
    dc->current = dc->saved[--dc->depth];
    return 0;
}

void gfx_intersect_clip_rect(gfx_state_t *dc, int32_t x, int32_t y, uint32_t w, uint32_t h)
{
    gfx_transform_t *m = &dc->current;
    m->clip = gfx_intersection(m->clip, gfx_map_box(m, x, y, w, h));
}

void gfx_set_clip_rect(gfx_state_t *dc, int32_t x, int32_t y, uint32_t w, uint32_t h)
{
    dc->current.clip = (gfx_box_t){0, 0, dc->target.width, dc->target.height};
    gfx_intersect_clip_rect(dc, x, y, w, h);
}

int gfx_translate(gfx_state_t *dc, int32_t x, int32_t y)
{
    gfx_transform_t *m = &dc->current;
    int64_t tx = m->tx + (int64_t)x * m->sx, ty = m->ty + (int64_t)y * m->sy;
    const int64_t limit = 1L << 46;
    if (tx < -limit || tx > limit || ty < -limit || ty > limit) return -1;
    m->tx = tx;
    m->ty = ty;
    return 0;
}

int gfx_scale_q16(gfx_state_t *dc, uint32_t sx, uint32_t sy)
{
    gfx_transform_t *m = &dc->current;
    uint64_t x = (uint64_t)m->sx * sx >> 16, y = (uint64_t)m->sy * sy >> 16;
    if (!x || !y || x > 64 * GFX_ONE || y > 64 * GFX_ONE) return -1;
    m->sx = x;
    m->sy = y;
    return 0;
}
