/* ============================================================================
 * vpd.c -- Visual POST Display, Tier 1 (pre-splash)
 *
 * Renders named boot stages with status indicators directly to VRAM
 * using the embedded 5×7 micro-font.  Zero dependencies on heap, PMM,
 * klog, or framebuffer driver.
 *
 * Layout (top-left corner of screen):
 *   Each stage: [status_square 5×5] [name text] [POST hex] [+NNNms]
 *   10px per row (7px text + 3px gap)
 *   Phase separators: 1px gray line between phase groups
 * ============================================================================ */

#include "kernel/klog.h"
#include "kernel/vpd.h"
#include "kernel/vpd_font.h"
#include "kernel/boot_info.h"
#include "kernel/boot_init.h"
#include "kernel/boot_timing.h"
#include "kernel/uefi_runtime.h"
#include "kernel/drivers/framebuffer.h"   /* fb_vram_view */
#include "boot/ab_boot_metadata.h"  /* AB_BOOT_* slot/reason/try constants */

/* ---- State --------------------------------------------------------------- */

static volatile uint32_t *s_fb;
static uint32_t  s_pitch_px;
static uint32_t  s_width;
static uint32_t  s_height;
static int       s_active;
static int       s_refused;   /* vpd_display_refused(): never draw again */
static int       s_banner_shown;  /* 1 if crash banner was rendered */
static int       s_last_boot_ok = -1;   /* 1 = succeeded, 0 = failed, -1 = unknown */
static uint16_t  s_last_boot_post;      /* POST code from previous boot */
static uint32_t  s_row;        /* current Y position (next stage row) */
static uint8_t   s_last_phase; /* phase of the previous stage */
static uint32_t  s_last_row_y; /* Y position of the current in-progress stage */
static int       s_has_current; /* 1 if a stage is currently in-progress */

/* TSC for timing */
static uint64_t  s_stage_tsc;  /* TSC when current stage began */
static uint32_t  s_stage_count; /* total stages seen (for progress estimate) */

/* Progress bar constants */
#define VPD_BAR_HEIGHT    4
#define VPD_BAR_GAP       8   /* gap between last row and progress bar */
#define VPD_BAR_COLOR     0x000078D4  /* accent blue */
#define VPD_BAR_BG        0x00282828  /* dark gray track */

static inline uint64_t vpd_rdtsc(void)
{
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

/* ---- Layout constants ---------------------------------------------------- */

#define VPD_CHAR_W        VPD_CELL_W  /* 6px per char -- native 1× */
#define VPD_LEFT_MARGIN    8
#define VPD_TOP_MARGIN    10
#define VPD_ROW_HEIGHT    (VPD_GLYPH_H + 3)  /* 10px: 7px text + 3px gap */
#define VPD_SQUARE_SIZE    VPD_GLYPH_H        /* 7px square */
#define VPD_SQUARE_GAP     6
#define VPD_NAME_X        (VPD_LEFT_MARGIN + VPD_SQUARE_SIZE + VPD_SQUARE_GAP)
#define VPD_CODE_X        (VPD_NAME_X + 14 * VPD_CHAR_W)  /* fixed column for POST hex */
#define VPD_TIME_X        (VPD_CODE_X + 6 * VPD_CHAR_W)   /* fixed column for timing */
#define VPD_MS_X          (VPD_TIME_X + 5 * VPD_CHAR_W)   /* "ms" suffix always here */
#define VPD_MAX_ROWS      30
#define VPD_SEPARATOR_H    1
#define VPD_SEPARATOR_W   (VPD_MS_X + 3 * VPD_CHAR_W)     /* width covers all columns */

/* ---- Colors -------------------------------------------------------------- */

#define VPD_COLOR_BG       0x00000000
#define VPD_COLOR_TEXT     0x00C0C0C0
#define VPD_COLOR_DONE     0x0000CC00
#define VPD_COLOR_PROGRESS 0x00CCCC00
#define VPD_COLOR_FAIL     0x00FF2222
#define VPD_COLOR_PENDING  0x00404040
#define VPD_COLOR_SEPARATOR 0x00333333
#define VPD_COLOR_LABEL    0x00808080
#define VPD_COLOR_VALUE    0x00E0E0E0

/* ---- Helpers ------------------------------------------------------------- */

static void vpd_fill_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                           uint32_t color)
{
    uint32_t cy, cx;
    for (cy = y; cy < y + h && cy < s_height; cy++)
        for (cx = x; cx < x + w && cx < s_width; cx++)
            s_fb[cy * s_pitch_px + cx] = color;
}

/* Draw a checkmark at 1× native scale */
static void vpd_draw_check(uint32_t x, uint32_t y, uint32_t color)
{
    static const uint8_t check[7] = {
        0x00, /* ..... */
        0x08, /* ....X */
        0x08, /* ....X */
        0x10, /* ...X. */
        0x90, /* X..X. */
        0x60, /* .XX.. */
        0x20, /* ..X.. */
    };
    uint32_t row, col;
    for (row = 0; row < 7; row++) {
        uint8_t bits = check[row];
        for (col = 0; col < 5; col++) {
            if (bits & (0x80 >> col)) {
                uint32_t px = x + col;
                uint32_t py = y + row;
                if (px < s_width && py < s_height)
                    s_fb[py * s_pitch_px + px] = color;
            }
        }
    }
}

/* 1× native text rendering -- one font pixel = one screen pixel */
static void vpd_puts_scaled(uint32_t x, uint32_t y, const char *s,
                              uint32_t color)
{
    while (*s) {
        char c = *s;
        const uint8_t *glyph;
        uint32_t row, col;

        if (c < VPD_FIRST || c > VPD_LAST) c = '?';
        glyph = vpd_font_data[c - VPD_FIRST];

        for (row = 0; row < VPD_GLYPH_H; row++) {
            uint8_t bits = glyph[row];
            for (col = 0; col < VPD_GLYPH_W; col++) {
                if (bits & (0x80 >> col)) {
                    uint32_t px = x + col;
                    uint32_t py = y + row;
                    if (px < s_width && py < s_height)
                        s_fb[py * s_pitch_px + px] = color;
                }
            }
        }
        x += VPD_CELL_W;
        s++;
    }
}

static void vpd_puthex16_scaled(uint32_t x, uint32_t y, uint16_t val,
                                  uint32_t color)
{
    static const char hex[] = "0123456789ABCDEF";
    char buf[5];
    buf[0] = hex[(val >> 12) & 0xF];
    buf[1] = hex[(val >>  8) & 0xF];
    buf[2] = hex[(val >>  4) & 0xF];
    buf[3] = hex[ val        & 0xF];
    buf[4] = '\0';
    vpd_puts_scaled(x, y, buf, color);
}

static void vpd_putu32_scaled(uint32_t x, uint32_t y, uint32_t val,
                                uint32_t color)
{
    char buf[12];
    int i = 0, j;
    if (val == 0) { vpd_puts_scaled(x, y, "0", color); return; }
    while (val > 0 && i < 11) { buf[i++] = (char)('0' + val % 10); val /= 10; }
    /* Reverse into a proper string */
    {
        char rev[12];
        for (j = 0; j < i; j++) rev[j] = buf[i - 1 - j];
        rev[i] = '\0';
        vpd_puts_scaled(x, y, rev, color);
    }
}

/* Render right-aligned timing: "  NNNms" with ms suffix at fixed position */
static void vpd_render_timing(uint32_t y, uint32_t ms)
{
    uint32_t v = ms, digits = 0;
    if (v == 0) digits = 1;
    while (v > 0) { digits++; v /= 10; }
    /* Right-align: number ends just before VPD_MS_X */
    uint32_t tx = VPD_MS_X - digits * VPD_CHAR_W;
    vpd_putu32_scaled(tx, y, ms, VPD_COLOR_PENDING);
    vpd_puts_scaled(VPD_MS_X, y, "ms", VPD_COLOR_PENDING);
}

/* Phase heading names */
static const char *s_phase_names[] = {
    "PHASE 0 -- Critical Init",
    "PHASE 1 -- Platform Services",
    "PHASE 2 -- System Services",
    "PHASE 3 -- User Platform",
};

/* ---- Public API ---------------------------------------------------------- */

/* ---- UEFI variable helpers (UCS-2 names) -------------------------------- */

static const uint16_t s_var_boot_current[]= {'B','o','o','t','C','u','r','r','e','n','t',0};
static const uint16_t s_var_secure_boot[] = {'S','e','c','u','r','e','B','o','o','t',0};
static const uint16_t s_var_setup_mode[]  = {'S','e','t','u','p','M','o','d','e',0};
static const uint16_t s_var_timeout[]     = {'T','i','m','e','o','u','t',0};
static const uint16_t s_var_os_ind_sup[]  = {'O','s','I','n','d','i','c','a','t','i','o','n','s',
                                              'S','u','p','p','o','r','t','e','d',0};
static const uint16_t s_var_os_ind[]      = {'O','s','I','n','d','i','c','a','t','i','o','n','s',0};

static int vpd_read_u8_var(const uint16_t *name, uint8_t *out)
{
    struct boot_uefi_guid g = EFI_GLOBAL_VARIABLE_GUID;
    uint64_t sz = 1;
    uint32_t attrs = 0;
    uint64_t st = uefi_get_variable(&g, name, &attrs, &sz, out);
    return (st == 0 && sz == 1) ? 0 : -1;
}

static int vpd_read_u16_var(const uint16_t *name, uint16_t *out)
{
    struct boot_uefi_guid g = EFI_GLOBAL_VARIABLE_GUID;
    uint64_t sz = 2;
    uint32_t attrs = 0;
    uint64_t st = uefi_get_variable(&g, name, &attrs, &sz, out);
    return (st == 0 && sz == 2) ? 0 : -1;
}

static int vpd_read_u64_var(const uint16_t *name, uint64_t *out)
{
    struct boot_uefi_guid g = EFI_GLOBAL_VARIABLE_GUID;
    uint64_t sz = 8;
    uint32_t attrs = 0;
    uint64_t st = uefi_get_variable(&g, name, &attrs, &sz, out);
    return (st == 0 && sz == 8) ? 0 : -1;
}

/* Read Boot#### description (UCS-2 → ASCII, truncated to buf_len-1) */
static int vpd_read_boot_entry_desc(uint16_t num, char *buf, uint32_t buf_len)
{
    struct boot_uefi_guid g = EFI_GLOBAL_VARIABLE_GUID;
    static const char hx[] = "0123456789ABCDEF";
    uint16_t var_name[] = {'B','o','o','t',0,0,0,0,0};
    uint8_t data[256];
    uint64_t sz = sizeof(data);
    uint32_t attrs = 0;
    uint16_t *desc;
    uint32_t desc_offset, i;

    /* Build "Boot0001" UCS-2 name */
    var_name[4] = (uint16_t)hx[(num >> 12) & 0xF];
    var_name[5] = (uint16_t)hx[(num >>  8) & 0xF];
    var_name[6] = (uint16_t)hx[(num >>  4) & 0xF];
    var_name[7] = (uint16_t)hx[ num        & 0xF];

    if (uefi_get_variable(&g, var_name, &attrs, &sz, data) != 0 || sz < 8)
        return -1;

    /* EFI_LOAD_OPTION: uint32 attrs + uint16 path_len + UCS-2 desc */
    desc_offset = 6;
    desc = (uint16_t *)(data + desc_offset);

    for (i = 0; i < buf_len - 1 && desc_offset + (i + 1) * 2 <= sz; i++) {
        uint16_t ch = desc[i];
        if (ch == 0) break;
        buf[i] = (ch < 128) ? (char)ch : '?';
    }
    buf[i] = '\0';
    return (int)i;
}

/* Compute total RAM in MiB from the memory map */
static uint32_t vpd_total_ram_mb(void)
{
    uint64_t total = 0;
    uint32_t i;
    for (i = 0; i < g_boot_info.mmap_count; i++)
        total += g_boot_info.mmap[i].length;
    return (uint32_t)(total / (1024 * 1024));
}

/* Render the info header block above the boot table */
/* Render one A/B slot status line (TODO-21 sec6). Health is derived from
 * tries vs AB_BOOT_MAX_TRIES (bootable/EXHAUSTED), NOT from the successful
 * flag -- a fresh slot is bootable+pending, an exhausted once-good slot is
 * unbootable. `successful` is surfaced separately as verified/pending. */
static void vpd_render_ab_slot(uint32_t y, uint32_t label_x, uint32_t val_x,
                               int slot, int active, uint32_t tries,
                               int successful)
{
    char lbl[8] = "Slot A:";
    lbl[5] = (char)('A' + slot);
    vpd_puts_scaled(label_x, y, lbl, VPD_COLOR_LABEL);
    vpd_puts_scaled(val_x, y, active ? "[active]" : "[standby]",
                    active ? VPD_COLOR_VALUE : VPD_COLOR_LABEL);
    vpd_puts_scaled(val_x + 10 * VPD_CHAR_W, y, "tries=", VPD_COLOR_LABEL);
    vpd_putu32_scaled(val_x + 16 * VPD_CHAR_W, y, tries, VPD_COLOR_VALUE);
    if (tries >= AB_BOOT_MAX_TRIES)
        vpd_puts_scaled(val_x + 18 * VPD_CHAR_W, y, "EXHAUSTED",
                         VPD_COLOR_FAIL);
    else
        vpd_puts_scaled(val_x + 18 * VPD_CHAR_W, y, "bootable",
                         VPD_COLOR_DONE);
    vpd_puts_scaled(val_x + 28 * VPD_CHAR_W, y,
                    successful ? "verified" : "pending",
                    successful ? VPD_COLOR_VALUE : VPD_COLOR_PENDING);
}

static void vpd_render_info_header(void)
{
    uint32_t y = VPD_TOP_MARGIN;
    uint32_t label_x = VPD_LEFT_MARGIN;
    uint32_t val_x = VPD_LEFT_MARGIN + 16 * VPD_CHAR_W;

    /* Line 1: Display resolution + pixel format */
    {
        static const char *pf[] = { "RGBX", "BGRX", "BitMask" };
        const char *fmt = (g_boot_info.fb.pixel_format < 3)
                          ? pf[g_boot_info.fb.pixel_format] : "?";
        vpd_puts_scaled(label_x, y, "Display:", VPD_COLOR_LABEL);
        vpd_putu32_scaled(val_x, y, g_boot_info.fb.width, VPD_COLOR_VALUE);
        vpd_puts_scaled(val_x + 4 * VPD_CHAR_W, y, "x", VPD_COLOR_LABEL);
        vpd_putu32_scaled(val_x + 5 * VPD_CHAR_W, y,
                           g_boot_info.fb.height, VPD_COLOR_VALUE);
        vpd_puts_scaled(val_x + 9 * VPD_CHAR_W, y, fmt, VPD_COLOR_LABEL);
    }
    y += VPD_ROW_HEIGHT;

    /* Line 2: RAM */
    {
        uint32_t mb = vpd_total_ram_mb();
        vpd_puts_scaled(label_x, y, "RAM:", VPD_COLOR_LABEL);
        vpd_putu32_scaled(val_x, y, mb, VPD_COLOR_VALUE);
        vpd_puts_scaled(val_x + 5 * VPD_CHAR_W, y, "MiB", VPD_COLOR_LABEL);
    }
    y += VPD_ROW_HEIGHT;

    /* Line 3: TSC Frequency */
    {
        uint64_t freq = g_boot_info.timing.tsc_freq;
        vpd_puts_scaled(label_x, y, "TSC Freq:", VPD_COLOR_LABEL);
        if (freq > 0) {
            vpd_putu32_scaled(val_x, y, (uint32_t)(freq / 1000000),
                               VPD_COLOR_VALUE);
            vpd_puts_scaled(val_x + 5 * VPD_CHAR_W, y, "MHz",
                             VPD_COLOR_LABEL);
        } else {
            vpd_puts_scaled(val_x, y, "N/A", VPD_COLOR_PENDING);
        }
    }
    y += VPD_ROW_HEIGHT;

    /* Line 4: UEFI Boot Time -- shares boot_timing_uefi_total_ms() with
     * the boot_timing_init() klog line so the two cannot drift. */
    {
        uint32_t ms = boot_timing_uefi_total_ms();
        vpd_puts_scaled(label_x, y, "UEFI Boot:", VPD_COLOR_LABEL);
        if (ms > 0) {
            vpd_putu32_scaled(val_x, y, ms, VPD_COLOR_VALUE);
            vpd_puts_scaled(val_x + 4 * VPD_CHAR_W, y, "ms",
                             VPD_COLOR_LABEL);
        } else {
            vpd_puts_scaled(val_x, y, "N/A", VPD_COLOR_PENDING);
        }
    }
    y += VPD_ROW_HEIGHT;

    /* Line 5: ACPI */
    {
        vpd_puts_scaled(label_x, y, "ACPI:", VPD_COLOR_LABEL);
        if (g_boot_info.acpi_available) {
            vpd_puts_scaled(val_x, y, "v", VPD_COLOR_VALUE);
            vpd_putu32_scaled(val_x + 1 * VPD_CHAR_W, y,
                               (uint32_t)g_boot_info.acpi_version,
                               VPD_COLOR_VALUE);
        } else {
            vpd_puts_scaled(val_x, y, "Not available", VPD_COLOR_PENDING);
        }
    }
    y += VPD_ROW_HEIGHT;

    /* Line 6: Boot Current + entry description */
    {
        uint16_t current = 0;
        vpd_puts_scaled(label_x, y, "Boot Current:", VPD_COLOR_LABEL);
        if (vpd_read_u16_var(s_var_boot_current, &current) == 0) {
            char desc[40];
            vpd_puts_scaled(val_x, y, "Boot", VPD_COLOR_VALUE);
            vpd_puthex16_scaled(val_x + 4 * VPD_CHAR_W, y, current,
                                 VPD_COLOR_VALUE);
            if (vpd_read_boot_entry_desc(current, desc, sizeof(desc)) > 0) {
                uint32_t dx = val_x + 9 * VPD_CHAR_W;
                vpd_puts_scaled(dx, y, desc, VPD_COLOR_LABEL);
            }
        } else {
            vpd_puts_scaled(val_x, y, "N/A", VPD_COLOR_PENDING);
        }
    }
    y += VPD_ROW_HEIGHT;

    /* Line 7: Secure Boot */
    {
        uint8_t sb = 0;
        vpd_puts_scaled(label_x, y, "Secure Boot:", VPD_COLOR_LABEL);
        if (vpd_read_u8_var(s_var_secure_boot, &sb) == 0) {
            if (sb)
                vpd_puts_scaled(val_x, y, "ENABLED", VPD_COLOR_DONE);
            else
                vpd_puts_scaled(val_x, y, "DISABLED", VPD_COLOR_PROGRESS);
        } else {
            vpd_puts_scaled(val_x, y, "N/A", VPD_COLOR_PENDING);
        }
    }
    y += VPD_ROW_HEIGHT;

    /* Line 8: Setup Mode */
    {
        uint8_t sm = 0;
        vpd_puts_scaled(label_x, y, "Setup Mode:", VPD_COLOR_LABEL);
        if (vpd_read_u8_var(s_var_setup_mode, &sm) == 0) {
            if (sm)
                vpd_puts_scaled(val_x, y, "SETUP", VPD_COLOR_PROGRESS);
            else
                vpd_puts_scaled(val_x, y, "USER", VPD_COLOR_DONE);
        } else {
            vpd_puts_scaled(val_x, y, "N/A", VPD_COLOR_PENDING);
        }
    }
    y += VPD_ROW_HEIGHT;

    /* Line 9: Boot Timeout */
    {
        uint16_t timeout = 0;
        vpd_puts_scaled(label_x, y, "Boot Timeout:", VPD_COLOR_LABEL);
        if (vpd_read_u16_var(s_var_timeout, &timeout) == 0) {
            vpd_putu32_scaled(val_x, y, (uint32_t)timeout, VPD_COLOR_VALUE);
            vpd_puts_scaled(val_x + 4 * VPD_CHAR_W, y, "sec",
                             VPD_COLOR_LABEL);
        } else {
            vpd_puts_scaled(val_x, y, "N/A", VPD_COLOR_PENDING);
        }
    }
    y += VPD_ROW_HEIGHT;

    /* Line 10: OsIndications */
    {
        uint64_t supported = 0, active = 0;
        vpd_puts_scaled(label_x, y, "FW UI Reboot:", VPD_COLOR_LABEL);
        if (vpd_read_u64_var(s_var_os_ind_sup, &supported) == 0) {
            if (supported & 1) {
                vpd_read_u64_var(s_var_os_ind, &active);
                if (active & 1)
                    vpd_puts_scaled(val_x, y, "REQUESTED",
                                     VPD_COLOR_PROGRESS);
                else
                    vpd_puts_scaled(val_x, y, "Available",
                                     VPD_COLOR_VALUE);
            } else {
                vpd_puts_scaled(val_x, y, "Not supported",
                                 VPD_COLOR_PENDING);
            }
        } else {
            vpd_puts_scaled(val_x, y, "N/A", VPD_COLOR_PENDING);
        }
    }
    y += VPD_ROW_HEIGHT;

    /* Line 11: Last Boot Status + phase info + POST code */
    {
        uint32_t sx;
        vpd_puts_scaled(label_x, y, "Last Boot:", VPD_COLOR_LABEL);
        if (s_last_boot_ok == 1) {
            vpd_puts_scaled(val_x, y, "SUCCEEDED", VPD_COLOR_DONE);
            sx = val_x + 10 * VPD_CHAR_W;
        } else if (s_last_boot_ok == 0) {
            uint16_t pc = s_last_boot_post;
            const char *phase_str;
            /* POST16_BOOT_FAILED is the generic panic sentinel (0xFFFE) -- it
             * is not a phase code, so do not let it classify as Phase 3. The
             * exact failing stage is lost when the panic path overwrites the
             * NVRAM milestone; recovering it is the stage-preservation
             * follow-up tracked in the VPD crash-persistence work. */
            if (pc == POST16_BOOT_FAILED)
                                   phase_str = "FAILED (panic)";
            else if (pc < 0x1000)  phase_str = "FAILED Phase 0";
            else if (pc < 0x2000)  phase_str = "FAILED Phase 1";
            else if (pc < 0x3000)  phase_str = "FAILED Phase 2";
            else if (pc < 0x4000)  phase_str = "FAILED Phase 3";
            else if (pc >= 0xB000 && pc < 0xC000)
                                   phase_str = "FAILED (bootloader)";
            else if (pc >= 0xD000 && pc < 0xE000)
                                   phase_str = "FAILED (diag)";
            else                   phase_str = "FAILED (reserved)";
            vpd_puts_scaled(val_x, y, phase_str, VPD_COLOR_FAIL);
            sx = val_x + 15 * VPD_CHAR_W;
        } else {
            vpd_puts_scaled(val_x, y, "FIRST BOOT", VPD_COLOR_PENDING);
            sx = 0;
        }
        if (sx && s_banner_shown) {
            vpd_puts_scaled(sx, y, "(0x", VPD_COLOR_LABEL);
            vpd_puthex16_scaled(sx + 3 * VPD_CHAR_W, y,
                                 s_last_boot_post, VPD_COLOR_LABEL);
            vpd_puts_scaled(sx + 7 * VPD_CHAR_W, y, ")", VPD_COLOR_LABEL);
        }
    }
    y += VPD_ROW_HEIGHT;

    /* Line 12+: A/B dual-slot status (sec6). Only when the loader published
     * the slot snapshot (an uncounted dual-slot boot publishes it without a
     * writable extent); a single-slot disk shows one summary line. The
     * snapshot is the bootloader's as-selected view (boot_info),
     * authoritative vs the mutating on-disk record. */
    if (ab_boot_status_published(g_boot_info.ab_status_valid)) {
        unsigned int active = g_boot_info.active_slot;
        vpd_render_ab_slot(y, label_x, val_x, AB_BOOT_SLOT_A,
                           active == AB_BOOT_SLOT_A,
                           g_boot_info.ab_slot_tries[AB_BOOT_SLOT_A],
                           (g_boot_info.ab_slot_flags &
                            ab_boot_slot_flag(AB_BOOT_SLOT_A)) != 0);
        y += VPD_ROW_HEIGHT;
        vpd_render_ab_slot(y, label_x, val_x, AB_BOOT_SLOT_B,
                           active == AB_BOOT_SLOT_B,
                           g_boot_info.ab_slot_tries[AB_BOOT_SLOT_B],
                           (g_boot_info.ab_slot_flags &
                            ab_boot_slot_flag(AB_BOOT_SLOT_B)) != 0);
        y += VPD_ROW_HEIGHT;
        /* Distinct rollback vs both-exhausted messages: a terminal
         * both-exhausted state must NOT read as a simple rollback. */
        if (g_boot_info.ab_select_reason == AB_BOOT_SEL_ROLLBACK) {
            uint32_t from = (g_boot_info.ab_from_slot < AB_BOOT_SLOT_COUNT)
                            ? g_boot_info.ab_from_slot : 0u;
            char msg[20] = "Rolled back from A";
            msg[17] = (char)('A' + from);
            vpd_puts_scaled(label_x, y, msg, VPD_COLOR_FAIL);
            vpd_puts_scaled(label_x + 19 * VPD_CHAR_W, y, "failures=",
                             VPD_COLOR_LABEL);
            vpd_putu32_scaled(label_x + 28 * VPD_CHAR_W, y,
                               g_boot_info.ab_slot_tries[from], VPD_COLOR_FAIL);
            y += VPD_ROW_HEIGHT;
        } else if (g_boot_info.ab_select_reason ==
                   AB_BOOT_SEL_BOTH_EXHAUSTED) {
            vpd_puts_scaled(label_x, y,
                             "Both slots exhausted -- booting least-bad",
                             VPD_COLOR_FAIL);
            y += VPD_ROW_HEIGHT;
        }
    } else if (g_boot_info.ab_meta_lba != 0) {
        /* A/B disk but the loader did not publish the status snapshot (an
         * older same-version bootloader) -- do NOT synthesize a healthy
         * zero-state that could mask a real rollback. */
        vpd_puts_scaled(label_x, y, "A/B Boot:", VPD_COLOR_LABEL);
        vpd_puts_scaled(val_x, y, "snapshot unavailable", VPD_COLOR_PENDING);
        y += VPD_ROW_HEIGHT;
    } else {
        vpd_puts_scaled(label_x, y, "A/B Boot:", VPD_COLOR_LABEL);
        vpd_puts_scaled(val_x, y, "single-slot", VPD_COLOR_PENDING);
        y += VPD_ROW_HEIGHT;
    }

    /* Empty row + separator below info header */
    y += VPD_ROW_HEIGHT;
    vpd_fill_rect(VPD_LEFT_MARGIN, y, VPD_SEPARATOR_W, VPD_SEPARATOR_H,
                   VPD_COLOR_SEPARATOR);

    /* Boot table starts below separator */
    s_row = y + VPD_SEPARATOR_H + VPD_ROW_HEIGHT / 2;
}

void vpd_init(void)
{
    /* Respect boot.conf postbars setting (0=off, 1=on, 2=diag).
     * If config not yet parsed (config_found=0), default is off. */
    if (g_boot_info.config.config_found && !g_boot_info.config.postbars) {
        s_active = 0;
        return;
    }
    /* If config not parsed yet but postbars defaults to 0, still init --
     * bare-metal diagnostics need VPD before config is available.
     * vpd_stop_tier1() will clean up if postbars ends up being 0. */

    if (!g_boot_info.fb_available || !fb_vram_view()) {
        s_active = 0;
        return;
    }

    s_fb       = fb_vram_view();
    s_pitch_px = g_boot_info.fb.pitch / 4;
    s_width    = g_boot_info.fb.width;
    s_height   = g_boot_info.fb.height;
    s_last_phase = 0xFF; /* no previous phase */
    s_has_current = 0;
    s_active   = 1;

    /* Render info header -- boot table starts below it */
    vpd_render_info_header();
}

/* Safe TSC-delta-to-ms for VPD stage timing. Mirrors the guards in
 * boot_progress.c (freq < 1000 refused) and boot_timing.c (multiply-overflow +
 * uint32 saturation), and rejects a backwards TSC. Returns 1 + *ms on success;
 * returns 0 (caller suppresses the row timing) rather than printing a
 * plausible-but-false duration on implausible/corrupt timing input. */
static int vpd_stage_elapsed_ms(uint64_t now, uint64_t then, uint32_t *ms)
{
    uint64_t freq = g_boot_info.timing.tsc_freq;
    uint64_t delta, val;
    if (freq < 1000 || then == 0 || now < then) /* uncalibrated/unset/backwards */
        return 0;
    delta = now - then;
    if (delta > 0xFFFFFFFFFFFFFFFFull / 1000)  /* * 1000 would overflow u64 */
        return 0;
    val = (delta * 1000) / freq;
    if (val > 0xFFFFFFFFull)                    /* would truncate -> suppress */
        return 0;
    *ms = (uint32_t)val;
    return 1;
}

void vpd_stage_begin(uint8_t phase, const char *name, uint16_t postcode)
{
    if (!s_active)
        return;

    /* Mark previous stage as done */
    if (s_has_current) {
        vpd_fill_rect(VPD_LEFT_MARGIN, s_last_row_y,
                       VPD_SQUARE_SIZE, VPD_SQUARE_SIZE, VPD_COLOR_BG);
        vpd_draw_check(VPD_LEFT_MARGIN, s_last_row_y, VPD_COLOR_DONE);

        {
            uint32_t ms;
            if (vpd_stage_elapsed_ms(vpd_rdtsc(), s_stage_tsc, &ms))
                vpd_render_timing(s_last_row_y, ms);
        }
    }

    /* Phase heading + separator when phase changes */
    if (s_last_phase != 0xFF && phase != s_last_phase) {
        s_row += VPD_ROW_HEIGHT;  /* 1 blank line before separator */
        vpd_fill_rect(VPD_LEFT_MARGIN, s_row,
                       VPD_SEPARATOR_W, VPD_SEPARATOR_H,
                       VPD_COLOR_SEPARATOR);
        s_row += VPD_SEPARATOR_H + VPD_ROW_HEIGHT / 2;
    }
    if (phase != s_last_phase && phase < 4) {
        const char *hn = s_phase_names[phase];
        uint32_t hlen = 0;
        while (hn[hlen]) hlen++;
        vpd_puts_scaled(VPD_LEFT_MARGIN, s_row, hn, VPD_COLOR_VALUE);
        /* 2px underline directly below the heading text */
        vpd_fill_rect(VPD_LEFT_MARGIN, s_row + VPD_GLYPH_H + 1,
                       hlen * VPD_CHAR_W, 2, VPD_COLOR_VALUE);
        s_row += VPD_ROW_HEIGHT * 2;  /* heading + underline + blank line */
    }
    s_last_phase = phase;

    /* Bounds check -- if the new stage would overflow the visible table, clear
     * s_has_current so a later vpd_stage_fail() cannot mark the previous
     * (already-completed) row as the failure point. The NVRAM POST code still
     * captures the failure for the next-boot banner. */
    if (s_row + VPD_ROW_HEIGHT > s_height || s_row / VPD_ROW_HEIGHT > VPD_MAX_ROWS) {
        s_has_current = 0;
        return;
    }

    /* Draw status square (yellow = in progress) */
    vpd_fill_rect(VPD_LEFT_MARGIN, s_row, VPD_SQUARE_SIZE, VPD_SQUARE_SIZE,
                   VPD_COLOR_PROGRESS);

    /* Draw stage name at fixed column with dot leaders to the POST column.
     * The name column is 14 cells wide (VPD_NAME_X to VPD_CODE_X). Render the
     * name truncated to 13 cells so a long label like "PCI_NET_DEFERRED" cannot
     * bleed into the fixed POST-code column, then fill the remainder with a dim
     * space + dot leaders so the eye tracks name -> code. Tolerates NULL. */
    {
        char nbuf[14];
        uint32_t ni = 0;
        const char *nsrc = name ? name : "?";
        while (ni < 13 && nsrc[ni]) { nbuf[ni] = nsrc[ni]; ni++; }
        nbuf[ni] = '\0';
        vpd_puts_scaled(VPD_NAME_X, s_row, nbuf, VPD_COLOR_TEXT);
        if (ni < 13) {
            char dots[14];
            uint32_t total = 13 - ni;   /* cells to fill: space + dots */
            uint32_t di = 0;
            dots[di++] = ' ';
            while (di < total) { dots[di++] = '.'; }
            dots[di] = '\0';
            vpd_puts_scaled(VPD_NAME_X + ni * VPD_CHAR_W, s_row, dots,
                             VPD_COLOR_SEPARATOR);
        }
    }

    /* Draw POST code at fixed column */
    vpd_puthex16_scaled(VPD_CODE_X, s_row, postcode, VPD_COLOR_PENDING);

    /* Record state for done/timing */
    s_last_row_y = s_row;
    s_has_current = 1;
    s_stage_tsc = vpd_rdtsc();

    /* Advance to next row */
    s_row += VPD_ROW_HEIGHT;

    s_stage_count++;
}

void vpd_update_progress(uint8_t percent)
{
    (void)percent; /* progress bar removed -- too much visual clutter */
}

void vpd_stage_done(void)
{
    if (!s_active || !s_has_current)
        return;

    /* Mark current stage done: clear the square + draw a green checkmark
     * (mirrors the prior-stage path in vpd_stage_begin so the final completed
     * stage also shows a checkmark, not a solid green square). */
    vpd_fill_rect(VPD_LEFT_MARGIN, s_last_row_y,
                   VPD_SQUARE_SIZE, VPD_SQUARE_SIZE, VPD_COLOR_BG);
    vpd_draw_check(VPD_LEFT_MARGIN, s_last_row_y, VPD_COLOR_DONE);

    /* Render elapsed time (suppressed on uncalibrated/backwards/overflow TSC) */
    {
        uint32_t ms;
        if (vpd_stage_elapsed_ms(vpd_rdtsc(), s_stage_tsc, &ms))
            vpd_render_timing(s_last_row_y, ms);
    }

    s_has_current = 0;
}

void vpd_stage_fail(void)
{
    if (!s_active || !s_has_current)
        return;

    vpd_fill_rect(VPD_LEFT_MARGIN, s_last_row_y,
                   VPD_SQUARE_SIZE, VPD_SQUARE_SIZE, VPD_COLOR_FAIL);

    vpd_puts_scaled(VPD_SEPARATOR_W - 30, s_last_row_y, "FAIL", VPD_COLOR_FAIL);

    s_has_current = 0;
}

int vpd_is_active(void)
{
    return s_active;
}

/* ---- POST16 code → name lookup ------------------------------------------ */

struct post16_entry { uint16_t code; const char *name; };

/* Bootloader codes (0xB0xx) mirror the POST16_BL_* defines in
 * src/boot/uefi/bootx64.c. If you add a new bootloader milestone there,
 * update this table OR regenerate via tools/post16-manifest/generate.sh
 * (the manifest has names -> codes; this table is the inverse).
 */
static const struct post16_entry s_post16_names[] = {
    { 0xB001, "BL_ENTRY" },     { 0xB010, "BL_GOP" },
    { 0xB020, "BL_KERNEL_OPEN" }, { 0xB021, "BL_KERNEL_LOAD" },
    { 0xB030, "BL_RSDP" },      { 0xB034, "BL_ENTROPY" },
    { 0xB035, "BL_ENTROPY_OK" }, { 0xB040, "BL_MEMMAP" },
    { 0xB050, "BL_EXIT_BS" },   { 0xB060, "BL_PAGE_TABLES" },
    { 0xB070, "BL_KERNEL_JUMP" },
    { 0xB080, "BL_USB_DISC" },  { 0xB081, "BL_USB_DISC_OK" },
    { 0xB082, "BL_XHCI_DMA" },  { 0xB083, "BL_XHCI_DMA_OK" },
    { 0xB084, "BL_XHCI_TAKEOVER" }, { 0xB085, "BL_XHCI_TAKEOVER_OK" },
    { 0xB090, "BL_BOOT_DEV" },  { 0xB091, "BL_BOOT_DEV_OK" },
    { 0xB092, "BL_BOOT_FS" },   { 0xB093, "BL_BOOT_FS_OK" },
    { 0xB094, "BL_FALLBACK" },  { 0xB095, "BL_FALLBACK_OK" },
    { 0xB096, "BL_ESP_INTEGRITY" }, { 0xB097, "BL_ESP_GPT" },
    { 0xB098, "BL_ESP_BPB" },   { 0xB099, "BL_ESP_FILES" },
    { 0xB09A, "BL_ROLLBACK_REFUSE" }, { 0xB09B, "BL_ROLLBACK_PASS" },
    { 0xB09C, "BL_ESP_INTEGRITY_OK" },
    { 0xB0A0, "BL_UKI_DETECT" }, { 0xB0A1, "BL_UKI_DETECT_OK" },
    { 0xB0A2, "BL_BOOT_VAR_EXT" }, { 0xB0A3, "BL_BOOT_VAR_EXT_OK" },
    { 0xB0B0, "BL_BOOT_POLICY" }, { 0xB0B1, "BL_BOOT_POLICY_PARSE" },
    { 0xB0B2, "BL_BOOT_POLICY_DECIDE" }, { 0xB0B3, "BL_BOOT_POLICY_OK" },
    { 0xB0B4, "BL_COUNTER_SCAN" }, { 0xB0B5, "BL_COUNTER_DECR" },
    { 0xB0B6, "BL_MENU" },      { 0xB0B7, "BL_KIND_VALIDATE" },
    { 0xB0B8, "BL_KIND_VALIDATE_OK" }, { 0xB0B9, "BL_AB_SELECT" },
    { 0xB0BA, "BL_AB_SELECT_OK" }, { 0xB0BB, "BL_STORE_SHADOW" },
    { 0xB0BC, "BL_STORE_RECOVER" },
    { 0x0010, "SERIAL" },       { 0x0011, "SERIAL" },
    { 0x0012, "UEFI_RT" },      { 0x0013, "UEFI_RT" },
    { 0x0014, "UEFI_VARS" },    { 0x0016, "SECUREBOOT" },
    { 0x0018, "TPM" },
    { 0x0020, "PMM" },          { 0x0021, "PMM" },
    { 0x0030, "VMM" },          { 0x0031, "VMM" },
    { 0x0040, "HEAP" },         { 0x0041, "HEAP" },
    { 0x0050, "KLOG" },         { 0x0051, "KLOG" },
    { 0x0060, "CPUID" },        { 0x0061, "CPUID" },
    { 0x0070, "CPU_HARDEN" },   { 0x0080, "NX_POLICY" },
    { 0x0090, "SIMD" },         { 0x0091, "SIMD" },
    { 0x1000, "GDT" },          { 0x1001, "GDT" },
    { 0x1010, "IDT" },          { 0x1011, "IDT" },
    { 0x1020, "ACPI" },         { 0x1021, "ACPI" },
    { 0x1030, "LAPIC" },        { 0x1031, "LAPIC" },
    { 0x1040, "TIMER" },        { 0x1041, "TIMER" },
    { 0x1050, "RTC" },          { 0x1051, "RTC" },
    { 0x1060, "KEYBOARD" },     { 0x1061, "KEYBOARD" },
    { 0x1070, "MOUSE" },        { 0x1071, "MOUSE" },
    { 0x1080, "FB" },           { 0x1081, "FB" },
    { 0x1090, "SPLASH" },       { 0x1091, "SPLASH" },
    { 0x2000, "PCI" },          { 0x2001, "PCI" },
    { 0x2050, "AHCI" },         { 0x2051, "AHCI" },
    { 0x2060, "VFS" },          { 0x2061, "VFS" },
    { 0x2080, "REGISTRY" },     { 0x2081, "REGISTRY" },
    { 0x2090, "SMP" },          { 0x2091, "SMP" },
    { 0x20B0, "OB" },           { 0x20B1, "OB" },
    { 0x20C0, "EX" },           { 0x20C1, "EX" },
    { 0x3000, "SCHED" },        { 0x3001, "SCHED" },
    { 0x3012, "IPC" },          { 0x3013, "IPC" },
    { 0x3014, "EXEC" },         { 0x3015, "EXEC" },
    { 0x3030, "DESKTOP" },      { 0x3031, "DESKTOP" },
    { 0x3040, "COMPOSITOR" },
    { 0xFF00, "BOOT_OK" },      { 0xFFFE, "BOOT_FAILED" },
    { 0, (const char *)0 },  /* sentinel */
};

const char *vpd_post16_name(uint16_t code)
{
    const struct post16_entry *e = s_post16_names;
    while (e->name) {
        if (e->code == code) return e->name;
        e++;
    }
    return "UNKNOWN";
}

/* ---- Crash banner ------------------------------------------------------- */

void vpd_crash_banner(uint16_t last_postcode)
{
    if (s_refused || !g_boot_info.fb_available || !fb_vram_view())
        return;

    /* Ensure VPD state is set for rendering helpers */
    if (!s_fb) {
        s_fb       = fb_vram_view();
        s_pitch_px = g_boot_info.fb.pitch / 4;
        s_width    = g_boot_info.fb.width;
        s_height   = g_boot_info.fb.height;
    }

    s_banner_shown = 1;
    s_last_boot_ok = (last_postcode == POST16_BOOT_OK) ? 1 : 0;
    s_last_boot_post = last_postcode;

    /* When boot.conf parsed with postbars=0, vpd_init() early-returns and never
     * renders the info-header "Last Boot:" line, so a crash-restart on the
     * default config would show the failure on serial but nothing on screen.
     * Draw a standalone failure banner here for exactly that case. When
     * postbars>=1 (or config not yet parsed) vpd_init() renders the full header
     * with the same information, so this standalone draw is skipped to avoid a
     * redundant overlapping banner. */
    if (s_last_boot_ok == 0 &&
        g_boot_info.config.config_found && !g_boot_info.config.postbars) {
        const char *name = vpd_post16_name(last_postcode);
        uint32_t namelen = 0;
        uint32_t x = VPD_LEFT_MARGIN;
        uint32_t y = VPD_ROW_HEIGHT; /* one row below the top edge */
        uint32_t sx;
        if (!name) name = "?";
        while (name[namelen]) namelen++;
        vpd_puts_scaled(x, y, "Last boot failed: ", VPD_COLOR_FAIL);
        sx = x + 18 * VPD_CHAR_W; /* width of the label above */
        vpd_puts_scaled(sx, y, name, VPD_COLOR_FAIL);
        sx += (namelen + 1) * VPD_CHAR_W;
        vpd_puts_scaled(sx, y, "(0x", VPD_COLOR_FAIL);
        vpd_puthex16_scaled(sx + 3 * VPD_CHAR_W, y, last_postcode,
                             VPD_COLOR_FAIL);
        vpd_puts_scaled(sx + 7 * VPD_CHAR_W, y, ")", VPD_COLOR_FAIL);
    }
}

void vpd_vram_moved(void)
{
    if (!s_fb) {
        vpd_init();    /* nothing mapped it until now: start here if it is wanted */
        return;
    }
    s_fb = fb_vram_view();
    if (!s_fb) {
        s_active      = 0;
        s_has_current = 0;
        s_width       = 0;
        s_height      = 0;
    }
}

void vpd_display_refused(void)
{
    /* No final vpd_stage_done(): that would draw with the rejected layout.
     * Zero geometry turns every helper's bounds check into a no-op too. */
    s_refused     = 1;
    s_active      = 0;
    s_has_current = 0;
    s_fb          = (volatile uint32_t *)0;
    s_width       = 0;
    s_height      = 0;
    klog(LOG_INFO, "vpd", "display refused -- POST progress display retired");
}

void vpd_stop_tier1(void)
{
    if (s_has_current)
        vpd_stage_done();
    s_active = 0;
}
