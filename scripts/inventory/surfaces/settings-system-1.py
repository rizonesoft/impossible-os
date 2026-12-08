"""Surface module: Settings > System, Part 1 (Display, Sound, Notifications, Focus,
Power & battery, Storage, Nearby sharing, Multitasking) on the reference VM.

Owner: todo/08-graphics-ui/TODO-17-win11-parity-inventory.md section 10.
Writes docs/design/inventory/settings/system-1.json:

    python3 scripts/inventory/capture.py --surface settings --file system-1 --module settings-system-1

Stand-in variants (battery charging/discharging/saver, brightness, lid & power
buttons, HD Audio sound output, and two-display arrangement) publish to their
own files (system-1-charging.json, system-1-discharging.json, system-1-saver.json,
system-1-dual.json) so refreshing one variant never drops records from another.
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
    ({"automationId": "SystemSettings_Personalize_Theme_Gallery_CapAtSix_GridView"}, "theme-gallery"),
]
ENVIRONMENT_LISTS = [
    {"automationId": "SystemSettings_AdvancedGraphics_AppList_ListView"},
    {"automationId": "SystemSettings_Audio_OutputDeviceList_ListView"},
    {"automationId": "SystemSettings_Audio_InputDeviceList_ListView"},
    {"automationId": "SystemSettings_Notifications_AppList_ListView"},
    {"automationId": "SystemSettings_StorageSense_Breakdown_ListView"},
    {"automationId": "SystemSettings_DisksAndVolumes_ListView"},
]


def _click_card(ctx, win, name):
    """Find a navigation card or button by name inside Settings and click it."""
    el = ctx.find(within=win, name=name, depth=12, timeout=15)
    x, y, w, h = el.bounds
    ctx.click_at(x + w // 2, y + h // 2)
    time.sleep(sp.SETTLE)


def _open_advanced_display(ctx, win, content):
    _click_card(ctx, content, "Advanced display")
    sp.scroll_to_end(ctx, sp.content(ctx, win=win), expand=True)


def _open_storage_spaces(ctx, win, content):
    _click_card(ctx, content, "Storage Spaces")
    sp.scroll_to_end(ctx, sp.content(ctx, win=win), expand=True)


SCENES = [
    sp.page_scene("system-1", "Display", "ms-settings:display"),
    sp.page_scene("system-1-night-light", "Night light", "ms-settings:nightlight"),
    sp.page_scene("system-1-display-advanced", "Advanced display", "ms-settings:display",
                  after_open=_open_advanced_display, root_fn=lambda ctx, _s: sp.content(ctx)),
    sp.page_scene("system-1-graphics", "Graphics", "ms-settings:display-advancedgraphics"),
    sp.page_scene("system-1-sound", "Sound", "ms-settings:sound"),
    sp.page_scene("system-1-volume-mixer", "Volume mixer", "ms-settings:apps-volume"),
    sp.page_scene("system-1-notifications", "Notifications", "ms-settings:notifications"),
    sp.page_scene("system-1-focus", "Focus", "ms-settings:quiethours"),
    sp.page_scene("system-1-power", "Power & battery", "ms-settings:powersleep"),
    sp.page_scene("system-1-storage", "Storage", "ms-settings:storagesense", settle_extra=8),
    sp.page_scene("system-1-storage-sense", "Storage Sense", "ms-settings:storagepolicies"),
    sp.page_scene("system-1-disks-volumes", "Disks & volumes", "ms-settings:disksandvolumes", settle_extra=4),
    sp.page_scene("system-1-storage-spaces", "Storage Spaces", "ms-settings:storagesense", settle_extra=8,
                  after_open=_open_storage_spaces, root_fn=lambda ctx, _s: sp.content(ctx)),
    sp.page_scene("system-1-nearby-sharing", "Nearby sharing", "ms-settings:crossdevice"),
    sp.page_scene("system-1-multitasking", "Multitasking", "ms-settings:multitasking"),
]
