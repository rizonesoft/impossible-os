"""Surface module: Settings > System, Part 1 (Display, Sound, Notifications, Focus,
Power & battery, Storage, Nearby sharing, Multitasking) on the reference VM.

Owner: todo/08-graphics-ui/TODO-17-win11-parity-inventory.md section 10.
Writes docs/design/inventory/settings/system-1.json:

    python3 scripts/inventory/capture.py --surface settings --file system-1 --module settings-system-1
"""
import time

import settings_page as sp

SURFACE = "settings"
HOSTS = sp.HOSTS
LABELS = list(sp.LABELS) + [
    ({"nameSuffix": " percent of disk space used"}, "Disk space used percent"),
    ({"nameSuffix": " GB used"}, "Disk space used"),
    ({"nameSuffix": " GB free"}, "Disk space free"),
]
VALUES = list(sp.VALUES) + [
    {"automationIdPrefix": "SystemSettings_StorageSense_Volume"},
    {"automationIdPrefix": "SystemSettings_Display_Resolution_Value"},
    {"automationIdPrefix": "SystemSettings_Power_"},
    {"nameSuffix": " percent of disk space used"},
    {"nameSuffix": " GB used"},
    {"nameSuffix": " GB free"},
]
IDENTITY = list(sp.IDENTITY) + [
    ({"namePrefix": "Choose where to play sound"}, "output-devices"),
    ({"namePrefix": "Choose a device for speaking or recording"}, "input-devices"),
]
ENVIRONMENT_LISTS = [
    {"automationId": "SystemSettings_AdvancedGraphics_AppList_ListView"},
    {"automationId": "SystemSettings_Audio_OutputDeviceList_ListView"},
    {"automationId": "SystemSettings_Audio_InputDeviceList_ListView"},
    {"automationId": "SystemSettings_Notifications_AppList_ListView"},
    {"automationId": "SystemSettings_StorageSense_Breakdown_ListView"},
    {"automationId": "SystemSettings_DisksAndVolumes_ListView"},
]
# Omit VM-specific selected listitems inside hardware device ComboBoxes while preserving controlType="combobox".
OMIT = [
    {"controlType": "ListItem", "namePrefix": "Display 1:"},
    {"controlType": "ListItem", "name": "No output devices found"},
    {"controlType": "ListItem", "name": "No input devices found"},
]

# Hardware/environment device selectors whose choices are machine-specific rather than fixed enums.
DEVICE_COMBO_IDS = (
    "SystemSettings_Display_AdvancedDisplaySettingsTargetSelectionAllTargets_ComboBox",
    "SystemSettings_Audio_OutputList_ComboBox",
    "SystemSettings_Audio_InputList_ComboBox",
)

_combos = {}


def _click_card(ctx, win, name):
    """Find a navigation card or button by name inside Settings and click it."""
    el = ctx.find(within=win, name=name, depth=12, timeout=15)
    x, y, w, h = el.bounds
    ctx.click_at(x + w // 2, y + h // 2)
    time.sleep(sp.SETTLE)


def _open_advanced_display(ctx, win, content):
    _click_card(ctx, content, "Advanced display")
    sp.scroll_to_end(ctx, sp.content(ctx, win=sp.window(ctx)), expand=True)


def _open_priority_notifications(ctx, win, content):
    _click_card(ctx, content, "Set priority notifications")
    sp.scroll_to_end(ctx, sp.content(ctx, win=sp.window(ctx)), expand=True)


def _open_cleanup(ctx, win, content):
    _click_card(ctx, content, "Cleanup recommendations")
    sp.scroll_to_end(ctx, sp.content(ctx, win=sp.window(ctx)), expand=True)


def _open_storage_spaces(ctx, win, content):
    _click_card(ctx, content, "Storage Spaces")
    sp.scroll_to_end(ctx, sp.content(ctx, win=sp.window(ctx)), expand=True)


SCENES = [
    sp.page_scene("system-1", "Display", "ms-settings:display", marker="Brightness & color", count=True,
                  combos_out=_combos),
    sp.page_scene("system-1-night-light", "Night light", "ms-settings:nightlight", marker="Turn on now", count=True,
                  combos_out=_combos),
    sp.page_scene("system-1-display-advanced", "Advanced display", "ms-settings:display", marker="Brightness & color",
                  count=True, after_open=_open_advanced_display, root_fn=lambda ctx, _s: sp.content(ctx),
                  combos_out=_combos, skip_combo_ids=DEVICE_COMBO_IDS),
    sp.page_scene("system-1-graphics", "Graphics", "ms-settings:display-advancedgraphics", marker="Default settings",
                  count=True, combos_out=_combos, skip_combo_ids=DEVICE_COMBO_IDS),
    sp.page_scene("system-1-sound", "Sound", "ms-settings:sound", marker="Output", count=True, combos_out=_combos,
                  skip_combo_ids=DEVICE_COMBO_IDS),
    sp.page_scene("system-1-volume-mixer", "Volume mixer", "ms-settings:apps-volume", marker="Volume", count=True,
                  combos_out=_combos, skip_combo_ids=DEVICE_COMBO_IDS),
    sp.page_scene("system-1-notifications", "Notifications", "ms-settings:notifications", marker="Notifications",
                  count=True, combos_out=_combos),
    sp.page_scene("system-1-priority-notifications", "Priority notifications", "ms-settings:notifications",
                  marker="Notifications", count=True, after_open=_open_priority_notifications,
                  root_fn=lambda ctx, _s: sp.content(ctx), combos_out=_combos),
    sp.page_scene("system-1-focus", "Focus", "ms-settings:quiethours", marker="Start focus session", count=True,
                  combos_out=_combos),
    sp.page_scene("system-1-power", "Power & battery", "ms-settings:powersleep", count=True, combos_out=_combos),
    sp.page_scene("system-1-storage", "Storage", "ms-settings:storagesense", settle_extra=8, count=True,
                  combos_out=_combos),
    sp.page_scene("system-1-storage-sense", "Storage Sense", "ms-settings:storagepolicies", count=True,
                  combos_out=_combos),
    sp.page_scene("system-1-cleanup", "Cleanup recommendations", "ms-settings:storagesense", settle_extra=8,
                  count=True, after_open=_open_cleanup, root_fn=lambda ctx, _s: sp.content(ctx), combos_out=_combos),
    sp.page_scene("system-1-disks-volumes", "Disks & volumes", "ms-settings:disksandvolumes", settle_extra=4,
                  count=True, combos_out=_combos),
    sp.page_scene("system-1-storage-spaces", "Storage Spaces", "ms-settings:storagesense", settle_extra=8,
                  count=True, after_open=_open_storage_spaces, root_fn=lambda ctx, _s: sp.content(ctx),
                  combos_out=_combos),
    sp.page_scene("system-1-nearby-sharing", "Nearby sharing", "ms-settings:crossdevice", marker="Nearby sharing",
                  count=True, combos_out=_combos),
    sp.page_scene("system-1-multitasking", "Multitasking", "ms-settings:multitasking", marker="Snap windows",
                  count=True, combos_out=_combos),
]


def METRICS(records):
    """Attach captured fixed-choice ComboBox options as menuItem children of their ComboBox records."""
    return sp.combo_choice_records(records, _combos)
