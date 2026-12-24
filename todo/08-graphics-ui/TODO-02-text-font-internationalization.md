---
schema_version: 1
id: text-font-internationalization
domain: 08-graphics-ui
status: active
title: "TODO-02 -- Text, Font, and Internationalization Foundation"
---

# TODO-02 -- Text, Font, and Internationalization Foundation

> **Goal:** Upgrade the current TrueType font manager and text drawing code into a real desktop text stack: font catalog, fallback chains, emoji/color fonts, shaping, bidi, paragraph layout, caret and hit-testing services, and the Win32/Desktop integration points that make text-heavy apps feel real. The existing TTF renderer proved the desktop can draw glyphs; this TODO makes that text system complete, international, and reusable.

> [!IMPORTANT]
> **Current state:** `include/font_mgr.h` and `src/kernel/gfx/gfx_text.c` already load a small fixed font set from `C:\Impossible\Fonts\`, pre-bake ASCII 32-126 atlases for three sizes, and fall back to an LRU raster cache for uncached glyphs. `ttf_get()`, `ttf_draw_char()`, `ttf_draw_string()`, `ttf_measure_width()`, and `ttf_line_height()` already exist. `src/desktop/font.c` still carries the legacy ASCII bitmap font path for older UI callers. Desktop, controls, window manager, and shell code already call `ttf_get()` and `ttf_draw_string()` directly. What is missing is everything a full OS text stack needs beyond "draw this Latin string": font enumeration and installation policy, fallback chains, emoji/color-font handling, script shaping, bidi-aware layout, grapheme-safe cursor movement, paragraph measurement, composition hooks for IME, and shared font/dialog APIs for Win32 consumers.

> [!IMPORTANT]
> **Evaluate HarfBuzz before implementing complex-script shaping.** HarfBuzz is "Old MIT" licensed (verified 2026-08-17) and therefore GPL-3.0-compatible. Complex-script shaping (Arabic joining, Indic reordering, ligature and kerning resolution via OpenType GSUB/GPOS) is a domain where a fresh implementation is wrong for years in ways only native readers notice, which makes it a poor from-scratch candidate. Simple Latin layout over the existing `stb_truetype` rasteriser does not need it; anything past that does.
>
> Record the verdict here before implementing the shaping sections, per CLAUDE.md "Vendor-First Evaluation".
>
> **Verdict (2026-08-29): vendor.** HarfBuzz for shaping and FreeType for rasterization, as §7; §2 and §3 are written on top of them, and the existing `ttf_*` renderer is the bring-up fallback only.

## Inputs

- [`include/font_mgr.h`](../../include/font_mgr.h) -- current font slot and glyph-cache public API
- [`src/kernel/gfx/gfx_text.c`](../../src/kernel/gfx/gfx_text.c) -- current TTF loading, atlas baking, and draw path
- [`src/desktop/font.c`](../../src/desktop/font.c) -- legacy bitmap font path to retire or strictly scope
- [`src/desktop/controls.c`](../../src/desktop/controls.c) -- control text drawing and future caret/hit-test consumers
- [`src/desktop/terminal.c`](../../src/desktop/terminal.c) -- terminal text, selection, and composition consumer
- [`include/kernel/image.h`](../../include/kernel/image.h) -- color glyph and emoji atlas images when needed
- -> XREF: `TODO-14-win32-gdi-user32-stubs.md §4,§8` -- GDI text APIs and `ChooseFont` wrappers consume the shared text/font foundation
- -> XREF: `TODO-15-win32k-shadow-ssdt.md §4,§16,§21` -- Win32k font, text, and IME-facing syscalls build on this layer
- -> XREF: `D12 T05 §8` -- the Win32 subsystem's common-dialog and font-picker work needs one canonical font catalog and layout owner
- -> XREF: `TODO-18-ui-framework-engines.md §2` and `TODO-19-fluent-component-library.md §4,§7` -- layout and the text controls consume §3 paragraph layout and §4 caret services

## Outcome

- Font families, styles, defaults, and installed files are enumerated through one catalog API instead of hard-coded slot assumptions.
- Missing glyphs, emoji, and mixed-script text resolve through explicit fallback chains with predictable metrics.
- Paragraph layout, shaping, bidi, hit-testing, caret movement, and selection metrics become reusable services rather than app-specific math.
- Text input controls, terminal, Notepad, and Win32 `DrawText` consume one text foundation.
- Impossible OS text rendering becomes ready for international and accessibility-heavy workloads instead of remaining ASCII-first.

## Implementation Order

| ⭐  | Order | Deliverable                                                                                            | Depends On                     | Status |
| --- | :---: | ------------------------------------------------------------------------------------------------------ | ------------------------------ | :----: |
| 💎  |   1   | §1 Font catalog, enumeration, install/remove, and default stacks                                       | --                             |  [ ]   |
| 💎  |   2   | §2 Fallback chains, emoji, and color-font support                                                      | §1, §8                         |  [ ]   |
| 💎  |   3   | §3 Shaping, bidi, line-break, and paragraph layout engine                                              | §1, §2                         |  [ ]   |
| 💎  |   4   | §4 Caret, hit-test, selection, and composition-aware text editing services                             | §3                             |  [ ]   |
| 💎  |   5   | §5 Desktop and Win32 wiring: `DrawText`, `ChooseFont`, `WM_FONTCHANGE`                                 | §1-§4                          |  [ ]   |
| ⭐  |   6   | §6 Persistent text-run cache and no-FPU steady-state draw path                                         | §2-§5                          |  [ ]   |
| 💎  |   7   | §7 Vendor FreeType + HarfBuzz -- freestanding rasterizer and shaper under §1-§3 (PROVENANCE + CREDITS) | §1 catalog; consumed by §2, §3 |  [ ]   |
| 💎  |   8   | §8 Catalog from the pack manifest -- registry lists, collections, checked hashes                       | §1, D08 T01 §22                |  [ ]   |
| 💎  |   9   | §9 Any number of fonts at the same boot cost                                                           | §8                             |  [ ]   |
| 💎  |  10   | §10 Font names resolve: installed, then substitute, then the job's default                             | §8                             |  [ ]   |
| 💎  |  11   | §11 Selenium UI and Tellurium Mono replace Selawik and Cascadia Code                                   | §8, §10                        |  [ ]   |
| 💎  |  12   | §12 Boot and crash text in the new faces, Bismuth before the font system                               | §11, D08 T01 §21               |  [ ]   |
| 💎  |  13   | §13 A user's font is parsed and drawn outside the kernel                                               | §8, §9                         |  [ ]   |
| 💎  |  14   | §14 Install a font for me or for all users                                                             | §10, §13                       |  [ ]   |
| 💎  |  15   | §15 An install is whole or refused                                                                     | §14                            |  [ ]   |
| 💎  |  16   | §16 Remove a font, and tell open programs                                                              | §15                            |  [ ]   |
| 💎  |  17   | §17 Hide, find and restore the default fonts                                                           | §16, §10                       |  [ ]   |
| 💎  |  18   | §18 A new pack leaves the user's fonts and choices alone                                               | §17                            |  [ ]   |

> 💎 = parity work -- matches the text stacks used by Windows 11 and Linux desktops.
> ⭐ = exclusive work -- Impossible OS gets a cleaner and more predictable text engine.

---

## 1. Font Catalog, Enumeration, Install/Remove, and Default Stacks

**Release:** 1

**Design:** [`controls.md#which-rules-apply-to-every-control`](../../docs/design/controls.md#which-rules-apply-to-every-control)

Create the catalog layer that turns "slot 0/1/2" into a real system font inventory usable by shell, apps, and Win32 dialogs.

- [ ] Add `font_family_t`, `font_face_t`, and `font_catalog_t` in a new `include/font_catalog.h` plus `src/kernel/gfx/font_catalog.c`
- [ ] Implement `font_mgr_list()`, `font_mgr_find_family()`, `font_mgr_get_default_stack()`, and `font_mgr_reload()` on top of the current loader
- [ ] Add Registry-backed defaults for UI, mono, icon, and emoji stacks so shell and app code stop hard-coding slot numbers
- [ ] Default stacks and type ramp follow the design tokens (`docs/design/tokens.json` `type`): UI face `type.family_ui`, monospace face `type.family_mono` (§11 makes them Selenium UI and Tellurium Mono)
  - The type ramp is exposed as `THEME_TYPE_*` in `include/desktop/theme_tokens.h`: caption 12/16, body 14/20, body_strong 14/20 600, body_large 18/24, subtitle 20/28 600, title 28/36 600, title_large 40/52 600, display 68/92 600
  - Shell and app text request sizes and weights by ramp name (e.g. `THEME_TYPE_BODY_SIZE`), never raw pixel sizes
- [ ] Prove the UI face lays out like the reference: its advances and line metrics equal the text metrics in the Windows 11 inventory (`TODO-17` §14)
  - A metrics-override table corrects any glyph that differs, so every line breaks where Windows 11 breaks it
- [ ] Add refresh helpers for `.ttf`, `.otf` and collection files, including a boot-time rescan of `C:\Impossible\Fonts\` (installing is §14, removing §16)
- [ ] Retire or strictly quarantine `src/desktop/font.c` bitmap rendering so legacy ASCII drawing cannot silently bypass the main font stack
- [ ] Emit `klog(LOG_INFO, "FONT", ...)` lines for catalog reload, added families, and failed font probes
- [ ] Fix `load_ttf_slot()` releasing a font that fails to parse with `kfree()` (`gfx_text.c:325,331`): the buffer comes from `pmm_alloc_contiguous()` in `load_ttf_file()`, so free it with `pmm_free_contiguous()`
  - `load_ttf_file()` rejects only `bytes_read <= 0` (`gfx_text.c:282-293`) and then reports the full file size, so a positive short read hands a partly unread buffer to stb_truetype; require a complete read before parsing and free the PMM pages on every failure (the error path keeps them today)
  - A corrupt or truncated file in `C:\Impossible\Fonts\` reaches this at desktop start
  - Found while writing the docs pages (`00-infrastructure/TODO-10-documentation-site.md` §16); verified at source, not reproduced at runtime
- [ ] Commit: `"font: catalog foundation -- enumerate families, default stacks, install/remove, reload"`

**Test checkpoint:** `font_mgr_list()` returns the expected built-in families; changing the default UI font updates the reported default stack; serial shows `"FONT: catalog reload"` with family count and no stale slot-only assumptions. Test on: QEMU WHPX + TCG; bare metal.

## 2. Fallback Chains, Emoji, and Color-Font Support

**Release:** 1

Move from "one font or a single uncached glyph fallback" to real fallback stacks that can render mixed-script and emoji text correctly.

- [ ] Add explicit fallback lists per default stack: UI, mono, icon, emoji, and high-contrast-friendly alternates
  - Order for a missing character with the system pack: the UI font, the script's font (Neodymium in the order of the user's language), Neon, the symbol fonts, then a visible missing-character box
  - Test: a Han character takes the Japanese form for a Japanese user and the Simplified Chinese one for a Chinese user, and an emoji draws in Neon
- [ ] Add glyph-resolution logic that walks fallback chains predictably and caches the resolved face per codepoint range or text run
- [ ] Add emoji/color-font handling for codepoints that need bitmap or layered color glyphs instead of plain monochrome outlines
- [ ] Define missing-glyph and broken-font behavior explicitly so callers get diagnostic boxes or fallback glyphs rather than silent drops
- [ ] Add family/style matching rules for bold/italic/weight substitution so `CreateFontA` and font picker flows can request something real
- [ ] Log fallback and missing-glyph events with throttling so parity bugs can be triaged without flooding serial
- [ ] Commit: `"font: fallback foundation -- stack resolution, emoji/color glyphs, style substitution"`

**Test checkpoint:** A mixed Latin plus non-Latin string resolves through the expected fallback chain; emoji text uses the emoji path rather than blank boxes; serial shows `"FONT: fallback face="` for test strings. Test on: QEMU WHPX + TCG; bare metal.

## 3. Shaping, Bidi, Line-Break, and Paragraph Layout Engine

**Release:** 1

Add the layout layer between raw glyphs and real UI text, including mixed-script and right-to-left text handling.

- [ ] Add `text_run_t`, `text_layout_t`, and `text_paragraph_t` in a new `include/text_layout.h` plus `src/kernel/gfx/text_layout.c`
- [ ] Implement script-run segmentation, shaping contracts, bidi run ordering, and grapheme-safe line breaking with integer or fixed-point metrics
- [ ] Add width/height measurement, alignment, wrapping, ellipsis, and tab-stop handling for shell controls and Win32 `DrawText`
- [ ] Provide render-time data structures that decouple shaping/layout from actual drawing so apps and dialogs can measure before paint
- [ ] Define paragraph cache invalidation rules for text changes, font changes, DPI changes, and theme changes
- [ ] Emit `klog(LOG_INFO, "TEXT", "layout runs=%u lines=%u")` for bring-up and regression triage
- [ ] Commit: `"text: layout foundation -- shaping contract, bidi, line break, paragraph measure/render data"`

**Test checkpoint:** Measuring and drawing a wrapped paragraph yields stable line count and width; mixed LTR/RTL text respects run order; serial shows `"TEXT: layout runs="` with expected counts. Test on: QEMU WHPX + TCG; bare metal.

## 4. Caret, Hit-Test, Selection, and Composition-Aware Text Editing Services

**Release:** 1

Build the reusable editing primitives that controls, Notepad, terminal, and IME composition all need.

- [ ] Add caret metrics, codepoint-to-pixel hit-testing, and grapheme-safe left/right/home/end movement helpers
- [ ] Add selection-range to rectangle mapping so controls and editors can render exact highlight quads for wrapped text
- [ ] Add composition-underlines and pre-edit range hooks so the IME work in `TODO-07` §4 can overlay inline composition cleanly
- [ ] Add shared helpers for clipboard range extraction, replace-selection, and selection expansion by word/line
- [ ] Update text controls and terminal integration points to consume the shared caret/hit-test API rather than bespoke pixel math
- [ ] Add `klog(LOG_INFO, "TEXT", "caret hit-test idx=%u")` bring-up logging for editor paths
- [ ] Shared undo/redo for every text box: a per-control edit history (insert/delete/replace runs, coalesced by word and pause, grouped IME commits) behind Ctrl+Z / Ctrl+Y and the context menu
  - Lives in the text-editing services, not in each app: Notepad's 200-action stack (`09-desktop-shell/TODO-10-notepad.md` §3) becomes a consumer of it; bounded memory per control; cleared on programmatic `SetWindowText`
- [ ] Commit: `"text: editing services -- caret, hit-test, selection rects, composition hooks"`

**Test checkpoint:** Clicking and moving through a wrapped string returns the expected caret index; selection rects match rendered lines; serial shows `"TEXT: caret hit-test"` for deterministic test cases. Test on: QEMU WHPX + TCG; bare metal.

## 5. Desktop and Win32 Wiring: `DrawText`, `ChooseFont`, `WM_FONTCHANGE`

**Release:** 1

Make the text stack the only legitimate owner for system font enumeration and text layout across shell and Win32 layers.

- [ ] Implement the `font_mgr_list()` / family/style APIs that the font picker dialog and `ChooseFontA` wrappers consume
- [ ] Update GDI and Win32 text wrappers to use `text_layout_t` measurement and render contracts instead of ad hoc string-width logic
- [ ] Controls and shell surfaces refresh on `WM_FONTCHANGE` (sent by §16) after an install, a removal or a change of the default stack
- [ ] Update terminal, Notepad, dialog, and shell consumers to request families/stacks through the new catalog instead of slot IDs where practical
- [ ] Fix the current `ChooseFont` roadmap references so `D12 T05 §8` points at this TODO's catalog and integration sections, not a nonexistent font-manager owner
- [ ] Commit: `"text: integration wiring -- font picker, GDI/Win32 layout bridge, WM_FONTCHANGE"`

**Test checkpoint:** `ChooseFontA` sees the same family list reported by `font_mgr_list()`; changing the default UI font triggers a font-change broadcast and redraw; serial shows `"FONT: broadcast change"` on reload. Test on: QEMU WHPX + TCG; bare metal.

## 6. Persistent Text-Run Cache and No-FPU Steady-State Draw Path

**Release:** 1

Make text rendering more predictable than both old GDI and many Linux toolkit hot paths by caching shaped runs and minimizing runtime floating-point churn.

> [!TIP]
> Windows and Linux both provide strong text stacks, but their hot paths still depend heavily on framework-specific caches. Impossible OS can be cleaner by making shaped-run reuse and no-FPU steady-state drawing an explicit contract.

- [ ] Add persistent run-cache entries keyed by `(font stack, size, dpi, text hash, layout flags)` so repeated chrome and shell strings reuse shaping work
- [ ] Extend atlas management so steady-state shell drawing uses cached run metrics and glyph spans without new FPU work on every frame
- [ ] Add invalidation hooks for DPI, theme, font install, and fallback-chain changes so caches stay correct
- [ ] Expose opt-in APIs for shell and Win32k consumers to record reusable text scenes instead of re-shaping the same labels every frame
- [ ] Add `klog(LOG_INFO, "TEXT", "run cache hit=%u miss=%u")` counters for measurable performance review
- [ ] Commit: `"text: run cache -- persistent shaped runs, steady-state no-FPU draw path"`

**Test checkpoint:** Re-drawing the same labels twice yields more run-cache hits on the second pass; theme or DPI changes invalidate the affected entries; serial shows `"TEXT: run cache hit="` and `"miss="` counters. Test on: QEMU WHPX + TCG; bare metal.

---

## 7. Vendor FreeType and HarfBuzz as the Rasterizer and Shaper

**Release:** 1

> **Spawned-by:** root

Verdict on the vendor-first evaluation above: vendor. Windows 11 text quality comes from DirectWrite's hinting, subpixel positioning and OpenType shaping; a from-scratch shaper is wrong for years in ways only native readers notice. FreeType is the rasterizer, HarfBuzz the shaper, and the existing `ttf_*` renderer becomes the bring-up fallback that is retired once §1-§3 run on the vendored engine.

**Licenses (LICENSE files read 2026-08-29):** FreeType is dual FTL / GPL-2.0-or-later; take the GPL-2.0-or-later arm, because the FTL advertising clause is GPL-incompatible. HarfBuzz is "Old MIT" (verified 2026-08-17). Both go in `src/libs/PROVENANCE.md` and `CREDITS.md` in the vendoring commit.

**Files:** `src/libs/freetype/`, `src/libs/harfbuzz/`, `src/kernel/gfx/ft_osl.c` (allocator, FPU and file hooks), `Makefile` (first C++ translation units in the tree)

- [ ] Vendor FreeType under `src/libs/freetype/` with a freestanding `ftoption.h`
  - No stdlib: `kmalloc` / `pmm_alloc_contiguous` allocator hooks, VFS stream hooks, no PNG / BZip2 / HarfBuzz-in-FreeType modules
  - CR0.TS cleared and FPU state owned before any FreeType call (CLAUDE.md FPU/SIMD gotchas); the §6 no-FPU steady-state path caches rasterized runs so the FPU is touched only on a cache miss
  - PROVENANCE + CREDITS rows: upstream tag, license arm chosen (GPL-2.0-or-later), vendoring commit
- [ ] Vendor HarfBuzz under `src/libs/harfbuzz/` built freestanding (`HB_TINY` / `HB_NO_*` profile)
  - HarfBuzz is C++: compiled with clang-19 `-fno-exceptions -fno-rtti -nostdlib++ -ffreestanding` inside the kernel build, so the Makefile C++ rule and the freestanding `new` / `delete` / `__cxa_*` shims land here, gated so no other kernel code may use C++ without a recorded decision
  - PROVENANCE + CREDITS rows (Old MIT)
- [ ] Rewire §2 fallback and §3 shaping onto `hb_shape()` + `FT_Load_Glyph`; `text_run_t` carries HarfBuzz glyph infos and positions
  - Old `ttf_draw_string()` path stays behind a `TEXT_LEGACY_TTF` build flag until the vendored path passes the §3 checkpoint on bare metal, then is deleted
- [ ] The `Segoe UI`, `Segoe UI Variable` and `Segoe Fluent Icons` names resolve through the substitutes of §10 on the vendored engine too
- [ ] Commit: `"text: vendor FreeType + HarfBuzz -- freestanding build, allocator/FPU hooks, PROVENANCE + CREDITS"`

**Test checkpoint:** Arabic and Devanagari sample strings shape with correct joining and reordering (glyph indices compared against a host `hb-shape` run of the same font file); `Segoe UI` resolves to Selenium UI; serial shows `"TEXT: shaper=harfbuzz rasterizer=freetype"`. Test on: QEMU WHPX + TCG; bare metal.

## 8. Font Catalog From the Pack Manifest

**Release:** 1

> **Spawned-by:** root

**Design:** n/a -- no visual change

§1 keeps the catalog, its lookup calls and the stored default stacks; this section fills them. The catalog learns what is installed from the registry, and first boot fills the registry from the `manifest.json` of Impossible Fonts (→ XREF `08-graphics-ui/TODO-01` §21, §22). The requests are Heliograph 1797363053056270-adde98 (import), 1797363359256166-b69033 (management) and 1797364674807114-1ad2f5 (growth), and the design is [the font system](https://github.com/rizonesoft/ImpossibleFonts/blob/main/docs/specs/2026-12-15-font-system-design.md).

- [ ] First boot writes one value per face to `HKLM\Software\Microsoft\Windows NT\CurrentVersion\Fonts`, the pack's substitutes to `FontSubstitutes`, and the default for each job
  - Test: every face and substitute of the manifest has its value after first boot, and a second boot writes nothing
- [ ] A face is a file and an index, so a TrueType collection gives all its faces, and a font file has no 16 MB limit
  - Test: each face index of `Neodymium-Bold.ttc` (20 MB) reports its own name and draws its own glyph
- [ ] The kernel reads a font file only when its sha256 is the one in the manifest, checked when the file is first opened
  - Test: a pack font with one changed byte is refused with the reason, and text falls back to the next face
- [ ] Commit: `"font: catalog filled from the pack manifest"`

**Test checkpoint:** the catalog lists 35 families and 308 faces after first boot; the damaged pack font is refused. Test on: QEMU TCG + KVM.

## 9. Any Number of Fonts, the Same Boot Cost

**Release:** 1

> **Spawned-by:** §8 (split)

**Design:** n/a -- no visual change

`include/font_mgr.h` has `FONT_MAX_SLOTS` 8, `src/kernel/gfx/gfx_text.c` sizes its arrays by it, and `load_ttf_file()` reads a whole file into memory. The pack is 166 MB, so a font must cost a catalog entry until text needs it.

- [ ] No fixed number of families, faces or files in the catalog; the eight slots stay only as names for the system's own jobs
  - Test: a catalog of 2,000 fonts lists, finds and removes every one
- [ ] Boot reads names and metrics only; a font file is opened when text first needs it, and its memory is given back when nothing uses it
  - Test: after boot only the faces on the screen are open, and closing the last user of a face returns its pages
- [ ] Boot time and boot memory stay about the same with 35 and with 350 families
  - Test: a benchmark boots both catalogs and fails when the 350-family boot takes more than 5% longer or 2 MiB more memory
- [ ] Commit: `"font: no catalog limit, files opened on demand"`

**Test checkpoint:** the 2,000-font test passes, and the two boot measurements are recorded side by side. Test on: QEMU TCG + KVM.

## 10. Font Name Resolution and Substitutes

**Release:** 1

> **Spawned-by:** §8 (split)

**Design:** n/a -- no visual change

A program asks for a name. A font the user installed under that name wins, even over a substitute, because an OS that never ships the originals should not hide one.

- [ ] Name order: an installed family, then `FontSubstitutes`, then the default for that job
  - Test: `Segoe UI` gives Selenium UI and `Arial` gives Argon; after a font named Arial is installed, `Arial` gives that font; an unknown name gives the job's default
- [ ] `Segoe UI Variable` and its optical names give Selenium UI; the pack lists only `Segoe UI`, so ask ImpossibleFonts for the rows and take them with the next pin
  - Test: each name resolves to Selenium UI from the registry, with no name written in code
- [ ] `Segoe Fluent Icons` and `Segoe MDL2 Assets` give Iodine by code point; the shell draws its own symbols from Impossible SDK and never asks for them
  - Test: a code point from each name draws Iodine's glyph
- [ ] Font lists show the family that is used, never a substitute name, as Windows does
  - Test: the list holds Argon and not Arial until an Arial is installed
- [ ] Commit: `"font: name resolution with substitutes"`

**Test checkpoint:** the resolution table in `test_text_font.c` passes for every substitute of the manifest. Test on: QEMU TCG + KVM.

## 11. Selenium UI and Tellurium Mono Replace Selawik and Cascadia Code

**Release:** 1

> **Spawned-by:** root

**Design:** [`controls.md#which-rules-apply-to-every-control`](../../docs/design/controls.md#which-rules-apply-to-every-control)

Not a file swap: Selenium UI has all 348 characters of Selawik, but 326 Semibold widths differ and the line is taller (ascent plus descent 1.330 em against 1.200). These are the Segoe UI widths §1 asks for.

- [ ] The slot table and its fallbacks in `src/kernel/gfx/gfx_text.c` and the old names in `src/kernel/registry.c` use the new faces; `type.family_ui` and `type.family_mono` in `docs/design/tokens.json` name them
  - Test: the faces in use equal the two tokens, and `python3 scripts/site/build.py --check` exits 0
- [ ] No shell code assumes the old line height or the old Semibold widths; baselines come from the face
  - Test: every built-in control and window title at 100% and 200% shows its text whole, and the captures are renewed after they are looked at
  - Title (28 px in a 36 px line) sits at 29 px from the top, not the centred 30, which clips descenders by 1 px; the other roles use the table in `families/selenium-ui/docs/README.md` of ImpossibleFonts (Heliograph 1797506453594180-c3dbb7)
- [ ] The Selawik, Cascadia Code and Inter files leave `resources/fonts/` with their `CREDITS.md` rows; the FluentSystemIcons files stay until the SDK import retires their code point table
  - Test: a build with the old files absent shows text in every slot, and a search finds no reader of the old file names
- [ ] Commit: `"font: Selenium UI and Tellurium Mono are the system faces"`

**Test checkpoint:** `CreateFont("Segoe UI")` measures as Selenium UI does, and the desktop captures show no clipped text. Test on: QEMU TCG + KVM.

## 12. Text Before the Font System: Boot, Crash and Recovery

**Release:** 1

> **Spawned-by:** §11 (split)

**Design:** [`shell.md#boot-splash`](../../docs/design/shell.md#boot-splash), [`shell.md#boot-menu`](../../docs/design/shell.md#boot-menu)

The boot and crash screens draw from pictures made of `selawksb.ttf` and `selawk.ttf` at build time. Where not even those are ready, text needs a font that depends on no rasterizer: Bismuth's PSF files.

- [ ] The boot picture font (`tools/convert_boot_font.py`) and the crash and boot menu pictures (`src/boot/uefi/bsod_font_*.inc`) are made from Selenium UI by build rules
  - Test: a rebuild from the pinned fonts gives the same bytes, and the smallest supported screen still shows every crash line whole
- [ ] Text drawn before those pictures can be used comes from Bismuth's PSF files, turned into a table at build time
  - Test: all 256 characters of code page 437 match the PSF bitmaps, and the early panic control draws them
- [ ] Commit: `"boot: Selenium UI pictures, Bismuth for early text"`

**Test checkpoint:** the boot, boot menu and crash captures show the new faces, and the double-panic leg of the boot matrix passes. Test on: QEMU TCG + KVM.

## 13. User Fonts Are Read Outside the Kernel

**Release:** 1

> **Spawned-by:** root

**Design:** n/a -- no visual change

A font is a program in disguise and a common way into kernels. Windows moved parsing to `fontdrvhost.exe`; here a font that is not in the pack never reaches a parser in ring 0. This section comes before installing (§14), so no version installs fonts the kernel would parse.

- [ ] A font host process without privileges parses and rasterizes every font that is not in the pack; the kernel gets names, metrics and glyph pictures and checks their sizes
  - Test: a test font draws the same through the host as through the kernel's reader, and the kernel's reader refuses the file itself
- [ ] Until the host runs, a font that is not in the pack is refused with that reason
  - Test: with the host stopped the file is refused and pack fonts still draw
- [ ] A host that crashes, hangs or sends a wrong answer costs one font: it is restarted and that font is turned off
  - Test: a font that crashes the host leaves the desktop drawing, and a reply with a false size is refused
- [ ] The font parser has a fuzz target and a seed under `tools/fuzz/`
  - Test: `bash tools/fuzz/run.sh` runs the target clean
- [ ] Commit: `"font: user fonts are read by a font host process"`

**Test checkpoint:** the crash, hang and false-size controls pass with the desktop alive. Test on: QEMU TCG + KVM at 1 and 2 CPUs.

## 14. Install a Font for Me or for All Users

**Release:** 1

> **Spawned-by:** root

**Design:** n/a -- the service; its surfaces are `09-desktop-shell/TODO-09` §9 and §10, `09-desktop-shell/TODO-11` §6 and `11-apps/TODO-13` §10

One service in the catalog that the viewer, the Fonts folder, the Settings page and programs all call. Where fonts for all users live is decided in `todo/answers.md` Q159.

- [ ] For me: copies the file to the user's font folder and writes `HKCU\Software\Microsoft\Windows NT\CurrentVersion\Fonts`, with no elevation
  - Test: the installing user sees the font, another user does not, and `HKLM` is unchanged
- [ ] For all users: needs an elevated caller, copies to `C:\Impossible\Fonts` and writes the same key in `HKLM`
  - The prompt is `09-desktop-shell/TODO-06` §11 (→ XREF); the service checks the caller's token itself
  - Test: a caller without the right is refused and nothing is written; an elevated one succeeds and every user sees the font
- [ ] Types `.ttf`, `.otf`, `.ttc` and `.fon`
  - Test: one file of each type installs, lists its faces and draws
- [ ] A font that is already installed is reported to the caller, which asks; a confirmed replace swaps the registry value after the new file is in place
  - Test: without the confirmation nothing changes; with it the new version draws and the old file is gone
- [ ] Installed fonts are still there after a restart
  - Test: a two-boot leg finds both kinds installed after the second boot
- [ ] Commit: `"font: install for one user or for all"`

**Test checkpoint:** the install tests pass for all four types and the two-boot leg is green. Test on: QEMU TCG + KVM.

## 15. An Install Is Whole or Refused

**Release:** 1

> **Spawned-by:** §14 (split)

**Design:** n/a -- no visual change

A failed install leaves the fonts and registry values that were there.

- [ ] The service checks the free space first, writes to a temporary name, then renames, then writes the registry value
  - Test: on a full disk that one font is refused with the reason, and every other file and value is unchanged; a stop between each two steps leaves no half-installed font after the next boot
- [ ] A damaged file is refused with the reason before anything is written
  - Test: a truncated file, a wrong table offset and a file that is no font each give their own reason
- [ ] A font copied into `C:\Impossible\Fonts` by any program is noticed and installed the same way
  - Test: a plain file copy into the folder makes the font usable; a damaged copy gets no registry value and its reason is logged
- [ ] Commit: `"font: whole installs only, and fonts copied into the folder"`

**Test checkpoint:** the full-disk and stopped-install controls pass. Test on: QEMU TCG + KVM.

## 16. Remove a Font and Tell Open Programs

**Release:** 1

> **Spawned-by:** root

**Design:** n/a -- no visual change

Removal takes the file and its registry value. Every change reaches the programs that are open.

- [ ] Remove one style or a whole family: the file and its registry value go, under the same rights as the install
  - Test: removing Bold leaves Regular; removing the family leaves no file and no value, also after a restart
- [ ] The families the system draws with are refused with the reason: Selenium UI, Tellurium Mono, Neon, Iodine, Neodymium and Bismuth
  - Test: each of the six is refused through the service and stays installed
- [ ] A font in use leaves the lists at once and goes when its last user closes it
  - Test: an open window keeps drawing with the removed font, and the file is gone after the window closes
- [ ] Every install, removal, hide and restore sends `WM_FONTCHANGE` once, and open programs show the change without a restart (§5 refreshes the controls)
  - Test: an open program gets one message per change and its font list is current after it
- [ ] Commit: `"font: remove, with font change messages"`

**Test checkpoint:** the remove, refusal and in-use tests pass. Test on: QEMU TCG + KVM.

## 17. Hide, Find and Restore Fonts

**Release:** 1

> **Spawned-by:** §16 (split)

**Design:** n/a -- the service; its surfaces are `09-desktop-shell/TODO-09` §9 and `09-desktop-shell/TODO-11` §6

The rest of what the Fonts folder of Windows does, as calls both surfaces use.

- [ ] Hide and Show: a hidden font leaves the font lists of programs and still draws when it is asked for by name
  - A setting hides the fonts whose script is in none of the user's languages, as Windows does; Show on one family wins over it
  - Test: a hidden family is absent from the list, a window that names it still draws with it, and Show brings it back, also after a restart
- [ ] Find by name, script, style or the font it replaces
  - Test: "Arial" finds Argon, "Greek" finds only families with Greek, and "bold" finds bold styles
- [ ] Restore default font settings: every file and registry value of the pack is checked against the hashes in `manifest.json`, and what is missing or changed is brought back
  - The bytes come from the other slot, or from the recovery image when that copy is damaged too (→ XREF `01-boot-platform/TODO-22`)
  - Test: a deleted file, a changed file and a deleted value are each restored; a damaged copy in the other slot is not used; the user's own fonts stay
- [ ] Commit: `"font: hide, find and restore defaults"`

**Test checkpoint:** the restore test ends with every hash equal to the manifest. Test on: QEMU TCG + KVM.

## 18. A New Pack Leaves the User's Fonts Alone

**Release:** 1

> **Spawned-by:** root

**Design:** n/a -- no visual change

A later pack adds, renames or retires families. The slot it arrives in is the updater's work (`10-platform-services/TODO-03` §10); what it does to the lists is this section's.

- [ ] On the first boot with a new manifest the registry lists, the substitutes and the job defaults follow the pack: added, renamed and retired families
  - Test: a fixture pack that does all three gives exactly its own lists, and the old names of a renamed family still resolve
- [ ] The user's fonts, hidden fonts and chosen defaults stay as they were; a choice that names a retired family falls to the job's default and is logged
  - Test: the same fixture leaves every user value unchanged, and a user font with the name of a new pack family still wins
- [ ] Commit: `"font: a pack update keeps the user's fonts"`

**Test checkpoint:** the three-change fixture passes twice in a row with no second change. Test on: QEMU TCG + KVM.

---

## OS Comparison

| ⭐  | Feature                           | 🪟 Win11                | 🐧 Linux                 | 🚀 Impossible OS     |
| --- | --------------------------------- | ----------------------- | ------------------------ | -------------------- |
| 💎  | Font catalog + enumeration        | ✅ DirectWrite catalog  | ✅ Fontconfig + toolkit  | ⬜ Planned - §1      |
| 💎  | Fallback + emoji/color fonts      | ✅ DirectWrite fallback | ✅ HarfBuzz/Pango stacks | ⬜ Planned - §2      |
| 💎  | Shaping + bidi + layout           | ✅ DirectWrite layout   | ✅ Pango/Qt text layout  | ⬜ Planned - §3      |
| 💎  | Caret + hit-test editing services | ✅ RichEdit/TextSvc     | ✅ GTK/Qt text widgets   | ⬜ Planned - §4      |
| 💎  | Font picker + Win32 integration   | ✅ `ChooseFont` + GDI   | ✅ toolkit dialogs       | ⬜ Planned - §5      |
| ⭐  | Persistent shaped-run cache       | ⚠️ Framework-specific   | ⚠️ Toolkit-specific      | ⬜ Planned - §6      |
| 💎  | Vendored shaper + rasterizer      | ✅ DirectWrite (closed) | ✅ HarfBuzz + FreeType   | ⬜ Planned - §7      |
| 💎  | Install, remove, hide, restore    | ✅ Fonts folder         | ⚠️ Varies by desktop     | ⬜ Planned - §14-§17 |
| 💎  | User fonts outside the kernel     | ✅ `fontdrvhost.exe`    | ✅ User space            | ⬜ Planned - §13     |

After §1-§5, Impossible OS reaches parity with the text and font capabilities expected from modern Windows and Linux desktop stacks. After §6, it adds a more explicit and deterministic text-cache contract that should keep shell and Win32 redraw paths cleaner and cheaper.

## Unit Tests

> Wire into `test_runner_init()` via `test_register_text_font()` -- register in `src/kernel/test/test_runner.c`.
> This TODO likely needs a new `TEST_CAT_DESKTOP` or `TEST_CAT_GFX` category because the current categories do not cover reusable text and font infrastructure cleanly.

- [ ] Create `src/kernel/test/test_text_font.c` with:
  - `font_mgr_list()` returns the expected built-in families and default stacks
  - fallback resolution returns a usable face for a mixed-script sample string
  - `text_layout_measure()` returns stable width and line counts for wrapped and bidi samples
  - caret hit-testing and selection-rect mapping return expected indices and ranges
  - run-cache counters show a hit on the second identical draw
- [ ] Register in `test_runner_init()`: `test_register_text_font()`
- [ ] Commit: `"test: add text and font foundation test suite"`

## Verification

- [ ] `bash scripts/build.sh clean` -> `tail -1 build/build.log` -> `=== BUILD OK ===`
- [ ] Serial shows `"FONT: catalog reload"` and `"FONT: fallback face="` during catalog and fallback tests
- [ ] Serial shows `"TEXT: layout runs="` and `"TEXT: run cache hit="` during layout and cache tests
- [ ] `ChooseFontA` or the font picker dialog sees the same family list reported by the catalog
- [ ] Text/font foundation tests pass via the new graphics/desktop test category
- [ ] Verify on: QEMU WHPX (2 CPUs), QEMU TCG, VirtualBox, bare metal
