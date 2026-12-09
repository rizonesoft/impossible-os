"""Surface module: Settings > System, Part 1 (Display, Sound, Notifications, Focus,
Power & battery, Storage, Nearby sharing, Multitasking) on the reference VM.

Owner: todo/08-graphics-ui/TODO-17-win11-parity-inventory.md section 10.
Writes docs/design/inventory/settings/system-1.json:

    python3 scripts/inventory/capture.py --prepare notifications:groups --surface settings --file system-1 --module settings-system-1 --merge
"""
import time

import settings_page as sp

SURFACE = "settings"
HOSTS = sp.HOSTS
OMIT = list(sp.OMIT)
KINDS = list(sp.KINDS)
POWER_APPLIED_SPEC = {"controlType": "Text", "className": "TextBlock", "nameSuffix": " applied"}
POWER_MODE_CARD_SPEC = {"controlType": "Group", "className": "NamedContainerAutomationPeer", "namePrefix": "Power Mode,"}
POWER_PROGRESS_SPEC = {"automationId": "SystemSettings_PowerAndSleep_EnergySaving_ProgressBar"}
POWER_MODE_VALUE_SPEC = {"automationId": "SystemSettings_PowerAndBattery_PowerModes2_ValueTextBlock"}
LABELS = list(sp.LABELS) + [
    ({"nameSuffix": " percent of disk space used"}, "Disk space used percent"),
    ({"nameSuffix": " GB used"}, "Disk space used"),
    ({"nameSuffix": " GB free"}, "Disk space free"),
    ({"namePrefix": "Sample "}, "Notification sender"),
    ({"automationId": "1110"}, "Optimize Drives description"),
    ({"automationId": "1108"}, "Optimize Drives schedule hint"),
    ({"automationId": "1101"}, "Optimize Drives status frame"),
    (POWER_APPLIED_SPEC, "Energy recommendations applied"),
    (POWER_MODE_CARD_SPEC, "Power mode"),
    (POWER_PROGRESS_SPEC, "Energy recommendations progress"),
    (POWER_MODE_VALUE_SPEC, "Selected power mode"),
]
VALUES = list(sp.VALUES) + [
    {"automationIdPrefix": "SystemSettings_StorageSense_Volume"},
    {"automationIdPrefix": "SystemSettings_Display_Resolution_Value"},
    {"automationIdPrefix": "SystemSettings_Power_"},
    {"nameSuffix": " percent of disk space used"},
    {"nameSuffix": " GB used"},
    {"nameSuffix": " GB free"},
    {"namePrefix": "Sample "},
    POWER_APPLIED_SPEC,
    POWER_MODE_CARD_SPEC,
    POWER_PROGRESS_SPEC,
    POWER_MODE_VALUE_SPEC,
]
IDENTITY = list(sp.IDENTITY) + [
    (POWER_APPLIED_SPEC, "energy-recommendations-progress"),
    (POWER_MODE_CARD_SPEC, "power-mode"),
    ({"namePrefix": "Choose where to play sound"}, "output-devices"),
    ({"namePrefix": "Choose a device for speaking or recording"}, "input-devices"),
    ({"name": "Desktop mode"}, "desktop-mode-label"),
    ({"name": "Active signal mode"}, "active-signal-mode-label"),
    ({"name": "Variable refresh rate"}, "variable-refresh-rate-label"),
    ({"name": "Bit depth"}, "bit-depth-label"),
    ({"name": "Color format"}, "color-format-label"),
    ({"name": "Color space"}, "color-space-label"),
    ({"automationId": "SystemSettings_Display_AdvancedDisplaySettingsMonitorDetailsInfoAllTargets_ValueTextBlock",
      "nth": 1}, "desktop-mode-value"),
    ({"automationId": "SystemSettings_Display_AdvancedDisplaySettingsMonitorDetailsInfoAllTargets_ValueTextBlock",
      "nth": 2}, "active-signal-mode-value"),
    ({"automationId": "SystemSettings_Display_AdvancedDisplaySettingsMonitorDetailsInfoAllTargets_ValueTextBlock",
      "nth": 3}, "variable-refresh-rate-value"),
    ({"automationId": "SystemSettings_Display_AdvancedDisplaySettingsMonitorDetailsInfoAllTargets_ValueTextBlock",
      "nth": 4}, "bit-depth-value"),
    ({"automationId": "SystemSettings_Display_AdvancedDisplaySettingsMonitorDetailsInfoAllTargets_ValueTextBlock",
      "nth": 5}, "color-format-value"),
    ({"automationId": "SystemSettings_Display_AdvancedDisplaySettingsMonitorDetailsInfoAllTargets_ValueTextBlock",
      "nth": 6}, "color-space-value"),
    ({"automationId": "SystemSettings_QuietMoments_On_Scheduled_Enabled_DescriptionTextBlock", "name": "Turn on"},
     "scheduled-turn-on-label"),
    ({"automationId": "SystemSettings_QuietMoments_On_Scheduled_Enabled_DescriptionTextBlock", "name": "Turn off"},
     "scheduled-turn-off-label"),
    ({"automationId": "SystemSettings_QuietMoments_On_Scheduled_Enabled_DescriptionTextBlock", "name": "Repeat"},
     "scheduled-repeat-label"),
    ({"automationId": "SystemSettings_FocusAssist_FocusTheme_FocusSession_Duration_FocusSessionDecreaseButton"},
     "focus-duration-decrease"),
    ({"automationId": "SystemSettings_FocusAssist_FocusTheme_FocusSession_Duration_FocusSessionIncreaseButton"},
     "focus-duration-increase"),
    ({"nameSuffix": " GB used"}, "disk-space-used"),
    ({"nameSuffix": " GB free"}, "disk-space-free"),
    ({"namePrefix": "Sample "}, "notification-sender"),
    ({"automationId": "EntityItemButton", "namePrefix": "Temporary files"}, "cleanup-temporary-files"),
    ({"automationId": "EntityItemButton", "namePrefix": "Large or unused files"}, "cleanup-large-unused-files"),
    ({"automationId": "EntityItemButton", "namePrefix": "Files synced to the cloud"}, "cleanup-cloud-files"),
    ({"automationId": "EntityItemButton", "namePrefix": "Unused apps"}, "cleanup-unused-apps"),
    ({"automationId": "CharmInfoGrid", "name": "OneDrive"}, "charm-onedrive"),
    ({"automationId": "CharmInfoGrid", "name": "App list"}, "charm-app-list"),
    ({"automationId": "CharmInfoGrid", "name": "Preferences"}, "charm-preferences"),
    ({"automationId": "1110"}, "optimize-intro-text"),
    ({"automationId": "1108"}, "optimize-help-text"),
    ({"automationId": "1101"}, "optimize-status-group"),
    ({"automationId": "Label", "name": "Filter by:"}, "filter-by-label"),
    ({"automationId": "Label", "name": "Sort by:"}, "sort-by-label"),
    ({"automationId": "SystemSettings_Display_AdvancedDisplaySettingsMonitorDetailsInfo_DescriptionTextBlock"},
     "hdr-capability-label"),
    ({"automationId": "SystemSettings_Display_AdvancedDisplaySettingsMonitorDetailsInfo_ValueTextBlock"},
     "hdr-capability-value"),
    ({"automationId": "SystemSettings_Notifications_AppNotificationPrioritizationSetting_RadioButton", "nth": 1},
     "priority-top"),
    ({"automationId": "SystemSettings_Notifications_AppNotificationPrioritizationSetting_RadioButton", "nth": 2},
     "priority-high"),
    ({"automationId": "SystemSettings_Notifications_AppNotificationPrioritizationSetting_RadioButton", "nth": 3},
     "priority-normal"),
    ({"automationId": "SystemSettings_Notifications_AppNotificationPrioritizationSetting_DescriptionTextBlock",
      "nth": 1}, "priority-label"),
    ({"automationId": "SystemSettings_Notifications_AppNotificationPrioritizationSetting_DescriptionTextBlock",
      "nth": 2}, "priority-description"),
]
ENVIRONMENT_LISTS = [
    {"automationId": "SystemSettings_AdvancedGraphics_AppList_ListView"},
    {"automationId": "SystemSettings_Audio_OutputDeviceList_ListView"},
    {"automationId": "SystemSettings_Audio_InputDeviceList_ListView"},
    {"automationId": "SystemSettings_Notifications_AppList_ListView"},
    {"automationId": "SystemSettings_Notifications_AppList_SettingsListView"},
    {"automationId": "SystemSettings_Notifications_QuietHoursProfile_AllowedApps_SettingsListView"},
    {"automationId": "SystemSettings_StorageSense_Breakdown_ListView"},
    {"automationId": "SystemSettings_DisksAndVolumes_ListView"},
    {"automationId": "SystemSettings_Storage_Disks_Collection_ListView"},
    # Hardware/environment device selectors whose choices and selected items are machine-specific.
    {"automationId": "SystemSettings_Display_AdvancedDisplaySettingsTargetSelectionAllTargets_ComboBox"},
    {"automationId": "SystemSettings_Display_AdvancedDisplaySettingsTargetSelection_ComboBox"},
    {"automationId": "SystemSettings_Display_ColorProfileSettingsTargetSelection_ComboBox"},
    {"automationId": "SystemSettings_Audio_OutputList_ComboBox"},
    {"automationId": "SystemSettings_Audio_InputList_ComboBox"},
    {"automationIdPrefix": "SystemSettings_StorageSense_SaveLocations_", "controlType": "ComboBox"},
]

# Hardware-independent roles for the selected monitor group and adapter text on Advanced display.
ADV_DISPLAY_MONITOR_SPEC = {
    "controlType": "Group",
    "className": "NamedContainerAutomationPeer",
    "automationId": "",
    "notName": "Display information",
}
ADV_DISPLAY_ADAPTER_SPEC = {
    "controlType": "Text",
    "className": "TextBlock",
    "automationId": "",
    "notName": "Select a display to view or change its settings",
}
ADV_DISPLAY_IDENTITY = list(IDENTITY) + [
    (ADV_DISPLAY_MONITOR_SPEC, "selected-display"),
    (ADV_DISPLAY_ADAPTER_SPEC, "display-adapter"),
]
ADV_DISPLAY_VALUES = list(VALUES) + [ADV_DISPLAY_MONITOR_SPEC, ADV_DISPLAY_ADAPTER_SPEC]
ADV_DISPLAY_LABELS = list(LABELS) + [
    (ADV_DISPLAY_MONITOR_SPEC, "Selected display"),
    (ADV_DISPLAY_ADAPTER_SPEC, "Display adapter"),
]

BACKUP_TITLE_SPEC = {"automationId": "Title", "controlType": "Text"}
BACKUP_VALUES = list(VALUES) + [BACKUP_TITLE_SPEC]
BACKUP_LABELS = list(LABELS) + [(BACKUP_TITLE_SPEC, "Device name")]

_combos = {}
_dlg = {}
_masks = {}


def MASK_BOXES(state, x0, y0):
    """Return relative (x, y, w, h) rectangles to redact the device name in Backup options screenshot."""
    return [(bx - x0, by - y0, bw, bh) for bx, by, bw, bh in _masks.get(state, ())]


def _mask_backup_title(ctx, win, content):
    _masks["system-1-backup"] = sp.find_mask_boxes(ctx, content, specs=[BACKUP_TITLE_SPEC])


def _open_drive_optimization(ctx):
    """Click Drive optimization under Storage > Advanced storage settings to capture Optimize Drives."""
    w, c = sp.open_uri(ctx, "ms-settings:storagesense")
    time.sleep(8)
    sp.scroll_to_end(ctx, c, expand=True)
    _click_card(ctx, sp.content(ctx), "Drive optimization")
    _dlg["win"] = ctx.find_window(className="#32770", name="Optimize Drives", timeout=15)


def _root_drive_optimization(ctx):
    return _dlg["win"]


def _close_drive_optimization(ctx):
    try:
        dlg = _dlg.pop("win", None)
        if dlg is not None:
            sp.dismiss_dialog(ctx, root=dlg)
    finally:
        sp.close(ctx)


DRIVE_OPT_ENV = list(ENVIRONMENT_LISTS) + [
    {"className": "SysListView32"},
]


def _click_card(ctx, win, name):
    """Find a navigation card or button by name inside Settings and click it."""
    el = ctx.find(within=win, name=name, depth=12, timeout=15)
    x, y, w, h = el.bounds
    ctx.click_at(x + w // 2, y + h // 2)
    time.sleep(sp.SETTLE)


def _open_advanced_display(ctx, win, content):
    _click_card(ctx, content, "Advanced display")


def _open_color_profile(ctx, win, content):
    _click_card(ctx, content, "Color profile")


def _open_hdr(ctx, win, content):
    _click_card(ctx, content, "HDR")


def _read_notifications_repeat_style(ctx, win, content):
    """Temporarily enable 'During these times' to read the fixed 'Repeat style' ComboBox options."""
    cb = ctx.find(
        within=content,
        automationId="SystemSettings_QuietMoments_Scheduled_Checkbox_CheckBox",
        depth=12,
        timeout=10,
    )
    x, y, w, h = cb.bounds
    ctx.click_at(x + w // 2, y + h // 2)
    time.sleep(sp.EXPAND_SETTLE)
    try:
        c = sp.content(ctx)
        return sp.read_enabled_combo_choices(ctx, c, skip_subtrees=ENVIRONMENT_LISTS)
    finally:
        ctx.click_at(x + w // 2, y + h // 2)
        time.sleep(sp.EXPAND_SETTLE)


def _open_priority_notifications(ctx, win, content):
    _click_card(ctx, content, "Set priority notifications")


def _open_notification_sender(ctx, win, content):
    """Open the per-app notification settings page for a synthetic Sample Mail sender (notifications:groups)."""
    sp.scroll_to_end(ctx, content, expand=False, return_to_top=False)
    _click_card(ctx, sp.content(ctx), "Sample Mail")


def _open_cleanup(ctx, win, content):
    _click_card(ctx, content, "Cleanup recommendations")


def _open_storage_spaces(ctx, win, content):
    _click_card(ctx, content, "Storage Spaces")


def _open_storage_other_drives(ctx, win, content):
    _click_card(ctx, content, "Storage used on other drives")


OTHER_DRIVES_LIST_SPEC = {"controlType": "List", "className": "ListView", "automationId": ""}
OTHER_DRIVES_ENV = list(ENVIRONMENT_LISTS) + [OTHER_DRIVES_LIST_SPEC]
OTHER_DRIVES_LABELS = list(LABELS) + [(OTHER_DRIVES_LIST_SPEC, "Local storage volumes list")]


def _check_storage_other_drives(ctx, win, content):
    """Verify the destination Local storage group and its volume list are present."""
    group = ctx.find(within=content, name="Local storage", depth=12, timeout=sp.WAIT)
    ctx.find(within=group, controlType="List", className="ListView", depth=6, timeout=sp.WAIT)


SCENES = [
    sp.page_scene("system-1", "Display", "ms-settings:display", marker="Brightness & color", count=True,
                  combos_out=_combos, skip_subtrees=ENVIRONMENT_LISTS),
    sp.page_scene("system-1-night-light", "Night light", "ms-settings:nightlight", marker="Turn on now", count=True,
                  combos_out=_combos, skip_subtrees=ENVIRONMENT_LISTS),
    sp.page_scene("system-1-color-profile", "Color profile", "ms-settings:display", marker="Brightness & color",
                  dest_marker="Add profile", count=True, after_open=_open_color_profile,
                  root_fn=lambda ctx, _s: sp.content(ctx), combos_out=_combos, skip_subtrees=ENVIRONMENT_LISTS),
    sp.page_scene("system-1-hdr", "HDR", "ms-settings:display", marker="Brightness & color",
                  dest_marker="Display capabilities", count=True, after_open=_open_hdr,
                  root_fn=lambda ctx, _s: sp.content(ctx), combos_out=_combos, skip_subtrees=ENVIRONMENT_LISTS),
    sp.page_scene("system-1-display-advanced", "Advanced display", "ms-settings:display", marker="Brightness & color",
                  dest_marker="Display information", count=True, after_open=_open_advanced_display,
                  root_fn=lambda ctx, _s: sp.content(ctx), combos_out=_combos, skip_subtrees=ENVIRONMENT_LISTS,
                  identity=ADV_DISPLAY_IDENTITY, values=ADV_DISPLAY_VALUES, labels=ADV_DISPLAY_LABELS),
    sp.page_scene("system-1-graphics", "Graphics", "ms-settings:display-advancedgraphics", marker="Default settings",
                  count=True, combos_out=_combos, skip_subtrees=ENVIRONMENT_LISTS),
    sp.page_scene("system-1-sound", "Sound", "ms-settings:sound", marker="Output", count=True, combos_out=_combos,
                  skip_subtrees=ENVIRONMENT_LISTS),
    sp.page_scene("system-1-volume-mixer", "Volume mixer", "ms-settings:apps-volume", marker="Volume", count=True,
                  combos_out=_combos, skip_subtrees=ENVIRONMENT_LISTS),
    sp.page_scene("system-1-notifications", "Notifications", "ms-settings:notifications", marker="Notifications",
                  count=True, after_open=_read_notifications_repeat_style, combos_out=_combos,
                  skip_subtrees=ENVIRONMENT_LISTS),
    sp.page_scene("system-1-notifications-senders", "Notifications from apps and other senders",
                  "ms-settings:notifications", marker="Notifications", scroll_pct=100, expand_expanders=False,
                  count=True, combos_out=_combos, skip_subtrees=ENVIRONMENT_LISTS),
    sp.page_scene("system-1-priority-notifications", "Priority notifications", "ms-settings:notifications",
                  marker="Notifications", dest_marker="Calls and reminders", count=True,
                  after_open=_open_priority_notifications, root_fn=lambda ctx, _s: sp.content(ctx),
                  combos_out=_combos, skip_subtrees=ENVIRONMENT_LISTS),
    sp.page_scene("system-1-notifications-app", "Per-app notifications", "ms-settings:notifications",
                  marker="Notifications", dest_marker="Show notification banners", count=True,
                  after_open=_open_notification_sender, root_fn=lambda ctx, _s: sp.content(ctx),
                  combos_out=_combos, skip_subtrees=ENVIRONMENT_LISTS),
    sp.page_scene("system-1-focus", "Focus", "ms-settings:quiethours", marker="Start focus session", count=True,
                  combos_out=_combos, skip_subtrees=ENVIRONMENT_LISTS),
    sp.page_scene("system-1-power", "Power & battery", "ms-settings:powersleep", count=True, combos_out=_combos,
                  skip_subtrees=ENVIRONMENT_LISTS),
    sp.page_scene("system-1-storage", "Storage", "ms-settings:storagesense", settle_extra=8, count=True,
                  combos_out=_combos, skip_subtrees=ENVIRONMENT_LISTS),
    sp.page_scene("system-1-storage-sense", "Storage Sense", "ms-settings:storagepolicies", count=True,
                  combos_out=_combos, skip_subtrees=ENVIRONMENT_LISTS),
    sp.page_scene("system-1-cleanup", "Cleanup recommendations", "ms-settings:storagesense", settle_extra=8,
                  dest_marker="Temporary files", count=True, after_open=_open_cleanup,
                  root_fn=lambda ctx, _s: sp.content(ctx), combos_out=_combos, skip_subtrees=ENVIRONMENT_LISTS),
    sp.page_scene("system-1-disks-volumes", "Disks & volumes", "ms-settings:disksandvolumes", settle_extra=4,
                  count=True, combos_out=_combos, skip_subtrees=ENVIRONMENT_LISTS),
    sp.page_scene("system-1-storage-spaces", "Storage Spaces", "ms-settings:storagesense", settle_extra=8,
                  dest_marker="Add a new Storage Pool", count=True, after_open=_open_storage_spaces,
                  root_fn=lambda ctx, _s: sp.content(ctx), combos_out=_combos, skip_subtrees=ENVIRONMENT_LISTS),
    sp.page_scene("system-1-storage-other-drives", "Storage used on other drives", "ms-settings:storagesense",
                  settle_extra=8, dest_marker="Local storage", dest_check=_check_storage_other_drives,
                  after_open=_open_storage_other_drives, root_fn=lambda ctx, _s: sp.content(ctx),
                  count=True, combos_out=_combos, skip_subtrees=OTHER_DRIVES_ENV,
                  environment_lists=OTHER_DRIVES_ENV, labels=OTHER_DRIVES_LABELS),
    sp.page_scene("system-1-save-locations", "Where new content is saved", "ms-settings:savelocations",
                  count=True, combos_out=_combos, skip_subtrees=ENVIRONMENT_LISTS),
    sp.page_scene("system-1-backup", "Backup options", "ms-settings:backup", count=True,
                  after_open=_mask_backup_title, combos_out=_combos, skip_subtrees=ENVIRONMENT_LISTS,
                  values=BACKUP_VALUES, labels=BACKUP_LABELS),
    dict(slug="system-1-drive-optimization", label="Optimize Drives", kind="dialog", count=True,
         open=_open_drive_optimization, root=_root_drive_optimization, close=_close_drive_optimization,
         expand=False, environment_lists=DRIVE_OPT_ENV),
    sp.page_scene("system-1-nearby-sharing", "Nearby sharing", "ms-settings:crossdevice", marker="Nearby sharing",
                  count=True, combos_out=_combos, skip_subtrees=ENVIRONMENT_LISTS),
    sp.page_scene("system-1-multitasking", "Multitasking", "ms-settings:multitasking", marker="Snap windows",
                  count=True, combos_out=_combos, skip_subtrees=ENVIRONMENT_LISTS),
]


def METRICS(records):
    """Attach captured fixed-choice ComboBox options as menuItem children of their ComboBox records."""
    return sp.combo_choice_records(records, _combos)
