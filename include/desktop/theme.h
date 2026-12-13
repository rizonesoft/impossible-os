/* Runtime theme values. Geometry, typography and motion stay in theme_tokens.h. */
#pragma once

#include "kernel/types.h"
#include "desktop/theme_tokens.h"

/* ARGB32 (0xAARRGGBB), named as in docs/design/tokens.json. */
typedef struct theme_colors_t {
    uint32_t accent;
    uint32_t accent_hover;
    uint32_t accent_pressed;
    uint32_t badge_fill;
    uint32_t caption_close_hover;
    uint32_t caption_close_pressed;
    uint32_t card_bg;
    uint32_t control_fill;
    uint32_t control_fill_disabled;
    uint32_t control_fill_hover;
    uint32_t control_fill_input_active;
    uint32_t control_fill_pressed;
    uint32_t control_strong_stroke;
    uint32_t control_underline;
    uint32_t desktop_label;
    uint32_t desktop_label_shadow;
    uint32_t focus_inner;
    uint32_t focus_outer;
    uint32_t layer_bg;
    uint32_t note_blue;
    uint32_t note_charcoal;
    uint32_t note_gray;
    uint32_t note_green;
    uint32_t note_pink;
    uint32_t note_purple;
    uint32_t note_yellow;
    uint32_t selection_fill;
    uint32_t selection_stroke;
    uint32_t smoke;
    uint32_t status_caution;
    uint32_t status_caution_bg;
    uint32_t status_critical;
    uint32_t status_critical_bg;
    uint32_t status_info;
    uint32_t status_success;
    uint32_t status_success_bg;
    uint32_t stroke_card;
    uint32_t stroke_control;
    uint32_t stroke_divider;
    uint32_t stroke_surface;
    uint32_t subtle_fill_hover;
    uint32_t subtle_fill_pressed;
    uint32_t taskbar_attention_fill;
    uint32_t taskbar_attention_indicator;
    uint32_t taskbar_indicator;
    uint32_t taskbar_indicator_idle;
    uint32_t terminal_bg;
    uint32_t terminal_black;
    uint32_t terminal_blue;
    uint32_t terminal_bright_black;
    uint32_t terminal_bright_blue;
    uint32_t terminal_bright_cyan;
    uint32_t terminal_bright_green;
    uint32_t terminal_bright_purple;
    uint32_t terminal_bright_red;
    uint32_t terminal_bright_white;
    uint32_t terminal_bright_yellow;
    uint32_t terminal_cursor;
    uint32_t terminal_cyan;
    uint32_t terminal_fg;
    uint32_t terminal_green;
    uint32_t terminal_purple;
    uint32_t terminal_red;
    uint32_t terminal_selection;
    uint32_t terminal_white;
    uint32_t terminal_yellow;
    uint32_t text_disabled;
    uint32_t text_on_accent;
    uint32_t text_primary;
    uint32_t text_secondary;
    uint32_t text_tertiary;
    uint32_t toggle_knob_off;
    uint32_t window_bg;
    uint32_t window_bg_inactive;
} theme_colors_t;

_Static_assert(sizeof(theme_colors_t) == THEME_COLOR_TOKEN_COUNT * sizeof(uint32_t),
               "theme_colors_t must mirror the design palette");

typedef struct {
    uint32_t tint;
    uint8_t tint_opacity, luminosity_opacity, blur, noise, saturate, edge;
} theme_material_t;

typedef struct theme_t {
    theme_colors_t colors;
    struct {
        theme_material_t taskbar, start, flyout, menu, frame;
    } mat;
    /* Runtime foregrounds are derived separately from the authored palette. */
    uint32_t on_hover, on_pressed, on_count_badge, on_alert_badge;
    uint8_t mode;          /* 0 dark, 1 light */
    uint8_t transparency;  /* EnableTransparency */
} theme_t;

extern const theme_t THEME_DARK;
extern const theme_t THEME_LIGHT;

/* One desktop writer. Readers borrow the same object for the life of the shell. */
extern const theme_t *const theme_current;
static inline const theme_t *theme_get(void)
{
    return theme_current;
}

typedef enum {
    THEME_ACCENT, THEME_ACCENT_HOVER, THEME_ACCENT_PRESSED,
    THEME_COUNT_BADGE, THEME_ALERT_BADGE
} theme_surface_t;

typedef struct {
    uint32_t fill, foreground;
} theme_pair_t;

/* Keep the foreground with its actual fill, even across a contrast crossover. */
static inline theme_pair_t theme_pair(theme_surface_t surface)
{
    const theme_t *t = theme_get();
    switch (surface) {
    case THEME_ACCENT_HOVER:
        return (theme_pair_t){t->colors.accent_hover, t->on_hover};
    case THEME_ACCENT_PRESSED:
        return (theme_pair_t){t->colors.accent_pressed, t->on_pressed};
    case THEME_COUNT_BADGE:
        return (theme_pair_t){t->colors.badge_fill, t->on_count_badge};
    case THEME_ALERT_BADGE:
        return (theme_pair_t){t->colors.status_critical, t->on_alert_badge};
    case THEME_ACCENT:
    default:
        return (theme_pair_t){t->colors.accent, t->colors.text_on_accent};
    }
}

void theme_init(void);
