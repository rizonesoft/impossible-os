"""Shared per-page capture helper for Windows 11 Settings surface modules.

Owner: todo/08-graphics-ui/TODO-17-win11-parity-inventory.md section 10.
Staged automatically into the guest alongside every surface module by
capture.py (surfaces/shared/) and added to sys.path by capture-ui.py.

Opens a Settings page by its ms-settings: deep-link URI, places the window
deterministically and reacquires the live window so bounds are never stale,
verifies destination identity (rejecting silent redirects to Home), scrolls
ItemsControlScrollViewer to realize virtualized cards (failing on COM errors
rather than treating failed reads as empty subtrees), expands collapsible
settings expanders, optionally collects enabled fixed-choice ComboBox options
as menuItem records, and closes Settings cleanly between scenes.
"""
import ctypes
import re
import time

import capture_core as core

SURFACE = "settings"
SPEC = {"className": "ApplicationFrameWindow", "name": "Settings"}
CONTENT_ID = "ItemsControlScrollViewer"
BREADCRUMB_ID = "PermanentNavigationViewBreadcrumbBar"
ACCOUNT_ID = "UserProfileControlButton"
NAV_BACK_ID = "NavigationViewBackButton"
NAV_TOGGLE_ID = "TogglePaneButton"
SEARCH_BOX_ID = "CommandSearchTextBox"
SW_MAXIMIZE = 3
SW_RESTORE = 9
WM_CLOSE = 0x0010
SWP_NOZORDER = 0x0004
SETTLE = 1.5
SCROLL_SETTLE = 0.4
EXPAND_SETTLE = 0.5
WAIT = 25
LAUNCH_WAIT = 35
MAX_SCROLL_STEPS = 24
MAX_EXPAND_PASSES = 4
MAX_EXPANDERS = 64
SCROLL_PATTERN = 10004
SELECTION_ITEM_PATTERN = 10010
INVOKE_PATTERN = 10000
EXPAND_COLLAPSE_PATTERN = 10005
EXPANDED = 1
COLLAPSED = 0
TITLE_CLICK_OFFSET = (220, 16)

# The guest is Windows; host unit tests import this module on Linux.
user32 = getattr(ctypes, "WinDLL", None) and ctypes.WinDLL("user32", use_last_error=True)
if user32:
    user32.ShowWindow.argtypes = [ctypes.c_void_p, ctypes.c_int]
    user32.SetWindowPos.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_int, ctypes.c_int,
                                    ctypes.c_int, ctypes.c_int, ctypes.c_uint]
    user32.PostMessageW.argtypes = [ctypes.c_void_p, ctypes.c_uint, ctypes.c_size_t, ctypes.c_ssize_t]
    user32.GetForegroundWindow.restype = ctypes.c_void_p
    user32.SetForegroundWindow.argtypes = [ctypes.c_void_p]

# Hosting panes spliced out of Settings UIA trees so IDs reflect visible structure.
HOSTS = [
    {"className": "Windows.UI.Core.CoreWindow"},
    {"className": "Windows.UI.Input.InputSite.WindowClass"},
    {"className": "ApplicationFrameInputSinkWindow"},
    {"className": "Microsoft.UI.Content.DesktopChildSiteBridge"},
    {"className": "ScrollViewer"},
    {"automationId": "PermanentNavigationView"},
    {"className": "LandmarkTarget"},
    {"className": "ContentPresenter"},
]

# Machine-specific value elements on About and Home that must never leak into labels or IDs.
MACHINE_VALUE_SPECS = [
    ({"automationId": "SystemHeroContentStack"}, "Device summary"),
    ({"automationId": "Description", "parentAutomationId": "SystemHeroContentStack"}, "Device model"),
    ({"automationId": "SystemSettings_Users_GetPCFriendlyName_EntityItem"}, "Device discoverable name"),
    ({"automationId": "SystemSettings_PCSystem_GetPCName_ValueTextBlock"}, "Device name value"),
    ({"automationId": "SystemSettings_PCSystem_RenamePC_EntityItem"}, "Device name card"),
    ({"automationId": "SystemSettings_Continuum_GetPCName_ValueTextBlock"}, "Device name value"),
    ({"automationId": "SystemSettings_PCSystem_ProcessorStatus_ValueTextBlock"}, "Processor value"),
    ({"automationId": "SystemSettings_PCSystem_InstalledRamStatus_ValueTextBlock"}, "Installed RAM value"),
    ({"automationId": "SystemSettings_PCSystem_SQMID_ValueTextBlock"}, "Device ID value"),
    ({"automationId": "SystemSettings_PCSystem_ProductIdStatus_ValueTextBlock"}, "Product ID value"),
    ({"automationId": "SystemSettings_PCSystem_SystemTypeStatus_ValueTextBlock"}, "System type value"),
    ({"automationId": "SystemSettings_PCSystem_PenAndTouchStatus_ValueTextBlock"}, "Pen and touch value"),
]

# WinUI CaptionTextBlockStyle descriptions beneath settings (Section 4 excludes
# setting descriptions; titles are >= 19 px at 100% scale, descriptions are 16 px).
DESCRIPTION_SUBTITLE_SPEC = {
    "controlType": "Text",
    "className": "TextBlock",
    "automationId": "",
    "parentClassName": "NamedContainerAutomationPeer",
    "notParentAutomationId": "SystemSettings_PCSystem_RenamePC_EntityItem",
    "maxHeight": 16,
}

OMIT = [DESCRIPTION_SUBTITLE_SPEC]

# Map Settings row cards and standalone setting controls to schema kind "setting"
# while keeping section containers as "group" and controls nested inside an
# EntityItem card as "control".
KINDS = [
    ({"className": "NamedContainerAutomationPeer", "automationIdSuffix": "_EntityItem"}, "setting"),
    ({"className": "NamedContainerAutomationPeer", "automationIdSuffix": "_ButtonEntityItem"}, "setting"),
    ({"className": "NamedContainerAutomationPeer", "namePrefix": "Power Mode,"}, "setting"),
    ({"className": "ToggleSwitch", "notParentAutomationIdSuffix": "EntityItem"}, "setting"),
    ({"className": "ComboBox", "notParentAutomationIdSuffix": "EntityItem"}, "setting"),
]

# Top-level non-Section-10 entries in Windows 11 settings/baseline.json whose
# Windows search-index definitions legitimately carry pages: [] (category hubs
# owned by Section 11 and the Control Panel launcher owned by Section 14).
PAGELESS_OUT_OF_SCOPE_ROWS = frozenset({
    "AAA_SettingsPageGroupPrivacy",
    "AAA_SettingsPageGroupPrivacy-2",
    "AAA_SettingsPageGroupSecurity",
    "ControlPanel",
})

# Common unnamed or value-bearing elements in Windows 11 Settings XAML.
LABELS = [
    ({"automationId": CONTENT_ID}, "Page content"),
    ({"automationId": ACCOUNT_ID}, "Account"),
    ({"automationId": "UserName", "parentAutomationId": ACCOUNT_ID}, "Signed-in user name"),
    ({"automationId": NAV_BACK_ID}, "Back"),
    ({"automationId": NAV_TOGGLE_ID}, "Open Navigation"),
    ({"className": "ExpanderToggleButton"}, "Show more settings"),
    ({"controlType": "Image", "className": "Image"}, "Icon"),
] + list(MACHINE_VALUE_SPECS)

# Live or machine-specific elements whose text must never leak into IDs or labels.
VALUES = [
    {"automationId": ACCOUNT_ID},
    {"automationId": "UserName", "parentAutomationId": ACCOUNT_ID},
    {"automationId": "SystemSettings_Device_DiscoverableAs_DiscoverableAsTextBlock"},
    {"automationIdPrefix": "SystemSettings_PCSystem_DeviceName"},
    {"className": "TextBlock", "namePrefix": "\u200e"},
] + [spec for spec, _ in MACHINE_VALUE_SPECS]

IDENTITY = [
    ({"automationId": ACCOUNT_ID}, "account"),
    ({"automationId": CONTENT_ID}, "content"),
    ({"automationId": NAV_BACK_ID}, "back"),
    ({"automationId": NAV_TOGGLE_ID}, "nav-toggle"),
    ({"automationId": "SystemSettings_Personalize_Theme_Gallery_CapAtSix_GridView"}, "theme-gallery"),
]

# Standard navigation categories in Windows 11 Settings in top-to-bottom order.
NAV_CATEGORIES = (
    "Home",
    "System",
    "Bluetooth & devices",
    "Network & internet",
    "Personalization",
    "Apps",
    "Accounts",
    "Time & language",
    "Gaming",
    "Accessibility",
    "Privacy & security",
    "Windows Update",
)

# Authoritative mapping of Section 10 files to settings/baseline.json page IDs.
SECTION10_BASELINE_PAGES = {
    "system-1": (
        "SettingsPagePCSystemDisplay",
        "SettingsPagePCSystemDisplayRemote",
        "SettingsPageAudio",
        "SettingsPageAppsNotifications",
        "SettingsPageFocus",
        "SettingsPagePowerAndBattery",
        "SettingsPageStorageSenseStorageOverview",
        "SettingsPageSharedExperiences",
        "SettingsPageSharedExperiences2",
        "SettingsPageMultiTasking",
    ),
    "system-2": (
        "SettingsPageActivate",
        "SettingsPageTroubleshoot",
        "SettingsPageRestoreRestore",
        "SettingsPageRestoreMusUpdate",
        "SettingsPageRestoreOneBackup",
        "SettingsPageContinuum",
        "SettingsPageRemoteDesktop",
        "SettingsPageClipboard",
        "SettingsPageOptionalFeatures",
        "SettingsPageAbout",
        "SettingsPageAdvancedSystemSettings",
        "SettingsPageSystemComponents",
    ),
    "devices": (
        "SettingsPageDevices",
        "SettingsPagePCSystemDevices",
        "SettingsPagePCSystemBluetooth",
        "SettingsPagePCSystemDeviceSettings",
        "SettingsPageDevicesPrinters",
        "SettingsPageDevicesMobileDevices",
        "SettingsPageDevicesCameras",
        "SettingsPageDevicesKeyboard",
        "SettingsPageDevicesTouchpad",
        "SettingsPageDevicesPen",
        "SettingsPageDevicesTouch",
        "SettingsPagePCSystemAutoPlay",
        "SettingsPageUsb",
        "SettingsPageRadialController",
        "SettingsPageDevicesDL",
    ),
    "network": (
        "SettingsPageNetworkWiFi",
        "SettingsPageNetworkEthernet",
        "SettingsPageNetworkVPN",
        "SettingsPageNetworkMobileHotspot",
        "SettingsPageNetworkAirplaneMode",
        "SettingsPageNetworkProxy",
        "SettingsPageNetworkDialup",
        "SettingsPageNetworkManageAdapterOptions",
        "SettingsPageNetworkDirectAccess",
        "SettingsPageNetworkFirewall",
        "SettingsPageNetworkMobileBroadband",
        "SettingsPageNetworkWorkplace",
    ),
    "personalization": (
        "SettingsPageBackground",
        "SettingsPageColors",
        "SettingsPageThemes",
        "SettingsPageLockScreen",
        "SettingsPagePersonalizationTextInput",
        "SettingsPageStart",
        "SettingsPageStart2",
        "SettingsPageTaskbar",
        "SettingsPageFonts",
        "SettingsPageUserIntent",
        "SettingsPagePersonalization60813048",
        "SettingsPagePersonalizeCopilot",
    ),
}

_URI_RE = re.compile(r"^[a-z0-9][a-z0-9._-]*$", re.IGNORECASE)


def normalize_uri(uri):
    """Return a validated ms-settings: URI string."""
    if not isinstance(uri, str) or not uri.strip():
        raise ValueError("Settings URI must be a non-empty string")
    text = uri.strip()
    if text.lower().startswith("ms-settings:"):
        slug = text.split(":", 1)[1]
    else:
        slug = text
    if slug and not _URI_RE.match(slug):
        raise ValueError(f"invalid ms-settings target: {uri!r}")
    return f"ms-settings:{slug}"


def section10_pages(group=None):
    """Return the tuple of settings/baseline.json page IDs for a Section 10 group or all of Section 10."""
    if group is not None:
        return SECTION10_BASELINE_PAGES[group]
    out = []
    for pages in SECTION10_BASELINE_PAGES.values():
        out.extend(pages)
    return tuple(out)


def window(ctx, wait=WAIT):
    """Return a freshly queried Settings ApplicationFrameWindow."""
    return ctx.find_window(timeout=wait, foreground=False, **SPEC)


def hwnd(ctx, win=None):
    w = win or window(ctx)
    return w.el.CurrentNativeWindowHandle


def place(ctx, rect=None, win=None):
    """Maximize Settings (rect is None) or restore and move to (x, y, w, h), then reacquire live window."""
    h = hwnd(ctx, win)
    if rect is None:
        user32.ShowWindow(h, SW_MAXIMIZE)
    else:
        user32.ShowWindow(h, SW_RESTORE)
        user32.SetWindowPos(h, 0, int(rect[0]), int(rect[1]), int(rect[2]), int(rect[3]), SWP_NOZORDER)
    time.sleep(SETTLE)
    user32.SetForegroundWindow(h)
    x = (rect[0] if rect else 0) + TITLE_CLICK_OFFSET[0]
    y = (rect[1] if rect else 0) + TITLE_CLICK_OFFSET[1]
    ctx.click_at(x, y)
    time.sleep(0.4)
    # Reacquire after placement so LiveElement caches the post-move/resize bounds.
    return window(ctx)


def content(ctx, win=None, wait=WAIT):
    """Return the Settings page content scroll viewer."""
    w = win or window(ctx, wait=wait)
    return ctx.find(within=w, automationId=CONTENT_ID, depth=10, timeout=wait)


HOME_ONLY_IDS = frozenset({
    "HomePage_Header_DeviceName",
    "SystemSettings_Home_RecommendedSettings_EntryList_ItemsControl",
    "SystemSettings_Home_NetworkStatus_Charm_NetworkCharmButton",
})


def _has_home_redirect(win, com_error=None):
    """True when the window is displaying Settings Home (only Home-exclusive controls)."""
    for el in _walk_descendants(win, com_error=com_error, max_depth=10):
        if el.automation_id in HOME_ONLY_IDS:
            return True
    return False


def open_uri(ctx, uri, *, rect=None, wait=LAUNCH_WAIT, marker=None, root_id=CONTENT_ID, allow_home=False):
    """Open a Settings page by its ms-settings: deep link, reacquire live bounds, and verify destination."""
    target = normalize_uri(uri)
    ctx.powershell(f"Start-Process '{target}'")
    w = window(ctx, wait=wait)
    w = place(ctx, rect=rect, win=w)
    c = ctx.find(within=w, automationId=root_id, depth=10, timeout=wait) if root_id else w
    time.sleep(SETTLE)
    com_err = getattr(getattr(ctx, "live", None), "COMError", None)
    if not allow_home and target.lower() not in ("ms-settings:", "ms-settings:home"):
        if _has_home_redirect(w, com_error=com_err):
            raise core.Incomplete(f"{target} redirected to Settings Home instead of opening its destination")
    if marker:
        ctx.find(within=w, name=marker, depth=12, timeout=wait)
    # Reacquire window/content once settled so root bounds are fresh.
    w = window(ctx, wait=wait)
    c = ctx.find(within=w, automationId=root_id, depth=10, timeout=wait) if root_id else w
    return w, c


def close(ctx):
    """Close Settings cleanly and wait until the window disappears."""
    try:
        w = ctx.find_window(timeout=2, foreground=False, **SPEC)
    except core.Incomplete:
        return
    h = w.el.CurrentNativeWindowHandle
    user32.PostMessageW(h, WM_CLOSE, 0, 0)
    try:
        ctx.gone(timeout=10, **SPEC)
    except core.Incomplete:
        ctx.powershell(
            "$p = @(Get-Process -Name SystemSettings -ErrorAction Ignore); "
            "if ($p.Count -gt 0) { $p | Stop-Process -Force }"
        )
        ctx.gone(timeout=10, **SPEC)


def _walk_descendants(el, com_error=None, max_depth=10, skip_subtrees=()):
    """Breadth-first yield of UIA descendants up to max_depth.

    Elements matching any spec in skip_subtrees are pruned along with their
    subtrees (for example ENVIRONMENT_LISTS containers). A COM provider failure
    raises core.Incomplete rather than returning an empty subtree, so a
    transient read error can never hide controls silently.
    """
    level = [el]
    for _ in range(max_depth):
        nxt = []
        for cur in level:
            if com_error is not None:
                try:
                    kids = cur.children()
                except com_error as exc:
                    raise core.Incomplete(f"UIA children read failed during traversal: {exc}") from None
            else:
                kids = cur.children()
            for k in kids:
                if skip_subtrees and any(core.matches(k, spec) for spec in skip_subtrees):
                    continue
                yield k
                nxt.append(k)
        level = nxt
        if not level:
            break


def _try_scroll_percent(scroll_el, vertical_pct, com_error=None):
    """Scroll a ScrollViewer via UIA ScrollPattern.

    Returns True when scrolled, False when verified non-scrollable (no
    ScrollPattern or CurrentVerticallyScrollable is False), and raises
    core.Incomplete on a COM failure.
    """
    try:
        pat = scroll_el.el.GetCurrentPattern(SCROLL_PATTERN)
        if not pat:
            return False
        import comtypes.gen.UIAutomationClient as UIA
        sp = pat.QueryInterface(UIA.IUIAutomationScrollPattern)
        if not sp.CurrentVerticallyScrollable:
            return False
        sp.SetScrollPercent(-1.0, float(vertical_pct))
        return True
    except (AttributeError, ImportError):
        return False
    except Exception as exc:
        if com_error is not None and isinstance(exc, com_error):
            raise core.Incomplete(f"UIA SetScrollPercent({vertical_pct}) failed: {exc}") from None
        raise


def expand_all_expanders(ctx, root, *, max_passes=MAX_EXPAND_PASSES, max_expanders=MAX_EXPANDERS):
    """Expand every collapsed ExpanderToggleButton inside root, bounded against loops."""
    com_error = getattr(getattr(ctx, "live", None), "COMError", None)
    expanded = 0
    seen = set()
    for _ in range(max_passes):
        changed = False
        for el in _walk_descendants(root, com_error=com_error, max_depth=12):
            if expanded >= max_expanders:
                return expanded
            if el.class_name != "ExpanderToggleButton":
                continue
            key = (el.automation_id or "", el.name or "", el.bounds)
            if key in seen:
                continue
            seen.add(key)
            if not getattr(el, "enabled", True):
                continue
            try:
                pat = el.el.GetCurrentPattern(EXPAND_COLLAPSE_PATTERN)
                if pat:
                    import comtypes.gen.UIAutomationClient as UIA
                    ec = pat.QueryInterface(UIA.IUIAutomationExpandCollapsePattern)
                    if ec.CurrentExpandCollapseState == COLLAPSED:
                        ec.Expand()
                        expanded += 1
                        changed = True
                        time.sleep(EXPAND_SETTLE)
                        continue
            except (AttributeError, ImportError):
                continue
            except Exception as exc:
                if com_error is not None and isinstance(exc, com_error):
                    raise core.Incomplete(f"Expander {el.name or el.automation_id} failed to expand: {exc}") from None
                raise
        if not changed:
            break
    return expanded


VIRTUALIZED_CONTROL_CLASSES = frozenset({
    "ToggleSwitch",
    "CheckBox",
    "Slider",
    "RadioButton",
})


def _walk_with_ancestors(root, *, com_error=None, max_depth=12, skip_subtrees=()):
    """Depth-first yield of (el, ancestors, sibling_index) under root.

    Flattens HOSTS containers and skips ScrollBar subtrees and skip_subtrees so
    ancestor chains and sibling positions match capture_core.walk(). Each
    ancestor tuple is (automation_id, name, class_name, control_type, order).
    """
    def _children(node):
        if com_error is not None:
            try:
                return node.children()
            except com_error as exc:
                raise core.Incomplete(f"UIA children read failed during traversal: {exc}") from None
        return node.children()

    def _visit(node, ancestors, depth):
        if depth >= max_depth:
            return
        sib_idx = 0
        for k in _children(node):
            if k.control_type == "ScrollBar":
                continue
            if skip_subtrees and any(core.matches(k, spec) for spec in skip_subtrees):
                continue
            if any(core.matches(k, spec) for spec in HOSTS):
                yield from _visit(k, ancestors, depth + 1)
                continue
            if core.excluded(k):
                continue
            cur_idx = sib_idx
            sib_idx += 1
            yield k, ancestors, cur_idx
            next_anc = ancestors
            if k.control_type == "Group" or k.class_name == "NamedContainerAutomationPeer":
                next_anc = ancestors + ((
                    k.automation_id or "",
                    core.name_of(k) or "",
                    k.class_name or "",
                    k.control_type or "Group",
                    cur_idx,
                ),)
            yield from _visit(k, next_anc, depth + 1)

    yield from _visit(root, (), 0)


def _obs_key(item):
    if isinstance(item, dict):
        anc_sig = tuple((a[0], a[1]) for a in (item.get("ancestors") or ()))
        return (item.get("key", ""), item.get("control_type", ""), anc_sig)
    key, _, _ = item
    return (key, "ComboBox", ())


def _merge_combos(dest, items):
    """Merge viewport control observations into dest without duplicating a control."""
    by_key = {_obs_key(x): i for i, x in enumerate(dest)}
    for item in items:
        k = _obs_key(item)
        if k not in by_key:
            by_key[k] = len(dest)
            dest.append(item)
        elif isinstance(item, dict) and item.get("options") and isinstance(dest[by_key[k]], dict) and not dest[by_key[k]].get("options"):
            dest[by_key[k]] = item


def collect_viewport_controls(ctx, root, *, skip_subtrees=()):
    """Collect onscreen virtualizable non-ComboBox controls with their ancestor path and sibling order."""
    com_error = getattr(getattr(ctx, "live", None), "COMError", None)
    out = []
    seen = set()
    for el, ancestors, sib_idx in _walk_with_ancestors(root, com_error=com_error, max_depth=12, skip_subtrees=skip_subtrees):
        if el.offscreen:
            continue
        cn = el.class_name or ""
        if cn not in VIRTUALIZED_CONTROL_CLASSES:
            continue
        aid = el.automation_id or ""
        label = core.name_of(el) or aid
        if not label:
            continue
        key = aid or label
        sig = (key, el.control_type, ancestors)
        if sig in seen:
            continue
        seen.add(sig)
        out.append({
            "key": key,
            "uia_id": aid,
            "label": label,
            "control_type": el.control_type or "Button",
            "class_name": cn,
            "order": sib_idx,
            "ancestors": ancestors,
            "options": (),
        })
    return out


def scroll_to_end(ctx, scroll_el, *, expand=True, steps=8, return_to_top=True,
                  collect_combos=False, skip_combo_ids=(), skip_subtrees=(), option_filter=None):
    """Scroll a Settings page from top to bottom, expanding expanders and optionally
    collecting controls with ancestor paths and enabled ComboBox options at every
    viewport stop so virtualized groups and controls are never lost when returning
    to the top."""
    com_error = getattr(getattr(ctx, "live", None), "COMError", None)
    collected = []
    if expand:
        expand_all_expanders(ctx, scroll_el)
    if collect_combos:
        _merge_combos(collected, read_enabled_combo_choices(
            ctx, scroll_el, skip_ids=skip_combo_ids, skip_subtrees=skip_subtrees, option_filter=option_filter,
        ))
        _merge_combos(collected, collect_viewport_controls(ctx, scroll_el, skip_subtrees=skip_subtrees))
    step_count = max(1, min(int(steps), MAX_SCROLL_STEPS))
    for i in range(1, step_count + 1):
        pct = min(100.0, (100.0 * i) / step_count)
        if not _try_scroll_percent(scroll_el, pct, com_error=com_error):
            break
        time.sleep(SCROLL_SETTLE)
        if expand:
            expand_all_expanders(ctx, scroll_el)
        if collect_combos:
            _merge_combos(collected, read_enabled_combo_choices(
                ctx, scroll_el, skip_ids=skip_combo_ids, skip_subtrees=skip_subtrees, option_filter=option_filter,
            ))
            _merge_combos(collected, collect_viewport_controls(ctx, scroll_el, skip_subtrees=skip_subtrees))
    if return_to_top:
        _try_scroll_percent(scroll_el, 0.0, com_error=com_error)
        time.sleep(SCROLL_SETTLE)
    return collected


def scroll_to_percent(ctx, scroll_el, vertical_pct, *, expand=True):
    """Scroll a Settings page to a specific vertical percentage (0..100) and stay there."""
    com_error = getattr(getattr(ctx, "live", None), "COMError", None)
    _try_scroll_percent(scroll_el, vertical_pct, com_error=com_error)
    time.sleep(SCROLL_SETTLE)
    if expand:
        expand_all_expanders(ctx, scroll_el)


def read_enabled_combo_choices(ctx, root, *, skip_ids=(), skip_subtrees=(), option_filter=None):
    """Expand each enabled onscreen ComboBox under root, record its ListItem labels,
    ancestor chain, and sibling position, and collapse it.

    Returns a list of observation dicts with keys: key, uia_id, label,
    control_type, class_name, order, ancestors, options. Disabled or offscreen
    ComboBoxes and subtrees matching skip_subtrees are skipped. When
    option_filter(combo_key, option_label) is supplied, options for which it
    returns False are excluded at capture time. Any UIA failure or empty raw
    option list on an enabled ComboBox dismisses the popup in cleanup and
    propagates core.Incomplete rather than silently dropping choices.
    """
    com_error = getattr(getattr(ctx, "live", None), "COMError", None)
    out = []
    seen = set()
    for el, ancestors, sib_idx in _walk_with_ancestors(root, com_error=com_error, max_depth=12, skip_subtrees=skip_subtrees):
        if el.control_type != "ComboBox" or el.offscreen or not getattr(el, "enabled", True):
            continue
        aid = el.automation_id or ""
        if aid in skip_ids or (aid, el.name, ancestors) in seen:
            continue
        seen.add((aid, el.name, ancestors))
        opened = False
        try:
            ctx.expand_only(el)
            opened = True
            time.sleep(EXPAND_SETTLE)
            opts = []
            for item in _walk_descendants(el, com_error=com_error, max_depth=4):
                if item.control_type == "ListItem" and item.name:
                    if item.name not in opts:
                        opts.append(item.name)
            if not opts:
                raise core.Incomplete(f"enabled ComboBox {aid or el.name!r} yielded no ListItem options")
            key = aid or el.name
            if option_filter is not None:
                opts = [o for o in opts if option_filter(key, o)]
            if opts:
                out.append({
                    "key": key,
                    "uia_id": aid,
                    "label": el.name or aid,
                    "control_type": "ComboBox",
                    "class_name": el.class_name or "ComboBox",
                    "order": sib_idx,
                    "ancestors": ancestors,
                    "options": opts,
                })
        finally:
            if opened:
                ctx.keys("esc")
                time.sleep(0.25)
    return out


def select_combo_option(ctx, combo_el, option_name, *, wait=8):
    """Open an enabled ComboBox and select the named ListItem."""
    if not getattr(combo_el, "enabled", True):
        raise core.Incomplete(f"ComboBox {combo_el.name or combo_el.automation_id} is disabled; cannot select {option_name!r}")
    com_error = getattr(getattr(ctx, "live", None), "COMError", None)
    ctx.expand_only(combo_el)
    time.sleep(EXPAND_SETTLE)
    opt = ctx.find(within=combo_el, controlType="ListItem", name=option_name, depth=6, timeout=wait)
    raw = getattr(opt, "el", None)
    if raw is not None and hasattr(raw, "GetCurrentPattern"):
        try:
            pat = raw.GetCurrentPattern(SELECTION_ITEM_PATTERN)
            if pat:
                import comtypes.gen.UIAutomationClient as UIA
                pat.QueryInterface(UIA.IUIAutomationSelectionItemPattern).Select()
                time.sleep(SETTLE)
                return opt
        except Exception as exc:
            if com_error is not None and isinstance(exc, com_error):
                raise core.Incomplete(f"SelectionItem.Select failed on {option_name!r}: {exc}") from None
            if not isinstance(exc, ImportError):
                raise
    x, y, w, h = opt.bounds
    ctx.click_at(x + w // 2, y + h // 2)
    time.sleep(SETTLE)
    return opt


def dismiss_dialog(ctx, root=None):
    """Dismiss any open Settings ContentDialog via Cancel/Close without committing edits."""
    container = root or window(ctx)
    for label in ("Cancel", "Close"):
        try:
            btn = ctx.find(within=container, controlType="Button", name=label, depth=10, timeout=2)
            x, y, w, h = btn.bounds
            ctx.click_at(x + w // 2, y + h // 2)
            time.sleep(SETTLE)
            return True
        except core.Incomplete:
            continue
    ctx.keys("esc")
    time.sleep(SETTLE)
    return False


def _setting_kind_for(uia_id, label, class_name, control_type, parent_uia_id=""):
    """Classify an observed group or control using the same setting rules as KINDS."""
    if class_name == "NamedContainerAutomationPeer":
        if uia_id.endswith(("_EntityItem", "_ButtonEntityItem")) or label.startswith("Power Mode,"):
            return "setting"
        return "group"
    if class_name in ("ToggleSwitch", "ComboBox") and not parent_uia_id.endswith("EntityItem"):
        return "setting"
    return "group" if control_type.lower() == "group" else "control"


def combo_choice_records(records, combos_by_scene, *, surface=SURFACE):
    """Merge intermediate-viewport control observations and ComboBox menuItem choices
    into METRICS records while preserving ancestor group hierarchy and sibling order.

    If a group or control was observed only at an intermediate scroll viewport
    (virtualized out of the final top-viewport walk), reconstruct its missing
    ancestor group chain and control record under the real parent rather than
    re-rooting under the page root, then recompute itemCount on any counted parent.
    """
    prefix_root = f"win11.{surface}."
    existing_ids = {r["id"] for r in records}
    by_id = {r["id"]: r for r in records}
    scene_roots = {r["id"].split(".")[2] for r in records if len(r["id"].split(".")) >= 3}

    by_scene_uia = {}
    by_scene_ct_label = {}
    by_parent_uia = {}
    by_parent_ct_label = {}
    used_orders = {}

    def _index_record(full_id, rec):
        parts = full_id.split(".")
        scene_slug = parts[2] if len(parts) > 2 else ""
        parent_full = rec.get("parent", "")
        if parent_full and not parent_full.startswith(prefix_root):
            parent_full = f"{prefix_root}{parent_full}"
        if parent_full:
            used_orders.setdefault(parent_full, set()).add(rec["order"])
        ct = (rec.get("controlType") or "").lower()
        uia = rec.get("uiaId") or ""
        lbl = rec.get("label") or ""
        if uia:
            by_scene_uia.setdefault((scene_slug, uia), full_id)
            if parent_full:
                by_parent_uia.setdefault((parent_full, uia), full_id)
        if lbl:
            by_scene_ct_label.setdefault((scene_slug, ct, lbl), full_id)
            if parent_full:
                by_parent_ct_label.setdefault((parent_full, ct, lbl), full_id)

    for r in records:
        _index_record(r["id"], r)

    out = []
    out_by_full = {}
    seen_ids = set()
    choices_emitted_for = set()

    def _next_order(parent_full, preferred):
        taken = used_orders.setdefault(parent_full, set())
        if preferred is not None and preferred not in taken:
            taken.add(preferred)
            return preferred
        nxt = max(taken, default=-1) + 1
        taken.add(nxt)
        return nxt

    def _ensure_ancestors(scene_slug, ancestors):
        cur_rel = scene_slug
        cur_uia = ""
        for anc_aid, anc_label, anc_class, anc_ct, anc_order in ancestors:
            cur_full = f"{prefix_root}{cur_rel}"
            ct_low = (anc_ct or "Group").lower()
            found = None
            if anc_aid:
                found = by_parent_uia.get((cur_full, anc_aid)) or by_scene_uia.get((scene_slug, anc_aid))
            if not found and anc_label:
                found = by_parent_ct_label.get((cur_full, ct_low, anc_label)) or by_scene_ct_label.get((scene_slug, ct_low, anc_label))
            if found:
                cur_rel = found[len(prefix_root):]
                rec_found = by_id.get(found) or out_by_full.get(found) or {}
                cur_uia = rec_found.get("uiaId") or anc_aid
                continue
            seg = core.slug(anc_aid) or core.slug(anc_label) or "group"
            rel = f"{cur_rel}.{seg}"
            full = f"{prefix_root}{rel}"
            if rel in seen_ids or full in existing_ids:
                idx = 1
                while f"{rel}-{idx}" in seen_ids or f"{prefix_root}{rel}-{idx}" in existing_ids:
                    idx += 1
                rel = f"{rel}-{idx}"
                full = f"{prefix_root}{rel}"
            seen_ids.add(rel)
            existing_ids.add(full)
            order = _next_order(cur_full, anc_order)
            rec = {
                "id": rel,
                "parent": cur_rel,
                "kind": _setting_kind_for(anc_aid, anc_label, anc_class, anc_ct, cur_uia),
                "label": (anc_label or anc_aid or "Group")[:80],
                "order": order,
                "controlType": ct_low,
            }
            out.append(rec)
            out_by_full[full] = rec
            _index_record(full, rec)
            if anc_aid:
                by_scene_uia.setdefault((scene_slug, anc_aid), full)
                by_parent_uia.setdefault((cur_full, anc_aid), full)
            cur_rel = rel
            cur_uia = anc_aid
        return cur_rel, cur_uia

    for scene_slug, items in combos_by_scene.items():
        if scene_slug not in scene_roots:
            continue
        for item in items:
            if isinstance(item, dict):
                key = item.get("key") or ""
                uia_id = item.get("uia_id") or ""
                label = item.get("label") or key
                ct = item.get("control_type") or "ComboBox"
                class_name = item.get("class_name") or ""
                obs_order = item.get("order")
                ancestors = tuple(item.get("ancestors") or ())
                opts = list(item.get("options") or ())
            else:
                key, label, opts = item
                uia_id = key if key and key != label else ""
                ct = "ComboBox"
                class_name = "ComboBox"
                obs_order = None
                ancestors = ()
            ct_low = ct.lower()
            existing_full = None
            if uia_id:
                existing_full = by_scene_uia.get((scene_slug, uia_id))
            if not existing_full and key:
                existing_full = by_scene_uia.get((scene_slug, key))
            if not existing_full and label:
                existing_full = by_scene_ct_label.get((scene_slug, ct_low, label))
            if existing_full:
                parent_rel = existing_full[len(prefix_root):]
            else:
                parent_group_rel, parent_group_uia = _ensure_ancestors(scene_slug, ancestors)
                parent_group_full = f"{prefix_root}{parent_group_rel}"
                cseg = core.slug(uia_id) or core.slug(key) or core.slug(label) or ct_low
                parent_rel = f"{parent_group_rel}.{cseg}"
                full = f"{prefix_root}{parent_rel}"
                if parent_rel in seen_ids or full in existing_ids:
                    idx = 1
                    while f"{parent_rel}-{idx}" in seen_ids or f"{prefix_root}{parent_rel}-{idx}" in existing_ids:
                        idx += 1
                    parent_rel = f"{parent_rel}-{idx}"
                    full = f"{prefix_root}{parent_rel}"
                seen_ids.add(parent_rel)
                existing_ids.add(full)
                order = _next_order(parent_group_full, obs_order)
                rec = {
                    "id": parent_rel,
                    "parent": parent_group_rel,
                    "kind": _setting_kind_for(uia_id, label, class_name, ct, parent_group_uia),
                    "label": (label or key)[:80],
                    "order": order,
                    "controlType": ct_low,
                }
                out.append(rec)
                out_by_full[full] = rec
                _index_record(full, rec)
                if uia_id:
                    by_scene_uia.setdefault((scene_slug, uia_id), full)
                    by_parent_uia.setdefault((parent_group_full, uia_id), full)
            if opts and parent_rel not in choices_emitted_for:
                choices_emitted_for.add(parent_rel)
                for idx, opt in enumerate(opts):
                    seg = core.slug(opt) or f"option-{idx}"
                    rid = f"{parent_rel}.choice-{seg}"
                    full_id = f"{prefix_root}{rid}"
                    if rid in seen_ids or full_id in existing_ids:
                        rid = f"{rid}-{idx}"
                        full_id = f"{prefix_root}{rid}"
                    seen_ids.add(rid)
                    existing_ids.add(full_id)
                    choice_rec = {
                        "id": rid,
                        "parent": parent_rel,
                        "kind": "menuItem",
                        "label": opt[:80],
                        "order": _next_order(f"{prefix_root}{parent_rel}", 100 + idx),
                        "controlType": "listitem",
                    }
                    out.append(choice_rec)
                    out_by_full[full_id] = choice_rec

    # Recompute itemCount on any counted parent after merging all observations.
    child_counts = {}
    for r in records:
        p = r.get("parent")
        if p:
            child_counts[p] = child_counts.get(p, 0) + 1
    for r in out:
        p = r.get("parent", "")
        if p:
            pf = p if p.startswith(prefix_root) else f"{prefix_root}{p}"
            child_counts[pf] = child_counts.get(pf, 0) + 1
    for r in records:
        if "itemCount" in r:
            r["itemCount"] = child_counts.get(r["id"], 0)
    for full_id, r in out_by_full.items():
        if "itemCount" in r:
            r["itemCount"] = child_counts.get(full_id, 0)
    return out


# ValueTextBlock elements whose on-screen pixels hold machine identifiers.
MASK_VALUE_SPECS = [
    {"automationId": "SystemSettings_PCSystem_GetPCName_ValueTextBlock"},
    {"automationId": "SystemSettings_Continuum_GetPCName_ValueTextBlock"},
    {"automationId": "SystemSettings_PCSystem_SQMID_ValueTextBlock"},
    {"automationId": "SystemSettings_PCSystem_ProductIdStatus_ValueTextBlock"},
]
# RenamePC_EntityItem is a 1000x69 px card with the PC name on the top-left row,
# the device-model subtitle below it (y+36), and the "Rename this PC" button on
# the right; mask only the top-left 360x34 px name strip so both the subtitle
# and the button stay intact in the About screenshot.
RENAME_CARD_ID = "SystemSettings_PCSystem_RenamePC_EntityItem"
RENAME_CARD_MASK_WIDTH = 360
RENAME_CARD_MASK_HEIGHT = 34


def find_mask_boxes(ctx, root, specs=None):
    """Return screen-space (x, y, w, h) bounding boxes of redacted value elements under root."""
    com_error = getattr(getattr(ctx, "live", None), "COMError", None)
    want = specs if specs is not None else MASK_VALUE_SPECS
    boxes = []
    for el in _walk_descendants(root, com_error=com_error, max_depth=12):
        if el.offscreen:
            continue
        bx, by, bw, bh = el.bounds
        if bw <= 0 or bh <= 0:
            continue
        if el.automation_id == RENAME_CARD_ID:
            boxes.append((bx, by, min(bw, RENAME_CARD_MASK_WIDTH), min(bh, RENAME_CARD_MASK_HEIGHT)))
        elif any(core.matches(el, s) for s in want):
            boxes.append((bx, by, bw, bh))
    return boxes


def page_scene(slug, label, uri, *, rect=None, marker=None, dest_marker=None, dest_check=None,
               expand_expanders=True, expand_combos=False, kind="page", settle_extra=0,
               root_id=CONTENT_ID, allow_home=False, scroll_pct=None, count=False,
               combos_out=None, skip_combo_ids=(), skip_subtrees=(), option_filter=None,
               mask_out=None, after_open=None, before_close=None, root_fn=None,
               identity=None, values=None, labels=None, omit=None, kinds=None,
               environment_lists=None):
    """Build a capture_core scene dict for one Settings page."""
    state = {}

    def _open(ctx):
        w, c = open_uri(ctx, uri, rect=rect, marker=marker, root_id=root_id, allow_home=allow_home)
        if settle_extra > 0:
            time.sleep(settle_extra)
        collected = []
        if scroll_pct is not None:
            scroll_to_percent(ctx, c, scroll_pct, expand=expand_expanders)
        elif expand_expanders:
            # When after_open navigates to a subpage, collect controls only after
            # navigation completes so source-page controls never bleed onto the subpage.
            collected = scroll_to_end(
                ctx, c, expand=True,
                collect_combos=(combos_out is not None and after_open is None),
                skip_combo_ids=skip_combo_ids,
                skip_subtrees=skip_subtrees,
                option_filter=option_filter,
            )
        # Reacquire after scrolling/expanding so root bounds are exact.
        w = window(ctx)
        c = ctx.find(within=w, automationId=root_id, depth=10, timeout=WAIT) if root_id else w
        state["window"] = w
        state["content"] = c
        extra_combos = after_open(ctx, w, c) if after_open is not None else None
        if isinstance(extra_combos, list):
            _merge_combos(collected, extra_combos)
        if dest_marker is not None or dest_check is not None:
            # Confirm subpage navigation landed before scanning the destination root;
            # a timeout raises core.Incomplete instead of silently walking the parent page.
            dest_win = window(ctx)
            if dest_marker is not None:
                ctx.find(within=dest_win, name=dest_marker, depth=12, timeout=WAIT)
            dest_win = window(ctx)
            c = ctx.find(within=dest_win, automationId=root_id, depth=10, timeout=WAIT) if root_id else dest_win
            if dest_check is not None:
                dest_check(ctx, dest_win, c)
            state["window"] = dest_win
            state["content"] = c
        if combos_out is not None:
            target = root_fn(ctx, state) if root_fn is not None else c
            if after_open is not None and expand_expanders and scroll_pct is None:
                _merge_combos(collected, scroll_to_end(
                    ctx, target, expand=True, collect_combos=True,
                    skip_combo_ids=skip_combo_ids, skip_subtrees=skip_subtrees, option_filter=option_filter,
                ))
            else:
                _merge_combos(collected, read_enabled_combo_choices(
                    ctx, target, skip_ids=skip_combo_ids, skip_subtrees=skip_subtrees, option_filter=option_filter,
                ))
                _merge_combos(collected, collect_viewport_controls(ctx, target, skip_subtrees=skip_subtrees))
            combos_out[slug] = collected
        if mask_out is not None:
            target = root_fn(ctx, state) if root_fn is not None else c
            mask_out[slug] = find_mask_boxes(ctx, target)

    def _root(ctx):
        if root_fn is not None:
            return root_fn(ctx, state)
        w = window(ctx)
        return ctx.find(within=w, automationId=root_id, depth=10, timeout=WAIT) if root_id else w

    def _close(ctx):
        try:
            if before_close is not None:
                before_close(ctx, state)
        finally:
            state.clear()
            close(ctx)

    scene = dict(
        slug=slug,
        label=label,
        kind=kind,
        open=_open,
        root=_root,
        close=_close,
        expand=expand_combos,
        omit=list(OMIT) + list(omit or ()),
        kinds=list(KINDS) + list(kinds or ()),
    )
    if count:
        scene["count"] = True
    if identity is not None:
        scene["identity"] = identity
    if values is not None:
        scene["values"] = values
    if labels is not None:
        scene["labels"] = labels
    if environment_lists is not None:
        scene["environment_lists"] = environment_lists
    return scene
