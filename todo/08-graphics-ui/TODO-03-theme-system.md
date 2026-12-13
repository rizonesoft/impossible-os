---
schema_version: 1
id: theme-system
domain: 08-graphics-ui
status: active
title: "TODO-03 -- Theme System"
---

# TODO-03 -- Theme System

> **Goal:** Centralize all UI colors from hardcoded hex literals into a `theme_t` token struct that every drawing call references. Provide Dark and Light built-in presets, Registry persistence, live hot-reload via `WM_THEME_CHANGED` broadcast, computed accent hover/pressed variants, and theme-aware shadow rendering. This is the P0 prerequisite before any other UI work can produce correct visual output -- every subsequent graphics-ui and desktop-shell TODO assumes `theme_get()` is live.

> [!IMPORTANT]
> `gfx_drop_shadow(s, x, y, w, h, radius, corner_radius, offset_x, offset_y, color)` and `gfx_acrylic(s, x, y, w, h, tint, opacity, blur_radius)` exist in `include/gfx.h` and are ready to be wired to theme tokens. Hardcoded `0xRRGGBB` hex colors are confirmed in `src/desktop/desktop.c`, `wm.c`, `controls.c`, `terminal.c`, and `gallery.c`. The Registry API (`RegGetValue`, `RegSetValueEx`, `HKCU`) is available in `include/registry.h`. The desktop is single-threaded -- `theme_get()` needs no locking. Complete sections in order: struct → singleton → presets → registry → accent → migration → shadow → hot-reload; each section has a commit gate.

## Inputs

- `include/gfx.h` -- `gfx_drop_shadow(… color)`, `gfx_acrylic(… tint, opacity …)` -- callers to be updated in §8
- `include/registry.h` -- `RegGetValue()`, `RegSetValueEx()`, `HKCU` handle -- used in §4 (Registry load)
- `src/desktop/desktop.c`, `wm.c`, `controls.c`, `terminal.c`, `gallery.c` -- confirmed sources of hardcoded hex colors to be replaced in §6 (migration)
- `include/desktop/wm.h` -- WM message constants and window list -- extended in §8 to add `WM_THEME_CHANGED` and `wm_post_message_all()`
- Related (no stable XREF target): `08-graphics-ui/TODO-05-widget-library-core.md` (controls TODO) -- must use `theme_get()->field` from day one; this TODO is a hard prerequisite for all graphics-ui work
- Related (no stable XREF target): `08-graphics-ui/TODO-10-taskbar.md` and `TODO-11-startmenu-tray-notifications.md` (desktop shell) -- Start Menu, taskbar, compositor all depend on theme tokens being live
- -> XREF: `TODO-17-win11-parity-inventory.md §17` -- tokens are re-measured against the captured Windows 11 reference
- -> XREF: `TODO-18-ui-framework-engines.md §6` -- theme resource dictionaries resolve through `theme_get()` and the hot reload of §8

## Outcome

- `include/desktop/theme.h` exports `theme_t` with every design colour token and material per theme (`docs/design/tokens.json`); `theme_get()` returns singleton.
- `src/desktop/theme.c` provides Dark + Light presets, Registry load, `theme_reload()`, computed accent variants.
- Zero hardcoded `0xRRGGBB` literals remain in `desktop.c`, `wm.c`, `controls.c`, `terminal.c`, `gallery.c`.
- Shadows use the elevation tokens; every glass surface uses the theme's materials.
- Hot-reload: `theme_reload()` re-reads Registry and broadcasts `WM_THEME_CHANGED` → all windows redraw in the same compositor frame.

## Implementation Order

| ⭐  | Order | Deliverable                                                                                   | Depends On                                                              | Status |
| --- | :---: | --------------------------------------------------------------------------------------------- | ----------------------------------------------------------------------- | :----: |
| 💎  |   1   | §1 `theme_t` struct -- design colour tokens + materials in `include/desktop/theme.h`           | Nothing; standalone header                                              |  [x]   |
| 💎  |   2   | §2 `theme_get()` singleton -- static global + inline accessor; opaque to callers              | §1 struct definition                                                    |  [x]   |
| 💎  |   3   | §3 Built-in presets -- `THEME_DARK` + `THEME_LIGHT` `const theme_t` constants               | §1 struct                                                               |  [ ]   |
| 💎  |   4   | §4 Registry load -- `theme_load()` reads `HKCU\Software\Impossible\Theme\*`, selects preset  | §3 presets (load picks one then overrides individual fields)            |  [ ]   |
| 💎  |   5   | §5 Custom accent -- computed `accent_hover` + `accent_pressed` derived at load time           | §4 (accent DWORD is the load-time input)                                |  [ ]   |
| 💎  |   6   | §6 Migration pass -- replace all hardcoded hex colors in five desktop source files            | §2 `theme_get()` must be callable before any file is migrated           |  [ ]   |
| 💎  |   7   | §7 Shadow rendering -- wire `gfx_drop_shadow` + `gfx_acrylic` calls to `theme_get()` tokens  | §6 (migration establishes the pattern; shadow is the last holdout)      |  [ ]   |
| ⭐  |   8   | §8 Hot-reload -- `theme_reload()` + `WM_THEME_CHANGED` broadcast + per-window redraw         | §6 (redraw only correct after migration; §7 for shadow redraw to work)  |  [ ]   |
| 💎  |   9   | §9 Fluent token corpus + Win11 personalization contract -- generated tokens, Microsoft Registry keys, Selawik + Fluent icons | §1 struct; §4 load path (keys move); §8 reload broadcast |  [ ]   |
| 💎 | 10 | §10 Readable foregrounds on custom accents | §2 | [x] |
| 💎 | 11 | §11 Registry value width and switch validation tests | §2 | [x] |

---

## 1. `theme_t` Struct

**Design:** [`index.md#how-does-this-relate-to-the-theme-system`](../../docs/design/index.md#how-does-this-relate-to-the-theme-system)

Define `theme_t` so it carries every theme-dependent token of the design (`docs/design/tokens.json`): one colour field per key of `color.themes.<theme>` with the SAME name, plus the glass material parameters per surface. Theme-independent tokens (sizes, radii, spacing, type ramp, elevation, motion) stay compile-time `THEME_SIZE_*` / `THEME_RADIUS_*` / `THEME_SPACE_*` / `THEME_TYPE_*` / `THEME_ELEV_*` / `THEME_MOTION_*` constants from the generated `include/desktop/theme_tokens.h` and are NOT duplicated in the struct. Store in `include/desktop/theme.h`. Colours are `uint32_t` ARGB32 (`0xAARRGGBB`).

**Files:** `include/desktop/theme.h`, `scripts/site/gen_theme_header.py`, `include/desktop/theme_tokens.h` (generated), `scripts/site/tests/test_build.py`

> [!NOTE]
> Keep the struct a plain POD -- no function pointers. Field names mirror the token keys exactly so a grep for a token finds every use (e.g. `theme_get()->colors.window_bg`, `theme_get()->colors.caption_close_hover`, `theme_get()->mat.flyout.blur`). Update the struct and presets with any palette change. The host test checks each field name and type. Preset coverage needs separate verification in §3 because C zeroes omitted initializers. All other desktop files `#include "desktop/theme.h"`.

- [x] `typedef struct theme_colors_t { ... } theme_colors_t;` with one `uint32_t` per colour token, named as in `tokens.json`
  - All 74 names in both palettes, including terminal, status and shell colours. The generator rejects missing palettes and differing key sets.
- [x] `typedef struct { uint32_t tint; uint8_t tint_opacity, luminosity_opacity, blur, noise, saturate, edge; } theme_material_t;`
- [x] `theme_t` in `include/desktop/theme.h` (`#pragma once`): colours, per-surface materials, mode and transparency
  - `typedef struct theme_t { theme_colors_t colors; struct { theme_material_t taskbar, start, flyout, menu, frame; } mat; uint8_t mode; uint8_t transparency; } theme_t;`
  - `mode` 0=dark 1=light; `transparency` mirrors `EnableTransparency`
- [x] `_Static_assert` that `theme_colors_t` has exactly as many fields as there are colour tokens (count emitted by `gen_theme_header.py` as `THEME_COLOR_TOKEN_COUNT`, derived from the shared keys)
- [x] Commit: `"desktop/theme: theme_t struct -- colour tokens + materials per theme, named after docs/design/tokens.json"`

**Test checkpoint:** `python3 scripts/site/tests/test_build.py Pure` must reject a missing palette or renamed key and compile every colour and material member against its declared type with no system headers.

> **Test runner:** Host C11 compile check and generator tests in `scripts/site/tests/test_build.py` (26 Pure tests passed).
> **Notes:**
> - `include/desktop/theme.h` defines the ARGB palette, five glass materials, mode and transparency.
> - `scripts/site/gen_theme_header.py` emits `THEME_COLOR_TOKEN_COUNT` from `docs/design/tokens.json`. The generator checks all five surfaces, RGB tints, percentage opacities and byte ranges. The size assertion catches count drift and the host compile test checks names and types.
> - The accessor belongs to §2 and the preset values to §3. This header allocates no state and changes no rendering.
> **Verified:** 2026-12-12 | commit `420663d9b` | 5/5 items | build OK | 26 host tests OK
> **Quality reviewed:** 2026-12-12 | Codex 10x (plan, round 7x, performance, completion) | 1M+3L fixed, 0 open | scope: desktop-code-quality

## 2. `theme_get()` Singleton

**Design:** [`index.md#how-does-this-relate-to-the-theme-system`](../../docs/design/index.md#how-does-this-relate-to-the-theme-system)

Static global `theme_t g_theme` in `theme.c`. `theme_get()` returns `const theme_t*`. `theme_init()` called once from desktop startup before wallpaper loading and the first shell frame.

**Files:** `src/desktop/theme.c`, `include/desktop/theme.h`, `src/desktop/desktop.c`, `scripts/site/gen_theme_header.py`, `include/desktop/theme_tokens.h` (generated), `scripts/site/tests/test_build.py`, `scripts/site/tests/theme_runtime.c`, `scripts/test-smoke.sh`

> [!NOTE]
> Desktop is single-threaded -- no spinlock needed on `g_theme`. `theme_get()` is a one-liner; mark `static inline` in the header so call sites compile to a single register load. `theme_init()` is called once from `desktop_init()` (before any window is drawn); it calls `theme_load()` (§4) and falls back to `THEME_DARK` if Registry is unavailable.

- [x] `static theme_t g_theme;` in `src/desktop/theme.c`
- [x] In `src/desktop/theme.c`, `void theme_init(void)` calls `theme_load()` (§4); if load fails: `g_theme = THEME_DARK`
- [x] `static inline const theme_t* theme_get(void)` in `include/desktop/theme.h` -- returns `&g_theme` through the read-only pointer `theme_current`
- [x] In `src/desktop/desktop.c`, call `theme_init` from `desktop_init()` before wallpaper loading and the first compositor frame
- [x] Commit: `"desktop/theme: theme_get() singleton, theme_init() called from desktop_init()"`

- [x] Boot tests cannot demonstrate persisted preference selection
  - P3, plan pass at `35688c5f1`, `todo/08-graphics-ui/TODO-03-theme-system.md:90-95`
  - Recommendation: Test preference selection using populated in-memory registry fixtures and independently verify startup ordering and dark fallback on boot. Record persisted-profile boot verification against D02 T35 section 1 without enabling hive loading in this section.

**Implementation notes**

> The inline accessor loads a constant pointer to the file-private object. The desktop initializes it once. The host test links a separate translation unit and repeats initialization with in-memory HKCU fixtures to check fallback, precedence, channel order, Q146 and handle cleanup. Boot currently populates factory defaults. The saved-profile reboot item in [§4](#4-registry-load) depends on [D02 T35 §1](../02-kernel-core/TODO-35-unblocked-deferral-backfill.md#1-registry-tree-smp-synchronization-and-hive-durability).
>
> §2 ships the preset and preference code it needs from §3 through §5. Those sections retain their own verification and review. Microsoft personalization and DWM values take priority per field, with legacy Mode and AccentColor used only for missing or invalid preferences until §9 retires the old keys.

> The desktop smoke leg checks for exactly one startup theme message before wallpaper completion. TCG and WHPX each passed 617 desktop checks and 17 user tests with dark #60CDFF loaded first. The full suite passed 43284 kernel checks and 17 user tests before the diagnostic correction. The linked fixture distinguishes a missing preference from an unavailable Registry and checks handle identity on every close.

> **Verified:** 2026-12-13 | commit `1b3ddc306` | 6/6 items | build OK | 43389 kernel + 17 user tests OK | 640 desktop + 17 user on TCG and WHPX | 27 host tests OK | desktop smoke OK | smoke matrix 50/50
> **Quality reviewed:** 2026-12-13 | Codex 7x (plan, round 4x, performance, completion) | 4L fixed, 2L tracked in §10 and §11 | scope: desktop-code-quality

## 3. Built-in Presets

**Design:** [`index.md#how-does-this-relate-to-the-theme-system`](../../docs/design/index.md#how-does-this-relate-to-the-theme-system)

Two `const theme_t` constants: `THEME_DARK` and `THEME_LIGHT`, built entirely from the generated `THEME_DARK_*` / `THEME_LIGHT_*` and `THEME_MAT_DARK_*` / `THEME_MAT_LIGHT_*` constants in `include/desktop/theme_tokens.h`. The accent is per theme: `#60CDFF` in dark, `#005FB8` in light (`THEME_DARK_ACCENT`, `THEME_LIGHT_ACCENT`). Declared as `extern const theme_t THEME_DARK, THEME_LIGHT` in the header; defined in `theme.c`.

**Files:** `src/desktop/theme.c` (extend), `include/desktop/theme.h` (extend)

> [!NOTE]
> No hex literal appears in `theme.c`: every field initializer is a `THEME_*` constant, so a change to `docs/design/tokens.json` reaches the presets by regenerating the header (drift-checked by lint Check 30). `accent_hover` / `accent_pressed` come from the tokens for the default accent; §5 recomputes them only when the user picks a custom accent.

- [ ] `THEME_DARK`: every `colors.<token>` = `THEME_DARK_<TOKEN>` (e.g. `window_bg = THEME_DARK_WINDOW_BG` = `#202020`, `accent = THEME_DARK_ACCENT` = `#60CDFF`); `mat.taskbar/start/flyout/menu/frame` from `THEME_MAT_DARK_*`; `mode = 0`
- [ ] `THEME_LIGHT`: same with `THEME_LIGHT_*` (`window_bg` `#F3F3F3`, `accent` `#005FB8`) and `THEME_MAT_LIGHT_*`; `mode = 1`
- [ ] `extern const theme_t THEME_DARK;` and `extern const theme_t THEME_LIGHT;` in `include/desktop/theme.h`
- [ ] Commit: `"desktop/theme: THEME_DARK + THEME_LIGHT presets built from the generated design tokens"`

## 4. Registry Load

**Design:** [`index.md#how-does-this-relate-to-the-theme-system`](../../docs/design/index.md#how-does-this-relate-to-the-theme-system)

`theme_load()` selects the dark or light preset, then applies a custom accent if one is set. Until §9 lands it reads `HKCU\Software\Impossible\Theme\Mode` (0=dark, 1=light) and `AccentColor`; §9 moves both to the Windows 11 personalization keys. Titlebar colours are NOT overridable: the title bar is mica / `window_bg_inactive` per `docs/design/shell.md#window-chrome`.

**Files:** `src/desktop/theme.c` (extend)

> [!NOTE]
> Pattern: start with a full copy of `THEME_DARK` or `THEME_LIGHT` (based on `Mode`); then call `RegGetValue` for each optional override key; if the call succeeds (returns `ERROR_SUCCESS`): write the field. If Registry is unavailable (boot before registry init): fall back to `THEME_DARK` silently and log `[theme] registry unavailable, using dark preset`. Use `REG_DWORD` type for all color values.

- [ ] `void theme_load(void)` in `src/desktop/theme.c`:
  - [ ] Open `HKCU\Software\Impossible\Theme` with `RegOpenKeyEx()`
  - [ ] Read `Mode` DWORD → select `THEME_DARK` or `THEME_LIGHT` as base; `g_theme = base_preset`
  - [ ] Read `AccentColor` DWORD → if present: `g_theme.colors.accent = value` and recompute hover/pressed (§5)
  - [ ] Treat missing keys as absent preferences. On any operational open error, discard the entire snapshot, log the error and restore the dark preset.
  - [ ] `RegCloseKey()` after all reads
- [ ] Registry paths above are superseded by the Win11 personalization contract in §9: read the Microsoft keys first, `HKCU\Software\Impossible\Theme\*` only for Impossible-specific overrides
- [ ] Saved-profile reboot after D02 T35 §1. Save light mode and a custom DWM accent. Reboot with that hive and record the commit and serial mode and RGB before wallpaper and first frame. Recheck factory dark on a clean boot.
- [ ] Log: `[theme] loaded mode=%s accent=#%06X`
- [ ] Commit: `"desktop/theme: theme_load() -- Registry HKCU read, preset selection, field overrides"`

## 5. Custom Accent Color

**Design:** [`index.md#how-does-this-relate-to-the-theme-system`](../../docs/design/index.md#how-does-this-relate-to-the-theme-system)

Keep the authored hover and pressed tokens when the selected accent matches the active preset, including an explicitly saved default (Q146 in [answers.md](../answers.md)). Only a different custom accent uses the integer formulas below.

**Files:** `src/desktop/theme.c` (extend)

> [!NOTE]
> Lightening/darkening formula operates per channel on the RGB bytes of the ARGB32 value. Keep alpha channel (`0xFF`) from the source accent. Clamp each channel to `[0, 255]`. Call `theme_compute_accent_variants()` only for a custom accent at the end of `theme_load()` -- this also covers reloads through §8.

- [ ] `static void theme_compute_accent_variants(void)` in `src/desktop/theme.c`:
  - [ ] Extract `r`, `g`, `b` from `g_theme.colors.accent`
  - [ ] Dark: `accent_hover = c * 9 / 10`, `accent_pressed = c * 8 / 10` per channel; light: `accent_hover = c + (255 - c) / 10`, `accent_pressed = c + (255 - c) / 5`; alpha `0xFF`
  - [ ] Unit check: default accents preserve the exact hover and pressed tokens. Custom accents match the integer formulas in both modes
- [ ] Call `theme_compute_accent_variants()` only for a custom accent at the end of `theme_load()`
- [ ] Commit: `"desktop/theme: computed accent_hover/accent_pressed variants from loaded accent"`

## 6. Migration Pass

**Design:** [`index.md#how-does-this-relate-to-the-theme-system`](../../docs/design/index.md#how-does-this-relate-to-the-theme-system)

Replace all hardcoded `0xRRGGBB` / `0xAARRGGBB` color literals in `desktop.c`, `wm.c`, `controls.c`, `terminal.c`, and `gallery.c` with `theme_get()->colors.<token>` references (see the mapping guide). Add a `static_assert`-style comment guard: after migration, any remaining literal triggers a TODO comment for review.

**Files:** `src/desktop/desktop.c`, `src/desktop/wm.c`, `src/desktop/controls.c`, `src/desktop/terminal.c`, `src/desktop/gallery.c`

> [!NOTE]
> Mapping guide (token names from `docs/design/tokens.json`; sizes and radii go to `THEME_SIZE_*` / `THEME_RADIUS_*` constants at the same time):
> - Window/client background → `colors.window_bg` (inactive title bar → `colors.window_bg_inactive`)
> - Button / control rest, hover, pressed, disabled → `colors.control_fill`, `control_fill_hover`, `control_fill_pressed`, `control_fill_disabled`; subtle (toolbar, caption, list) → `subtle_fill_hover` / `subtle_fill_pressed`
> - Title bar background (focused) → the frame glass (`mat.frame`, `gfx_acrylic()`); caption close hover → `colors.caption_close_hover`
> - Text → `colors.text_primary`; secondary → `text_secondary`; tertiary → `text_tertiary`; disabled → `text_disabled`; `text_on_accent` applies only to the resting accent
> - Read fill and foreground together with `theme_pair()`. Use `THEME_ACCENT`, `THEME_ACCENT_HOVER` or `THEME_ACCENT_PRESSED` for the current control state. Badges use `THEME_COUNT_BADGE` or `THEME_ALERT_BADGE` even when an accent is customized.
> - Selection → `selection_fill` + `selection_stroke`; keyboard focus → `focus_outer` + `focus_inner`
> - Borders → `stroke_control` (controls), `stroke_surface` (windows, flyouts), `stroke_card` (cards), `stroke_divider` (separators)
> - Scrollbar → `control_strong_stroke`; text box underline → `control_underline`; modal dim → `smoke`
>
> Do not change `terminal.c` terminal-emulator ANSI colors (those are VT100 palette, not UI theme). Only replace UI chrome colors (cursor, selection bg, scrollbar, border).

- [ ] `#include "desktop/theme.h"` added to all five files
- [ ] `desktop.c`: replace background fills, desktop surface, selection highlight. Draw badge backgrounds and labels from the matching badge pair.
- [ ] `wm.c`: replace title bar fills (frame glass active, `window_bg_inactive` inactive), caption button states (`subtle_fill_hover`, `caption_close_hover`), window border (`stroke_surface`), resize handle
- [ ] `controls.c`: replace button_bg, button_hover, button_pressed, label foreground, textbox bg + border, scrollbar track + thumb, checkbox/radio fill, progress bar accent. Use the state pair for accent fills and marks.
- [ ] `terminal.c`: replace terminal chrome (border, scrollbar, cursor color) -- keep ANSI VT100 palette literals untouched
- [ ] `gallery.c`: replace background, toolbar bg, selection rect
- [ ] Verify rendered control and badge pairs in both modes with preset and custom accents. Include a middle gray whose pressed state changes the foreground.
- [ ] After all replacements: `rg "0x[0-9A-Fa-f]{6}" src/desktop/` should return zero results outside ANSI color tables and known intentional literals (leave a `/* intentional: ANSI VT100 */` comment for those)
- [ ] Commit: `"desktop/theme: migration -- replace all hardcoded hex colors with theme_get()->field"`

## 7. Theme-Aware Shadow Rendering

**Design:** [`index.md#how-does-this-relate-to-the-theme-system`](../../docs/design/index.md#how-does-this-relate-to-the-theme-system), [`shell.md#materials`](../../docs/design/shell.md#materials)

Update every `gfx_drop_shadow()` call to use the elevation token for its surface (`THEME_ELEV_<NAME>_Y/_BLUR/_ALPHA`: control, card, tooltip, flyout, start, window_active, window_inactive) and every `gfx_acrylic()` call to pass the theme's material for that surface (`theme_get()->mat.taskbar/start/flyout/menu/frame`), per `docs/design/shell.md#materials`.

**Files:** `src/desktop/wm.c`, `src/desktop/controls.c`, `src/desktop/desktop.c`

> [!NOTE]
> `gfx_drop_shadow(s, x, y, w, h, radius, corner_radius, offset_x, offset_y, color)` -- `offset_y` and `radius` from `THEME_ELEV_<NAME>_Y` / `_BLUR`, `color` black with alpha `THEME_ELEV_<NAME>_ALPHA`, `offset_x` 0 (one key light from above). `gfx_acrylic(s, x, y, w, h, tint, opacity, blur_radius)` -- `tint`, `opacity`, `blur_radius` from the surface's `theme_material_t`; when `theme_get()->transparency` is 0 draw the tint at full opacity instead (§9). Window frames use `theme_get()->mat.frame` the same way; `gfx_mica()` has no caller left and is removed.

- [ ] `wm.c`: window shadow from `THEME_ELEV_WINDOW_ACTIVE_*` / `THEME_ELEV_WINDOW_INACTIVE_*`; dialog and tooltip surfaces use the frame glass (`mat.frame`)
- [ ] `controls.c`: tooltip shadow `THEME_ELEV_TOOLTIP_*`, drop-down and menu shadow `THEME_ELEV_FLYOUT_*`
- [ ] `desktop.c`: taskbar `mat.taskbar`, Start `mat.start` + `THEME_ELEV_START_*`, flyouts `mat.flyout` + `THEME_ELEV_FLYOUT_*`
- [ ] Shadows come from the elevation tokens (`THEME_ELEV_*`): control, card, tooltip, flyout, start, window_active, window_inactive, each `[offset_y, blur, alpha]` for `gfx_drop_shadow()`
- [ ] `gfx_acrylic()` applies the material's `saturate` to the blurred backdrop and draws its `edge` highlight (one pixel along the top inside edge, 45 percent of it on the other three), per `docs/design/shell.md#materials`
- [ ] Glass is drawn only where the spec lists it: shell surfaces and the active window's frame (title bar, navigation pane, dialog, tooltip); content areas stay solid
- [ ] Commit: `"desktop/theme: shadows from elevation tokens, glass from theme materials"`

## 8. Hot-Reload

**Design:** [`index.md#how-does-this-relate-to-the-theme-system`](../../docs/design/index.md#how-does-this-relate-to-the-theme-system)

`theme_reload()` re-reads Registry and recomputes all fields. Broadcasts `WM_THEME_CHANGED` to all open windows via new `wm_post_message_all()`. Each window marks itself dirty and redraws on the next compositor frame.

**Files:** `src/desktop/theme.c` (extend), `include/desktop/wm.h` (extend), `src/desktop/wm.c` (extend)

> [!NOTE]
> `wm_post_message_all(msg, wparam, lparam)` iterates `wm_state.windows[0..WM_MAX_WINDOWS]`; for each visible window: sets `win->dirty = 1` (or calls `wm_invalidate(win)`). The compositor's existing per-frame dirty check already redraws dirty windows -- no new compositor logic is needed. `WM_THEME_CHANGED` message constant: add to `wm.h` after the last `WM_` define. `theme_reload()` is called by: (a) Registry change notification (future), (b) Control Panel color picker (future), (c) shell command `theme dark` / `theme light`. Add `theme` shell command to `src/shell/shell.c` commands table.

- [ ] `#define WM_THEME_CHANGED  0x0020` in `include/desktop/wm.h` (after existing WM_ constants)
- [ ] `void wm_post_message_all(uint32_t msg, uint64_t wparam, uint64_t lparam)` in `src/desktop/wm.c`: iterate window array; call `wm_invalidate()` on each visible window
- [ ] `void theme_reload(void)` in `src/desktop/theme.c`: `theme_load()` (includes custom variants) → `wm_post_message_all(WM_THEME_CHANGED, 0, 0)`
- [ ] Shell command: `theme dark` → `g_theme = THEME_DARK; wm_post_message_all(…)`; `theme light` → same with `THEME_LIGHT`; `theme status` → log current mode + accent hex
- [ ] Log: `[theme] reloaded -- mode=%s accent=#%06X, broadcasting WM_THEME_CHANGED`
- [ ] Commit: `"desktop/theme: hot-reload -- theme_reload(), WM_THEME_CHANGED broadcast, theme shell cmd"`

---

## 9. Fluent Token Corpus and Win11 Personalization Contract

**Design:** [`index.md#how-does-this-relate-to-the-theme-system`](../../docs/design/index.md#how-does-this-relate-to-the-theme-system)

> **Spawned-by:** root

Two things make the desktop read as Windows 11 rather than merely Fluent-shaped: the numbers come from Microsoft's own Fluent resource dictionaries instead of being hand-picked, and the theme state lives where Win32 apps already look for it. The WinUI 3 source (`microsoft/microsoft-ui-xaml`, MIT, LICENSE file verified 2026-08-29) ships the light/dark/high-contrast brush tables, type ramp, corner radii, control heights and easing curves as XAML resource dictionaries. Per CLAUDE.md "Vendor-First Evaluation" that is authoritative DATA to generate from, never code to port: WinUI 3 itself sits on WinRT, `Microsoft.UI.Composition` and DirectX, none of which exist here, and running WinUI 3 apps is a compatibility tier (`12-user-platform-sdk/TODO-07 §13` → XREF), not this section.

**Files:** `tools/fluent-tokens/` (new host tool), `include/desktop/theme_fluent.h` (generated, checked in), `src/desktop/theme.c` (extend), `resources/fonts/`, `resources/icons/`

- [ ] `tools/fluent-tokens/gen-tokens.py` -- host tool over a pinned checkout of the WinUI 3 theme resource dictionaries; emits `include/desktop/theme_fluent.h`
  - Emits `const theme_t THEME_FLUENT_DARK / THEME_FLUENT_LIGHT / THEME_FLUENT_HIGH_CONTRAST`, plus corner radius (4/8 px), control height (32 px), 4 px spacing grid, and the standard easing/duration tables consumed by `08-graphics-ui/TODO-04`
  - Upstream commit pinned in `tools/fluent-tokens/CORPUS-VERSION`; regenerate only via `make fluent-tokens`; the generated header is checked in so the kernel build never touches the corpus
  - `THEME_DARK` / `THEME_LIGHT` (§3) become aliases of the generated presets and every hand-authored hex value leaves `theme.c`
  - Rows in `src/libs/PROVENANCE.md` + `CREDITS.md` naming the corpus (MIT) and the pinned commit, same commit as the generator
- [ ] Win11 personalization Registry contract -- `theme_load()` (§4) reads the Microsoft paths as the source of truth, because Win32 apps read them directly to pick dark mode and accent
  - `HKCU\Software\Microsoft\Windows\CurrentVersion\Themes\Personalize`: `AppsUseLightTheme`, `SystemUsesLightTheme`, `EnableTransparency`
  - `HKCU\Software\Microsoft\Windows\DWM`: `AccentColor`, `ColorizationColor`, `ColorPrevalence`
  - `HKCU\Control Panel\Desktop`: `WallPaper`; `HKCU\Software\Microsoft\Windows\CurrentVersion\Explorer\Accent`: `AccentPalette`
  - `HKCU\Software\Impossible\Theme\*` keeps only Impossible-specific overrides (titlebar colors); `Mode` / `AccentColor` there are dropped and the §4 items updated to match
  - `theme_reload()` (§8) fires on a change to any of these keys so the `WM_SETTINGCHANGE("ImmersiveColorSet")` consumers in `12-user-platform-sdk/TODO-05 §9` (→ XREF) see exactly one broadcast
- [ ] Fonts and icons -- ship the permissive equivalents of the Segoe family; no Microsoft font file is ever redistributed
  - `Selawik` (SIL OFL 1.1, LICENSE verified 2026-08-29) as the UI face, registered under the `Segoe UI` / `Segoe UI Variable` aliases in the font catalog (`08-graphics-ui/TODO-02 §1` → XREF; vendored engine in `TODO-02 §7`)
  - `fluentui-system-icons` (MIT, LICENSE verified 2026-08-29) rasterized into the icon atlas as the `Segoe Fluent Icons` / `Segoe MDL2 Assets` glyph set, same codepoints
  - Alias table: a Win32 `CreateFont("Segoe UI")` resolves to the shipped face; PROVENANCE + CREDITS rows for both with the pinned upstream tag
- [ ] Log: `[theme] fluent corpus <sha> mode=%s accent=#%06X source=win11-keys`
- [ ] Reconcile the corpus generator with `docs/design/tokens.json` (the shell design contract, 2026-09-27)
  - `gen-tokens.py` writes the `color.themes` block of `tokens.json`; materials, sizes, elevation and motion stay hand-authored there as Impossible OS design decisions
  - `include/desktop/theme_tokens.h` is already generated from `tokens.json` by `scripts/site/gen_theme_header.py` and drift-checked by lint Check 30; `THEME_DARK`/`THEME_LIGHT` (§3) read those constants
- [ ] Theme switch swaps the default wallpaper: `silk-dark.jpg` in dark mode, `silk-light.jpg` in light mode, unless the user set `HKCU\Control Panel\Desktop\WallPaper`
  - Both ship under `resources/backgrounds/` (sources in `resources/backgrounds/src/`); only `background.jpg` (the dark silk) reaches the sysroot today
- [ ] Transparency off (`EnableTransparency=0`) draws every material's tint at full opacity with no blur and no grain (`docs/design/shell.md#materials`)
- [ ] Glass strength: `theme_t.glass` (0 light, 1 balanced, 2 rich) read from `GlassStrength` under `HKCU\Software\Impossible\Theme`, default `THEME_GLASS_DEFAULT`; an out-of-range value uses the default
  - `theme_load()` applies the `THEME_GLASS_<STRENGTH>_*` adjustments to the five materials once, so drawing code reads finished values; a change is hot-reloaded like the mode (§8)
  - The "Glass strength" choice sits under "Transparency effects" on the Personalization colours page and is disabled while transparency is off (`docs/design/shell.md#materials`)
- [ ] High contrast and focus visuals: a 2 px `focus_outer` ring outside a 1 px `focus_inner` ring on keyboard focus only; the high-contrast preset replaces every design token (`docs/design/shell.md#accessibility`)
  - `docs/design/tokens.json` carries the high-contrast values as `color.themes.high-contrast`, the one source the OS header and Impossible Brand read (Brand D01 T01 s3 asked for it on 2026-12-13, Heliograph 1797120594845121-7df9bd)
- [ ] Commit: `"desktop/theme: Fluent token corpus generator, Win11 personalization Registry contract, Selawik + Fluent icon assets"`

**Test checkpoint:** `THEME_DARK.colors.window_bg` equals the generated `SolidBackgroundFillColorBase` dark value byte for byte; writing `AppsUseLightTheme=1` under the Microsoft key and running `theme reload` switches the desktop to light with no Impossible-specific key present; `CreateFont("Segoe UI")` measures text identically to `CreateFont("Selawik")`. Test on: QEMU TCG + KVM; bare metal.

---

## 10. Readable foregrounds on custom accents

> **Spawned-by:** section 2 (review)
> **User impact:** A black custom button in dark mode can hide its black label. A white button in light mode can hide a white checkmark.

**Design:** [Accent controls](../../docs/design/controls.md), [taskbar badges](../../docs/design/shell.md)

- [x] Choose a readable foreground for custom accent controls across normal, hover and pressed states. Keep Q146 preset colors unchanged. Check other surfaces sharing `text_on_accent`, including badges with a separate fill.
  - P3, round at `c649ed260`, `src/desktop/theme.c:89-92`.
- [x] Test black, white and intermediate custom accents in both modes, including the opposite preset accent. Check each foreground against the actual background used by the control or badge.

- [x] Fixed-point precision can reverse the contrast decision
  - P3, plan pass at `787ce02b9`, `todo/08-graphics-ui/TODO-03-theme-system.md:289-291`
  - Recommendation: Specify sufficient table precision, use 64-bit weighted accumulation and compare against a consistently scaled crossover. Add near-boundary colored regression vectors and verify the generated representation against the independent oracle.
- [x] The original custom foreground finding remains open in the candidate
  - P3, plan pass at `787ce02b9`, `src/desktop/theme.c:89-92`
  - Recommendation: Implement the proposed five-state paired accessor and preset initialization, calculate custom control ink independently after deriving the fills, and verify all five pairs through the real singleton fixture, including explicit defaults and reset. Update the section 6 migration contract and design documents together.

**Implementation notes**

> The theme computes normal, hover and pressed foregrounds separately when loading a custom accent. Count and alert badges retain their own preset pairs. The generator scales linear sRGB components to the full 32-bit unsigned range. A 64-bit sum keeps the weights intact through the crossover comparison.
>
> The host fixture checks all five pairs against an independent contrast calculation and compares the generated crossover with the floating-point result for all 16777216 RGB values. The controls and shell design pages specify the pairs for the §6 drawing migration. This section verifies runtime theme values before that migration.
> **Verified:** 2026-12-13 | commit `fdd19aa87` | 4/4 items | build OK | 43389 kernel + 17 user tests OK | 640 desktop + 17 user on TCG and WHPX | 27 host tests OK | desktop smoke OK | smoke matrix 50/50
> **Quality reviewed:** 2026-12-13 | Codex 7x (plan, round 3x, performance 2x, completion) | 4L fixed, 0 open | scope: desktop-code-quality

---

## 11. Registry value width and switch validation tests

> **Spawned-by:** section 2 (review)
> **User impact:** A regression in the Registry reader could silently select the wrong theme when a saved preference is truncated or has unexpected high bits.

**Design:** [Theme system](../../docs/design/index.md#how-does-this-relate-to-the-theme-system)

The current reader rejects malformed values. The §2 review found that tests still passed when three-byte values were accepted or switches were narrowed before validation.

- [x] Replace individual malformed examples in `scripts/site/tests/theme_runtime.c` with a systematic check of DWORD lengths and high bits at every preference priority. Include both legal low bits and verify fallback and handle cleanup.
  - P3, round at `0f7206f5c`, `scripts/site/tests/theme_runtime.c:168-172`.
- [x] Demonstrate that accepting a three-byte DWORD or narrowing a switch to eight bits before validating it fails the fixture, then verify the production reader passes.

- [x] Planned Registry error cases follow the actual API: `ERROR_MORE_DATA` writes nothing past the buffer, malformed successes are separate stubs
  - P3, plan pass at `6a6c967d4`, `scripts/site/tests/theme_runtime.c:64-72`
  - Recommendation: Use the repository's defined error codes. Exercise ERROR_MORE_DATA without writing beyond the supplied buffer, and retain separate synthetic successful responses with malformed metadata to test the reader's defensive checks.
- [x] The width mutation isolates three-byte acceptance (`bytes != sizeof(value) && bytes != 3` fails at line 254)
  - P3, plan pass at `6a6c967d4`, `todo/08-graphics-ui/TODO-03-theme-system.md:319-323`
  - Recommendation: Mutate the rejection predicate to bytes != sizeof(value) && bytes != 3. Confirm the compiled mutant fails specifically on a three-byte case, then run the independent narrowing mutant and the unmodified reader.

**Implementation notes**

> `scripts/site/tests/theme_runtime.c` now systematically checks malformed DWORD widths (`0`, `1`, `2`, `3` with `ERROR_SUCCESS` under both `0x00` and `0xa5` partial-write padding, realistic oversized `5`/`8`-byte `REG_DWORD` `ERROR_MORE_DATA` reads without writing past the buffer, realistic wrong-type `REG_SZ`/`REG_BINARY`/`REG_QWORD` `ERROR_FILE_NOT_FOUND` rejections under `RRF_RT_REG_DWORD`, and synthetic `ERROR_SUCCESS` malformed-metadata responses for `5`/`8`-byte `REG_DWORD`, `8`-byte `REG_QWORD`, `REG_SZ`, and `REG_BINARY`) across every preference priority (`AppsUseLightTheme`, `SystemUsesLightTheme`, `EnableTransparency`, DWM `AccentColor`/`ColorizationColor`, and legacy `Mode`/`AccentColor`), verifying distinguishable fallback selection, independent hover/pressed variant values (including light-mode `ColorizationColor` `0xff2b73fa` / `0xff4383fb`), pair contrast, and handle cleanup. Switch high-bit validation tests every single bit `1..31` plus `0xffffff00`, `0xffff0000`, and `0xfffffffe` paired with both legal low bits (`0` and `1`) on all four on/off switch priorities, while verifying that all 256 colour alpha bytes (`0..255`) on all three colour priorities remain accepted and normalized to `0xff`. `check_sources` also crosses `REG_SZ` (`ERROR_FILE_NOT_FOUND`), 3-byte DWORDs, `ERROR_MORE_DATA`, `0x100`, and `0x80000000` high-bit switches across all key availability, validity, and handle-exhaustion combinations.
>
> Isolated mutant checks against temporary copies of `src/desktop/theme.c` (compiled with `-std=c11 -Wall -Wextra -Werror -ffreestanding -nostdinc`):
> - Three-byte acceptance mutant (`(bytes != sizeof(value) && bytes != 3)`): failed with exit code `255` (`scripts/site/tests/theme_runtime.c:254`, `CHECK(!unavailable && t->mode == fallback && !t->transparency)`).
> - Eight-bit switch narrowing mutant (`(uint8_t)value > 1`): failed with exit code `23` (`scripts/site/tests/theme_runtime.c:277`, `CHECK(!unavailable && t->mode == 0 && !t->transparency)`).
> - Unmodified production `src/desktop/theme.c`: passed (`rc=0`).

> **Verified:** 2026-12-14 | commit `ed8acba96` | 4/4 items | host test_build.py 197/197 OK (theme runtime) | three-byte and eight-bit mutants fail, production passes
> **Quality reviewed:** 2026-12-14 | Codex 4x (plan, round, performance, completion; lane-14, imported) | 2L fixed, 0 open | scope: N/A (host test fixture only)

---

## OS Comparison


| ⭐  | Feature                                                         | 🪟 Win11                                                               | 🐧 Linux                                          | 🚀 Impossible OS                                                             |
| --- | --------------------------------------------------------------- | ---------------------------------------------------------------------- | ------------------------------------------------- | ---------------------------------------------------------------------------- |
| 💎  | Semantic color token struct                                     | ✅ `COLORREF` + `GetSysColor()` + WinUI3                               | ✅ GTK `GtkStyleContext`; CSS custom properties   | ✅ §1 `theme_t` holds 74 colours and five materials. Accessor in §2.         |
| 💎  | Dark + Light built-in presets                                   | ✅ Dark/Light system theme; auto-switches at                           | ✅ GTK prefers-color-scheme; GNOME night mode     | ⬜ §3 -- `THEME_DARK` + `THEME_LIGHT` `const theme_t`                        |
| 💎  | Registry-backed persistence                                     | ✅ `HKCU\SOFTWARE\Microsoft\Windows\CurrentVersion\Themes\Personalize` | ✅ `dconf`/`gsettings` key-value store; INI files | ⬜ §4 -- `HKCU\Software\Impossible\Theme\Mode` + `AccentColor` + titlebar    |
| 💎  | Custom accent color                                             | ✅ Settings → Personalization → Accent                                 | ✅ KDE/GNOME accent color pickers; GTK            | ⬜ §5 -- custom variants computed at load                                    |
| 💎  | Migration -- zero hardcoded hex colors in UI source             | ✅ WinUI3 resource brush system; no                                    | ✅ GTK CSS variables; theme engine                | ⬜ §6 -- `rg "0x[0-9A-Fa-f]{6}" src/desktop/` → zero                         |
| 💎  | Theme-aware shadow + acrylic                                    | ✅ Shadow elevation system in WinUI3;                                  | ✅ GNOME uses elevation system; KDE               | ⬜ §7 -- shadows from elevation tokens; theme materials -- `0xB4000000` dark |
| ⭐  | Hot-reload with zero app restart                                | ✅ Windows redraws all windows live                                    | ⚠️ GTK/Qt apps reload themes live;                | ⬜ §8 -- `⭐` kernel-level broadcast: `wm_post_message_all()` dirty-marks    |
| 💎  | Fluent tokens from Microsoft's corpus + Win11 Registry contract | ✅ WinUI3 resource dictionaries; `Themes\Personalize` + `DWM` keys     | ⚠️ libadwaita named colors; no cross-toolkit key  | ⬜ §9 -- generated `theme_fluent.h`; Microsoft keys; Selawik + icons         |

> **After §1–§8:** Impossible OS has a fully kernel-native theme system with zero external dependencies. The `⭐` hot-reload advantage over Linux is that `wm_post_message_all()` operates at the kernel compositor level -- every window is dirty-marked in a single pass before the next frame, so the entire desktop repaints atomically in one compositor tick regardless of how many windows are open. GTK and Qt apps on Linux each maintain their own theming subscriptions and redraw at different times.

## Verification

- [ ] `bash scripts/build.sh clean` → `tail -1 build/build.log` → `=== BUILD OK ===`
- [ ] `theme_get()` called before first window draw in QEMU serial log: `[theme] loaded mode=dark accent=#60CDFF`
- [ ] `THEME_DARK.colors.window_bg == THEME_DARK_WINDOW_BG` (`#202020`) and `THEME_LIGHT.colors.window_bg == THEME_LIGHT_WINDOW_BG` (`#F3F3F3`); `theme.c` contains no hex literal
- [ ] Default accents: dark `#60CDFF` / hover `#5AB9E6` / pressed `#4FA3CC`, light `#005FB8` / `#196EBF` / `#2C77BF`; a custom accent's computed variants follow the §5 rule
- [ ] After §6 migration: `rg "0x[0-9A-Fa-f]{6}" src/desktop/wm.c src/desktop/controls.c src/desktop/desktop.c` returns zero non-ANSI-palette hits
- [ ] Window, flyout, Start and tooltip shadows use their `THEME_ELEV_*` values in both themes (QEMU screenshot compared with `impossibleos.co/design/?shot`)
- [ ] Hot-reload: run `theme light` shell command → entire desktop redraws to light palette without restart; `[theme] reloaded` in serial log; run `theme dark` → reverts
- [ ] Commit: `"desktop/theme: complete theme system -- tokens, presets, registry, migration, hot-reload"`
