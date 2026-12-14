<!-- docs: covers=todo/06-desktop-foundation/TODO-03-input-system.md sources=src/kernel/drivers/keyboard.c,src/kernel/drivers/mouse.c,src/desktop/terminal.c,src/desktop/controls.c,src/desktop/wm.c reviewed=2026-12-13 order=3 -->
# Keyboard and Mouse Input

## What is it?

Input routing decides which program receives a key press or a mouse click. This roadmap replaces today's direct wiring with a proper pipeline: tracked modifier keys (Shift, Ctrl, Alt and the Windows key), a key event structure dispatched to the focused window, Tab navigation between controls, a global hotkey table, and fixes for two input bugs seen on a bare-metal laptop. Sections 1 (modifier key tracking, unified Set 1 decoding, per-device USB modifier slot API, and panic/registry policy caches) and 2 (`struct key_event`, IRQ-safe key event queue, and `input_dispatch()` routing) are implemented; xHCI driver-side USB HID modifier publication is tracked in [`01-boot-platform/TODO-17`](../../todo/01-boot-platform/TODO-17-xhci-usb-boot.md#7-xhci-serialized-event-consumer-dma-lifetime-and-usb-hid-modifiers), and sections 3 through 5 remain open. Mouse input already flows through the window manager.

## How does it work?

**Keyboard.** The PS/2 interrupt handler and `keyboard_inject_scancode()` in [`keyboard.c`](../../src/kernel/drivers/keyboard.c) share one Set 1 decoder (`kb_process_scancode()`). It tracks all eight left/right modifier bits (`MOD_LCTRL`, `MOD_LSHIFT`, `MOD_LALT`, `MOD_LWIN`, `MOD_RCTRL`, `MOD_RSHIFT`, `MOD_RALT`, `MOD_RWIN` in [`input.h`](../../include/kernel/input.h)), suppresses typematic repeat on modifier keys, Caps Lock and Scroll Lock, decodes `0xE0` extended modifiers and arrows, and validates `0xE1` Pause sequences with an explicit state machine before checking the unprefixed Ctrl+Scroll Lock crash-dump hook (so Ctrl+Break `E0 46` and truncated/full Pause never false-trigger it). `keyboard_usb_update_modifiers()` and `keyboard_usb_source_release()` expose per-device USB HID modifier slots and apply the combined PS/2 + USB modifier bitmap symmetrically to character translation (wired from the xHCI driver in [`01-boot-platform/TODO-17`](../../todo/01-boot-platform/TODO-17-xhci-usb-boot.md#7-xhci-serialized-event-consumer-dma-lifetime-and-usb-hid-modifiers)). `input_get_modifiers()` returns the lock-free atomic union of PS/2 and all active USB modifier slots. Alt+F4 queues a close of the focused window and Ctrl+C raises the console interrupt signal.

Both PS/2 (`kb_process_scancode()`) and USB HID (`keyboard_inject_hid_key()`) produce `struct key_event` records (`scancode`, `ascii`, `modifiers`, `pressed`, `extended`) into an IRQ-safe 512-entry ring buffer (`input_push_key_event()`), capturing the focused window handle, generation, input-focus revision, and terminal session generation at ingestion. Across both live and non-live modes, disposable non-character events are capped past slot 256 (exempting character presses, Alt+F4, and focused-control extended Delete) so character traffic retains headroom, while shell-bound character presses atomically reserve downstream space (`s_key_evt_shell_chars`) against both 1024-byte downstream rings (`TERM_INPUT_BUF` and `KB_BUFFER_SIZE`, 1023 usable slots each) and retire reservations atomically with ring insertion (`input_deliver_terminal_char_reserved()` / `input_deliver_console_char_reserved()`). Session resets reclaim stale terminal/pre-session slots via `input_reclaim_stale_terminal_events()` while preserving queued events for unrelated windows. On a live interactive desktop, the compositor claims exclusive dispatch ownership under IF-preserving atomic `s_dispatch_busy` and drains the queue with atomic pop-before-dispatch via `wm_needs_redraw()` BEFORE `wm_handle_mouse()` and client rendering (`gallery_render()` / `terminal_render()`), validating the ingestion target so deferred keys never cross window, control, or caret focus transitions and unfocused live-desktop keys are dropped (with explicit degraded boot console fallback via `terminal_needs_console_fallback()` when boot `terminal_open()` fails while a live shell runs, handing over cleanly with `keyboard_console_clear()` and Ctrl+C line cancellation when the window later opens). In non-live modes (headless compositor, early boot console, or pre-desktop tests), `terminal_trygetchar()` and `keyboard_trygetchar()` drain on demand (`input_drain_key_events_on_demand()`) and fall back to the open terminal or console ring (`keyboard_console_push()`). `input_dispatch()` checks the global hotkey hook (with immediate ingestion-time Alt+F4 generation-checked close and Ctrl+C SIGINT), then focused controls (`ctrl_handle_key()`, translating extended Delete `E0 53` / HID `0x4C` to `0x7F` for textboxes only), then the focused terminal (`terminal_key_input()`).

**Mouse.** [`mouse.c`](../../src/kernel/drivers/mouse.c) keeps one shared cursor position and button mask under a spinlock, fed by PS/2 packets, USB relative reports, and absolute positions from the VirtIO tablet and VirtualBox. Positions are clamped to the screen. The [compositor](compositor.md) reads the merged state and passes it to the desktop, then to the window manager, which forwards clicks to controls inside the window with `ctrl_handle_mouse()`.

```mermaid
flowchart LR
    PS2[PS/2 IRQ] --> Q[IRQ-safe key_event queue]
    USB[USB HID] --> Q
    Q --> D[input_dispatch]
    D -- Hotkeys --> HK[Alt+F4 / Ctrl+C / hook]
    D -- Focused control --> CTRL[ctrl_handle_key]
    D -- Focused terminal --> T[terminal input ring]
    D -- Boot / headless --> KB[1024-byte kb buffer]
    M[mouse sources] --> MS[shared cursor state] --> C[compositor] --> D2[desktop / WM / controls]
```

**Focus in controls.** A control gains focus when clicked or through `ctrl_set_focus()` in [`controls.c`](../../src/desktop/controls.c). `input_dispatch()` routes printable characters, Backspace and Delete (`0x7F` from both PS/2 `E0 53` and USB HID `0x4C`) to `ctrl_handle_key()` for the focused window before checking the focused terminal, and `wm_destroy_window()` retires all controls via `ctrl_destroy_all()` before freeing the window slot.

## What are its interfaces?

| Interface | Status |
| --- | --- |
| `keyboard_inject_scancode()`, `keyboard_inject_hid_key()` | Shipped: test and USB entry points |
| `terminal_key_input()`, `terminal_is_open()` | Shipped: the terminal's input path |
| `mouse_update_relative()`, `mouse_merge_absolute()` | Shipped: pointer sources |
| `input_get_modifiers()` | Shipped (section 1): lock-free combined PS/2 + USB HID modifier bitmap |
| `struct key_event`, `input_push_key_event()`, `input_dispatch()`, `input_drain_key_events()` | Shipped (section 2): unified PS/2 + USB HID key event queue and focus-aware dispatch pipeline |
| `wm_register_hotkey()` | Planned, section 4 (plugs into `input_set_hotkey_handler()`) |

## How do I use it?

Type in the Command Prompt after boot. Arrow keys recall shell history and Alt+F4 closes the focused window. Ctrl+C does not interrupt a program yet: `cmd.exe` sets no console foreground group, and a pending signal is never delivered because nothing calls `signal_check()` ([Process Model Extensions](../kernel/process-model-extensions.md)). PS/2 modifier, USB modifier slot, and crash-hook tests run with `bash scripts/test.sh SUITE=desktop`.

## What is not implemented yet?

- **Tab navigation**: [Focus Model and Tab Navigation](../../todo/06-desktop-foundation/TODO-03-input-system.md#3-focus-model-and-tab-navigation), with Enter and Escape for dialogs.
- **Hotkey table**: [Global Hotkey Dispatch Table](../../todo/06-desktop-foundation/TODO-03-input-system.md#4-global-hotkey-dispatch-table). [Keyboard Shortcuts](../../todo/08-graphics-ui/TODO-08-window-manager.md#5-keyboard-shortcuts--task-switching) in the window manager roadmap plans a second table; reconciling them into one is filed in section 4.
- **Bare-metal bugs**: [Bare-Metal Input Bugs](../../todo/06-desktop-foundation/TODO-03-input-system.md#5-bare-metal-input-bugs-focus--mouse) (mouse boundary jump and bare-metal keyboard focus verification). Window-close teardown (`terminal_on_window_destroyed()`), generation-checked terminal routing/rendering (`terminal_matches_window()`), and single-shell Start > Terminal ownership (`terminal_launch_from_desktop()`) are already in place from §2.
- **Input methods**: composition for East Asian languages builds on this pipeline in [UI Accessibility, Automation and IME](../graphics/accessibility-ime.md).

## How does it compare with Windows 11 and Linux?

Windows 11 tracks left and right modifiers per thread, delivers `WM_KEYDOWN` to the focused window, moves focus with Tab through dialog controls and registers global shortcuts with `RegisterHotKey`. Wayland compositors deliver keys to the focused surface with full modifier state, and X11 programs grab global keys with `XGrabKey`. Impossible OS now ships unified modifier tracking and focus-aware `struct key_event` / `input_dispatch()` routing; Tab navigation and the general hotkey registration table remain to build in sections 3 and 4.

## See also

- [Input System roadmap](../../todo/06-desktop-foundation/TODO-03-input-system.md)
- [Window Management Basics](window-management.md)
- [Control Library](control-library.md)
- [Input Drivers](../hardware/input-system.md), the keyboard and mouse drivers underneath
