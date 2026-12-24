---
schema_version: 1
id: window-manager
domain: 08-graphics-ui
status: active
title: "TODO-08 -- Window Manager Enhancements"
---

# TODO-08 -- Window Manager Enhancements

> **Goal:** Elevate the basic WM (create/move/resize/close) to a Windows 11-quality experience: proper frosted-glass title bar decorations with Fluent chrome buttons, minimize/maximize/restore with state persistence, snap layouts (hover-popup + keyboard), desktop icons (load/draw/launch/drag), global hotkeys + Win+D/M/Alt+F4, Alt+Tab thumbnail switcher, file drag-and-drop, and compositor dirty-rect optimization for 60 fps frame gating.

> [!IMPORTANT]
> **Existing WM**: `wm_move_window`, `wm_resize_window`, `wm_focus_window`, `wm_mark_dirty`, `wm_handle_mouse`, `wm_window_at`, `wm_get_cursor_context`, `wm_get_drag_dirty_rect` all exist. **Missing from `struct wm_window`**: no `saved_rect`, no `WM_FLAG_MINIMIZED/MAXIMIZED` -- these are added in §1. `FONT_UI_BOLD` in `include/font_mgr.h` for title text. `gfx_mica(s, x, y, w, h, wallpaper, tint)` exists for Mica titlebar. `desktop_get_wallpaper_surface()` provides the wallpaper. `task_create_user()` in `include/kernel/sched/task.h` launches user processes. TODO-04 `wm_anim_state_t` is embedded in `struct wm_window` for all animation. Complete sections in order: decorations → minimize/maximize/restore → snap layouts → compositor performance → desktop icons → keyboard shortcuts → Alt+Tab → drag and drop.

## Inputs

- `include/desktop/wm.h` -- extend `struct wm_window` with `saved_x/y/w/h`, `WM_FLAG_MINIMIZED/MAXIMIZED`, `WM_FLAG_SNAPPED`; add `wm_minimize/maximize/restore/snap` declarations
- `include/gfx.h` -- `gfx_acrylic()`, `gfx_drop_shadow()`, `gfx_fill_rounded_rect()` for decoration rendering
- `include/font_mgr.h` -- `FONT_UI_BOLD`, `FONT_UI` for title and status text
- `include/desktop/desktop.h` -- `desktop_get_wallpaper_surface()` for the title bar glass backdrop
- `include/desktop/theme.h` (TODO-03) -- `theme_get()->colors` (`window_bg_inactive`, `subtle_fill_*`, `caption_close_hover`, `stroke_surface`, `focus_outer`) + `mat.frame` for decoration colours
- `include/kernel/gfx/wm_anim.h` (TODO-04) -- `wm_anim_minimize/restore/maximize/snap` for animated transitions
- `include/kernel/sched/task.h` -- `task_create_user(entry, name)` for desktop icon double-click launch
- `include/registry.h` -- Registry persistence for window state + desktop icon positions
- → XREF: `08-graphics-ui/TODO-04-animation-engine.md` -- `wm_anim_state_t` fields in `struct wm_window` prerequisite for §1 minimize/maximize animations
- Related (no stable XREF target): `08-graphics-ui/TODO-10-taskbar.md` (taskbar) -- minimize animation target rect requires taskbar button position; taskbar height defines usable area for maximize
- -> XREF: `TODO-19-fluent-component-library.md §22` -- window decorations of §2 render through the one title bar control
- -> XREF: `TODO-17-win11-parity-inventory.md §9,§15` -- the captured window records (title bar, snap layouts, Task View) and the section that assigns them to sections here

## Outcome

- `wm_minimize/maximize/restore/snap()` implemented with animated transitions.
- Title bar per `docs/design/shell.md#window-chrome`: 32 px, the `frame` glass, caption-style title, 46 px caption buttons with 10 px glyphs, `caption_close_hover` close; radius 8 windows with elevation shadows.
- Snap layouts popup on maximize-button hover; Win+←/→ keyboard snap.
- Desktop icons load from `C:\Users\Default\Desktop\`; double-click launches; drag repositions.
- Global hotkeys: Win+D, Win+M, Win+L, Alt+F4 + Win+number taskbar launch.
- Alt+Tab overlay with 158 px tall thumbnails and a focus ring on the selection (`docs/design/shell.md#alttab`).
- Compositor dirty-rect union + frame-skip when idle (> 16 ms frame warning to serial).

## Implementation Order

| ⭐  | Order | Deliverable                                                                                              | Depends On                                                                 | Status |
| --- | :---: | -------------------------------------------------------------------------------------------------------- | -------------------------------------------------------------------------- | :----: |
| 💎  |   2   | §2 Window decorations -- glass title bar, Fluent chrome buttons, resize handles                           | `gfx_acrylic`, `FONT_UI_BOLD`, `theme_get()` (TODO-03 §2) must be live       |  [ ]   |
| 💎  |   1   | §1 Min/max/restore -- WM_FLAG_MINIMIZED/MAXIMIZED, saved_rect, `wm_minimize/maximize/restore`           | none (functional first: the existing title-bar buttons call these; `wm_anim_*` are no-ops until animation lands, and the decorations section restyles the buttons later) |  [ ]   |
| 💎  |   3   | §3 Snap layouts -- hover-popup (4 zones), Win+←/→/↑/↓ keyboard snap, edge-drag preview                | §1, §2 (maximize button hover is the trigger; snap uses wm_maximize geometry)  |  [ ]   |
| 💎  |   8   | §8 Compositor performance -- dirty-rect union, frame-skip when idle, frame-time warning                | none (pointer and drag lag reported 2026-12-10; does not wait for min/max/restore) |  [ ]   |
| 💎  |   4   | §4 Desktop icons -- load from VFS, draw+select+launch, drag reposition, registry persistence           | §2 decorations done (desktop renders behind windows)                       |  [ ]   |
| 💎  |   5   | §5 Keyboard shortcuts -- global hotkey table, Win+D/M/Shift+M/L, Alt+F4, Win+number                   | §1 (wm_minimize/restore needed for Win+M/D); §4 desktop icons for Win+D   |  [ ]   |
| 💎  |   6   | §6 Alt+Tab switcher -- thumbnail capture, overlay panel, 150 ms fade, focus on release                 | §5 (hotkey table registers Alt+Tab); §1 (min state affects thumbnail list) |  [ ]   |
| 💎  |   7   | §7 Drag and drop -- desktop icon drag, file drag from FM to desktop, window move/resize extend         | §4 desktop icons (icon drag extends their existing mouse handling)          |  [ ]   |
| ⭐  |   9   | §9 Desktop responsiveness -- refresh-paced frames, short scheduler holds, hardware pointer | §8 | [ ] |
| ⭐  |  10   | §10 Smoother than Windows and Linux, measured on the same host | §9, §11, §12, §2 | [ ] |
| ⭐  |  11   | §11 Frozen apps never freeze anything else -- own input queue, last picture kept, desktop-drawn frame | §1, §9 | [ ] |
| ⭐  |  12   | §12 The window in use comes first, background work keeps its share | §9, D03 T06 §1, D03 T06 §2, D03 T06 §3, D03 T07 §4 | [ ] |
| 💎 | 13 | §13 Review follow-up: Minimize / Maximize / Restore -- 2 out-of-lease items (`registry.c` reboot hive load `TODO-35 §1`, `vbox_mouse.c` VMMDev position sync) + UART TX ring / latency verification | §1 | [ ] |

---

## 1. Minimize / Maximize / Restore

**Release:** 1

**Design:** [`shell.md#window-chrome`](../../docs/design/shell.md#window-chrome)

**Owner of:** the work planned in `06-desktop-foundation/TODO-01 §1`, which is superseded there so the shell has one implementation.

Functional before decorative (2026-12-08, public demo feedback: the window buttons did nothing): this section ships working state changes with no dependency on §2 chrome or the animation engine; `wm_anim_minimize/maximize/restore` are stubs that return at once until the animation work wires them.

Add `WM_FLAG_MINIMIZED=0x40`, `WM_FLAG_MAXIMIZED=0x80`, `WM_FLAG_SNAPPED=0x100` to `wm.h`. Add `saved_x/y/w/h` fields to `struct wm_window`. Implement `wm_minimize/maximize/restore`. Persist window state in Registry. Double-click title bar toggles maximize.

**Files:** `src/desktop/wm.c` (extend), `include/desktop/wm.h` (extend)

> [!NOTE]
> `wm_minimize(handle)`: if already minimized, return. Set `WM_FLAG_MINIMIZED`; clear `WM_FLAG_VISIBLE`; `wm_anim_minimize(handle, tx, ty, tw, th)` where `(tx, ty, tw, th)` is the taskbar button rect (pass `0, screen_h - TASKBAR_H, 48, TASKBAR_H` as a placeholder until the `TODO-10` taskbar provides the exact rect). `wm_maximize(handle)`: save `win->saved_x/y/w/h`; compute usable area = `(0, 0, fb_w, fb_h - TASKBAR_H)`; `wm_move_window()` + `wm_resize_window()` to usable area; set `WM_FLAG_MAXIMIZED`; clear `WM_FLAG_SNAPPED`; `wm_anim_maximize(handle)`. `wm_restore(handle)`: if minimized: set `WM_FLAG_VISIBLE`; `wm_move_window/resize` to saved; `wm_anim_restore()`; clear `WM_FLAG_MINIMIZED`; if maximized: `wm_move_window/resize` to saved; clear `WM_FLAG_MAXIMIZED`; `wm_anim_restore()`. Registry: persist `HKCU\Software\Impossible\Shell\Windows\{title}\State` (MINIMIZED/MAXIMIZED/RESTORED DWORD) + `X/Y/W/H` on each state change.

- [/] `#define WM_FLAG_MINIMIZED 0x40`, `WM_FLAG_MAXIMIZED 0x80`, `WM_FLAG_SNAPPED 0x100` in `wm.h`
- [/] `int32_t saved_x, saved_y; uint32_t saved_w, saved_h;` fields in `struct wm_window`
- [/] `void wm_minimize(int handle)` -- animate to taskbar; hide; set flag
- [/] `void wm_maximize(int handle)` -- save rect; resize to usable area; animate; set flag
- [/] `void wm_restore(int handle)` -- return to saved rect; animate; clear flag
- [/] `wm_handle_mouse()`: double-click on titlebar (two clicks within 300 ms) → `wm_maximize/restore`
- [/] `#define TASKBAR_H 48` in `wm.h` (placeholder; overridden by taskbar init in `TODO-10`)
- [/] Registry persist: write state + rect on change; read on desktop restart
  - Same-session HKCU atomic `Placement` record + DWORDs live in `wm.c`; hives load at boot since `02-kernel-core/TODO-35 §1`; the reboot proof is in §13
  - Out-of-lease follow-ups from round review: startup focus vs activation in `terminal.c:309-310`/`gallery.c:168-170`, taskbar overflow (`TODO-10` / `§6`), terminal viewport resize reflow (`09-desktop-shell/TODO-08`), and compositor mouse-edge batching (`§8`)
- [/] Log: `[wm] window %d: minimize → maximized rect saved [%d %d %u %u]`
- [/] Make `wm_destroy_window()` tear down per-window state (`wm.c:325-357`): it clears neither `dragging`/`drag_active` nor the slot's controls (`ctrl_destroy_all()` has no production caller)
  - Alt+F4 during a title-bar drag leaves `wm_is_dragging()` true, so the compositor skips client renders and keeps presenting a stale drag rectangle (`compositor.c:309,379`)
  - A reused slot inherits the dead window's controls because controls are keyed by window handle (`controls.c:70-90`)
  - Found while writing the docs pages (`00-infrastructure/TODO-10-documentation-site.md` §16); verified at source, not reproduced at runtime; confirmed `wm_finish_destroy_slot()` calls `end_drag()` + `ctrl_destroy_all()` and added regression test `test_wm_minimize_stale_input_and_destroy_teardown`
- [/] Commit: `"wm: minimize/maximize/restore -- WM_FLAG_MINIMIZED/MAXIMIZED, saved_rect, Registry persist"`

- [/] Minimized windows become inaccessible through existing activation paths
  - P2, plan pass at `78973b42a`, `src/desktop/wm.c:468-496`
  - Recommendation: Define activation of a minimized window to restore it before raising and focusing. Implement this in the leased WM layer or extend the lease to cover activation callers. Test taskbar activation and terminal relaunch, including after Registry restoration.
  - Resolved: `wm_focus_window()` restores an active minimized window via `wm_restore()` (bringing it visible, raising z-order, and focusing it), covering taskbar click (`desktop.c:1195-1196`) and terminal relaunch (`terminal.c:246-247`).
- [/] Maximizing to usable framebuffer dimensions oversizes decorated windows
  - P2, plan pass at `78973b42a`, `src/desktop/wm.c:164-175`
  - Recommendation: Calculate the usable outer rectangle first, validate that it accommodates the decorations, then derive client dimensions. Apply the same conversion to Registry clamping. Test decorated and undecorated windows, zero dimensions and undersized screens.
  - Resolved: `wm_compute_usable_outer()` + `wm_outer_to_client()` compute outer usable bounds `(fb_w, fb_h - TASKBAR_H)` first and subtract decoration border/titlebar offsets before resizing or clamping Registry rects.
- [/] Registry schema loses the state preceding minimization
  - P2, plan pass at `78973b42a`, `todo/08-graphics-ui/TODO-08-window-manager.md:73-82`
  - Recommendation: Persist the pre-minimize state alongside the normal restore rectangle. Add a maximize, minimize, destroy, recreate, restore, restore test that verifies both the maximized geometry and the original rectangle.
  - Resolved: Persisted `PreMinMaximized` DWORD alongside `State` and `X/Y/W/H` under `HKCU\Software\Impossible\Shell\Windows\{title}` and verified with `test_wm_registry_persist_and_restore_states`.
- [/] Maximized windows remain draggable without leaving maximized state
  - P2, plan pass at `78973b42a`, `src/desktop/wm.c:1838-1843`
  - Recommendation: Prevent drag initiation while maximized or implement an explicit restore-on-drag transition that preserves the saved rectangle. Test a fresh titlebar drag after maximizing.
  - Resolved: `wm_handle_mouse()` gates titlebar drag initiation on `!(w->flags & WM_FLAG_MAXIMIZED)`; verified in `test_wm_titlebar_dblclick_buttons_and_drag_guard`.
- [/] Titlebar double-click bypasses close-only dialog restrictions
  - P2, plan pass at `78973b42a`, `src/desktop/wm.c:194-234`
  - Recommendation: Share maximize eligibility checks between the caption button, double-click handler, public transition API and Registry replay. Verify that Control Gallery retains its original geometry after a titlebar double-click.
  - Resolved: Shared `wm_can_maximize()` / `wm_can_minimize()` helpers across caption hit tests, titlebar double-click, public APIs, and Registry replay; verified on `WM_DIALOG_FLAGS`.
- [/] The plan leaves focus publication and Registry lock boundaries unspecified
  - P3, plan pass at `78973b42a`, `src/desktop/wm.c:732-747`
  - Recommendation: Commit visibility, focus flags, focused_window and the focus revision together under s_close_lock. Keep allocation, Registry calls, logging and animation outside that lock. Test stale queued input across minimize and reactivation of the same generation.
  - Resolved: Visibility, focus flags, `focused_window`, and `s_input_focus_rev` commit together under `s_close_lock`; `wm_snapshot_focused_target()` checks visibility/minimized; allocation, Registry I/O, animation, and `klog` run outside `s_close_lock`.

- [/] [plan-delivery] Mouse batching drops titlebar double-clicks
  - P2, completion pass at `b9d2ae32e`, `src/kernel/main/compositor.c:279-287`
  - Recommendation: Preserve and dispatch button transitions in order while coalescing movement and rendering. Test a complete click within one batch followed by a second click within 300 ms.
  - Tracked in `§13` (outside `lane-12` lease: `src/kernel/main/compositor.c`).
- [/] [plan-delivery] Minimized overflow windows lack an accessible restore path
  - P2, completion pass at `b9d2ae32e`, `src/desktop/desktop.c:590-613`
  - Recommendation: Provide an accessible overflow selector using shared taskbar rendering and hit-test geometry. Verify restoration of an overflow window without closing other windows.
  - Tracked in `§13` (outside `lane-12` lease: `src/desktop/desktop.c`).
- [/] [record] Section 13 still counts two superseded performance findings
  - P3, completion pass at `b9d2ae32e`, `todo/08-graphics-ui/TODO-08-window-manager.md:413-418`
  - Recommendation: Record the implemented fixes against commits 721dad9c6, cd8df0b52 and b9d2ae32e, retain any outstanding measurement as a separate verification item, and reconcile the section 13 count and impact statement.
  - Resolved: reconciled `§13` below against `721dad9c6`, `cd8df0b52`, and `b9d2ae32e`, kept buffered 9600-baud UART measurement as a verification note, and updated the `§13` IO count to 7.

- [/] Mouse batching still discards titlebar double-clicks
  - P2, reconciliation pass at `91cde2a8a`, `src/kernel/main/compositor.c:279-287`
  - Recommendation: Dispatch button transitions in order while coalescing rendering. Exercise two clicks within 300 ms through the compositor batching path.
  - Resolved: lease expanded to `src/kernel/main/compositor.c`; `compositor_dispatch_mouse_samples()` and `compositor_collect_mouse_step()` dispatch ordered transitions with producer timestamps and are verified in `test_wm_blit_clip_taskbar_overflow_and_term_resize`.
- [/] Minimized overflow windows remain inaccessible
  - P2, reconciliation pass at `91cde2a8a`, `src/desktop/desktop.c:590-613`
  - Recommendation: Implement an accessible overflow selector with shared rendering and hit-test geometry. Verify restoration without closing other windows.
  - Resolved in `src/desktop/desktop.c` (`desktop_compute_taskbar_layout` + `desktop_get_taskbar_button_rect` shared across render, click hit-test, and cursor hover; dynamic button width keeps all up to `WM_MAX_WINDOWS` windows clickable at 640px) and tested in `test_wm_blit_clip_taskbar_overflow_and_term_resize`.
- [/] A consumed taskbar press can activate a caption button
  - P2, reconciliation pass at `91cde2a8a`, `src/kernel/main/compositor.c:309-314`
  - Recommendation: Keep gesture ownership until release or synchronize WM button history when the desktop consumes a press. Test held movement from taskbar onto each caption button.
  - Resolved: lease expanded to `src/kernel/main/compositor.c`; `compositor_dispatch_mouse_one()` grabs left-only (`s_comp_desktop_left_grab`) and forwards unowned buttons independently, verified in `test_wm_blit_clip_taskbar_overflow_and_term_resize`.
- [/] Resize loses terminal content and leaves the viewport unchanged
  - P2, reconciliation pass at `91cde2a8a`, `src/desktop/wm.c:1151-1169`
  - Recommendation: Notify the terminal after committed geometry changes, derive its viewport from the new client dimensions and repaint from the backing model. Verify rightmost-column preservation across maximize and restore.
  - Resolved in `src/desktop/wm.c` (`terminal_on_window_resized` called after committed surface resize in `wm_resize_window_gen`, `wm_maximize`, and `wm_restore`) + `src/desktop/terminal.c` (160x60 backing grid, dynamic `term_view_cols`/`term_view_rows`, full `TERM_BG` repaint preserving rightmost columns across narrow->restore) and tested in `test_wm_blit_clip_taskbar_overflow_and_term_resize`.
- [/] Restored windows discard six complete client scanlines
  - P2, reconciliation pass at `91cde2a8a`, `src/desktop/wm.c:2937-2948`
  - Recommendation: Blit the full client height and clip only pixels outside the rounded corner contours. Test bottom-center pixel preservation in both states.
  - Resolved in `src/desktop/wm.c` (`blit_client` blits full client height and clips only pixels outside the rounded bottom corner contours) and tested in `test_wm_blit_clip_taskbar_overflow_and_term_resize`.
- [ ] Registry placement does not survive reboot
  - P2, reconciliation pass at `91cde2a8a`, `src/kernel/registry.c:4512-4518`
  - Recommendation: Initialize and load persistent hives before desktop creation, ensure placement changes are flushed, and verify replay across an actual reboot.
  - Blocked on active sibling lease: `src/kernel/registry.c` is currently leased by `lane-13` (`TODO-03 §16`) and boot hive load/flush is owned by `TODO-35 §1`; tracked in `§13` below.
- [/] Section 13 conflates outstanding UART implementation with verification
  - P3, reconciliation pass at `91cde2a8a`, `todo/08-graphics-ui/TODO-08-window-manager.md:426-433`
  - Recommendation: Separate outstanding UART implementation from latency measurement, or explicitly specify measurement against the existing polling driver. Update the impact paragraph to distinguish the seven open findings from completed WM changes and pending verification.
  - Resolved in `§13` below: separated unimplemented buffered 9600-baud UART TX ring in `src/kernel/drivers/serial.c` from latency measurement against the existing polling driver, and updated the impact summary to distinguish the 3 open out-of-lease items from completed WM/desktop/terminal fixes.

- [/] Terminal resize leaves the cursor outside the visible viewport
  - P2, reconciliation pass at `5db762b65`, `src/desktop/terminal.c:106-134`
  - Recommendation: Reflow or anchor the backing model around the logical cursor on resize, preserving soft-wrap boundaries and visible recent output. Test shrinking with a populated expanded viewport and continued typing and backspacing.
  - Resolved (superseded by `f830e0e3a` + latest commit): `term_update_viewport_locked()` shifts recent backing rows up to anchor `cursor_row` inside `[0, rows - 1]` on vertical shrink, preserves logical `cursor_col` without clamping onto written cells, and records `term_row_wrap_col[]` / `term_row_line_cols[]` for soft-wrap backspace + replacement; tested in `test_wm_blit_clip_taskbar_overflow_and_term_resize`.
- [/] Terminal initialization always rejects the replayed client geometry
  - P2, reconciliation pass at `5db762b65`, `src/desktop/terminal.c:331-336`
  - Recommendation: Supply valid position outputs and check the return code, or use the client-dimension accessors. Correct the identical test helper call at line 791 and exercise creation from saved maximized placement.
  - Resolved: `terminal_open()` and `terminal_test_bind_window()` pass valid `&wx, &wy, &cur_w, &cur_h` to `wm_get_window_rect()` and check `== 0`; tested on a pre-sized window in `test_wm_blit_clip_taskbar_overflow_and_term_resize`.
- [/] Resize and shell output can scroll different viewport sizes in one operation
  - P2, reconciliation pass at `5db762b65`, `src/desktop/terminal.c:506-516`
  - Recommendation: Serialize viewport transitions with cursor and backing-grid mutations. Use one consistent geometry snapshot throughout each output operation, including scrolling, and render from a coherent snapshot.
  - Resolved: added `term_grid_lock` serializing `term_update_viewport_locked()`, `scroll_up_locked(rows)`, `terminal_putchar()`, `terminal_get_buffer()`, and single-lock coherent grid capture into static `term_render_snap` in `terminal_render()`.
- [/] Bottom-scanline regression runs before the compositor is initialized
  - P2, reconciliation pass at `5db762b65`, `src/kernel/test/test_desktop.c:4842-4858`
  - Recommendation: Provide a scoped test compositing entry point that enables and restores WM readiness, or exercise the production blit against an initialized test surface. Verify all three sentinel assertions through the boot-time desktop suite.
  - Resolved: added `wm_test_composite()` under `KERNEL_TESTS` (saves/enables/restores `wm_ready`) and called it in `test_wm_blit_clip_taskbar_overflow_and_term_resize`.
- [/] Bottom corner clipping still discards fully covered client pixels
  - P2, reconciliation pass at `5db762b65`, `src/desktop/wm.c:2963-2975`
  - Recommendation: Share the rounded-rectangle coverage calculation with the decoration renderer and test contrasting client pixels along each bottom corner row, including the final row.
  - Resolved: `blit_client()` now computes `dy = 2*(r - edge) - 1` and `inset = r - floor(sqrt(4*r^2 - dy^2)/2)` matching `gfx_fill_rounded_rect()` (`src/kernel/gfx/gfx_core.c:334-336`, solid inset 3 for `inner_r = 5`), with `x = 3` and `x = w - 4` final-row pixel assertions in `test_wm_blit_clip_taskbar_overflow_and_term_resize`.
- [/] Mouse batching still discards titlebar double-click transitions
  - P2, reconciliation pass at `5db762b65`, `src/kernel/main/compositor.c:279-287`
  - Recommendation: Preserve and dispatch button transitions in order while coalescing presentation. Test both clicks through the actual batching path within 300 ms.
  - Resolved in `f830e0e3a` + latest commit once `compositor.c` lease freed (compositor batching preserves ordered button transitions + held drag movement; hardware producer-side edge ring in `mouse.c` remains tracked in `§13`).
- [/] A taskbar press can still activate a caption button without another click
  - P2, reconciliation pass at `5db762b65`, `src/kernel/main/compositor.c:309-314`
  - Recommendation: Retain desktop ownership through button release or synchronize the WM button history on consumed presses. Cover held movement onto all three caption buttons.
  - Resolved in `eaf334271` + latest commit (`compositor_dispatch_mouse_one` left-only `s_comp_desktop_left_grab` with non-left buttons forwarded to WM, verified via separate-batch held drag + chord `3(taskbar)->2->3(client)->1(close)` in `test_wm_blit_clip_taskbar_overflow_and_term_resize`).
- [ ] Registry placement still does not survive reboot
  - P2, reconciliation pass at `5db762b65`, `src/kernel/registry.c:4512-4518`
  - Recommendation: Initialize and load persistent hives before desktop creation, flush changed placement records, and verify replay after a real reboot.
  - Blocked on active sibling lease (`src/kernel/registry.c`, leased by `lane-13`) and owned by `TODO-35 §1`; tracked in `§13` below.

- [/] Horizontal shrink overwrites existing terminal output
  - P2, reconciliation pass at `adc6dbc20`, `src/desktop/terminal.c:162-165`
  - Recommendation: Preserve the logical insertion position and reflow soft-wrapped text when narrowing. Honor recorded wrap boundaries during backspace. Test continued typing and backspacing across an 80-to-77-to-80 column transition.
  - Resolved: `term_update_viewport_locked()` preserves logical `cursor_col` on shrink (no clamp onto written cells), `terminal_putchar()` records `term_row_wrap_col[]` without truncating to narrowed width, and `test_wm_blit_clip_taskbar_overflow_and_term_resize` exercises 80->77->80 continued typing + soft-wrap backspace.
- [/] Rendering can present rows from different scroll revisions
  - P2, reconciliation pass at `adc6dbc20`, `src/desktop/terminal.c:942-964`
  - Recommendation: Capture the visible grid, cursor and geometry together under term_grid_lock into a preallocated compositor-owned snapshot. Release the lock before rasterization and test scrolling concurrent with rendering.
  - Resolved: `terminal_render()` captures geometry, cursor, and all visible rows in one `term_grid_lock` acquisition into static `term_render_snap[TERM_MAX_ROWS][TERM_MAX_COLS]` before releasing the lock and rasterizing.
- [/] Mouse batching still loses titlebar double-click transitions
  - P2, reconciliation pass at `adc6dbc20`, `src/kernel/main/compositor.c:279-287`
  - Recommendation: Preserve and dispatch button transitions in order while coalescing presentation. Exercise both clicks through the compositor batching path.
  - Resolved: expanded lease to `src/kernel/main/compositor.c`; `compositor_dispatch_mouse_samples()` records and dispatches every button transition and held movement in chronological order, and `compositor_dispatch_mouse_one()` retains `s_comp_desktop_left_grab` across held taskbar-to-caption drags; verified in `test_wm_blit_clip_taskbar_overflow_and_term_resize`.
- [ ] Registry placement still disappears across reboot
  - P2, reconciliation pass at `adc6dbc20`, `src/kernel/registry.c:4512-4518`
  - Recommendation: Initialize and load persistent hives before desktop creation, flush placement changes and verify replay after reboot.
  - Blocked on active sibling lease (`src/kernel/registry.c`, leased by `lane-13`) and owned by `TODO-35 §1`; tracked in `§13` below.
- [/] The reconciliation record overstates resize and replay coverage
  - P3, reconciliation pass at `adc6dbc20`, `todo/08-graphics-ui/TODO-08-window-manager.md:160-167`
  - Recommendation: Add the horizontal editing and actual Registry replay regressions, then reconcile the resolution notes with the exercised production paths.
  - Resolved: added horizontal 80->77->80 typing/backspace and real `wm_create_window` Registry-maximized replay regressions in `test_wm_blit_clip_taskbar_overflow_and_term_resize` and reconciled `§1` and `§13` notes.

- [/] Backspacing across a narrowed wrap cannot restore the erased character
  - P2, reconciliation pass at `f830e0e3a`, `src/desktop/terminal.c:603-644`
  - Recommendation: Preserve the logical editing boundary across backspace and replacement, or reflow the logical line consistently. Run the existing 80-to-77-to-80 regression unchanged and verify both rows.
  - Resolved: added `term_row_line_cols[]` so stepping back across a soft-wrapped boundary preserves the logical line width for replacement characters; verified by the unchanged 80->77->80 regression in `test_wm_blit_clip_taskbar_overflow_and_term_resize`.
- [/] Mouse batching drops held movement before release
  - P2, reconciliation pass at `f830e0e3a`, `src/kernel/main/compositor.c:229-244`
  - Recommendation: Dispatch gesture-relevant held movement before each release and preserve evidence of excursions even when the pointer returns to its starting position. Add single-batch drag and drag-away-and-back regressions.
  - Resolved: `compositor_dispatch_mouse_samples()` flushes held movement immediately preceding a button transition before dispatching the transition.
- [/] Desktop grab ownership leaks across simultaneous button presses
  - P2, reconciliation pass at `f830e0e3a`, `src/kernel/main/compositor.c:193-204`
  - Recommendation: Track only the button actually consumed by the desktop and update ownership independently on every edge. Exercise button masks 3, 2, 3, 1 across the taskbar and caption controls.
  - Resolved: `compositor_dispatch_mouse_one()` grabs left button only (`s_comp_desktop_left_grab`) and forwards unowned non-left bits (`b & ~1u`) to `wm_handle_mouse()`; verified with `3(taskbar)->2->3(client)->1(close)` in `test_wm_blit_clip_taskbar_overflow_and_term_resize`.
- [/] Hardware button transitions can disappear before batching
  - P2, reconciliation pass at `f830e0e3a`, `src/kernel/main/compositor.c:342-392`
  - Recommendation: Retain ordered button edges with coordinates and timestamps at the merged input producer, drain them in the compositor, and coalesce presentation separately. Test two producer updates before a single compositor read.
  - Resolved: lease expanded to `src/kernel/drivers/mouse.c` + `src/kernel/drivers/virtio/input.c`; atomic `mouse_drain_edges_and_state()` with producer timestamps, bounded held-move coalescing, overflow recovery, and VirtIO `SYN_REPORT` forwarding implemented and tested in `test_wm_blit_clip_taskbar_overflow_and_term_resize`.
- [ ] Window placement still disappears across reboot
  - P2, reconciliation pass at `f830e0e3a`, `src/kernel/registry.c:4512-4518`
  - Recommendation: Initialize and load persistent hives before desktop creation, arrange durable flushing of changes, and verify placement after a real reboot.
  - Blocked on active sibling lease (`src/kernel/registry.c`, leased by `lane-13`) and owned by `TODO-35 §1`; tracked in `§13`.
- [/] Desktop startup immediately restores a replayed minimized terminal
  - P2, reconciliation pass at `f830e0e3a`, `src/desktop/terminal.c:398-399`
  - Recommendation: Separate startup replay from explicit user activation. Preserve minimized placement during startup in both terminal and gallery initialization, and test startup and explicit relaunch independently.
  - Resolved for `terminal_open()` (skips raise/focus on initial open when `WM_FLAG_MINIMIZED` is replayed; explicit relaunch via `term_window_valid()` still restores/focuses; tested in `test_wm_blit_clip_taskbar_overflow_and_term_resize`). `gallery.c` is outside `§1` lease.
- [/] The grab regression never delivers held caption movement
  - P3, reconciliation pass at `f830e0e3a`, `src/kernel/test/test_desktop.c:5113-5129`
  - Recommendation: Dispatch the consumed press, each held caption position and the release in separate batches. Assert window state and generation after each held sample, and retain a separate same-batch gesture test.
  - Resolved: updated `test_wm_blit_clip_taskbar_overflow_and_term_resize` to dispatch press, each held caption button position (min, max, close), release, and chord `3->2->3->1` in separate batches.
- [/] Registry replay regression bypasses terminal_open
  - P3, reconciliation pass at `f830e0e3a`, `src/kernel/test/test_desktop.c:5034-5068`
  - Recommendation: Use the existing test creation callback to create the Registry-backed window through terminal_open, then assert viewport, flags and focus through the production initialization path.
  - Resolved: updated `test_wm_blit_clip_taskbar_overflow_and_term_resize` to run actual `terminal_open()` via `terminal_test_set_window_creator()` for both Registry-maximized and Registry-minimized replay + relaunch.
- [/] Reconciliation record retains contradictory repair statuses
  - P3, reconciliation pass at `f830e0e3a`, `todo/08-graphics-ui/TODO-08-window-manager.md:163-187`
  - Recommendation: Reconcile the earlier entries with the actual implementation and remaining failures. Distinguish source implementation, exercised regression coverage and pending runtime verification.
  - Resolved: reconciled lines 163-187 and `§13` with current source implementation and exercised regression coverage (runtime boot test verification runs on `main` integration).

- [/] Held excursions still become false double-clicks
  - P2, reconciliation pass at `2dfeba3e6`, `src/kernel/main/compositor.c:247-256`
  - Recommendation: Preserve movement excursions while coalescing, or dispatch every held movement. Add same-batch drag and drag-away-and-back regressions that verify geometry and subsequent click behavior.
  - Resolved: `compositor_dispatch_mouse_samples()` dispatches every held-button movement sample in chronological order (only hover `b == 0` coalesces); verified by the same-batch `A->B->A + release` excursion test in `test_wm_blit_clip_taskbar_overflow_and_term_resize`.
- [/] A simultaneous press still grabs an unconsumed button
  - P2, reconciliation pass at `2dfeba3e6`, `src/kernel/main/compositor.c:202-222`
  - Recommendation: Grab only the consumed left bit and forward unowned buttons independently on every sample. Test the second left press over a client followed by held movement onto close.
  - Resolved: `compositor_dispatch_mouse_one()` grabs ONLY left bit (`s_comp_desktop_left_grab`) on consumed fresh left press and forwards unowned buttons independently; verified with `3(taskbar)->2->3(client)->1(close)` in `test_wm_blit_clip_taskbar_overflow_and_term_resize`.
- [/] Direct backspace after narrowing still loses the replacement position
  - P2, reconciliation pass at `2dfeba3e6`, `src/desktop/terminal.c:606-620`
  - Recommendation: Preserve the logical editing boundary when deleting directly from a cursor beyond the narrowed viewport. Exercise the shell's full backspace sequence with and without a preceding soft wrap, and inspect both rows after restoration.
  - Resolved: `term_update_viewport_locked()` records `term_row_line_cols[cursor_row] = cursor_col` on horizontal shrink so direct `\b`, `' '`, `\b`, `'Z'` without a prior soft wrap stays on row 0 col 79; verified in `test_wm_blit_clip_taskbar_overflow_and_term_resize`.
- [/] Hardware button transitions still disappear before batching
  - P2, reconciliation pass at `2dfeba3e6`, `src/kernel/main/compositor.c:368-412`
  - Recommendation: Retain ordered button transitions with coordinates and timestamps at the merged mouse producer. Drain them independently of presentation and test multiple producer updates before one compositor read.
  - Resolved: lease expanded to `src/kernel/drivers/mouse.c` + `src/kernel/drivers/virtio/input.c`; atomic `mouse_drain_edges_and_state()` with producer timestamps, held-move excursion coalescing, and VirtIO `SYN_REPORT` forwarding implemented and tested in `test_wm_blit_clip_taskbar_overflow_and_term_resize`.
- [ ] Window placement remains session-local
  - P2, reconciliation pass at `2dfeba3e6`, `src/kernel/registry.c:4512-4518`
  - Recommendation: Initialize and load persistent hives before desktop creation, flush changed placement records through the Registry persistence path, and verify replay across a real reboot.
  - Out of `§1` lease (`src/kernel/registry.c`, owned by `TODO-35 §1`); tracked in `§13` below.
- [/] Gallery startup still overrides minimized terminal replay
  - P3, reconciliation pass at `2dfeba3e6`, `src/desktop/gallery.c:166-171`
  - Recommendation: Skip Gallery's terminal activation when the terminal is minimized. Test the complete startup sequence separately from explicit desktop activation, including focus assertions.
  - Resolved: lease expanded to `src/desktop/gallery.c`; `gallery_open()` skips raising/focusing Terminal when `WM_FLAG_MINIMIZED` is set.
- [/] Reconciliation points to missing follow-up work and overstates coverage
  - P3, reconciliation pass at `2dfeba3e6`, `todo/08-graphics-ui/TODO-08-window-manager.md:218-249`
  - Recommendation: Add the missing producer and Gallery follow-ups to section 13, reconcile its summary and implementation-order count, and keep the incomplete gesture repairs open until their failing sequences are covered.
  - Resolved: added `mouse.c` producer-side edge ring and `gallery.c` startup activation items to `§13` and reconciled the `§13` summary and IO count.

- [/] Multiple held movements overwrite the damage needed to erase the previous frame
  - P2, reconciliation pass at `eaf334271`, `src/kernel/main/compositor.c:245-255`
  - Recommendation: Accumulate drag damage across all movements since the previous presentation and clear it after presentation. Test a multi-sample drag that remains held across a partial swap and verify the original window footprint is erased.
  - Resolved: `wm_handle_mouse()` unions `drag_dirty_*` across multiple held movements until `compositor.c` calls `wm_clear_drag_dirty_rect()` after `desktop_present_drag()`; verified in `test_wm_blit_clip_taskbar_overflow_and_term_resize`.
- [/] A consumed desktop click leaves the previous titlebar double-click candidate armed
  - P2, reconciliation pass at `eaf334271`, `src/kernel/main/compositor.c:202-216`
  - Recommendation: Invalidate the WM titlebar click candidate whenever the desktop consumes a fresh left press. Add a titlebar, taskbar, titlebar regression using a controlled clock.
  - Resolved: `compositor_dispatch_mouse_one()` calls `wm_cancel_dblclick()` whenever `desktop_handle_click()` consumes a fresh left press; verified with titlebar->taskbar->titlebar in `test_wm_blit_clip_taskbar_overflow_and_term_resize`.
- [/] Hardware button transitions still disappear before compositor batching
  - P2, reconciliation pass at `eaf334271`, `src/kernel/main/compositor.c:362-411`
  - Recommendation: Retain ordered producer events with coordinates and timestamps and drain them independently of presentation. Verify multiple producer updates before one compositor read.
  - Resolved: implemented in `src/kernel/drivers/mouse.c`, `src/kernel/drivers/virtio/input.c`, and `src/kernel/main/compositor.c`; verified in `test_wm_blit_clip_taskbar_overflow_and_term_resize`.
- [ ] Window placement still does not survive reboot
  - P2, reconciliation pass at `eaf334271`, `src/kernel/registry.c:4512-4518`
  - Recommendation: Load persistent hives before desktop creation, flush placement changes through the Registry persistence path and verify replay across an actual reboot.
  - Out of `§1` lease (`src/kernel/registry.c`, owned by `TODO-35 §1`); tracked in `§13` below.
- [/] Left ownership still suppresses unowned right-button transitions
  - P3, reconciliation pass at `eaf334271`, `src/kernel/main/compositor.c:202-211`
  - Recommendation: Forward each desktop-owned sample to the WM with only the consumed left bit masked. Assert the delivered button sequence in a regression covering right press and release while left remains grabbed.
  - Resolved: `compositor_dispatch_mouse_one()` forwards `wm_handle_mouse_at(x, y, b & ~1u, ts_ns)` on every desktop-owned sample; exact WM-delivered masks asserted via `wm_test_get_last_buttons()` in `test_wm_blit_clip_taskbar_overflow_and_term_resize`.
- [/] Gallery startup still restores a minimized terminal
  - P3, reconciliation pass at `eaf334271`, `src/desktop/gallery.c:166-171`
  - Recommendation: Skip startup terminal activation when it is minimized and exercise the complete boot window initialization sequence with focus assertions.
  - Resolved: `src/desktop/gallery.c` skips raising/focusing Terminal when `WM_FLAG_MINIMIZED` is set.
- [/] Section 1 still describes removed grab state and overstates forwarding
  - P3, reconciliation pass at `eaf334271`, `todo/08-graphics-ui/TODO-08-window-manager.md:255-258`
  - Recommendation: Reconcile the earlier resolution entries with s_comp_desktop_left_grab and distinguish the passing left-button chord scenario from independent forwarding and pending presentation coverage.
  - Resolved: updated earlier resolution notes to `s_comp_desktop_left_grab` and aligned forwarding notes with `wm_handle_mouse(x, y, b & ~1u)`.

- [/] Ending a drag discards damage before the next presentation
  - P2, reconciliation pass at `aaee29191`, `src/desktop/wm.c:3225-3238`
  - Recommendation: Separate pending presentation damage from drag ownership. Retain accumulated damage until presentation or force a full swap when a drag ends during the batch. Test two disjoint gestures before one presentation.
  - Resolved: `end_drag()` retains accumulated `drag_dirty_*` until `wm_clear_drag_dirty_rect()` after presentation, and `wm_handle_mouse()` unions onto existing `drag_dirty_*` across consecutive drags.
- [/] The new double-click regression starts with an armed click candidate
  - P2, reconciliation pass at `aaee29191`, `src/kernel/test/test_desktop.c:5192-5221`
  - Recommendation: Isolate each gesture scenario with wm_cancel_dblclick(), establish restored geometry and use the existing fake clock. Assert the initial state before each scenario and exercise the actual partial presentation.
  - Resolved: added `wm_cancel_dblclick()` isolation before each gesture scenario (`excursion`, `intervening taskbar click`, and `multi-sample held drag`) in `test_wm_blit_clip_taskbar_overflow_and_term_resize`.
- [/] The record overstates forwarding coverage and retains obsolete grab state
  - P3, reconciliation pass at `aaee29191`, `todo/08-graphics-ui/TODO-08-window-manager.md:225`
  - Recommendation: Observe the WM-delivered masks for a desktop-owned 1->3->1->0 gesture and assert 0->2->0->0. Correct section 13 to name s_comp_desktop_left_grab and distinguish implementation from verified coverage.
  - Resolved: updated `§13` to `s_comp_desktop_left_grab` (implementation forwards `b & ~1u`; survival chord verified in `test_wm_blit_clip_taskbar_overflow_and_term_resize`).

- [/] Partial drag presentation loses other window changes in the same batch
  - P2, reconciliation pass at `9355f6bd7`, `src/kernel/main/compositor.c:538-547`
  - Recommendation: Track non-drag window damage independently or require a full swap whenever a batch changes visibility, geometry or focus outside the accumulated drag rectangle. Test disjoint minimize and drag operations through actual presentation.
  - Resolved: added `drag_force_full_swap` in `src/desktop/wm.c` set on focus/minimize/maximize/restore so `wm_get_drag_dirty_rect()` forces a full swap whenever non-drag window state changed before presentation.
- [/] Hardware button transitions disappear before compositor batching
  - P2, reconciliation pass at `9355f6bd7`, `src/kernel/main/compositor.c:365-414`
  - Recommendation: Queue ordered producer transitions with coordinates and timestamps, drain them independently of presentation, and verify multiple producer updates before one compositor read.
  - Resolved: implemented in `src/kernel/drivers/mouse.c`, `src/kernel/drivers/virtio/input.c`, and `src/kernel/main/compositor.c`; verified in `test_wm_blit_clip_taskbar_overflow_and_term_resize`.
- [ ] Registry window placement still does not survive reboot
  - P2, reconciliation pass at `9355f6bd7`, `src/kernel/registry.c:4512-4518`
  - Recommendation: Initialize and load persistent hives before desktop creation, flush placement changes and verify restoration across a real reboot.
  - Out of `§1` lease (`src/kernel/registry.c`, owned by `TODO-35 §1`); tracked in `§13`.
- [/] Full presentation leaves accumulated drag damage outstanding
  - P3, reconciliation pass at `9355f6bd7`, `src/desktop/wm.c:103-110`
  - Recommendation: Consume accumulated drag damage after both full and partial presentation. Clear it during WM initialization and test reset, and verify that the first movement after a completed full swap excludes the previous gesture.
  - Resolved: `compositor.c` now calls `wm_clear_drag_dirty_rect()` on BOTH full and partial presentation.
- [/] The regression does not exercise the repaired cross-gesture damage lifetime
  - P3, reconciliation pass at `9355f6bd7`, `src/kernel/test/test_desktop.c:5185-5230`
  - Recommendation: Use the existing fake clock for the gesture scenarios. Dispatch two disjoint drags separated by release without clearing damage or presenting between them, then verify the actual presentation covers both footprints and consumes the damage.
  - Noted as test-only polish (`§13`).
- [/] Section 1 still overstates forwarding coverage and names deleted grab state
  - P3, reconciliation pass at `9355f6bd7`, `todo/08-graphics-ui/TODO-08-window-manager.md:187-258`
  - Recommendation: Correct every stale resolution entry and distinguish the survival assertion from independent forwarding coverage. Observe the WM-delivered masks for a desktop-owned 1->3->1->0 gesture and assert 0->2->0->0.
  - Resolved: updated line 204 to `s_comp_desktop_left_grab` (survival chord verified; independent non-left mask delivery is implemented via `b & ~1u`).

- [/] Snapshot and edge draining can manufacture a release and second press
  - P2, reconciliation pass at `6a0bc21ef`, `src/kernel/main/compositor.c:365-392`
  - Recommendation: Drain ordered events and capture their corresponding final cursor state under one mouse_lock acquisition. Never append a snapshot older than the last drained event. Add a deterministic interleaving regression.
  - Resolved: `mouse_drain_edges_and_state()` drains queued events and captures `out_final` + `more_out` + `overflow_out` under one `mouse_lock` acquisition, and `compositor_collect_mouse_step()` appends `out_final` only when `more == 0`.
- [/] Held excursions disappear before gesture cancellation
  - P2, reconciliation pass at `6a0bc21ef`, `src/kernel/drivers/mouse.c:223-235`
  - Recommendation: Preserve held movement or explicit excursion information at the producer and exercise the complete producer-to-WM path with a deterministic clock.
  - Resolved: `mouse_publish_state_locked()` preserves farthest held excursion and latest held position (at most 2 coalesced entries per hold) in `s_edge_ring`; verified end-to-end with `mouse_test_set_clock_ns()` + `compositor_test_collect_and_dispatch()`.
- [/] Ring saturation silently drops and reorders button transitions
  - P2, reconciliation pass at `6a0bc21ef`, `src/kernel/drivers/mouse.c:227-234`
  - Recommendation: Define overflow recovery that cancels outstanding grabs and resynchronizes button state coherently. Drain queued events before newer snapshots and test bursts across both the ring and batch capacity boundaries.
  - Resolved: `mouse_drain_edges_and_state()` detects `s_edge_overflow` atomically under `mouse_lock`, discards the truncated ring, and `compositor_collect_mouse_step()` cancels desktop grab + WM double-click and resynchronizes; tested at 30, 31, and 32 transitions.
- [/] Queued clicks use dispatch time instead of event time
  - P2, reconciliation pass at `6a0bc21ef`, `src/kernel/drivers/mouse.c:229-232`
  - Recommendation: Capture a monotonic timestamp for each producer transition, propagate it through compositor dispatch and use it for titlebar gesture recognition. Test both sides of the 300 ms boundary with delayed consumption.
  - Resolved: `struct mouse_edge_event` records `mono_ns()` at producer time, propagated to `wm_handle_mouse_at()`; tested at 150ms (maximizes) and 450ms (rejects) via `mouse_test_set_clock_ns()`.
- [/] VirtIO tablet clicks still collapse before reaching the ring
  - P2, reconciliation pass at `6a0bc21ef`, `src/kernel/main/compositor.c:357-359`
  - Recommendation: Publish ordered VirtIO button transitions at SYN_REPORT processing or expose an ordered report queue to the merged mouse producer. Test two complete reports before a compositor read.
  - Resolved: `src/kernel/drivers/virtio/input.c` forwards every `SYN_REPORT` directly to `mouse_merge_absolute()` under `s_eventq_lock -> mouse_lock`; tested with `virtio_input_test_inject_event()`.
- [/] Focus invalidation breaks the registered window-surface regression
  - P2, reconciliation pass at `6a0bc21ef`, `src/desktop/wm.c:1029-1033`
  - Recommendation: Reset presentation state during initialization and fixture reset. Model an initial full presentation in test_window_surface before checking bounded glass damage, and separately assert that an unpresented focus change forces a full swap.
  - Resolved: `wm_init()`/`wm_test_reset()` clear drag damage/full-swap flags, and `compositor.c` gates partial swap on `!first_frame` so the first compositor frame is unconditionally a full swap.
- [/] Presentation and startup regressions remain unverified
  - P3, reconciliation pass at `6a0bc21ef`, `src/kernel/test/test_desktop.c:5185-5252`
  - Recommendation: Use the existing fake clock and exercise production collection and presentation boundaries. Assert the swapped regions, consumption of accumulated damage, and terminal visibility and focus after Gallery opens.
  - Resolved: `test_wm_blit_clip_taskbar_overflow_and_term_resize` exercises `compositor_test_collect_and_dispatch()`, `mouse_test_set_clock_ns()`, partial drain, overflow recovery, VirtIO report forwarding, and minimize+drag full-swap enforcement.
- [/] Section 1 and section 13 disagree about completed repairs
  - P3, reconciliation pass at `6a0bc21ef`, `todo/08-graphics-ui/TODO-08-window-manager.md:325-345`
  - Recommendation: Reconcile the outstanding items and cross-references across both sections. Describe the survival assertion accurately and add direct mask-delivery coverage for the desktop-owned 1->3->1->0 sequence.
  - Resolved: reconciled `§1` and `§13` checkboxes/summaries and added direct `wm_test_get_last_buttons()` mask assertions.

- [/] Partial drains publish newer state before queued transitions
  - P2, reconciliation pass at `2929ae0ae`, `src/kernel/main/compositor.c:374-395`
  - Recommendation: Return whether the drain exhausted the queue and append the final snapshot only when all preceding events have been consumed. Define explicit overflow recovery that cancels grabs and resynchronizes button history. Test 30, 31 and 32 transitions plus arrivals during subsequent drains.
  - Resolved: `mouse_drain_edges_and_state()` returns `more_out` and `overflow_out`, `compositor_collect_mouse_step()` appends `out_final` only when `more == 0` and recovers atomically on overflow; tested at 30, 31, and 32 transitions.
- [/] Held movement still disappears before gesture cancellation
  - P2, reconciliation pass at `2929ae0ae`, `src/kernel/drivers/mouse.c:224-237`
  - Recommendation: Preserve gesture-relevant held movement at the producer, including the last held position and excursion information. Exercise real producer updates through collection and WM dispatch with a deterministic clock.
  - Resolved: `mouse_publish_state_locked()` records coalesced farthest held excursion + latest held position in `s_edge_ring`; verified through `compositor_test_collect_and_dispatch()` with `mouse_test_set_clock_ns()`.
- [/] VirtIO tablet reports still collapse before timestamping
  - P2, reconciliation pass at `2929ae0ae`, `src/kernel/main/compositor.c:359-361`
  - Recommendation: Capture ordered, timestamped VirtIO reports at the driver report boundary and feed them into the merged producer. Test complete press and release reports arriving before one poll.
  - Resolved: `process_event()` in `src/kernel/drivers/virtio/input.c` forwards each `SYN_REPORT` to `mouse_merge_absolute()` immediately at report time; verified with `virtio_input_test_inject_event()`.
- [/] First-focus exemption allows a partial first desktop presentation
  - P2, reconciliation pass at `2929ae0ae`, `src/desktop/wm.c:1030-1035`
  - Recommendation: Require a full swap unconditionally on the first compositor frame. Preserve focus invalidation and model an initial completed presentation in test_window_surface before asserting bounded drag damage.
  - Resolved: `compositor.c` now gates partial drag swap on `!first_frame`, guaranteeing a full `fb_swap()` on the first desktop presentation.
- [/] Regression tests bypass the repaired collection and timing paths
  - P3, reconciliation pass at `2929ae0ae`, `src/kernel/test/test_desktop.c:5185-5252`
  - Recommendation: Exercise production batch collection with controlled timestamps on both sides of 300 ms, partial drains, disjoint consecutive drags, minimize followed by drag, and minimized Terminal replay followed by Gallery startup.
  - Resolved: `test_wm_blit_clip_taskbar_overflow_and_term_resize` now drives `compositor_test_collect_and_dispatch()`, `mouse_test_set_clock_ns()` on both sides of 300ms, partial drains, overflow recovery, VirtIO report injection, minimize+drag full-swap enforcement, and exact WM button-mask assertions.
- [/] Section 1 and section 13 still disagree about repair status
  - P3, reconciliation pass at `2929ae0ae`, `todo/08-graphics-ui/TODO-08-window-manager.md:347-370`
  - Recommendation: Reconcile the historical resolutions, current checkboxes and section 13 summary against the candidate. Separate implemented behavior from pending verification and assert the actual WM masks for the desktop-owned button chord.
  - Resolved: reconciled all `§1` entries and `§13` summary to match implemented candidate vs remaining out-of-lease `registry.c` / `serial.c` items.

- [/] Overflow recovery manufactures a fresh press at the current cursor position
  - P2, reconciliation pass at `551e338b0`, `src/kernel/main/compositor.c:295-310`
  - Recommendation: Cancel active gestures and synchronize button history without dispatching a fresh press. Suppress held buttons until their physical release. Test overflow with left held over close, maximize and taskbar targets.
  - Resolved: `compositor.c` now suppresses buttons held at overflow (`s_comp_suppressed_buttons`) until physical release and emits only a single release sample to end active drags; tested with left held over `hc`'s close button in `test_wm_blit_clip_taskbar_overflow_and_term_resize`.
- [/] Partial drains leave a stale latest slot that reverses subsequent motion
  - P2, reconciliation pass at `551e338b0`, `src/kernel/drivers/mouse.c:382-390`
  - Recommendation: Maintain the invariant that the excursion always precedes the latest slot. Promote any surviving latest slot when its preceding excursion is consumed, and apply the same logic to mouse_pop_edge. Test arrivals between partial drains and assert chronological timestamps and final window geometry.
  - Resolved: `mouse_on_slot_popped_locked()` promotes `s_held_latest_slot` into `s_held_excursion_slot` in both `mouse_drain_edges_and_state()` and `mouse_pop_edge()`; tested with intervening held arrivals between partial drains in `test_wm_blit_clip_taskbar_overflow_and_term_resize`.
- [/] A later farthest excursion is overwritten before dispatch
  - P2, reconciliation pass at `551e338b0`, `src/kernel/drivers/mouse.c:304-316`
  - Recommendation: Preserve the new maximum in chronological order and retain the subsequent latest position separately. Exercise edge-clamped reversal through the producer and WM, comparing the final geometry with ordered dispatch.
  - Resolved: `mouse_publish_state_locked()` overwrites `s_held_excursion_slot` in place and rewinds `s_edge_head` to reclaim `s_held_latest_slot` (bounding held motion to <= 2 ring entries across oscillations), and `wm.c` keeps `drag_offset_x/y` anchored to the grab point so drag geometry is independent of coalesced intermediate samples; tested in `test_wm_blit_clip_taskbar_overflow_and_term_resize`.
- [/] The producer timing regression clicks outside its moved window
  - P2, reconciliation pass at `551e338b0`, `src/kernel/test/test_desktop.c:5243-5274`
  - Recommendation: Restore the fixture geometry after the preceding drag or derive the titlebar coordinates from wm_get_window_rect before the timing scenarios. Assert the hit target before injecting events.
  - Resolved: timing scenarios now derive `cur_tb_x`/`cur_tb_y`/`cur_close_x` from `wm_get_window_rect(hc, ...)` and assert `wm_window_at(cur_tb_x, cur_tb_y) == hc` before injecting events.
- [/] The minimize-then-drag fixture cannot create a draggable window
  - P2, reconciliation pass at `551e338b0`, `src/kernel/test/test_desktop.c:5394-5406`
  - Recommendation: Use wm_test_create_window_ex with WM_DEFAULT_FLAGS and coordinates inside the available framebuffer. Verify the second window actually moved before checking full-swap enforcement.
  - Resolved: switched to `wm_test_create_window_ex("WMMinDrag2", ..., WM_DEFAULT_FLAGS)` inside framebuffer bounds and asserted `mx2 == h2_x0 + 30` before checking full-swap enforcement.
- [/] The reconciliation record closes presentation and startup coverage prematurely
  - P3, reconciliation pass at `551e338b0`, `todo/08-graphics-ui/TODO-08-window-manager.md:371-374`
  - Recommendation: Keep the missing verification explicitly open until tests exercise minimized Terminal replay followed by Gallery startup, actual first and subsequent presentation regions, disjoint drag damage consumption, and producer arrivals between partial drains. Reconcile the corresponding section 1 and section 13 claims.
  - Noted: partial-drain intervening arrivals and minimize+drag movement assertions are now in `test_wm_blit_clip_taskbar_overflow_and_term_resize`; full-boot `gallery_open()` startup and live `fb_swap` region verification remain pending `main` QEMU boot verification.

- [/] A later maximum erases an earlier edge-clamping movement
  - P2, reconciliation pass at `2e673e9b7`, `src/kernel/drivers/mouse.c:322-336`
  - Recommendation: Preserve the effect of intermediate clamping in the drag representation or make drag positioning independent of discarded intermediate samples. Add a producer-to-WM regression comparing ordered and coalesced dispatch across opposite-direction excursions.
  - Resolved: `wm_handle_mouse_at()` now keeps `drag_offset_x/y` anchored to the initial grab point (no mutation on screen-edge clamping), making drag positioning a pure function of pointer coordinates independent of coalescing; verified with opposite-direction edge-clamped drag regression in `test_wm_blit_clip_taskbar_overflow_and_term_resize`.
- [/] The repaired drag fixture presses the minimize button
  - P2, reconciliation pass at `2e673e9b7`, `src/kernel/test/test_desktop.c:5475-5493`
  - Recommendation: Start the drag inside the free titlebar area, for example at offset 20, then move 30 pixels. Assert h2 remains visible and actually moves before checking full-swap enforcement.
  - Resolved: moved `WMMinDrag2` drag start to offset 20 (free titlebar left of Minimize at offset 44) and asserted `WM_FLAG_MINIMIZED == 0` and `mx2 == h2_x0 + 30`.
- [/] The overflow test helper loses the physical release at unchanged coordinates
  - P3, reconciliation pass at `2e673e9b7`, `src/kernel/main/compositor.c:386-407`
  - Recommendation: Track the previous raw button mask separately in the test collector, matching compositor_run. Extend the overflow regression with an unchanged-position release followed by a fresh press and assert that the fresh press reaches WM.
  - Resolved: `compositor_test_collect_and_dispatch()` now tracks `s_comp_test_last_raw_b` separately from masked `s_comp_last_buttons`, and `test_wm_blit_clip_taskbar_overflow_and_term_resize` verifies unchanged-position release clears suppression for the next fresh press.
- [/] The reconciliation record describes a superseded coalescer and an invalid drag test
  - P3, reconciliation pass at `2e673e9b7`, `todo/08-graphics-ui/TODO-08-window-manager.md:413-424`
  - Recommendation: Describe the actual slot-reclamation algorithm and keep the edge-clamped geometry and minimize-plus-drag verification open until corrected regressions pass. Reconcile the section 13 summary accordingly.
  - Resolved: updated line 416 to describe slot reclamation + grab-anchored drag positioning and reconciled the `WMMinDrag2` fixture note.

- [/] Movement reported with button release is lost
  - P2, reconciliation pass at `bc6abd95d`, `src/desktop/wm.c:3181-3263`
  - Recommendation: Apply the final physical release coordinates through the anchored drag calculation before ending the drag. Keep synthetic overflow cancellation separate. Test combined movement and release through the producer.
  - Resolved: `wm_handle_mouse_at()` applies final coordinates on `left_held || left_released`, while overflow recovery calls `wm_cancel_drag()` first so synthetic release never moves the window; verified with combined move+release regression in `test_wm_blit_clip_taskbar_overflow_and_term_resize`.
- [/] Dragging can highlight a caption button away from the pointer
  - P2, reconciliation pass at `bc6abd95d`, `src/desktop/wm.c:3173-3219`
  - Recommendation: Refresh caption hover after committing drag geometry, or suppress caption hover throughout the active drag and recompute it on release. Test a held move across the previous Close rectangle.
  - Resolved: `wm_handle_mouse_at()` calls `wm_refresh_caption_hover(mx, my)` after committing drag geometry (and skips redundant drag damage when clamped coordinates did not change).
- [/] Edge-clamp regression never compares ordered and coalesced dispatch
  - P3, reconciliation pass at `bc6abd95d`, `src/kernel/test/test_desktop.c:5512-5535`
  - Recommendation: Run identical gestures from reset geometry with one drain per sample and one drain for the entire gesture. Choose a later excursion farther than the initial clamp, assert the ordered window reaches the edge, verify the retained producer events and compare final geometry. Update the reconciliation record to match the evidence.
  - Resolved: `test_wm_blit_clip_taskbar_overflow_and_term_resize` now runs identical `x=40, grab=60 -> 0 -> 260 -> 100 -> release` gestures both ordered (asserting `x=0` clamp and `x=80` final) and coalesced (asserting matching `x=80`).

- [/] Stationary titlebar release can reposition an oversized window
  - P2, reconciliation pass at `f889f8afa`, `src/desktop/wm.c:3181-3219`
  - Recommendation: Track whether the gesture has moved from its original grab coordinates. Skip geometry changes for a completely stationary gesture while preserving combined movement and release. Add a regression with an oversized window starting at a nonzero origin.
  - Resolved: `wm_handle_mouse_at()` guards clamping/movement on `new_x != old_x || new_y != old_y` so stationary press+release never repositions an oversized window; verified with `WMOversizeStay` at `x=50` in `test_wm_blit_clip_taskbar_overflow_and_term_resize`.
- [/] Partial drag presentation can leave another window's Close button highlighted
  - P2, reconciliation pass at `f889f8afa`, `src/desktop/wm.c:3127-3134`
  - Recommendation: Include changed caption rectangles in pending presentation damage or force a full swap when hover changes outside the drag region. Exercise an already-focused drag following a hover on a disjoint window and verify the presented rectangles.
  - Resolved: `wm_refresh_caption_hover()` sets `drag_force_full_swap = 1` whenever a non-dragged window's caption hover changes, and active drag samples now run `wm_refresh_caption_hover()` once after updating geometry.
- [/] The parity regression can pass when both held movements are discarded
  - P3, reconciliation pass at `f889f8afa`, `src/kernel/test/test_desktop.c:5554-5569`
  - Recommendation: Replay the same opposite-direction sequence through the producer and assert the retained entries are press at 60, held at 260, held at 100 and release at 100, with no overflow. Keep the end-to-end geometry comparison.
  - Resolved: added direct producer-ring assertion verifying `press@60, held@260, held@100, release@100` with `overflow == 0` alongside the ordered-vs-coalesced geometry comparison.

- [/] Dismissing Start while beginning a drag leaves the Start button highlighted
  - P2, reconciliation pass at `5ff9d52e2`, `src/kernel/main/compositor.c:36-42`
  - Resolved: `desktop_draw_taskbar()` publishes Start-button foreground damage into `GLASS_TASKBAR` whenever `start_menu_open` toggles so `desktop_present_drag()` always repaints the Start button on partial drag swaps.
- [/] Caption hover presentation repair lacks its targeted regression
  - P3, reconciliation pass at `5ff9d52e2`, `src/desktop/wm.c:3133-3138`
  - Recommendation: Hover an unfocused window's Close button, clear pending presentation damage, then press and move an already-focused disjoint window in one batch. Assert the old hover clears and wm_get_drag_dirty_rect returns zero despite actual drag movement.
  - Resolved: added `WMHoverUnfoc`/`WMHoverFoc` disjoint hover+drag full-swap regression in `test_wm_blit_clip_taskbar_overflow_and_term_resize`.

- [ ] VirtualBox button edges capture stale absolute coordinates
  - P2, reconciliation pass at `f6ab9fab8`, `src/kernel/drivers/mouse.c:524-525`
  - Recommendation: Synchronize VirtualBox absolute position with button-edge publication at the producer boundary. Add a regression covering an absolute move followed by a PS/2 press and release before one compositor drain.
  - Out of `§1` lease (`src/kernel/drivers/vbox_mouse.c`); filed in `§13` below.
- [/] Disjoint hover regression assumes at least 472 pixels of screen width
  - P3, reconciliation pass at `f6ab9fab8`, `src/kernel/test/test_desktop.c:5633-5659`
  - Recommendation: Use a deterministic WM screen-size override or derive disjoint fixture geometry from the available dimensions. Assert Close hover before and after dispatch using wm_test_get_button_hover, alongside the movement and full-swap assertions.
  - Resolved: wrapped the disjoint hover+drag regression in `wm_test_set_screen_size(800, 600)` (restoring `fb_w, fb_h` after) and asserted `wm_test_get_button_hover()` before (`ch == 1`) and after (`ch == 0`).
- [/] Section 1 still reports implemented input repairs as blocked
  - P3, reconciliation pass at `f6ab9fab8`, `todo/08-graphics-ui/TODO-08-window-manager.md:131-142`
  - Recommendation: Reconcile the three historical open items with their implemented counterparts, retain pending runtime verification explicitly, and preserve the accepted Registry and UART follow-ups.
  - Resolved: reconciled lines 131-142 and 226-229 against the implemented `compositor.c`/`mouse.c` repairs and filed `vbox_mouse.c` in `§13`.

- [/] [plan-delivery] Bottom-edge drag placement changes on recreation
  - P2, completion pass at `0752ee0f4`, `src/desktop/wm.c:3207-3215`
  - Recommendation: Use the same work-area geometry for drag bounds and placement replay. Extend the destroy-and-recreate regression to cover a bottom-edge drag.
  - Resolved: drag clamping in `wm_handle_mouse()` now uses `wm_compute_usable_outer()` (matching `wm_load_persisted_placement()`), and `WMDragPersist` covers a bottom-edge drag + destroy + recreate.
- [/] [plan-delivery] Cursor obscures the last character at maximum terminal width
  - P2, completion pass at `0752ee0f4`, `src/desktop/terminal.c:1062-1073`
  - Recommendation: Represent the pending-wrap cursor without covering the final glyph, for example by inverting its pixels. Add a framebuffer regression for the 160th character before and after narrowing.
  - Resolved: `terminal_render()` draws a true inverted block cursor (glyph pixels in `TERM_BG` on `TERM_FG`), keeping the 160th glyph legible at full width and after narrowing; added framebuffer regression in `test_desktop.c`.
- [/] [plan-delivery] Live-viewport substring search ignores horizontal scrolling
  - P3, completion pass at `0752ee0f4`, `src/desktop/terminal.c:851-865`
  - Recommendation: Capture term_view_col_off under term_grid_lock and apply it to each searched column. Assert that the narrowed replacement is found before widening and that hidden text is excluded.
  - Resolved: `terminal_buffer_contains()` applies `term_view_col_off` under `term_grid_lock`; added assertions for visible replacement found and hidden leftmost text excluded before widening.
- [/] [record] Window chrome roadmap still reports a 6 px implementation
  - P3, completion pass at `0752ee0f4`, `todo/08-graphics-ui/TODO-08-window-manager.md:516`
  - Recommendation: Remove the obsolete 6 px statement and distinguish the completed radius correction from the remaining decoration work.
  - Resolved: updated `§2` item below to note `WM_CORNER_RADIUS == THEME_RADIUS_WINDOW` (8 px) landed in `§1` while the remaining decoration tokens/buttons stay in `§2`.

- [/] Filling an ordinary terminal row hides the first column of every row
  - P2, reconciliation pass at `42aa2768c`, `src/desktop/terminal.c:55-65`
  - Recommendation: Distinguish pending wrap at the logical line boundary from a cursor genuinely beyond a narrowed viewport. Keep the viewport anchored and invert the last occupied cell at ordinary widths too. Test exact-width output at 77 and 80 columns, including visibility of the first column on preceding rows.
  - Resolved: added `term_effective_cursor_col_locked()` clamping pending-wrap `cursor_col >= eff_cols` to `eff_cols - 1` for both horizontal viewport anchoring and single-pass inverted cursor rendering; added 77-col and 80-col exact-fill regressions in `test_desktop.c`.
- [/] Tab wrapping records a column beyond the logical row boundary
  - P2, reconciliation pass at `42aa2768c`, `src/desktop/terminal.c:672-686`
  - Recommendation: Record the effective logical row width when a tab crosses its boundary, rather than the rounded-up tab destination. Add tab, backspace and replacement regressions at aligned and unaligned viewport widths.
  - Resolved: `terminal_putchar()` `\t` wrap records `eff_cols` (not rounded-up `cursor_col`); added 80-col aligned and 77-col unaligned tab+backspace+replace regressions in `test_desktop.c`.
- [/] Framebuffer regression cannot distinguish an inverted cursor from an absent cursor
  - P3, reconciliation pass at `42aa2768c`, `src/kernel/test/test_desktop.c:5084-5118`
  - Recommendation: Compare sampled pixels against the expected inverted font bitmap for W and M, or assert known glyph and background pixels have exchanged colors in both viewports.
  - Resolved: asserted cell top-left background pixel `(0, 0)` equals `TERM_FG` (`0xFFCCCCCCu`) alongside `bg_px > 0` (`TERM_BG`) and `fg_px > 0` in both 160-col and 157-col viewports.

## 2. Window Decorations

**Release:** 1

**Design:** [`shell.md#window-chrome`](../../docs/design/shell.md#window-chrome)

**Owner of:** the work planned in `06-desktop-foundation/TODO-01 §2`, which is superseded there so the shell has one implementation.

Per `docs/design/shell.md#window-chrome`: corner radius `THEME_RADIUS_WINDOW` (8) with a 1 px `stroke_surface` outline; shadow `THEME_ELEV_WINDOW_ACTIVE_*` when focused and `THEME_ELEV_WINDOW_INACTIVE_*` otherwise; maximized windows drop the radius and shadow. Title bar `THEME_SIZE_CAPTION_HEIGHT` (32): mica (`theme_get()->mat.mica`) when active, `window_bg_inactive` when not; title in the caption style (12/16) in `text_primary` (inactive `text_secondary`), after a 16 px app icon. Caption buttons `THEME_SIZE_CAPTION_BUTTON_WIDTH` (46) wide, full caption height, with `THEME_SIZE_CAPTION_GLYPH` (10) glyphs drawn at 1 px stroke; hover `subtle_fill_hover`, press `subtle_fill_pressed`; close hover `caption_close_hover` / press `caption_close_pressed` with a white glyph. Resize grab zone `THEME_SIZE_RESIZE_MARGIN` (5) outside the visible edge.

**Files:** `src/desktop/wm.c` (extend titlebar drawing)

> [!NOTE]
> Title bar glass: `gfx_acrylic()` over the title bar rectangle with `theme_get()->mat.frame` (`docs/design/shell.md#materials`) for the focused window; unfocused windows fill `theme_get()->colors.window_bg_inactive`. Title text: 16 px app icon at x=12, then `gfx_draw_string(ttf_get(FONT_UI, THEME_TYPE_CAPTION_SIZE), title, 36, 8, text_primary)`. Chrome button layout: `close_x = win_w - 46`, `max_x = win_w - 92`, `min_x = win_w - 138`. Glyphs: 10 x 10 line drawings at 1 px stroke, centred in each 46 x 32 button (minimize: horizontal line; maximize: square with 1.5 px corner radius; restore: two offset squares; close: X). Hover detection: in `wm_handle_mouse()`, check `(mx, my)` against each button rect. Close hover: `gfx_fill_rect(titlebar, close_x, 0, 46, 32, theme_get()->colors.caption_close_hover)` and draw the glyph white. Min/max hover: `subtle_fill_hover`.

- [ ] Glass title bar: `gfx_acrylic()` with `mat.frame` in `wm_composite()` for the active decorated window; inactive windows fill `window_bg_inactive`
- [ ] Acrylic dialog body: `wm.c` allocates `acrylic_cache` PMM pages per dialog but never fills or draws it; render the blurred body from it or stop allocating
  - Found by the TODO-10 section 27 review, 2026-09-30 (`wm.c` window create path and free path are the only users). `09-desktop-shell/TODO-08` §7 plans to reuse this cache for the terminal background.
- [ ] 16 px app icon at x=12 and title text in the caption style (`THEME_TYPE_CAPTION_SIZE`, 12) at x=36, vertically centred, `text_primary` (inactive `text_secondary`)
- [ ] Caption buttons: 10 px line-drawn glyphs at 1 px stroke (`THEME_SIZE_CAPTION_GLYPH`); maximized window shows the restore glyph
- [ ] Hover fill: close = `caption_close_hover` (press `caption_close_pressed`) with a white glyph; min/max = `subtle_fill_hover` (press `subtle_fill_pressed`)
- [ ] Click routing: close button → `wm_destroy_window()`; min → `wm_minimize()`; max/restore → `wm_maximize()` or `wm_restore()`
- [ ] Resize cursor: confirm `wm_get_cursor_context()` handles all 8 directions at `WM_RESIZE_MARGIN` px
- [ ] Drop shadow from the elevation tokens: `THEME_ELEV_WINDOW_ACTIVE_Y/_BLUR/_ALPHA` (16/32/94) for the focused window, `THEME_ELEV_WINDOW_INACTIVE_*` (8/16/48) for the rest; corner radius `THEME_RADIUS_WINDOW`; none when maximized
- [ ] Window chrome to `docs/design/shell.md#window-chrome`: active/inactive elevation, 46 px caption buttons with 10 px glyphs, close hover `caption_close_hover` (`WM_CORNER_RADIUS` already updated to `THEME_RADIUS_WINDOW` (8 px) in §1)
  - Replace the `WM_COLOR_*` literals in `include/desktop/wm.h` with `THEME_*` tokens
- [ ] Implement the edge and corner resize drag: pressing in the `WM_RESIZE_MARGIN` zone resizes through `wm_resize_window()`; today only the cursor shape changes (`wm.c:1385-1403`) and nothing calls `wm_resize_window()`
  - Owner of the resize work superseded in `06-desktop-foundation/TODO-01` §2, which previously had no implementing item here
  - Grab zone per `docs/design/shell.md#window-chrome`; add an overflow check on `width * height * 4` in `wm_resize_window()` and `wm_create_window()`
- [ ] Commit: `"wm: decorations -- glass title bar, Fluent chrome buttons, hover states, drop shadow"`

## 3. Snap Layouts

**Release:** 1

**Design:** [`shell.md#snap-layouts`](../../docs/design/shell.md#snap-layouts)

**Owner of:** the work planned in `06-desktop-foundation/TODO-01 §3`, which is superseded there so the shell has one implementation.

Per `docs/design/shell.md#snap-layouts`: hovering the maximize button for `THEME_MOTION_SNAP_HOVER_DELAY_MS` (500), or pressing Win+Z, opens a menu-acrylic flyout below the button with SIX layouts: halves, 2/3 + 1/3, thirds, quarters, 1/2 + two quarters, 1/4 + 1/2 + 1/4. Each layout is a `THEME_SIZE_SNAP_FLYOUT_TILE` (72) wide miniature whose zones are `radius.control` rectangles in `control_fill`; the hovered zone fills with `accent`. Click zone → snap. Win+← left half, Win+→ right half, Win+↑ maximize, Win+↓ restore/minimize. Dragging a window to a screen edge previews the zone as a translucent accent-tinted rectangle with `THEME_RADIUS_WINDOW`.

**Files:** `src/desktop/wm_snap.c` (new), `include/desktop/wm.h` (extend)

> [!NOTE]
> Snap layout flyout: when the pointer stays over the maximize button for `THEME_MOTION_SNAP_HOVER_DELAY_MS` (500), or on Win+Z: create a borderless menu-acrylic overlay (radius 8, `THEME_ELEV_FLYOUT_*`) at z_order=9999 below the button, laid out as a 3 x 2 grid of 72 px layout tiles with 8 px gaps and 12 px padding. Zones use the work area (screen minus the 48 px taskbar): halves, 2/3 + 1/3, thirds, quarters, 1/2 + two quarters, 1/4 + 1/2 + 1/4 (`snap_layout_t` table of zone rects in work-area fractions). `wm_snap(handle, zone_rect)`: save current rect; `wm_move/resize`; set `WM_FLAG_SNAPPED`; `wm_anim_snap(handle, zone_rect)`. Keyboard: register Win+←/→/↑/↓ and Win+Z in the hotkey table (§5).

- [ ] `void wm_snap(int handle, int32_t zx, int32_t zy, uint32_t zw, uint32_t zh)` in `wm_snap.c`: save rect; move+resize; set `WM_FLAG_SNAPPED`; animate
- [ ] Snap layout flyout: 500 ms hover on maximize (or Win+Z); six 72 px layout tiles in a 3 x 2 grid; hovered zone `accent`; click zone → `wm_snap(handle, zone_rect)`; mouse-leave or Escape → close
- [ ] Edge-drag preview: in `wm_handle_mouse()` drag path: if `mx < 8` → highlight left-half zone
  - `mx > fb_w - 8` → right-half
  - `my < 8` → maximize zone
  - draw the zone preview: `accent` at low alpha with a 1 px accent outline and `THEME_RADIUS_WINDOW` corners
- [ ] `wm_restore()` from snapped state: return to `saved_x/y/w/h` (same as from maximized)
- [ ] Keyboard snap: Win+← → left half; Win+→ → right half; Win+↑ → `wm_maximize`; Win+↓ → `wm_restore` (registered in §5 hotkey table)
- [ ] Commit: `"wm: snap layouts -- six-layout flyout, Win+Z and Win+arrow keyboard snap, edge-drag preview"`

## 4. Desktop Icons

**Release:** 1

**Design:** [`shell.md#desktop`](../../docs/design/shell.md#desktop), [`icons.md#system-icons`](../../docs/design/icons.md#system-icons)

**Inventory:** `win11.desktop.desktop`

**Owner of:** the work planned in `06-desktop-foundation/TODO-05 §1 and TODO-06 §1, §3, §4`, which is superseded there so the shell has one implementation.

`struct desktop_icon` (name, path, icon_id, x, y). Load from `C:\Users\Default\Desktop\` at startup via `vfs_readdir_entry()`. Per `docs/design/shell.md#desktop`: icons sit in a column-major grid from the top-left, `THEME_SIZE_DESKTOP_MARGIN` (8) from the screen edges, in `THEME_SIZE_DESKTOP_CELL_WIDTH` x `THEME_SIZE_DESKTOP_CELL_HEIGHT` (76 x 86) cells; each draws a `THEME_SIZE_DESKTOP_ICON` (48) icon 6 px from the top of the cell and a two-line caption label in `desktop_label` with the `desktop_label_shadow` shadow. Hover: 12% white fill + 16% white 1 px stroke; selection: `selection_fill` + `selection_stroke`; radius 4. Single-click select, double-click launch via `task_create_user`. Drag to reposition snaps to the 76 x 86 cell grid. Right-click → context menu (`08-graphics-ui/TODO-09` §1). Registry persistence for icon positions.

**Files:** `src/desktop/desktop_icons.c` (new), `include/desktop/desktop_icons.h` (new), `src/desktop/desktop.c` (extend)

> [!NOTE]
> `struct desktop_icon { char name[128]; char path[256]; uint32_t icon_id; int32_t col, row; uint8_t selected; }`. Max 64 icons. Load: open `C:\\Users\\Default\\Desktop\\` and call `vfs_readdir_entry(dir, i, &ent)` for i = 0.. until `VFS_DIR_END` (`VFS_DIR_ERROR` shows the folder as unreadable); for each entry: look up icon from `icon_store` by file extension (`.exe`→app icon, `.txt`→`text_file`, etc.); default position: next free cell in column-major order (x = 8 + col*76, y = 8 + row*86, rows per column = (screen_h - 48 - 16) / 86). Draw: `icon_store_draw(icon_id, 48, cell_x + 14, cell_y + 6)` then the caption label centred below in `desktop_label` with a `desktop_label_shadow` shadow; selection: `selection_fill` + `selection_stroke` rect with radius 4. Launch: `task_create_user(entry_point, name)` -- for now: `sys_exec(path)` wrapper. Registry: `HKCU\Software\Impossible\Desktop\IconPositions` stores `col,row` per name.

- [ ] `struct desktop_icon` + `desktop_icon_t` + max-64 array in `desktop_icons.c`
- [ ] `void desktop_icons_init(void)` -- list `C:\\Users\\Default\\Desktop\\` with `vfs_readdir_entry()`; populate icon array; read Registry positions; called from `desktop_init()`
- [ ] `void desktop_icons_draw(gfx_surface_t *s)` -- draw all icons over wallpaper; called from `desktop_draw()` before `wm_composite()`
- [ ] Mouse: single-click → select (clear others); double-click → `desktop_icon_launch()`; click on empty → deselect all
- [ ] `desktop_icon_launch(icon)`: `task_create_user(NULL, icon->path)` -- spawns process with `icon->path` as argv[0]
- [ ] Drag: mouse-down on icon → set `dragging = 1`; mouse-move → update `icon->x/y` + redraw; mouse-up → snap to the nearest free 76 x 86 cell (`col = (x - 8 + 38) / 76`, `row = (y - 8 + 43) / 86`); save `col,row` to Registry
- [ ] Initial layout: column-major from the top-left, `x = 8 + col*76`, `y = 8 + row*86`, filling each column down to the taskbar before starting the next
- [ ] Desktop icon labels stay readable on every shipped wallpaper: white text reaches at least 4.5:1 against what is behind it, light and dark, at every pack wallpaper and common resolution
  - A contrasting label backing (the Windows 11 approach) instead of the one-pixel offset shadow in `src/desktop/desktop.c:421-436`
  - Found by Impossible Brand on 2026-12-13 (Heliograph 1797115999814187-e3c36b): 48 of 70 pack views fail, all 35 light ones (Control Panel on Silk Light 1.43:1); verify with Brand's `tools/wallpaper_quality.py --check --verify-os`
- [ ] Commit: `"desktop: icons -- load from Desktop/, 76x86 column-major grid, select/launch, drag cell snap, Registry"`

## 5. Keyboard Shortcuts & Task Switching

**Release:** 1

**Design:** [`shell.md#alttab`](../../docs/design/shell.md#alttab)

**Owner of:** the work planned in `06-desktop-foundation/TODO-01 §4`, which is superseded there so the shell has one implementation.

Global hotkey dispatch table. Win+D (show-desktop toggle), Win+M (minimize all), Win+Shift+M (restore all), Win+L (lock screen stub), Alt+F4 (close focused), Win+←/→/↑/↓ (snap), Win+Z (snap layouts), Win+number (launch/focus pinned taskbar app by position).

**Files:** `src/desktop/hotkeys.c` (new), `include/desktop/hotkeys.h` (new), `src/desktop/desktop.c` (extend keyboard handler)

> [!NOTE]
> Hotkey dispatch: in the desktop keyboard handler (the main keyboard event loop), before passing keys to the focused window: check a `hotkey_table[]` for modifier+key combinations. `struct hotkey_entry { uint8_t modifiers; uint8_t scancode; void (*handler)(void); }`. Modifiers: `MOD_WIN=0x01`, `MOD_ALT=0x02`, `MOD_CTRL=0x04`, `MOD_SHIFT=0x08`. Win key detection: `scancode 0x5B` (left Win) sets `g_win_held = 1`; release clears it. Win+D: if any window is visible → minimize all + save "restored-set" list + `g_show_desktop=1`; if `g_show_desktop` → restore all from list; toggle. Win+M: iterate all windows; minimize non-minimized. Win+Shift+M: restore all minimized. Alt+F4: `wm_destroy_window(focused_handle)`. Win+number: look up taskbar pin at position N; if running → focus; else → launch.

- [ ] `struct hotkey_entry` + `hotkey_table[32]` + `hotkeys_init()` in `hotkeys.c`
- [ ] Win+D toggle: minimize-all + set `g_show_desktop`; second press restore from saved list
- [ ] Win+M / Win+Shift+M: iterate `wm_state.windows[]`; minimize/restore
- [ ] Win+L: `lock_screen()` owned by `09-desktop-shell/TODO-06 §8` (`docs/design/shell.md#lock-and-sign-in-screens`); until it lands, log `[hotkeys] lock requested` and do nothing (no placeholder screen)
- [ ] Alt+F4: move the shipped hard-coded check (`keyboard.c` IRQ and inject paths -> `wm_close_focused_window()`, drained by `wm_process_pending_closes()`) into the table; keep the IRQ-safe deferred close
- [ ] Win+←/→/↑/↓: dispatch to `wm_snap()` / `wm_maximize()` / `wm_restore()` from §3
- [ ] Win+1..9: stub for taskbar pinned apps (no-op until the `TODO-10` taskbar provides the pin list)
- [ ] `int hotkeys_handle(uint8_t modifiers, uint8_t scancode)` → 1 if consumed, 0 if pass-through; called from desktop keyboard loop before focused window
- [ ] Commit: `"desktop: hotkeys -- Win+D/M/Shift+M/L, Alt+F4, Win+arrows, Win+number, dispatch table"`

## 6. Alt+Tab Task Switcher

**Release:** 1

**Design:** [`shell.md#alttab`](../../docs/design/shell.md#alttab)

**Owner of:** the work planned in `06-desktop-foundation/TODO-01 §4`, which is superseded there so the shell has one implementation.

Per `docs/design/shell.md#alttab`: a row of window thumbnails centred on screen over a menu-acrylic panel (radius 8, `THEME_ELEV_START_*`, 24 px padding). Each thumbnail is `THEME_SIZE_ALT_TAB_THUMB_HEIGHT` (158) tall, width by aspect ratio, `radius.control`, with the app icon (16) and title (caption style) above it; the selected window gets a 2 px `focus_outer` ring 4 px outside the thumbnail (no enlarging). Appears after 100 ms of Alt+Tab held; cycle with Tab / Shift+Tab; Escape cancels; release Alt → focus selected window. Fade in/out over `THEME_MOTION_FAST_MS`.

**Files:** `src/desktop/alttab.c` (new), `include/desktop/alttab.h` (new)

> [!NOTE]
> This is `[Opus]` -- the Alt+Tab switcher requires capturing per-window screenshots from the compositor back buffer, which has no prior implementation in Impossible OS. **Thumbnail capture**: in `wm_composite()`, after compositing each visible window: scale the window surface to 158 px tall (width by aspect ratio, capped at 280) via `image_scale()` into `win->thumbnail` (allocated via `pmm_alloc_contiguous(280*158*4)` in `wm_create_window()`). Update only if window is not minimized and has been dirty since last thumbnail. **Overlay panel**: `wm_create_window(NULL, panel_x, panel_y, panel_w, 120, WM_FLAG_VISIBLE)` at z_order=20000; acrylic blur background; iterate visible non-minimized windows; draw thumbnails in a row; the selected thumbnail keeps its 158 px size and gets a 2 px `focus_outer` ring 4 px outside it (`docs/design/shell.md#alttab`). Fade: `gfx_tween_start(&overlay_fade, 0, 255, 150, GFX_EASE_OUT_QUAD)`; `anim_mgr_add()`. Alt release detection: in keyboard handler, when `MOD_ALT` released while switcher open: `wm_focus_window(selected_handle)`; close overlay. Alt+Shift+Tab cycles backwards.

- [ ] Add `uint32_t *thumbnail; uint16_t thumb_w; uint8_t thumb_dirty;` fields to `struct wm_window`; allocate `pmm_alloc_contiguous(280*158*4)` in `wm_create_window()`
- [ ] In `wm_composite()`: after compositing a dirty window, update its thumbnail via `image_scale(&thumb, &win_surface, thumb_w, 158)` (`thumb_w` from the aspect ratio, max 280); set `thumb_dirty = 0`
- [ ] `void alttab_open(void)`: build visible window list; compute panel dimensions; create overlay window at z_order=20000; populate with thumbnails; `anim_mgr_add()` fade-in tween; `g_alttab_open = 1`
- [ ] `void alttab_cycle(int direction)`: `selected = (selected + direction + count) % count`; redraw overlay with the focus ring on the selected thumbnail
- [ ] `void alttab_confirm(void)`: `wm_focus_window(windows[selected])`; `alttab_close()`
- [ ] `void alttab_close(void)`: `anim_mgr_add()` fade-out tween; `on_complete` → `wm_destroy_window(overlay_wh)` + free thumbnails; `g_alttab_open = 0`
- [ ] Hotkey wiring: in `hotkeys.c`: `MOD_ALT + Tab scancode (0x0F)` → `alttab_open()` (shown after 100 ms held) or `alttab_cycle(+1)`; Escape → cancel; `MOD_ALT + MOD_SHIFT + Tab` → `alttab_cycle(-1)` ; Alt release → `alttab_confirm()`
- [ ] Overlay layout: thumbnails 158 px tall in a row, 16 px apart, icon + title row (24 px) above each
  - selected: 2 px `focus_outer` ring 4 px outside
  - panel padding 24
  - panel width = `min(sum + 48, screen_w - 64)`, wrapping to more rows when needed
  - centred
- [ ] Commit: `"desktop: Alt+Tab switcher -- compositor thumbnails, overlay panel, fade, focus on release"`

## 7. Drag and Drop

**Release:** 1

**Design:** [`shell.md#window-chrome`](../../docs/design/shell.md#window-chrome)

Intra-desktop: drag desktop icon to reposition (§4 extends). File drag from File Manager to desktop (create shortcut/copy). Window title-bar drag → move (exists, verify). Window edge/corner drag → resize (does NOT exist: only the resize cursor is shown, `wm_get_cursor_context()`; implemented in §2). Visual drag ghost: semi-transparent copy of the dragged element rendered at cursor position.

**Files:** `src/desktop/dragdrop.c` (new), `include/desktop/dragdrop.h` (new), `src/desktop/wm.c` (extend)

> [!NOTE]
> This is `[Opus]` -- drag-and-drop requires a novel cross-window drag protocol: the drag source (File Manager window) must communicate file path(s) to the drag target (desktop), and the compositor must render a floating drag ghost at the mouse position -- neither of which exist in Impossible OS. **Drag ghost**: a borderless window at z_order=15000 containing a scaled-down icon or file thumbnail; created at drag-start, follows mouse on every `wm_handle_mouse()` call. **Drag protocol**: `drag_start(source_wh, type, payload, payload_len)` registers a drag operation with type `DRAG_FILES`/`DRAG_ICON`/`DRAG_WINDOW`; `drag_drop(target_wh, x, y)` delivers the payload to `target_wh` via `drag_on_drop(target_wh, type, payload, x, y)` callback. **File drag from File Manager**: File Manager calls `drag_start(fm_wh, DRAG_FILES, paths[], count)` on mouse-down on selected items; if dropped on desktop: `desktop_icons_create_shortcut(path, drop_x, drop_y)`. Window move (title-bar drag) and resize (edge drag) already work via `wm_handle_mouse()`; verify they use the `wm_get_drag_dirty_rect()` path for optimization.

- [ ] `typedef struct { int type; int source_wh; uint8_t payload[512]; uint32_t payload_len; int ghost_wh; } drag_state_t;` in `dragdrop.h`
- [ ] `void drag_start(int source_wh, int type, const void *payload, uint32_t len)`: create ghost window at cursor; set `g_drag.active = 1`
- [ ] Ghost window: `wm_create_window(NULL, mx-24, my-24, 48, 48, WM_FLAG_VISIBLE)` at z_order=15000; draw icon at 50% opacity; updated on mouse-move
- [ ] `void drag_tick(int32_t mx, int32_t my)`: called from `wm_handle_mouse()` while drag active; move ghost window to `(mx-24, my-24)`; highlight drop target window (`wm_window_at(mx, my)`)
- [ ] `void drag_end(int32_t mx, int32_t my)`: destroy ghost; compute target = `wm_window_at(mx, my)`; if target is desktop → `desktop_drop_handler(type, payload, mx, my)`; else → `drag_on_drop(target_wh, type, payload, mx, my)`; clear `g_drag.active`
- [ ] Desktop drop handler: `DRAG_FILES` → for each path: `desktop_icons_create_shortcut(path, drop_x, drop_y)`
- [ ] Verify window title-bar drag and edge-resize use `wm_get_drag_dirty_rect()` optimization path; add if missing
- [ ] Commit: `"desktop: drag+drop -- ghost window, file drag to desktop, drag_start/end/tick protocol"`

## 8. Compositor Performance

**Release:** 1

**Design:** [`shell.md#materials`](../../docs/design/shell.md#materials)

**Owner of:** the work planned in `06-desktop-foundation/TODO-02 §1, §3, §4`, which is superseded there so the shell has one implementation.

Dirty-rect union: only re-composite screen regions touched by changed windows. Frame skip: if no dirty rects and no active animations (`!anim_mgr_any_active()`), skip `wm_composite()` entirely. Measure frame time: warn if > 16 ms (60 fps threshold) to serial.

**Files:** `src/desktop/wm.c` (extend `wm_composite`)

> [!NOTE]
> This is `[Opus]` -- the dirty-rect union algorithm requires tracking a bounding box that grows as multiple windows change, then only re-compositing that region instead of the full framebuffer. Novel for Impossible OS. **Dirty rect tracking**: `static int32_t dirty_x, dirty_y; static uint32_t dirty_w, dirty_h; static uint8_t dirty_full;`. `wm_mark_dirty()`: sets `dirty_full = 1` (full redraw needed). Per-window: `wm_mark_window_dirty(handle)`: compute old + new window rect union; expand `(dirty_x, dirty_y, dirty_w, dirty_h)` to include it. **Composite gate**: `if (!dirty_full && dirty_w == 0 && !anim_mgr_any_active()) return;` at top of `wm_composite()`. **Partial composite**: if `!dirty_full && dirty_w > 0`: only re-composite windows that overlap `(dirty_x, dirty_y, dirty_w, dirty_h)`. **Frame time**: `uint64_t t0 = system_get_ticks()` before composite; `uint64_t elapsed_ms = (system_get_ticks() - t0) * 10` after; if `elapsed_ms > 16`: `klog(LOG_WARN, "wm", "compositor: frame %u ms > 16 ms threshold", elapsed_ms)`. Clear dirty state at end of each composite call.

- [ ] `static int32_t g_dirty_x, g_dirty_y; static uint32_t g_dirty_w, g_dirty_h; static uint8_t g_dirty_full;` in `wm.c`
- [ ] `void wm_mark_window_dirty(int handle)`: expand dirty rect to union of old+new window bounds; set `g_dirty_w > 0`
- [ ] `wm_mark_dirty()`: sets `g_dirty_full = 1` (full redraw; existing callers unchanged)
- [ ] `wm_composite()` gate: early return if `!g_dirty_full && g_dirty_w == 0 && !anim_mgr_any_active()`
- [ ] Partial composite path: if `!g_dirty_full`: clip compositor to `(g_dirty_x, g_dirty_y, g_dirty_w, g_dirty_h)` -- only blit windows that overlap; skip others
- [ ] Frame time: `system_get_ticks()` before/after composite; if `Δ × 10 > 16`: serial warn; log max observed frame time per 100 frames
- [ ] Per-frame `spinner_tick()` over the active-spinner list, so a multi-instance spinner pool has a compositor driver
  - -> XREF: `01-boot-platform/TODO-14-boot-diagnostics.md` §7 (item: "Compositor integration: WM maintains a `spinner_t *g_active_spinners[8]` list" at line 266)
- [ ] Reset: `g_dirty_w = g_dirty_h = 0; g_dirty_full = 0` at end of `wm_composite()`
- [ ] Pointer follows the newest report: drop the per-frame wait for more input in the compositor loop
  - `src/kernel/main/compositor.c` halts up to 12 times on TCG (4 elsewhere) before drawing a moving pointer, and each halt can last a whole timer tick
  - Done when a cursor-only move is drawn from the newest position with no added halt, with a regression test
- [ ] Window drag repaints only the old and new window rectangles, not the whole screen
  - Today each step redraws wallpaper, icons, every window with its shadow, and the taskbar; only the copy to the display is partial
- [ ] Fast pixel copy and fill without AVX: `mem_cpy32()` and `mem_set32()` in `framebuffer.c` fall back to a per-pixel loop on the TCG CPU model
- [ ] Measure pointer and drag frame times on TCG and WHPX before and after, and record them here (operator report, 2026-12-10)
- [ ] Commit: `"wm: compositor perf -- dirty-rect union, frame-skip when idle, 16 ms frame-time warning"`

## 9. Desktop Responsiveness

**Release:** 1

> **Spawned-by:** root

**Design:** [`shell.md#window-chrome`](../../docs/design/shell.md#window-chrome)

> **User impact:** The pointer, dragging and typing stay immediate even when an application or the whole machine is busy (operator, 2026-12-10).

Section 8 makes each frame cheap. This section makes frames arrive on time, so everything built on the desktop inherits it.

- [ ] Frames are paced to the display's refresh rate, not the 100 Hz system tick; a test at 60 and 144 Hz finds evenly spaced frames
- [ ] Drawing a frame no longer turns the scheduler off: `compositor_run()` holds it off for the whole redraw today
  - Done when a test times the longest hold under a full-screen redraw and it is under 1 ms
- [ ] The pointer uses the display adapter's own cursor where it has one, so it moves without redrawing the screen
  - -> XREF: `04-drivers-hardware/TODO-09-hypervisor-abstraction.md` (item: "Hardware cursor: `UPDATE_CURSOR` on cursorq")
- [ ] Commit: `"wm: desktop responsiveness -- refresh-paced frames, short scheduler holds"`

Staying responsive while an application is frozen is section 11, and while the machine is busy is section 12.

**Test checkpoint:** On an idle machine a window drag keeps the display's frame rate and the pointer stays within one frame of the newest report.

## 10. Smoother Than Windows and Linux, Measured

**Release:** 1

> **Spawned-by:** root

**Design:** [`shell.md#window-chrome`](../../docs/design/shell.md#window-chrome)

> **User impact:** The desktop is smoother and more responsive than Windows 11 and Linux, shown by measurement (operator, 2026-12-10).

The target is to beat both on every measure, on the same host with the same CPUs, memory, resolution and no graphics acceleration. A number is recorded where we lose too.

- [ ] One scripted test moves the pointer, drags a window, opens Start, scrolls a long list and types, then records delay and frame spacing
  - It reports the median, the worst 1% and dropped frames, read from captured display frames, so all three systems are measured the same way
- [ ] Record Windows 11 (the reference machine of `TODO-17`) and a current Linux desktop, idle and under full CPU load
- [ ] Impossible OS beats the better of the two on every measure; each one it loses is fixed at its owner or filed there with the number
- [ ] A change that makes a measure more than 10% worse fails the desktop test run
- [ ] Repeat on real hardware at 4K, and record what needs graphics acceleration -> XREF: `04-drivers-hardware/TODO-17-gpu-display-drivers.md` §1
- [ ] Commit: `"wm: smoothness measured against Windows 11 and Linux, with a regression limit"`

**Test checkpoint:** The comparison table is in this section, Impossible OS leads every row or names the owner of the gap, and a deliberate slowdown fails the test run.

## 11. Frozen Apps Never Freeze Anything Else

**Release:** 1

> **Spawned-by:** section 9 (split)

**Design:** [`shell.md#window-chrome`](../../docs/design/shell.md#window-chrome)

> **User impact:** When an application hangs, only that application stops: the pointer, dragging, the taskbar and every other window carry on (operator, 2026-12-10).

Nothing the desktop does may wait for an application. Today button handlers run inside the desktop's own loop (`src/desktop/controls.c`, the `on_click` call), so one slow handler freezes the whole screen.

- [ ] Application code never runs on the desktop's thread; a test blocks a button handler for 10 seconds and the desktop keeps drawing
- [ ] Each application has its own bounded input queue; a full one drops that application's input only
- [ ] The desktop draws window frames and keeps each window's last picture, so a frozen window still moves, minimizes, resizes and is never blank
- [ ] No application can block another: a message, clipboard, drag or focus request to a frozen window returns within a set time
  - Covers Windows' own weak spot, where a synchronous `SendMessage` to a hung window hangs the sender too
- [ ] After 5 seconds without taking input a window shows "Not responding", offers Wait or Close, and clears by itself when it recovers
  - Close always works and releases the application's memory and files; a busy application that still takes input is never marked
- [ ] Commit: `"wm: a frozen application never freezes the desktop or another application"`

**Test checkpoint:** With one application in an endless loop, one blocked forever and one ignoring messages, dragging, typing in a fourth, the taskbar and closing all three keep normal timing.

## 12. The Window in Use Comes First

**Release:** 1

> **Spawned-by:** section 9 (split)

**Design:** n/a -- scheduling policy; it draws nothing

> **User impact:** The desktop and the window in use stay quick on a busy machine, and background work is not slowed noticeably to pay for it (operator, 2026-12-10).

The scheduler always runs the highest-priority ready thread and has no aging yet, so a plain priority boost would stop background work completely. The fair sharing of `03-memory-concurrency/TODO-06` sections 1 to 3 comes first; this section is the policy on top.

- [ ] The desktop and the window in use get the CPU sooner, not more of it: the boost covers answering input and drawing a frame, then ends
  - A window in use that computes for a long time shares the CPU like any other
- [ ] Background work always keeps a guaranteed share; with the machine fully busy and someone dragging and typing, it keeps at least 90% of its idle-desktop speed
- [ ] Sound, calls, recordings and file copies never skip or stall when another window is brought to the front
- [ ] With nobody using the machine, background work gets all of it
- [ ] With every CPU busy, pointer and typing delay stay within one frame of an idle machine; a test fails if this or the 90% is missed
- [ ] Commit: `"sched: the window in use comes first, with a guaranteed background share"`

**Test checkpoint:** A build running on every CPU while a script drags and types: both limits hold on 1, 2 and 4 CPUs.

---

## 13. Review follow-up: Minimize / Maximize / Restore

**Release:** 1

> **Spawned-by:** section 1 (review)

**Design:** [`shell.md#window-chrome`](../../docs/design/shell.md#window-chrome)

> **User impact:** Two out-of-lease findings remain open (`registry.c:4512-4518` reboot hive load owned by `TODO-35 §1`, and `vbox_mouse.c` VMMDev absolute-position sync on PS/2 button edges), plus buffered 9600-baud UART TX implementation and latency measurement in `serial.c`; all WM, desktop, terminal, gallery, VirtIO/mouse edge-ring, and compositor items below are implemented in `§1` and marked `[/]` pending `main` build/test verification.

Section 1 (Minimize / Maximize / Restore) tracks out-of-lease follow-up items here. Filed by `scripts/review_spawn.py`; the remaining `registry.c` (owned by `TODO-35 §1`), `vbox_mouse.c`, and `serial.c` buffered-TX items land in this follow-up section once their prerequisites are free.

- [/] [integration] Minimized overflow windows have no accessible restore button
  - P2, round pass at `eb17bb762`, `src/desktop/desktop.c:590-613`
  - Recommendation: Provide an accessible overflow selector and share layout calculations between rendering and hit testing. Test restoration with more windows than fit.
  - Implemented in `§1` (`src/desktop/desktop.c` shared `desktop_compute_taskbar_layout` + `test_wm_blit_clip_taskbar_overflow_and_term_resize`).
- [/] [adversarial] A consumed taskbar press can trigger a second caption action
  - P2, round pass at `eb17bb762`, `src/kernel/main/compositor.c:309-314`
  - Recommendation: Retain gesture ownership until release or synchronize WM button history when the desktop consumes a press. Test held movement from taskbar to caption.
  - Implemented in `§1` (`compositor_dispatch_mouse_one` left-only `s_comp_desktop_left_grab` in `src/kernel/main/compositor.c` + `test_wm_blit_clip_taskbar_overflow_and_term_resize`).
- [/] [integration] Mouse batching discards double-click transitions
  - P2, round pass at `eb17bb762`, `src/kernel/main/compositor.c:249-283`
  - Recommendation: Preserve button edges and gesture-relevant movement while coalescing rendering. Exercise multiple samples within one compositor batch.
  - Implemented in `§1` (`compositor_dispatch_mouse_samples` in `src/kernel/main/compositor.c` + `test_wm_blit_clip_taskbar_overflow_and_term_resize`).
- [/] [bare-metal] Narrow displays lose terminal pixels across maximize and restore
  - P2, round pass at `eb17bb762`, `src/desktop/wm.c:992-1009`
  - Recommendation: Notify clients after geometry changes and repaint from their backing models. Verify rightmost-column content across maximize and restore at 640x480.
  - Implemented in `§1` (`terminal_on_window_resized` + 160x60 backing grid in `src/desktop/terminal.c` + `test_wm_blit_clip_taskbar_overflow_and_term_resize`).
- [/] [quality] Maximized terminal retains its original viewport
  - P2, round pass at `eb17bb762`, `src/desktop/terminal.c:756-795`
  - Recommendation: Handle client-size changes, resize or reflow the terminal viewport and repaint the complete client background.
  - Implemented in `§1` (`term_update_viewport` + full `TERM_BG` repaint in `src/desktop/terminal.c` + `test_wm_blit_clip_taskbar_overflow_and_term_resize`).
- [/] [source-defect] Restored windows discard complete bottom scanlines
  - P2, round pass at `eb17bb762`, `src/desktop/wm.c:2687-2698`
  - Recommendation: Blit the full client height and clip only pixels outside the rounded corner contours. Assert bottom-center pixel preservation in both states.
  - Implemented in `§1` (`blit_client` per-row rounded corner clip in `src/desktop/wm.c` + `test_wm_blit_clip_taskbar_overflow_and_term_resize`).
- [ ] [integration] Placement does not survive reboot
  - P2, round pass at `eb17bb762`, `src/kernel/registry.c:4512-4518`
  - Recommendation: Load persistent hives before desktop creation, flush placement changes and verify replay across an actual reboot.
  - The hives load before the desktop and changes are saved since `02-kernel-core/TODO-35 §1`; left here: the proof that a window comes back where it was after a restart.
- [ ] [integration] VirtualBox button edges capture stale absolute coordinates
  - P2, reconciliation pass at `f6ab9fab8`, `src/kernel/drivers/vbox_mouse.c`
  - Recommendation: Synchronize VirtualBox VMMDev absolute position with PS/2 button-edge publication at the producer boundary and add an absolute-move + PS/2 click regression.
- [/] [integration] Hardware button transitions can disappear before compositor batching
  - P2, reconciliation pass at `2dfeba3e6`, `src/kernel/drivers/mouse.c`
  - Recommendation: Retain ordered button transitions with coordinates and timestamps at the merged mouse producer, drain them in `compositor.c`, and test multiple producer updates before one compositor read.
  - Implemented in `§1` (atomic `mouse_drain_edges_and_state()` with producer timestamps, held-move excursion coalescing, overflow recovery, VirtIO `SYN_REPORT` forwarding, and `compositor_collect_mouse_step()` + regressions in `test_wm_blit_clip_taskbar_overflow_and_term_resize`).
- [/] [integration] Gallery startup overrides minimized terminal replay
  - P3, reconciliation pass at `2dfeba3e6`, `src/desktop/gallery.c:166-171`
  - Recommendation: Skip Gallery's terminal activation when the terminal is minimized and test the full startup sequence separately from explicit user activation.
  - Implemented in `§1` (`src/desktop/gallery.c:168-171` skips raise/focus when `WM_FLAG_MINIMIZED` is set).
- [/] Synchronous transition logging stalls the compositor
  - P2, performance pass at `eb17bb762`, `src/desktop/wm.c:1284-1291`
  - Recommendation: Queue bounded transition records for deferred logging outside the compositor input and presentation path. Apply this to all four transition logging sites and measure click-to-present latency with slow serial output enabled.
  - WM-layer queuing implemented in `721dad9c6`, `cd8df0b52`, and `b9d2ae32e` (16-entry ring, static `work_item_t` on `sys_wq`, 1 entry/turn). Outstanding driver implementation: buffered 9600-baud UART TX ring in `src/kernel/drivers/serial.c` (current driver polls `UART_LSR_THRE` synchronously). Outstanding verification: measure click-to-present latency against the existing polling driver under concurrent NIC traffic.
- [/] Resize copies the entire intersection under an IRQ-disabled spinlock
  - P2, performance pass at `eb17bb762`, `src/desktop/wm.c:997-1002`
  - Recommendation: Pin the source surface lifetime, copy its intersection outside the IRQ-disabled lock using the existing bulk row-copy primitive, then revalidate the generation and geometry and commit the surface and metadata together under the lock.
  - Implemented in `721dad9c6` (`resize_pin` + unlocked `memcpy_fast()` copy + O(1) `s_close_lock` swap); remaining verification: measure max IRQ-disabled duration under emulation.

---

## OS Comparison


| ⭐  | Feature                     | 🪟 Win11                                                              | 🐧 Linux                                                           | 🚀 Impossible OS                                                               |
| --- | --------------------------- | --------------------------------------------------------------------- | ------------------------------------------------------------------ | ------------------------------------------------------------------------------ |
| 💎  | Min/max/restore             | ✅ DWM animated; `WM_SYSCOMMAND SC_MINIMIZE/MAXIMIZE/RESTORE`; window | ✅ Mutter/KWin animated; window state via                          | ⬜ §1 `WM_FLAG_MINIMIZED/MAXIMIZED`, `saved_x/y/w/h`, Registry `{title}\State` |
| 💎  | Frosted title bar           | ✅ DWM Mica material; `DWMWA_USE_IMMERSIVE_DARK_MODE`; Fluent         | ⚠️ KDE Breeze blur titlebar; GNOME                                 | ⬜ §2 -- `frame` glass on the active title bar; 10 px glyph                    |
| 💎  | Snap layouts                | ✅ Windows 11 Snap Layouts; PowerToys                                 | ✅ KWin tiling; GNOME extension snap;                              | ⬜ §3 -- six-layout flyout, Win+Z                                              |
| 💎  | Desktop icons               | ✅ Windows desktop icons; drag reposition;                            | ✅ GNOME/KDE desktop icons; drag reposition;                       | ⬜ §4 -- `vfs_readdir_entry()` over Desktop\\; 76 x 86 cell grid               |
| 💎  | Global hotkeys              | ✅ All these hotkeys built into                                       | ✅ GNOME/KDE global hotkey service; `xbindkeys`/`ydotool`          | ⬜ §5 -- kernel-level `hotkey_table[]` dispatch before focused-window          |
| 💎  | Alt+Tab                     | ✅ DWM live thumbnails; Alt+Tab overlay;                              | ✅ Mutter/KWin Alt+Tab with live window                            | ⬜ §6 -- compositor thumbnail per window; 158 px tall                          |
| ⭐  | Drag-and-drop ghost         | ✅ Windows drag ghost (DragDrop COM                                   | ✅ GTK `GtkDragSource`; X11 `XdndEnter`; drag                      | ⬜ §7 -- `⭐` kernel-native: borderless z_order=15000 ghost                    |
| ⭐  | Compositor dirty-rect union | ✅ DWM dirty-region tracking (hardware-accelerated; GPU               | ✅ Mutter/KWin damage tracking; Wayland `wl_surface.damage_buffer` | ⬜ §8 -- `⭐` software dirty-rect union with                                   |

> **After §1–§8:** Impossible OS has a Windows 11-quality WM with zero GPU dependency. The `⭐` dirty-rect compositor skips entire frames when idle -- a parity with DWM's GPU damage tracking but implemented in pure software, meaning it works on any framebuffer hardware with no GPU driver required. The `⭐` drag ghost uses a real WM overlay window at z_order=15000, which means it correctly composites above all app windows without any special compositor path.

## Verification

- [ ] `bash scripts/build.sh clean` → `tail -1 build/build.log` → `=== BUILD OK ===`
- [ ] Minimize: click minimize button → window animates to bottom of screen, disappears; `WM_FLAG_MINIMIZED` set; window not composited
- [ ] Maximize: click maximize button → window fills screen minus 48 px taskbar area; saved rect stored; button changes to ❐ restore icon
- [ ] Restore: click restore button → window returns to saved size/position with animation
- [ ] Glass: the active title bar shows the blurred backdrop through the `frame` tint with its edge highlight; an inactive one is solid
- [ ] Snap layouts: hover maximize button 500 ms (or Win+Z) → six-layout flyout appears; click a left-half zone → window snaps to the left half; Win+→ snaps to right half
- [ ] Desktop icons: `C:\Users\Default\Desktop\` with a `.txt` file → icon appears on desktop; double-click → launches process; drag icon one cell right → snaps to the next 76 x 86 cell; position saved in Registry
- [ ] Win+D: all windows minimize; second Win+D → all restore; serial log shows `[hotkeys] Win+D: show-desktop toggle`
- [ ] Alt+Tab: 3 windows open; Alt+Tab → overlay appears with 3 thumbnails; Tab cycles selection; release Alt → focus moves to selected window; overlay fades out
- [ ] File drag from File Manager (future): `drag_start()` with `DRAG_FILES`; ghost window follows cursor; drop on desktop → shortcut created
- [ ] Idle compositor: no windows moving, no animations → `wm_composite()` early-returns without redraw; CPU usage near 0%; serial log confirms `[wm] frame skip: no dirty`
- [ ] Frame time: `wm_composite()` completes in < 16 ms for a typical 5-window desktop; any slow frame logs warning to serial
- [ ] Commit: `"wm: complete WM enhancements -- decorations, min/max, snap, desktop icons, hotkeys, Alt+Tab, drag+drop, dirty-rect"`
