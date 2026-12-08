"""Surface module: Settings > System > Display with two displays (arrangement
canvas, Identify, Detect, display mode list) on the dual-display stand-in.

Owner: todo/08-graphics-ui/TODO-17-win11-parity-inventory.md section 10.
Writes docs/design/inventory/settings/system-1-dual.json:

    python3 scripts/inventory/capture.py --surface settings --file system-1-dual \
        --module settings-system-1-dual --profile dual-100-150
"""
import settings_page as sp

SURFACE = "settings"
HOSTS = sp.HOSTS
LABELS = list(sp.LABELS) + [
    ({"controlType": "List", "className": "ListView", "automationId": "", "name": ""}, "Other system tray icons list"),
]
VALUES = list(sp.VALUES)
IDENTITY = list(sp.IDENTITY)
ENVIRONMENT_LISTS = [
    # Physical monitor selector whose items vary by connected hardware.
    {"automationId": "SystemSettings_Display_AdvancedDisplaySettingsTargetSelectionAllTargets_ComboBox"},
    # Installed tray-app list on Taskbar behaviors (shared with settings-personalization.py).
    {"automationId": "SystemSettings_DesktopTaskbar_SystemTrayAppList_ListView"},
    {"controlType": "List", "className": "ListView", "automationId": "", "name": ""},
]

_combos = {}

SCENES = [
    sp.page_scene("display-dual", "Display arrangement with two displays", "ms-settings:display",
                  marker="Brightness & color", count=True, combos_out=_combos, skip_subtrees=ENVIRONMENT_LISTS),
    sp.page_scene("taskbar-behaviors-dual", "Taskbar behaviors with multiple displays", "ms-settings:taskbar",
                  marker="Taskbar behaviors", scroll_pct=100, count=True, combos_out=_combos,
                  skip_subtrees=ENVIRONMENT_LISTS),
]


def METRICS(records):
    """Attach fixed display-mode and multi-display taskbar ComboBox choices as menuItem children."""
    return sp.combo_choice_records(records, _combos)
