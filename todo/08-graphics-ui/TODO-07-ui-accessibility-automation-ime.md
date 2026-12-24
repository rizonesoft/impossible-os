---
schema_version: 1
id: ui-accessibility-automation-ime
domain: 08-graphics-ui
status: active
title: "TODO-07 -- UI Accessibility, Automation, and IME Foundation"
---

# TODO-07 -- UI Accessibility, Automation, and IME Foundation

> **Goal:** Build the reusable semantics, automation, and text-composition infrastructure that modern desktop UI stacks require. Impossible OS already plans high-contrast, magnifier, sticky keys, and large-cursor features, and it already has placeholder control accessibility stubs plus future Win32k IME/accessibility syscall ranges; this TODO provides the missing shared foundation under those features: semantic trees, role/state/value providers, accessibility events, inspection and automation hooks, and an input-method/composition layer for multilingual text entry.

> [!IMPORTANT]
> **Current state:** `TODO-05-widget-library-core.md §8` already plans simple `ctrl_get_accessible_name()` and `ctrl_get_accessible_role()` stubs, but there is no semantic tree, event model, or assistive-service bridge yet. `D06 T03` already owns the base key-event routing, focus, and hotkey pipeline. `TODO-15-win32k-shadow-ssdt.md` already reserves USER keyboard, IME, hook, DPI, and accessibility waves, but those syscall rows do not yet have a shared provider layer underneath them. `D10 T06` already owns user-facing assistive features like magnifier, sticky keys, reduced motion, and large cursor, but it does not own semantic roles, automation providers, or IME composition internals. The missing work is the foundation that lets screen readers, automation tools, Win32 accessibility APIs, and multilingual text input work correctly across the whole UI stack.

## Inputs

- [`include/desktop/controls.h`](../../include/desktop/controls.h) -- control metadata and future accessible-name/role seeds
- [`src/desktop/controls.c`](../../src/desktop/controls.c) -- control draw/input code that will publish roles, states, and values
- [`include/desktop/wm.h`](../../include/desktop/wm.h) -- window identity, focus, z-order, and message routing
- [`src/desktop/wm.c`](../../src/desktop/wm.c) -- focus changes, hit-testing, and event routing
- [`src/desktop/terminal.c`](../../src/desktop/terminal.c) -- text composition and selection consumer
- [`include/font_mgr.h`](../../include/font_mgr.h) -- composition and text-run consumers from the shared text stack
- -> XREF: `TODO-05-widget-library-core.md §8` -- control accessibility stubs are the seed data for the full semantics/provider layer
- -> XREF: `TODO-15-win32k-shadow-ssdt.md §21,§22` -- USER IME, accessibility, and automation-facing syscalls consume the shared foundation
- -> XREF: `D06 T03 §2,§3` -- IME and accessibility events build on the existing key-event and focus-routing pipeline
- -> XREF: `D00 T05 §14` -- WCAG sweep consumer; the test framework walks the §6 automation tree and gates CI on contrast / keyboard / focus rules
- -> XREF: `TODO-17-win11-parity-inventory.md §16` -- the built-OS layout check reads the automation tree through §6 and matches nodes to inventory records
- -> XREF: `TODO-18-ui-framework-engines.md §24` -- automation peers on every element fill the §1 semantic tree

## Outcome

- Windows, controls, menus, lists, dialogs, and text surfaces publish one semantic tree with roles, names, states, values, and actions.
- Accessibility and automation consumers can query focus, hit-test, subscribe to events, and invoke actions without scraping pixels.
- IME/input-method composition has one shared pre-edit, candidate, and commit pipeline instead of per-control hacks.
- Win32k accessibility and IME syscall waves gain a real provider model underneath them.
- Platform accessibility features, screen readers, and automated UI tests all share the same semantic/automation substrate.

## Implementation Order

| ⭐  | Order | Deliverable                                                                                                                 | Depends On        | Status |
| --- | :---: | --------------------------------------------------------------------------------------------------------------------------- | ----------------- | :----: |
| 💎  |   1   | §1 Semantic node tree, roles, states, values, and action descriptors                                                        | --                |  [x]   |
| 💎  |   2   | §2 Provider/query API, focus/hit-test lookup, and accessibility events                                                      | §1                |  [ ]   |
| 💎  |   3   | §3 Inspect bridge, screen-reader hooks, and automation subscription model                                                   | §1, §2            |  [ ]   |
| 💎  |   4   | §4 IME and text-composition framework                                                                                       | §2, D06 T03 §2,§3 |  [ ]   |
| 💎  |   5   | §5 Win32 and platform-service wiring                                                                                        | §1-§4             |  [ ]   |
| ⭐  |   6   | §6 Deterministic automation transport for testing and assistive tooling                                                     | §2-§5             |  [ ]   |
| 💎  |   7   | §7 Review follow-up: Semantic Node Tree, Roles, States, Values, and Action Descriptors -- what its closed review chain left | §1                |  [ ]   |

> 💎 = parity work -- matches the accessibility and input-method layers that Windows 11 and Linux desktops already provide.
> ⭐ = exclusive work -- Impossible OS gets a cleaner automation contract for both assistive tools and tests.

---

## 1. Semantic Node Tree, Roles, States, Values, and Action Descriptors

Create the canonical semantic tree that turns windows and controls into accessible UI objects rather than anonymous pixels.

- [x] Add `ui_node_t`, `ui_role_t`, `ui_state_t`, `ui_action_t`, and `ui_value_t` in a new `include/ui_access.h` plus `src/desktop/ui_access_tree.c`
- [x] Model parent/child relationships for top-level windows, child windows, controls, menu items, list rows, tree nodes, and text surfaces
- [x] Extend control and window metadata so names, descriptions, checked/selected/expanded states, current values, and supported actions are published through one API
- [x] Upgrade the simple `ctrl_get_accessible_name/role()` plan from `TODO-05 §8` into real provider-backed node data instead of loose string helpers
- [x] Add explicit lifetime rules and stable node IDs so assistive and automation clients can survive redraws and focus changes
- [x] Carry an optional `inventoryId` on each node: the Windows 11 inventory record the control builds, set where the control is created
  - `TODO-17-win11-parity-inventory.md §16` matches built nodes to records by it; a node with none is reported, never guessed
- [x] Log node-tree rebuilds and invalid node references with `klog(LOG_INFO, "UIA", ...)` or `LOG_WARN` when invariants are violated
- [x] Commit: `"uia: semantic tree foundation -- nodes, roles, states, values, action descriptors"`

**Test checkpoint:** Focusing a window or control yields a stable semantic node with expected role/name/state fields; rebuilding a window tree preserves stable IDs where intended; serial shows `"UIA: tree rebuild nodes=N"`. Test on: QEMU WHPX + TCG; bare metal.

> **Notes:**
> - Added canonical semantic tree (`include/ui_access.h`, `src/desktop/ui_access_tree.c`) with generation-bound stable `ui_node_id_t` (`uint32_t`, matching `wcag.h`), roles, states, values, actions, screen bounds, and `inventory_id`.
> - Extended `controls.h`/`controls.c` with per-control generations, `window_gen` stale-slot auto-retirement, `ctrl_set_accessible_name`/`description`/`inventory_id`, and provider-backed `ctrl_get_accessible_name`/`role`.
> - Added `ui_access_register_text_provider()` for lock-order-safe text-surface snapshots and reconciled semantic focus against `wm_snapshot_focused_target()` so background/minimized controls are never focused.
> - Registered the `TEST_CAT_DESKTOP` suites of `src/kernel/test/test_ui_access.c` via `test_register_ui_access()` in `src/kernel/test/test_runner.c`.

- [x] [plan] Window focus changes can leave a background control semantically focused
  - P2, plan pass at `7af602d64`, `src/desktop/controls.c:835-850`
  - Resolution: `ui_access_rebuild_tree()` reconciles control focus against `wm_snapshot_focused_target()` visible non-minimized window generation; covered by cross-window focus assertions in `test_uia_focus_minimize_dialog_and_actions`.
- [x] [plan] The existing textbox has no accessible name source
  - P2, plan pass at `7af602d64`, `src/desktop/gallery.c:149-152`
  - Resolution: Added `ctrl_set_accessible_name()`, wired `gallery.c` to name `tb_input` `"Gallery Text Input"`, and kept `UI_ROLE_TEXTBOX` name independent of live editable value text; API behavior covered by `test_uia_textbox_name_stable_across_value_edits` and dirty-flush control sync by `test_uia_production_terminal_and_dirty_sync`.
- [x] [plan] Command Prompt remains an opaque window without a text provider
  - P2, plan pass at `7af602d64`, `src/desktop/terminal.c:1047-1064`
  - Resolution: Added `ui_access_register_text_provider()` invoked outside `s_uia_lock`, wired `term_ui_text_provider` registration in `terminal_open()` and teardown in `terminal_on_window_destroyed()`/`terminal_close()`; provider contract covered by `test_uia_text_surface_provider_and_lifecycle` and production `terminal_open()`/`terminal_close()` lifecycle by `test_uia_production_terminal_and_dirty_sync`.

- [x] Updating a resized custom parent makes stale descendants visible again
  - P2, completion pass at `815bde6a4`, `src/desktop/ui_access_tree.c:2915-2918`
  - Resolution: `ui_access_upsert_node()` now compares each custom descendant's recorded `owner_w`/`owner_h` against `live_win_slot` during subtree state propagation so stale descendants stay `UI_STATE_UNAVAILABLE | UI_STATE_OFFSCREEN` until republished; covered by parent-only republish regression in `test_uia_custom_subtrees_churn_and_rollback`.
- [x] Canonical window descriptions and inventory IDs have no publication path
  - P3, completion pass at `815bde6a4`, `src/desktop/ui_access_tree.c:1344-1397`
  - Resolution: `src/desktop/wm.c` stores a description and inventory ID per window and the tree publishes them; covered by `test_uia_window_metadata_and_atomic_focus_rev`.
- [x] The focus resolution cites a nonexistent regression
  - P3, completion pass at `815bde6a4`, `todo/08-graphics-ui/TODO-07-ui-accessibility-automation-ime.md:78-80`
  - Resolution: Updated line 80 to cite `test_uia_focus_minimize_dialog_and_actions`.

- [x] Parent propagation invalidates freshly republished children before the window rebuild
  - P2, reconciliation pass at `3da0bbf1d`, `src/desktop/ui_access_tree.c:2918-2931`
  - Resolution: `ui_access_upsert_node()` now compares same-window custom descendants (whose `publish_seq <= pub_seq_before`) against a single atomic `wm_snapshot_window()` geometry snapshot (`cmeta.owner_w`/`owner_h`) instead of stale `live_win_slot`, falling back to `live_win_slot` only when `!cmeta.has_owner_geom`; covered by pre-rebuild resize + focused-child-then-parent republish regression in `test_uia_custom_subtrees_churn_and_rollback`.

- [x] Retry exhaustion accepts a known stale geometry snapshot
  - P2, reconciliation pass at `b44ab2465`, `src/desktop/ui_access_tree.c:2802-2805`
  - Resolution: Removed the retry loop; `ui_access_upsert_node()` now captures `pub_seq_before` before a single atomic `wm_snapshot_window()` call and skips geometry-mismatch invalidation for any descendant with `publish_seq > pub_seq_before`.
- [x] Geometry retries silently rebind unchanged screen coordinates to a moved window
  - P2, reconciliation pass at `b44ab2465`, `src/desktop/ui_access_tree.c:2771-2796`
  - Resolution: Eliminated geometry retries completely so `cmeta` is captured once per upsert from `wm_snapshot_window()` and never silently rebound.
- [x] The WM geometry sample can combine dimensions from different resizes
  - P2, reconciliation pass at `b44ab2465`, `src/desktop/ui_access_tree.c:2782-2795`
  - Resolution: Added atomic `wm_snapshot_window()` under `s_close_lock` (and locked `wm_move_window()`) and routed all UIA window/custom geometry reads through it; covered by `test_uia_window_metadata_and_atomic_focus_rev`.
- [x] Conditional input revision bump can discard another window's queued key
  - P2, reconciliation pass at `b44ab2465`, `src/desktop/controls.c:82-84`
  - Resolution: Added atomic `wm_bump_input_focus_if_active()` under a single `s_close_lock` acquisition and wired `ctrl_bump_input_focus_if_active_window()` to it; covered by `test_uia_window_metadata_and_atomic_focus_rev`.
- [x] Window publication discards actual captions and accessibility metadata
  - P2, reconciliation pass at `b44ab2465`, `src/desktop/ui_access_tree.c:1384-1389`
  - Resolution: Added `accessible_desc` and `inventory_id` to `wm_window`, `wm_set_window_accessible_metadata()`, and `wm_snapshot_window()`; `ui_access_tree.c` now publishes actual captions (fallback only when empty), descriptions, and inventory IDs; covered by `test_uia_window_metadata_and_atomic_focus_rev`.
- [x] Follow-up inventory still counts repaired findings as outstanding
  - P3, reconciliation pass at `b44ab2465`, `todo/08-graphics-ui/TODO-07-ui-accessibility-automation-ime.md:173-192`
  - Resolution: Reconciled all 6 Section 7 items below to `[/]` with their landed implementations now that the desktop/WM lease expanded into Section 1.

- [x] Production semantic state stops updating after window creation
  - P2, reconciliation pass at `1ee0bc094`, `src/desktop/wm.c:1002-1003`
  - Resolution: Added lock-free `ui_access_mark_dirty()` at WM, control, and Terminal mutation sites and drained via `ui_access_flush_dirty_quiet()` in `wm_composite()` (zero work on paint-only frames, zero serial I/O); covered by `test_uia_production_terminal_and_dirty_sync`.
- [x] Terminal text surface is published at the screen origin
  - P2, reconciliation pass at `1ee0bc094`, `src/desktop/terminal.c:413-416`
  - Resolution: `term_ui_text_provider()` now snapshots coherent WM bounds via `wm_snapshot_window()` and computes screen-space client origin using decoration offsets; covered by `test_uia_production_terminal_and_dirty_sync`.
- [x] Terminal accessibility reads hidden columns and reports an out-of-range caret
  - P2, reconciliation pass at `1ee0bc094`, `src/desktop/terminal.c:419-455`
  - Resolution: `term_ui_text_provider()` now shares `term_sync_view_col_off_locked()` and `term_effective_cursor_col_locked()`, slices rows from `term_view_col_off`, and reports viewport-relative clamped `caret_col`; covered by `test_uia_production_terminal_and_dirty_sync`.
- [x] The actual drag writer bypasses the new atomic geometry snapshot
  - P2, reconciliation pass at `1ee0bc094`, `src/desktop/wm.c:3326-3327`
  - Resolution: `wm_handle_mouse_at()` now commits drag `x`/`y` atomically under `s_close_lock` after validating `active && !closing && dragging`, keeping dirty-region math outside the lock.
- [x] An older upsert can roll back a newer focus publication
  - P2, reconciliation pass at `1ee0bc094`, `src/desktop/ui_access_tree.c:2821-2824`
  - Resolution: Tracked `active_foc_rev` in `uia_state_t`; `ui_access_upsert_node()` and `ui_access_remove_subtree()` now refuse to roll back to a strictly older `foc_rev < active_foc_rev`, preserving the live tree's newer focus target.
- [x] A busy rebuild can silently lose a window retirement
  - P2, reconciliation pass at `1ee0bc094`, `src/desktop/ui_access_tree.c:1982-1988`
  - Resolution: `wm_finish_destroy_slot()` arms `UIA_DIRTY_RETIRE_BIT` via `ui_access_mark_retirement_dirty()` before calling `ui_access_rebuild_tree_quiet()`, and successful rebuild wrappers drain `UIA_DIRTY_RETIRE_BIT` synchronously via `ui_access_flush_dirty_quiet()` before returning the final node count (while provider registration/replacement arms per-window dirty bits at `ui_access_register_text_provider()`); covered by `test_uia_production_terminal_and_dirty_sync`.
- [x] The reconciliation record still describes obsolete behavior and mock-only coverage
  - P3, reconciliation pass at `1ee0bc094`, `todo/08-graphics-ui/TODO-07-ui-accessibility-automation-ime.md:196-202`
  - Resolution: Updated Section 1 line 100 (removed obsolete retry description), distinguished API-level vs production-lifecycle tests in lines 83/86, and updated Section 7's User impact statement to reflect all 6 items resolved in Section 1.

- [x] Reentrant refresh invokes unrelated providers and breaks an existing regression
  - P2, reconciliation pass at `9ad1bff99`, `src/desktop/ui_access_tree.c:2585-2588`
  - Resolution: Separated `UIA_DIRTY_RETIRE_BIT` (`ui_access_mark_retirement_dirty()`) from recursive provider rebuild calls; busy reentrant calls no longer arm `UIA_DIRTY_FULL_BIT`, and `ui_access_rebuild_window()` drains synchronously only for `UIA_DIRTY_RETIRE_BIT`, preserving partial-rebuild provider isolation.
- [x] An older rebuild can still erase a newer custom focus publication
  - P2, reconciliation pass at `9ad1bff99`, `src/desktop/ui_access_tree.c:2131-2146`
  - Resolution: Both `uia_rebuild_tree_impl()` and `uia_rebuild_window_impl()` now check `(int32_t)(foc_rev - s_uia->active_foc_rev) < 0` under `s_uia_lock` before staging/committing, aborting and requeuing dirty work if a newer focus publication already landed.
- [x] Pool exhaustion consumes dirty work without scheduling recovery
  - P2, reconciliation pass at `9ad1bff99`, `src/desktop/ui_access_tree.c:2599-2617`
  - Resolution: the pool reserves room for every window beside the custom-node limit, so a window rebuild cannot run out; `test_uia_custom_subtrees_churn_and_rollback` fills the custom limit, then checks that new windows publish, focus follows, IDs hold and a freed custom slot is reused.
- [x] Rebuild wrappers return the node count from before pending retirement
  - P2, reconciliation pass at `9ad1bff99`, `src/desktop/ui_access_tree.c:2585-2588`
  - Resolution: `ui_access_rebuild_tree()`, `ui_access_rebuild_tree_quiet()`, and `ui_access_rebuild_window()` now return `ui_access_get_node_count()` after draining `UIA_DIRTY_RETIRE_BIT`; asserted in `test_uia_production_terminal_and_dirty_sync`.
- [x] Terminal text silently drops visible output beyond 255 bytes
  - P2, reconciliation pass at `9ad1bff99`, `src/desktop/terminal.c:465-482`
  - Resolution: `term_ui_text_provider()` anchors the inline summary to trailing visible rows with `text_row_offset = first_row` while keeping viewport-absolute `caret_row` (superseded by full-viewport `ui_access_read_text_range()` below).
- [x] The narrowed Terminal regression does not verify viewport slicing or exact-width wrap
  - P3, reconciliation pass at `9ad1bff99`, `src/kernel/test/test_ui_access.c:1930-1940`
  - Resolution: `test_uia_production_terminal_and_dirty_sync` now writes a 20-char line before shrinking to 96px (10 cols with 2*8px padding) and asserts `caret_col == 9u`, visible `"ABCDEFGHIJ"`, and hidden `"0123456789"` omitted, plus a separate 10-char exact-width pending-wrap check.

- [x] The narrowed Terminal regression expects ten columns where only eight fit
  - P2, reconciliation pass at `a5feb078f`, `src/kernel/test/test_ui_access.c:1931-1948`
  - Resolution: Resized narrowed test client to 96px (`2*TERM_PAD + 10*FONT_WIDTH`) for exact 10-column viewport and added a separate exact-width 10-char pending-wrap assertion.
- [x] Trailing-row serialization still silently discards visible Terminal output
  - P2, reconciliation pass at `a5feb078f`, `src/desktop/terminal.c:482-507`
  - Resolution: Added a range callback, registered with the provider, and `ui_access_read_text_range()` and `text_row_offset` (keeping viewport-absolute `caret_row`), wired `term_ui_text_range_provider` in `terminal.c`, and tested retrieving both row 0 and the latest `"C>"` prompt beyond 255 bytes in `test_uia_production_terminal_and_dirty_sync`.
- [x] Busy partial rebuilds discard independent provider publication requests
  - P2, reconciliation pass at `a5feb078f`, `src/desktop/ui_access_tree.c:2251-2259`
  - Resolution: `ui_access_register_text_provider()` now calls `ui_access_mark_dirty(window_handle)` on successful registration/replacement so independent provider publications are never lost on a busy rebuild; verified for a minimized window in `test_uia_production_terminal_and_dirty_sync`.
- [x] The reconciliation record describes a removed dirty-state mechanism
  - P3, reconciliation pass at `a5feb078f`, `todo/08-graphics-ui/TODO-07-ui-accessibility-automation-ime.md:136-138`
  - Resolution: Updated lines 136-138 above to describe `UIA_DIRTY_RETIRE_BIT`, `ui_access_mark_retirement_dirty()`, conditional post-success wrapper drain, and provider-registration dirty marking accurately.

- [x] Worker timeouts permit access to expired test stack storage
  - P1, reconciliation pass at `04cfe359b`, `src/kernel/test/test_ui_access.c:2373-2402`
  - Resolution: Moved worker gate/sync contexts to file-scope `static` storage and unconditionally release and drain every launched worker before `uia_test_teardown()`.
- [x] Nested callbacks bypass strict cross-provider unregister rejection
  - P2, reconciliation pass at `04cfe359b`, `src/desktop/ui_access_tree.c:1872-1877`
  - Resolution: Replaced bitmask check with LIFO innermost-slot lookup `uia_caller_cb_context_locked()`, allowing self-retire/self-replace only for the innermost callback; covered by nested A->B regression.
- [x] Range fallback ignores the requested rows and returns retired content
  - P2, reconciliation pass at `04cfe359b`, `src/desktop/ui_access_tree.c:2075-2089`
  - Resolution: `ui_access_read_text_range()` now rejects retired/absent providers with `UI_ACCESS_ERR_NOT_FOUND` and slices live non-range providers by `start_row`, `row_count`, and `text_row_offset` (reporting `UI_ACCESS_ERR_NO_SPACE` on short buffers).
- [x] Terminal range reads silently succeed on overflow and short buffers
  - P2, reconciliation pass at `04cfe359b`, `src/desktop/terminal.c:566-591`
  - Resolution: Clamped `row_count` before addition in `term_ui_text_range_provider()`, returned `UI_ACCESS_ERR_NO_SPACE` with exact required `*out_len` on short buffers, propagated it through `ui_access_read_text_range()`, and added overflow/short/exact-fit tests.
- [x] Section 1 records conflicting caret coordinate conventions
  - P3, reconciliation pass at `04cfe359b`, `todo/08-graphics-ui/TODO-07-ui-accessibility-automation-ime.md:157`
  - Resolution: Updated line 157 above to record viewport-absolute `caret_row` with separate `text_row_offset` consistently with line 167.

- [x] Range reads accept a replacement provider for a stale node
  - P2, reconciliation pass at `defb7fe60`, `src/desktop/ui_access_tree.c:2073-2085`
  - Resolution: `ui_access_read_text_range()` now checks `p->reg_gen == node.item_gen` and returns `UI_ACCESS_ERR_STALE_HANDLE` on mismatch; covered before dirty flush both with and without `range_fn`.
- [x] Terminal boundary regression reopens without its test window creator
  - P2, reconciliation pass at `defb7fe60`, `src/kernel/test/test_ui_access.c:2555-2559`
  - Resolution: Reinstalled `uia_test_create_term_window` before reopening Terminal in item 9, asserted `s_term_test_wh >= 0`, and restored the creator to `NULL` after `terminal_close()`.
- [x] Completed range workers retain four kernel thread slots
  - P2, reconciliation pass at `defb7fe60`, `src/kernel/test/test_ui_access.c:2476-2494`
  - Resolution: Joined `tid_b`, `t1`, `t2`, and `tu` via `thread_join()` after draining so every worker stack and thread slot is reaped before teardown.
- [x] Out-of-range row requests report successful empty reads
  - P2, reconciliation pass at `defb7fe60`, `src/desktop/ui_access_tree.c:2114-2119`
  - Resolution: Separated `row_count == 0` (`UI_ACCESS_OK`) from `start_row >= total_rows` (`UI_ACCESS_ERR_NOT_FOUND`) in both `ui_access_read_text_range()` fallback and `term_ui_text_range_provider()`, with boundary tests for `total_rows` and `UINT32_MAX`.

- [x] Unavailable text surfaces still return cached text as current
  - P2, reconciliation pass at `dc74a513b`, `src/desktop/ui_access_tree.c:2107-2118`
  - Resolution: `ui_access_read_text_range()` inline fallback now rejects nodes with `UI_STATE_UNAVAILABLE` (`UI_ACCESS_ERR_NOT_FOUND`); extended transient-failure test in `test_ui_access.c` to verify rejection during failure and fresh text after recovery.

- [x] [plan] Pool exhaustion preserves focus on a background window indefinitely
  - P2, plan pass at `1a3e6cbbc`, `todo/08-graphics-ui/TODO-07-ui-accessibility-automation-ime.md:149-151`
  - Resolution: Custom nodes have a limit of their own (895 of 1984) and `src/desktop/ui_access_tree.c` asserts at compile time that every window, control and text surface fits beside a full set of them. The churn test in `src/kernel/test/test_ui_access.c` fills the limit, then checks that a newly focused window is published and focused before any custom node is released.
- [x] [plan] The checkpoint omits the cost of IRQ-disabled publication under terminal load
  - P3, plan pass at `1a3e6cbbc`, `todo/08-graphics-ui/TODO-07-ui-accessibility-automation-ime.md:70`
  - Resolution: Publishing is now a pointer swap between two trees, slots are handed out lowest first, and a refresh clones used slots only, so the work with interrupts disabled follows what the tree holds instead of its capacity. The same test runs 200 window refreshes and checks that the slots stay packed.
- [x] [round] Self-replacement cancels an outstanding unregister
  - P1, round pass at `69c328cdb`. Resolution: A requested removal is final: re-registering from the callback returns `UI_ACCESS_ERR_STALE_HANDLE`.
- [x] [round] A range callback can run with another provider's context
  - P1, round pass at `69c328cdb`. Resolution: The callbacks and their context register, and are replaced, in one call; the separate range setter is gone.
- [x] [round] A hidden window created during a busy rebuild is never published
  - P2, round pass at `69c328cdb`. Resolution: `src/desktop/wm.c` marks the new window dirty before it asks for the rebuild.
- [x] [round] Changes that need no repaint are never published
  - P2, round pass at `69c328cdb`. Resolution: The compositor loop drains them when it repaints nothing, at most once a frame.
- [x] [round] Removing or hiding focused custom content loses the focused control
  - P2, round pass at `69c328cdb`. Resolution: Focus falls back to the control that holds the window's keyboard focus.
- [x] [round] Destination custom nodes are matched against a stale window capture
  - P2, round pass at `69c328cdb`. Resolution: Reattachment reads the stage tree only and takes no window list.
- [x] [round] A key can be captured for the old target after focus or the caret moved
  - P2, round pass at `69c328cdb`. Resolution: The input revision advances inside the same locked change as the focus or the caret.
- [x] [round] Setting a textbox's text moves the caret without retiring queued keys
  - P2, round pass at `69c328cdb`. Resolution: The input revision advances when the focused textbox's caret moves.
- [x] [round] Inventory ids are cut at 63 characters while the schema allows 200
  - P2, round pass at `69c328cdb`. Resolution: The capacity is 201 bytes everywhere, and a longer id is refused instead of cut.
- [x] [round] The terminal and the gallery publish ids no inventory record has
  - P2, round pass at `69c328cdb`. Resolution: Both publish none until a record exists.
- [x] [round] A partial refresh reorders the desktop's children
  - P2, round pass at `69c328cdb`. Resolution: Windows attach in handle order, ahead of the desktop's custom nodes.
- [x] [round] Controls outside the client area are reported visible
  - P2, round pass at `69c328cdb`. Resolution: A control that starts outside the client area is offscreen; it stays focused while it holds the keyboard.
- [x] [round] A custom node can be published on a retired window
  - P2, round pass at `69c328cdb`. Resolution: The publication is refused with `UI_ACCESS_ERR_STALE_HANDLE`.
- [x] [round] Custom focus is lost when a child is republished before its parent
  - P2, round pass at `69c328cdb`. Resolution: The focus an app declares is remembered for its window until a control claims focus.
- [x] [round] Unknown and stale ids are not logged by every entry point
  - P3, round pass at `69c328cdb`. Resolution: All four lookups report through one helper.
- [x] [performance] Updating an unfocused custom node reconciles the whole tree
  - P2, performance pass at `69c328cdb`. Resolution: An in-place update of an unfocused leaf takes the fast path.
- [x] [performance] Background terminal output rebuilds the unchanged focused window
  - P2, performance pass at `69c328cdb`. Resolution: A refresh leaves the focused window alone unless its revisions, its place or a pending mark changed.
- [x] Recovery assertion reads an uninitialized buffer on failure
  - P3, reconciliation pass at `6e259720b` on lane-14. Resolution: the test compares the text only after a successful read.

- [x] [plan-delivery] Terminal advertises an unsupported value-setting action
  - P2, completion pass at `c097992e2`, `src/desktop/terminal.c:434-436`
  - Resolution: the terminal publishes its output as read-only and offers no value to set; asserted in the production terminal suite, red without the fix.
- [x] [plan-delivery] Hover state survives a window focus transfer
  - P2, completion pass at `c097992e2`, `src/desktop/ui_access_tree.c:1262-1263`
  - Resolution: the window the mouse left loses its hover as soon as the mouse reaches another; covered by a new suite, red without the fix.
- [x] [record] Section 1 understates registered accessibility test suites
  - P3, completion pass at `c097992e2`, `todo/08-graphics-ui/TODO-07-ui-accessibility-automation-ime.md:76`
  - Resolution: the note names the registration function and keeps no count.

- [x] [plan-delivery] Title-bar focus transfers bypass hover cleanup
  - P2, completion pass at `6e4561a0e`, `src/desktop/wm.c:3523-3529`
  - Resolution: the window manager tells the controls when a mouse event reached none of them (title bar, caption button, drag, desktop), and that ends the hover; tested through its mouse dispatch, red without the fix.
- [x] [plan-delivery] Scrollbar release preserves hover on the wrong control
  - P2, completion pass at `6e4561a0e`, `src/desktop/controls.c:1186-1191`
  - Resolution: the release ends the drag and then settles what the pointer is over; tested with a release over a button, red without the fix.
- [x] [record] Pool recovery evidence cites a regression that no longer exists
  - P3, completion pass at `6e4561a0e`, `todo/08-graphics-ui/TODO-07-ui-accessibility-automation-ime.md:149-151`
  - Resolution: the resolution now describes the reserved capacity and the assertions that exist.

> **Commits:** rebased before the push, so on main the reviewed commits are `90d173e98` = `b9d307334`, `41ffc9ed9` = `8920d8938`, `d9ec18d36` = `e791f783d`, `c097992e2` = `e1311165e`, `78048eca1` = `935c06d8c`, `6e4561a0e` = `aa1b0bbd9`, `2feb60aaf` = `62b28e3e8` and `55fa88817` = `b4b89038b`.
> **Test runner:** `bash scripts/test.sh SUITE=desktop` runs the UI Access suites of `src/kernel/test/test_ui_access.c`.
> **Verified:** 2026-12-15 | code at `55fa88817`, record at HEAD | 8/8 items | build OK | tests 81238 kernel + 17 user PASS | boot matrix 50/50 legs PASS (QEMU TCG and KVM) | static analysis clean | not run on WHPX or bare metal
> **Quality reviewed:** 2026-12-15 | Astra, 58 passes (48 on lane-14, 10 on main; pass_cap 55 + closing 3 spent) | closed at the cap: performance clean at `6e4561a0e`; the last completion pass at `55fa88817` found two P2 in mouse routing, open in section 7 with the round and performance passes still owed | scope: desktop-code-quality, kernel-code-quality

## 2. Provider/Query API, Focus/Hit-Test Lookup, and Accessibility Events

**Release:** 1

Add the programmatic API that lets screen readers, automation tools, and Win32k consumers query and react to the semantic tree.

- [ ] Implement `ui_access_get_focused()`, `ui_access_hit_test(x, y)`, `ui_access_get_children(node)`, and `ui_access_invoke(node, action)` on top of the semantic tree
- [ ] Add event emission for focus changed, value changed, text selection changed, expanded/collapsed, live region update, and layout changed
- [ ] Add event coalescing and ordering rules so noisy controls do not flood clients during animation or bulk updates
- [ ] Add provider hooks to controls, menus, list views, trees, and text fields so state changes emit semantic events alongside visual redraw
- [ ] Define failure semantics for stale handles, out-of-tree nodes, and unsupported actions with explicit error codes
- [ ] Emit `klog(LOG_INFO, "UIA", "event type=%u node=%u")` throttled diagnostics during bring-up
- [ ] Commit: `"uia: provider API -- focus/hit-test query, invoke, and event emission"`

**Test checkpoint:** Changing focus and value on a control produces the expected event sequence; hit-testing a coordinate returns the expected node; serial shows `"UIA: event type="` for focus and value changes. Test on: QEMU WHPX + TCG; bare metal.

## 3. Inspect Bridge, Screen-Reader Hooks, and Automation Subscription Model

**Release:** later

Provide the bridge that lets user-mode tooling inspect the semantic tree and subscribe to changes without baking assistive behavior into every widget.

- [ ] Add an inspector-facing service or syscall surface for enumerating nodes, reading properties, and subscribing to semantic events
- [ ] Add a small in-tree inspection tool contract (for example `uia_inspect` or equivalent shell/debug surface) so semantic bugs can be triaged without external guesswork
- [ ] Add screen-reader friendly navigation helpers: current focus path, next/previous semantic sibling, first actionable child, and live-region announcements
- [ ] Add automation subscription and cancellation APIs so user-mode test tooling and assistive tools can watch one subtree instead of polling the whole desktop
- [ ] Define permission and isolation boundaries so one app cannot casually introspect another app's sensitive text without an explicit policy decision
- [ ] Commit: `"uia: inspect bridge -- tree enumeration, event subscription, screen-reader navigation helpers"`

**Test checkpoint:** An inspector client can enumerate the current desktop tree and observe focus-change events without polling; serial shows `"UIA: subscriber add"` and `"UIA: subscriber remove"` during test flows. Test on: QEMU WHPX + TCG; bare metal.

## 4. IME and Text-Composition Framework

**Release:** later

Build the shared pre-edit and commit pipeline needed for multilingual text entry and future Win32 IME APIs.

- [ ] Add `ime_context_t`, `ime_preedit_t`, and candidate-list structures in a new `include/ime.h` plus `src/desktop/ime.c`
- [ ] Integrate IME context ownership with the focus and key-event pipeline from `D06 T03`, including composition start/update/commit/cancel
- [ ] Add pre-edit rendering hooks for inline composition underlines, caret affinity, and candidate windows on top of the shared text foundation from `TODO-02` §4
- [ ] Define keyboard-layout and input-method module boundaries so basic layout switching and full IME engines can share one dispatch path
- [ ] Add `klog(LOG_INFO, "IME", "compose len=%u candidates=%u")` observability for bring-up and parity debugging
- [ ] Commit: `"ime: composition framework -- context ownership, preedit, candidate lists, commit/cancel flow"`

**Test checkpoint:** Starting composition on a focused text control produces a pre-edit range; committing or cancelling composition updates the target buffer correctly; serial shows `"IME: compose len="` and `"candidates="`. Test on: QEMU WHPX + TCG; bare metal.

## 5. Win32 and Platform-Service Wiring

**Release:** later

Connect the semantics and IME foundation to the roadmap items that sit above it without duplicating ownership.

- [ ] Wire Win32k accessibility and IME-facing roadmap work in `TODO-15 §21,§22` to this provider model instead of inventing separate per-syscall metadata
- [ ] Wire `D10 T06` assistive features to semantic focus/value events where appropriate, but keep user-facing feature UX ownership in that platform-services TODO
- [ ] Add desktop and control-level notifications for `WM_GETOBJECT`-style accessibility queries, focus announcements, and `WM_INPUTLANGCHANGE`-style layout changes
- [ ] Update menu, dialog, list, tree, terminal, and text-control plans to consume provider and composition hooks where they touch semantics or IME
- [ ] Add one central "owner map" note in comments or docs so future TODOs know this file owns semantic providers, not the individual app or shell feature files
- [ ] Commit: `"uia: integration wiring -- win32k provider bridge, assistive-feature hooks, layout-change notifications"`

**Test checkpoint:** A Win32 or desktop accessibility query resolves through the shared provider layer; enabling assistive features still uses the same focused semantic node; serial shows `"UIA: win32 bridge query"` and `"IME: layout change"` during integration tests. Test on: QEMU WHPX + TCG; bare metal.

## 6. Deterministic Automation Transport for Testing and Assistive Tooling

**Release:** later

Add a first-class automation transport that lets Impossible OS do better than pixel-scraping or brittle synthetic-click frameworks.

> [!TIP]
> Windows UI Automation and Linux AT-SPI already expose semantic trees, but automated test flows still often depend on framework-specific wrappers or race-prone user input synthesis. Impossible OS can do better by making deterministic semantic automation a core capability.

- [ ] Add a transport for semantic node lookup, action invocation, value set/get, and event replay that does not require simulated mouse coordinates when a semantic action exists
- [ ] Add ordering and acknowledgement rules so automated tests can wait for semantic completion instead of sleeping arbitrarily
- [ ] Add a small replayable event trace format for semantic actions and resulting UIA/IME events
- [ ] Keep raw input synthesis available for parity, but make the semantic transport the preferred path for tests and assistive tools
- [ ] Add `klog(LOG_INFO, "UIA", "automation action=%u ack=%u")` counters for timing review
- [ ] Commit: `"uia: automation transport -- deterministic semantic invoke/ack/event replay"`

**Test checkpoint:** An automation client invokes a button and waits for the semantic acknowledgement without synthetic clicks; the same flow emits a replayable event trace; serial shows `"UIA: automation action="` and `"ack="`. Test on: QEMU WHPX + TCG; bare metal.

---

## 7. Review follow-up: Semantic Node Tree, Roles, States, Values, and Action Descriptors

**Release:** 1

> **Spawned-by:** section 1 (review)

> **User impact:** A control in a window that is not focused shows no hover and is not announced under the mouse, and a press on a window's border that slides onto a button clicks it. Seven fixed races between typing, clicking, closing or resizing a window and what a screen reader is told have tests but no round of review. The rest is redraw and refresh cost a user feels with many controls or a busy terminal.

Section 1 (Semantic Node Tree, Roles, States, Values, and Action Descriptors) stopped its review chain (the spiral detector) with these findings open. Filed by `scripts/review_spawn.py`; fix them as one change, not case by case.

- [x] Background control focus changes still discard active-window keystrokes
  - P2, round pass at `4d219d89c`, `src/desktop/controls.c:1553-1575`
  - Resolution: Resolved in Section 1 via atomic `wm_bump_input_focus_if_active()` under `s_close_lock` + `test_uia_window_metadata_and_atomic_focus_rev`.
- [x] Reusing a control slot can invalidate unrelated custom focus
  - P2, round pass at `4d219d89c`, `src/desktop/controls.c:207-216`
  - Resolution: Resolved in Section 1 via generation-bound `ctrl_win_claim_rev`/`ctrl_win_claim_gen` in `controls.c` + regression in `test_ui_access.c`.
- [x] Updating a custom parent leaves its descendants visibly available
  - P2, round pass at `4d219d89c`, `src/desktop/ui_access_tree.c:2606-2645`
  - Resolution: Resolved in Section 1 via immediate preorder descendant propagation in `ui_access_upsert_node()` + monotonic `pub_seq_before` guard + regression.
- [x] An overlapping rebuild can permanently invalidate fresh custom geometry
  - P2, round pass at `4d219d89c`, `src/desktop/ui_access_tree.c:1396-1406`
  - Resolution: Resolved in Section 1 via `custom_publish_seq` coherence guard + atomic `wm_snapshot_window()` under `s_close_lock`.
- [x] Production desktop never publishes the semantic tree
  - P2, round pass at `4d219d89c`, `todo/08-graphics-ui/TODO-07-ui-accessibility-automation-ime.md:69-84`
  - Resolution: Resolved in Section 1 (`desktop_init()` calls `ui_access_init()` + `ui_access_rebuild_tree()`, `wm_create_window()`/`wm_finish_destroy_slot()` refresh UIA on window lifecycle outside `wm_composite()`, `gallery.c` names `tb_input`, `terminal.c` registers/unregisters `term_ui_text_provider`).
- [x] Window nodes still discard displayed captions
  - P2, round pass at `4d219d89c`, `src/desktop/ui_access_tree.c:1179-1186` (extended at completion `815bde6a4` for `description` and `inventory_id`)
  - Resolution: Resolved in Section 1 via `wm_snapshot_window()` + `wm_set_window_accessible_metadata()` + `test_uia_window_metadata_and_atomic_focus_rev`.

- [ ] A waiting replacement can reinstall a provider after its window closes
  - P2, round pass at `90d173e98`, `src/desktop/ui_access_tree.c:2098-2119`
  - Recommendation: Bind waiting replacements to the original registration generation and return STALE_HANDLE if retirement wins. Validate window generation before installing a fresh registration. Add a gated callback regression with concurrent replacement and window destruction.
  - State: changed in `41ffc9ed9` with a regression test; no round has read that commit, so this stays open until one does.
- [ ] Delayed mouse hit testing can discard keys for a newer control
  - P2, round pass at `90d173e98`, `src/desktop/controls.c:1327-1339`
  - Recommendation: Capture the focus claim revision with the textbox snapshot and require the same focused control and claim revision before committing the measured caret. Test a focus change and queued key between measurement and commit.
  - State: changed in `41ffc9ed9` with a regression test; no round has read that commit, so this stays open until one does.
- [ ] Queued key validation and textbox mutation remain separate transactions
  - P2, round pass at `90d173e98`, `src/desktop/wm.c:2330-2354`
  - Recommendation: Pass the captured generation and revision into targeted control dispatch. Revalidate them while holding the control lock immediately before mutation, using the established control-to-WM lock order. Distinguish rejected stale keys from unhandled keys so fallback cannot deliver them elsewhere.
  - State: changed in `41ffc9ed9` with a regression test; no round has read that commit, so this stays open until one does.
- [ ] A delayed custom upsert can erase a newer focus declaration
  - P2, round pass at `90d173e98`, `src/desktop/ui_access_tree.c:3537-3543`
  - Recommendation: Validate the captured claim and focus revision against the published window before replacing or clearing its remembered declaration. Preserve a newer declaration when a delayed publication loses that comparison. Add a regression that checks focus immediately and after a full rebuild.
  - State: changed in `41ffc9ed9` with a regression test; no round has read that commit, so this stays open until one does.
- [ ] A delayed upsert can publish pre-resize geometry after the resize has drained
  - P2, round pass at `90d173e98`, `src/desktop/ui_access_tree.c:3414-3439`
  - Recommendation: Associate the WM snapshot with a geometry revision and reject an obsolete publication when a newer geometry revision has already reached the tree. Preserve the supported child-first publication ordering before a pending resize rebuild. Test the delayed publication after the resize drain completes.
  - State: changed in `41ffc9ed9` with a regression test; no round has read that commit, so this stays open until one does.
- [ ] A superseded custom focus winner survives an ineligible replacement
  - P2, round pass at `90d173e98`, `src/desktop/ui_access_tree.c:1149-1164`
  - Recommendation: Exclude custom nodes from the generic preferred-focus fallback unless they are the current eligible declaration. Test two competing custom declarations with the newer child unavailable, both before and after rebuilding.
  - State: changed in `41ffc9ed9` with a regression test; no round has read that commit, so this stays open until one does.
- [ ] Control inventory validation does not preserve the validated identity
  - P2, round pass at `90d173e98`, `src/desktop/controls.c:1855-1865`
  - Recommendation: Store an owned copy of the validated ID in the control or immutable control-owned storage. Extend the boundary test to mutate the original buffer, reject the replacement, rebuild and verify that the original exact ID remains published.
  - State: changed in `41ffc9ed9` with a regression test; no round has read that commit, so this stays open until one does.
- [ ] A round pass is owed on the code after `90d173e98`, and a performance pass on `2feb60aaf`
  - The spiral detector stopped section 1's rounds at `90d173e98`. Its last performance pass read `6e4561a0e`, its last completion pass `55fa88817`; no more could run past the ceiling.
- [ ] The tree holds 6 MB from boot on every machine, whether or not anything reads it
  - `src/desktop/ui_access_tree.c`: two whole trees, two custom save areas and 32 window captures at full size. Create it when the first reader connects, and grow it with the nodes in use.
- [ ] A focused terminal's refresh clears 32 KB of control storage it never uses
  - P3, performance pass at `c097992e2`, `src/desktop/ui_access_tree.c:2798-2803`: clear only the capture's header, and only when another window has to be captured.
- [ ] Publication with interrupts disabled is not measured, and a sparse tree still copies its empty slots
  - P3, round and performance passes at `90d173e98`, `src/desktop/ui_access_tree.c`: keep a dense list of used slots, and measure the copy with the highest slot retained.
- [ ] Replacing a window under the desktop renumbers its unchanged siblings twice
  - P3, performance pass at `90d173e98`, `src/desktop/ui_access_tree.c`: keep the window's place when its subtree is replaced.
- [ ] Deciding that the focused window is unchanged still copies its controls and scans every slot
  - P3, performance pass at `90d173e98`, `src/desktop/ui_access_tree.c`: use the live window index and compare revisions before capturing controls.
- [ ] One drain can rebuild a busy terminal's window twice in a frame
  - P3, performance pass at `90d173e98`, `src/desktop/ui_access_tree.c`: leave ordinary output marks for the next drain.
- [ ] Changing only the name or value of a custom parent reconciles the whole tree
  - P3, performance pass at `90d173e98`, `src/desktop/ui_access_tree.c`: skip propagation and focus reconciliation when neither can change.
- [ ] A textbox measures every glyph again on each redraw
  - P3, performance pass at `90d173e98`, `src/desktop/controls.c`: cache advances and kerning by text and font.

- [ ] [plan-delivery] Terminal advertises an unsupported value-setting action
  - P2, completion pass at `c097992e2`, `src/desktop/terminal.c:434-436`
  - Recommendation: Publish the terminal output grid as read-only and omit SET_VALUE unless a genuine value replacement operation exists. Add assertions for ordinary operation and failed shell launch.
  - State: fixed in `78048eca1` with a test; the completion pass at `6e4561a0e` verified it. Tick it when this section starts.
- [ ] [plan-delivery] Hover state survives a window focus transfer
  - P2, completion pass at `c097992e2`, `src/desktop/ui_access_tree.c:1262-1263`
  - Recommendation: Clear the previous window's control hover state when pointer ownership changes, advance its control revision and mark it dirty. Exercise a Gallery hover followed by a direct press in another window and verify both partial and full tree refreshes.
  - State: fixed in `78048eca1` and `2feb60aaf` with tests; what is left of it is the hover-follows-focus item below.
- [ ] [plan-delivery] Title-bar focus transfers bypass hover cleanup
  - P2, completion pass at `6e4561a0e`, `src/desktop/wm.c:3523-3529`
  - Recommendation: Notify controls when WM determines that the pointer has left their window, including caption and drag paths. Add a regression through WM mouse dispatch that transfers focus through a title-bar press and release, then checks the old node without further movement.
  - State: fixed in `2feb60aaf` with a test; the completion pass at `55fa88817` verified it. Tick it when this section starts.
- [ ] [plan-delivery] Scrollbar release preserves hover on the wrong control
  - P2, completion pass at `6e4561a0e`, `src/desktop/controls.c:1186-1191`
  - Recommendation: Finish drag capture, then reconcile hover against the release coordinates while preserving the consumed release. Add a regression that releases over another control and verifies both semantic states after a dirty flush.
  - State: fixed in `2feb60aaf` with a test; the completion pass at `55fa88817` verified it. Tick it when this section starts.
- [ ] [plan-delivery] Hover follows keyboard focus instead of the window under the pointer
  - P2, completion pass at `55fa88817`, `src/desktop/wm.c:3553-3569`
  - Recommendation: Route uncaptured pointer movement to the topmost window at the pointer, preserving explicit drag capture separately. Add a WM-dispatch regression covering movement onto and away from an unfocused Gallery button without clicking.
- [ ] [plan-delivery] A border press can become a synthetic control click
  - P2, completion pass at `55fa88817`, `src/desktop/wm.c:3574-3579`
  - Recommendation: Keep control button-edge state synchronized on undelivered WM samples, or pass authoritative press and release edges from the WM. Add a border-press, held-move and release regression asserting unchanged callback count, focus and status text.

---

## OS Comparison

| ⭐  | Feature                           | 🪟 Win11                | 🐧 Linux                  | 🚀 Impossible OS |
| --- | --------------------------------- | ----------------------- | ------------------------- | ---------------- |
| 💎  | Semantic accessibility tree       | ✅ UIA/MSAA bridge      | ✅ AT-SPI roles/states    | ⬜ Planned - §1  |
| 💎  | Query + event provider API        | ✅ UIA providers/events | ✅ AT-SPI events          | ⬜ Planned - §2  |
| 💎  | Inspect + screen-reader hooks     | ✅ Inspect/Narrator     | ✅ Orca + inspectors      | ⬜ Planned - §3  |
| 💎  | IME + composition framework       | ✅ IMM/TSF              | ✅ IBus/fcitx toolkit     | ⬜ Planned - §4  |
| 💎  | Win32/accessibility bridge        | ✅ USER32/Win32k        | ✅ toolkit + desktop glue | ⬜ Planned - §5  |
| ⭐  | Deterministic semantic automation | ⚠️ UIA + app wrappers   | ⚠️ AT-SPI + app wrappers  | ⬜ Planned - §6  |

After §1-§5, Impossible OS reaches parity with the semantics, automation, and IME layers exposed by modern Windows and Linux desktops. After §6, it gains a cleaner automation path that should be better for both accessibility tooling and regression tests.

## Unit Tests

> Wire into `test_runner_init()` via `test_register_ui_access()` -- register in `src/kernel/test/test_runner.c`.
> This TODO likely needs a new `TEST_CAT_DESKTOP` or `TEST_CAT_GFX` category because semantic accessibility and IME infrastructure do not fit the existing categories well.

- [ ] Create `src/kernel/test/test_ui_access.c` with:
  - semantic tree build returns expected roles/names/states for a sample control hierarchy
  - focus change and value change emit the expected event sequence
  - hit-testing returns the expected node for a known coordinate
  - IME composition start/update/commit updates the target text state correctly
  - automation invoke/ack flow returns the expected completion event
- [ ] Register in `test_runner_init()`: `test_register_ui_access()`
- [ ] Commit: `"test: add UI accessibility and IME foundation test suite"`

## Verification

- [ ] `bash scripts/build.sh clean` -> `tail -1 build/build.log` -> `=== BUILD OK ===`
- [ ] Serial shows `"UIA: tree rebuild nodes="`, `"UIA: event type="`, and `"IME: compose len="` during semantic and composition tests
- [ ] Inspector tooling can enumerate the semantic tree and observe focus changes
- [ ] Automation transport can invoke a semantic action and wait for acknowledgement without raw coordinate clicks
- [ ] UI accessibility and IME tests pass via the new graphics/desktop test category
- [ ] Verify on: QEMU WHPX (2 CPUs), QEMU TCG, VirtualBox, bare metal
