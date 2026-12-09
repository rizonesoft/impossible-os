"""Surface module: Settings > Bluetooth & devices (category page, Add device
dialog, Devices, Printers & scanners + printer detail page, Mobile devices,
Cameras, Mouse, AutoPlay, USB, plus documented equivalent records for
hardware-absent Touchpad, Pen and Touch).

Owner: todo/08-graphics-ui/TODO-17-win11-parity-inventory.md section 10.
Writes docs/design/inventory/settings/devices.json:

    python3 scripts/inventory/capture.py --surface settings --file devices --module settings-devices
"""
import time

import capture_core as core
import settings_page as sp

SURFACE = "settings"
HOSTS = sp.HOSTS
OMIT = list(sp.OMIT)
KINDS = list(sp.KINDS)
LABELS = list(sp.LABELS) + [
    ({"automationId": "ListViewDevices"}, "Discovered devices list"),
]
VALUES = list(sp.VALUES)
IDENTITY = list(sp.IDENTITY) + [
    ({"automationId": "ChooseDeviceTypeHeading", "name": "Add a device"}, "choose-device-heading"),
    ({"automationId": "ChooseDeviceTypeHeading", "namePrefix": "Choose the kind"}, "choose-device-subtitle"),
    ({"automationId": "DeviceDiscoveryCantConnectHeading", "namePrefix": "Couldn"}, "cant-connect-heading"),
    ({"automationId": "DeviceDiscoveryCantConnectHeading", "namePrefix": "Here are some things"},
     "cant-connect-tips-heading"),
    ({"automationId": "SystemSettings_AdvancedPrinters_Banner_Info_DescriptionTextBlock", "name": "Printer status:"},
     "printer-status-label"),
    ({"automationId": "SystemSettings_AdvancedPrinters_Banner_Info_DescriptionTextBlock", "nth": 2},
     "printer-status-value"),
    ({"automationId": "SystemSettings_Printer_Advanced_ComboBox"}, "printer-detail"),
    ({"name": "Microsoft Print to PDF settings"}, "printer-settings"),
    ({"automationIdPrefix": "SWD", "name": "Open print queue"}, "open-print-queue"),
    ({"automationIdPrefix": "SWD", "name": "Print test page"}, "print-test-page"),
    ({"automationIdPrefix": "SWD", "name": "Printer properties"}, "printer-properties"),
    ({"automationIdPrefix": "SWD", "name": "Printing preferences"}, "printing-preferences"),
    ({"automationIdPrefix": "SWD", "name": "Hardware properties"}, "hardware-properties"),
    ({"automationIdPrefix": "SWD", "name": "Rename"}, "rename-printer"),
    ({"automationIdPrefix": "SWD", "name": "Pause"}, "pause-printer"),
]
ENVIRONMENT_LISTS = [
    {"automationId": "SystemSettings_Devices_InputDeviceList_SettingsListItemsRepeater"},
    {"automationId": "SystemSettings_Devices_AudioDeviceList_SettingsListItemsRepeater"},
    {"automationId": "SystemSettings_Devices_OtherDeviceList_SettingsListItemsRepeater"},
    {"automationId": "SystemSettings_Device_PrinterList_ListView"},
]

_dlg = {}
_combos = {}

# Built-in OS AutoPlay actions; registered application handlers (e.g. "Play (Windows Media Player)")
# depend on installed apps and are excluded at capture time.
AUTOPLAY_COMBO_IDS = frozenset({
    "SystemSettings_Autoplay_StorageHandler_ComboBox",
    "SystemSettings_Autoplay_CameraStorageHandler_ComboBox",
})
AUTOPLAY_INVARIANT_ACTIONS = frozenset({
    "Take no action",
    "Ask me every time",
    "Open folder to view files (File Explorer)",
    "Configure storage settings (Settings)",
})


def filter_autoplay_option(combo_key, option_label):
    """Keep only invariant OS actions on AutoPlay handler selectors."""
    if combo_key in AUTOPLAY_COMBO_IDS:
        return option_label in AUTOPLAY_INVARIANT_ACTIONS
    return True


def _open_add_device_dialog(ctx):
    w, _ = sp.open_uri(ctx, "ms-settings:bluetooth", marker="Add device")
    btn = ctx.find(within=w, controlType="Button", name="Add device", depth=12, timeout=15)
    x, y, bw, bh = btn.bounds
    ctx.click_at(x + bw // 2, y + bh // 2)
    time.sleep(sp.SETTLE)
    w = sp.window(ctx)
    # Isolate the nested "Add a device" ApplicationFrameWindow strictly (never fall back to the background Settings window).
    dlg = ctx.find(within=w, className="ApplicationFrameWindow", name="Add a device", depth=4, timeout=15)
    ctx.find(within=dlg, automationId="DevicesFlowFrame", depth=6, timeout=10)
    _dlg["win"] = dlg


ADD_DEVICE_DEST_IDS = ("SelectDeviceHeading", "DeviceDiscoveryCantConnectHeading")


def _open_add_device_kind(ctx, button_aid, *, timeout=15):
    """Open a fresh Add a device chooser and advance into one device-kind destination page.

    Waits for a destination-specific heading (SelectDeviceHeading or
    DeviceDiscoveryCantConnectHeading) and ensures ChooseDeviceTypeHeading is
    no longer visible; raises core.Incomplete on timeout instead of publishing
    the chooser as a destination.
    """
    _open_add_device_dialog(ctx)
    btn = ctx.find(within=_dlg["win"], automationId=button_aid, depth=10, timeout=timeout)
    x, y, bw, bh = btn.bounds
    ctx.click_at(x + bw // 2, y + bh // 2)
    deadline = time.monotonic() + timeout
    com_err = getattr(getattr(ctx, "live", None), "COMError", None)
    while time.monotonic() < deadline:
        time.sleep(0.3)
        w = sp.window(ctx)
        dlg = ctx.find(within=w, className="ApplicationFrameWindow", name="Add a device", depth=4, timeout=5)
        aids = {
            el.automation_id
            for el in sp._walk_descendants(dlg, com_error=com_err, max_depth=8)
            if not el.offscreen and el.automation_id
        }
        if any(dest in aids for dest in ADD_DEVICE_DEST_IDS) and "ChooseDeviceTypeHeading" not in aids:
            _dlg["win"] = dlg
            return dlg
    raise core.Incomplete(f"Add a device chooser did not transition after clicking {button_aid}")


ADD_DEVICE_KIND_ENV = list(ENVIRONMENT_LISTS) + [
    {"controlType": "List", "className": "ListView"},
]
ADD_DEVICE_KIND_OMIT = [
    {"controlType": "Text", "name": "•"},
]


def _root_add_device_dialog(ctx):
    return _dlg["win"]


def _close_add_device_dialog(ctx):
    try:
        _dlg.pop("win", None)
        sp.dismiss_dialog(ctx)
    finally:
        sp.close(ctx)


PRINTER_DETAIL_OMIT = [
    # Omit descriptive subtitles beneath printer settings cards while preserving setting and button labels.
    {"controlType": "Text", "className": "TextBlock", "automationId": "",
     "parentClassName": "NamedContainerAutomationPeer"},
]


def _open_printer_detail(ctx, win, content):
    el = ctx.find(within=content, name="Microsoft Print to PDF", depth=12, timeout=15)
    x, y, w, h = el.bounds
    ctx.click_at(x + w // 2, y + h // 2)
    time.sleep(sp.SETTLE)


SCENES = [
    sp.page_scene("devices", "Bluetooth & devices", "ms-settings:bluetooth", marker="Add device",
                  combos_out=_combos, skip_subtrees=ENVIRONMENT_LISTS),
    dict(slug="devices-add-dialog", label="Add a device dialog", kind="dialog",
         open=_open_add_device_dialog, root=_root_add_device_dialog, close=_close_add_device_dialog, expand=False),
    dict(slug="devices-add-bluetooth", label="Add a device: Bluetooth", kind="dialog",
         open=lambda ctx: _open_add_device_kind(ctx, "BluetoothDevicesButton"),
         root=_root_add_device_dialog, close=_close_add_device_dialog, expand=False,
         environment_lists=ADD_DEVICE_KIND_ENV, omit=ADD_DEVICE_KIND_OMIT),
    dict(slug="devices-add-wireless-dock", label="Add a device: Wireless display or dock", kind="dialog",
         open=lambda ctx: _open_add_device_kind(ctx, "DisplayDevicesButton"),
         root=_root_add_device_dialog, close=_close_add_device_dialog, expand=False,
         environment_lists=ADD_DEVICE_KIND_ENV, omit=ADD_DEVICE_KIND_OMIT),
    dict(slug="devices-add-everything-else", label="Add a device: Everything else", kind="dialog",
         open=lambda ctx: _open_add_device_kind(ctx, "OtherDevicesButton"),
         root=_root_add_device_dialog, close=_close_add_device_dialog, expand=False,
         environment_lists=ADD_DEVICE_KIND_ENV, omit=ADD_DEVICE_KIND_OMIT),
    sp.page_scene("devices-connected", "Devices", "ms-settings:connecteddevices", marker="Add device",
                  combos_out=_combos, skip_subtrees=ENVIRONMENT_LISTS),
    sp.page_scene("devices-printers", "Printers & scanners", "ms-settings:printers", marker="Printer preferences",
                  combos_out=_combos, skip_subtrees=ENVIRONMENT_LISTS),
    sp.page_scene("devices-printer-detail", "Printer detail", "ms-settings:printers", marker="Printer preferences",
                  dest_marker="Printer status:", after_open=_open_printer_detail,
                  root_fn=lambda ctx, _s: sp.content(ctx), combos_out=_combos, skip_subtrees=ENVIRONMENT_LISTS,
                  omit=PRINTER_DETAIL_OMIT),
    sp.page_scene("devices-mobile", "Mobile devices", "ms-settings:mobile-devices",
                  combos_out=_combos, skip_subtrees=ENVIRONMENT_LISTS),
    sp.page_scene("devices-cameras", "Cameras", "ms-settings:camera",
                  combos_out=_combos, skip_subtrees=ENVIRONMENT_LISTS),
    sp.page_scene("devices-mouse", "Mouse", "ms-settings:mousetouchpad", marker="Primary mouse button",
                  combos_out=_combos, skip_subtrees=ENVIRONMENT_LISTS),
    sp.page_scene("devices-autoplay", "AutoPlay", "ms-settings:autoplay", marker="AutoPlay",
                  combos_out=_combos, skip_subtrees=ENVIRONMENT_LISTS, option_filter=filter_autoplay_option),
    sp.page_scene("devices-usb", "USB", "ms-settings:usb",
                  combos_out=_combos, skip_subtrees=ENVIRONMENT_LISTS),
]

# Plan review alignment: Touchpad, Pen and Touch are marked absent in
# docs/design/inventory/expected.json (sibling: settings/devices) because no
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


def METRICS(records):
    """Attach captured fixed-choice ComboBox options (Mouse, AutoPlay, etc.) as menuItem children."""
    return sp.combo_choice_records(records, _combos)
