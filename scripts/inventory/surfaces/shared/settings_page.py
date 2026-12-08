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


def _merge_combos(dest, items):
    """Merge (key, label, opts) tuples into dest without duplicating a ComboBox key."""
    seen = {k for k, _, _ in dest}
    for key, label, opts in items:
        if key not in seen:
            seen.add(key)
            dest.append((key, label, opts))


def scroll_to_end(ctx, scroll_el, *, expand=True, steps=8, return_to_top=True,
                  collect_combos=False, skip_combo_ids=(), skip_subtrees=(), option_filter=None):
    """Scroll a Settings page from top to bottom, expanding expanders and optionally
    collecting enabled ComboBox options at every viewport stop so intermediate-only
    controls are never lost when returning to the top."""
    com_error = getattr(getattr(ctx, "live", None), "COMError", None)
    collected = []
    if expand:
        expand_all_expanders(ctx, scroll_el)
    if collect_combos:
        _merge_combos(collected, read_enabled_combo_choices(
            ctx, scroll_el, skip_ids=skip_combo_ids, skip_subtrees=skip_subtrees, option_filter=option_filter,
        ))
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
    """Expand each enabled onscreen ComboBox under root, record its ListItem labels, and collapse it.

    Returns a list of (combo_automation_id_or_name, label, [option_label, ...]).
    Disabled or offscreen ComboBoxes and subtrees matching skip_subtrees are
    skipped. When option_filter(combo_key, option_label) is supplied, options
    for which it returns False are excluded at capture time (for example
    machine-specific registered application handlers in AutoPlay). Any UIA
    failure or empty raw option list on an enabled ComboBox dismisses the popup
    in cleanup and propagates core.Incomplete rather than silently dropping choices.
    """
    com_error = getattr(getattr(ctx, "live", None), "COMError", None)
    out = []
    seen = set()
    for el in _walk_descendants(root, com_error=com_error, max_depth=12, skip_subtrees=skip_subtrees):
        if el.control_type != "ComboBox" or el.offscreen or not getattr(el, "enabled", True):
            continue
        aid = el.automation_id or ""
        if aid in skip_ids or (aid, el.name) in seen:
            continue
        seen.add((aid, el.name))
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
                out.append((key, el.name or aid, opts))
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


def combo_choice_records(records, combos_by_scene, *, surface=SURFACE):
    """Build menuItem METRICS records for captured ComboBox options without colliding with existing child IDs.

    If a ComboBox was discovered only at an intermediate scroll viewport (so its
    parent record is absent from the final top-viewport walk), emit the ComboBox
    control record under its scene root and attach its menuItem choices to it.
    """
    existing_ids = {r["id"] for r in records}
    by_id = {r["id"]: r for r in records}
    scene_roots = {r["id"].split(".")[2] for r in records if len(r["id"].split(".")) >= 3}
    by_uia = {}
    for r in records:
        if r.get("controlType") == "combobox":
            parts = r["id"].split(".")
            prefix = parts[2] if len(parts) > 2 else ""
            if r.get("uiaId"):
                by_uia[(prefix, r["uiaId"])] = r["id"]
            by_uia[(prefix, r["label"])] = r["id"]
    out = []
    seen_ids = set()
    next_fallback_order = 800
    for scene_slug, combos in combos_by_scene.items():
        for key, label, opts in combos:
            parent_full = by_uia.get((scene_slug, key)) or by_uia.get((scene_slug, label))
            if parent_full:
                parent_rel = parent_full[len(f"win11.{surface}."):]
            elif scene_slug in scene_roots:
                cseg = core.slug(key) or core.slug(label) or f"combo-{next_fallback_order}"
                parent_rel = f"{scene_slug}.{cseg}"
                if parent_rel not in seen_ids and f"win11.{surface}.{parent_rel}" not in existing_ids:
                    seen_ids.add(parent_rel)
                    out.append({
                        "id": parent_rel,
                        "parent": scene_slug,
                        "kind": "control",
                        "label": (label or key)[:80],
                        "order": next_fallback_order,
                        "controlType": "combobox",
                    })
                    next_fallback_order += 1
                    root_rec = by_id.get(f"win11.{surface}.{scene_slug}")
                    if root_rec is not None and "itemCount" in root_rec:
                        root_rec["itemCount"] += 1
            else:
                continue
            for idx, opt in enumerate(opts):
                seg = core.slug(opt) or f"option-{idx}"
                rid = f"{parent_rel}.choice-{seg}"
                full_id = f"win11.{surface}.{rid}"
                if rid in seen_ids or full_id in existing_ids:
                    rid = f"{rid}-{idx}"
                seen_ids.add(rid)
                out.append({
                    "id": rid,
                    "parent": parent_rel,
                    "kind": "menuItem",
                    "label": opt[:80],
                    "order": 100 + idx,
                    "controlType": "listitem",
                })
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


def page_scene(slug, label, uri, *, rect=None, marker=None, dest_marker=None, expand_expanders=True,
               expand_combos=False, kind="page", settle_extra=0, root_id=CONTENT_ID, allow_home=False,
               scroll_pct=None, count=False, combos_out=None, skip_combo_ids=(), skip_subtrees=(),
               option_filter=None, mask_out=None, after_open=None, before_close=None, root_fn=None,
               identity=None, values=None, labels=None, omit=None):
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
            # When after_open navigates to a subpage, collect ComboBoxes only after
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
        if dest_marker is not None:
            # Confirm subpage navigation landed before scanning the destination root;
            # a timeout raises core.Incomplete instead of silently walking the parent page.
            dest_win = window(ctx)
            ctx.find(within=dest_win, name=dest_marker, depth=12, timeout=WAIT)
            dest_win = window(ctx)
            c = ctx.find(within=dest_win, automationId=root_id, depth=10, timeout=WAIT) if root_id else dest_win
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
    )
    if count:
        scene["count"] = True
    if identity is not None:
        scene["identity"] = identity
    if values is not None:
        scene["values"] = values
    if labels is not None:
        scene["labels"] = labels
    if omit is not None:
        scene["omit"] = omit
    return scene
