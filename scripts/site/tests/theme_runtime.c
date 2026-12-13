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
} values[] = {
    {PERSONALIZE, "AppsUseLightTheme", 1, REG_DWORD, 4},
    {PERSONALIZE, "SystemUsesLightTheme", 0, REG_DWORD, 4},
    {PERSONALIZE, "EnableTransparency", 0, REG_DWORD, 4},
    {DWM, "AccentColor", 0xffb85f00, REG_DWORD, 4},
    {DWM, "ColorizationColor", 0x991464fa, REG_DWORD, 4},
    {LEGACY, "Mode", 0, REG_DWORD, 4},
    {LEGACY, "AccentColor", 0xff1464fa, REG_DWORD, 4},
};
static unsigned available, handles, exhausted;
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
        if (values[i].type != REG_DWORD) return ERROR_FILE_NOT_FOUND;
        *type = values[i].type;
        *bytes = values[i].bytes;
        *(uint32_t *)data = values[i].value;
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

static void check_sources(unsigned switches, unsigned invalid)
{
    const theme_t *t = theme_get();
    unsigned app = switches & 1, system = (switches >> 1) & 1;
    unsigned transparency = (switches >> 2) & 1, old_mode = (switches >> 3) & 1;
    /* Independently vary key availability, validity of all seven values and
     * each open failure. A present key can be missing every usable value. */
    values[3].bytes = 4;
    values[3].value = 0xfffacd60;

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
                /* Seed a light custom theme so stale state cannot pass as fallback. */
                for (unsigned i = 0; i < 7; ++i) values[i].bytes = sizeof(uint32_t);
                values[0].value = 1;
                values[2].value = 0;
                available = 7;
                exhausted = 0;
                for (unsigned i = 0; i < 7; ++i) values[i].type = REG_DWORD;
                initialize();
                CHECK(t->mode && !t->transparency && t->colors.accent == 0xff60cdfa);
                values[0].value = app;
                values[1].value = system;
                values[2].value = transparency;
                values[5].value = old_mode;
                for (unsigned i = 0; i < 7; ++i) {
                    if (valid & (1u << i)) continue;
                    if (invalid == 0) values[i].type = REG_SZ;
                    else if (invalid == 1 || (i >= 3 && i != 5)) values[i].bytes = 2;
                    else values[i].value = invalid;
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
    values[6].value = 0xffab1234;
    values[3].bytes = 2;
    initialize();
    CHECK(t->colors.accent == 0xff1464fa && t->colors.accent_hover == 0xff2b73fa);
    CHECK(t->colors.accent_pressed == 0xff4383fb);
    CHECK(t->mode == 1 && !t->transparency);
    available = 0;
    missing = ERROR_INVALID_HANDLE;
    initialize();
    CHECK(loaded && unavailable == 1 && !t->mode && t->transparency == 1);
    CHECK(t->colors.accent == THEME_DARK_ACCENT);
    CHECK(t->colors.accent_hover == THEME_DARK_ACCENT_HOVER);
    CHECK(t->colors.accent_pressed == THEME_DARK_ACCENT_PRESSED);
    missing = ERROR_FILE_NOT_FOUND;

    /* Reject wrong types, short DWORDs and out-of-range switches at every priority. */
    for (unsigned switches = 0; switches < 16; ++switches) {
        check_sources(switches, 0);
        check_sources(switches, 1);
        check_sources(switches, 2);
        check_sources(switches, ~0u);
    }
    values[1].value = 0;
    values[2].value = 0;
    exhausted = 0;
    for (unsigned i = 0; i < 7; ++i) values[i].type = REG_DWORD;
    available = 7;
    values[5].value = 0;
    values[0].type = REG_SZ;
    values[3].bytes = 4;
    values[3].value = 0xfffacd60;
    initialize();
    CHECK(!t->mode && t->colors.accent == 0xff60cdfa);
    values[3].value = 0xffffcd60;
    initialize();
    CHECK(t->colors.accent_hover == THEME_DARK_ACCENT_HOVER);
    values[1].value = 1;
    values[2].value = 2;
    available = 5;
    initialize();
    CHECK(t->mode == 1 && t->transparency == 1 && t->colors.accent == 0xffab1234);
    values[0].type = REG_DWORD;
    values[0].value = 2;
    initialize();
    CHECK(t->mode == 1);
    available = 4;
    values[5].value = 1;
    initialize();
    CHECK(t->mode == 1);
    values[5].value = 0;
    values[6].value = 0xff1464fa;
    initialize();
    CHECK(!t->mode && t->transparency && t->colors.accent == 0xff1464fa);
    CHECK(t->colors.accent_hover == 0xff125ae1 && t->colors.accent_pressed == 0xff1050c8);
    available = 0;
    initialize();
    CHECK(t->colors.accent == THEME_DARK_ACCENT && !handles);
    check_accents();
    check_crossover();
    return 0;
}
