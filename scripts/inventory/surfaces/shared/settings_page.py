"""Shared per-page capture helper for Windows 11 Settings surface modules.

Owner: todo/08-graphics-ui/TODO-17-win11-parity-inventory.md section 10.
Staged automatically into the guest alongside every surface module by
capture.py (surfaces/shared/) and added to sys.path by capture-ui.py.

Opens a Settings page by its ms-settings: deep-link URI, places the window
deterministically (maximized on fhd-100 by default, or at a caller-supplied
rectangle for narrow-layout scenes), scrolls ItemsControlScrollViewer to
realize virtualized cards, expands collapsible settings expanders, and closes
Settings cleanly between scenes. Pure helpers (URI normalization, baseline
page classification, expander/combo state-transition helpers) are tested on
Linux without Windows present.
"""
import ctypes
import re
import time

import capture_core as core

SURFACE = "settings"
SPEC = {"className": "ApplicationFrameWindow", "name": "Settings"}
CONTENT_ID = "ItemsControlScrollViewer"
ACCOUNT_ID = "UserProfileControlButton"
NAV_BACK_ID = "NavigationViewBackButton"
NAV_TOGGLE_ID = "TogglePaneButton"
SEARCH_BOX_ID = "SearchBox"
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

# Common unnamed elements in Windows 11 Settings XAML.
LABELS = [
    ({"automationId": CONTENT_ID}, "Page content"),
    ({"automationId": ACCOUNT_ID}, "Account"),
    ({"automationId": NAV_BACK_ID}, "Back"),
    ({"automationId": NAV_TOGGLE_ID}, "Open Navigation"),
    ({"className": "ExpanderToggleButton"}, "Show more settings"),
    ({"controlType": "Image", "className": "Image"}, "Icon"),
]

# Live or machine-specific elements whose text must never leak into IDs or labels.
VALUES = [
    {"automationId": ACCOUNT_ID},
    {"automationId": "SystemSettings_Device_DiscoverableAs_DiscoverableAsTextBlock"},
    {"automationIdPrefix": "SystemSettings_PCSystem_DeviceName"},
    {"automationIdPrefix": "SystemSettings_About_"},
    {"className": "TextBlock", "namePrefix": "\u200e"},
]

IDENTITY = [
    ({"automationId": ACCOUNT_ID}, "account"),
    ({"automationId": CONTENT_ID}, "content"),
    ({"automationId": NAV_BACK_ID}, "back"),
    ({"automationId": NAV_TOGGLE_ID}, "nav-toggle"),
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
# Pages owned by Section 11 (Apps, Accounts, Time & language, Gaming, Accessibility,
# Privacy & security, Windows Update) and classic Control Panel ({GUID}) are excluded.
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
    """Return the Settings ApplicationFrameWindow."""
    return ctx.find_window(timeout=wait, foreground=False, **SPEC)


def hwnd(ctx, win=None):
    w = win or window(ctx)
    return w.el.CurrentNativeWindowHandle


def place(ctx, rect=None, win=None):
    """Maximize Settings (rect is None) or restore and move to (x, y, w, h)."""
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


def content(ctx, win=None, wait=WAIT):
    """Return the Settings page content scroll viewer."""
    w = win or window(ctx, wait=wait)
    return ctx.find(within=w, automationId=CONTENT_ID, depth=10, timeout=wait)


def open_uri(ctx, uri, *, rect=None, wait=LAUNCH_WAIT, marker=None, root_id=CONTENT_ID):
    """Open a Settings page by its ms-settings: deep link and wait until ready."""
    target = normalize_uri(uri)
    ctx.powershell(f"Start-Process '{target}'")
    w = window(ctx, wait=wait)
    place(ctx, rect=rect, win=w)
    c = ctx.find(within=w, automationId=root_id, depth=10, timeout=wait) if root_id else w
    if marker:
        ctx.find(within=w, name=marker, depth=12, timeout=wait)
    time.sleep(SETTLE)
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


def _walk_descendants(el, com_error=None, max_depth=10):
    """Breadth-first yield of UIA descendants up to max_depth."""
    catch = (com_error, AttributeError) if com_error is not None else (AttributeError,)
    level = [el]
    for _ in range(max_depth):
        nxt = []
        for cur in level:
            try:
                kids = cur.children()
            except catch:
                kids = []
            for k in kids:
                yield k
                nxt.append(k)
        level = nxt
        if not level:
            break


def _try_scroll_percent(scroll_el, vertical_pct, com_error=None):
    """Scroll a ScrollViewer via UIA ScrollPattern if available; return True if scrolled."""
    catch = (com_error, AttributeError, ImportError) if com_error is not None else (AttributeError, ImportError)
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
    except catch:
        return False


def expand_all_expanders(ctx, root, *, max_passes=MAX_EXPAND_PASSES, max_expanders=MAX_EXPANDERS):
    """Expand every collapsed ExpanderToggleButton inside root, bounded against loops."""
    com_error = getattr(getattr(ctx, "live", None), "COMError", None)
    catch = (com_error, AttributeError, ImportError) if com_error is not None else (AttributeError, ImportError)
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
            except catch:
                continue
        if not changed:
            break
    return expanded


def scroll_to_end(ctx, scroll_el, *, expand=True, steps=8):
    """Scroll a Settings page from top to bottom to realize cards and optionally expand expanders."""
    com_error = getattr(getattr(ctx, "live", None), "COMError", None)
    if expand:
        expand_all_expanders(ctx, scroll_el)
    step_count = max(1, min(int(steps), MAX_SCROLL_STEPS))
    for i in range(1, step_count + 1):
        pct = min(100.0, (100.0 * i) / step_count)
        if not _try_scroll_percent(scroll_el, pct, com_error=com_error):
            break
        time.sleep(SCROLL_SETTLE)
        if expand:
            expand_all_expanders(ctx, scroll_el)
    _try_scroll_percent(scroll_el, 0.0, com_error=com_error)
    time.sleep(SCROLL_SETTLE)


def select_combo_option(ctx, combo_el, option_name, *, wait=8):
    """Open a ComboBox and select the named ListItem (for conditional forms like Manual IP or Custom colour)."""
    com_error = getattr(getattr(ctx, "live", None), "COMError", None)
    catch = (com_error, AttributeError, ImportError) if com_error is not None else (AttributeError, ImportError)
    ctx.expand_only(combo_el)
    time.sleep(EXPAND_SETTLE)
    opt = ctx.find(within=combo_el, controlType="ListItem", name=option_name, depth=6, timeout=wait)
    try:
        pat = opt.el.GetCurrentPattern(SELECTION_ITEM_PATTERN)
        if pat:
            import comtypes.gen.UIAutomationClient as UIA
            pat.QueryInterface(UIA.IUIAutomationSelectionItemPattern).Select()
            time.sleep(SETTLE)
            return opt
    except catch:
        pass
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


def page_scene(slug, label, uri, *, rect=None, marker=None, expand_expanders=True, expand_combos=False,
               kind="page", settle_extra=0, root_id=CONTENT_ID, after_open=None, before_close=None, root_fn=None):
    """Build a capture_core scene dict for one Settings page."""
    state = {}

    def _open(ctx):
        w, c = open_uri(ctx, uri, rect=rect, marker=marker, root_id=root_id)
        if settle_extra > 0:
            time.sleep(settle_extra)
        if expand_expanders:
            scroll_to_end(ctx, c, expand=True)
        state["window"] = w
        state["content"] = c
        if after_open is not None:
            after_open(ctx, w, c)

    def _root(ctx):
        if root_fn is not None:
            return root_fn(ctx, state)
        return state.get("content") or content(ctx)

    def _close(ctx):
        try:
            if before_close is not None:
                before_close(ctx, state)
        finally:
            state.clear()
            close(ctx)

    return dict(
        slug=slug,
        label=label,
        kind=kind,
        open=_open,
        root=_root,
        close=_close,
        expand=expand_combos,
    )
