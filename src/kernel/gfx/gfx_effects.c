/* ============================================================================
 * gfx_effects.c -- Material effects: Acrylic, Mica, Drop Shadow, Reveal
 *
 * Windows 11-style material effects built on top of gfx_blur:
 *
 *   Acrylic:  blur + noise + tint overlay   (taskbar, start menu, menus)
 *   Mica:     wallpaper sample + desaturate + tint  (title bars)
 *   Shadow:   multi-layer soft shadow with blur
 *   Reveal:   radial glow following cursor position
 *
 * All use integer-only math, no floating point.
 * ============================================================================ */

#include "gfx.h"
#include "libc/string.h"
#include "desktop/theme_tokens.h"
#include "kernel/types.h"

/* ---- Fast div255 ---- */
static inline uint32_t div255(uint32_t n)
{
    return (n + 1 + (n >> 8)) >> 8;
}

/* Fixed, zero-mean grain tile. No shared generator state across repaints. */
static const int8_t grain[8][8] = {
    { -81,  29,  94, -34,  15,  -9, -75,  61 },
    {  44, -10, -52,  76, -63,  92,  21, -39 },
    { -22,  67,  -6,  43, -89,  33,  55, -98 },
    {  85, -47,  37, -71,  59, -18, -31,   4 },
    {  39, -21, -92,  63, -76,  52,  10, -44 },
    { -61,  75,   9, -15,  34, -94, -29,  81 },
    {  -4,  31,  18, -59,  71, -37,  47, -85 },
    {  98, -55, -33,  89, -43,   6, -67,  22 }
};

/* Clamp */
static inline int32_t clamp_i(int64_t v, int32_t lo, int32_t hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline uint32_t clamp_u8(int32_t v)
{
    if (v < 0) return 0;
    if (v > 255) return 255;
    return (uint32_t)v;
}

/* Integer sqrt */
static uint32_t isqrt(uint32_t n)
{
    uint32_t x, x1;
    if (n == 0) return 0;
    x = n;
    x1 = (x + 1) / 2;
    while (x1 < x) {
        x = x1;
        x1 = (x + n / x) / 2;
    }
    return x;
}

/* ---- Acrylic effect ---- */

static int backdrop_view(gfx_surface_t *view, gfx_surface_t *s, int32_t x, int32_t y,
                         uint32_t w, uint32_t h)
{
    if (!s || !s->pixels) return -1;
    int32_t left = clamp_i(x, 0, s->width), top = clamp_i(y, 0, s->height);
    int32_t right = clamp_i((int64_t)x + w, 0, s->width);
    int32_t bottom = clamp_i((int64_t)y + h, 0, s->height);
    if (left >= right || top >= bottom) return -1;
    return gfx_surface_view(view, s, left, top, right - left, bottom - top);
}

static int frost(gfx_surface_t *view, gfx_color_t tint, uint8_t opacity,
                 uint32_t radius, uint8_t noise, uint32_t ox, uint32_t oy)
{
    if (gfx_blur_passes(view, radius, 3)) return -1;

    uint32_t inv = 255u - opacity;
    for (uint32_t y = 0; y < view->height; ++y) {
        uint32_t *row = view->pixels + y * view->stride;
        for (uint32_t x = 0; x < view->width; ++x) {
            uint32_t p = row[x];
            int32_t delta = grain[(y + oy) & 7][(x + ox) & 7] * noise / 100;
            int32_t r = div255(GFX_RED(p) * inv + GFX_RED(tint) * opacity);
            int32_t g = div255(GFX_GREEN(p) * inv + GFX_GREEN(tint) * opacity);
            int32_t b = div255(GFX_BLUE(p) * inv + GFX_BLUE(tint) * opacity);
            row[x] = GFX_RGB(clamp_u8(r + delta), clamp_u8(g + delta), clamp_u8(b + delta));
        }
    }
    return 0;
}

void gfx_acrylic(gfx_surface_t *s, int32_t x, int32_t y, uint32_t w, uint32_t h,
                 gfx_color_t tint, uint8_t opacity, uint32_t radius)
{
    gfx_surface_t view;
    if (!backdrop_view(&view, s, x, y, w, h) &&
        frost(&view, tint, opacity, radius, THEME_MAT_DARK_FRAME_NOISE, 0, 0))
        gfx_clear(&view, tint | 0xff000000u);
}

void gfx_cache_destroy(gfx_cached_layer_t *cache)
{
    if (!cache) return;
    gfx_surface_destroy_ex(&cache->backdrop);
    gfx_surface_destroy_ex(&cache->result.surface);
    *cache = (gfx_cached_layer_t){0};
}

static void copy_rows(gfx_surface_t *dst, const gfx_surface_t *src)
{
    for (uint32_t y = 0; y < src->height; ++y)
        memcpy(dst->pixels + y * dst->stride, src->pixels + y * src->stride,
               src->width * sizeof(uint32_t));
}

/* Half-open bounds relative to the visible layer. */
typedef struct { uint32_t left, top, right, bottom; } frost_rect_t;

static frost_rect_t changed_pixels(const gfx_surface_t *view, gfx_surface_t *bg)
{
    frost_rect_t box = {view->width, view->height, 0, 0};
    for (uint32_t y = 0; y < view->height; ++y) {
        const uint32_t *src = view->pixels + y * view->stride;
        uint32_t *old = bg->pixels + y * bg->stride;
        if (!memcmp(src, old, view->width * sizeof(*src))) continue;
        uint32_t left = 0, right = view->width;
        while (left < box.left && src[left] == old[left]) ++left;
        while (right > box.right && src[right - 1] == old[right - 1]) --right;
        box.left = left;
        box.right = right;
        if (!box.bottom) box.top = y;
        box.bottom = y + 1;
        memcpy(old + left, src + left, (right - left) * sizeof(*src));
    }
    return box;
}

static frost_rect_t expand_frost(frost_rect_t box, const gfx_surface_t *s, uint32_t margin)
{
    box.left = box.left > margin ? box.left - margin : 0;
    box.top = box.top > margin ? box.top - margin : 0;
    box.right = clamp_i(box.right + margin, 0, s->width);
    box.bottom = clamp_i(box.bottom + margin, 0, s->height);
    return box;
}

int gfx_cached_acrylic(gfx_cached_layer_t *cache, gfx_surface_t *dst,
                       int32_t x, int32_t y, uint32_t w, uint32_t h,
                       gfx_color_t tint, uint8_t opacity, uint8_t radius, uint8_t noise)
{
    gfx_surface_t view;
    if (!cache || noise > 100 || backdrop_view(&view, dst, x, y, w, h)) return -1;
    gfx_surface_t *bg = &cache->backdrop, *out = &cache->result.surface;
    if (bg->width != view.width || bg->height != view.height) {
        gfx_cache_destroy(cache);
        if (gfx_surface_create_ex(bg, view.width, view.height) ||
            gfx_surface_create_ex(out, view.width, view.height)) {
            gfx_cache_destroy(cache);
            goto fallback;
        }
    }
    frost_rect_t changed = {0, 0, view.width, view.height};
    if (cache->valid && cache->tint == tint && cache->opacity == opacity &&
        cache->radius == radius && cache->noise == noise)
        changed = changed_pixels(&view, bg);
    else
        copy_rows(bg, &view);
    int hit = !changed.bottom;
    int restore = hit;
    if (!hit) {
        /* Three passes spread changes by 3r. A further 3r of input makes
         * the output independent of artificial edges in the work view.
         * Render in the destination and restore the halo from the cache. */
        cache->valid = 0;
        frost_rect_t dirty = expand_frost(changed, &view, 3u * radius);
        cache->dirty_x = dirty.left;
        cache->dirty_y = dirty.top;
        cache->dirty_w = dirty.right - dirty.left;
        cache->dirty_h = dirty.bottom - dirty.top;
        frost_rect_t work = expand_frost(dirty, &view, 3u * radius);
        restore = dirty.left || dirty.top || dirty.right != view.width || dirty.bottom != view.height;
        gfx_surface_t patch;
        if (gfx_surface_view(&patch, &view, work.left, work.top,
                             work.right - work.left, work.bottom - work.top) ||
            frost(&patch, tint, opacity, radius, noise, work.left, work.top))
            goto fallback;
        for (uint32_t row = dirty.top; row < dirty.bottom; ++row)
            memcpy(out->pixels + row * out->stride + dirty.left,
                   view.pixels + row * view.stride + dirty.left,
                   (dirty.right - dirty.left) * sizeof(uint32_t));
        cache->tint = tint;
        cache->opacity = opacity;
        cache->radius = radius;
        cache->noise = noise;
        cache->valid = 1;
    }
    cache->result.x = x < 0 ? 0 : x;
    cache->result.y = y < 0 ? 0 : y;
    if (restore) copy_rows(&view, out);
    return hit;

fallback:
    gfx_clear(&view, tint | 0xff000000u);
    return -1;
}

/* ---- Mica effect ---- */

void gfx_mica(gfx_surface_t *s, int32_t x, int32_t y,
               uint32_t w, uint32_t h,
               const gfx_surface_t *wallpaper, gfx_color_t tint)
{
    int32_t x0, y0, x1, y1;
    int32_t row, col;
    uint32_t tint_r, tint_g, tint_b;

    if (w == 0 || h == 0) return;

    x0 = clamp_i(x, 0, (int32_t)s->width);
    y0 = clamp_i(y, 0, (int32_t)s->height);
    x1 = clamp_i(x + (int32_t)w, 0, (int32_t)s->width);
    y1 = clamp_i(y + (int32_t)h, 0, (int32_t)s->height);
    if (x0 >= x1 || y0 >= y1) return;

    tint_r = GFX_RED(tint);
    tint_g = GFX_GREEN(tint);
    tint_b = GFX_BLUE(tint);

    for (row = y0; row < y1; row++) {
        uint32_t *dp = s->pixels + (uint32_t)row * s->stride;

        for (col = x0; col < x1; col++) {
            uint32_t r, g, b, gray;

            /* Step 1: Sample wallpaper at this position */
            if (wallpaper && wallpaper->pixels &&
                (uint32_t)col < wallpaper->width &&
                (uint32_t)row < wallpaper->height)
            {
                uint32_t wp = wallpaper->pixels[(uint32_t)row * wallpaper->stride + (uint32_t)col];
                r = (wp >> 16) & 0xFF;
                g = (wp >> 8)  & 0xFF;
                b =  wp        & 0xFF;
            } else {
                r = g = b = 40;  /* Dark fallback */
            }

            /* Step 2: Desaturate (80% grayscale blend)
             * gray = 0.299R + 0.587G + 0.114B ≈ (77R + 150G + 29B) >> 8 */
            gray = (77 * r + 150 * g + 29 * b) >> 8;
            r = (r * 51 + gray * 204) / 255;   /* 20% color + 80% gray */
            g = (g * 51 + gray * 204) / 255;
            b = (b * 51 + gray * 204) / 255;

            /* Step 3: Tint with theme color (80% tint, 20% wallpaper hint) */
            r = (r * 51 + tint_r * 204) / 255;   /* 20% desaturated wp + 80% tint */
            g = (g * 51 + tint_g * 204) / 255;
            b = (b * 51 + tint_b * 204) / 255;

            dp[col] = (0xFFu << 24) | (r << 16) | (g << 8) | b;
        }
    }
}

/* ---- Drop shadow ---- */

/* Two blur passes reach 2r into the straight part of the rectangle.
 * All remaining center pixels are identical along that axis. Keep one
 * center sample and both edge bands, even for a screen-sized window. */
static uint32_t mask_index(uint32_t pos, uint32_t extent, uint32_t stored)
{
    if (extent == stored || pos < stored / 2) return pos;
    uint32_t end = extent - pos;
    return end <= stored / 2 ? stored - end : stored / 2;
}

void gfx_cached_shadow(gfx_shadow_t *cache, gfx_surface_t *s, int32_t x, int32_t y,
                       uint32_t w, uint32_t h, uint32_t radius, uint32_t corner_radius,
                       int32_t offset_x, int32_t offset_y, gfx_color_t color)
{
    gfx_surface_t temporary = {0};
    gfx_surface_t *shadow = cache ? &cache->mask : &temporary;
    uint32_t shadow_w, shadow_h;
    uint32_t pad;
    int32_t row, col;
    uint32_t sr, sg, sb, master_a;

    if (w == 0 || h == 0) return;

    /* Margin on each side: radius*2 gives the double blur pass enough room
     * to fully fade to zero without clipping at the surface boundary. */
    if (radius > (0xffffffffu - w) / 4 || radius > (0xffffffffu - h) / 4) return;
    pad = radius * 4;
    shadow_w = w + pad;
    shadow_h = h + pad;

    sr = GFX_RED(color);
    sg = GFX_GREEN(color);
    sb = GFX_BLUE(color);
    master_a = GFX_ALPHA(color);   /* master opacity from alpha byte */

    if (shadow_w > 0x7fffffffu || shadow_h > 0x7fffffffu) return;
    uint64_t cap = 2ull * corner_radius + pad + 1;
    uint32_t mw = cache && w > cap ? (uint32_t)cap : w;
    uint32_t mh = cache && h > cap ? (uint32_t)cap : h;
    if (!cache || !shadow->pixels || shadow->width != mw + pad || shadow->height != mh + pad ||
        cache->radius != radius || cache->corner != corner_radius) {
        gfx_surface_destroy_ex(shadow);
        if (gfx_surface_create_ex(shadow, mw + pad, mh + pad)) return;
        gfx_clear(shadow, GFX_COLOR_TRANSPARENT);
        gfx_fill_rounded_rect(shadow, radius * 2, radius * 2, mw, mh, corner_radius, 0xffffffffu);
        if (gfx_blur_passes(shadow, radius, 2)) {
            gfx_surface_destroy_ex(shadow);
            return;
        }
        if (cache) {
            cache->radius = radius;
            cache->corner = corner_radius;
        }
    }

    /* Blit the blurred shadow onto the target surface with alpha */
    {
        int64_t sx = (int64_t)x + offset_x - (int32_t)(radius * 2);
        int64_t sy = (int64_t)y + offset_y - (int32_t)(radius * 2);

        int32_t dx0 = clamp_i(sx, 0, (int32_t)s->width);
        int32_t dy0 = clamp_i(sy, 0, (int32_t)s->height);
        int32_t dx1 = clamp_i(sx + (int32_t)shadow_w, 0, (int32_t)s->width);
        int32_t dy1 = clamp_i(sy + (int32_t)shadow_h, 0, (int32_t)s->height);

        for (row = dy0; row < dy1; row++) {
            uint32_t *dp = s->pixels + (uint32_t)row * s->stride;
            int32_t srow = row - sy;
            if (srow < 0 || (uint32_t)srow >= shadow_h) continue;
            const uint32_t *mask = shadow->pixels +
                mask_index(srow, shadow_h, shadow->height) * shadow->stride;

            for (col = dx0; col < dx1; col++) {
                int32_t scol = col - sx;
                uint32_t sp;
                uint32_t intensity, sa;

                if (scol < 0 || (uint32_t)scol >= shadow_w) continue;

                sp = mask[mask_index(scol, shadow_w, shadow->width)];
                intensity = (sp >> 16) & 0xFF;  /* red channel = blur intensity */
                sa = div255(intensity * master_a);  /* scale by master opacity */

                if (sa > 0) {
                    /* Blend shadow color at this alpha level */
                    uint32_t d = dp[col];
                    uint32_t inv_a = 255 - sa;
                    uint32_t dr = (d >> 16) & 0xFF;
                    uint32_t dg = (d >> 8)  & 0xFF;
                    uint32_t db =  d        & 0xFF;

                    uint32_t or_ = div255(sr * sa + dr * inv_a);
                    uint32_t og  = div255(sg * sa + dg * inv_a);
                    uint32_t ob  = div255(sb * sa + db * inv_a);

                    dp[col] = (0xFFu << 24) | (or_ << 16) | (og << 8) | ob;
                }
            }
        }
    }

    if (!cache) gfx_surface_destroy_ex(&temporary);
}

void gfx_drop_shadow(gfx_surface_t *s, int32_t x, int32_t y,
                     uint32_t w, uint32_t h, uint32_t radius, uint32_t corner_radius,
                     int32_t offset_x, int32_t offset_y, gfx_color_t color)
{
    gfx_cached_shadow(NULL, s, x, y, w, h, radius, corner_radius, offset_x, offset_y, color);
}

/* ---- Reveal highlight (radial glow following cursor) ---- */

void gfx_reveal_highlight(gfx_surface_t *s, int32_t rx, int32_t ry,
                           uint32_t rw, uint32_t rh,
                           int32_t mouse_x, int32_t mouse_y,
                           uint32_t glow_radius, gfx_color_t highlight)
{
    int32_t x0, y0, x1, y1;
    int32_t row, col;
    uint32_t hr, hg, hb;

    if (rw == 0 || rh == 0 || glow_radius == 0) return;

    /* Clip to surface and to rect bounds */
    x0 = clamp_i(rx, 0, (int32_t)s->width);
    y0 = clamp_i(ry, 0, (int32_t)s->height);
    x1 = clamp_i(rx + (int32_t)rw, 0, (int32_t)s->width);
    y1 = clamp_i(ry + (int32_t)rh, 0, (int32_t)s->height);
    if (x0 >= x1 || y0 >= y1) return;

    hr = GFX_RED(highlight);
    hg = GFX_GREEN(highlight);
    hb = GFX_BLUE(highlight);

    for (row = y0; row < y1; row++) {
        uint32_t *dp = s->pixels + (uint32_t)row * s->stride;
        int32_t dy = row - mouse_y;

        for (col = x0; col < x1; col++) {
            int32_t dx_val = col - mouse_x;
            uint32_t dist_sq = (uint32_t)(dx_val * dx_val + dy * dy);
            uint32_t dist = isqrt(dist_sq);

            if (dist < glow_radius) {
                /* Glow intensity falls off linearly with distance */
                uint32_t intensity = ((glow_radius - dist) * 255) / glow_radius;
                uint32_t alpha = div255(intensity * GFX_ALPHA(highlight));
                uint32_t d = dp[col];
                uint32_t inv_a = 255 - alpha;

                uint32_t dr = (d >> 16) & 0xFF;
                uint32_t dg = (d >> 8)  & 0xFF;
                uint32_t db =  d        & 0xFF;

                uint32_t or_ = div255(hr * alpha + dr * inv_a);
                uint32_t og  = div255(hg * alpha + dg * inv_a);
                uint32_t ob  = div255(hb * alpha + db * inv_a);

                dp[col] = (0xFFu << 24) | (or_ << 16) | (og << 8) | ob;
            }
        }
    }
}
