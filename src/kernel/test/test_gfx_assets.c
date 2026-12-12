#ifdef KERNEL_TESTS
#include "kernel/test/test.h"
#include "kernel/mm/heap.h"
#include "kernel/image.h"
#include "kernel/drivers/framebuffer.h"
#include "kernel/mm/pmm.h"
#include "desktop/wm.h"
#include "gfx.h"
#include "cursor.h"
#include "ico.h"
#include "desktop/desktop.h"
#include "libc/string.h"

static void test_fit(void)
{
    uint32_t pixels[36];
    image_t src = {.width = 6, .height = 6, .pixels = pixels};
    image_t dst = {0};
    for (unsigned i = 0; i < 36; ++i)
        pixels[i] = 0xff000000u | i;
    kmalloc_fail_countdown_set(2);
    int rc = image_scale(&dst, &src, 4, 2, IMAGE_FIT_FIT);
    kmalloc_fail_countdown_clear();
    TEST_ASSERT_EQ(rc, 0, "FIT needs only one allocation");
    if (!rc) {
        TEST_ASSERT_EQ(dst.pixels[0], 0xff000000u, "left margin");
        TEST_ASSERT_EQ(dst.pixels[1], 0xff000007u, "first 3x3 box average");
        TEST_ASSERT_EQ(dst.pixels[2], 0xff00000au, "second 3x3 box average");
        TEST_ASSERT_EQ(dst.pixels[3], 0xff000000u, "right margin");
        TEST_ASSERT_EQ(dst.pixels[5], 0xff000019u, "second row respects stride");
        TEST_ASSERT_EQ(dst.pixels[6], 0xff00001cu, "last box average");
        image_free(&dst);
    }
    /* The canvas would select bilinear. Only the fitted view crosses
     * the box threshold, once for each axis. */
    for (unsigned vertical = 0; vertical < 2; ++vertical) {
        src.width = vertical ? 4 : 5;
        src.height = vertical ? 5 : 4;
        rc = image_scale(&dst, &src, vertical ? 2 : 3, vertical ? 3 : 2, IMAGE_FIT_FIT);
        TEST_ASSERT_EQ(rc, 0, "fit 2x2 inside a six-pixel canvas");
        if (!rc) {
            TEST_ASSERT_EQ(dst.pixels[0], vertical ? 0xff000002u : 0xff000003u,
                           "view dimensions select box filtering");
            TEST_ASSERT_EQ(dst.pixels[5], 0xff000000u, "trailing margin");
            image_free(&dst);
        }
    }
    src.width = src.height = 2;
    pixels[0] = 0xff000000;
    pixels[1] = 0xff000040;
    pixels[2] = 0xff000080;
    pixels[3] = 0xff0000c0;
    rc = image_scale(&dst, &src, 6, 4, IMAGE_FIT_FIT);
    TEST_ASSERT_EQ(rc, 0, "bilinear FIT");
    if (!rc) {
        TEST_ASSERT_EQ(dst.pixels[5], 0xff000000u, "bilinear right margin");
        TEST_ASSERT_EQ(dst.pixels[2], 0xff000020u, "horizontal blend");
        TEST_ASSERT_EQ(dst.pixels[8], 0xff000060u, "four samples in second row");
        TEST_ASSERT_EQ(dst.pixels[15], pixels[3], "bilinear row stride");
        image_free(&dst);
    }
    rc = image_scale(&dst, &src, 3, 1, IMAGE_FIT_FIT);
    TEST_ASSERT_EQ(rc, 0, "exact twofold reduction");
    if (!rc) {
        TEST_ASSERT_EQ(dst.pixels[1], pixels[0], "2x still uses bilinear");
        image_free(&dst);
    }
    for (unsigned i = 0; i < 4; ++i) pixels[i] = 0xffffffffu;
    rc = image_scale(&dst, &src, 3, 3, IMAGE_FIT_FIT);
    TEST_ASSERT_EQ(rc, 0, "fractional enlargement");
    if (!rc) {
        TEST_ASSERT_EQ(dst.pixels[4], 0xffffffffu, "constant opaque white");
        image_free(&dst);
    }
    pixels[1] = 0xff000000u;
    for (unsigned vertical = 0; vertical < 2; ++vertical) {
        src.width = vertical ? 1 : 3;
        src.height = vertical ? 3 : 1;
        rc = image_scale(&dst, &src, vertical ? 4 : 2, vertical ? 2 : 4, IMAGE_FIT_FILL);
        TEST_ASSERT_EQ(rc, 0, "one-pixel crop");
        if (!rc) {
            TEST_ASSERT_EQ(dst.pixels[7], pixels[1], "discarded pixels excluded from blend");
            image_free(&dst);
        }
    }
}

static void test_cursor_storage(void)
{
    /* Xcursor header and one image whose actual dimensions exceed the
     * nominal size. Exercise both sides of the saved-under limit. */
    gfx_surface_t fixture;
    int rc = gfx_surface_create_ex(&fixture, 16 + 49 * 49, 1);
    TEST_ASSERT_EQ(rc, 0, "cursor fixture storage");
    if (rc) return;
    gfx_clear(&fixture, 0);
    uint32_t *words = fixture.pixels;
    words[0] = 0x72756358;
    words[1] = 16;
    words[3] = 1;
    words[4] = words[8] = 0xfffd0002;
    words[5] = words[9] = 32;
    words[6] = 28;
    words[7] = 36;
    words[11] = words[12] = 32;
    words[16 + 32 * 32 - 1] = 0xff102030;
    uint32_t last = 0;
    TEST_ASSERT_EQ(cursor_test_decode((uint8_t *)words, fixture.width * 4, &last), 0, "32px cursor");
    TEST_ASSERT_EQ(last, 0xff102030, "final pixel copied");
    words[5] = words[9] = 24;
    words[11] = words[12] = 48;
    words[16 + 48 * 48 - 1] = 0xff405060;
    uint64_t before = pmm_get_used_frames();
    pmm_alloc_fail_next();
    rc = cursor_test_decode((uint8_t *)words, fixture.width * 4, &last);
    pmm_alloc_fail_countdown_clear();
    TEST_ASSERT_EQ(rc, -1, "PMM cursor allocation failure");
    TEST_ASSERT_EQ(pmm_get_used_frames(), before, "failed cursor keeps no frames");
    TEST_ASSERT_EQ(cursor_test_decode((uint8_t *)words, fixture.width * 4, &last), 0, "48px cursor");
    TEST_ASSERT_EQ(last, 0xff405060, "actual extent of nominal 24px cursor");
    TEST_ASSERT_EQ(pmm_get_used_frames(), before, "cursor releases its PMM run");
    words[13] = 48;
    TEST_ASSERT_EQ(cursor_test_decode((uint8_t *)words, fixture.width * 4, &last), -1, "hotspot outside");
    words[13] = 0;
    words[11] = words[12] = 49;
    TEST_ASSERT_EQ(cursor_test_decode((uint8_t *)words, fixture.width * 4, &last), -1, "exceeds saved area");
    gfx_surface_destroy_ex(&fixture);
}

static void test_targets(void)
{
    gfx_surface_t target, view;
    TEST_ASSERT_EQ(pmm_frames_for_bytes(0xfffffffcu), 1048576, "largest packed image rounds up");
    TEST_ASSERT(gfx_surface_create_ex(&target, 0, 1) < 0, "empty target rejected");
    TEST_ASSERT(gfx_surface_create_ex(&target, 0x80000001u, 2) < 0, "wrapped product rejected");
    TEST_ASSERT_NULL(target.pixels, "failed create leaves no owner");
    int rc = gfx_surface_create_ex(&target, 32, 32);
    TEST_ASSERT_EQ(rc, 0, "one-page target");
    if (rc) return;
    TEST_ASSERT_EQ(target.owner, GFX_HEAP, "4096 bytes use heap");
    TEST_ASSERT(gfx_surface_view(&view, &target, 31, 2, 2, 1) < 0, "right overflow");
    TEST_ASSERT(gfx_surface_view(&view, &target, 1, 1, 1, 0xffffffffu) < 0, "height overflow");
    TEST_ASSERT(gfx_surface_view(&target, &target, 0, 0, 1, 1) < 0, "owner preserved");
    gfx_clear(&target, 7);
    rc = gfx_surface_view(&view, &target, 2, 3, 2, 2);
    TEST_ASSERT_EQ(rc, 0, "borrow atlas rectangle");
    if (!rc) {
        TEST_ASSERT_EQ(view.owner, GFX_BORROWED, "view cannot release its parent");
        TEST_ASSERT_EQ(view.stride, 32, "view preserves pitch");
        gfx_clear(&view, 3);
        gfx_surface_destroy(&view);
        TEST_ASSERT_EQ(target.pixels[98], 3, "view origin");
        TEST_ASSERT_EQ(target.pixels[131], 3, "view last pixel");
        TEST_ASSERT_EQ(target.pixels[100], 7, "row padding untouched");
    }
    gfx_surface_destroy_ex(&target);
    gfx_surface_destroy_ex(&target);
    TEST_ASSERT_NULL(target.pixels, "idempotent teardown");
    uint64_t before = pmm_get_used_frames();
    rc = gfx_surface_create(&target, 3840, 2160);
    TEST_ASSERT_EQ(rc, 0, "4K offscreen allocation");
    if (!rc) {
        TEST_ASSERT_EQ(target.owner, GFX_PMM, "4K uses PMM");
        TEST_ASSERT_EQ((uintptr_t)target.pixels & 4095u, 0, "page alignment");
        TEST_ASSERT_EQ(gfx_surface_view(&view, &target, 0, 0, 1, 1), 0, "PMM view");
        gfx_surface_destroy_ex(&view);
        TEST_ASSERT_EQ(pmm_get_used_frames(), before + 8100, "parent frames retained");
        gfx_put_pixel(&target, 3839, 2159, 42);
        TEST_ASSERT_EQ(target.pixels[3840 * 2160 - 1], 42, "4K last pixel");
        gfx_surface_destroy_ex(&target);
        TEST_ASSERT_EQ(pmm_get_used_frames(), before, "all 4K frames released");
    }
}

static void test_frost(void)
{
    gfx_cached_layer_t cache = {0};
    uint32_t pixels[8 * 10], first[8 * 10];
    gfx_surface_t screen = {.pixels = pixels, .width = 10, .height = 8, .stride = 10};
    int rc;
    for (unsigned warm = 0; warm <= 1; ++warm) {
        for (unsigned fail = 1; fail <= (warm ? 3u : 5u); ++fail) {
            if (warm) {
                gfx_clear(&screen, 0xff101010u);
                TEST_ASSERT_EQ(gfx_cached_acrylic(&cache, &screen, 1, 0, 8, 8, 0xff202020u, 128, 2, 6),
                               0, "publish initial cache");
            }
            gfx_clear(&screen, 0xff808080u);
            kmalloc_fail_countdown_set(fail);
            rc = gfx_cached_acrylic(&cache, &screen, 1, 0, 8, 8, 0xff202020u, 128, 2, 6);
            kmalloc_fail_countdown_clear();
            if (fail > (warm ? 1u : 3u)) {
                TEST_ASSERT_EQ(rc, 0, "three passes share one scratch allocation");
                gfx_cache_destroy(&cache);
                continue;
            }
            TEST_ASSERT_EQ(rc, -1, "backing or scratch OOM");
            TEST_ASSERT_EQ(cache.valid, 0, "failed render is never published");
            TEST_ASSERT_EQ(pixels[1], 0xff202020u, "solid fallback");
            if (!warm && fail <= 2) {
                TEST_ASSERT_NULL(cache.backdrop.pixels, "no partial backdrop");
                TEST_ASSERT_NULL(cache.result.surface.pixels, "no partial output");
            }
            for (int hit = 0; hit <= 1; ++hit) {
                gfx_clear(&screen, 0xff808080u);
                rc = gfx_cached_acrylic(&cache, &screen, 1, 0, 8, 8, 0xff202020u, 128, 2, 6);
                TEST_ASSERT_EQ(rc, hit, "retry then reuse");
            }
            gfx_cache_destroy(&cache);
        }
    }
    gfx_clear(&screen, 0xff808080u);
    TEST_ASSERT_EQ(gfx_cached_acrylic(&cache, &screen, 1, 0, 8, 8, 0xff202020u, 128, 2, 6),
                   0, "fresh cache");
    TEST_ASSERT_NEQ(pixels[1], pixels[2], "fixed grain varies across pixels");
    memcpy(first, pixels, sizeof(first));
    gfx_clear(&screen, 0xff808080u);
    pixels[0] = 123;
    rc = gfx_cached_acrylic(&cache, &screen, 1, 0, 8, 8, 0xff202020u, 128, 2, 6);
    TEST_ASSERT_EQ(rc, 1, "outside damage reuses frost");
    TEST_ASSERT_EQ(pixels[0], 123, "padding preserved");
    TEST_ASSERT_EQ(pixels[1], first[1], "cached pixels restored");
    gfx_clear(&screen, 0xff808080u);
    pixels[78] = 0xffffffffu;
    TEST_ASSERT_EQ(gfx_cached_acrylic(&cache, &screen, 1, 0, 8, 8, 0xff202020u, 128, 2, 6),
                   0, "last backdrop pixel invalidates");
    gfx_cache_destroy(&cache);
    gfx_clear(&screen, 0xff808080u);
    gfx_cached_acrylic(&cache, &screen, 1, 0, 8, 8, 0xff202020u, 128, 2, 6);
    TEST_ASSERT_EQ(memcmp(first, pixels, sizeof(first)), 0, "fresh render has identical grain");
    gfx_clear(&screen, 0xff808080u);
    TEST_ASSERT_EQ(gfx_cached_acrylic(&cache, &screen, 1, 0, 8, 8, 0xff202020u, 128, 2, 0),
                   0, "recipe change invalidates");
    gfx_cache_destroy(&cache);
    /* Three box passes across a black/white edge yield 79 and 88 at x=48.
     * Tint and the first grain entry (-4) produce 41 and 44 respectively. */
    uint32_t edge[128];
    gfx_surface_t strip = {.pixels = edge, .width = 128, .height = 1, .stride = 128};
    for (unsigned i = 0; i < 2; ++i) {
        desktop_glass_t kind = i ? GLASS_START : GLASS_TASKBAR;
        for (unsigned x = 0; x < 128; ++x) edge[x] = x < 64 ? 0xff000000u : 0xffffffffu;
        TEST_ASSERT_EQ(desktop_draw_glass(&strip, kind, 0, 0, 128, 1), 0, "frost edge");
        TEST_ASSERT_EQ(edge[48], i ? 0xff2c2c2cu : 0xff292929u, "blur, tint and grain");
        desktop_release_glass(kind);
    }
    for (unsigned i = 0; i < GLASS_COUNT; ++i) {
        gfx_clear(&screen, 0xff808080u);
        TEST_ASSERT_EQ(desktop_draw_glass(&screen, i, -2, 0, 8, 8), 0, "clipped shell layer");
        gfx_clear(&screen, 0xff808080u);
        TEST_ASSERT_EQ(desktop_draw_glass(&screen, i, -2, 0, 8, 8), 1, "shell layer reused");
        desktop_release_glass(i);
    }
}

static void test_mixed_scale(void)
{
    uint32_t source[12], output[32];
    for (unsigned i = 0; i < 12; ++i) source[i] = 0xff000000u | i;
    for (unsigned vertical = 0; vertical < 2; ++vertical) {
        image_t src = {.pixels = source, .width = vertical ? 1 : 12, .height = vertical ? 12 : 1};
        gfx_surface_t dst;
        gfx_surface_init(&dst, output, vertical ? 8 : 4, vertical ? 4 : 8, vertical ? 8 : 4);
        TEST_ASSERT_EQ(image_test_box_samples(&dst, &src), 12, "sample each source pixel once");
        for (unsigned i = 0; i < 32; ++i) {
            unsigned box = vertical ? i / 8 : i % 4;
            TEST_ASSERT_EQ(output[i], source[3 * box + 1], "repeat the box average");
        }
    }
}

static void test_shadow_reuse(void)
{
    gfx_surface_t target, reference;
    gfx_shadow_t cache = {0};
    uint64_t frames = pmm_get_used_frames();
    int rc = gfx_surface_create_ex(&target, 150, 120);
    TEST_ASSERT_EQ(rc, 0, "shadow target");
    if (rc) return;
    rc = gfx_surface_create_ex(&reference, 150, 120);
    TEST_ASSERT_EQ(rc, 0, "shadow reference");
    if (!rc) {
        gfx_clear(&target, 0xffffffffu);
        gfx_cached_shadow(&cache, &target, 12, 12, 100, 80, 5, 8, 0, 2, 0x78000000);
        gfx_clear(&target, 0xffffffffu);
        gfx_clear(&reference, 0xffffffffu);
        gfx_drop_shadow(&reference, 20, 15, 100, 80, 5, 8, 0, 2, 0x78000000);
        pmm_alloc_fail_next();
        gfx_cached_shadow(&cache, &target, 20, 15, 100, 80, 5, 8, 0, 2, 0x78000000);
        pmm_alloc_fail_countdown_clear();
        TEST_ASSERT_NEQ(target.pixels[50 * 150 + 50], 0xffffffffu, "drag reuses shadow");
        TEST_ASSERT_EQ(memcmp(target.pixels, reference.pixels, 150 * 120 * 4), 0, "translated shadow");
        gfx_clear(&target, 0xffffffffu);
        gfx_clear(&reference, 0xffffffffu);
        gfx_cached_shadow(&cache, &target, -5, 2, 110, 90, 10, 7, 0, 3, 0x40000000);
        gfx_drop_shadow(&reference, -5, 2, 110, 90, 10, 7, 0, 3, 0x40000000);
        TEST_ASSERT_EQ(memcmp(target.pixels, reference.pixels, 150 * 120 * 4), 0, "focus and size change");
        gfx_surface_destroy_ex(&cache.mask);
        gfx_surface_destroy_ex(&reference);
    }
    gfx_surface_destroy_ex(&target);
    TEST_ASSERT_EQ(pmm_get_used_frames(), frames, "release shadow mask");
}

static void test_frost_regions(void)
{
    gfx_surface_t screen;
    int rc = gfx_surface_create_ex(&screen, 75, 63);
    TEST_ASSERT_EQ(rc, 0, "strided backdrop");
    if (rc) return;
    gfx_cached_layer_t cache = {0};
    for (unsigned step = 0; step < 4; ++step) {
        gfx_cached_layer_t reference = {0};
        for (unsigned i = 0; i < 75 * 63; ++i)
            screen.pixels[i] = 0xff000000u | (i * 31501u);
        if (step) screen.pixels[30 * 75 + 31] = 0xffffffffu;
        if (step > 1) screen.pixels[34 * 75 + 43] = 0xff000000u;
        if (step > 2) screen.pixels[75 + 2] = 0xffffffffu;
        rc = gfx_cached_acrylic(&reference, &screen, 2, 1, 70, 60, 0xff102030u, 91, 3, 6);
        TEST_ASSERT_EQ(rc, 0, "cold reference");
        if (!rc) {
            rc = gfx_cached_acrylic(&cache, &reference.backdrop, 0, 0, 70, 60, 0xff102030u, 91, 3, 6);
            TEST_ASSERT_EQ(rc, 0, "update edge or interior");
            TEST_ASSERT_EQ(memcmp(reference.backdrop.pixels, reference.result.surface.pixels,
                                  70 * 60 * 4), 0, "local grain and blur match full render");
        }
        gfx_cache_destroy(&reference);
    }
    gfx_cache_destroy(&cache);
    gfx_surface_destroy_ex(&screen);
}

static void test_pmm_frost(void)
{
    uint64_t before = pmm_get_used_frames();
    gfx_surface_t screen;
    int rc = gfx_surface_create_ex(&screen, 1025, 1);
    TEST_ASSERT_EQ(rc, 0, "PMM strip");
    if (rc) return;
    for (unsigned fail = 1; fail <= 5; ++fail) {
        gfx_cached_layer_t cache = {0};
        gfx_clear(&screen, 0xff808080u);
        pmm_alloc_fail_countdown_set(fail);
        rc = gfx_cached_acrylic(&cache, &screen, 0, 0, 1025, 1, 0xff202020u, 128, 2, 6);
        pmm_alloc_fail_countdown_clear();
        if (fail > 3) {
            TEST_ASSERT_EQ(rc, 0, "one PMM scratch allocation per miss");
            gfx_cache_destroy(&cache);
            TEST_ASSERT_EQ(pmm_get_used_frames(), before + 2, "PMM scratch released");
            continue;
        }
        TEST_ASSERT_EQ(rc, -1, "PMM backing or scratch OOM");
        TEST_ASSERT_EQ(cache.valid, 0, "no stale result");
        TEST_ASSERT_EQ(screen.pixels[1024], 0xff202020u, "solid PMM fallback");
        TEST_ASSERT_EQ(pmm_get_used_frames(), before + (fail <= 2 ? 2 : 6), "PMM rollback");
        for (int hit = 0; hit <= 1; ++hit) {
            gfx_clear(&screen, 0xff808080u);
            rc = gfx_cached_acrylic(&cache, &screen, 0, 0, 1025, 1, 0xff202020u, 128, 2, 6);
            TEST_ASSERT_EQ(rc, hit, "PMM retry then hit");
        }
        gfx_cache_destroy(&cache);
        TEST_ASSERT_EQ(pmm_get_used_frames(), before + 2, "cache frames released");
    }
    gfx_cached_layer_t local = {0}, full = {0};
    gfx_clear(&screen, 0xff101010u);
    TEST_ASSERT_EQ(gfx_cached_acrylic(&local, &screen, 0, 0, 1025, 1, 0xff202020u, 128, 2, 6),
                   0, "prime wide cache");
    gfx_clear(&screen, 0xff101010u);
    screen.pixels[515] = 0xffffffffu;
    pmm_alloc_fail_next();
    rc = gfx_cached_acrylic(&local, &screen, 0, 0, 1025, 1, 0xff202020u, 128, 2, 6);
    pmm_alloc_fail_countdown_clear();
    TEST_ASSERT_EQ(rc, 0, "local refresh needs only a short scanline");
    gfx_clear(&screen, 0xff101010u);
    screen.pixels[515] = 0xffffffffu;
    TEST_ASSERT_EQ(gfx_cached_acrylic(&full, &screen, 0, 0, 1025, 1, 0xff202020u, 128, 2, 6),
                   0, "full reference");
    if (local.valid && full.valid)
        TEST_ASSERT_EQ(memcmp(local.result.surface.pixels, screen.pixels, 1025 * 4),
                       0, "local frost equals full recomputation");
    desktop_rect_t damage = {0};
    desktop_take_layer_damage(GLASS_TASKBAR, 0, &damage);
    gfx_clear(&screen, 0xff808080u);
    desktop_draw_glass(&screen, GLASS_TASKBAR, 0, 0, 1025, 1);
    desktop_take_layer_damage(GLASS_TASKBAR, 0, &damage);
    gfx_clear(&screen, 0xff808080u);
    screen.pixels[512] = 0xffffffffu;
    desktop_draw_glass(&screen, GLASS_TASKBAR, 0, 0, 1025, 1);
    TEST_ASSERT(desktop_take_layer_damage(GLASS_TASKBAR, 0, &damage) &&
                damage.x == 422 && damage.w == 181, "present only three radii around change");
    gfx_clear(&screen, 0xff808080u);
    screen.pixels[512] = 0xffffffffu;
    TEST_ASSERT_EQ(desktop_draw_glass(&screen, GLASS_TASKBAR, 0, 0, 1025, 1), 1, "unchanged taskbar");
    TEST_ASSERT(desktop_take_layer_damage(GLASS_TASKBAR, 1, &damage) && damage.x + damage.w == 1025,
                "clock at the far edge updates independently of left-side drag damage");
    desktop_release_glass(GLASS_TASKBAR);
    TEST_ASSERT(desktop_take_layer_damage(GLASS_TASKBAR, 0, &damage) &&
                damage.x == 0 && damage.w == 1025, "release covers whole layer");
    gfx_cache_destroy(&local);
    gfx_cache_destroy(&full);
    gfx_surface_destroy_ex(&screen);
    TEST_ASSERT_EQ(pmm_get_used_frames(), before, "strip frames released");
}

static void test_pixel_boundaries(void)
{
    uint32_t src[9] = {1,2,3,4,5,6,7,8,9}, dst[12] = {0};
    fb_test_copy_pixels(dst, src, 3, 3, 4, 3);
    TEST_ASSERT_EQ(dst[2], 3, "odd width first row");
    TEST_ASSERT_EQ(dst[3], 0, "padding untouched");
    TEST_ASSERT_EQ(dst[10], 9, "odd width last row");
    memset(dst, 0, sizeof(dst));
    fb_test_copy_pixels(dst, src, 3, 3, 3, 3);
    TEST_ASSERT_EQ(memcmp(src, dst, sizeof(src)), 0, "odd packed frame");

    int64_t balance = gfx_test_pending_runs();
    gfx_surface_t strip;
    int rc = gfx_surface_create_ex(&strip, 1280, 1);
    TEST_ASSERT_EQ(rc, 0, "source strip");
    if (rc) return;
    gfx_clear(&strip, 0xff000000u);
    strip.pixels[1200] = 0xffffffffu;
    for (unsigned vertical = 0; vertical < 2; ++vertical) {
        image_t image = {.pixels = strip.pixels, .width = vertical ? 1 : 1280,
                         .height = vertical ? 1280 : 1};
        image_t scaled = {0};
        rc = image_scale(&scaled, &image, vertical ? 1 : 1920, vertical ? 1920 : 1, IMAGE_FIT_STRETCH);
        TEST_ASSERT_EQ(rc, 0, "3:2 enlargement");
        if (!rc) {
            TEST_ASSERT_EQ(scaled.pixels[1800], 0xffffffffu, "exact late source boundary");
            image_free(&scaled);
        }
    }
    TEST_ASSERT_EQ(gfx_test_pending_runs(), balance + 1, "scaled PMM releases counted");
    ico_file_t ico = {.count = 1};
    ico.entries[0] = (ico_entry_t){
        .valid = 1, .from_surface = 1,
        .bitmap = {.pixels = strip.pixels, .width = 1280, .height = 1,
                   .alloc_size = 1280 * 4, .ownership = ICON_PX_PMM}
    };
    ico_free(&ico);
    TEST_ASSERT_EQ(gfx_test_pending_runs(), balance, "DIB release counted");
}

static cursor_rect_t swaps[2];
static unsigned swap_count;

static void capture_swap(uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    if (swap_count < 2) swaps[swap_count] = (cursor_rect_t){x, y, w, h};
    ++swap_count;
}

static void test_cursor_damage(void)
{
    /* Start one pixel inside a dragged window at x=60. A move cursor
     * with hotspot 47 extends three pixels beyond the shadow margin. */
    cursor_rect_t old = {61 - 47, 20, 48, 48};
    cursor_rect_t next = {135 - 47, 20, 48, 48};
    swap_count = 0;
    cursor_present_damage(old, next, capture_swap);
    TEST_ASSERT_EQ(swap_count, 2, "present restored and new cursor");
    TEST_ASSERT_EQ(swaps[0].x, 14, "restore beyond window shadow");
    TEST_ASSERT_EQ(swaps[0].w, 48, "entire previous cursor");
    TEST_ASSERT_EQ(swaps[1].x, 88, "new cursor after drag");
    swap_count = 0;
    cursor_present_damage((cursor_rect_t){0}, (cursor_rect_t){-47, -46, 48, 48}, capture_swap);
    TEST_ASSERT_EQ(swap_count, 1, "hidden cursor needs no restore");
    TEST_ASSERT(swaps[0].x == 0 && swaps[0].y == 0 && swaps[0].w == 1 && swaps[0].h == 2,
                "clip hotspot at top left before unsigned swap");
    swap_count = 0;
    cursor_present_damage(old, (cursor_rect_t){0}, capture_swap);
    TEST_ASSERT_EQ(swap_count, 1, "hidden replacement still restores old cursor");
    TEST_ASSERT_EQ(swaps[0].x, 14, "restore original bounds");
}

static void test_window_surface(void)
{
    wm_test_reset();
    uint64_t before = pmm_get_used_frames();
    int handle = wm_test_create_window(32, 32);
    TEST_ASSERT(handle >= 0, "create heap client");
    if (handle < 0) return;
    uint32_t *client = wm_get_framebuffer(handle);
    TEST_ASSERT(client != NULL, "heap client pixels");
    if (!client) goto done;
    client[1023] = 0xff123456u;
    uint64_t heap_frames = pmm_get_used_frames();
    wm_resize_window(handle, 256, 32);
    client = wm_get_framebuffer(handle);
    TEST_ASSERT(client && wm_get_client_width(handle) == 256, "resize to PMM client");
    if (!client || wm_get_client_width(handle) != 256) goto done;
    TEST_ASSERT_EQ(pmm_get_used_frames(), heap_frames + 8, "eight client frames");
    TEST_ASSERT_EQ(client[31 * 256 + 31], 0xff123456u, "intersection copied with new stride");
    kmalloc_fail_next();
    wm_resize_window(handle, 4, 4);
    kmalloc_fail_countdown_clear();
    TEST_ASSERT(wm_get_framebuffer(handle) == client, "replacement failure retains owner");
    TEST_ASSERT_EQ(wm_get_client_width(handle), 256, "original width");
    TEST_ASSERT_EQ(wm_get_client_height(handle), 32, "original height");

    int32_t x, y;
    uint32_t w, h, pixels[64];
    gfx_surface_t screen = {.pixels = pixels, .width = 8, .height = 8, .stride = 8};
    desktop_rect_t damage = {0};
    desktop_take_layer_damage(GLASS_TASKBAR, 0, &damage);
    wm_handle_mouse(10, 10, 1);
    wm_handle_mouse(15, 15, 1);
    gfx_clear(&screen, 0xff808080u);
    desktop_draw_glass(&screen, GLASS_TASKBAR, 0, 0, 8, 8);
    TEST_ASSERT_EQ(wm_get_drag_dirty_rect(&x, &y, &w, &h), 1, "new glass keeps drag swap bounded");
    TEST_ASSERT(desktop_take_layer_damage(GLASS_TASKBAR, 0, &damage) && damage.x == 0 &&
                damage.y == 0 && damage.w == 8 && damage.h == 8, "separate overlay damage");
    gfx_clear(&screen, 0xff808080u);
    desktop_draw_glass(&screen, GLASS_TASKBAR, 0, 0, 8, 8);
    TEST_ASSERT_EQ(wm_get_drag_dirty_rect(&x, &y, &w, &h), 1, "cache hit allows partial swap");
    gfx_clear(&screen, 0xff808080u);
    TEST_ASSERT_EQ(desktop_take_layer_damage(GLASS_TASKBAR, 0, &damage), 0, "no extra swap on hit");
    TEST_ASSERT(desktop_take_layer_damage(GLASS_TASKBAR, 1, &damage) &&
                damage.w == 8 && damage.h == 8, "clock tick presents foreground during drag");
    TEST_ASSERT_EQ(desktop_take_layer_damage(GLASS_TASKBAR, 0, &damage), 0, "consume clock damage once");
    pixels[63] = 0xff000000u;
    desktop_draw_glass(&screen, GLASS_TASKBAR, 0, 0, 8, 8);
    TEST_ASSERT_EQ(wm_get_drag_dirty_rect(&x, &y, &w, &h), 1, "changed glass keeps drag swap bounded");
    TEST_ASSERT(desktop_take_layer_damage(GLASS_TASKBAR, 0, &damage) && damage.x == 0 &&
                damage.y == 0 && damage.w == 8 && damage.h == 8, "separate overlay damage");
    desktop_release_glass(GLASS_TASKBAR);
    TEST_ASSERT_EQ(wm_get_drag_dirty_rect(&x, &y, &w, &h), 1, "removed glass keeps drag swap bounded");
    TEST_ASSERT(desktop_take_layer_damage(GLASS_TASKBAR, 0, &damage) && damage.x == 0 &&
                damage.y == 0 && damage.w == 8 && damage.h == 8, "separate overlay damage");
    wm_close_focused_window();
    TEST_ASSERT_EQ(wm_process_pending_closes(), 1, "close while moving");
    TEST_ASSERT_EQ(wm_is_dragging(), 0, "close ends drag");
    TEST_ASSERT_EQ(wm_get_drag_dirty_rect(&x, &y, &w, &h), 0, "full swap after close");
    wm_handle_mouse(15, 15, 0);
done:
    wm_destroy_window(handle);
    TEST_ASSERT_NULL(wm_get_framebuffer(handle), "client released");
    TEST_ASSERT_EQ(pmm_get_used_frames(), before, "all client frames released");
}

static uint32_t frame[100], display[100];
static uint8_t writes[100];
static unsigned drag_calls;

static void copy_damage(uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    ++drag_calls;
    if (!w || !h || x >= 10 || y >= 10 || w > 10 - x || h > 10 - y) {
        TEST_ASSERT(0, "invalid damage strip");
        return;
    }
    for (unsigned row = y; row < y + h; ++row)
        for (unsigned col = x; col < x + w; ++col) {
            unsigned pos = row * 10 + col;
            display[pos] = frame[pos];
            ++writes[pos];
        }
}

static void test_drag_present(void)
{
    static const struct {
        desktop_rect_t drag;
        unsigned calls;
    } cases[] = {
        /* First draw, then a cache hit without a clock tick. */
        {{0, 0, 5, 5}, 3}, {{0, 0, 5, 5}, 1},
        {{0, 0, 1, 1}, 2}, {{0, 2, 2, 6}, 2}, {{0, 0, 5, 5}, 3},
        {{1, 1, 8, 8}, 1}, {{2, 2, 6, 6}, 1}, {{4, 4, 2, 2}, 5},
        {{4, 0, 2, 10}, 3}, {{0, 4, 10, 2}, 3}
    };
    gfx_surface_t screen;
    gfx_surface_init(&screen, frame, 10, 10, 10);
    desktop_rect_t pending;
    desktop_release_glass(GLASS_TASKBAR);
    desktop_present_drag((desktop_rect_t){0}, 0, copy_damage);
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        desktop_rect_t d = cases[i].drag;
        memset(frame, 0, sizeof frame);
        memset(display, 0, sizeof display);
        memset(writes, 0, sizeof writes);
        drag_calls = 0;
        int tick = i >= 2;
        TEST_ASSERT_EQ(desktop_draw_glass(&screen, GLASS_TASKBAR, 2, 2, 6, 6), i != 0,
                       "first draw then cache hits");
        /* Use zero for unchanged pixels in both buffers. */
        int counts_ok = 1;
        memset(frame, 0, sizeof frame);
        for (unsigned pos = 0; pos < 100; ++pos) {
            unsigned x = pos % 10, y = pos / 10;
            if ((i != 1 && x >= 2 && x < 8 && y >= 2 && y < 8) ||
                (x >= d.x && x < d.x + d.w && y >= d.y && y < d.y + d.h))
                frame[pos] = 0xff000000u + pos;
        }
        desktop_present_drag(d, tick, copy_damage);
        for (unsigned pos = 0; pos < 100; ++pos)
            if (writes[pos] != (frame[pos] != 0)) counts_ok = 0;
        TEST_ASSERT_EQ(memcmp(frame, display, sizeof frame), 0, "drag matches full frame");
        TEST_ASSERT(counts_ok, "glass and drag union copied exactly once");
        TEST_ASSERT_EQ(drag_calls, cases[i].calls, "only exposed strips and one drag");
        TEST_ASSERT_EQ(desktop_take_layer_damage(GLASS_TASKBAR, 0, &pending), 0, "damage consumed");
    }
    desktop_release_glass(GLASS_TASKBAR);
    TEST_ASSERT(desktop_draw_glass(&screen, GLASS_MENU, 0, 0, 4, 4) >= 0, "queue later layer");
    desktop_release_glass(GLASS_MENU);
    drag_calls = 0;
    desktop_present_drag((desktop_rect_t){0}, 0, copy_damage);
    TEST_ASSERT_EQ(drag_calls, 0, "full flip needs no partial swaps");
    TEST_ASSERT_EQ(desktop_take_layer_damage(GLASS_TASKBAR, 0, &pending), 0, "full flip drained");
    TEST_ASSERT_EQ(desktop_take_layer_damage(GLASS_MENU, 0, &pending), 0, "last layer drained");
}

void test_register_gfx_assets(void)
{
    test_suite_register_cat("Graphics: drag presentation", test_drag_present, TEST_CAT_DESKTOP);
    test_suite_register_cat("Graphics: mixed-axis scale", test_mixed_scale, TEST_CAT_DESKTOP);
    test_suite_register_cat("Graphics: shadow reuse", test_shadow_reuse, TEST_CAT_DESKTOP);
    test_suite_register_cat("Graphics: frost regions", test_frost_regions, TEST_CAT_DESKTOP);
    test_suite_register_cat("Graphics: PMM frost", test_pmm_frost, TEST_CAT_DESKTOP);
    test_suite_register_cat("Graphics: pixel boundaries", test_pixel_boundaries, TEST_CAT_DESKTOP);
    test_suite_register_cat("Graphics: window surfaces", test_window_surface, TEST_CAT_DESKTOP);
    test_suite_register_cat("Graphics: cursor damage", test_cursor_damage, TEST_CAT_DESKTOP);
    test_suite_register_cat("Graphics: cursor storage", test_cursor_storage, TEST_CAT_DESKTOP);
    test_suite_register_cat("Graphics: target ownership and views", test_targets, TEST_CAT_DESKTOP);
    test_suite_register_cat("Graphics: cached glass", test_frost, TEST_CAT_DESKTOP);
    test_suite_register_cat("Graphics: FIT destination view", test_fit, TEST_CAT_DESKTOP);
}
#endif
