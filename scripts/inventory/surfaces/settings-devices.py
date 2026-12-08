"""Surface module: Settings > Bluetooth & devices (category page, Add device
dialog, Devices, Printers & scanners, Mobile devices, Cameras, Mouse, AutoPlay,
USB, plus documented equivalent records for hardware-absent Touchpad, Pen and
Touch).

Owner: todo/08-graphics-ui/TODO-17-win11-parity-inventory.md section 10.
Writes docs/design/inventory/settings/devices.json:

    python3 scripts/inventory/capture.py --surface settings --file devices --module settings-devices
"""
import time

import settings_page as sp

SURFACE = "settings"
HOSTS = sp.HOSTS
LABELS = list(sp.LABELS)
VALUES = list(sp.VALUES)
IDENTITY = list(sp.IDENTITY)
ENVIRONMENT_LISTS = [
    {"automationId": "SystemSettings_Devices_InputDeviceList_SettingsListItemsRepeater"},
    {"automationId": "SystemSettings_Devices_AudioDeviceList_SettingsListItemsRepeater"},
    {"automationId": "SystemSettings_Devices_OtherDeviceList_SettingsListItemsRepeater"},
    {"automationId": "SystemSettings_Printers_ListView"},
]

_dlg = {}


def _open_add_device_dialog(ctx):
    w, _ = sp.open_uri(ctx, "ms-settings:bluetooth")
    btn = ctx.find(within=w, controlType="Button", name="Add device", depth=12, timeout=15)
    x, y, bw, bh = btn.bounds
    ctx.click_at(x + bw // 2, y + bh // 2)
    time.sleep(sp.SETTLE)
    ctx.find(within=w, name="Add a device", depth=12, timeout=15)
    _dlg["win"] = w


def _root_add_device_dialog(ctx):
    return _dlg["win"]


def _close_add_device_dialog(ctx):
    try:
        win = _dlg.pop("win", None)
        if win is not None:
            sp.dismiss_dialog(ctx, root=win)
    finally:
        sp.close(ctx)


SCENES = [
    sp.page_scene("devices", "Bluetooth & devices", "ms-settings:bluetooth"),
    dict(slug="devices-add-dialog", label="Add a device dialog", kind="dialog",
         open=_open_add_device_dialog, root=_root_add_device_dialog, close=_close_add_device_dialog, expand=False),
    sp.page_scene("devices-connected", "Devices", "ms-settings:connecteddevices"),
    sp.page_scene("devices-printers", "Printers & scanners", "ms-settings:printers"),
    sp.page_scene("devices-mobile", "Mobile devices", "ms-settings:mobile-devices"),
    sp.page_scene("devices-cameras", "Cameras", "ms-settings:camera"),
    sp.page_scene("devices-mouse", "Mouse", "ms-settings:mousetouchpad"),
    sp.page_scene("devices-autoplay", "AutoPlay", "ms-settings:autoplay"),
    sp.page_scene("devices-usb", "USB", "ms-settings:usb"),
]

# Plan review alignment (2026-12-08): Touchpad, Pen and Touch are marked absent
# in docs/design/inventory/expected.json (sibling: settings/devices) because no
# stand-in or build-matched host hardware can expose them. They are recorded as
# explicit equivalent pages citing their Devices sibling, without fabricating
# unobserved gesture menuItem records.
HAND = [
    {
        "id": "devices.touchpad",
        "parent": "devices",
        "kind": "page",
        "label": "Touchpad",
        "order": 900,
        "openedBy": "ms-settings:devices-touchpad",
        "behaviour": "Absent on the reference VM, stand-in and host (no emulated precision touchpad exists for QEMU or Hyper-V); Impossible OS designs Touchpad (taps, scroll and zoom, three-finger, four-finger and advanced gestures) from the captured settings/devices sibling. Fixed gesture choice lists remain unverified until a build-matched physical touchpad capture is available.",
    },
    {
        "id": "devices.pen",
        "parent": "devices",
        "kind": "page",
        "label": "Pen & Windows Ink",
        "order": 901,
        "openedBy": "ms-settings:pen",
        "behaviour": "Absent on the reference VM, stand-in and host (no emulated pen digitizer has a Windows driver); Impossible OS designs Pen settings from the captured settings/devices sibling.",
    },
    {
        "id": "devices.touch",
        "parent": "devices",
        "kind": "page",
        "label": "Touch",
        "order": 902,
        "openedBy": "ms-settings:devices-touch",
        "behaviour": "Absent on the reference VM, stand-in and host (QEMU virtio multitouch fails to start under virtio-win 0.1.302 with code 10); Impossible OS designs Touch settings from the captured settings/devices sibling.",
    },
]
