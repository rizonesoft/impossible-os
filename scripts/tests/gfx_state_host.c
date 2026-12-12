/* Host-only fault injection keeps intentional error logs out of boot tests.
 * clang -Iinclude -O2 -fsanitize=undefined -fno-sanitize-recover=all \
 *   scripts/tests/gfx_state_host.c src/kernel/gfx/gfx_{core,blend,state}.c -o /tmp/gfx-state
 */
#define _GNU_SOURCE
#include <assert.h>
#include <sys/mman.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include "gfx_state.h"
#include "kernel/klog.h"
#include "kernel/mm/heap.h"
#include "kernel/mm/pmm.h"

static int fail, live, errors, reports;
void *kmalloc(size_t n)
{
    if (fail) return NULL;
    ++live;
    return malloc(n);
}
void kfree(void *p) { --live; free(p); }
void *pmm_alloc_run(uint64_t n) { return kmalloc(n * 4096); }
void pmm_free_run(const void *p, uint64_t n) { (void)n; kfree((void *)p); }
void klog(log_level_t level, const char *tag, const char *fmt, ...)
{
    if (level == LOG_INFO && !strcmp(fmt, "state push depth=%u")) ++reports;
    assert(!strcmp(tag, "GFX"));
    if (level == LOG_ERROR) ++errors;
}

static void test_shared_mapping(void)
{
    int fd = memfd_create("gfx-state", MFD_CLOEXEC);
    assert(fd >= 0 && !ftruncate(fd, 4096));
    uint32_t *a = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    uint32_t *b = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    assert(a != MAP_FAILED && b != MAP_FAILED && a != b);
    gfx_surface_t src, dst;
    gfx_surface_init(&src, a, 8, 1, 8);
    gfx_surface_init(&dst, b, 8, 1, 8);
    for (unsigned i = 0; i < 8; ++i) a[i] = 0xff000000 + i;
    gfx_blit(&dst, 1, 0, &src, 0, 0, 7, 1);
    assert(b[7] == 0xff000006);
    gfx_state_t dc;
    assert(!gfx_state_init(&dc, &dst, NULL));
    assert(!gfx_scale_q16(&dc, GFX_ONE * 2, GFX_ONE));
    gfx_blit_alpha(&dc.target, 0, 0, &src, 255);
    assert(b[7] == 0xff000002 && !live);
    /* Same origin, but the second logical rows resolve to different
     * virtual addresses for the same page. Each layout is injective. */
    uint32_t *base = mmap(NULL, 12288, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(base != MAP_FAILED);
    assert(!mprotect(base, 4096, PROT_READ | PROT_WRITE));
    for (int i = 1; i <= 2; ++i)
        assert(mmap(base + 1024 * i, 4096, PROT_READ | PROT_WRITE,
                    MAP_SHARED | MAP_FIXED, fd, 0) == base + 1024 * i);
    close(fd);
    gfx_surface_init(&src, base, 4, 2, 1024);
    gfx_surface_init(&dst, base, 4, 2, 2048);
    for (unsigned i = 0; i < 4; ++i) a[i] = 0xff000001 + i;
    gfx_blit(&dst, 1, 1, &src, 0, 1, 3, 1);
    assert(b[3] == 0xff000003 && !live);
    /* Equal stride and view dimensions, but one root spans two pages
     * horizontally while the other skips the middle page. */
    gfx_surface_t left, right;
    gfx_surface_init(&src, base, 1028, 1, 2048);
    assert(!gfx_surface_view(&left, &src, 1024, 0, 4, 1));
    assert(!gfx_surface_view(&right, &dst, 0, 1, 4, 1));
    for (unsigned i = 0; i < 4; ++i) a[i] = 0xff000001 + i;
    gfx_blit(&right, 1, 0, &left, 0, 0, 3, 1);
    for (unsigned i = 1; i < 4; ++i) assert(b[i] == 0xff000000 + i);
    /* Straddle every interior boundary of the eight-pixel footprint,
     * alternating which side crosses between the two mapped pages. */
    for (unsigned cut = 1; cut < 8; ++cut) {
        for (unsigned rev = 0; rev < 2; ++rev) {
            uint32_t *crossing = base + 2048 - cut;
            gfx_surface_init(&src, rev ? base + 1024 : crossing, 8, 1, 8);
            gfx_surface_init(&dst, rev ? crossing : base + 1024, 8, 1, 8);
            uint32_t expected[8];
            for (unsigned i = 0; i < 8; ++i)
                expected[i] = src.pixels[i] = 0xff000010 + i;
            gfx_blit_alpha(&dst, 0, 0, &src, 255);
            assert(!memcmp(expected, dst.pixels, sizeof expected));
        }
    }
    /* The later virtual destination folds back over unread low source
     * pixels. Cover every split from just touching to a full-page wrap. */
    uint32_t preserved[600];
    gfx_surface_init(&src, base + 1024, 600, 1, 600);
    for (unsigned shift = 424; shift <= 1024; ++shift) {
        gfx_surface_init(&dst, base + 1024 + shift, 600, 1, 600);
        for (unsigned i = 0; i < 600; ++i)
            preserved[i] = src.pixels[i] = 0xff000000 + i;
        gfx_blit_alpha(&dst, 0, 0, &src, 255);
        assert(!memcmp(preserved, dst.pixels, sizeof preserved));
    }
    munmap(base, 12288);
    munmap(a, 4096);
    munmap(b, 4096);
}

/* Sweep the complete source/global opacity grid against a rational
 * source-over oracle. Use translucent and opaque destination pixels. */
static void test_coverage(void)
{
    gfx_surface_t src, dst;
    gfx_state_t dc;
    gfx_dirty_tracker_t dirty;
    uint32_t in, out;
    gfx_surface_init(&src, &in, 1, 1, 1);
    gfx_surface_init(&dst, &out, 1, 1, 1);
    assert(!gfx_state_init(&dc, &dst, &dirty));
    static const uint32_t samples[] = {0, 0x01010000, 0x40000040, 0xffffffff};
    for (unsigned a = 0; a <= 255; ++a) {
        in = (a << 24) | (a << 8) | (a / 2);
        for (unsigned opacity = 0; opacity <= 255; ++opacity) {
            for (unsigned k = 0; k < sizeof samples / sizeof samples[0]; ++k) {
                out = samples[k];
                uint32_t expected = 0;
                for (unsigned shift = 0; shift <= 24; shift += 8) {
                    int sc = (in >> shift) & 255, dc0 = (out >> shift) & 255;
                    int delta = (sc * 255 - dc0 * (int)a) * (int)opacity;
                    uint32_t channel = dc0 + delta / 65025 - (delta % 65025 < 0);
                    expected |= channel << shift;
                }
                gfx_dirty_reset(&dirty);
                gfx_blit_alpha(&dc.target, 0, 0, &src, opacity);
                assert(out == expected);
                assert(dirty.count == (expected != samples[k]));
            }
        }
    }
    in = 0xfe000000;
    out = 0xffffffff;
    for (unsigned i = 0; i < 255; ++i) gfx_blit_alpha(&dc.target, 0, 0, &src, 1);
    assert(out == 0xff000000 && !live);
}

static void test_shared_views(void)
{
    /* Sparse VM backing: the source spans 16M rows, only 256 are sampled.
     * Destination is in the gap just before the last sample. */
    const unsigned rows = 1u << 24;
    uint32_t *p = mmap(NULL, rows * 4, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(p != MAP_FAILED);
    gfx_surface_t s, view;
    gfx_surface_init(&s, p, 1, rows, 1);
    assert(!gfx_surface_view(&view, &s, 0, rows - 257, 1, 256));
    gfx_state_t dc;
    assert(!gfx_state_init(&dc, &view, NULL));
    assert(!gfx_scale_q16(&dc, GFX_ONE, 1));
    for (unsigned i = 0; i < 256; ++i)
        p[(i + 1) * 65536 - 1] = 0xff000000 + i;
    fail = 1;
    gfx_blit_alpha(&dc.target, 0, 0, &s, 255);
    for (unsigned i = 0; i < 256; ++i)
        assert(view.pixels[i] == 0xff000000 + i);

    gfx_dirty_tracker_t dirty = {0};
    assert(!gfx_state_init(&dc, &s, &dirty));
    gfx_draw_line(&dc.target, -8388608, 8388608, -8388608, 8388608, rows, 1);
    assert(dirty.count == 1 && dirty.rects[0].h == 1 && p[8388608] == 1);
    gfx_draw_line(&dc.target, -8388608, 8388608, -8388608, 8388609, rows, 2);
    assert(dirty.count == 2 && dirty.rects[1].h == 2 && p[8388609] == 2);

    for (unsigned rev = 0; rev < 2; ++rev) {
        gfx_dirty_reset(&dirty);
        int x = rev ? rows / 2 : 0, y = rev ? rows - 1 : 0;
        gfx_draw_line(&dc.target, x, y, rows / 2 - x, rows - 1 - y, 1, 3 + rev);
        assert(dirty.count == 1 && dirty.rects[0].h == 1 && p[0] == 3 + rev);
    }
    gfx_dirty_reset(&dirty);
    gfx_fill_rounded_rect(&dc.target, 0, 0, 1u << 31, 1u << 31, 1u << 30, 0xffffffff);
    assert(!dirty.count);
    gfx_draw_line(&dc.target, 0, 0, 0, rows - 1, 2, 7);
    assert(dirty.count == 1 && dirty.rects[0].h == rows);
    for (unsigned i = 0; i < rows; ++i) assert(p[i] == 7);
    for (unsigned vertical = 0; vertical <= 1; ++vertical) {
        unsigned width = vertical ? 1 : rows, height = vertical ? rows : 1;
        gfx_surface_init(&s, p, width, height, width);
        assert(!gfx_state_init(&dc, &s, &dirty));
        for (unsigned rev = 0; rev < 2; ++rev) {
            gfx_dirty_reset(&dirty);
            int x = width - 1, y = height - 1;
            gfx_draw_line(&dc.target, rev ? x : 0, rev ? y : 0, rev ? 0 : x, rev ? 0 : y, 1, rev + 4);
            assert(dirty.count == 1 && dirty.rects[0].w == width && dirty.rects[0].h == height);
            for (unsigned i = 0; i < rows; ++i) assert(p[i] == rev + 4);
        }
        gfx_dirty_reset(&dirty);
        for (unsigned rev = 0; rev < 2; ++rev) {
            int x = vertical ? 1 : 2 * rows, y = vertical ? 2 * rows : 1;
            gfx_dirty_reset(&dirty);
            gfx_draw_line(&dc.target, rev ? x : 0, rev ? y : 0, rev ? 0 : x, rev ? 0 : y, 1, rev + 9);
            assert(dirty.count == 1 && dirty.rects[0].w == width && dirty.rects[0].h == height);
            for (unsigned i = 0; i < rows; ++i) assert(p[i] == rev + 9);
        }
        gfx_dirty_reset(&dirty);
        gfx_fill_rect(&dc.target, 0, 0, width, height, 7);
        assert(dirty.count == 1 && dirty.rects[0].w == width && dirty.rects[0].h == height);
        for (unsigned i = 0; i < rows; ++i) assert(p[i] == 7);
    }
    gfx_surface_init(&s, p, 2, rows / 2, 2);
    assert(!gfx_state_init(&dc, &s, &dirty));
    gfx_dirty_reset(&dirty);
    gfx_draw_line(&dc.target, 0, 1, 0, rows / 2 - 2, 2, 8);
    assert(dirty.count == 1 && dirty.rects[0].w == 2 && dirty.rects[0].h == rows / 2);
    for (unsigned i = 0; i < rows; ++i) assert(p[i] == (i == 1 || i == rows - 1 ? 7u : 8u));
    for (unsigned w = 2047; w <= 2048; ++w) {
        gfx_surface_init(&s, p, w, 2048, 2048);
        for (unsigned i = 0; i < 2048; ++i) p[i*2048 + 2047] = 0;
        gfx_draw_line(&s, 1024, 1024, 1024, 1024, 4096, 1);
        for (unsigned i = 0; i < 2048; ++i)
            assert(p[i*2048] && p[i*2048 + w-1] && p[i*2048 + 2047] == (w == 2048));
    }
    gfx_surface_init(&s, p, 4, 1024, 6);
    for (unsigned i = 0; i < 6144; ++i) p[i] = 0xff000000 + i;
    assert(!gfx_surface_view(&view, &s, 0, 1, 4, 1023));
    assert(!gfx_state_init(&dc, &view, NULL));
    assert(!gfx_scale_q16(&dc, GFX_ONE + 1, GFX_ONE + 1));
    gfx_blit_alpha(&dc.target, 0, 0, &s, 255);
    assert(p[6141] == 0xff000000 + 6135);
    gfx_blit(&s, 0, 0, &view, 0, 0, 4, 1023);
    for (unsigned i = 0; i < 6138; ++i) assert(p[i] == 0xff000000 + i);
    gfx_blit(&s, 1, 0, &s, 0, 0, 3, 1);
    assert(p[3] == 0xff000002);
    gfx_blit(&s, 0, 0, &s, 1, 0, 3, 1);
    assert(p[2] == 0xff000002 && !live);
    gfx_surface_init(&s, p, 16, 16, 16);
    gfx_surface_init(&view, p + 256, 16, 16, 16);
    gfx_blit_alpha(&view, 0, 0, &s, 255);
    assert(!memcmp(p, p + 256, 256 * 4));
    fail = 0;
    munmap(p, rows * 4);
}

/* Independent pixel oracle for both span orientations, both directions,
 * clipped caps, coincident endpoints and empty intervals. */
static void test_strokes(void)
{
    uint32_t pixels[35];
    gfx_surface_t s;
    gfx_surface_init(&s, pixels, 7, 5, 7);
    for (int x = -2; x <= 8; ++x)
    for (int y = -2; y <= 6; ++y)
    for (int end_x = -2; end_x <= 8; ++end_x)
    for (int end_y = -2; end_y <= 6; ++end_y)
    for (int r = 1; r <= 3; ++r) {
        memset(pixels, 0, sizeof pixels);
        gfx_draw_line(&s, x, y, end_x, end_y, r * 2, 1);
        int dx = end_x - x, dy = end_y - y;
        int length = dx * dx + dy * dy;
        for (int i = 0; i < 35; ++i) {
            int a = i % 7 - x, b = i / 7 - y;
            int along = a * dx + b * dy;
            int inside;
            if (along <= 0) inside = a * a + b * b <= r * r;
            else if (along >= length)
                inside = (a-dx)*(a-dx) + (b-dy)*(b-dy) <= r * r;
            else inside = (a*a + b*b - r*r) * length <= along * along;
            assert(pixels[i] == (uint32_t)inside);
        }
    }
}

/* Compare the clipped walk against the original step-by-step raster.
 * Reversing a half-step tie can legitimately choose a different pixel. */
static void test_thin_clipping(void)
{
    gfx_surface_t s;
    gfx_state_t dc;
    gfx_dirty_tracker_t d;
    uint32_t pixels[35];
    gfx_surface_init(&s, pixels, 7, 5, 7);
    assert(!gfx_state_init(&dc, &s, &d));
    gfx_set_clip_rect(&dc, 1, 1, 5, 3);
    for (int x = -2; x <= 8; ++x)
    for (int y = -2; y <= 6; ++y)
    for (int ex = -2; ex <= 8; ++ex)
    for (int ey = -2; ey <= 6; ++ey) {
        uint32_t expected[35] = {0};
        int dx = abs(ex - x), dy = -abs(ey - y), err = dx + dy;
        int left = 7, top = 5, right = 0, bottom = 0;
        int a = x, b = y;
        for (;;) {
            if (a >= 1 && a < 6 && b >= 1 && b < 4) {
                expected[b * 7 + a] = 1;
                if (a < left) left = a;
                if (a >= right) right = a + 1;
                if (b < top) top = b;
                if (b >= bottom) bottom = b + 1;
            }
            if (a == ex && b == ey) break;
            int twice = 2 * err;
            if (twice >= dy) { err += dy; a += x < ex ? 1 : -1; }
            if (twice <= dx) { err += dx; b += y < ey ? 1 : -1; }
        }
        memset(pixels, 0, sizeof pixels);
        gfx_dirty_reset(&d);
        gfx_draw_line(&dc.target, x, y, ex, ey, 1, 1);
        assert(!memcmp(pixels, expected, sizeof pixels));
        assert(d.count == (right != 0));
        if (d.count) {
            assert(d.rects[0].x == left && d.rects[0].y == top);
            assert(d.rects[0].w == (unsigned)(right-left) && d.rects[0].h == (unsigned)(bottom-top));
        }
    }
}

int main(void)
{
    uint32_t row[] = {0xff000001, 0xff000002, 0xff000003, 0xff000004};
    gfx_surface_t s;
    gfx_surface_init(&s, row, 4, 1, 4);
    gfx_blit_alpha(&s, 0x7fffffff, 0, &s, 255);
    gfx_blit(&s, 1, 0, &s, 0, 0, 3, 1);
    assert(row[2] == 0xff000002 && row[3] == 0xff000003);
    gfx_blit(&s, 0x7fffffff, 0, &s, 0, 0, 3, 1);
    gfx_dirty_tracker_t dirty = {0};
    gfx_state_t dc;
    assert(!gfx_state_init(&dc, &s, &dirty));
    assert(gfx_pop_state(&dc) == -1 && errors == 1 && !dc.depth);
    for (unsigned i = 0; i < GFX_STATE_DEPTH; ++i) {
        assert(!gfx_push_state(&dc));
        assert(!gfx_translate(&dc, 1, 0));
    }
    gfx_surface_report();
    gfx_surface_report();
    assert(reports == 1);
    assert(gfx_push_state(&dc) == -1 && errors == 2 && dc.depth == GFX_STATE_DEPTH);
    for (unsigned i = GFX_STATE_DEPTH; i; --i) {
        assert(dc.current.tx == (int64_t)i * GFX_ONE);
        assert(!gfx_pop_state(&dc));
    }
    assert(!gfx_scale_q16(&dc, GFX_ONE * 2, GFX_ONE));
    row[1] = 0xff000009;
    uint32_t before[4];
    memcpy(before, row, sizeof row);
    fail = 1;
    gfx_blit_alpha(&dc.target, 0, 0, &s, 255);
    assert(errors == 3 && !live && !dirty.count && !memcmp(row, before, sizeof row));
    fail = 0;
    gfx_blit_alpha(&dc.target, 0, 0, &s, 255);
    assert(!live && dirty.count == 1 && row[2] == before[1] && row[3] == before[1]);
    uint32_t column[256] = {0};
    gfx_surface_init(&s, column, 1, 256, 1);
    assert(!gfx_state_init(&dc, &s, NULL));
    assert(!gfx_scale_q16(&dc, GFX_ONE, GFX_ONE * 64));
    gfx_set_clip_rect(&dc, 0, 0, 1, 2);
    gfx_fill_rounded_rect(&dc.target, 0, 0, 2, 2, 1, 0xffffffff);
    for (unsigned i = 0; i < 128; ++i) assert(column[i] == 0xcfcfcfcf);
    memset(column, 0, sizeof column);
    gfx_set_clip_rect(&dc, 0, 0, 1, 4);
    gfx_fill_rounded_rect(&dc.target, 0, 0, 2, 4, 1, 0xffffffff);
    for (unsigned i = 0; i < 256; ++i)
        assert(column[i] == (i < 64 || i >= 192 ? 0xcfcfcfcf : 0xffffffff));
    gfx_surface_init(&s, column, 16, 16, 16);
    gfx_dirty_reset(&dirty);
    assert(!gfx_state_init(&dc, &s, &dirty));
    gfx_draw_line(&dc.target, -6000, -6000, -6000, -6000, 16384, 0);
    gfx_draw_line(&dc.target, -6000, -6000, -5999, -6000, 16384, 0);
    assert(!dirty.count);
    gfx_draw_line(&dc.target, -3, -4, -3, -4, 10, 0);
    assert(dirty.count == 1 && !column[0] && column[1] && column[16]);
    gfx_surface_init(&s, column, 1, 64, 1);
    assert(!gfx_state_init(&dc, &s, &dirty));
    assert(!gfx_scale_q16(&dc, 64 * GFX_ONE, 64 * GFX_ONE));
    for (int rev = 0; rev < 2; ++rev) {
        int a = rev ? 2147483647 : -2147483647 - 1;
        int b = rev ? -2147483647 - 1 : 2147483647;
        gfx_dirty_reset(&dirty);
        memset(column, 0, sizeof column);
        gfx_draw_line(&dc.target, a, a, b, b, 1, 1);
        for (unsigned i = 0; i < 64; ++i) assert(column[i] == (i * i <= 2 * 32 * 32));
        assert(dirty.count == 1 && !dirty.rects[0].x && !dirty.rects[0].y &&
               dirty.rects[0].w == 1 && dirty.rects[0].h == 46);
    }
    for (unsigned rev = 0; rev < 2; ++rev) {
        gfx_surface_init(&s, column, 16, 16, 16);
        gfx_dirty_reset(&dirty);
        assert(!gfx_state_init(&dc, &s, &dirty));
        assert(!gfx_scale_q16(&dc, 64 * GFX_ONE, 64 * GFX_ONE));
        int x0 = -2147483647 - 1, x1 = 2147483646;
        memset(column, 0, sizeof column);
        int a = rev ? x1 : x0, b = rev ? x0 : x1;
        gfx_draw_line(&dc.target, a, a / 2, b, b / 2, 0, 1);
        for (unsigned i = 0; i < 256; ++i)
            assert(column[i] == (i / 16 == (i % 16 + 1 - rev) / 2));
        assert(dirty.count == 1 && !dirty.rects[0].x && !dirty.rects[0].y &&
               dirty.rects[0].w == 16 && dirty.rects[0].h == 9 - rev);
    }
    int prior = errors;
    gfx_draw_line(&dc.target, 0, 0, 0, 0, 524288, 5);
    assert(column[0] == 5 && column[63] == 5 && errors == prior);
    gfx_dirty_reset(&dirty);
    gfx_draw_line(&dc.target, 0, 0, 0, 0, 524289, 6);
    assert(errors == prior + 1 && !dirty.count && column[0] == 5 && column[63] == 5);
    gfx_surface_init(&s, column, 1, 14, 1);
    assert(!gfx_state_init(&dc, &s, &dirty));
    for (unsigned alpha = 1; alpha <= 255; ++alpha) {
        gfx_dirty_reset(&dirty);
        memset(column, 0, sizeof column);
        gfx_fill_rounded_rect(&dc.target, 0, 0, 14, 14, 7, (alpha << 24) | 0xffffff);
        unsigned first = 14;
        for (unsigned i = 0; i < 14; ++i) {
            int dy = 13 - 2 * (int)i;
            unsigned reach = 0;
            for (int v = 97; v <= 112; ++v)
                if (v*v <= 64 * (196 - dy*dy)) ++reach;
            unsigned opacity = alpha * reach / 16;
            if (opacity && first == 14) first = i;
            assert(column[i] == opacity * 0x01010101u);
        }
        assert(dirty.count == (first < 14));
        if (dirty.count) {
            assert(!dirty.rects[0].x && dirty.rects[0].w == 1);
            assert(dirty.rects[0].y == (int)first && dirty.rects[0].h == 14 - 2 * first);
        }
    }
    gfx_surface_init(&s, column, 6, 6, 8);
    for (unsigned i = 0; i < 48; ++i) column[i] = 0xff0000ff;
    gfx_dirty_reset(&dirty);
    assert(!gfx_state_init(&dc, &s, &dirty));
    gfx_set_clip_rect(&dc, 1, 2, 4, 2);
    gfx_fill_rounded_rect(&dc.target, 0, 0, 6, 6, 2, 0x80ff0000);
    for (unsigned i = 0; i < 48; ++i) {
        int inside = i % 8 >= 1 && i % 8 < 5 && i / 8 >= 2 && i / 8 < 4;
        assert(column[i] == (inside ? 0xff80007f : 0xff0000ff));
    }
    assert(dirty.count == 1 && dirty.rects[0].x == 1 && dirty.rects[0].y == 2 &&
           dirty.rects[0].w == 4 && dirty.rects[0].h == 2);
    gfx_dirty_reset(&dirty);
    memset(column, 0, sizeof column);
    gfx_set_clip_rect(&dc, 1, 1, 4, 4);
    assert(!gfx_translate(&dc, 1, 1));
    assert(!gfx_scale_q16(&dc, 2 * GFX_ONE, 2 * GFX_ONE));
    gfx_fill_rect(&dc.target, 0, 0, 2, 2, 1);
    gfx_draw_line(&dc.target, 1, 3, 1, -2, 0, 2);
    gfx_draw_line(&dc.target, -2, 1, 3, 1, 0, 3);
    for (unsigned i = 0; i < 48; ++i) {
        unsigned x = i % 8, y = i / 8;
        int inside = x >= 1 && x < 5 && y >= 1 && y < 5;
        assert(column[i] == (!inside ? 0u : y == 3 ? 3u : x == 3 ? 2u : 1u));
    }
    assert(dirty.count == 3 && dirty.rects[1].x == 3 && dirty.rects[1].w == 1 &&
           dirty.rects[1].h == 4 && dirty.rects[2].y == 3 &&
           dirty.rects[2].w == 4 && dirty.rects[2].h == 1);
    test_thin_clipping();
    test_strokes();
    test_shared_mapping();
    test_shared_views();
    test_coverage();
    return 0;
}
