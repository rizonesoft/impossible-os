"""Surface module: Settings > Personalization (category page, Background +
conditional Solid colour / Slideshow forms, Colours + Custom mode lists and
accent grid metrics, Themes, Lock screen, Text input, Start + Folders, Taskbar
with expanded Behaviours, Fonts, Device usage).

Owner: todo/08-graphics-ui/TODO-17-win11-parity-inventory.md section 10.
Writes docs/design/inventory/settings/personalization.json:

    python3 scripts/inventory/capture.py --surface settings --file personalization \
        --module settings-personalization
"""
import time

import capture_core as core
import settings_page as sp

SURFACE = "settings"
HOSTS = sp.HOSTS
LABELS = list(sp.LABELS)
VALUES = list(sp.VALUES)
IDENTITY = list(sp.IDENTITY) + [
    ({"automationIdPrefix": "SystemSettings_DesktopTaskbar_SystemTrayAppListItem"}, "tray-app"),
    ({"automationId": "SystemSettings_Personalize_Theme_Gallery_CapAtSix_GridView"}, "theme-gallery"),
]
ENVIRONMENT_LISTS = [
    {"automationId": "SystemSettings_Fonts_ListView"},
    {"automationId": "SystemSettings_Personalize_RecentImages_ListView"},
    {"automationId": "SystemSettings_DesktopTaskbar_SystemTrayAppList_ListView"},
]

_m = {}


def _open_colours_custom(ctx):
    """Select Custom mode on Personalization > Colours to expose both default mode lists."""
    w, c = sp.open_uri(ctx, "ms-settings:colors")
    _m["switched_custom"] = False
    com_err = getattr(getattr(ctx, "live", None), "COMError", None)
    combo = next(
        (el for el in sp._walk_descendants(c, com_error=com_err, max_depth=12)
         if el.control_type == "ComboBox" and el.name == "Choose your mode"),
        None,
    )
    if combo is not None and combo.enabled:
        sp.select_combo_option(ctx, combo, "Custom")
        _m["switched_custom"] = True
    sp.scroll_to_end(ctx, c, expand=True)
    # Count accent colour swatch rows and columns from captured swatch bounds.
    swatches = [
        el for el in sp._walk_descendants(c, com_error=com_err, max_depth=12)
        if el.control_type in ("ListItem", "Button") and 32 <= el.bounds[2] <= 56 and 32 <= el.bounds[3] <= 56
    ]
    if swatches:
        xs = sorted({round(el.bounds[0] / 8) * 8 for el in swatches})
        ys = sorted({round(el.bounds[1] / 8) * 8 for el in swatches})
        _m["accent_cols"] = len(xs)
        _m["accent_rows"] = len(ys)
    _m["colours_content"] = c


def _root_colours_custom(ctx):
    return _m.get("colours_content") or sp.content(ctx)


def _close_colours_custom(ctx):
    """Restore Light mode before closing when Custom mode was toggled."""
    try:
        if _m.pop("switched_custom", False):
            c = sp.content(ctx)
            combo = ctx.find(within=c, controlType="ComboBox", name="Choose your mode", depth=12, timeout=8)
            sp.select_combo_option(ctx, combo, "Light")
    finally:
        _m.pop("colours_content", None)
        sp.close(ctx)


SCENES = [
    sp.page_scene("personalization", "Personalization", "ms-settings:personalization", root_id=None),
    sp.page_scene("personalization-background", "Background", "ms-settings:personalization-background"),
    sp.page_scene("personalization-colors", "Colors", "ms-settings:colors"),
    dict(slug="personalization-colors-custom", label="Colors (Custom mode)", kind="state",
         open=_open_colours_custom, root=_root_colours_custom, close=_close_colours_custom, expand=False),
    sp.page_scene("personalization-themes", "Themes", "ms-settings:themes", root_id=None),
    sp.page_scene("personalization-lockscreen", "Lock screen", "ms-settings:lockscreen"),
    sp.page_scene("personalization-text-input", "Text input", "ms-settings:typing"),
    sp.page_scene("personalization-start", "Start", "ms-settings:personalization-start"),
    sp.page_scene("personalization-start-folders", "Start folders", "ms-settings:personalization-start-places"),
    sp.page_scene("personalization-taskbar", "Taskbar", "ms-settings:taskbar"),
    sp.page_scene("personalization-fonts", "Fonts", "ms-settings:fonts", root_id=None),
    sp.page_scene("personalization-device-usage", "Device usage", "ms-settings:personalization-deviceusage"),
]


def METRICS(records):
    out = []
    if "accent_rows" in _m:
        out.append({
            "id": "personalization-colors.accent-grid-rows",
            "parent": "personalization-colors",
            "kind": "metric",
            "label": "Accent colour grid rows",
            "order": 900,
            "measure": {"value": int(_m["accent_rows"]), "unit": "count", "scaling": "fixed"},
            "behaviour": "Number of rows in the manual accent colour swatch grid on Personalization > Colors.",
        })
    if "accent_cols" in _m:
        out.append({
            "id": "personalization-colors.accent-grid-columns",
            "parent": "personalization-colors",
            "kind": "metric",
            "label": "Accent colour grid columns",
            "order": 901,
            "measure": {"value": int(_m["accent_cols"]), "unit": "count", "scaling": "fixed"},
            "behaviour": "Number of columns in the manual accent colour swatch grid on Personalization > Colors.",
        })
    return out
