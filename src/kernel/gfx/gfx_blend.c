/* ============================================================================
 * gfx_blend.c -- Alpha blending and compositing
 *
 * Per-pixel alpha blitting, global-alpha blit, and alpha-filled rectangles.
 *
 * Blending uses **pre-multiplied alpha** for the hot path:
 *   out = src + dst * (1 - src_a)
 * This avoids one multiply per channel vs. straight alpha (50% fewer muls).
 *
 * All arithmetic is integer-only (no floating point).  Division by 255 is
 * approximated with the fast formula: (x + 1 + (x >> 8)) >> 8.
 * ============================================================================ */

#include "gfx_internal.h"
#include "kernel/klog.h"
#include "kernel/mm/memmap.h"
#include "kernel/mm/pmm.h"
#include "kernel/types.h"

/* ---- Fast divide-by-255 ---- */

/* Approximate n/255 using integer math.
 * Exact for all n in [0, 65535].  Much faster than actual division. */
static inline uint32_t div255(uint32_t n)
{
    return (n + 1 + (n >> 8)) >> 8;
}

/* A clipped inverse sampler. Keep the phase between pixels without dividing
 * in the inner loop. One-to-one copies reduce to a unit step. */
typedef struct {
    int64_t index;
    uint32_t phase, scale, step, remainder;
} sampler_t;

static sampler_t sampler(int64_t first, int64_t origin, int64_t shift, uint32_t scale)
{
    if (scale == GFX_ONE)
        return (sampler_t){first - (shift >> 16) + origin, 0, scale, 1, 0};
    int64_t logical = gfx_sample(first, shift, scale);
    int64_t phase = (first + 1) * GFX_ONE - shift - 1 - logical * scale;
    return (sampler_t){logical + origin, phase, scale, GFX_ONE / scale, GFX_ONE % scale};
}

static inline void advance(sampler_t *a)
{
    a->index += a->step;
    a->phase += a->remainder;
    if (a->phase >= a->scale) {
        a->phase -= a->scale;
        ++a->index;
    }
}

typedef enum { FORWARD, BACKWARD, SNAPSHOT } copy_order_t;

static copy_order_t copy_order(const gfx_surface_t *a, gfx_box_t r, const gfx_surface_t *b,
                               gfx_box_t t, sampler_t row)
{
    uintptr_t p = (uintptr_t)(a->pixels + r.y0 * a->stride + r.x0);
    uintptr_t q = (uintptr_t)(b->pixels + t.y0 * b->stride + t.x0);
    uint64_t pw = (r.x1 - r.x0) * 4, qw = (t.x1 - t.x0) * 4;
    uint64_t ps = (uint64_t)a->stride * 4, qs = (uint64_t)b->stride * 4;
    uintptr_t pend = p + (r.y1 - r.y0 - 1) * ps + pw;
    uintptr_t qend = q + (t.y1 - t.y0 - 1) * qs + qw;
    /* Address order is reliable within one mapping or the direct map.
     * Distinct borrowed mappings can alias at arbitrary page offsets. */
    const uint32_t *root_a = a->storage ? a->storage : a->pixels;
    const uint32_t *root_b = b->storage ? b->storage : b->pixels;
    int common = root_a == root_b && a->stride == b->stride &&
                 (a->storage ? a->storage_width : a->width) ==
                 (b->storage ? b->storage_width : b->width) &&
                 (a->storage ? a->storage_height : a->height) ==
                 (b->storage ? b->storage_height : b->height);
    int direct = mm_virt_in_hhdm(p) && mm_virt_in_hhdm(pend - 1) &&
                 mm_virt_in_hhdm(q) && mm_virt_in_hhdm(qend - 1);
    uintptr_t page = p / PMM_FRAME_SIZE;
    int one_page = page == (pend - 1) / PMM_FRAME_SIZE &&
                   page == q / PMM_FRAME_SIZE && page == (qend - 1) / PMM_FRAME_SIZE;
    if (!common && !direct && !one_page) return SNAPSHOT;
    if (pend <= q || qend <= p) return FORWARD;
    /* Positive affine sampling has either no repeats or no skips on
     * each axis. Matching extents therefore prove unit steps throughout
     * the visible footprint, regardless of nominal scale and phase. */
    if (ps == qs && pw == qw && r.y1 - r.y0 == t.y1 - t.y0)
        return q > p ? BACKWARD : FORWARD;

    /* Each sampled source row can intersect only the destination row
     * containing its first byte or the next row if it crosses padding.
     * Jump directly by output samples, never scan skipped source rows. */
    for (int64_t y = t.y0; y < t.y1; ++y) {
        uintptr_t begin = p + (row.index - r.y0) * ps;
        if (begin >= qend) break;
        uintptr_t candidate = begin <= q ? q : q + ((begin - q) / qs) * qs;
        if (candidate + qw <= begin) candidate += qs;
        if (candidate < qend && candidate < begin + pw) return SNAPSHOT;
        advance(&row);
    }
    return FORWARD;
}

/* One source-over equation for all four premultiplied components.
 * Keep source alpha times global opacity in units of 1/65025 through
 * destination attenuation. Only quantize after adding both terms. */
static inline uint32_t blend_channel(uint32_t src, uint32_t dst, unsigned shift,
                                     uint32_t weight, uint32_t remaining)
{
    uint32_t sum = ((src >> shift) & 255) * weight + ((dst >> shift) & 255) * remaining;
    uint32_t value = sum / (255 * 255);
    return (value > 255 ? 255 : value) << shift;
}

static inline uint32_t source_over(uint32_t d, uint32_t src, uint8_t alpha)
{
    uint32_t coverage = (src >> 24) * alpha;
    if (!coverage) return d;
    if (coverage == 255 * 255) return src;
    uint32_t weight = alpha * 255u, remaining = 255 * 255 - coverage;
    return blend_channel(src, d, 24, weight, remaining) |
           blend_channel(src, d, 16, weight, remaining) |
           blend_channel(src, d, 8, weight, remaining) |
           blend_channel(src, d, 0, weight, remaining);
}

static void blit(gfx_surface_t *dst, int32_t dx, int32_t dy, const gfx_surface_t *src,
                 int32_t sx, int32_t sy, uint32_t w, uint32_t h, uint8_t alpha)
{
    if (!alpha || !w || !h) return;
    int64_t ox = (int64_t)sx - dx, oy = (int64_t)sy - dy;
    gfx_box_t from = gfx_intersection((gfx_box_t){sx, sy, (int64_t)sx + w, (int64_t)sy + h},
                                      (gfx_box_t){0, 0, src->width, src->height});
    if (gfx_empty(from)) return;
    gfx_transform_t m = gfx_mapping(dst);
    gfx_box_t to = gfx_intersection(m.clip, gfx_map_box(&m, from.x0 - ox, from.y0 - oy,
                                                        from.x1 - from.x0, from.y1 - from.y0));
    if (gfx_empty(to)) return;

    sampler_t first = sampler(to.x0, ox, m.tx, m.sx), row = sampler(to.y0, oy, m.ty, m.sy);
    gfx_surface_t copy = {0};
    from = (gfx_box_t){first.index, row.index, gfx_sample(to.x1 - 1, m.tx, m.sx) + ox + 1,
                       gfx_sample(to.y1 - 1, m.ty, m.sy) + oy + 1};
    copy_order_t order = copy_order(src, from, dst, to, row);
    if (order == SNAPSHOT) {
        /* Save only the sampled footprint. Collapse skipped rows/columns
         * on downscale and store repeated samples once on upscale. */
        uint32_t cw = gfx_min(from.x1 - from.x0, to.x1 - to.x0);
        uint32_t ch = gfx_min(from.y1 - from.y0, to.y1 - to.y0);
        if (gfx_surface_create_ex(&copy, cw, ch)) {
            klog(LOG_ERROR, "GFX", "overlapping blit snapshot allocation failed");
            return;
        }
        sampler_t sy0 = row;
        for (unsigned y = 0; y < ch; ++y) {
            int64_t iy = m.sy < GFX_ONE ? sy0.index : from.y0 + y;
            sampler_t sx0 = first;
            for (unsigned x = 0; x < cw; ++x) {
                int64_t ix = m.sx < GFX_ONE ? sx0.index : from.x0 + x;
                copy.pixels[y * cw + x] = src->pixels[iy * src->stride + ix];
                advance(&sx0);
            }
            advance(&sy0);
        }
        src = &copy;
        if (m.sx < GFX_ONE) first = sampler(0, 0, 0, GFX_ONE);
        if (m.sy < GFX_ONE) row = sampler(0, 0, 0, GFX_ONE);
        first.index = row.index = 0;
    }
    gfx_box_t damage = {to.x1, to.y1, 0, 0};
    /* Equal-stride translations have one constant address delta. Walk
     * high to low for a positive delta so no unread source is clobbered. */
    int reverse = order == BACKWARD;
    for (int64_t j = 0; j < to.y1 - to.y0; ++j) {
        int64_t y = reverse ? to.y1 - 1 - j : to.y0 + j;
        int64_t iy = reverse ? from.y1 - 1 - j : row.index;
        const uint32_t *sp = src->pixels + iy * src->stride;
        uint32_t *dp = dst->pixels + y * dst->stride;
        sampler_t col = first;
        int64_t left = to.x1, right = 0;
        for (int64_t i = 0; i < to.x1 - to.x0; ++i) {
            int64_t x = reverse ? to.x1 - 1 - i : to.x0 + i;
            int64_t ix = reverse ? from.x1 - 1 - i : col.index;
            uint32_t result = source_over(dp[x], sp[ix], alpha);
            if (result != dp[x]) {
                dp[x] = result;
                if (x < left) left = x;
                if (x >= right) right = x + 1;
            }
            advance(&col);
        }
        if (left < right) gfx_extend(&damage, left, right, y);
        advance(&row);
    }
    gfx_damage(dst, damage);
    if (copy.pixels) gfx_surface_destroy_ex(&copy);
}

void gfx_blit(gfx_surface_t *dst, int32_t dx, int32_t dy,
              const gfx_surface_t *src, int32_t sx, int32_t sy, uint32_t w, uint32_t h)
{
    blit(dst, dx, dy, src, sx, sy, w, h, 255);
}

void gfx_blit_alpha(gfx_surface_t *dst, int32_t dx, int32_t dy,
                    const gfx_surface_t *src, uint8_t alpha)
{
    blit(dst, dx, dy, src, 0, 0, src->width, src->height, alpha);
}

/* ---- Alpha-filled rectangle ---- */

void gfx_fill_rect_alpha(gfx_surface_t *s, int32_t x, int32_t y,
                          uint32_t w, uint32_t h, gfx_color_t color)
{
    int32_t x0, y0, x1, y1;
    int32_t row, col;
    uint32_t sa, sr, sg, sb;
    uint32_t inv_a;

    sa = GFX_ALPHA(color);
    if (sa == 0)
        return;  /* Transparent -- nothing to draw */

    if (sa == 0xFF) {
        /* Fully opaque -- use fast solid fill */
        gfx_fill_rect(s, x, y, w, h, color);
        return;
    }

    /* Retain both products until the final division. */
    sr = GFX_RED(color) * sa;
    sg = GFX_GREEN(color) * sa;
    sb = GFX_BLUE(color) * sa;
    inv_a = 255 - sa;

    gfx_transform_t m = gfx_mapping(s);
    gfx_box_t b = gfx_intersection(m.clip, gfx_map_box(&m, x, y, w, h));
    if (gfx_empty(b)) return;
    gfx_damage(s, b);
    x0 = b.x0;
    y0 = b.y0;
    x1 = b.x1;
    y1 = b.y1;

    /* Blend each pixel: out = premult_src + dst * (1 - src_a) */
    for (row = y0; row < y1; row++) {
        uint32_t *dp = s->pixels + (uint32_t)row * s->stride;
        for (col = x0; col < x1; col++) {
            uint32_t d = dp[col];
            uint32_t dr = (d >> 16) & 0xFF;
            uint32_t dg = (d >> 8)  & 0xFF;
            uint32_t db =  d        & 0xFF;
            uint32_t da = (d >> 24) & 0xFF;

            uint32_t or_ = div255(sr + dr * inv_a);
            uint32_t og  = div255(sg + dg * inv_a);
            uint32_t ob  = div255(sb + db * inv_a);
            uint32_t oa  = sa + div255(da * inv_a);

            dp[col] = (oa << 24) | (or_ << 16) | (og << 8) | ob;
        }
    }
}
