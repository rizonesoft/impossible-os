/* ============================================================================
 * gfx_core.c -- 2D Compositing Library: Core Surface and Primitives
 *
 * All drawing functions operate on gfx_surface_t, a hardware-independent
 * pixel buffer.  The surface can wrap the framebuffer back buffer or any
 * heap-allocated off-screen buffer.
 *
 * Rendering rules:
 *   - Coordinates are signed (negative = off-screen, clipped)
 *   - All functions perform bounds checking (no OOB writes)
 *   - Color format: 0xAARRGGBB
 *   - Anti-aliased rounded corners use sub-pixel distance blending
 * ============================================================================ */

#include "gfx_internal.h"
#include "kernel/mm/heap.h"
#include "kernel/mm/pmm.h"
#include "kernel/klog.h"
#include "kernel/types.h"

/* ---- Helpers ---- */

/* Integer square root (Newton's method) */
static uint32_t isqrt(uint32_t n)
{
    uint32_t x;
    uint32_t x1;

    if (n == 0) return 0;
    x = n;
    x1 = (x + 1) / 2;
    while (x1 < x) {
        x = x1;
        x1 = (x + n / x) / 2;
    }
    return x;
}

/* Fast memset for uint32_t */
static void mem_set32(uint32_t *dst, uint32_t val, uint32_t count)
{
    uint32_t i;
    for (i = 0; i < count; i++)
        dst[i] = val;
}

/* ---- Surface management ---- */

/* Byte counts also travel through image_t and icon_bitmap_t (uint32_t).
 * Bound dimensions before any multiply, including the last strided row. */
static int layout_ok(uint32_t w, uint32_t h, uint32_t stride)
{
    return w && h && stride >= w &&
           (uint64_t)stride * h <= 0xffffffffu / sizeof(uint32_t);
}

void gfx_surface_init(gfx_surface_t *s, uint32_t *pixels,
                      uint32_t w, uint32_t h, uint32_t stride)
{
    if (!s) return;
    *s = (gfx_surface_t){0};
    if (!pixels || ((uintptr_t)pixels & 3u) || !layout_ok(w, h, stride)) return;
    *s = (gfx_surface_t){pixels, w, h, stride, GFX_BORROWED, pixels, w, h, NULL};
}

int gfx_surface_view(gfx_surface_t *out, const gfx_surface_t *parent,
                     uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    if (!out || out == parent) return -1;
    *out = (gfx_surface_t){0};
    if (!parent || !parent->pixels || ((uintptr_t)parent->pixels & 3u) ||
        !layout_ok(parent->width, parent->height, parent->stride) ||
        !w || !h || x >= parent->width || y >= parent->height ||
        w > parent->width - x || h > parent->height - y) return -1;
    gfx_surface_init(out, parent->pixels + y * parent->stride + x, w, h, parent->stride);
    out->storage = parent->storage ? parent->storage : parent->pixels;
    out->storage_width = parent->storage ? parent->storage_width : parent->width;
    out->storage_height = parent->storage ? parent->storage_height : parent->height;
    return 0;
}

/* PMM scratch is hot during composition. Batch serial diagnostics until
 * after presentation, with independent atomic drains for other callers. */
static uint64_t allocated_runs, released_runs;

#ifdef KERNEL_TESTS
int64_t gfx_test_pending_runs(void)
{
    return (int64_t)__atomic_load_n(&allocated_runs, __ATOMIC_RELAXED) -
           (int64_t)__atomic_load_n(&released_runs, __ATOMIC_RELAXED);
}
#endif

void gfx_surface_report(void)
{
    gfx_state_report();
    uint64_t allocs = __atomic_exchange_n(&allocated_runs, 0, __ATOMIC_RELAXED);
    uint64_t frees = __atomic_exchange_n(&released_runs, 0, __ATOMIC_RELAXED);
    if (allocs) klog(LOG_INFO, "GFX", "surface_ex alloc %u PMM runs", allocs);
    if (frees) klog(LOG_INFO, "GFX", "surface_ex free %u PMM runs", frees);
}

int gfx_surface_create_ex(gfx_surface_t *out, uint32_t w, uint32_t h)
{
    if (!out) return -1;
    *out = (gfx_surface_t){0};
    if (!layout_ok(w, h, w)) return -1;
    uint64_t bytes = (uint64_t)w * h * sizeof(uint32_t);
    gfx_owner_t owner = bytes <= GFX_HEAP_LIMIT ? GFX_HEAP : GFX_PMM;
    uint32_t *pixels = owner == GFX_HEAP ? kmalloc(bytes) : pmm_alloc_run(pmm_frames_for_bytes(bytes));
    if (!pixels) return -1;
    *out = (gfx_surface_t){pixels, w, h, w, owner, pixels, w, h, NULL};
    if (owner == GFX_PMM)
        __atomic_fetch_add(&allocated_runs, 1, __ATOMIC_RELAXED);
    return 0;
}

void gfx_surface_destroy_ex(gfx_surface_t *s)
{
    if (!s) return;
    if (s->pixels && s->owner == GFX_PMM) {
        uint64_t bytes = (uint64_t)s->stride * s->height * sizeof(uint32_t);
        pmm_free_run(s->pixels, pmm_frames_for_bytes(bytes));
        __atomic_fetch_add(&released_runs, 1, __ATOMIC_RELAXED);
    } else if (s->pixels && s->owner == GFX_HEAP) {
        kfree(s->pixels);
    }
    *s = (gfx_surface_t){0};
}

int gfx_surface_create(gfx_surface_t *s, uint32_t w, uint32_t h)
{
    return gfx_surface_create_ex(s, w, h);
}

void gfx_surface_destroy(gfx_surface_t *s)
{
    gfx_surface_destroy_ex(s);
}

void gfx_clear(gfx_surface_t *s, gfx_color_t color)
{
    uint32_t y;
    for (y = 0; y < s->height; y++)
        mem_set32(s->pixels + y * s->stride, color, s->width);
}

/* ---- Pixel operations ---- */

void gfx_put_pixel(gfx_surface_t *s, int32_t x, int32_t y, gfx_color_t color)
{
    if (x < 0 || y < 0 || (uint32_t)x >= s->width || (uint32_t)y >= s->height)
        return;
    s->pixels[(uint32_t)y * s->stride + (uint32_t)x] = color;
}

void gfx_blend_pixel(gfx_surface_t *s, int32_t x, int32_t y, gfx_color_t color)
{
    uint32_t sa, sr, sg, sb;
    uint32_t da, dr, dg, db;
    uint32_t inv_a;
    gfx_color_t dst;

    if (x < 0 || y < 0 || (uint32_t)x >= s->width || (uint32_t)y >= s->height)
        return;

    sa = GFX_ALPHA(color);
    if (sa == 0xFF) {
        /* Fully opaque -- just overwrite */
        s->pixels[(uint32_t)y * s->stride + (uint32_t)x] = color;
        return;
    }
    if (sa == 0x00)
        return;  /* Fully transparent -- skip */

    sr = GFX_RED(color);
    sg = GFX_GREEN(color);
    sb = GFX_BLUE(color);

    dst = s->pixels[(uint32_t)y * s->stride + (uint32_t)x];
    da = GFX_ALPHA(dst);
    dr = GFX_RED(dst);
    dg = GFX_GREEN(dst);
    db = GFX_BLUE(dst);

    inv_a = 255 - sa;

    /* Standard alpha blend: out = src * alpha + dst * (1 - alpha) */
    dr = (sr * sa + dr * inv_a) / 255;
    dg = (sg * sa + dg * inv_a) / 255;
    db = (sb * sa + db * inv_a) / 255;
    da = sa + (da * inv_a) / 255;

    s->pixels[(uint32_t)y * s->stride + (uint32_t)x] =
        GFX_RGBA(dr, dg, db, da);
}

/* ---- Filled rectangle ---- */

/* Emit a rectangular band as one run when the rows are packed.
 * Damage stays in device coordinates even for a strided subview. */
static void solid_band(gfx_surface_t *s, gfx_box_t b, uint32_t color)
{
    int64_t width = b.x1 - b.x0;
    if (width == s->stride) {
        mem_set32(s->pixels + b.y0 * s->stride, color, width * (b.y1 - b.y0));
        return;
    }
    for (int64_t y = b.y0; y < b.y1; ++y)
        mem_set32(s->pixels + y * s->stride + b.x0, color, width);
}

static void solid_clipped(gfx_surface_t *s, gfx_box_t clip, gfx_box_t rect, uint32_t color)
{
    gfx_box_t b = gfx_intersection(clip, rect);
    if (gfx_empty(b)) return;
    solid_band(s, b, color);
    gfx_damage(s, b);
}

static void fill(gfx_surface_t *s, const gfx_transform_t *m, int64_t x, int64_t y,
                 uint32_t w, uint32_t h, gfx_color_t color)
{
    solid_clipped(s, m->clip, gfx_map_box(m, x, y, w, h), color);
}

void gfx_fill_rect(gfx_surface_t *s, int32_t x, int32_t y,
                   uint32_t w, uint32_t h, gfx_color_t color)
{
    gfx_transform_t m = gfx_mapping(s);
    fill(s, &m, x, y, w, h, color);
}

void gfx_draw_rect(gfx_surface_t *s, int32_t x, int32_t y,
                   uint32_t w, uint32_t h, uint32_t t, gfx_color_t color)
{
    if (!w || !h || !t) return;
    gfx_transform_t m = gfx_mapping(s);
    if (t > (w - 1) / 2 || t > (h - 1) / 2) {
        fill(s, &m, x, y, w, h, color);
        return;
    }
    fill(s, &m, x, y, w, t, color);
    fill(s, &m, x, (int64_t)y + h - t, w, t, color);
    fill(s, &m, x, (int64_t)y + t, t, h - 2 * t, color);
    fill(s, &m, (int64_t)x + w - t, (int64_t)y + t, t, h - 2 * t, color);
}

/* Restoring square root. No compiler runtime for 128-bit division. */
typedef unsigned __int128 wide_t;
static uint64_t wide_root(wide_t n)
{
    if (!n) return 0;
    uint64_t high = n >> 64;
    unsigned top = high ? 127 - __builtin_clzl(high) : 63 - __builtin_clzl((uint64_t)n);
    wide_t bit = (wide_t)1 << (top & ~1u), root = 0;
    while (bit) {
        if (n >= root + bit) {
            n -= root + bit;
            root = (root >> 1) + bit;
        } else root >>= 1;
        bit >>= 2;
    }
    return root;
}

/* First logical row where the circle reaches a given horizontal
 * distance in sixteenths. Invert the same half-pixel equation used
 * below. A reach of 16*r starts at the straight center band. */
static int64_t corner_start(uint64_t r, uint64_t reach)
{
    wide_t rest = ((wide_t)r * r << 8) - (wide_t)reach * reach;
    return r - (wide_root(rest >> 6) + 1) / 2;
}

static void rounded_span(gfx_surface_t *s, const gfx_transform_t *m, gfx_box_t *damage,
                         int64_t y, int64_t left, int64_t right, gfx_color_t color)
{
    int64_t x0 = gfx_max(m->clip.x0, gfx_edge(left, m->tx, m->sx));
    int64_t x1 = gfx_min(m->clip.x1, gfx_edge(right, m->tx, m->sx));
    if (x0 >= x1 || !GFX_ALPHA(color)) return;
    if (GFX_ALPHA(color) == 255)
        mem_set32(s->pixels + y * s->stride + x0, color, x1 - x0);
    else
        for (int64_t x = x0; x < x1; ++x) gfx_blend_pixel(s, x, y, color);
    gfx_extend(damage, x0, x1, y);
}

void gfx_fill_rounded_rect(gfx_surface_t *s, int32_t x, int32_t y,
                           uint32_t w, uint32_t h, uint32_t radius, gfx_color_t color)
{
    gfx_transform_t m = gfx_mapping(s);
    gfx_box_t b = gfx_intersection(m.clip, gfx_map_box(&m, x, y, w, h));
    if (gfx_empty(b) || !GFX_ALPHA(color)) return;
    int64_t r = gfx_min(radius, gfx_min(w, h) / 2);
    /* Clip vertically using the innermost visible source column. An
     * edge with nonzero coverage needs ceil(16/alpha) sixteenths. */
    int64_t first = gfx_sample(b.x0, m.tx, m.sx) - x;
    int64_t last = gfx_sample(b.x1 - 1, m.tx, m.sx) - x;
    int64_t near = gfx_min(last, w - 1 - first);
    if (near < r) {
        uint32_t alpha = GFX_ALPHA(color);
        int64_t skip = corner_start(r, (r - near - 1) * 16 + (15 + alpha) / alpha);
        b.y0 = gfx_max(b.y0, gfx_edge((int64_t)y + skip, m.ty, m.sy));
        b.y1 = gfx_min(b.y1, gfx_edge((int64_t)y + h - skip, m.ty, m.sy));
        if (gfx_empty(b)) return;
    }
    int64_t far = gfx_min(first, w - 1 - last);
    int64_t full = far >= r ? 0 : corner_start(r, (r - far) * 16);
    int64_t full_start = gfx_edge((int64_t)y + full, m.ty, m.sy);
    int64_t full_end = gfx_edge((int64_t)y + h - full, m.ty, m.sy);
    gfx_box_t damage = {b.x1, b.y1, 0, 0};
    for (int64_t py = b.y0; py < b.y1;) {
        if (py >= full_start && py < full_end) {
            int64_t end = gfx_min(b.y1, full_end);
            if (GFX_ALPHA(color) == 255)
                solid_band(s, (gfx_box_t){b.x0, py, b.x1, end}, color);
            else
                for (int64_t yy = py; yy < end; ++yy)
                    for (int64_t xx = b.x0; xx < b.x1; ++xx)
                        gfx_blend_pixel(s, xx, yy, color);
            gfx_extend(&damage, b.x0, b.x1, py);
            gfx_extend(&damage, b.x0, b.x1, end - 1);
            py = end;
            continue;
        }
        int64_t row = (m.sy == GFX_ONE ? py - (m.ty >> 16) : gfx_sample(py, m.ty, m.sy)) - y;
        int64_t edge = gfx_min(row, h - 1 - row);
        int64_t left = x, right = (int64_t)x + w;
        uint32_t a = 0;
        if (edge < r) {
            /* Half-pixel centers, expressed in sixteenths for coverage.
             * 2*r fits uint32. Widen before applying the extra precision. */
            uint64_t dy = 2 * (r - edge) - 1;
            uint64_t dx = wide_root((wide_t)(4UL * r * r - dy * dy) << 6);
            int64_t inset = r - dx / 16;
            left += inset;
            right -= inset;
            a = GFX_ALPHA(color) * (dx % 16) / 16;
        }
        /* Compute the circle once per visible logical row. */
        int64_t end = m.sy <= GFX_ONE ? py + 1 :
                      gfx_min(b.y1, gfx_edge(row + y + 1, m.ty, m.sy));
        for (; py < end; ++py) {
            if (a) {
                gfx_color_t aa = (color & 0xffffffu) | (a << 24);
                rounded_span(s, &m, &damage, py, left - 1, left, aa);
                rounded_span(s, &m, &damage, py, right, right + 1, aa);
            }
            rounded_span(s, &m, &damage, py, left, right, color);
        }
    }
    gfx_damage(s, damage);
}

/* ---- Outline rounded rectangle ----
 * Draws only the border edges + rounded corners.
 * DOES NOT fill the interior -- safe to use on top of acrylic. */

void gfx_draw_rounded_rect(gfx_surface_t *s, int32_t x, int32_t y,
                            uint32_t w, uint32_t h, uint32_t radius,
                            uint32_t thickness, gfx_color_t color)
{
    int32_t row;
    uint32_t r, t;

    if (w == 0 || h == 0 || thickness == 0)
        return;

    t = thickness;
    r = radius;
    if (r > w / 2) r = w / 2;
    if (r > h / 2) r = h / 2;
    if (t > w / 2) t = w / 2;
    if (t > h / 2) t = h / 2;

    for (row = 0; row < (int32_t)h; row++) {
        int32_t outer_x0 = x;
        int32_t outer_x1 = x + (int32_t)w;

        /* Compute outer edge inset for rounded corners */
        if ((uint32_t)row < r) {
            uint32_t r2 = r * 2;
            uint32_t dy2 = r2 - (uint32_t)row * 2 - 1;
            uint32_t r2_sq = r2 * r2;
            uint32_t dx2_sq = (r2_sq > dy2 * dy2) ? (r2_sq - dy2 * dy2) : 0;
            uint32_t dx2 = isqrt(dx2_sq);
            uint32_t inset = r - dx2 / 2;
            outer_x0 = x + (int32_t)inset;
            outer_x1 = x + (int32_t)(w - inset);
        } else if ((uint32_t)row >= h - r) {
            uint32_t bot_row = (uint32_t)row - (h - r);
            uint32_t r2 = r * 2;
            uint32_t dy2 = bot_row * 2 + 1;
            uint32_t r2_sq = r2 * r2;
            uint32_t dx2_sq = (r2_sq > dy2 * dy2) ? (r2_sq - dy2 * dy2) : 0;
            uint32_t dx2 = isqrt(dx2_sq);
            uint32_t inset = r - dx2 / 2;
            outer_x0 = x + (int32_t)inset;
            outer_x1 = x + (int32_t)(w - inset);
        }

        /* Top or bottom edge rows: fill entire span */
        if ((uint32_t)row < t || (uint32_t)row >= h - t) {
            if (outer_x0 < outer_x1)
                gfx_fill_rect(s, outer_x0, y + row,
                               (uint32_t)(outer_x1 - outer_x0), 1, color);
        } else {
            /* Middle rows: draw only left and right edge strips */
            if (outer_x0 < outer_x1) {
                /* Left edge */
                int32_t left_end = outer_x0 + (int32_t)t;
                if (left_end > outer_x1) left_end = outer_x1;
                gfx_fill_rect(s, outer_x0, y + row,
                               (uint32_t)(left_end - outer_x0), 1, color);
                /* Right edge */
                int32_t right_start = outer_x1 - (int32_t)t;
                if (right_start < outer_x0) right_start = outer_x0;
                if (right_start < left_end) right_start = left_end;
                if (right_start < outer_x1)
                    gfx_fill_rect(s, right_start, y + row,
                                   (uint32_t)(outer_x1 - right_start), 1, color);
            }
        }
    }
}

/* ---- Filled circle (midpoint algorithm) ---- */

void gfx_fill_circle(gfx_surface_t *s, int32_t cx, int32_t cy,
                      int32_t r, gfx_color_t color)
{
    int32_t x_off = 0;
    int32_t y_off = r;
    int32_t d = 1 - r;

    if (r <= 0) {
        gfx_put_pixel(s, cx, cy, color);
        return;
    }

    /* Draw horizontal spans for each scanline of the circle */
    while (x_off <= y_off) {
        /* Fill horizontal lines across the circle */
        gfx_fill_rect(s, cx - y_off, cy + x_off, (uint32_t)(2 * y_off + 1), 1, color);
        gfx_fill_rect(s, cx - y_off, cy - x_off, (uint32_t)(2 * y_off + 1), 1, color);
        gfx_fill_rect(s, cx - x_off, cy + y_off, (uint32_t)(2 * x_off + 1), 1, color);
        gfx_fill_rect(s, cx - x_off, cy - y_off, (uint32_t)(2 * x_off + 1), 1, color);

        if (d < 0) {
            d += 2 * x_off + 3;
        } else {
            d += 2 * (x_off - y_off) + 5;
            y_off--;
        }
        x_off++;
    }
}

/* ---- Line (Bresenham with thickness) ---- */

/* Start at the same Bresenham phase as an unclipped line. The quotient
 * is at most minor (under 2^38), but the numerator can exceed 64 bits. */
static uint64_t line_start(uint64_t step, uint64_t minor, uint64_t major, uint64_t *phase)
{
    wide_t n = (wide_t)step * minor + major / 2;
    if (n <= (uint64_t)-1) {
        *phase = (uint64_t)n % major;
        return (uint64_t)n / major;
    }
    uint64_t q = 0;
    for (int bit = 37; bit >= 0; --bit) {
        wide_t d = (wide_t)major << bit;
        if (d <= n) {
            n -= d;
            q |= 1UL << bit;
        }
    }
    *phase = n;
    return q;
}

/* Seek the first Bresenham step reaching a minor-axis offset. The
 * rounded offset is monotonic. Compare full numerators to keep phase. */
static int64_t line_bound(int64_t major, int64_t minor, int64_t offset)
{
    if (offset <= 0) return 0;
    if (offset > minor) return major + 1;
    wide_t target = (wide_t)offset * major - major / 2;
    int64_t lo = 0, hi = major;
    while (lo < hi) {
        int64_t mid = (lo + hi) / 2;
        if ((wide_t)mid * minor < target) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

/* A round stroke is convex. At fixed v the distance to its center
 * segment decreases, then increases. Return -1 before the covered
 * interval, 0 inside, +1 after. For an empty interval the signs
 * still split at the minimum. No division or endpoint rounding. */
typedef struct {
    int64_t u, v, du, dv, radius_sq;
    wide_t length_sq;
    uint64_t reach;
} stroke_t;

static int stroke_side(const stroke_t *line, int64_t u, int64_t v)
{
    u -= line->u;
    v -= line->v;
    __int128 dot = (__int128)u * line->du + (__int128)v * line->dv;
    if (dot > 0 && (wide_t)dot < line->length_sq) {
        __int128 cross = (__int128)u * line->dv - (__int128)v * line->du;
        if (line->dv < 0) cross = -cross;
        if (cross < -(__int128)line->reach) return -1;
        if (cross > line->reach) return 1;
        return 0;
    }
    if (dot > 0) {
        u -= line->du;
        v -= line->dv;
    }
    if ((__int128)u * u + (__int128)v * v <= line->radius_sq) return 0;
    return u < 0 ? -1 : 1;
}

static int64_t stroke_bound(const stroke_t *line, int64_t v, int64_t lo, int64_t hi, int side)
{
    while (lo < hi) {
        int64_t mid = lo + (hi - lo) / 2;
        if (stroke_side(line, mid, v) < side) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

static void draw_stroke(gfx_surface_t *s, gfx_box_t clip, int64_t x, int64_t y,
                        int64_t dx, int64_t dy, int64_t r, gfx_color_t color)
{
    int64_t left = gfx_min(x, x + dx), right = gfx_max(x, x + dx);
    int64_t top = gfx_min(y, y + dy), bottom = gfx_max(y, y + dy);
    int64_t gap_x = gfx_max(0, gfx_max(clip.x0 - right, left - (clip.x1 - 1)));
    int64_t gap_y = gfx_max(0, gfx_max(clip.y0 - bottom, top - (clip.y1 - 1)));
    if ((__int128)gap_x * gap_x + (__int128)gap_y * gap_y > r * r) return;

    /* Account for the distance to the opposite axis before scanning.
     * In particular a disk tangent to a long thin view visits one pixel. */
    int64_t rx = gap_y ? wide_root(r * r - gap_y * gap_y) : r;
    int64_t ry = gap_x ? wide_root(r * r - gap_x * gap_x) : r;
    gfx_box_t b = gfx_intersection(clip, (gfx_box_t){left - rx, top - ry,
                                                    right + rx + 1, bottom + ry + 1});
    if (gfx_empty(b)) return;
    stroke_t line = {x, y, dx, dy, r * r, (__int128)dx * dx + (__int128)dy * dy, 0};
    line.reach = wide_root(line.length_sq * line.radius_sq);

    /* The upper boundary of a convex stroke has its minimum over the
     * top endpoint. When clipped horizontally that extremum moves to
     * the nearest clip edge. The lower boundary is symmetric. Search
     * those two columns first, then always store contiguous row spans. */
    stroke_t columns = {y, x, dy, dx, line.radius_sq, line.length_sq, line.reach};
    int64_t upper = gfx_max(b.x0, gfx_min(b.x1 - 1, dy < 0 ? x + dx : x));
    int64_t lower = gfx_max(b.x0, gfx_min(b.x1 - 1, dy < 0 ? x : x + dx));
    int64_t first = stroke_bound(&columns, upper, b.y0, b.y1, 0);
    int64_t end = stroke_bound(&columns, lower, b.y0, b.y1, 1);
    if (first >= end) return;
    gfx_box_t damage = {b.x1, b.y1, 0, 0};
    for (int64_t v = first; v < end;) {
        int64_t begin = stroke_bound(&line, v, b.x0, b.x1, 0);
        if (begin == b.x1 || stroke_side(&line, begin, v)) {
            ++v;
            continue;
        }
        int64_t stop = stroke_bound(&line, v, begin + 1, b.x1, 1);
        /* Coalesce identical consecutive spans. Convexity guarantees
         * that the first change either loses an endpoint or acquires
         * a neighboring column. A partial cap cannot split the interior. */
        int64_t next = v + 1;
        if (next < end && !stroke_side(&line, begin, next) &&
            !stroke_side(&line, stop - 1, next) &&
            (begin == b.x0 || stroke_side(&line, begin - 1, next)) &&
            (stop == b.x1 || stroke_side(&line, stop, next))) {
            next = stroke_bound(&columns, begin, v + 1, end, 1);
            next = stroke_bound(&columns, stop - 1, v + 1, next, 1);
            if (begin > b.x0 && stroke_side(&columns, v, begin - 1) < 0)
                next = stroke_bound(&columns, begin - 1, v + 1, next, 0);
            if (stop < b.x1 && stroke_side(&columns, v, stop) < 0)
                next = stroke_bound(&columns, stop, v + 1, next, 0);
        }
        solid_band(s, (gfx_box_t){begin, v, stop, next}, color);
        gfx_extend(&damage, begin, stop, v);
        gfx_extend(&damage, begin, stop, next - 1);
        v = next;
    }
    gfx_damage(s, damage);
}

void gfx_draw_line(gfx_surface_t *s, int32_t x0, int32_t y0,
                   int32_t x1, int32_t y1, uint32_t thickness, gfx_color_t color)
{
    gfx_transform_t m = gfx_mapping(s);
    if (gfx_empty(m.clip)) return;
    int64_t x = gfx_edge(x0, m.tx, m.sx), y = gfx_edge(y0, m.ty, m.sy);
    int64_t dx = gfx_edge(x1, m.tx, m.sx) - x, dy = gfx_edge(y1, m.ty, m.sy) - y;
    int64_t ax = dx < 0 ? -dx : dx, ay = dy < 0 ? -dy : dy;
    int64_t r = ((int64_t)thickness * gfx_max(m.sx, m.sy)) >> 17;
    if (r > (1 << 24)) {
        klog(LOG_ERROR, "GFX", "line radius exceeds device limit");
        return;
    }
    /* Axis-aligned hairlines are solid device rectangles with inclusive
     * endpoints, including coincident points after downscaling. */
    if (!r && (!ax || !ay)) {
        gfx_box_t rect = {gfx_min(x, x + dx), gfx_min(y, y + dy),
                          gfx_max(x, x + dx) + 1, gfx_max(y, y + dy) + 1};
        solid_clipped(s, m.clip, rect, color);
        return;
    }
    if (r) {
        draw_stroke(s, m.clip, x, y, dx, dy, r, color);
        return;
    }
    /* Thin Bresenham path. Skip the offscreen prefix without losing phase. */
    int steep = ay > ax;
    int64_t major = steep ? ay : ax, minor = steep ? ax : ay;
    int64_t u0 = steep ? y : x, v0 = steep ? x : y;
    int64_t du = (steep ? dy : dx) < 0 ? -1 : 1;
    int64_t dv = (steep ? dx : dy) < 0 ? -1 : 1;
    int64_t lo = steep ? m.clip.y0 : m.clip.x0, hi = steep ? m.clip.y1 : m.clip.x1;
    int64_t bottom = steep ? m.clip.x0 : m.clip.y0, top = steep ? m.clip.x1 : m.clip.y1;
    int64_t start = gfx_max(0, du > 0 ? lo - u0 : u0 - hi + 1);
    int64_t end = gfx_min(major, du > 0 ? hi - u0 - 1 : u0 - lo);
    int64_t min_offset = dv > 0 ? bottom - v0 : v0 - top + 1;
    int64_t max_offset = dv > 0 ? top - v0 : v0 - bottom + 1;
    start = gfx_max(start, line_bound(major, minor, min_offset));
    end = gfx_min(end, line_bound(major, minor, max_offset) - 1);
    if (start > end) return;

    uint64_t phase;
    int64_t offset = line_start(start, minor, major, &phase);
    gfx_box_t damage = {s->width, s->height, 0, 0};
    /* Advance by runs of equal minor offset. The next carry determines
     * the whole visible run, even when clipping hides the only turn. */
    for (int64_t step = start; step <= end;) {
        int64_t u = u0 + du * step, v = v0 + dv * offset;
        int64_t n = 1;
        if (phase + 2 * minor < (uint64_t)major) {
            n = gfx_min(end - step + 1, 1 + (major - 1 - phase) / minor);
            int64_t last = u + du * (n - 1);
            int64_t lo_u = gfx_min(u, last), hi_u = gfx_max(u, last) + 1;
            gfx_box_t run = steep ? (gfx_box_t){v, lo_u, v + 1, hi_u}
                                  : (gfx_box_t){lo_u, v, hi_u, v + 1};
            solid_band(s, run, color);
            gfx_extend(&damage, run.x0, run.x1, run.y0);
            gfx_extend(&damage, run.x0, run.x1, run.y1 - 1);
        } else {
            int64_t px = steep ? v : u, py = steep ? u : v;
            s->pixels[py * s->stride + px] = color;
            gfx_extend(&damage, px, px + 1, py);
        }
        step += n;
        phase += n * minor;
        if (phase >= (uint64_t)major) {
            ++offset;
            phase -= major;
        }
    }
    gfx_damage(s, damage);
}

/* ---- Dirty Rectangle Tracker ---- */

void gfx_dirty_reset(gfx_dirty_tracker_t *dt)
{
    dt->count = 0;
}

void gfx_dirty_add(gfx_dirty_tracker_t *dt, int32_t x, int32_t y,
                    uint32_t w, uint32_t h)
{
    if (dt->count < GFX_MAX_DIRTY) {
        dt->rects[dt->count].x = x;
        dt->rects[dt->count].y = y;
        dt->rects[dt->count].w = w;
        dt->rects[dt->count].h = h;
        dt->count++;
    } else {
        /* Overflow: merge into the first rect as a bounding box */
        int32_t bx0 = dt->rects[0].x;
        int32_t by0 = dt->rects[0].y;
        int32_t bx1 = bx0 + (int32_t)dt->rects[0].w;
        int32_t by1 = by0 + (int32_t)dt->rects[0].h;
        uint32_t i;

        for (i = 1; i < dt->count; i++) {
            int32_t rx0 = dt->rects[i].x;
            int32_t ry0 = dt->rects[i].y;
            int32_t rx1 = rx0 + (int32_t)dt->rects[i].w;
            int32_t ry1 = ry0 + (int32_t)dt->rects[i].h;
            if (rx0 < bx0) bx0 = rx0;
            if (ry0 < by0) by0 = ry0;
            if (rx1 > bx1) bx1 = rx1;
            if (ry1 > by1) by1 = ry1;
        }

        /* Include the new rect */
        if (x < bx0) bx0 = x;
        if (y < by0) by0 = y;
        if (x + (int32_t)w > bx1) bx1 = x + (int32_t)w;
        if (y + (int32_t)h > by1) by1 = y + (int32_t)h;

        dt->rects[0].x = bx0;
        dt->rects[0].y = by0;
        dt->rects[0].w = (uint32_t)(bx1 - bx0);
        dt->rects[0].h = (uint32_t)(by1 - by0);
        dt->count = 1;
    }
}

int gfx_dirty_bounds(gfx_dirty_tracker_t *dt, int32_t *x, int32_t *y,
                     uint32_t *w, uint32_t *h)
{
    int32_t bx0, by0, bx1, by1;
    uint32_t i;

    if (dt->count == 0)
        return 0;

    bx0 = dt->rects[0].x;
    by0 = dt->rects[0].y;
    bx1 = bx0 + (int32_t)dt->rects[0].w;
    by1 = by0 + (int32_t)dt->rects[0].h;

    for (i = 1; i < dt->count; i++) {
        int32_t rx0 = dt->rects[i].x;
        int32_t ry0 = dt->rects[i].y;
        int32_t rx1 = rx0 + (int32_t)dt->rects[i].w;
        int32_t ry1 = ry0 + (int32_t)dt->rects[i].h;
        if (rx0 < bx0) bx0 = rx0;
        if (ry0 < by0) by0 = ry0;
        if (rx1 > bx1) bx1 = rx1;
        if (ry1 > by1) by1 = ry1;
    }

    *x = bx0;
    *y = by0;
    *w = (uint32_t)(bx1 - bx0);
    *h = (uint32_t)(by1 - by0);
    return 1;
}
