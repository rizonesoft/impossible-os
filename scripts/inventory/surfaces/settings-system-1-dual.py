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
LABELS = list(sp.LABELS)
VALUES = list(sp.VALUES)
IDENTITY = list(sp.IDENTITY)
ENVIRONMENT_LISTS = [
    # Physical monitor selector whose items vary by connected hardware.
    {"automationId": "SystemSettings_Display_AdvancedDisplaySettingsTargetSelectionAllTargets_ComboBox"},
]

_combos = {}

SCENES = [
    sp.page_scene("display-dual", "Display arrangement with two displays", "ms-settings:display",
                  marker="Brightness & color", count=True, combos_out=_combos, skip_subtrees=ENVIRONMENT_LISTS),
]


def METRICS(records):
    """Attach fixed display-mode ComboBox choices (Duplicate/Extend/Second screen only) as menuItem children."""
    return sp.combo_choice_records(records, _combos)
