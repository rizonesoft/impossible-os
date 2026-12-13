/* Link the public accessor against the real desktop implementation. */
#include "desktop/theme.h"
#include "kernel/klog.h"
#include "registry.h"

extern _Noreturn void exit(int status);
#define CHECK(expr) do { if (!(expr)) exit(1 + __LINE__ % 255); } while (0)
_Static_assert(_Generic(theme_get(), const theme_t *: 1, default: 0), "read-only theme");

static const char *paths[] = {
    "Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
    "Software\\Microsoft\\Windows\\DWM",
    "Software\\Impossible\\Theme"
};
enum { PERSONALIZE, DWM, LEGACY };
static struct {
    unsigned key;
    const char *name;
    uint32_t value, type, bytes;
    long status;
} values[] = {
    {PERSONALIZE, "AppsUseLightTheme", 1, REG_DWORD, 4, ERROR_SUCCESS},
    {PERSONALIZE, "SystemUsesLightTheme", 0, REG_DWORD, 4, ERROR_SUCCESS},
    {PERSONALIZE, "EnableTransparency", 0, REG_DWORD, 4, ERROR_SUCCESS},
    {DWM, "AccentColor", 0xffb85f00, REG_DWORD, 4, ERROR_SUCCESS},
    {DWM, "ColorizationColor", 0x991464fa, REG_DWORD, 4, ERROR_SUCCESS},
    {LEGACY, "Mode", 0, REG_DWORD, 4, ERROR_SUCCESS},
    {LEGACY, "AccentColor", 0xff1464fa, REG_DWORD, 4, ERROR_SUCCESS},
};
static unsigned available, handles, exhausted;
static unsigned char short_pad = 0xa5u;
static long missing = ERROR_FILE_NOT_FOUND;
static unsigned handle_bit(HKEY key)
{
    for (unsigned i = 0; i < 3; ++i)
        if (key == (HKEY)&paths[i]) return 1u << i;
    exit(1 + __LINE__ % 255);
}

long RegOpenKeyEx(HKEY root, const char *path, uint32_t options, uint32_t access, HKEY *out)
{
    CHECK(root == HKEY_CURRENT_USER && !options && access == KEY_READ);
    for (unsigned i = 0; i < 3; ++i) {
        if (__builtin_strcmp(path, paths[i])) continue;
        if (exhausted & (1u << i)) return ERROR_OUTOFMEMORY;
        if (available & (1u << i)) {
            *out = (HKEY)&paths[i];
            CHECK(!(handles & handle_bit(*out)));
            handles |= handle_bit(*out);
            return ERROR_SUCCESS;
        }
    }
    return missing;
}

long RegCloseKey(HKEY key)
{
    CHECK(handles & handle_bit(key));
    handles &= ~handle_bit(key);
    return ERROR_SUCCESS;
}

long RegGetValue(HKEY key, const char *sub, const char *name, uint32_t flags,
                 uint32_t *type, void *data, uint32_t *bytes)
{
    CHECK((handles & handle_bit(key)) && !sub && flags == RRF_RT_REG_DWORD && *bytes == 4);
    for (unsigned i = 0; i < sizeof(values) / sizeof(values[0]); ++i) {
        if (key != (HKEY)&paths[values[i].key] || __builtin_strcmp(name, values[i].name))
            continue;
        if (values[i].status != ERROR_SUCCESS) {
            if (values[i].status == ERROR_MORE_DATA) {
                *type = values[i].type;
                *bytes = values[i].bytes;
            }
            return values[i].status;
        }
        *type = values[i].type;
        *bytes = values[i].bytes;
        unsigned char *dst = (unsigned char *)data;
        unsigned n = values[i].bytes < 4 ? values[i].bytes : 4;
        for (unsigned j = 0; j < 4; ++j) dst[j] = short_pad;
        for (unsigned j = 0; j < n; ++j) dst[j] = (unsigned char)(values[i].value >> (8 * j));
        return ERROR_SUCCESS;
    }
    return ERROR_FILE_NOT_FOUND;
}

static int loaded, unavailable;
void klog(log_level_t level, const char *tag, const char *fmt, ...)
{
    (void)level;
    if (!__builtin_strcmp(fmt, "registry unavailable, using dark preset"))
        ++unavailable;
    if (!__builtin_strcmp(tag, "theme") && !__builtin_strcmp(fmt, "loaded mode=%s accent=#%s")) {
        __builtin_va_list args;
        __builtin_va_start(args, fmt);
        const char *mode = __builtin_va_arg(args, const char *);
        const char *rgb = __builtin_va_arg(args, const char *);
        loaded = !__builtin_strcmp(mode, "dark") && !__builtin_strcmp(rgb, "60CDFF");
        __builtin_va_end(args);
    }
}

/* Floating point belongs only to the independent host oracle. */
extern double pow(double, double);

static double reference[256];

static double linear(unsigned byte)
{
    double v = byte / 255.0;
    return v <= 0.04045 ? v / 12.92 : pow((v + 0.055) / 1.055, 2.4);
}

/* Compare every sRGB decision with the host oracle. Compute the transfer
 * curve once per component so this check needs no per-pixel power calls. */
static void check_crossover(void)
{
    static const uint32_t q[] = { THEME_LINEAR_SRGB };
    _Static_assert(sizeof(q) / sizeof(q[0]) == 256, "one entry per channel value");
    for (unsigned r = 0; r < 256; ++r) {
        for (unsigned g = 0; g < 256; ++g) {
            double rg = 0.2126 * reference[r] + 0.7152 * reference[g];
            uint64_t fixed = 2126ull * q[r] + 7152ull * q[g];
            for (unsigned b = 0; b < 256; ++b) {
                double y = rg + 0.0722 * reference[b];
                int black = (y + 0.05) / 0.05 >= 1.05 / (y + 0.05);
                CHECK(black == (fixed + 722ull * q[b] >= THEME_CONTRAST_CROSSOVER));
            }
        }
    }
}

static void check_pair(theme_surface_t surface, uint32_t background)
{
    theme_pair_t pair = theme_pair(surface);
    CHECK(pair.fill == background && (pair.fill >> 24) == 255);
    double y = 0.2126 * reference[(pair.fill >> 16) & 255u] + 0.7152 * reference[(pair.fill >> 8) & 255u]
               + 0.0722 * reference[pair.fill & 255u];
    double black = (y + 0.05) / 0.05, white = 1.05 / (y + 0.05);
    CHECK(pair.foreground == (black >= white ? 0xff000000u : 0xffffffffu));
    CHECK((pair.foreground == 0xff000000u ? black : white) >= 4.5);
}

static void check_pairs(void)
{
    const theme_t *t = theme_get();
    const theme_colors_t *base = t->mode ? &THEME_LIGHT.colors : &THEME_DARK.colors;
    check_pair(THEME_ACCENT, t->colors.accent);
    check_pair(THEME_ACCENT_HOVER, t->colors.accent_hover);
    check_pair(THEME_ACCENT_PRESSED, t->colors.accent_pressed);
    check_pair(THEME_COUNT_BADGE, base->badge_fill);
    check_pair(THEME_ALERT_BADGE, base->status_critical);
    CHECK(theme_pair(THEME_ACCENT).foreground == t->colors.text_on_accent);
    if (t->colors.accent == base->accent)
        CHECK(t->colors.text_on_accent == (t->mode ? THEME_LIGHT_TEXT_ON_ACCENT : THEME_DARK_TEXT_ON_ACCENT));
}

static void initialize(void)
{
    unavailable = loaded = 0;
    theme_init();
    CHECK(!handles);
    check_pairs();
}

/* Q146 depends on the active mode, not membership in the set of preset colors.
 * Cross both modes with both accents and every input byte in each channel. */
static void check_accents(void)
{
    const theme_t *presets[] = { &THEME_DARK, &THEME_LIGHT };
    available = 1u << LEGACY;
    for (unsigned mode = 0; mode < 2; ++mode) {
        values[5].value = mode;
        const theme_colors_t *base = &presets[mode]->colors;
        static const uint32_t limits[] = {
            0, 0xffffff, 0x757575, 0x767676, 0x777777, 0x808080, 0x00890a, 0xcf0dcc,
            0xff0000, 0x00ff00, 0x0000ff, 0xffff00, 0xff00ff, 0x00ffff
        };
        for (unsigned i = 0; i < sizeof(limits) / sizeof(limits[0]); ++i) {
            values[6].value = limits[i];
            initialize();
            CHECK(theme_get()->colors.accent == (limits[i] | 0xff000000u));
        }
        for (unsigned i = 0; i < 258; ++i) {
            uint32_t rgb = i < 256 ? (i << 16) | ((255 - i) << 8) | (i ^ 85)
                                   : presets[i - 256]->colors.accent;
            values[6].value = rgb;
            initialize();
            const theme_t *t = theme_get();
            CHECK(t->mode == mode && t->colors.accent == (rgb | 0xff000000u));
            if (t->colors.accent == base->accent) {
                CHECK(t->colors.accent_hover == base->accent_hover);
                CHECK(t->colors.accent_pressed == base->accent_pressed);
                continue;
            }
            for (unsigned step = 1; step <= 2; ++step) {
                uint32_t actual = step == 1 ? t->colors.accent_hover : t->colors.accent_pressed;
                CHECK((actual >> 24) == 255);
                for (unsigned shift = 0; shift < 24; shift += 8) {
                    unsigned byte = (rgb >> shift) & 255;
                    unsigned expected = (byte * (10 - step) + mode * 255 * step) / 10;
                    CHECK(((actual >> shift) & 255) == expected);
                }
            }
        }
    }
}

static void reset_valid_values(void)
{
    for (unsigned i = 0; i < 7; ++i) {
        values[i].type = REG_DWORD;
        values[i].bytes = sizeof(uint32_t);
        values[i].status = ERROR_SUCCESS;
    }
    values[0].value = 1;
    values[1].value = 0;
    values[2].value = 0;
    values[3].value = 0xfffacd60;
    values[4].value = 0x991464fa;
    values[5].value = 0;
    values[6].value = 0xffab1234;
}

/* Seed a light custom theme so stale state cannot pass as fallback. */
static void seed_light_custom(void)
{
    const theme_t *t = theme_get();
    reset_valid_values();
    available = 7;
    exhausted = 0;
    short_pad = 0xa5u;
    initialize();
    CHECK(t->mode && !t->transparency && t->colors.accent == 0xff60cdfa);
}

static void check_malformed_switch(unsigned slot, uint32_t bad_value, uint32_t type,
                                   uint32_t bytes, long status, unsigned char pad)
{
    const theme_t *t = theme_get();
    unsigned fallback = !(bad_value & 1u);

    if (slot == 0) {
        seed_light_custom();
        values[0].value = bad_value;
        values[0].type = type;
        values[0].bytes = bytes;
        values[0].status = status;
        values[1].value = fallback;
        available = 1u << PERSONALIZE;
        short_pad = pad;
        initialize();
        CHECK(!unavailable && t->mode == fallback && !t->transparency);

        seed_light_custom();
        values[0].value = bad_value;
        values[0].type = type;
        values[0].bytes = bytes;
        values[0].status = status;
        values[1].status = ERROR_FILE_NOT_FOUND;
        values[5].value = fallback;
        available = (1u << PERSONALIZE) | (1u << LEGACY);
        short_pad = pad;
        initialize();
        CHECK(!unavailable && t->mode == fallback && !t->transparency);

        seed_light_custom();
        values[0].value = bad_value;
        values[0].type = type;
        values[0].bytes = bytes;
        values[0].status = status;
        values[1].status = ERROR_FILE_NOT_FOUND;
        available = 1u << PERSONALIZE;
        short_pad = pad;
        initialize();
        CHECK(!unavailable && t->mode == 0 && !t->transparency);
    } else if (slot == 1) {
        seed_light_custom();
        values[0].status = ERROR_FILE_NOT_FOUND;
        values[1].value = bad_value;
        values[1].type = type;
        values[1].bytes = bytes;
        values[1].status = status;
        values[5].value = fallback;
        available = (1u << PERSONALIZE) | (1u << LEGACY);
        short_pad = pad;
        initialize();
        CHECK(!unavailable && t->mode == fallback && !t->transparency);

        seed_light_custom();
        values[0].status = ERROR_FILE_NOT_FOUND;
        values[1].value = bad_value;
        values[1].type = type;
        values[1].bytes = bytes;
        values[1].status = status;
        available = 1u << PERSONALIZE;
        short_pad = pad;
        initialize();
        CHECK(!unavailable && t->mode == 0 && !t->transparency);
    } else if (slot == 2) {
        seed_light_custom();
        values[2].value = bad_value;
        values[2].type = type;
        values[2].bytes = bytes;
        values[2].status = status;
        available = 1u << PERSONALIZE;
        short_pad = pad;
        initialize();
        CHECK(!unavailable && t->transparency == 1);
    } else {
        CHECK(slot == 5);
        seed_light_custom();
        values[5].value = bad_value;
        values[5].type = type;
        values[5].bytes = bytes;
        values[5].status = status;
        available = 1u << LEGACY;
        short_pad = pad;
        initialize();
        CHECK(!unavailable && t->mode == 0 && t->transparency == 1);
    }
}

static void check_expected_accent(uint32_t expected_argb, unsigned mode)
{
    const theme_t *t = theme_get();
    const theme_colors_t *base = mode ? &THEME_LIGHT.colors : &THEME_DARK.colors;
    CHECK(t->mode == mode && t->colors.accent == expected_argb);
    if (expected_argb == base->accent) {
        CHECK(t->colors.accent_hover == base->accent_hover);
        CHECK(t->colors.accent_pressed == base->accent_pressed);
        return;
    }
    for (unsigned step = 1; step <= 2; ++step) {
        uint32_t actual = step == 1 ? t->colors.accent_hover : t->colors.accent_pressed;
        CHECK((actual >> 24) == 255);
        for (unsigned shift = 0; shift < 24; shift += 8) {
            unsigned byte = (expected_argb >> shift) & 255;
            unsigned expected = (byte * (10 - step) + mode * 255 * step) / 10;
            CHECK(((actual >> shift) & 255) == expected);
        }
    }
}

static void check_malformed_accent(unsigned slot, uint32_t type, uint32_t bytes,
                                   long status, unsigned char pad)
{
    const theme_t *t = theme_get();

    if (slot == 3) {
        for (unsigned mode = 0; mode < 2; ++mode) {
            seed_light_custom();
            values[0].value = mode;
            values[3].value = 0xff33aa55;
            values[3].type = type;
            values[3].bytes = bytes;
            values[3].status = status;
            available = (1u << PERSONALIZE) | (1u << DWM);
            short_pad = pad;
            initialize();
            CHECK(!unavailable);
            check_expected_accent(0xff1464fa, mode);
            if (mode)
                CHECK(t->colors.accent_hover == 0xff2b73fa && t->colors.accent_pressed == 0xff4383fb);
        }

        seed_light_custom();
        values[3].value = 0xff33aa55;
        values[3].type = type;
        values[3].bytes = bytes;
        values[3].status = status;
        values[4].status = ERROR_FILE_NOT_FOUND;
        available = (1u << DWM) | (1u << LEGACY);
        short_pad = pad;
        initialize();
        CHECK(!unavailable);
        check_expected_accent(0xffab1234, 0);

        for (unsigned mode = 0; mode < 2; ++mode) {
            seed_light_custom();
            values[0].value = mode;
            values[3].value = 0xff33aa55;
            values[3].type = type;
            values[3].bytes = bytes;
            values[3].status = status;
            values[4].status = ERROR_FILE_NOT_FOUND;
            available = (1u << PERSONALIZE) | (1u << DWM);
            short_pad = pad;
            initialize();
            CHECK(!unavailable);
            check_expected_accent(mode ? THEME_LIGHT_ACCENT : THEME_DARK_ACCENT, mode);
        }
    } else if (slot == 4) {
        seed_light_custom();
        values[3].status = ERROR_FILE_NOT_FOUND;
        values[4].type = type;
        values[4].bytes = bytes;
        values[4].status = status;
        available = (1u << DWM) | (1u << LEGACY);
        short_pad = pad;
        initialize();
        CHECK(!unavailable);
        check_expected_accent(0xffab1234, 0);

        for (unsigned mode = 0; mode < 2; ++mode) {
            seed_light_custom();
            values[0].value = mode;
            values[3].status = ERROR_FILE_NOT_FOUND;
            values[4].type = type;
            values[4].bytes = bytes;
            values[4].status = status;
            available = (1u << PERSONALIZE) | (1u << DWM);
            short_pad = pad;
            initialize();
            CHECK(!unavailable);
            check_expected_accent(mode ? THEME_LIGHT_ACCENT : THEME_DARK_ACCENT, mode);
        }
    } else {
        CHECK(slot == 6);
        for (unsigned mode = 0; mode < 2; ++mode) {
            seed_light_custom();
            values[0].value = mode;
            values[6].type = type;
            values[6].bytes = bytes;
            values[6].status = status;
            available = (1u << PERSONALIZE) | (1u << LEGACY);
            short_pad = pad;
            initialize();
            CHECK(!unavailable);
            check_expected_accent(mode ? THEME_LIGHT_ACCENT : THEME_DARK_ACCENT, mode);
        }
    }
}

/* Systematically verify DWORD length, type and switch high-bit rejection at
 * every preference priority, plus alpha normalization on colour DWORDs. */
static void check_validation(void)
{
    static const struct {
        uint32_t type, bytes;
        long status;
    } bad_dwords[] = {
        /* Realistic short DWORD reads (RegGetValue returns ERROR_SUCCESS). */
        {REG_DWORD, 0, ERROR_SUCCESS},
        {REG_DWORD, 1, ERROR_SUCCESS},
        {REG_DWORD, 2, ERROR_SUCCESS},
        {REG_DWORD, 3, ERROR_SUCCESS},
        /* Realistic oversized REG_DWORD reads (RegGetValue returns ERROR_MORE_DATA). */
        {REG_DWORD, 5, ERROR_MORE_DATA},
        {REG_DWORD, 8, ERROR_MORE_DATA},
        /* Realistic wrong-type rejection under RRF_RT_REG_DWORD (checked before size). */
        {REG_SZ, 4, ERROR_FILE_NOT_FOUND},
        {REG_BINARY, 4, ERROR_FILE_NOT_FOUND},
        {REG_QWORD, 8, ERROR_FILE_NOT_FOUND},
        /* Synthetic ERROR_SUCCESS with malformed metadata (defensive checks). */
        {REG_DWORD, 5, ERROR_SUCCESS},
        {REG_DWORD, 8, ERROR_SUCCESS},
        {REG_QWORD, 8, ERROR_SUCCESS},
        {REG_SZ, 4, ERROR_SUCCESS},
        {REG_BINARY, 4, ERROR_SUCCESS},
    };
    static const unsigned switch_slots[] = {0, 1, 2, 5};
    static const unsigned accent_slots[] = {3, 4, 6};
    static const unsigned char pads[] = {0x00u, 0xa5u};

    for (unsigned k = 0; k < sizeof(bad_dwords) / sizeof(bad_dwords[0]); ++k) {
        unsigned pad_count = (bad_dwords[k].status == ERROR_SUCCESS && bad_dwords[k].bytes < 4) ? 2u : 1u;
        for (unsigned p = 0; p < pad_count; ++p) {
            for (unsigned s = 0; s < sizeof(switch_slots) / sizeof(switch_slots[0]); ++s) {
                for (unsigned low = 0; low < 2; ++low) {
                    check_malformed_switch(switch_slots[s], low, bad_dwords[k].type,
                                           bad_dwords[k].bytes, bad_dwords[k].status, pads[p]);
                }
            }
            for (unsigned a = 0; a < sizeof(accent_slots) / sizeof(accent_slots[0]); ++a) {
                check_malformed_accent(accent_slots[a], bad_dwords[k].type,
                                       bad_dwords[k].bytes, bad_dwords[k].status, pads[p]);
            }
        }
    }

    /* Every high bit (1..31) and multi-bit mask paired with both legal low bits
     * must be rejected on all four on/off switch priorities. */
    for (unsigned s = 0; s < sizeof(switch_slots) / sizeof(switch_slots[0]); ++s) {
        for (unsigned bit = 1; bit < 32; ++bit) {
            for (unsigned low = 0; low < 2; ++low) {
                check_malformed_switch(switch_slots[s], (1u << bit) | low,
                                       REG_DWORD, 4, ERROR_SUCCESS, 0xa5u);
            }
        }
        static const uint32_t masks[] = {0xffffff00u, 0xffff0000u, 0xfffffffeu};
        for (unsigned m = 0; m < sizeof(masks) / sizeof(masks[0]); ++m) {
            for (unsigned low = 0; low < 2; ++low) {
                check_malformed_switch(switch_slots[s], masks[m] | low,
                                       REG_DWORD, 4, ERROR_SUCCESS, 0xa5u);
            }
        }
    }

    /* Colour values carry alpha in the high byte; every alpha byte (0..255) is
     * accepted and normalized to opaque 0xff across all three colour priorities. */
    const theme_t *t = theme_get();
    for (unsigned alpha = 0; alpha < 256; ++alpha) {
        uint32_t a = alpha << 24;
        seed_light_custom();
        values[3].value = a | 0x0033aa55u;
        available = 1u << DWM;
        initialize();
        CHECK(!unavailable && t->colors.accent == 0xff55aa33u);

        seed_light_custom();
        values[3].status = ERROR_FILE_NOT_FOUND;
        values[4].value = a | 0x001464fau;
        available = 1u << DWM;
        initialize();
        CHECK(!unavailable && t->colors.accent == 0xff1464fau);

        seed_light_custom();
        values[6].value = a | 0x00ab1234u;
        available = 1u << LEGACY;
        initialize();
        CHECK(!unavailable && t->colors.accent == 0xffab1234u);
    }

    /* Q146 via DWM ABGR: explicit preset accent keeps authored hover/pressed. */
    seed_light_custom();
    values[0].value = 0;
    values[3].value = 0xffffcd60u;
    available = (1u << PERSONALIZE) | (1u << DWM);
    initialize();
    CHECK(!unavailable && !t->mode && t->colors.accent == THEME_DARK_ACCENT);
    CHECK(t->colors.accent_hover == THEME_DARK_ACCENT_HOVER);
    CHECK(t->colors.accent_pressed == THEME_DARK_ACCENT_PRESSED);
}

static void check_sources(unsigned switches, unsigned invalid)
{
    const theme_t *t = theme_get();
    unsigned app = switches & 1, system = (switches >> 1) & 1;
    unsigned transparency = (switches >> 2) & 1, old_mode = (switches >> 3) & 1;
    /* Independently vary key availability, validity of all seven values and
     * each open failure. A present key can be missing every usable value. */
    for (unsigned sources = 0; sources < 8; ++sources) {
        for (unsigned valid = 0; valid < 128; ++valid) {
            unsigned personal = (sources & 1) ? valid & 7 : 0;
            unsigned dwm = (sources & 2) ? valid & 24 : 0;
            unsigned legacy = (sources & 4) ? valid & 96 : 0;
            unsigned light = (personal & 1) ? app : (personal & 2) ? system :
                             (legacy & 32) ? old_mode : 0;
            uint32_t expected = (dwm & 8) ? 0xff60cdfa : dwm ? 0xff1464fa :
                                (legacy & 64) ? 0xffab1234 :
                                light ? THEME_LIGHT_ACCENT : THEME_DARK_ACCENT;
            for (unsigned failure = 0; failure < 4; ++failure) {
                seed_light_custom();
                values[0].value = app;
                values[1].value = system;
                values[2].value = transparency;
                values[5].value = old_mode;
                for (unsigned i = 0; i < 7; ++i) {
                    if (valid & (1u << i)) continue;
                    if (invalid == 0) {
                        values[i].type = REG_SZ;
                        values[i].status = ERROR_FILE_NOT_FOUND;
                    } else if (invalid == 1) {
                        values[i].bytes = 3;
                        short_pad = 0x00u;
                    } else if (invalid == 2) {
                        values[i].bytes = 8;
                        values[i].status = ERROR_MORE_DATA;
                    } else if (i >= 3 && i != 5) {
                        values[i].type = REG_SZ;
                    } else {
                        values[i].value |= (invalid == 3) ? 0x00000100u : 0x80000000u;
                    }
                }
                available = sources;
                exhausted = failure ? 1u << (failure - 1) : 0;
                initialize();
                CHECK(t == theme_get());
                if (failure && (failure != 3 || !(personal & 3) || !dwm)) {
                    CHECK(loaded && unavailable == 1 && !t->mode && t->transparency == 1);
                    CHECK(t->colors.accent == THEME_DARK_ACCENT);
                    CHECK(t->colors.accent_hover == THEME_DARK_ACCENT_HOVER);
                    CHECK(t->colors.accent_pressed == THEME_DARK_ACCENT_PRESSED);
                } else {
                    CHECK(!unavailable && t->mode == light && t->transparency == ((personal & 4) ? transparency : 1));
                    CHECK(t->colors.accent == expected);
                }
            }
        }
    }
}

int main(void)
{
    for (unsigned i = 0; i < 256; ++i) reference[i] = linear(i);
    initialize();
    CHECK(loaded && !unavailable);
    const theme_t *t = theme_get();
    CHECK(!t->mode && t->transparency && t->colors.accent == THEME_DARK_ACCENT);
    CHECK(t->colors.accent_hover == THEME_DARK_ACCENT_HOVER);
    CHECK(t->colors.accent_pressed == THEME_DARK_ACCENT_PRESSED);
    available = 7;
    initialize();
    CHECK(t == theme_get() && t->mode == 1 && !t->transparency);
    CHECK(t->colors.accent == THEME_LIGHT_ACCENT);
    CHECK(t->colors.accent_hover == THEME_LIGHT_ACCENT_HOVER);
    CHECK(t->colors.accent_pressed == THEME_LIGHT_ACCENT_PRESSED);
    available = 0;
    missing = ERROR_INVALID_HANDLE;
    initialize();
    CHECK(loaded && unavailable == 1 && !t->mode && t->transparency == 1);
    CHECK(t->colors.accent == THEME_DARK_ACCENT);
    CHECK(t->colors.accent_hover == THEME_DARK_ACCENT_HOVER);
    CHECK(t->colors.accent_pressed == THEME_DARK_ACCENT_PRESSED);
    missing = ERROR_FILE_NOT_FOUND;

    check_validation();

    /* Cross wrong types, 3-byte DWORDs, ERROR_MORE_DATA and high-bit switches
     * against every key availability, validity and handle-exhaustion state. */
    for (unsigned switches = 0; switches < 16; ++switches) {
        for (unsigned invalid = 0; invalid < 5; ++invalid)
            check_sources(switches, invalid);
    }

    reset_valid_values();
    exhausted = 0;
    available = 0;
    initialize();
    CHECK(t->colors.accent == THEME_DARK_ACCENT && !handles);
    check_accents();
    check_crossover();
    return 0;
}
