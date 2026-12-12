#pragma once

#include "gfx_state.h"

void gfx_state_report(void);

static inline int64_t gfx_min(int64_t a, int64_t b) { return a < b ? a : b; }
static inline int64_t gfx_max(int64_t a, int64_t b) { return a > b ? a : b; }
static inline gfx_box_t gfx_intersection(gfx_box_t a, gfx_box_t b)
{
    return (gfx_box_t){gfx_max(a.x0, b.x0), gfx_max(a.y0, b.y0),
                       gfx_min(a.x1, b.x1), gfx_min(a.y1, b.y1)};
}

static inline int gfx_empty(gfx_box_t b)
{
    return b.x0 >= b.x1 || b.y0 >= b.y1;
}

static inline gfx_transform_t gfx_mapping(const gfx_surface_t *s)
{
    if (s->state) return s->state->current;
    return (gfx_transform_t){{0, 0, s->width, s->height}, 0, 0, GFX_ONE, GFX_ONE};
}

/* Arithmetic shift floors negative coordinates on our x86-64 compilers.
 * Even (INT32_MAX + UINT32_MAX) * (64 << 16) + 2^46 fits in int64. */
static inline int64_t gfx_edge(int64_t x, int64_t shift, uint32_t scale)
{
    return (x * scale + shift) >> 16;
}

static inline gfx_box_t gfx_map_box(const gfx_transform_t *m, int64_t x, int64_t y,
                                    int64_t w, int64_t h)
{
    return (gfx_box_t){gfx_edge(x, m->tx, m->sx), gfx_edge(y, m->ty, m->sy),
                       gfx_edge(x + w, m->tx, m->sx), gfx_edge(y + h, m->ty, m->sy)};
}

/* Last logical edge strictly below device+1. Inverse of floored edges
 * even when several source cells collapse or the origin is negative. */
static inline int64_t gfx_sample(int64_t device, int64_t shift, uint32_t scale)
{
    int64_t n = (device + 1) * GFX_ONE - shift - 1;
    return n / scale - (n % scale < 0);
}

static inline void gfx_damage(gfx_surface_t *s, gfx_box_t b)
{
    if (s->state && s->state->dirty && !gfx_empty(b))
        gfx_dirty_add(s->state->dirty, b.x0, b.y0, b.x1 - b.x0, b.y1 - b.y0);
}

static inline void gfx_extend(gfx_box_t *b, int64_t x0, int64_t x1, int64_t y)
{
    b->x0 = gfx_min(b->x0, x0);
    b->x1 = gfx_max(b->x1, x1);
    b->y0 = gfx_min(b->y0, y);
    b->y1 = gfx_max(b->y1, y + 1);
}
