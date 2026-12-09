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
OMIT = list(sp.OMIT)
KINDS = list(sp.KINDS)
LABELS = list(sp.LABELS) + [
    ({"controlType": "List", "className": "ListView", "automationId": "", "name": ""}, "Other system tray icons list"),
    ({"controlType": "Text", "nameSuffix": " fonts found"}, "Available fonts count"),
]
VALUES = list(sp.VALUES) + [
    {"controlType": "Text", "nameSuffix": " fonts found"},
]
IDENTITY = list(sp.IDENTITY) + [
    ({"automationIdPrefix": "SystemSettings_DesktopTaskbar_SystemTrayAppListItem"}, "tray-app"),
    ({"automationIdPrefix": "SystemSettings_Notifications_SystemIconList_TouchKeyboard_En"}, "touch-kb-item"),
    ({"automationIdPrefix": "SystemSettings_Notifications_SystemIconList_TouchKeyboard_Co"}, "touch-kb-combo"),
    ({"controlType": "Text", "nameSuffix": " fonts found"}, "available-fonts-count"),
]
FONTS_PAGE_OMIT = [
    {"controlType": "Button", "className": "Button", "automationId": "", "nameSuffix": " font faces"},
    {"controlType": "Button", "className": "Button", "automationId": "", "nameSuffix": " font face"},
]
ENVIRONMENT_LISTS = [
    {"automationId": "SystemSettings_Fonts_ListView"},
    {"automationId": "SystemSettings_Personalize_RecentImages_ListView"},
    {"automationId": "SystemSettings_DesktopTaskbar_SystemTrayAppList_ListView"},
    # Live Other system tray icons ListView has no automationId on build 26300.9974.
    {"controlType": "List", "className": "ListView", "automationId": "", "name": ""},
]

DESKTOP_ICON_USER_SPEC = {
    "controlType": "ListItem",
    "parentClassName": "SysListView32",
    "notNames": ("This PC", "Network", "Recycle Bin (full)", "Recycle Bin (empty)"),
}
DESKTOP_ICONS_IDENTITY = list(IDENTITY) + [(DESKTOP_ICON_USER_SPEC, "user-files-icon")]
DESKTOP_ICONS_VALUES = list(VALUES) + [DESKTOP_ICON_USER_SPEC]
DESKTOP_ICONS_LABELS = list(LABELS) + [(DESKTOP_ICON_USER_SPEC, "User's Files")]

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


def _open_classic_dialog(ctx, cpl_arg, dialog_title):
    """Open the classic Control Panel dialog linked from Themes/Lock screen via rundll32."""
    ctx.powershell(f"Start-Process rundll32.exe -ArgumentList 'shell32.dll,Control_RunDLL {cpl_arg}'")
    time.sleep(sp.SETTLE)
    _m["classic_dlg"] = ctx.find_window(timeout=15, foreground=False, name=dialog_title)


def _root_classic_dialog(ctx):
    return _m["classic_dlg"]


def _close_classic_dialog(ctx):
    try:
        dlg = _m.pop("classic_dlg", None)
        if dlg is not None:
            sp.dismiss_dialog(ctx, root=dlg)
    finally:
        sp.close(ctx)


SCENES = [
    sp.page_scene("personalization", "Personalization", "ms-settings:personalization", root_id=None,
                  marker="Background"),
    sp.page_scene("personalization-background", "Background", "ms-settings:personalization-background",
                  marker="Personalize your background", combos_out=_combos, skip_subtrees=ENVIRONMENT_LISTS),
    sp.page_scene("personalization-colors", "Colors", "ms-settings:colors", marker="Choose your mode",
                  after_open=_measure_accent_grid, combos_out=_combos, skip_subtrees=ENVIRONMENT_LISTS),
    sp.page_scene("personalization-themes", "Themes", "ms-settings:themes", root_id=None, marker="Current theme"),
    dict(slug="personalization-desktop-icons-dialog", label="Desktop Icon Settings", kind="dialog",
         open=lambda ctx: _open_classic_dialog(ctx, "desk.cpl,,0", "Desktop Icon Settings"),
         root=_root_classic_dialog, close=_close_classic_dialog, expand=False,
         identity=DESKTOP_ICONS_IDENTITY, values=DESKTOP_ICONS_VALUES, labels=DESKTOP_ICONS_LABELS),
    sp.page_scene("personalization-lockscreen", "Lock screen", "ms-settings:lockscreen",
                  marker="Personalize your lock screen", combos_out=_combos, skip_subtrees=ENVIRONMENT_LISTS),
    dict(slug="personalization-screen-saver-dialog", label="Screen Saver Settings", kind="dialog",
         open=lambda ctx: _open_classic_dialog(ctx, "desk.cpl,,1", "Screen Saver Settings"),
         root=_root_classic_dialog, close=_close_classic_dialog, expand=False),
    sp.page_scene("personalization-text-input", "Text input", "ms-settings:personalization", root_id=None,
                  marker="Text input", dest_marker="Text input theme preview", after_open=_open_text_input,
                  root_fn=lambda ctx, _s: sp.content(ctx), combos_out=_combos, skip_subtrees=ENVIRONMENT_LISTS),
    sp.page_scene("personalization-start", "Start", "ms-settings:personalization-start", combos_out=_combos,
                  skip_subtrees=ENVIRONMENT_LISTS),
    sp.page_scene("personalization-start-folders", "Start folders", "ms-settings:personalization-start-places"),
    sp.page_scene("personalization-taskbar", "Taskbar", "ms-settings:taskbar", marker="Taskbar items",
                  combos_out=_combos, skip_subtrees=ENVIRONMENT_LISTS),
    sp.page_scene("personalization-taskbar-behaviors", "Taskbar behaviors", "ms-settings:taskbar",
                  marker="Taskbar behaviors", scroll_pct=100, combos_out=_combos, skip_subtrees=ENVIRONMENT_LISTS),
    sp.page_scene("personalization-fonts", "Fonts", "ms-settings:fonts", root_id=None, omit=FONTS_PAGE_OMIT),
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
