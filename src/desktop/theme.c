/* Desktop startup owns theme selection. No Registry access on the drawing path. */
#include "desktop/theme.h"
#include "kernel/klog.h"
#include "registry.h"

const theme_t THEME_DARK = { THEME_DARK_MEMBERS, .mode = 0, .transparency = 1 };
const theme_t THEME_LIGHT = { THEME_LIGHT_MEMBERS, .mode = 1, .transparency = 1 };

static theme_t g_theme;
const theme_t *const theme_current = &g_theme;

static int read_dword(HKEY key, const char *name, uint32_t *out)
{
    uint32_t bytes = sizeof(*out), type, value;
    if (RegGetValue(key, NULL, name, RRF_RT_REG_DWORD, &type, &value, &bytes) != ERROR_SUCCESS ||
        type != REG_DWORD || bytes != sizeof(value))
        return 0;
    *out = value;
    return 1;
}

static int read_switch(HKEY key, const char *name, uint32_t *out)
{
    uint32_t value;
    if (!read_dword(key, name, &value) || value > 1)
        return 0;
    *out = value;
    return 1;
}

/* For opaque sRGB, black wins when (Y + 0.05)^2 >= 0.05 * 1.05.
 * Keep all precision through the comparison. Only custom loads pay this cost. */
static uint32_t accent_foreground(uint32_t fill)
{
    static const uint32_t linear[256] = { THEME_LINEAR_SRGB };
    uint64_t weighted = 2126ull * linear[(fill >> 16) & 255u]
                      + 7152ull * linear[(fill >> 8) & 255u]
                      +  722ull * linear[fill & 255u];
    return weighted >= THEME_CONTRAST_CROSSOVER ? (255u << 24) : ~0u;
}

static void theme_compute_accent_variants(void)
{
    theme_colors_t *c = &g_theme.colors;
    uint32_t hover = 255u << 24, pressed = hover;
    for (unsigned shift = 0; shift < 24; shift += 8) {
        uint32_t channel = (c->accent >> shift) & 255u;
        hover |= (g_theme.mode ? channel + (255 - channel) / 10 : channel * 9 / 10) << shift;
        pressed |= (g_theme.mode ? channel + (255 - channel) / 5 : channel * 8 / 10) << shift;
    }
    c->accent_hover = hover;
    c->accent_pressed = pressed;
    c->text_on_accent = accent_foreground(c->accent);
    g_theme.on_hover = accent_foreground(hover);
    g_theme.on_pressed = accent_foreground(pressed);
}

static void theme_load(void)
{
    HKEY key;
    uint32_t light = 0, transparent = 1, accent = 0;
    int have_mode = 0, have_accent = 0;
    long rc = RegOpenKeyEx(HKEY_CURRENT_USER,
                           "Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                           0, KEY_READ, &key);
    if (rc == ERROR_SUCCESS) {
        have_mode = read_switch(key, "AppsUseLightTheme", &light) ||
                    read_switch(key, "SystemUsesLightTheme", &light);
        read_switch(key, "EnableTransparency", &transparent);
        RegCloseKey(key);
    } else if (rc != ERROR_FILE_NOT_FOUND) {
        goto unavailable;
    }
    rc = RegOpenKeyEx(HKEY_CURRENT_USER, "Software\\Microsoft\\Windows\\DWM",
                      0, KEY_READ, &key);
    if (rc == ERROR_SUCCESS) {
        if (read_dword(key, "AccentColor", &accent)) {
            /* DWM AccentColor stores ABGR. ColorizationColor already stores ARGB. */
            accent = ((accent & 255u) << 16) | (accent & (255u << 8)) | ((accent >> 16) & 255u);
            have_accent = 1;
        } else {
            have_accent = read_dword(key, "ColorizationColor", &accent);
        }
        RegCloseKey(key);
    } else if (rc != ERROR_FILE_NOT_FOUND) {
        goto unavailable;
    }
    if (!have_mode || !have_accent) {
        rc = RegOpenKeyEx(HKEY_CURRENT_USER, "Software\\Impossible\\Theme", 0, KEY_READ, &key);
        if (rc == ERROR_SUCCESS) {
            if (!have_mode) read_switch(key, "Mode", &light);
            if (!have_accent) have_accent = read_dword(key, "AccentColor", &accent);
            RegCloseKey(key);
        } else if (rc != ERROR_FILE_NOT_FOUND) {
            goto unavailable;
        }
    }

    g_theme = light ? THEME_LIGHT : THEME_DARK;
    g_theme.transparency = (uint8_t)transparent;
    accent |= 255u << 24;
    /* Q146: preserve authored variants even when the preset accent was saved explicitly. */
    if (have_accent && accent != g_theme.colors.accent) {
        g_theme.colors.accent = accent;
        theme_compute_accent_variants();
    }
    return;

unavailable:
    /* A failed open invalidates the entire snapshot, including prior successful reads. */
    g_theme = THEME_DARK;
    klog(LOG_DEBUG, "theme", "registry unavailable, using dark preset");
}

void theme_init(void)
{
    theme_load();
    const theme_t *theme = theme_get();
    char rgb[7] = {0};
    for (unsigned i = 0; i < 6; ++i)
        rgb[i] = "0123456789ABCDEF"[(theme->colors.accent >> (20 - 4 * i)) & 15u];
    klog(LOG_DEBUG, "theme", "loaded mode=%s accent=#%s", theme->mode ? "light" : "dark", rgb);
}
