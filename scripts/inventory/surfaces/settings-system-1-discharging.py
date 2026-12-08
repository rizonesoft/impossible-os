"""Surface module: Settings > System stand-in states (discharging: battery-discharging
and HD Audio sound output).

Owner: todo/08-graphics-ui/TODO-17-win11-parity-inventory.md section 10.
Writes docs/design/inventory/settings/system-1-discharging.json:

    python3 scripts/inventory/capture.py --surface settings --file system-1-discharging \
        --module settings-system-1-discharging --standin discharging
"""
import settings_page as sp

SURFACE = "settings"
HOSTS = sp.HOSTS
LABELS = list(sp.LABELS)
VALUES = list(sp.VALUES)
IDENTITY = list(sp.IDENTITY)
ENVIRONMENT_LISTS = [
    {"automationId": "SystemSettings_Audio_OutputDeviceList_ListView"},
    {"automationId": "SystemSettings_Audio_InputDeviceList_ListView"},
]

SCENES = [
    sp.page_scene("battery-discharging", "Power & battery discharging (stand-in)", "ms-settings:batterysaver"),
    sp.page_scene("sound-output", "Sound output (stand-in)", "ms-settings:sound"),
]
