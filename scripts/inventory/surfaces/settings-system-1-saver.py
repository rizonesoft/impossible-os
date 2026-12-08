"""Surface module: Settings > System stand-in state (saver: battery-saver).

Owner: todo/08-graphics-ui/TODO-17-win11-parity-inventory.md section 10.
Writes docs/design/inventory/settings/system-1-saver.json:

    python3 scripts/inventory/capture.py --surface settings --file system-1-saver \
        --module settings-system-1-saver --standin saver
"""
import settings_page as sp

SURFACE = "settings"
HOSTS = sp.HOSTS
LABELS = list(sp.LABELS)
VALUES = list(sp.VALUES)
IDENTITY = list(sp.IDENTITY)
ENVIRONMENT_LISTS = []

_combos = {}

SCENES = [
    sp.page_scene("battery-saver", "Power & battery energy saver (stand-in)", "ms-settings:batterysaver",
                  count=True, combos_out=_combos, skip_subtrees=ENVIRONMENT_LISTS),
]


def METRICS(records):
    """Attach captured fixed-choice energy-saver threshold ComboBox options as menuItem children."""
    return sp.combo_choice_records(records, _combos)
