/* ============================================================================
 * image_scale.c -- Image scaling with bilinear interpolation & box filtering
 *
 * Scaling strategy:
 *   - Upscale or downscale ≤2x: bilinear interpolation (smooth)
 *   - Downscale >2x: box filter (averages source pixels -> sharper results)
 *
 * Fit modes:
 *   STRETCH -- distort to fill exact target dimensions
 *   FILL    -- scale to cover target, center-crop excess
 *   FIT     -- scale to fit inside target, letterbox with black
 *   CENTER  -- no scaling, center source on target canvas
 *   TILE    -- repeat source to fill target
 *
 * All math is integer-only (fixed-point 16.16).
 * Memory: uses the render-target allocator for all scaled pixels.
 * ============================================================================ */

#include "kernel/image.h"
#include "gfx.h"
#include "libc/string.h"
#include "kernel/klog.h"
#include "kernel/types.h"

/* ---- Fixed-point 16.16 helpers ---------------------------------------- */

#define FP_SHIFT  16
#define FP_ONE    (1u << FP_SHIFT)
#define FP_HALF   (1u << (FP_SHIFT - 1))

/* ---- Pixel helpers ---------------------------------------------------- */

/* Extract BGRA channels from a packed 0xAARRGGBB pixel */
static inline uint8_t px_b(uint32_t p) { return (uint8_t)(p);       }
static inline uint8_t px_g(uint32_t p) { return (uint8_t)(p >> 8);  }
static inline uint8_t px_r(uint32_t p) { return (uint8_t)(p >> 16); }
static inline uint8_t px_a(uint32_t p) { return (uint8_t)(p >> 24); }

static inline uint32_t px_pack(uint8_t b, uint8_t g, uint8_t r, uint8_t a)
{
    return (uint32_t)b | ((uint32_t)g << 8) |
           ((uint32_t)r << 16) | ((uint32_t)a << 24);
}

/* Fetch pixel with clamping (handles edge pixels) */
static inline uint32_t img_pixel(const image_t *img, int32_t x, int32_t y)
{
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if ((uint32_t)x >= img->width)  x = (int32_t)(img->width - 1);
    if ((uint32_t)y >= img->height) y = (int32_t)(img->height - 1);
    return img->pixels[y * img->width + x];
}

/* ---- Allocate output image -------------------------------------------- */

static int alloc_image(image_t *img, uint32_t w, uint32_t h)
{
    gfx_surface_t target;
    if (gfx_surface_create_ex(&target, w, h)) return -1;
    *img = (image_t){.width = w, .height = h, .pixels = target.pixels,
                    .alloc_size = w * h * 4u, .from_pmm = target.owner == GFX_PMM,
                    .from_surface = 1};
    return 0;
}

/* Clear image to black (0x00000000) */
static void clear_image(image_t *img)
{
    uint32_t count = img->width * img->height;
    uint32_t i;
    for (i = 0; i < count; i++)
        img->pixels[i] = 0xFF000000;  /* opaque black */
}

/* ---- Bilinear interpolation ------------------------------------------- */

/* Scale src into dst using bilinear interpolation.
 * src_x, src_y, src_w, src_h define the source region (in source pixels).
 * Output fills the entire dst image. */
static void scale_bilinear(gfx_surface_t *dst, const image_t *src,
                           int32_t src_x, int32_t src_y,
                           uint32_t src_w, uint32_t src_h)
{
    uint32_t dx, dy;
    /* Carry the division remainder so long spans land exactly on source
     * boundaries. The packed surface limit bounds each axis below 2^30. */
    uint64_t x_span = (uint64_t)src_w * FP_ONE;
    uint64_t x_step = x_span / dst->width;
    uint32_t x_rem = x_span % dst->width;

    for (dy = 0; dy < dst->height; dy++) {
        uint64_t y_num = (uint64_t)dy * src_h;
        uint64_t sy_fp = (y_num / dst->height) * FP_ONE +
                         ((y_num % dst->height) * FP_ONE) / dst->height;
        int32_t sy = (int32_t)(sy_fp >> FP_SHIFT) + src_y;
        uint32_t fy = sy_fp & (FP_ONE - 1);  /* fractional part */

        uint64_t sx_fp = 0;
        uint32_t rem = 0;
        for (dx = 0; dx < dst->width; dx++) {
            int32_t sx = (int32_t)(sx_fp >> FP_SHIFT) + src_x;
            uint32_t fx = sx_fp & (FP_ONE - 1);

            sx_fp += x_step;
            rem += x_rem;
            if (rem >= dst->width) {
                rem -= dst->width;
                ++sx_fp;
            }

            /* Fast path for exact pixel boundaries. */
            if (fx == 0 && fy == 0) {
                dst->pixels[dy * dst->stride + dx] = img_pixel(src, sx, sy);
                continue;
            }

            /* Clamp both taps to the crop, including one-pixel strips. */
            {
                int32_t nx = sx + ((uint32_t)(sx - src_x) + 1 < src_w);
                int32_t ny = sy + ((uint32_t)(sy - src_y) + 1 < src_h);
                uint32_t p00 = img_pixel(src, sx, sy);
                uint32_t p10 = img_pixel(src, nx, sy);
                uint32_t p01 = img_pixel(src, sx, ny);
                uint32_t p11 = img_pixel(src, nx, ny);

                /* Keep both fractional factors until the final rounding. */
                uint64_t ifx = FP_ONE - fx, ify = FP_ONE - fy;
                uint64_t w00 = ifx * ify, w10 = fx * ify;
                uint64_t w01 = ifx * fy, w11 = (uint64_t)fx * fy;
                uint8_t b = (uint8_t)((px_b(p00) * w00 + px_b(p10) * w10 +
                                       px_b(p01) * w01 + px_b(p11) * w11 + (1ull << 31)) >> 32);
                uint8_t g = (uint8_t)((px_g(p00) * w00 + px_g(p10) * w10 +
                                       px_g(p01) * w01 + px_g(p11) * w11 + (1ull << 31)) >> 32);
                uint8_t r = (uint8_t)((px_r(p00) * w00 + px_r(p10) * w10 +
                                       px_r(p01) * w01 + px_r(p11) * w11 + (1ull << 31)) >> 32);
                uint8_t a = (uint8_t)((px_a(p00) * w00 + px_a(p10) * w10 +
                                       px_a(p01) * w01 + px_a(p11) * w11 + (1ull << 31)) >> 32);
                dst->pixels[dy * dst->stride + dx] = px_pack(b, g, r, a);
            }
        }
    }
}

/* ---- Box filter downscaling ------------------------------------------- */

/* Average all source pixels that map to each destination pixel.
 * Produces sharper results than bilinear for >2x downscaling. */
static uint64_t scale_box(gfx_surface_t *dst, const image_t *src,
                      int32_t src_x, int32_t src_y,
                      uint32_t src_w, uint32_t src_h)
{
    uint32_t dx, dy;

    uint64_t samples = 0;
    uint32_t previous_y = src_h;
    for (dy = 0; dy < dst->height; dy++) {
        /* Source row range for this destination row */
        uint32_t sy0 = ((uint64_t)dy * src_h) / dst->height;
        uint32_t sy1 = ((uint64_t)(dy + 1) * src_h) / dst->height;
        /* A repeated start occurs only on an enlarged axis, where
         * every output in the run covers the same single input. */
        if (sy0 == previous_y) {
            memcpy(dst->pixels + dy * dst->stride, dst->pixels + (dy - 1) * dst->stride,
                   dst->width * sizeof(uint32_t));
            continue;
        }
        previous_y = sy0;
        uint32_t previous_x = src_w;
        if (sy1 == sy0) sy1 = sy0 + 1;

        for (dx = 0; dx < dst->width; dx++) {
            /* Source column range for this destination column */
            uint32_t sx0 = ((uint64_t)dx * src_w) / dst->width;
            uint32_t sx1 = ((uint64_t)(dx + 1) * src_w) / dst->width;
            if (sx0 == previous_x) {
                dst->pixels[dy * dst->stride + dx] = dst->pixels[dy * dst->stride + dx - 1];
                continue;
            }
            previous_x = sx0;
            if (sx1 == sx0) sx1 = sx0 + 1;

            /* Accumulate all source pixels in this box */
            uint64_t acc_b = 0, acc_g = 0, acc_r = 0, acc_a = 0;
            uint32_t count = 0;
            uint32_t sy, sx;

            for (sy = sy0; sy < sy1; sy++) {
                for (sx = sx0; sx < sx1; sx++) {
                    uint32_t p = img_pixel(src,
                                           (int32_t)(sx + (uint32_t)src_x),
                                           (int32_t)(sy + (uint32_t)src_y));
                    acc_b += px_b(p);
                    acc_g += px_g(p);
                    acc_r += px_r(p);
                    acc_a += px_a(p);
                    count++;
                }
            }

            samples += count;
            if (count > 0) {
                dst->pixels[dy * dst->stride + dx] = px_pack(
                    (uint8_t)(acc_b / count),
                    (uint8_t)(acc_g / count),
                    (uint8_t)(acc_r / count),
                    (uint8_t)(acc_a / count)
                );
            } else {
                dst->pixels[dy * dst->stride + dx] = 0xFF000000;
            }
        }
    }
    return samples;
}

#ifdef KERNEL_TESTS
uint64_t image_test_box_samples(gfx_surface_t *dst, const image_t *src)
{
    return scale_box(dst, src, 0, 0, src->width, src->height);
}
#endif

/* ---- Adaptive scaler: pick bilinear or box filter --------------------- */

static void scale_region(gfx_surface_t *dst, const image_t *src,
                         int32_t src_x, int32_t src_y,
                         uint32_t src_w, uint32_t src_h)
{
    /* Use box filter if downscaling by more than 2x in either dimension */
    int box_x = (src_w > dst->width  * 2);
    int box_y = (src_h > dst->height * 2);

    if (box_x || box_y) {
        scale_box(dst, src, src_x, src_y, src_w, src_h);
    } else {
        scale_bilinear(dst, src, src_x, src_y, src_w, src_h);
    }
}

/* ---- Fit mode implementations ----------------------------------------- */

/* STRETCH: distort to fill exact target dimensions */
static int fit_stretch(image_t *dst, const image_t *src,
                       uint32_t tw, uint32_t th)
{
    if (alloc_image(dst, tw, th) < 0) return -1;
    gfx_surface_t dest;
    gfx_surface_init(&dest, dst->pixels, tw, th, tw);
    scale_region(&dest, src, 0, 0, src->width, src->height);
    return 0;
}

/* FILL: scale to cover target, center-crop excess */
static int fit_fill(image_t *dst, const image_t *src,
                    uint32_t tw, uint32_t th)
{
    uint32_t crop_w, crop_h;
    int32_t crop_x, crop_y;

    if (alloc_image(dst, tw, th) < 0) return -1;

    crop_w = src->width;
    crop_h = src->height;
    if ((uint64_t)tw * src->height >= (uint64_t)th * src->width) {
        crop_h = (uint64_t)th * src->width / tw;
        if (!crop_h) crop_h = 1;
    } else {
        crop_w = (uint64_t)tw * src->height / th;
        if (!crop_w) crop_w = 1;
    }
    crop_x = (src->width - crop_w) / 2;
    crop_y = (src->height - crop_h) / 2;
    gfx_surface_t dest;
    gfx_surface_init(&dest, dst->pixels, tw, th, tw);
    scale_region(&dest, src, crop_x, crop_y, crop_w, crop_h);
    return 0;
}

/* FIT: scale to fit within target, letterbox with black */
static int fit_fit(image_t *dst, const image_t *src,
                   uint32_t tw, uint32_t th)
{
    gfx_surface_t target, view;
    uint32_t w = tw, h = th;
    if (alloc_image(dst, tw, th) < 0) return -1;
    clear_image(dst);
    if ((uint64_t)tw * src->height <= (uint64_t)th * src->width) {
        h = (uint64_t)src->height * tw / src->width;
        if (!h) h = 1;
    } else {
        w = (uint64_t)src->width * th / src->height;
        if (!w) w = 1;
    }
    gfx_surface_init(&target, dst->pixels, tw, th, tw);
    if (gfx_surface_view(&view, &target, (tw - w) / 2, (th - h) / 2, w, h)) {
        image_free(dst);
        return -1;
    }
    scale_region(&view, src, 0, 0, src->width, src->height);
    return 0;
}

/* CENTER: no scaling, center on canvas with black fill */
static int fit_center(image_t *dst, const image_t *src,
                      uint32_t tw, uint32_t th)
{
    int32_t off_x, off_y;
    uint32_t copy_w, copy_h;
    uint32_t src_x, src_y;
    uint32_t dy, dx;

    if (alloc_image(dst, tw, th) < 0) return -1;
    clear_image(dst);

    /* Compute centering offsets */
    off_x = ((int32_t)tw - (int32_t)src->width)  / 2;
    off_y = ((int32_t)th - (int32_t)src->height) / 2;

    /* Source/dest coordinates for the overlap region */
    src_x = (off_x < 0) ? (uint32_t)(-off_x) : 0;
    src_y = (off_y < 0) ? (uint32_t)(-off_y) : 0;
    copy_w = src->width - src_x;
    copy_h = src->height - src_y;

    if (off_x < 0) off_x = 0;
    if (off_y < 0) off_y = 0;

    if ((uint32_t)off_x + copy_w > tw) copy_w = tw - (uint32_t)off_x;
    if ((uint32_t)off_y + copy_h > th) copy_h = th - (uint32_t)off_y;

    for (dy = 0; dy < copy_h; dy++) {
        for (dx = 0; dx < copy_w; dx++) {
            dst->pixels[((uint32_t)off_y + dy) * tw + ((uint32_t)off_x + dx)] =
                src->pixels[(src_y + dy) * src->width + (src_x + dx)];
        }
    }

    return 0;
}

/* TILE: repeat source pattern to fill target */
static int fit_tile(image_t *dst, const image_t *src,
                    uint32_t tw, uint32_t th)
{
    uint32_t dy, dx;

    if (alloc_image(dst, tw, th) < 0) return -1;

    for (dy = 0; dy < th; dy++) {
        uint32_t sy = dy % src->height;
        for (dx = 0; dx < tw; dx++) {
            uint32_t sx = dx % src->width;
            dst->pixels[dy * tw + dx] =
                src->pixels[sy * src->width + sx];
        }
    }

    return 0;
}

/* ---- Public API ------------------------------------------------------- */

int image_scale(image_t *dst, const image_t *src,
                uint32_t target_w, uint32_t target_h, image_fit_t mode)
{
    int result;

    if (!dst || !src || dst == src || !src->pixels || !src->width || !src->height ||
        (uint64_t)src->width * src->height > 0xffffffffu / 4u || target_w == 0 || target_h == 0)
        return -1;

    *dst = (image_t){0};

    switch (mode) {
    case IMAGE_FIT_STRETCH: result = fit_stretch(dst, src, target_w, target_h); break;
    case IMAGE_FIT_FILL:    result = fit_fill(dst, src, target_w, target_h);    break;
    case IMAGE_FIT_FIT:     result = fit_fit(dst, src, target_w, target_h);     break;
    case IMAGE_FIT_CENTER:  result = fit_center(dst, src, target_w, target_h);  break;
    case IMAGE_FIT_TILE:    result = fit_tile(dst, src, target_w, target_h);    break;
    default:
        klog(LOG_ERROR, "IMG", "scale: unknown fit mode %d", (int)mode);
        return -1;
    }

    if (result == 0) {
        klog(LOG_INFO, "IMG", "Scaled %ux%u -> %ux%u (mode %d, %s)",
               src->width, src->height, dst->width, dst->height,
               (int)mode, dst->from_pmm ? "PMM" : "heap");
    }

    return result;
}
