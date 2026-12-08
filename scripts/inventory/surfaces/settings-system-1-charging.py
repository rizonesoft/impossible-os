"""Surface module: Settings > System stand-in states (charging: brightness,
battery-charging, lid-and-power-buttons).

Owner: todo/08-graphics-ui/TODO-17-win11-parity-inventory.md section 10.
Writes docs/design/inventory/settings/system-1-charging.json:

    python3 scripts/inventory/capture.py --surface settings --file system-1-charging \
        --module settings-system-1-charging --standin charging
"""
import settings_page as sp

SURFACE = "settings"
HOSTS = sp.HOSTS
LABELS = list(sp.LABELS)
VALUES = list(sp.VALUES)
IDENTITY = list(sp.IDENTITY)
ENVIRONMENT_LISTS = [
    {"automationId": "SystemSettings_Display_AdvancedDisplaySettingsTargetSelectionAllTargets_ComboBox"},
]

_combos = {}

SCENES = [
    sp.page_scene("brightness", "Display brightness (stand-in)", "ms-settings:display",
                  count=True, combos_out=_combos, skip_subtrees=ENVIRONMENT_LISTS),
    sp.page_scene("battery-charging", "Power & battery charging (stand-in)", "ms-settings:batterysaver",
                  count=True, combos_out=_combos, skip_subtrees=ENVIRONMENT_LISTS),
    sp.page_scene("lid-and-power-buttons", "Lid & power button controls (stand-in)", "ms-settings:powersleep",
                  count=True, combos_out=_combos, skip_subtrees=ENVIRONMENT_LISTS),
]


def METRICS(records):
    """Attach captured fixed-choice power/lid/timeout ComboBox options as menuItem children."""
    return sp.combo_choice_records(records, _combos)
