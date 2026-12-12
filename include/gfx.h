/* ============================================================================
 * gfx.h -- 2D Compositing Library: Core Types and Primitives
 *
 * Provides a hardware-independent surface abstraction for 2D rendering.
 * All drawing operations target a `gfx_surface_t` which can represent
 * the framebuffer back buffer, an off-screen sprite, a window buffer, etc.
 *
 * Color format: 0xAARRGGBB (alpha in high byte, blue in low byte)
 * ============================================================================ */

#pragma once

#include "kernel/types.h"

/* ---- Color type and macros ---- */

typedef uint32_t gfx_color_t;

/* Construct a color from RGBA components (0–255 each) */
#define GFX_RGBA(r, g, b, a) \
    ((gfx_color_t)(((uint32_t)(a) << 24) | ((uint32_t)(r) << 16) | \
                   ((uint32_t)(g) << 8)  | ((uint32_t)(b))))

/* Construct an opaque color from RGB */
#define GFX_RGB(r, g, b) GFX_RGBA((r), (g), (b), 0xFF)

/* Extract individual channels */
#define GFX_ALPHA(c)  (((c) >> 24) & 0xFF)
#define GFX_RED(c)    (((c) >> 16) & 0xFF)
#define GFX_GREEN(c)  (((c) >> 8)  & 0xFF)
#define GFX_BLUE(c)   ((c)         & 0xFF)

/* Common colors */
#define GFX_COLOR_TRANSPARENT  GFX_RGBA(0, 0, 0, 0)
#define GFX_COLOR_BLACK        GFX_RGB(0, 0, 0)
#define GFX_COLOR_WHITE        GFX_RGB(255, 255, 255)
#define GFX_COLOR_RED          GFX_RGB(255, 0, 0)
#define GFX_COLOR_GREEN        GFX_RGB(0, 255, 0)
#define GFX_COLOR_BLUE         GFX_RGB(0, 0, 255)

/* ---- Surface ---- */

/* Owned targets are tightly packed and uint32_t aligned. The heap ceiling is
 * inclusive. Larger targets use contiguous PMM pages through the HHDM. */
#define GFX_HEAP_LIMIT 4096u

/* Drain PMM diagnostics outside the timed composition path. */
void gfx_surface_report(void);
#ifdef KERNEL_TESTS
int64_t gfx_test_pending_runs(void);
#endif
typedef enum { GFX_BORROWED, GFX_HEAP, GFX_PMM } gfx_owner_t;
typedef struct gfx_surface {
    uint32_t   *pixels;   /* ARGB pixel data */
    uint32_t    width;    /* surface width in pixels */
    uint32_t    height;   /* surface height in pixels */
    uint32_t    stride;   /* pixels per row (may be > width for alignment) */
    gfx_owner_t owner;
    /* Views inherit the complete root layout, including unchanged stride.
     * The base alone cannot identify which pages a strided layout maps. */
    const uint32_t *storage;
    uint32_t storage_width, storage_height;
    struct gfx_state *state; /* NULL for plain surfaces and storage views. */
} gfx_surface_t;

/* Within one target each pixel must have distinct storage. Different mappings
 * of the same backing may be used as separate targets. Blits between them
 * preserve source samples even when virtual address ranges differ.
 * Pass an unused output descriptor. Never copy an owner to share pixels.
 * Views are borrowed and their parent storage must outlive them.
 * Creation and view return zero on success, -1 for invalid input or OOM. */
int gfx_surface_create_ex(gfx_surface_t *out, uint32_t w, uint32_t h);
void gfx_surface_destroy_ex(gfx_surface_t *s);
int gfx_surface_view(gfx_surface_t *out, const gfx_surface_t *parent,
                     uint32_t x, uint32_t y, uint32_t w, uint32_t h);

typedef struct {
    gfx_surface_t surface;
    int32_t x, y;
} gfx_layer_t;

/* Zero-initialize one per compositor layer. Only its rendering thread may
 * update or destroy it. Both backing stores are owned by the cache. */
typedef struct {
    gfx_layer_t result;
    gfx_surface_t backdrop;
    uint32_t dirty_x, dirty_y, dirty_w, dirty_h; /* Relative to result, only on refresh. */
    gfx_color_t tint;
    uint8_t opacity, radius, noise, valid;
} gfx_cached_layer_t;

void gfx_cache_destroy(gfx_cached_layer_t *cache);
/* Call after composing the backdrop, before drawing foreground content.
 * Returns 1 on reuse, 0 on refresh, -1 on failure (solid tint fallback). */
int gfx_cached_acrylic(gfx_cached_layer_t *cache, gfx_surface_t *dst,
                       int32_t x, int32_t y, uint32_t w, uint32_t h,
                       gfx_color_t tint, uint8_t opacity, uint8_t radius, uint8_t noise);

/* Initialize a surface from an existing pixel buffer */
void gfx_surface_init(gfx_surface_t *s, uint32_t *pixels,
                       uint32_t w, uint32_t h, uint32_t stride);

/* Compatibility entry points use the same ownership rules. */
int gfx_surface_create(gfx_surface_t *s, uint32_t w, uint32_t h);

/* Free a surface allocated with gfx_surface_create */
void gfx_surface_destroy(gfx_surface_t *s);

/* Clear the entire surface to a solid color */
void gfx_clear(gfx_surface_t *s, gfx_color_t color);

/* ---- Drawing primitives ---- */

/* Solid filled rectangle */
void gfx_fill_rect(gfx_surface_t *s, int32_t x, int32_t y,
                    uint32_t w, uint32_t h, gfx_color_t color);

/* Outline rectangle with configurable thickness */
void gfx_draw_rect(gfx_surface_t *s, int32_t x, int32_t y,
                    uint32_t w, uint32_t h, uint32_t thickness,
                    gfx_color_t color);

/* Filled rounded rectangle (anti-aliased corners) */
void gfx_fill_rounded_rect(gfx_surface_t *s, int32_t x, int32_t y,
                            uint32_t w, uint32_t h, uint32_t radius,
                            gfx_color_t color);

/* Outline rounded rectangle */
void gfx_draw_rounded_rect(gfx_surface_t *s, int32_t x, int32_t y,
                            uint32_t w, uint32_t h, uint32_t radius,
                            uint32_t thickness, gfx_color_t color);

/* Filled circle */
void gfx_fill_circle(gfx_surface_t *s, int32_t cx, int32_t cy,
                      int32_t r, gfx_color_t color);

/* Line (Bresenham with configurable thickness) */
void gfx_draw_line(gfx_surface_t *s, int32_t x0, int32_t y0,
                    int32_t x1, int32_t y1, uint32_t thickness,
                    gfx_color_t color);

/* Put a single pixel (with bounds checking) */
void gfx_put_pixel(gfx_surface_t *s, int32_t x, int32_t y, gfx_color_t color);

/* Alpha-blend a pixel onto the surface */
void gfx_blend_pixel(gfx_surface_t *s, int32_t x, int32_t y, gfx_color_t color);

/* ---- Alpha blending & compositing ---- */

/* Blits expect premultiplied ARGB. Snapshot possible overlap before writing,
 * including borrowed mappings whose physical independence is unknown.
 * A snapshot allocation failure logs an error without drawing.
 * Blit a region from src surface to dst surface with per-pixel alpha blending.
 * Copies src region (sx,sy,w,h) to dst at (dx,dy). */
void gfx_blit(gfx_surface_t *dst, int32_t dx, int32_t dy,
              const gfx_surface_t *src, int32_t sx, int32_t sy,
              uint32_t w, uint32_t h);

/* Blit entire src surface to dst with an additional global alpha multiplier.
 * alpha: 0 = fully transparent, 255 = fully opaque. */
void gfx_blit_alpha(gfx_surface_t *dst, int32_t dx, int32_t dy,
                    const gfx_surface_t *src, uint8_t alpha);

/* Fill a rectangle using the alpha channel from the color.
 * Each pixel is alpha-blended onto the existing surface content. */
void gfx_fill_rect_alpha(gfx_surface_t *s, int32_t x, int32_t y,
                          uint32_t w, uint32_t h, gfx_color_t color);

/* ---- Gradients ---- */

/* Gradient direction */
typedef enum {
    GFX_GRAD_VERTICAL,    /* top-to-bottom */
    GFX_GRAD_HORIZONTAL   /* left-to-right */
} gfx_grad_dir_t;

/* Gradient descriptor */
typedef struct gfx_gradient {
    gfx_color_t   start;      /* color at position 0 */
    gfx_color_t   end;        /* color at position 1 */
    gfx_grad_dir_t direction; /* vertical or horizontal */
} gfx_gradient_t;

/* Fill a rectangle with a linear gradient */
void gfx_fill_gradient_rect(gfx_surface_t *s, int32_t x, int32_t y,
                             uint32_t w, uint32_t h,
                             const gfx_gradient_t *grad);

/* Fill a rounded rectangle with a linear gradient */
void gfx_fill_gradient_rounded(gfx_surface_t *s, int32_t x, int32_t y,
                                uint32_t w, uint32_t h, uint32_t radius,
                                const gfx_gradient_t *grad);

/* Fill a radial gradient (circle): center_color at cx,cy → edge_color at radius */
void gfx_fill_radial_gradient(gfx_surface_t *s, int32_t cx, int32_t cy,
                               uint32_t radius,
                               gfx_color_t center_color,
                               gfx_color_t edge_color);

/* ---- Blur & Material Effects ---- */

/* Separable box blur. Returns -1 on allocation failure without writing. */
int gfx_blur_passes(gfx_surface_t *s, uint32_t radius, unsigned passes);
int gfx_blur_rect(gfx_surface_t *s, int32_t x, int32_t y,
                    uint32_t w, uint32_t h, uint32_t radius);

/* Acrylic effect: blur + noise + tint overlay.
 * opacity: 0=no tint, 255=fully tinted. */
void gfx_acrylic(gfx_surface_t *s, int32_t x, int32_t y,
                  uint32_t w, uint32_t h,
                  gfx_color_t tint, uint8_t opacity,
                  uint32_t blur_radius);

/* Mica effect: sample wallpaper + desaturate 80% + tint with theme color */
void gfx_mica(gfx_surface_t *s, int32_t x, int32_t y,
               uint32_t w, uint32_t h,
               const gfx_surface_t *wallpaper, gfx_color_t tint);

typedef struct {
    gfx_surface_t mask;
    uint32_t radius, corner;
} gfx_shadow_t;

/* Zero-initialize once. Release mask with gfx_surface_destroy_ex at teardown. */
void gfx_cached_shadow(gfx_shadow_t *cache, gfx_surface_t *s, int32_t x, int32_t y,
                       uint32_t w, uint32_t h, uint32_t radius, uint32_t corner_radius,
                       int32_t offset_x, int32_t offset_y, gfx_color_t color);

/* Multi-layer drop shadow (blurred rounded rect composited behind element) */
void gfx_drop_shadow(gfx_surface_t *s, int32_t x, int32_t y,
                      uint32_t w, uint32_t h, uint32_t radius,
                      uint32_t corner_radius,
                      int32_t offset_x, int32_t offset_y,
                      gfx_color_t color);

/* Reveal highlight: radial glow following cursor within a bounding rect */
void gfx_reveal_highlight(gfx_surface_t *s, int32_t rx, int32_t ry,
                           uint32_t rw, uint32_t rh,
                           int32_t mouse_x, int32_t mouse_y,
                           uint32_t glow_radius, gfx_color_t highlight);

/* ---- Dirty Rectangle Tracker ---- */

#define GFX_MAX_DIRTY  32

typedef struct gfx_dirty_tracker {
    struct {
        int32_t  x, y;
        uint32_t w, h;
    } rects[GFX_MAX_DIRTY];
    uint32_t count;
} gfx_dirty_tracker_t;

/* Reset the dirty tracker */
void gfx_dirty_reset(gfx_dirty_tracker_t *dt);

/* Mark a rectangular region as dirty */
void gfx_dirty_add(gfx_dirty_tracker_t *dt, int32_t x, int32_t y,
                    uint32_t w, uint32_t h);

/* Get the bounding box of all dirty regions.
 * Returns 0 if no dirty regions, 1 if a bounding box was computed. */
int gfx_dirty_bounds(gfx_dirty_tracker_t *dt, int32_t *x, int32_t *y,
                     uint32_t *w, uint32_t *h);
