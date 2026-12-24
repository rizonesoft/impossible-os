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

| ⭐  | Order | Deliverable                                                                                                      | Depends On | Status |
| --- | :---: | ---------------------------------------------------------------------------------------------------------------- | ---------- | :----: |
| 💎  |   1   | Modifier key tracking                                                                                            | --         |  [x]   |
| 💎  |   2   | Key event struct + dispatch pipeline                                                                             | §1         |  [ ]   |
| 💎  |   3   | Focus model and Tab navigation                                                                                   | §2         |  [ ]   |
| 💎  |   4   | Global hotkey dispatch table                                                                                     | §2         |  [ ]   |
| 💎  |   5   | Bare-metal input bugs (focus + mouse)                                                                            | §2, §3     |  [ ]   |
| 💎  |   6   | Review follow-up: Key Event Struct + Dispatch Pipeline -- 2 remaining cross-subsystem items (of 3 at chain stop) | §2         |  [ ]   |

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

**Release:** 1

Route keyboard events through a unified pipeline: global hotkeys → focused window → focused control.

**Files:** `include/kernel/input.h`, `include/kernel/drivers/keyboard.h`, `include/desktop/wm.h`, `include/desktop/terminal.h`, `src/kernel/drivers/keyboard.c`, `src/desktop/wm.c`, `src/desktop/terminal.c`, `src/kernel/test/test_desktop.c`, `docs/desktop/input-system.md`

- [/] `struct key_event { uint8_t scancode; char ascii; uint16_t modifiers; uint8_t pressed; }`
  - Defined in `include/kernel/input.h` with `extended` flag to distinguish `0xE0`-prefixed keys (arrows, PrintScreen) from base Set 1 scancodes.
- [/] Keyboard ISR builds `key_event` and pushes to event queue
  - Both PS/2 `kb_process_scancode()` (make + break + `0xE0` arrows) and USB HID `keyboard_inject_hid_key()` (via `hid_usage_to_set1[]` + arrows) push `struct key_event` into the IRQ-safe 512-entry ring buffer (`input_push_key_event()`); HID break events remain scoped to `01-boot-platform/TODO-17 §7`.
- [/] `input_dispatch(key_event)`: global hotkeys → WM → focused window → focused control → terminal
  - Implemented in `src/desktop/wm.c` under IF-preserving atomic `s_dispatch_busy` with `input_set_hotkey_handler()` hook for §4, focused-control dispatch (`ctrl_handle_key()`, with extended Delete translated to `0x7F` for controls only), generation-checked focused-terminal routing (`terminal_matches_window()`, `terminal_on_window_destroyed()` separating window ownership from live shell session ownership, `terminal_launch_from_desktop()` with terminal-specific `term_input_session_gen` + ring reset preserving unrelated windows, visible failure diagnostics, and `task_cleanup()` reap for exited/failed shells; scheduler `TASK_MAX` PID-slot recycling is tracked in `03-memory-concurrency/TODO-06-scheduler-enhancement.md §13`, `gallery_on_window_destroyed()`, and `ctrl_destroy_all()` during `closing` teardown), and explicit non-live-desktop fallback (`keyboard_console_push()` / headless terminal).
  - Drained exclusively from pre-render `wm_needs_redraw()` on a live desktop (with ingestion-time `(window, generation, focus_rev)` validation and non-dragging `terminal_is_dirty()` repaint wakeup), and on demand via `input_drain_key_events_on_demand()` from `terminal_trygetchar()` / `keyboard_trygetchar()` in non-live headless/boot/test modes.
- [/] If no consumer handles the event, drop it
  - Key releases (`pressed == 0`), non-character keys, and unhandled keys on a non-terminal focused window (e.g. Enter in a gallery textbox) return 0 and never leak to a background terminal or console ring.
- [/] Commit

**Test checkpoint:** Keyboard input reaches terminal via dispatch pipeline (same behavior as before, but through new path). Automated kernel tests in `test_desktop.c` (`test_input_key_event_queue_and_dispatch`, `test_input_dispatch_focus_isolation_and_hid`) verify queue/overflow, `extended` flag, release dropping, global hotkey hook interception, USB HID routing into a focused textbox without leaking Enter to a background terminal, and generation-checked Alt+F4 target preservation.

- [/] Headless mode permanently stops queued keyboard delivery
  - P2, plan pass at `6a1376866`, `todo/06-desktop-foundation/TODO-03-input-system.md:77-82`
  - Recommendation: Define a non-rendering dispatch path for headless operation and an explicit handover when the compositor starts. Test real IRQ-style enqueue and consumption without advancing a frame.
  - Implemented: `terminal_trygetchar()` and `keyboard_trygetchar()` (and `keyboard_getchar()`) call `input_drain_key_events_on_demand()` (gated under IF-preserving atomic `s_dispatch_busy` on `!s_live_desktop`) before reading their 1024-byte ring buffers, so headless `sys_read(STDIN_FD)` and pre-desktop callers drain queued IRQ/HID events without needing a running compositor frame loop.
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

- [/] [plan] The IF regression can pass without exercising IF=1 preservation
  - P3, plan pass at `ef01d8481`, `src/kernel/test/test_desktop.c:2480-2512`
  - Recommendation: Exercise both interrupt states explicitly in a context where enabling interrupts is safe. Capture IF immediately after each drain, check every callback against the expected state, assert the non-live drain consumed its event, and restore the original flags before reporting assertions.
  - Implemented: `test_input_key_event_queue_and_dispatch` explicitly tests IF=1 (checking every callback + post-drain RFLAGS) and IF=0 (asserting `nonlive_drained == 1` + post-drain RFLAGS) and restores original flags before reporting assertions.
- [/] Textbox layout, clipping, hit-testing, and scroll pullback -> XREF: `06-desktop-foundation/TODO-04-control-library.md §6`
  - Filed as a `Spawned-by` follow-up section in `TODO-04` §6 so §2 stays strictly scoped to the key-event struct and dispatch pipeline.

- [/] [plan] Live compositor cuts off keyboard fallback after terminal creation fails
  - P2, plan pass at `dc2465b37`, `src/desktop/wm.c:922-946`
  - Recommendation: Represent failed boot-window creation explicitly and preserve console keyboard delivery in that degraded mode without forwarding keys from focused application controls. Test actual PS/2 and HID delivery after live compositor ownership begins.
  - Implemented: `terminal_open()` records explicit `term_open_failed` state exposed via `terminal_needs_console_fallback()`, `input_dispatch_core()` preserves `keyboard_console_push()` in live degraded mode unless a focused control owns the window (`ctrl_has_focused_control()`), and `test_input_terminal_launch_and_reap_lifecycle()` verifies live PS/2 + USB HID console delivery and focused-control isolation.
- [/] [plan] Non-character events can exhaust headless type-ahead capacity
  - P2, plan pass at `dc2465b37`, `src/kernel/drivers/keyboard.c:250-255`
  - Recommendation: Preserve character capacity under non-character pressure through a bounded headless consumer or an explicit queue admission policy. Add a regression that injects repeated unhandled function keys followed by printable input and Enter before the first stdin read.
  - Implemented: `input_push_key_event()` caps disposable non-character events past slot 256 across both headless and live modes (exempting character-producing press events, Alt+F4, and focused-control extended Delete) paired with both 1024-byte downstream rings (`TERM_INPUT_BUF` and `KB_BUFFER_SIZE`), and `test_input_key_event_queue_and_dispatch()` verifies 600 unhandled PS/2 F5 events followed by `dir\n` deliver intact.

- [/] [plan] Recovering the terminal hides the live shell's partially entered command
  - P2, plan pass at `c57b1c547`, `src/desktop/terminal.c:261-277`
  - Implemented: `terminal_open()` detects degraded-to-window handover (`term_open_failed && !term_session_active && term_has_live_shell()`), clears `term_open_failed`, clears stranded `kb_buf` bytes via `keyboard_console_clear()`, and injects `0x03` (Ctrl+C) into `input_ring` before publishing `term_session_active = 1` so `cmd.exe`'s `readline()` cancels any hidden partial line and prints a fresh prompt; tested in `test_input_terminal_launch_and_reap_lifecycle()`.
- [/] [plan] Invalidated boot events still occupy the reserved character capacity
  - P2, plan pass at `c57b1c547`, `src/desktop/terminal.c:183-190`
  - Implemented: `term_reset_input_session()` calls `input_reclaim_stale_terminal_events(new_gen)` to compact `s_key_evt_ring` in place under `s_key_evt_lock`, freeing stale terminal/pre-session slots while preserving queued events for unrelated windows; tested in `test_input_key_event_queue_and_dispatch()`.

- [/] [plan] Failed terminal creation bypasses pre-session input isolation
  - P2, plan pass at `4109d0c70`, `src/desktop/terminal.c:256-260`
  - Implemented: failed boot `terminal_open()` calls `term_reset_input_session()` and `keyboard_console_clear()`, and non-live console delivery in `input_dispatch_core()` enforces `target_term_session_gen`; tested in `test_input_terminal_launch_and_reap_lifecycle()`.
- [/] [plan] Reclamation preserves stale Welcome-window events that headless dispatch cannot use
  - P2, plan pass at `4109d0c70`, `src/kernel/drivers/keyboard.c:322-326`
  - Implemented: `struct queued_key_event` records `captured_live`, and `input_reclaim_stale_terminal_events()` preserves stale non-terminal events only when `captured_live || ctrl_has_focused_control(target_window)`, reclaiming incidental Welcome-focused boot events; tested in `test_input_key_event_queue_and_dispatch()`.

- [/] [plan] Failed terminal retries desynchronize an existing fallback shell
  - P2, plan pass at `1ae4d6caf`, `src/desktop/terminal.c:256-261`
  - Implemented: `terminal_open()` resets the input session and clears `kb_buffer` only on initial entry into degraded mode (`term_open_failed` 0->1 and `!term_has_live_shell()`), preserving session generation and pending console/queued suffix on failed retries; tested in `test_input_terminal_launch_and_reap_lifecycle()`.

- [/] [plan] A full dispatch batch silently truncates accepted terminal input
  - P2, plan pass at `7131fa3d3`, `src/desktop/wm.c:1018-1025`
  - Implemented (superseded backpressure prototype): `TERM_INPUT_BUF` and `KB_BUFFER_SIZE` expanded to 1024 bytes (1023 usable > 512 `KEY_EVENT_QUEUE_SIZE`) with atomic admission capacity reservation (`s_key_evt_shell_chars` + `input_deliver_*_char_reserved()`), so every accepted shell character fits without truncation; verified across 269-byte and 1023-byte boundary readbacks in `test_input_key_event_queue_and_dispatch()`.

- [/] [plan] Focus changes discard an accepted backpressured command suffix
  - P2, plan pass at `acddb8cad`, `src/desktop/wm.c:929-934`
  - Recommendation: Separate initial focus validation from retries of input already accepted for a terminal session. Preserve the validated destination across backpressure until its session expires, or explicitly cancel the partial line on invalidation. Test a full ring with an intervening Gallery focus change and return.
  - Implemented (superseded shared-queue backpressure): replaced with 1024-byte downstream rings and admission capacity reservation so each drain empties the shared queue cleanly without retaining backpressured shell suffixes across focus switches.
- [/] [plan] First live compositor drain drops pending boot-shell input
  - P2, plan pass at `acddb8cad`, `src/desktop/wm.c:143-151`
  - Recommendation: Define an atomic handover for queued non-live input that preserves its original shell destination and session, including events held by downstream backpressure. Add a regression with Gallery focused, a partially delivered boot command, and live ownership beginning before its suffix drains.
  - Implemented: `input_dispatch_core()` routes queued events using ingestion-time `captured_live` (`event_live = has_target ? captured_live : live`) so pre-takeover boot commands complete delivery to their original shell destination across live compositor takeover while post-takeover Gallery keys stay isolated; tested in `test_input_key_event_queue_and_dispatch()`.

- [/] [plan] Both live-terminal regression fixtures discard the input they expect to verify
  - P2, plan pass at `06b02bdd6`, `src/kernel/test/test_desktop.c:2599-2617`
  - Recommendation: Install the existing mock shell operations and register a live mock PID in both fixtures. Assert that the terminal ring actually reaches capacity and that the first drain leaves the expected suffix pending. Run the desktop tests with both fixtures enabled.
  - Implemented: registered live mock shell `bp_mock_shell_is_alive` (PID 200) in both live-terminal fixtures and verified full 1023-byte ring capacity, admission rejection, and byte-exact recovery readback.
- [/] [plan] A full shell ring blocks keyboard delivery to unrelated focused controls
  - P2, plan pass at `06b02bdd6`, `src/desktop/wm.c:1044-1052`
  - Implemented (superseded per-destination skip): replaced with admission capacity reservation + pop-before-dispatch so a full shell ring rejects excess shell presses at admission and never leaves blocked events in the shared queue; verified with immediate Gallery textbox delivery while the 1023-byte terminal ring is full.

- [/] [plan] Newly queued shell input can overtake a blocked command
  - P2, plan pass at `99a0fe15b`, `src/desktop/wm.c:1047-1059`
  - Recommendation: Resolve the destination before attempting insertion and enforce blocked_dest for every event targeting that destination, including newly admitted events. Add a deterministic regression that frees one downstream slot and enqueues another character during a blocked drain, then verifies exact FIFO order.
  - Implemented (superseded blocked_dest skip): replaced with atomic pop-before-dispatch + admission capacity reservation (`s_key_evt_shell_chars` held through atomic delivery) so events always drain in strict FIFO order without overtaking.
- [/] [plan] A saturated shell backlog still prevents all Gallery keyboard input
  - P2, plan pass at `99a0fe15b`, `src/kernel/drivers/keyboard.c:260-275`
  - Recommendation: Separate blocked shell storage from interactive event admission, or reserve capacity for unrelated destinations while preserving already accepted shell bytes. Extend the live Gallery regression to saturate both the downstream ring and shared queue before switching focus, and verify textbox delivery before any shell read.
  - Implemented (superseded live 256-slot shell cap): admission capacity reservation rejects excess shell presses when the 1023-byte downstream ring is full, keeping the shared queue free for Gallery textbox input without any shell read.

- [/] [plan] PS/2 releases halve live terminal type-ahead capacity
  - P2, plan pass at `456744d6c`, `src/kernel/drivers/keyboard.c:272-284`
  - Recommendation: Account for character-producing presses separately from disposable releases and non-character events while retaining interactive capacity. Test 255 complete PS/2 make/break pairs before one live drain and verify exact character delivery.
  - Implemented: `TERM_INPUT_BUF = 1024` / `KB_BUFFER_SIZE = 1024` + unified non-character admission cap past slot 256 (exempting character presses, Alt+F4, and focused-control Delete) preserves full printable type-ahead under mixed F5 + PS/2 make/break bursts; tested in `test_input_key_event_queue_and_dispatch()`.
- [/] [plan] Boot backlog bypasses the live interactive reservation
  - P2, plan pass at `456744d6c`, `src/kernel/drivers/keyboard.c:264-290`
  - Recommendation: Provide independent interactive admission capacity across mode transitions, preserving previously accepted shell bytes. Add a takeover regression with a full downstream ring and 512 pending non-live character presses, then require immediate Gallery delivery before a shell read.
  - Implemented (superseded independent-admission backpressure design): removing shared-queue backpressure and enforcing admission capacity reservation ensures the bounded 512-event `wm_needs_redraw()` drain (which runs BEFORE `wm_handle_mouse()` focus transitions) transfers the initial pre-takeover backlog into the 1024-byte downstream rings so subsequent Gallery input is admitted and delivered independently even with a full 1023-byte terminal ring; verified with 511 occupied downstream bytes + 512 queued shell presses -> compositor drain -> independent Gallery `"go"` delivery -> exact 1023-byte FIFO readback in `test_input_key_event_queue_and_dispatch()`.
- [/] [plan] Asynchronous reclamation can replay an already applied textbox edit
  - P2, plan pass at `456744d6c`, `src/desktop/wm.c:1059-1081`
  - Implemented: `input_drain_key_events_locked()` pops each event atomically via `input_pop_key_event_targeted()` BEFORE dispatching, eliminating peek-then-consume offset drift and replay under concurrent `input_reclaim_stale_terminal_events()`.

- [/] [plan] Pop-before-dispatch silently discards accepted command suffixes
  - P2, plan pass at `9abd867ae`, `src/desktop/wm.c:1019-1033`
  - Recommendation: Reserve downstream capacity when accepting shell input or retain undelivered bytes in a separate session-bound FIFO. Keep Gallery dispatch independent. Extend the saturation regression to verify every accepted shell byte in order after the reader resumes, including across boot takeover.
  - Implemented: `input_push_key_event()` reserves downstream ring capacity under `s_key_evt_lock` (`s_key_evt_shell_chars` vs `terminal_input_free_space()` / `kb_buffer_free_space()`), `input_deliver_terminal_char_reserved()` / `input_deliver_console_char_reserved()` atomically insert and retire the reservation, and `test_input_key_event_queue_and_dispatch()` verifies full 1023-byte recovery readback, in-flight reservation rejection, and independent Gallery delivery.
- [/] [plan] Live non-character traffic can still displace printable input
  - P2, plan pass at `9abd867ae`, `src/kernel/drivers/keyboard.c:255-269`
  - Recommendation: Account for disposable releases and unhandled non-character traffic separately from character admission in live mode. Add a mixed PS/2 regression that verifies the printable sequence and terminating Enter survive while retaining the existing 255-pair behavior.
  - Implemented: unified the non-character admission cap past slot 256 across both headless and live modes (exempting character presses, Alt+F4, and focused-control extended Delete), verified by the live 2-F5 + 254-pair + Enter burst and 256-F5 focused-textbox Delete regressions in `test_input_key_event_queue_and_dispatch()`.

- [/] [plan-delivery] Saturation regression never verifies accepted bytes after recovery
  - P3, completion pass at `c4ffc7a60`, `src/kernel/test/test_desktop.c:2663-2729`
  - Recommendation: Fill each downstream ring to a known remaining capacity, enqueue distinguishable accepted bytes, reject excess input, resume reading and compare every byte in order. Repeat across compositor takeover while verifying independent Gallery delivery.
  - Implemented: extended the live saturation regression in `test_input_key_event_queue_and_dispatch()` to read back and verify all 1023 bytes (`1021` `'x'` + `'z'` + `'a'`) in exact FIFO order after rejecting excess admission, then re-saturating before verifying independent Gallery textbox delivery.
- [/] [record] Section 2 describes removed backpressure machinery as implemented
  - P3, completion pass at `c4ffc7a60`, `todo/06-desktop-foundation/TODO-03-input-system.md:145-192`
  - Recommendation: Mark superseded mechanisms explicitly, document the final reservation and delivery contract, and reconcile the outstanding items with the actual regression evidence before stamping.
  - Implemented: marked all superseded backpressure notes explicitly and reconciled every §2 plan/completion entry with the final 1024-byte ring + atomic admission reservation + pop-before-dispatch contract.
- [/] [record] Follow-up counts an already corrected interrupt-state defect as open
  - P3, completion pass at `c4ffc7a60`, `todo/06-desktop-foundation/TODO-03-input-system.md:258-268`
  - Recommendation: Reconcile the interrupt-state entry against the final implementation and regression, update the section 6 impact statement and implementation-order count, and retain the genuinely outstanding USB and scheduler obligations.
  - Implemented: marked the already-fixed interrupt-state item `[/]` in §6 with its `wm.c` + `test_desktop.c` evidence and updated §6's user-impact line to reflect the two genuinely remaining cross-subsystem obligations (USB HID modifier publication and scheduler `TASK_MAX` slot recycling).

- [/] Saturation recovery remains untested on console and across takeover
  - P3, reconciliation pass at `44d4dc021`, `src/kernel/test/test_desktop.c:2701-2718`
  - Recommendation: Exercise both downstream rings at capacity with distinguishable accepted suffixes and rejected excess input. Repeat the terminal boundary case with the suffix queued before compositor takeover, verify independent Gallery delivery, then compare every accepted byte.
  - Implemented: extended `test_input_key_event_queue_and_dispatch()` in `src/kernel/test/test_desktop.c` with both a 1023-byte console-ring saturation/rejection/readback recovery fixture (`1020` `'c'` + `"ok\n"`) and a 1023-byte terminal boot-takeover boundary fixture (`1020` `'p'` + `"ir\n"`, excess rejected, independent live Gallery `"go"` delivery, full byte-exact FIFO readback).
- [/] Reconciliation claims exceed the corrected implementation record
  - P3, reconciliation pass at `44d4dc021`, `todo/06-desktop-foundation/TODO-03-input-system.md:200-207`
  - Recommendation: Reconcile the remaining dispatch and capacity descriptions with s_dispatch_busy, the shared 256-slot non-character threshold and both 1024-byte downstream rings. Correct the diagram and distinguish the two remaining section 6 obligations from the original three findings.
  - Implemented: reconciled all remaining `s_dispatch_busy`, shared 256-slot non-character threshold, and 1024-byte `TERM_INPUT_BUF` / `KB_BUFFER_SIZE` descriptions in `TODO-03` and `docs/desktop/input-system.md` (including the mermaid diagram) and updated the §6 Implementation Order row to distinguish the 2 remaining cross-subsystem items from the 3 at chain stop.

- [/] Physical USB modifier-only reports still bypass combined modifier tracking
  - P2, reconciliation pass at `47bb8b716`, `src/kernel/drivers/xhci_dev.c:1396-1415`
  - Recommendation: Publish validated per-device modifier updates before processing new usages, release the source on teardown and exercise mixed-device input through the physical parser.
  - Tracked in §6 ("Physical USB modifier-only reports bypass combined modifier tracking") and owned by `01-boot-platform/TODO-17-xhci-usb-boot.md §7` (outside §2 lease; `keyboard_usb_update_modifiers()` / `keyboard_usb_source_release()` are already shipped).
- [/] Repeated shell replacement permanently consumes scheduler slots
  - P2, reconciliation pass at `47bb8b716`, `src/kernel/sched/task.c:832-837`
  - Recommendation: Implement scheduler-owned slot reuse with stable task identity and verify more than TASK_MAX replacement cycles followed by unrelated task creation.
  - Tracked in §6 ("Repeated shell replacement exhausts scheduler task slots") and owned by `03-memory-concurrency/TODO-06-scheduler-enhancement.md §13` (outside §2 lease; `terminal.c` already calls `task_cleanup()` on exited/failed shells).
- [/] Takeover regression leaves shared-queue saturation untested
  - P3, reconciliation pass at `47bb8b716`, `src/kernel/test/test_desktop.c:2781-2803`
  - Recommendation: Add a takeover case with 511 occupied downstream bytes and 512 queued shell characters. Verify the promised interactive admission behavior and exact shell readback, or explicitly reconcile the plan with the enforced compositor ordering.
  - Implemented: reconciled the §2 takeover note (line 182) with the enforced compositor ordering (`wm_needs_redraw()` drains `s_key_evt_ring` before `wm_handle_mouse()` can change focus on a live desktop), alongside the 1023-byte takeover boundary + independent live Gallery `"go"` regression in `test_input_key_event_queue_and_dispatch()`.
- [/] Public input contract still describes obsolete capacity and admission rules
  - P3, reconciliation pass at `47bb8b716`, `include/kernel/input.h:41-63`
  - Recommendation: Document the 512-event queue, 256-event disposable traffic threshold, 1023 usable downstream bytes and every admission rejection condition.
  - Implemented: updated `KEY_EVENT_QUEUE_SIZE` and `input_push_key_event()` contract comments in `include/kernel/input.h` to document the 512-event queue, 256-event disposable traffic threshold, 1023 usable downstream bytes (`TERM_INPUT_BUF` / `KB_BUFFER_SIZE`), damaged-line rejection, terminator conversion to `0x03`, confirmed delivery clearing, and empty-buffer console cancellation before serial fallback.

- [/] Physical USB modifier-only reports still bypass combined tracking
  - P2, reconciliation pass at `c55c07224`, `src/kernel/drivers/xhci_dev.c:1396-1415`
  - Recommendation: Complete the existing TODO-17 section 7 work to publish per-device modifier changes and release sources on teardown.
  - Tracked in §6 ("Physical USB modifier-only reports bypass combined modifier tracking") and owned by `01-boot-platform/TODO-17-xhci-usb-boot.md §7` (outside §2 lease).
- [/] Repeated shell replacement still exhausts task slots
  - P2, reconciliation pass at `c55c07224`, `src/kernel/sched/task.c:832-837`
  - Recommendation: Complete scheduler-owned slot recycling with stable process identity under the existing TODO-06 section 13 obligation.
  - Tracked in §6 ("Repeated shell replacement exhausts scheduler task slots") and owned by `03-memory-concurrency/TODO-06-scheduler-enhancement.md §13` (outside §2 lease).
- [/] Takeover reconciliation overstates the bounded drain guarantee
  - P3, reconciliation pass at `c55c07224`, `todo/06-desktop-foundation/TODO-03-input-system.md:179-182`
  - Recommendation: Document the actual bounded-drain guarantee and explicitly supersede the independent-admission requirement. Exercise takeover with 511 occupied downstream bytes and 512 queued shell presses through the compositor ordering, then verify Gallery delivery and exact shell readback.
  - Implemented: documented the 512-event bounded-drain guarantee and superseded the independent-admission requirement at line 182, and updated the takeover regression in `src/kernel/test/test_desktop.c` to pre-fill 511 downstream bytes + queue 512 shell presses through the compositor drain ordering before verifying independent Gallery `"go"` delivery and exact 1023-byte FIFO readback.

- [/] [plan-delivery] Takeover regression bypasses the production dispatch entry point
  - P3, completion pass at `9cfacd64c`, `src/kernel/test/test_desktop.c:2798-2802`
  - Recommendation: Replace the manual ownership switch and drain with wm_needs_redraw(), assert live ownership and an empty shared queue, then retain the independent Gallery delivery and exact 1023-byte readback assertions.
  - Implemented: updated the 511+512 takeover saturation regression in `src/kernel/test/test_desktop.c` to invoke `wm_needs_redraw()` directly and assert `input_is_live_desktop() == 1`, `input_key_queue_pending() == 0`, and `terminal_input_free_space() == 0`.
- [/] [record] Section 2 cites removed dispatch code and incorrect follow-up locations
  - P3, completion pass at `9cfacd64c`, `todo/06-desktop-foundation/TODO-03-input-system.md:221-242`
  - Recommendation: Update the implementation references to input_dispatch_core() and replace the stale numeric follow-up pointers with section 6 and the corresponding item titles.
  - Implemented: updated references to `input_dispatch_core()` and replaced stale numeric follow-up pointers with §6 item titles.
- [/] [record] Section 5 still lists section 2's delivered routing and teardown work as missing
  - P3, completion pass at `9cfacd64c`, `todo/06-desktop-foundation/TODO-03-input-system.md:294-302`
  - Recommendation: Credit section 2 for the delivered routing and window teardown, remove the obsolete present-tense diagnoses, and retain the unresolved bare-metal verification and boot task-creation failure work.
  - Implemented: updated §5 Bug B to credit §2 for queued dispatch routing and `terminal_on_window_destroyed()` window teardown while keeping bare-metal verification and the `boot_desktop.c` task-creation check open.
- [/] A 255-character input executes without Enter (carried from main `1049d0798`: `readline` in `user/cmd.c` ends only at Enter, Ctrl+C or EOF; an overflowed line is refused whole with "The input line is too long.")
  - P2, plan pass on main at `51e9bcd71`, `user/cmd.c:67-75`
- [/] Main round findings (physical Ctrl+C shell cancel, admission overflow command refusal, wrapped-line backspace, dispatch return status, and in-flight reclamation reservation preservation)
  - P2/P3, round pass on main at `1049d0798` (`20261214-092241-2321800-round.out`)
  - Implemented: PS/2 and USB HID Ctrl+C enqueue `0x03` in FIFO order when no foreground process group exists (`pgroup_foreground_snapshot()`), per-destination admission-overflow damage state converts the next terminator to `0x03` on both terminal and console rings, `terminal.c` tracks `term_row_wrapped[]` for multi-row backspace preserving hard-newline prompt boundaries, `terminal_key_input()`/`keyboard_console_push()`/`input_deliver_*_char_reserved()`/`input_dispatch_core()` propagate insertion status, `input_reclaim_stale_terminal_events()` subtracts only discarded queued reservations, and `test_input_ctrl_c_overflow_wrap_and_dispatch_rc` covers all paths (`boot_desktop.c:1018-1021` stays filed in §5/§6 while leased by `lane-11`).

- [/] [plan-delivery] Serial Enter bypasses console overflow cancellation
  - P2, completion pass at `2489b3bd0`, `src/kernel/drivers/keyboard.c:506-526`
  - Recommendation: Enforce damaged-line cancellation at the shared console input boundary for both keyboard and serial consumers. Add a regression that overflows keyboard admission, drains the accepted prefix, supplies serial Enter and verifies cancellation followed by intact recovery.
  - Implemented: `keyboard_trygetchar()` emits `0x03` (Ctrl+C) and clears `s_console_line_damaged` at the empty-buffer boundary before returning `0` so `syscall.c` / `nt_syscall.c` never fall through to `serial_trygetchar()` with an uncancelled truncated prefix; verified in `test_input_ctrl_c_overflow_wrap_and_dispatch_rc`.
- [/] [record] Published admission contract omits damaged-line rejection
  - P3, completion pass at `2489b3bd0`, `todo/06-desktop-foundation/TODO-03-input-system.md:230-233`
  - Recommendation: Document damaged-line rejection, terminator conversion and confirmed cancellation in input.h, then reconcile the section 2 implementation note with that contract.
  - Implemented: documented damaged-line rejection, terminator conversion to `0x03`, confirmed cancellation, and empty-buffer console boundary cancellation in `include/kernel/input.h` and reconciled the §2 note above.

## 3. Focus Model and Tab Navigation

**Release:** 1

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

**Release:** 1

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

**Release:** 1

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

- [/] Audit keyboard event routing on bare metal (§2 delivered queued `struct key_event` / `input_dispatch()` routing with WM focus checks; verify live bare-metal delivery)
- [ ] Check if `wm_get_focused_window()` returns the terminal after it's created (may lose focus to gallery)
- [ ] Check if terminal has a key event handler registered with the WM
- [ ] Verify no event queue overflow or stale event coalescing drops keystrokes
- [ ] Test: type immediately after boot without clicking -- text appears instantly

- [/] Clear the terminal's handle when its window is destroyed by the caption close button or Alt+F4 (verify on bare metal)
  - §2 delivered `terminal_on_window_destroyed()` called from `wm_finish_destroy_slot()`, clearing `term_handle`/`term_window_gen` while keeping live shell ownership separate.
- [ ] Check `task_create(shell_loader_func, "cmd.exe")` failure in `src/kernel/main/boot_desktop.c:1019` and route to `terminal_report_shell_failure(0, ...)` (filed during §2 review while `boot_desktop.c` was leased by another lane)
- [ ] Commit: `"desktop: fix bare-metal input bugs -- mouse jump + keyboard focus"`

**Test checkpoint:** Mouse moves smoothly across window edges on bare metal. Typing in terminal works immediately without clicking. Test on: bare metal i5-4210U, QEMU.

**Regression risk:** LOW -- input routing changes. If focus breaks, windows stop receiving events. Rollback: revert to current ad-hoc routing.

---

## 6. Review follow-up: Key Event Struct + Dispatch Pipeline

**Release:** 1

> **Spawned-by:** section 2 (review)

> **User impact:** Physical USB modifier-only reports (`xhci_dev.c`) and repeated shell replacement exhausting scheduler `TASK_MAX` slots (`task.c`) remain open cross-subsystem follow-ups until this section (or their owning roadmaps `TODO-17 §7` / `TODO-06 §13`) lands; the dispatch interrupt-state defect is already fixed in §2.

Section 2 (Key Event Struct + Dispatch Pipeline) stopped its review chain (the spiral detector) with these findings open. Filed by `scripts/review_spawn.py`; fix them as one change, not case by case.

- [ ] Drive a 255-character and a longer burst through the real `cmd.exe` and assert one command runs at Enter, and an overflowed line is refused (plan pass on main, 2026-12-14)
- [ ] Check `task_create(shell_loader_func, "cmd.exe")` failure in `src/kernel/main/boot_desktop.c:1018-1021` and route to `terminal_report_shell_failure(0, ...)` (round pass on main, 2026-12-14; `boot_desktop.c` leased by `lane-11`)
- [ ] Defer `serial_trygetchar()` in `syscall.c` and `nt_syscall.c` while `keyboard_console_recovery_pending()` is non-zero
  - `src/kernel/sched/syscall.c:68-70` and `src/kernel/nt/nt_syscall.c:696-697` are leased by `lane-11`; `keyboard_console_recovery_pending()` is already shipped and tested in `keyboard.h`/`keyboard.c`/`test_desktop.c`.
- [/] Dispatch unlock changes the caller's interrupt state
  - P2, round pass at `3052bfe1a`, `src/desktop/wm.c:982-1000`
  - Recommendation: Use consumer serialization that preserves incoming IF and permits interrupts during dispatch when originally enabled. Ensure preemption cannot strand the owner. Apply the same correction to input_dispatch() and input_set_live_desktop().
  - Already fixed in §2 (`s_dispatch_busy` atomic serialization + IF-aware `input_drain_key_events_on_demand()` in `src/desktop/wm.c`, verified by explicit IF=1/IF=0 assertions in `test_input_key_event_queue_and_dispatch()`).
- [ ] Physical USB modifier-only reports bypass combined modifier tracking
  - P2, round pass at `3052bfe1a`, `src/kernel/drivers/xhci_dev.c:1396-1415`
  - Recommendation: Publish valid per-device modifier reports through keyboard_usb_update_modifiers(), release each source on teardown and test overlapping reports through the physical parser.
- [ ] Repeated shell replacement exhausts scheduler task slots
  - P2, round pass at `3052bfe1a`, `src/kernel/sched/task.c:832-837`
  - Recommendation: Implement scheduler-owned slot recycling with safe task identity handling. Verify more than TASK_MAX shell replacements followed by successful unrelated task creation.

---

## OS Comparison

| ⭐  | Feature           | 🪟 Win11          | 🐧 Linux (Wayland) | 🚀 Impossible OS |
| --- | ----------------- | ----------------- | ------------------ | ---------------- |
| 💎  | Modifier tracking | ✅ Full           | ✅ Full            | ⬜ §1            |
| 💎  | Tab navigation    | ✅ Built-in       | ✅ Built-in        | ⬜ §3            |
| 💎  | Global hotkeys    | ✅ RegisterHotKey | ✅ XGrabKey        | ⬜ §4            |
