#ifdef KERNEL_TESTS
#include "gfx_state.h"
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

void test_register_gfx_state(void)
{
    test_suite_register_cat("Graphics: alpha state", test_state_alpha, TEST_CAT_DESKTOP);
    test_suite_register_cat("Graphics: DC state", test_state_save, TEST_CAT_DESKTOP);
    test_suite_register_cat("Graphics: clipped AA", test_state_round, TEST_CAT_DESKTOP);
    test_suite_register_cat("Graphics: clipped lines", test_state_line, TEST_CAT_DESKTOP);
    test_suite_register_cat("Graphics: mapped blits", test_state_blit, TEST_CAT_DESKTOP);
}
#endif
