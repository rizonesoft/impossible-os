"""Surface module: Settings > Personalization (category page, Background,
Colors with exact suggested-colors grid dimensions, Themes, Lock screen,
Personalization > Text input, Start + Folders, Taskbar top + scrolled Taskbar
behaviors with fixed ComboBox choices, and Fonts).

Device usage redirects to Settings Home on the offline clean VM, and Custom
colour mode is disabled on an unactivated VM; both gates are documented rather
than publishing fallback or Light-mode trees under those names.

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
]
ENVIRONMENT_LISTS = [
    {"automationId": "SystemSettings_Fonts_ListView"},
    {"automationId": "SystemSettings_Personalize_RecentImages_ListView"},
    {"automationId": "SystemSettings_DesktopTaskbar_SystemTrayAppList_ListView"},
]

SUGGESTED_GRID_ID = "SystemSettings_Personalize_Color_SuggestedColors_EntityItemColorGrid"
_m = {}
_combos = {}


def _measure_accent_grid(ctx, win, content):
    """Measure rows and columns strictly from children of the Windows colors swatch grid."""
    com_err = getattr(getattr(ctx, "live", None), "COMError", None)
    grid = ctx.find(within=content, automationId=SUGGESTED_GRID_ID, depth=12, timeout=15)
    swatches = [el for el in grid.children() if el.bounds[2] > 0 and el.bounds[3] > 0]
    if not swatches:
        raise core.Incomplete(f"{SUGGESTED_GRID_ID} exposed no swatch children")
    xs = sorted({el.bounds[0] for el in swatches})
    ys = sorted({el.bounds[1] for el in swatches})
    _m["accent_cols"] = len(xs)
    _m["accent_rows"] = len(ys)


def _open_text_input(ctx, win, content):
    """Navigate from Personalization to Personalization > Text input (not Time & language > Typing)."""
    el = ctx.find(within=win, name="Text input", depth=12, timeout=15)
    x, y, w, h = el.bounds
    ctx.click_at(x + w // 2, y + h // 2)
    time.sleep(sp.SETTLE)
    sp.scroll_to_end(ctx, sp.content(ctx, win=sp.window(ctx)), expand=True)


def _record_taskbar_behaviors_combos(ctx, win, content):
    _combos["personalization-taskbar-behaviors"] = sp.read_enabled_combo_choices(ctx, content)


SCENES = [
    sp.page_scene("personalization", "Personalization", "ms-settings:personalization", root_id=None,
                  marker="Background"),
    sp.page_scene("personalization-background", "Background", "ms-settings:personalization-background",
                  marker="Personalize your background"),
    sp.page_scene("personalization-colors", "Colors", "ms-settings:colors", marker="Choose your mode",
                  after_open=_measure_accent_grid),
    sp.page_scene("personalization-themes", "Themes", "ms-settings:themes", root_id=None, marker="Current theme"),
    sp.page_scene("personalization-lockscreen", "Lock screen", "ms-settings:lockscreen",
                  marker="Personalize your lock screen"),
    sp.page_scene("personalization-text-input", "Text input", "ms-settings:personalization", root_id=None,
                  marker="Text input", after_open=_open_text_input, root_fn=lambda ctx, _s: sp.content(ctx)),
    sp.page_scene("personalization-start", "Start", "ms-settings:personalization-start"),
    sp.page_scene("personalization-start-folders", "Start folders", "ms-settings:personalization-start-places"),
    sp.page_scene("personalization-taskbar", "Taskbar", "ms-settings:taskbar", marker="Taskbar items"),
    sp.page_scene("personalization-taskbar-behaviors", "Taskbar behaviors", "ms-settings:taskbar",
                  marker="Taskbar behaviors", scroll_pct=100, after_open=_record_taskbar_behaviors_combos),
    sp.page_scene("personalization-fonts", "Fonts", "ms-settings:fonts", root_id=None),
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
            "behaviour": "Number of rows in SystemSettings_Personalize_Color_SuggestedColors_EntityItemColorGrid on Personalization > Colors.",
        })
    if "accent_cols" in _m:
        out.append({
            "id": "personalization-colors.accent-grid-columns",
            "parent": "personalization-colors",
            "kind": "metric",
            "label": "Accent colour grid columns",
            "order": 901,
            "measure": {"value": int(_m["accent_cols"]), "unit": "count", "scaling": "fixed"},
            "behaviour": "Number of columns in SystemSettings_Personalize_Color_SuggestedColors_EntityItemColorGrid on Personalization > Colors.",
        })
    out.extend(sp.combo_choice_records(records, _combos))
    return out
