#ifdef KERNEL_TESTS
#include "gfx_state.h"
#include "kernel/gfx/gfx_animate.h"
#include "kernel/test/test.h"
#include "libc/string.h"

#define LOW_COORD (-2147483647 - 1)
#define HIGH_COORD 2147483647

static int bounds(gfx_dirty_tracker_t *d, int x, int y, unsigned w, unsigned h)
{
    int32_t left, top;
    uint32_t width, height;
    return gfx_dirty_bounds(d, &left, &top, &width, &height) &&
           x == left && y == top && w == width && h == height;
}

static void test_state_save(void)
{
    uint32_t pixels[60] = {0};
    gfx_surface_t s;
    gfx_surface_init(&s, pixels + 1, 8, 6, 10);
    gfx_state_t a, b;
    gfx_dirty_tracker_t da = {0}, db = {0};
    TEST_ASSERT_EQ(gfx_state_init(&a, &s, &da), 0, "first DC");
    TEST_ASSERT_EQ(gfx_state_init(&b, &s, &db), 0, "second DC");
    gfx_transform_t identity = a.current;
    TEST_ASSERT_EQ(gfx_push_state(&a), 0, "save identity");
    gfx_set_clip_rect(&a, 1, 1, 6, 4);
    gfx_translate(&a, 2, 1);
    gfx_scale_q16(&a, GFX_ONE * 2, GFX_ONE);
    gfx_transform_t parent = a.current;
    TEST_ASSERT_EQ(gfx_push_state(&a), 0, "save parent");
    gfx_translate(&a, 1, 1);
    gfx_intersect_clip_rect(&a, 0, 0, 3, 4);
    gfx_fill_rect(&a.target, -3, -3, 10, 10, 7);
    int ok = 1;
    for (unsigned i = 0; i < 60; ++i)
        if (pixels[i] != (i / 10 >= 2 && i / 10 < 5 && i % 10 >= 5 && i % 10 < 8 ? 7u : 0u))
            ok = 0;
    TEST_ASSERT(ok && bounds(&da, 4, 2, 3, 3), "translated clip and guarded stride");
    gfx_dirty_reset(&da);
    gfx_intersect_clip_rect(&a, -9, 1, 1, 1);
    gfx_fill_rect(&a.target, 0, 0, 3, 3, 8);
    TEST_ASSERT(!da.count && pixels[25] == 7, "empty intersection");
    gfx_pop_state(&a);
    TEST_ASSERT(a.depth == 1 && !memcmp(&parent, &a.current, sizeof parent), "exact parent");
    gfx_draw_rect(&a.target, 0, 0, 3, 4, 1, 9);
    TEST_ASSERT(pixels[13] == 9 && pixels[24] == 9 && pixels[25] == 7 && pixels[27] == 9 &&
                !pixels[28] && bounds(&da, 2, 1, 5, 4), "outline scales once");
    gfx_pop_state(&a);
    TEST_ASSERT(!a.depth && !memcmp(&identity, &a.current, sizeof identity), "identity restored");
    TEST_ASSERT(gfx_scale_q16(&a, 0, GFX_ONE) < 0 && gfx_translate(&a, 1, HIGH_COORD) < 0 &&
                !memcmp(&identity, &a.current, sizeof identity), "invalid changes atomic");
    gfx_fill_rect(&b.target, 0, 0, 1, 1, 3);
    TEST_ASSERT(pixels[1] == 3 && bounds(&db, 0, 0, 1, 1) && bounds(&da, 2, 1, 5, 4),
                "serialized independent contexts retain separate damage");
    gfx_set_clip_rect(&a, 1, 0, 1, 1);
    gfx_fill_rect_alpha(&a.target, LOW_COORD, 0, 0xffffffffu, 1, 0x80ffffff);
    TEST_ASSERT(pixels[1] == 3 && pixels[2] == 0x80808080 && !pixels[3], "wide alpha clip");
}

static void test_state_round(void)
{
    uint32_t pixels[15] = {0};
    gfx_surface_t s;
    gfx_surface_init(&s, pixels + 1, 3, 3, 5);
    gfx_state_t dc;
    gfx_dirty_tracker_t dirty = {0};
    gfx_state_init(&dc, &s, &dirty);
    gfx_fill_rounded_rect(&dc.target, 0, 0, 2, 2, 1, 0xffffffff);
    TEST_ASSERT(pixels[1] == 0xcfcfcfcf && pixels[2] == pixels[1] && pixels[6] == pixels[1] &&
                pixels[7] == pixels[1] && bounds(&dirty, 0, 0, 2, 2), "AA with empty interior");
    for (unsigned i = 0; i < 2; ++i) {
        memset(pixels, 0, sizeof pixels);
        gfx_dirty_reset(&dirty);
        gfx_push_state(&dc);
        gfx_set_clip_rect(&dc, 1, 0, 1, 1);
        if (i) gfx_scale_q16(&dc, 98304, 98304);
        gfx_fill_rounded_rect(&dc.target, 0, 0, 2, 2, 1, 0xffffffff);
        TEST_ASSERT(!pixels[1] && pixels[2] == 0xcfcfcfcf && !pixels[3] &&
                    bounds(&dirty, 1, 0, 1, 1), "edge-only clip");
        gfx_pop_state(&dc);
    }
    memset(pixels, 0, sizeof pixels);
    gfx_translate(&dc, -71927063, -268435454);
    gfx_fill_rounded_rect(&dc.target, 0, 0, 1073741824, 1073741824, 536870912, 0xffffffff);
    TEST_ASSERT(!pixels[1] && pixels[2] == 0x6f6f6f6f && pixels[3] == 0xffffffff &&
                !pixels[6] && pixels[7] == 0xffffffff && pixels[11] == 0x9f9f9f9f &&
                !pixels[0] && !pixels[4] && !pixels[14], "wide corner coverage in sixteenths");
}

static void test_state_line(void)
{
    uint32_t p[25] = {0};
    gfx_surface_t s;
    gfx_surface_init(&s, p, 5, 5, 5);
    gfx_state_t dc;
    gfx_dirty_tracker_t d = {0};
    gfx_state_init(&dc, &s, &d);
    gfx_push_state(&dc);
    gfx_scale_q16(&dc, 64 * GFX_ONE, 64 * GFX_ONE);
    for (int rev = 0; rev < 2; ++rev) {
        int lo = rev ? HIGH_COORD : LOW_COORD, hi = rev ? LOW_COORD : HIGH_COORD;
        gfx_draw_line(&dc.target, lo, lo, hi, hi, 0, 1);
        int ok = 1;
        for (unsigned i = 0; i < 25; ++i)
            if (p[i] != (i % 6 == 0)) ok = 0;
        TEST_ASSERT(ok && bounds(&d, 0, 0, 5, 5), "extreme diagonal exact clipped phase");
        memset(p, 0, sizeof p);
        gfx_dirty_reset(&d);
    }
    gfx_pop_state(&dc);
    gfx_set_clip_rect(&dc, 1, 1, 3, 3);
    gfx_draw_line(&dc.target, -2, 0, 5, 0, 2, 7);
    TEST_ASSERT(p[6] == 7 && p[8] == 7 && !p[2] && bounds(&d, 1, 1, 3, 1), "pen overlaps clip");
    gfx_draw_line(&dc.target, 2, 2, 2, 2, 1, 8);
    TEST_ASSERT(p[12] == 8 && !p[13], "single point");
    gfx_scale_q16(&dc, GFX_ONE / 2, GFX_ONE / 2);
    gfx_draw_line(&dc.target, 4, 4, 5, 5, 1, 9);
    TEST_ASSERT(p[12] == 9 && !p[13], "collapsed segment");
    gfx_dirty_reset(&d);
    gfx_draw_line(&dc.target, 4, 4, 5, 5, 4, 10);
    TEST_ASSERT(p[12] == 10 && p[13] == 10 && !p[18] && bounds(&d, 1, 1, 3, 3), "collapsed disk");
}

static void test_state_blit(void)
{
    uint32_t src[12], a[20], b[20];
    for (unsigned i = 0; i < 12; ++i) src[i] = 0xff000001u + i;
    gfx_surface_t image, first, second;
    gfx_surface_init(&image, src, 4, 2, 6);
    gfx_surface_init(&first, a + 1, 8, 2, 10);
    gfx_surface_init(&second, b + 1, 8, 2, 10);
    gfx_state_t dc, split;
    gfx_dirty_tracker_t d = {0};
    for (unsigned scale = 32768; scale <= 98304; scale += 65536) {
        memset(a, 0, sizeof a);
        memset(b, 0, sizeof b);
        gfx_state_init(&dc, &first, &d);
        gfx_state_init(&split, &second, NULL);
        gfx_state_t *both[] = {&dc, &split};
        for (unsigned i = 0; i < 2; ++i) {
            gfx_set_clip_rect(both[i], 0, 0, 4, 2);
            gfx_scale_q16(both[i], scale, GFX_ONE);
            gfx_translate(both[i], -1, 0);
        }
        gfx_blit(&dc.target, 0, 0, &image, 0, 0, 4, 2);
        for (int j = 0; j < 4; ++j)
            gfx_blit(&split.target, j, 0, &image, j, 0, 1, 2);
        TEST_ASSERT(!memcmp(a, b, sizeof a) && !a[0] && !a[9] && !a[19], "immutable partitions");
        TEST_ASSERT(scale == 32768 ? a[1] == src[2] && !a[2] :
                    a[1] == src[1] && a[2] == src[2] && a[3] == src[2] && a[14] == src[9],
                    "signed inverse phase");
    }
    gfx_state_init(&dc, &first, &d);
    gfx_dirty_reset(&d);
    memset(a, 0, sizeof a);
    gfx_blit(&first, HIGH_COORD, 0, &image, 0, 0, 4, 1);
    gfx_blit_alpha(&first, 0, LOW_COORD, &image, 255);
    gfx_blit(&dc.target, 0, 0, &image, HIGH_COORD, LOW_COORD, 0xffffffffu, 0xffffffffu);
    gfx_blit_alpha(&dc.target, HIGH_COORD, 0, &image, 128);
    uint32_t zero[20] = {0};
    TEST_ASSERT(!memcmp(a, zero, sizeof a) && !d.count, "extreme blits clipped before access");
    gfx_translate(&dc, 1, 0);
    gfx_scale_q16(&dc, 2 * GFX_ONE, GFX_ONE);
    gfx_blit(&dc.target, -1, 0, &image, -1, 0, 4, 2);
    TEST_ASSERT(!a[1] && a[2] == src[0] && a[7] == src[2] && bounds(&d, 1, 0, 6, 2),
                "source clip shifts logical origin before mapping");
    gfx_dirty_reset(&d);
    gfx_set_clip_rect(&dc, 0, 1, 1, 1);
    src[6] = 0xffffffff;
    a[12] = a[13] = 0xff000000;
    gfx_blit_alpha(&dc.target, 0, 0, &image, 128);
    TEST_ASSERT(a[12] == 0xff808080 && a[13] == a[12] && bounds(&d, 1, 1, 2, 1), "global alpha clipped");
    gfx_surface_t view;
    gfx_surface_view(&view, &first, 1, 0, 4, 2);
    gfx_state_init(&dc, &first, &d);
    gfx_scale_q16(&dc, 98304, GFX_ONE);
    memcpy(b, a, sizeof a);
    gfx_blit(&dc.target, 1, 0, &view, 0, 0, 4, 2);
    TEST_ASSERT(a[4] == b[3] && a[6] == b[4] && a[17] == b[15], "offset view snapshot");
    memcpy(b, a, sizeof a);
    a[1] = b[1] = a[11] = b[11] = 0xff123456;
    gfx_blit_alpha(&first, 1, 0, &first, 255);
    TEST_ASSERT(!memcmp(a + 2, b + 1, 7 * sizeof *a) && !memcmp(a + 12, b + 11, 7 * sizeof *a),
                "overlap snapshots at each call");
}

static void test_state_alpha(void)
{
    uint32_t p[6] = {0}, colors[3] = {0};
    gfx_surface_t image, target;
    gfx_surface_init(&image, colors, 3, 1, 3);
    gfx_surface_init(&target, p, 6, 1, 6);
    gfx_dirty_tracker_t d = {0};
    gfx_state_t dc;
    gfx_state_init(&dc, &target, &d);
    gfx_scale_q16(&dc, GFX_ONE * 2, GFX_ONE);
    gfx_blit(&dc.target, 0, 0, &image, 0, 0, 3, 1);
    colors[1] = 0x01010000;
    gfx_blit_alpha(&dc.target, 0, 0, &image, 1);
    TEST_ASSERT(!d.count && !p[2], "transparent samples leave no damage");
    colors[1] = 0x80800000;
    const unsigned opacity[] = {128, 254, 255};
    const uint32_t expected[] = {0x40400000, 0x7f7f0000, 0x80800000};
    for (unsigned i = 0; i < 3; ++i) {
        gfx_dirty_reset(&d);
        memset(p, 0, sizeof p);
        gfx_blit_alpha(&dc.target, 0, 0, &image, opacity[i]);
        TEST_ASSERT(p[2] == expected[i] && p[3] == p[2] && !p[1] && !p[4] &&
                    bounds(&d, 2, 0, 2, 1), "premultiplied global opacity and sparse damage");
    }
    gfx_set_clip_rect(&dc, 1, 0, 1, 1);
    p[2] = p[3] = 0x01010000;
    gfx_blit_alpha(&dc.target, 0, 0, &image, 128);
    TEST_ASSERT_EQ(p[2], 0x40400000, "one rounding step for RGB and alpha");
    p[2] = p[3] = 0x40000040;
    gfx_blit_alpha(&dc.target, 0, 0, &image, 128);
    TEST_ASSERT_EQ(p[2], 0x7040002f, "combine fractional contributions before division");
    colors[1] = 0xfefefefe;
    p[2] = p[3] = 0;
    int valid = 1;
    for (unsigned i = 0; i < 255; ++i) {
        gfx_blit_alpha(&dc.target, 0, 0, &image, 2);
        if (!p[2] || p[2] != (p[2] >> 24) * 0x01010101u) valid = 0;
    }
    TEST_ASSERT_EQ(p[2], 0x7f7f7f7f, "fractional contributions accumulate");
    TEST_ASSERT(valid, "premultiplied white stays premultiplied under repeated composition");
    p[2] = p[3] = 0xff808080;
    for (unsigned i = 0; i < 128; ++i)
        gfx_fill_rect_alpha(&dc.target, 0, 0, 3, 1, 0x01808080);
    TEST_ASSERT(p[2] == 0xff808080 && p[3] == p[2] && !p[1] && !p[4], "matching fill stays stable");
}

static int32_t tween_ease_linear_cb(int32_t t)
{
    return t;
}

static int32_t tween_ease_overshoot_cb(int32_t t)
{
    (void)t;
    return GFX_FIXED_ONE + (GFX_FIXED_ONE / 2);
}

static int32_t tween_ease_undershoot_cb(int32_t t)
{
    (void)t;
    return -(GFX_FIXED_ONE / 2);
}

static int32_t tween_ease_neg_lsb_cb(int32_t t)
{
    (void)t;
    return -1;
}

static int32_t tween_ease_i32_min_cb(int32_t t)
{
    (void)t;
    return LOW_COORD;
}

static int32_t tween_ease_i32_max_cb(int32_t t)
{
    (void)t;
    return HIGH_COORD;
}

struct tween_cb_ctx {
    gfx_tween_t *tw;
    int calls;
    int saw_inactive;
    int32_t saw_value;
    uint32_t saw_elapsed;
    int restart;
};

static void tween_on_done(void *ud)
{
    struct tween_cb_ctx *ctx = (struct tween_cb_ctx *)ud;
    ctx->calls++;
    ctx->saw_inactive = !gfx_tween_active(ctx->tw);
    ctx->saw_value = gfx_tween_value(ctx->tw);
    ctx->saw_elapsed = ctx->tw->elapsed_ms;
    if (ctx->restart) {
        ctx->restart = 0;
        gfx_tween_start(ctx->tw, 100, 200, 100, NULL);
    }
}

static void test_tween_engine(void)
{
    /* NULL safety across all public entry points. */
    gfx_tween_start(NULL, 0, 100, 100, NULL);
    gfx_tween_update(NULL, 16);
    TEST_ASSERT_EQ(gfx_tween_value(NULL), 0, "NULL value returns 0");
    TEST_ASSERT_EQ(gfx_tween_active(NULL), 0, "NULL active returns 0");

    /* Forward linear tween with explicit easing callback and NULL fallback. */
    gfx_tween_t tw;
    gfx_tween_start(&tw, 0, 1000, 200, tween_ease_linear_cb);
    TEST_ASSERT_EQ(gfx_tween_active(&tw), 1, "start marks tween active");
    TEST_ASSERT_EQ(gfx_tween_value(&tw), 0, "start initializes current to from");
    TEST_ASSERT(tw.on_complete == NULL && tw.userdata == NULL, "start clears callback state");

    struct tween_cb_ctx ctx = { &tw, 0, 0, -1, 0xffffffffu, 0 };
    tw.on_complete = tween_on_done;
    tw.userdata = &ctx;

    gfx_tween_update(&tw, 0);
    TEST_ASSERT_EQ(gfx_tween_value(&tw), 0, "zero delta preserves start value");
    TEST_ASSERT_EQ(gfx_tween_active(&tw), 1, "zero delta keeps tween active");

    gfx_tween_update(&tw, 50);
    TEST_ASSERT_EQ(gfx_tween_value(&tw), 250, "quarter linear interpolation");
    TEST_ASSERT_EQ(ctx.calls, 0, "callback not called at quarter");

    gfx_tween_update(&tw, 50);
    TEST_ASSERT_EQ(gfx_tween_value(&tw), 500, "cumulative midpoint linear interpolation");
    TEST_ASSERT_EQ(ctx.calls, 0, "callback not called at midpoint");

    gfx_tween_update(&tw, 50);
    TEST_ASSERT_EQ(gfx_tween_value(&tw), 750, "cumulative three-quarter linear interpolation");
    TEST_ASSERT_EQ(ctx.calls, 0, "callback not called at three-quarter");

    gfx_tween_update(&tw, 50);
    TEST_ASSERT_EQ(gfx_tween_value(&tw), 1000, "completion snaps to exact to");
    TEST_ASSERT_EQ(gfx_tween_active(&tw), 0, "completion clears active");
    TEST_ASSERT_EQ(ctx.calls, 1, "on_complete called once");
    TEST_ASSERT_EQ(ctx.saw_inactive, 1, "on_complete observes active == 0");
    TEST_ASSERT_EQ(ctx.saw_value, 1000, "on_complete observes final value");
    TEST_ASSERT_EQ(ctx.saw_elapsed, 200, "on_complete observes finalized elapsed_ms");

    gfx_tween_update(&tw, 50);
    TEST_ASSERT_EQ(ctx.calls, 1, "inactive tween update is a no-op");
    TEST_ASSERT_EQ(gfx_tween_value(&tw), 1000, "inactive tween retains final value");

    /* Reverse odd-span midpoint: floor rounding matches arithmetic right shift. */
    gfx_tween_start(&tw, 3, 0, 2, NULL);
    gfx_tween_update(&tw, 1);
    TEST_ASSERT_EQ(gfx_tween_value(&tw), 1, "odd-span reverse midpoint floors to 1");
    gfx_tween_update(&tw, 1);
    TEST_ASSERT_EQ(gfx_tween_value(&tw), 0, "reverse tween snaps to 0 at end");

    /* Negative fractional easing product floors down to -1. */
    gfx_tween_start(&tw, 0, 10, 100, tween_ease_neg_lsb_cb);
    gfx_tween_update(&tw, 50);
    TEST_ASSERT_EQ(gfx_tween_value(&tw), -1, "negative fractional product floors to -1");

    /* Overshoot (> 1.0) and undershoot (< 0.0) curves snap to to on completion. */
    gfx_tween_start(&tw, 0, 100, 100, tween_ease_overshoot_cb);
    gfx_tween_update(&tw, 50);
    TEST_ASSERT_EQ(gfx_tween_value(&tw), 150, "overshoot easing exceeds to mid-flight");
    gfx_tween_update(&tw, 50);
    TEST_ASSERT_EQ(gfx_tween_value(&tw), 100, "overshoot tween clamps to to at completion");

    gfx_tween_start(&tw, 0, 100, 100, tween_ease_undershoot_cb);
    gfx_tween_update(&tw, 50);
    TEST_ASSERT_EQ(gfx_tween_value(&tw), -50, "undershoot easing goes below from mid-flight");
    gfx_tween_update(&tw, 60);
    TEST_ASSERT_EQ(gfx_tween_value(&tw), 100, "undershoot tween snaps to to on overshoot delta");

    /* Zero-duration tween completes on first update without divide-by-zero. */
    ctx = (struct tween_cb_ctx){ &tw, 0, 0, -1, 0xffffffffu, 0 };
    gfx_tween_start(&tw, 10, 42, 0, NULL);
    tw.on_complete = tween_on_done;
    tw.userdata = &ctx;
    gfx_tween_update(&tw, 0);
    TEST_ASSERT_EQ(gfx_tween_value(&tw), 42, "zero-duration snaps to to");
    TEST_ASSERT_EQ(gfx_tween_active(&tw), 0, "zero-duration clears active");
    TEST_ASSERT_EQ(ctx.calls, 1, "zero-duration fires on_complete once");
    TEST_ASSERT_EQ(ctx.saw_elapsed, 0, "zero-duration callback observes elapsed_ms == 0");

    /* Reentrant gfx_tween_start() inside on_complete is not clobbered. */
    ctx = (struct tween_cb_ctx){ &tw, 0, 0, -1, 0xffffffffu, 1 };
    gfx_tween_start(&tw, 0, 50, 10, NULL);
    tw.on_complete = tween_on_done;
    tw.userdata = &ctx;
    gfx_tween_update(&tw, 10);
    TEST_ASSERT_EQ(ctx.calls, 1, "reentrant callback fires once");
    TEST_ASSERT_EQ(ctx.saw_elapsed, 10, "reentrant callback observes finalized elapsed_ms");
    TEST_ASSERT_EQ(gfx_tween_active(&tw), 1, "restarted tween remains active");
    TEST_ASSERT_EQ(gfx_tween_value(&tw), 100, "restarted tween starts at new from");
    TEST_ASSERT(tw.on_complete == NULL && tw.userdata == NULL, "restart clears prior callback and userdata");
    gfx_tween_update(&tw, 50);
    TEST_ASSERT_EQ(gfx_tween_value(&tw), 150, "restarted tween advances normally");
    gfx_tween_update(&tw, 50);
    TEST_ASSERT_EQ(gfx_tween_value(&tw), 200, "restarted tween completes to new to");
    TEST_ASSERT_EQ(gfx_tween_active(&tw), 0, "restarted tween clears active on completion");
    TEST_ASSERT_EQ(ctx.calls, 1, "cleared callback does not fire on replacement completion");

    /* Long duration past 65535 ms (elapsed << 16 overflows uint32_t) and UINT32_MAX saturation. */
    ctx = (struct tween_cb_ctx){ &tw, 0, 0, -1, 0xffffffffu, 0 };
    gfx_tween_start(&tw, 0, 1000, 131072, NULL);
    tw.on_complete = tween_on_done;
    tw.userdata = &ctx;
    gfx_tween_update(&tw, 65536);
    TEST_ASSERT_EQ(gfx_tween_value(&tw), 500, "long duration avoids 32-bit shift overflow at 65536 ms");
    TEST_ASSERT_EQ(ctx.calls, 0, "long tween does not complete at midpoint");
    gfx_tween_update(&tw, 0xffffffffu);
    TEST_ASSERT_EQ(gfx_tween_value(&tw), 1000, "UINT32_MAX delta saturates cleanly");
    TEST_ASSERT_EQ(gfx_tween_active(&tw), 0, "saturated tween completes");
    TEST_ASSERT_EQ(ctx.calls, 1, "saturated tween fires on_complete once");
    TEST_ASSERT_EQ(ctx.saw_elapsed, 131072, "saturated callback observes clamped elapsed_ms == duration_ms");
    TEST_ASSERT_EQ(tw.elapsed_ms, 131072, "saturated tween clamps elapsed_ms to duration_ms");

    /* Extreme int32_t spans with overshoot, INT32_MIN, and INT32_MAX easing clamp without UB. */
    gfx_tween_start(&tw, LOW_COORD, HIGH_COORD, 100, tween_ease_overshoot_cb);
    gfx_tween_update(&tw, 50);
    TEST_ASSERT_EQ(gfx_tween_value(&tw), HIGH_COORD, "extreme overshoot clamps to INT32_MAX");
    gfx_tween_start(&tw, LOW_COORD, HIGH_COORD, 100, tween_ease_undershoot_cb);
    gfx_tween_update(&tw, 50);
    TEST_ASSERT_EQ(gfx_tween_value(&tw), LOW_COORD, "extreme undershoot clamps to INT32_MIN");
    gfx_tween_start(&tw, LOW_COORD, HIGH_COORD, 100, tween_ease_i32_min_cb);
    gfx_tween_update(&tw, 50);
    TEST_ASSERT_EQ(gfx_tween_value(&tw), LOW_COORD, "forward max span with INT32_MIN easing clamps to INT32_MIN");
    gfx_tween_start(&tw, LOW_COORD, HIGH_COORD, 100, tween_ease_i32_max_cb);
    gfx_tween_update(&tw, 50);
    TEST_ASSERT_EQ(gfx_tween_value(&tw), HIGH_COORD, "forward max span with INT32_MAX easing clamps to INT32_MAX");
    gfx_tween_start(&tw, HIGH_COORD, LOW_COORD, 100, tween_ease_i32_min_cb);
    gfx_tween_update(&tw, 50);
    TEST_ASSERT_EQ(gfx_tween_value(&tw), HIGH_COORD, "reverse max span with INT32_MIN easing clamps to INT32_MAX");
    gfx_tween_start(&tw, HIGH_COORD, LOW_COORD, 100, tween_ease_i32_max_cb);
    gfx_tween_update(&tw, 50);
    TEST_ASSERT_EQ(gfx_tween_value(&tw), LOW_COORD, "reverse max span with INT32_MAX easing clamps to INT32_MIN");
}

void test_register_gfx_state(void)
{
    test_suite_register_cat("Graphics: alpha state", test_state_alpha, TEST_CAT_DESKTOP);
    test_suite_register_cat("Graphics: DC state", test_state_save, TEST_CAT_DESKTOP);
    test_suite_register_cat("Graphics: clipped AA", test_state_round, TEST_CAT_DESKTOP);
    test_suite_register_cat("Graphics: clipped lines", test_state_line, TEST_CAT_DESKTOP);
    test_suite_register_cat("Graphics: mapped blits", test_state_blit, TEST_CAT_DESKTOP);
    test_suite_register_cat("Graphics: tween engine", test_tween_engine, TEST_CAT_DESKTOP);
}
#endif
