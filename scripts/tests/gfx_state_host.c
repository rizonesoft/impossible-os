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
    close(fd);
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
    test_shared_mapping();
    test_coverage();
    return 0;
}
