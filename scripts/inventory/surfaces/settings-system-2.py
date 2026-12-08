"""Surface module: Settings > System, Part 2 (Activation, Troubleshoot, Recovery
with Reset this PC wizard pages, Projecting to this PC, Remote Desktop,
Clipboard, Optional features + history, About with redacted machine IDs, For
developers / Advanced with fixed-choice ComboBox options).

Owner: todo/08-graphics-ui/TODO-17-win11-parity-inventory.md section 10.
Writes docs/design/inventory/settings/system-2.json:

    python3 scripts/inventory/capture.py --surface settings --file system-2 --module settings-system-2
"""
import time

import capture_core as core
import settings_page as sp

SURFACE = "settings"
HOSTS = sp.HOSTS
LABELS = list(sp.LABELS)
VALUES = list(sp.VALUES) + [
    {"automationIdPrefix": "SystemSettings_Activation_"},
]
IDENTITY = list(sp.IDENTITY)
ENVIRONMENT_LISTS = [
    {"automationId": "SystemSettings_OptionalFeatures_Installed_ListView"},
    {"automationId": "SystemSettings_Troubleshoot_Other_ListView"},
    {"automationIdPrefix": "SystemSettings_Troubleshoot_TroubleshooterCollection"},
]

ABOUT_CARD_SPECS = [
    ({"controlType": "ListItem", "className": "GridViewItem", "namePrefix": "Storage "},
     "about-storage-card", "Storage summary"),
    ({"controlType": "ListItem", "className": "GridViewItem", "namePrefix": "Graphics Card "},
     "about-graphics-card", "Graphics card summary"),
    ({"controlType": "ListItem", "className": "GridViewItem", "namePrefix": "Installed RAM "},
     "about-ram-card", "Installed RAM summary"),
    ({"controlType": "ListItem", "className": "GridViewItem", "namePrefix": "Processor "},
     "about-processor-card", "Processor summary"),
]
ABOUT_CARD_VALUE_SPEC = {
    "controlType": "Text",
    "className": "TextBlock",
    "automationId": "",
    "parentClassName": "GridViewItem",
}
ABOUT_MODEL_SPEC = {
    "controlType": "Text",
    "className": "TextBlock",
    "automationId": "",
    "parentAutomationId": "SystemSettings_PCSystem_RenamePC_EntityItem",
}
ABOUT_IDENTITY = list(IDENTITY) + [
    (spec, seg) for spec, seg, _ in ABOUT_CARD_SPECS
] + [
    (ABOUT_MODEL_SPEC, "device-model"),
    ({**ABOUT_CARD_VALUE_SPEC, "nth": 1}, "card-primary-value"),
    ({**ABOUT_CARD_VALUE_SPEC, "nth": 2}, "card-secondary-value"),
]
ABOUT_VALUES = list(VALUES) + [spec for spec, _, _ in ABOUT_CARD_SPECS] + [
    ABOUT_CARD_VALUE_SPEC,
    ABOUT_MODEL_SPEC,
]
ABOUT_LABELS = list(LABELS) + [(spec, lab) for spec, _, lab in ABOUT_CARD_SPECS] + [
    (ABOUT_CARD_VALUE_SPEC, "Summary value"),
    (ABOUT_MODEL_SPEC, "Device model"),
]

_combos = {}
_masks = {}
_dlg = {}


DIALOG_CLASSES = ("ContentDialog", "Popup", "Dialog", "PopupRoot", "FlyoutPresenter", "MessageDialog",
                  "Xaml_WindowedPopupClass")


def _find_dialog_container(ctx, win, marker_name):
    """Find the innermost modal dialog/popup container holding marker_name."""
    ctx.find(within=win, name=marker_name, depth=14, timeout=15)
    com_err = getattr(getattr(ctx, "live", None), "COMError", None)
    found = None
    for el in sp._walk_descendants(win, com_error=com_err, max_depth=10):
        if el.offscreen:
            continue
        if el.control_type == "Window" or el.class_name in DIALOG_CLASSES:
            for sub in sp._walk_descendants(el, com_error=com_err, max_depth=10):
                if sub.name == marker_name:
                    found = el
                    break
    if found is not None:
        return found
    raise core.Incomplete(f"modal dialog container holding {marker_name!r} not found")


def _open_rdp_confirm_dialog(ctx):
    """Toggle Remote Desktop to open its confirmation dialog without confirming."""
    w, c = sp.open_uri(ctx, "ms-settings:remotedesktop", marker="Remote Desktop")
    toggle = ctx.find(
        within=c,
        automationId="SystemSettings_RemoteDesktop_ToggleRemoteDesktop_ToggleSwitch",
        depth=12,
        timeout=15,
    )
    x, y, bw, bh = toggle.bounds
    ctx.click_at(x + bw // 2, y + bh // 2)
    time.sleep(sp.SETTLE)
    _dlg["root"] = _find_dialog_container(ctx, sp.window(ctx), "Confirm")


def _root_rdp_dialog(ctx):
    return _dlg["root"]


def _open_other_troubleshooters(ctx, win, content):
    el = ctx.find(within=content, controlType="Button", name="Other troubleshooters", depth=12, timeout=15)
    x, y, w, h = el.bounds
    ctx.click_at(x + w // 2, y + h // 2)
    time.sleep(sp.SETTLE)


def _close_rdp_dialog(ctx):
    try:
        dlg = _dlg.pop("root", None)
        if dlg is not None:
            sp.dismiss_dialog(ctx, root=dlg)
    finally:
        sp.close(ctx)


def MASK_BOXES(state, x0, y0):
    """Return relative (x, y, w, h) rectangles to redact machine identifiers in About/Projecting shots."""
    return [(bx - x0, by - y0, bw, bh) for bx, by, bw, bh in _masks.get(state, ())]


SCENES = [
    sp.page_scene("system-2", "Activation", "ms-settings:activation", marker="Activation state", combos_out=_combos,
                  skip_subtrees=ENVIRONMENT_LISTS),
    sp.page_scene("system-2-troubleshoot", "Troubleshoot", "ms-settings:troubleshoot", combos_out=_combos,
                  skip_subtrees=ENVIRONMENT_LISTS),
    sp.page_scene("system-2-troubleshoot-other", "Other troubleshooters", "ms-settings:troubleshoot",
                  marker="Other troubleshooters", dest_marker="Most frequent",
                  after_open=_open_other_troubleshooters, root_fn=lambda ctx, _s: sp.content(ctx),
                  combos_out=_combos, skip_subtrees=ENVIRONMENT_LISTS),
    sp.page_scene("system-2-recovery", "Recovery", "ms-settings:recovery", marker="Reset PC", combos_out=_combos,
                  skip_subtrees=ENVIRONMENT_LISTS),
    sp.page_scene("system-2-projecting", "Projecting to this PC", "ms-settings:project", combos_out=_combos,
                  skip_subtrees=ENVIRONMENT_LISTS, mask_out=_masks),
    sp.page_scene("system-2-remote-desktop", "Remote Desktop", "ms-settings:remotedesktop", marker="Remote Desktop",
                  combos_out=_combos, skip_subtrees=ENVIRONMENT_LISTS),
    dict(slug="system-2-remote-desktop-confirm-dialog", label="Enable Remote Desktop confirmation", kind="dialog",
         open=_open_rdp_confirm_dialog, root=_root_rdp_dialog, close=_close_rdp_dialog, expand=False),
    sp.page_scene("system-2-clipboard", "Clipboard", "ms-settings:clipboard", marker="Clipboard history",
                  combos_out=_combos, skip_subtrees=ENVIRONMENT_LISTS),
    sp.page_scene("system-2-optional-features", "Optional features", "ms-settings:optionalfeatures",
                  combos_out=_combos, skip_subtrees=ENVIRONMENT_LISTS),
    sp.page_scene("system-2-about", "About", "ms-settings:about", marker="Device specifications", combos_out=_combos,
                  skip_subtrees=ENVIRONMENT_LISTS, mask_out=_masks,
                  identity=ABOUT_IDENTITY, values=ABOUT_VALUES, labels=ABOUT_LABELS),
    sp.page_scene("system-2-developers", "For developers", "ms-settings:developers", combos_out=_combos,
                  skip_subtrees=ENVIRONMENT_LISTS),
]


def METRICS(records):
    return sp.combo_choice_records(records, _combos)


# Reset this PC launches systemreset.exe behind UAC elevation (secure desktop,
# unreachable by UI Automation; recovery-side first page is captured in
# session/boot.json and its branches are owned by the Recovery Branches section).
HAND = [
    {
        "id": "system-2-optional-features.add-feature",
        "parent": "system-2-optional-features",
        "kind": "dialog",
        "label": "Add an optional feature",
        "order": 900,
        "behaviour": "Opening View features triggers UAC elevation on the clean reference VM (build 26300.9974), matching the elevation gate observed on See history; documented as an explicit elevation-gated dialog.",
    },
    {
        "id": "system-2-recovery.reset-wizard",
        "parent": "system-2-recovery",
        "kind": "dialog",
        "label": "Reset this PC",
        "order": 900,
        "behaviour": "Elevated wizard launched by Reset PC (systemreset.exe); walks through Choose an option, How would you like to reinstall Windows, Additional settings, and Ready to reset this PC.",
    },
    {
        "id": "system-2-recovery.reset-wizard.choose-an-option",
        "parent": "system-2-recovery.reset-wizard",
        "kind": "page",
        "label": "Choose an option",
        "order": 0,
        "behaviour": "First wizard step offering Keep my files or Remove everything.",
    },
    {
        "id": "system-2-recovery.reset-wizard.reinstall-method",
        "parent": "system-2-recovery.reset-wizard",
        "kind": "page",
        "label": "How would you like to reinstall Windows?",
        "order": 1,
        "behaviour": "Second wizard step offering Cloud download or Local reinstall.",
    },
    {
        "id": "system-2-recovery.reset-wizard.additional-settings",
        "parent": "system-2-recovery.reset-wizard",
        "kind": "page",
        "label": "Additional settings",
        "order": 2,
        "behaviour": "Third wizard step summarizing current reset options with Change settings link to toggle data erasure and preinstalled apps.",
    },
    {
        "id": "system-2-recovery.reset-wizard.ready-to-reset",
        "parent": "system-2-recovery.reset-wizard",
        "kind": "page",
        "label": "Ready to reset this PC",
        "order": 3,
        "behaviour": "Final confirmation step listing actions taken and offering Reset and Cancel buttons.",
    },
]
