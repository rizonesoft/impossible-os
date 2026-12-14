---
schema_version: 1
id: input-system
domain: 06-desktop-foundation
status: active
title: "TODO-03 -- Input System"
---

# TODO-03 -- Input System

> **Goal:** Build a proper input routing system: modifier key tracking (Shift, Ctrl, Alt, Win), keyboard focus with Tab navigation between controls, and a global hotkey dispatch table. Currently input is ad-hoc -- mouse clicks route through `wm_handle_mouse()` and keyboard goes directly to the terminal.

## Inputs

- [`src/desktop/wm.c`](../../src/desktop/wm.c) -- `wm_handle_mouse()`, basic focus
- [`src/desktop/controls.c`](../../src/desktop/controls.c) -- `ctrl_handle_key()`, `ctrl_handle_mouse()`
- [`src/kernel/drivers/keyboard.c`](../../src/kernel/drivers/keyboard.c) -- PS/2 keyboard driver, scancode to ASCII
- -> XREF: `D08 T07 §4` -- IME and composition work builds on the key-event and focus-routing pipeline owned here
- -> XREF: `D08 T18 §7` -- routed events, focus scopes and access keys build on the §2 key pipeline and §3 focus model

## Outcome

- Modifier keys tracked globally: Shift, Ctrl, Alt, Win (left + right variants)
- Keyboard events include modifier state: `key_event_t { scancode, ascii, modifiers }`
- Tab key cycles focus between controls in a window
- Ctrl+C / Ctrl+V wire to clipboard (future)
- Global hotkey table dispatches Win+D, Alt+Tab, etc. before window routing

## Implementation Order

| ⭐  | Order | Deliverable                           | Depends On | Status |
| --- | :---: | ------------------------------------- | ---------- | :----: |
| 💎  |   1   | Modifier key tracking                 | --         |  [x]   |
| 💎  |   2   | Key event struct + dispatch pipeline  | §1         |  [ ]   |
| 💎  |   3   | Focus model and Tab navigation        | §2         |  [ ]   |
| 💎  |   4   | Global hotkey dispatch table          | §2         |  [ ]   |
| 💎  |   5   | Bare-metal input bugs (focus + mouse) | §2, §3     |  [ ]   |

---

## 1. Modifier Key Tracking
Track press/release state of Shift, Ctrl, Alt, Win keys.

**Files:** `include/kernel/input.h`, `include/kernel/drivers/keyboard.h`, `include/registry.h`, `include/kernel/bugcheck.h`, `src/kernel/drivers/keyboard.c`, `src/kernel/panic.c`, `src/kernel/registry.c`, `src/kernel/test/test_desktop.c`, `src/kernel/test/test_registry.c`, `docs/desktop/input-system.md`

- [x] `g_modifiers` bitmap: `MOD_LSHIFT`, `MOD_RSHIFT`, `MOD_LCTRL`, `MOD_RCTRL`, `MOD_LALT`, `MOD_RALT`, `MOD_LWIN`, `MOD_RWIN`
  - Defined in `include/kernel/input.h` matching USB HID byte 0 1:1, with `MOD_SHIFT`/`MOD_CTRL`/`MOD_ALT`/`MOD_WIN` convenience masks.
- [x] Update on key press (scancode make) and release (scancode break)
  - Unified `kb_process_scancode()` for IRQ 1 and `keyboard_inject_scancode()`, including `0xE0` RCtrl/RAlt/LWin/RWin and `0xE1` Pause state-machine suppression.
- [x] `input_get_modifiers()` -- query current modifier state
  - Lock-free atomic union of PS/2 and per-device USB HID slots (`keyboard_usb_update_modifiers()` / `keyboard_usb_source_release()`), applied symmetrically to PS/2 and HID character translation.
- [x] Handle key repeat: modifier keys don't repeat
  - Modifier bits ignore duplicate makes; CapsLock suppresses typematic double-toggle via `capslock_held`; ScrollLock latches down/up so typematic repeat never false-triggers manual crash.
- [x] Right Ctrl+Break and Pause safety, IRQ-safe crash policy caches, and registry policy synchronization
  - `kb_process_scancode()` decodes `0xE1` Pause (discarding ambiguous `0x1D` LCtrl make and recovering mismatched tentative `0x9D` LCtrl break) and `0xE0` prefixes before checking `SC_SCROLLLOCK_PRESS` (`0x46`) with `MOD_CTRL`.
  - `src/kernel/panic.c` uses a monotonic 2.0 s window and lock-free atomic `CrashOnCtrlScroll` / `AutoRestart` caches safe from IRQ and panic context.
  - `src/kernel/registry.c` synchronizes policy cache publication under `s_crash_ctrl_sync_lock`, validates live ancestry (`REG_MAX_KEY_DEPTH + 1`) across creation/mutation/rename/delete/unload/hive-apply, applies `REG_KEY_VOLATILE` only to newly created nodes, republishes both caches on HKLM clear, and uses O(1)-stack iterative worklists for subtree copy and delete.
- [x] USB HID modifier slots shipped; the driver-side publication from `xhci_dev.c` -> XREF: `01-boot-platform/TODO-17-xhci-usb-boot.md §7` (item: "USB HID boot-keyboard modifier publication")
  - `keyboard_usb_update_modifiers()` / `keyboard_usb_source_release()` and their unit tests (`test_input_usb_modifier_slots` in `test_desktop.c`) are shipped here; wiring `xhci_dev.c` onto them moved to `TODO-17 §7` alongside the single-consumer xHCI event-ring and DMA-lifetime redesign.
- [x] Commit

**Test checkpoint:** Hold Shift, type 'a' -- terminal shows 'A'. Release Shift -- lowercase again. Automated kernel tests in `test_desktop.c` (`SUITE=desktop`) cover all 8 PS/2 modifiers, open-terminal Shift delivery (`terminal_test_force_open()` / `terminal_trygetchar()`), simultaneous L+R release, repeat suppression, Ctrl+Break/Pause negative crash-hook checks, monotonic 2 s Ctrl+ScrollLock window + atomic caches, per-device USB modifier slot bounds/union/symmetry/release, and `keyboard_reset_state()`.

- [x] A deleted crash policy no longer returns after a reboot: every delete path marks its hive dirty (completion pass P2), red-first `test_registry_delete_marks_hive_dirty`
- [x] The plan rows follow the xHCI split and the new item count (completion pass P2, synced on main at integration)
- [x] The policy caches are tested through the registry API, set and delete (completion pass P3, `test_registry_panic_policy_cache_sync`)

> **Verified:** 2026-12-14 | commit `3229a6368` | 10/10 items | build OK | 73840 kernel + 17 user tests OK on main | smoke matrix 50/50 | SUITE=abi 2465 OK
> **Quality reviewed:** 2026-12-14 | Codex 58x (plan, round 6x, performance 46x, completion 2x, reconciliation 3x; lane-12) | 2M+1L fixed after the last pass, 0 open | scope: kernel-code-quality

## 2. Key Event Struct + Dispatch Pipeline
Route keyboard events through a unified pipeline: global hotkeys → focused window → focused control.

**Files:** `include/kernel/input.h`, `include/kernel/drivers/keyboard.h`, `include/desktop/wm.h`, `include/desktop/terminal.h`, `src/kernel/drivers/keyboard.c`, `src/desktop/wm.c`, `src/desktop/terminal.c`, `src/kernel/test/test_desktop.c`, `docs/desktop/input-system.md`

- [/] `struct key_event { uint8_t scancode; char ascii; uint16_t modifiers; uint8_t pressed; }`
  - Defined in `include/kernel/input.h` with `extended` flag to distinguish `0xE0`-prefixed keys (arrows, PrintScreen) from base Set 1 scancodes.
- [/] Keyboard ISR builds `key_event` and pushes to event queue
  - Both PS/2 `kb_process_scancode()` (make + break + `0xE0` arrows) and USB HID `keyboard_inject_hid_key()` (via `hid_usage_to_set1[]` + arrows) push `struct key_event` into the IRQ-safe 512-entry ring buffer (`input_push_key_event()`); HID break events remain scoped to `01-boot-platform/TODO-17 §7`.
- [/] `input_dispatch(key_event)`: global hotkeys → WM → focused window → focused control → terminal
  - Implemented in `src/desktop/wm.c` under `s_dispatch_lock` with `input_set_hotkey_handler()` hook for §4, focused-control dispatch (`ctrl_handle_key()`, with extended Delete translated to `0x7F` for controls only), generation-checked focused-terminal routing (`terminal_matches_window()`, `terminal_on_window_destroyed()` separating window ownership from live shell session ownership, `terminal_launch_from_desktop()` with terminal-specific `term_input_session_gen` + ring reset preserving unrelated windows, visible failure diagnostics, and `task_cleanup()` reap for exited/failed shells; scheduler `TASK_MAX` PID-slot recycling is tracked in `03-memory-concurrency/TODO-06-scheduler-enhancement.md §13`, `gallery_on_window_destroyed()`, and `ctrl_destroy_all()` during `closing` teardown), and explicit non-live-desktop fallback (`keyboard_console_push()` / headless terminal).
  - Drained exclusively from pre-render `wm_needs_redraw()` on a live desktop (with ingestion-time `(window, generation, focus_rev)` validation and non-dragging `terminal_is_dirty()` repaint wakeup), and on demand via `input_drain_key_events_on_demand()` from `terminal_trygetchar()` / `keyboard_trygetchar()` in non-live headless/boot/test modes.
- [/] If no consumer handles the event, drop it
  - Key releases (`pressed == 0`), non-character keys, and unhandled keys on a non-terminal focused window (e.g. Enter in a gallery textbox) return 0 and never leak to a background terminal or console ring.
- [/] Commit

**Test checkpoint:** Keyboard input reaches terminal via dispatch pipeline (same behavior as before, but through new path). Automated kernel tests in `test_desktop.c` (`test_input_key_event_queue_and_dispatch`, `test_input_dispatch_focus_isolation_and_hid`) verify queue/overflow, `extended` flag, release dropping, global hotkey hook interception, USB HID routing into a focused textbox without leaking Enter to a background terminal, and generation-checked Alt+F4 target preservation.

- [/] Headless mode permanently stops queued keyboard delivery
  - P2, plan pass at `6a1376866`, `todo/06-desktop-foundation/TODO-03-input-system.md:77-82`
  - Recommendation: Define a non-rendering dispatch path for headless operation and an explicit handover when the compositor starts. Test real IRQ-style enqueue and consumption without advancing a frame.
  - Implemented: `terminal_trygetchar()` and `keyboard_trygetchar()` (and `keyboard_getchar()`) call `input_drain_key_events_on_demand()` (gated under `s_dispatch_lock` on `!s_live_desktop`) before reading their ring buffers, so headless `sys_read(STDIN_FD)` and pre-desktop callers drain queued IRQ/HID events without needing a running compositor frame loop.
- [/] USB keyboards can bypass the entire dispatch pipeline
  - P2, plan pass at `6a1376866`, `todo/06-desktop-foundation/TODO-03-input-system.md:76-78`
  - Recommendation: Specify a common event producer for PS/2 and HID, define how HID usages map to key identities, and explicitly scope release support against the deferred xHCI work. Test HID delivery to a focused textbox and hotkey consumption.
  - Implemented: `keyboard_inject_hid_key()` maps HID usages via `hid_usage_to_set1[]` (plus arrow usages `0x4F-0x52` with `extended=1`) and pushes `struct key_event` through `input_push_key_event()`; HID key-release diffing stays scoped to `01-boot-platform/TODO-17 §7`; tested in `test_input_dispatch_focus_isolation_and_hid`.
- [/] Deferred Alt+F4 can close a different window
  - P2, plan pass at `6a1376866`, `todo/06-desktop-foundation/TODO-03-input-system.md:76-78`
  - Recommendation: Preserve the existing close-target semantics using a lifetime-safe target snapshot or ordered focus and keyboard delivery. Test Alt+F4 followed by a focus change before the drain, including destroyed and reused window slots.
  - Implemented: `struct wm_window.generation` + `s_close_lock` snapshot `(handle, generation)` at ingestion in `wm_close_focused_window()` and verify both in `wm_process_pending_closes()`; `wm_needs_redraw()` also drains queued keys before `wm_handle_mouse()`; tested across focus-change and slot-reuse in `test_input_dispatch_focus_isolation_and_hid`.
- [/] Terminal fallback can submit input from another window
  - P2, plan pass at `6a1376866`, `todo/06-desktop-foundation/TODO-03-input-system.md:78-79`
  - Recommendation: Define terminal eligibility using live window ownership and focus. Preserve the no-WM test harness explicitly. Test that Enter and other unhandled control keys cannot reach a background terminal.
  - Implemented: on a live desktop (`s_live_desktop == 1`), `input_dispatch()` delivers to `terminal_key_input()` only when `terminal_matches_window(focused, focused_gen)` holds and drops unhandled or unfocused keys (with `wm_destroy_window()` promoting the top surviving window and retiring controls/gallery handles); non-live headless/boot/test modes explicitly fall back to `terminal_key_input()` or `keyboard_console_push()`.
- [/] Deferring Ctrl+C changes which process group receives SIGINT
  - P2, plan pass at `6a1376866`, `todo/06-desktop-foundation/TODO-03-input-system.md:77-78`
  - Recommendation: Keep the existing IRQ-safe Ctrl+C handling at ingestion, or preserve the original foreground target with appropriate lifetime protection. Cover foreground changes between enqueue and dispatch for both keyboard sources.
  - Implemented: both PS/2 `kb_process_scancode()` and USB `keyboard_inject_hid_key()` retain immediate IRQ-safe `signal_ctrl_c()` at ingestion (and `input_dispatch()` handles synthetic `ascii == 3` events when invoked directly).

- [/] [design] Wide text can escape the textbox and hide its caret
  - P2, plan pass at `ef01d8481`, `src/desktop/controls.c:551-599`
  - Recommendation: Calculate the visible substring and scroll offset using measured glyph advances, clip drawing to the textbox interior, and test wide-character input through the new dispatch path with a guarded surface.
  - Implemented: `draw_textbox()` computes `scroll_offset` and `draw_len` from `ttf_measure_width()`, `draw_text_left()` clips the target surface to the textbox interior while keeping window stride, and `test_input_terminal_launch_and_reap_lifecycle` asserts 24 wide `'W'` chars never paint outside a 48px textbox on a guarded buffer.
- [/] [plan] The IF regression can pass without exercising IF=1 preservation
  - P3, plan pass at `ef01d8481`, `src/kernel/test/test_desktop.c:2480-2512`
  - Recommendation: Exercise both interrupt states explicitly in a context where enabling interrupts is safe. Capture IF immediately after each drain, check every callback against the expected state, assert the non-live drain consumed its event, and restore the original flags before reporting assertions.
  - Implemented: `test_input_key_event_queue_and_dispatch` explicitly tests IF=1 (checking every callback + post-drain RFLAGS) and IF=0 (asserting `nonlive_drained == 1` + post-drain RFLAGS) and restores original flags before reporting assertions.

- [/] [design] Mouse clicks select the wrong insertion point in proportional text
  - P2, plan pass at `76d681a2a`, `src/desktop/controls.c:906-926`
  - Recommendation: Resolve the clicked insertion boundary using the same measured prefix advances and scroll offset as draw_textbox(). Cover wide, narrow and horizontally scrolled text with click-then-edit tests.
  - Implemented: `ctrl_handle_mouse()` (`CTRL_TEXTBOX`) resolves clicks via nearest measured prefix advance from `scroll_offset` using the same `ctrl_measure_str()` helper as `draw_textbox()`, and `ctrl_set_text()` resets `scroll_offset = 0`; covered for wide `'W'`, narrow `'i'`, and horizontally scrolled click-then-edit in `test_input_terminal_launch_and_reap_lifecycle`.
- [/] [plan] The guarded textbox regression runs before fonts are initialized
  - P3, plan pass at `76d681a2a`, `src/kernel/test/test_desktop.c:3153-3166`
  - Recommendation: Run this regression with an initialized proportional font or a deterministic font fixture. Assert that all 24 characters reached the textbox, visible glyph pixels were painted, the caret is inside the interior, and surrounding pixels remain unchanged.
  - Implemented: `ctrl_test_set_measure_fn()` supplies deterministic proportional widths (`'W'=12`, `'i'=4`) before `ttf_mgr_init()`; test asserts all 24 `'W'` stored, visible glyph + caret pixels inside interior, and 0 out-of-bounds pixels.

- [/] [design] Odd-width glyphs select the wrong insertion boundary
  - P2, plan pass at `be445ca7e`, `src/desktop/controls.c:975-984`
  - Recommendation: Compare twice the relative click distance against the sum of adjacent prefix advances, or round the midpoint upward. Add click-then-edit assertions at pixels 3 and 4 of a 7-pixel glyph.
  - Implemented: `ctrl_handle_mouse()` compares `2 * rel_x < prev_w + next_w` and `test_input_terminal_launch_and_reap_lifecycle` asserts `rel_x=3` (-> index 0) and `rel_x=4` (-> index 1) on 7px glyphs.
- [/] [design] Focused textboxes still omit the specified active appearance and clear action
  - P2, plan pass at `be445ca7e`, `src/desktop/controls.c:567-608`
  - Recommendation: Apply the specified focused fill, rounded stroke and underline, reserve space for the focused nonempty clear button in both layout and hit-testing, and cover its appearance and clearing behavior.
  - Scoped to focus visual indicator work in §3 ("Focused control gets visual indicator") and `08-graphics-ui/TODO-04`.
- [/] [plan] The guarded rendering test bypasses production glyph clipping
  - P3, plan pass at `be445ca7e`, `src/desktop/controls.c:247-263`
  - Recommendation: Exercise the actual clipped surface with an initialized font or a deterministic rasterizer fixture that receives the same gfx_surface_t as production. Include a glyph extending beyond its advance and verify the surrounding guard pixels.
  - Implemented: test rasterizer now writes directly through the production clipped `gfx_surface_t ws` (`ws.width`/`ws.stride`), extending 2px past advance so removing `clip_w` or corrupting `stride` fails the guard-sentinel assertions.

- [/] [design] Hit-testing includes glyphs excluded from rendering
  - P2, plan pass at `06d4865ad`, `src/desktop/controls.c:972-990`
  - Recommendation: Share the measured visible range between rendering and hit-testing. Clamp clicks to its final insertion boundary and add a mixed-width click-then-edit regression.
  - Implemented: shared `textbox_visible_len()` bounds both `draw_textbox()` and `ctrl_handle_mouse()`, tested on `"WWiiW"` in `test_input_terminal_launch_and_reap_lifecycle`.
- [/] [design] Backspacing scrolled text can leave a nonempty textbox visibly blank
  - P2, plan pass at `06d4865ad`, `src/desktop/controls.c:616-643`
  - Recommendation: Reclaim available horizontal space after deletions by moving the visible start backward while the measured prefix still fits. Test backspacing through a scrolled suffix and verify remaining text stays visible.
  - Implemented: `draw_textbox()` pulls `scroll_offset` backward while remaining text fits in `caret_limit`, verified by 3-backspace regression on 24 `'W'`.
- [/] [plan] The guarded rasterizer test never reaches the clipping edge
  - P3, plan pass at `06d4865ad`, `src/kernel/test/test_desktop.c:3167-3199`
  - Recommendation: Use a measured run whose simulated ink crosses the interior edge, assert the padding retains its expected background, and verify that temporarily removing the width clip makes the test fail.
  - Implemented: test rasterizer extends +6px past advance (crossing `clip_w=48`) and test asserts the 4px right padding retains `CTRL_COLOR_TEXTBOX_BG`.

- [/] [design] A stale scroll offset can corrupt subsequent textbox edits
  - P1, plan pass at `dd7a913e7`, `src/desktop/controls.c:1006-1012`
  - Recommendation: Maintain scroll_offset <= cursor_pos <= text_len during edits and clamp the hit-testing start to the current text length. Add a regression that drains four backspaces, clicks before drawing, then inserts a character and verifies the complete string.
  - Implemented: `ctrl_handle_key()` maintains `scroll_offset <= cursor_pos` on Backspace and `ctrl_handle_mouse()` clamps `scroll_offset <= text_len`; tested with 4 backspaces + click-before-draw + insert `'y'`.
- [/] [plan] The WWiiW regression starts at offset 1 and selects index 5
  - P2, plan pass at `dd7a913e7`, `src/kernel/test/test_desktop.c:3232-3245`
  - Recommendation: Position the caret at zero before the first draw, while ctrl_set_text() still leaves scroll_offset at zero. Then draw, click the right edge and verify the expected insertion.
  - Implemented: `test_desktop.c` clicks left edge before the first draw so `scroll_offset == 0` and `cursor_pos == 0`, then draws and asserts `"WWiixW"`.
- [/] [design] The clipping surface still permits ink in the left padding
  - P2, plan pass at `dd7a913e7`, `src/desktop/controls.c:240-246`
  - Recommendation: Use an interior-origin surface with the original window stride and local drawing coordinates. Exercise negative left overhang in the fixture and assert both padding regions retain their background.
  - Implemented: `draw_text_left()` creates an interior-origin `gfx_surface_t` (`fb + ry*cw + rx`, `sub_w x sub_h`, stride `cw`); test rasterizer exercises `-2px` left and `+6px` right overhang and asserts both paddings stay `CTRL_COLOR_TEXTBOX_BG`.

## 3. Focus Model and Tab Navigation
Tab key cycles focus between controls within the focused window.

**Files:** `src/desktop/controls.c`

- [ ] Controls have a `tab_order` field (auto-assigned on creation, or explicit)
- [ ] Tab: focus next control in tab order; Shift+Tab: focus previous
- [ ] Focused control gets visual indicator (accent border or highlight)
- [ ] Enter key on focused button → trigger click callback
- [ ] Escape key → close dialog / cancel
- [ ] Commit

**Test checkpoint:** Open gallery → Tab cycles between button, textbox, scrollbar. Enter on button triggers click.

## 4. Global Hotkey Dispatch Table
Register system-wide hotkeys that intercept before window routing.

**Files:** `src/desktop/wm.c`, `include/desktop/wm.h`

- [ ] `struct hotkey { uint8_t scancode; uint16_t modifiers; void (*handler)(void); }`
- [ ] `wm_register_hotkey(scancode, modifiers, handler)` -- add to table
- [ ] Table checked first in `input_dispatch()` -- if match, call handler and consume event
- [ ] Register defaults: Alt+Tab, Alt+F4, Win+D, Win+L, PrintScreen
- [ ] Reconcile with `08-graphics-ui/TODO-08` §5, which also plans a hotkey table (`hotkeys.c`, `uint8_t` modifiers): keep one table and one modifier contract, with the other roadmap registering through it
  - `06-desktop-foundation/TODO-01` §4 already names TODO-08 §5 as the hotkey owner; this section's table would be a second one
  - Found by the `00-infrastructure/TODO-10-documentation-site.md` §16 review; verified at source
- [ ] Commit

**Test checkpoint:** Alt+F4 closes window. PrintScreen captures to file (placeholder log).

## 5. Bare-Metal Input Bugs (Focus + Mouse)
Fix two input issues observed on bare metal (i5-4210U laptop, 2026-03-31):

**Files:** `src/desktop/wm.c`, `src/desktop/terminal.c`, `src/kernel/drivers/mouse.c`

### Bug A: Mouse pointer jumps when crossing window boundaries
The cursor visibly jumps or moves irregularly when it moves over a window. Likely cause: compositor hit-test or coordinate translation has an off-by-one or stale-rect issue at window edges. The WM may be switching between "window drag" and "desktop" coordinate spaces incorrectly.

- [ ] Audit `wm_handle_mouse()` -- check hit-test at window boundary transitions
- [ ] Check if mouse delta is being applied twice (raw + compositor) during window crossings
- [ ] Verify cursor coordinates are clamped to screen bounds during fast movement
- [ ] Test: move mouse smoothly across window edges -- no jumps

### Bug B: Keyboard input delayed or requires click on Command Prompt
When the terminal window is visually focused, typing either appears after a 1-2 second delay, or doesn't appear until the user clicks on the terminal. Likely cause: keyboard events are not being routed to the terminal because the WM focus state doesn't match the visual state, or the terminal's key handler isn't being called on every key event.

- [ ] Audit keyboard event routing: today the ISR sends every key to `terminal_key_input()` whenever `terminal_is_open()` (`keyboard.c`), with no WM focus check; route through the §2 pipeline
- [ ] Check if `wm_get_focused_window()` returns the terminal after it's created (may lose focus to gallery)
- [ ] Check if terminal has a key event handler registered with the WM
- [ ] Verify no event queue overflow or stale event coalescing drops keystrokes
- [ ] Test: type immediately after boot without clicking -- text appears instantly

- [ ] Clear the terminal's handle when its window is destroyed by the caption close button or Alt+F4: only `terminal_close()` resets `term_handle` (`terminal.c:128-133`)
  - Afterwards `terminal_is_open()` stays 1, keys still route to the dead terminal (`keyboard.c:286-292`), and Start > Terminal cannot reopen it (`terminal.c:88-89`); a candidate cause of Bug B
  - Found while writing the docs pages (`00-infrastructure/TODO-10-documentation-site.md` §16); verified at source, not reproduced at runtime
- [ ] Check `task_create(shell_loader_func, "cmd.exe")` failure in `src/kernel/main/boot_desktop.c:1019` and route to `terminal_report_shell_failure(0, ...)` (filed during §2 review while `boot_desktop.c` was leased by another lane)
- [ ] Commit: `"desktop: fix bare-metal input bugs -- mouse jump + keyboard focus"`

**Test checkpoint:** Mouse moves smoothly across window edges on bare metal. Typing in terminal works immediately without clicking. Test on: bare metal i5-4210U, QEMU.

**Regression risk:** LOW -- input routing changes. If focus breaks, windows stop receiving events. Rollback: revert to current ad-hoc routing.

---

## OS Comparison

| ⭐  | Feature           | 🪟 Win11          | 🐧 Linux (Wayland) | 🚀 Impossible OS |
| --- | ----------------- | ----------------- | ------------------ | ---------------- |
| 💎  | Modifier tracking | ✅ Full           | ✅ Full            | ⬜ §1            |
| 💎  | Tab navigation    | ✅ Built-in       | ✅ Built-in        | ⬜ §3            |
| 💎  | Global hotkeys    | ✅ RegisterHotKey | ✅ XGrabKey        | ⬜ §4            |
