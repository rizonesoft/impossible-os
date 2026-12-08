"""Surface module: Windows 11 Settings window frame, Home, search and narrow layout.

Owner: todo/08-graphics-ui/TODO-17-win11-parity-inventory.md section 10 (Settings
Frame and Home). Writes docs/design/inventory/settings/frame.json:

    python3 scripts/inventory/capture.py --surface settings --file frame --module settings-frame
"""
import time

import capture_core as core
import settings_page as sp

SURFACE = "settings"
HOSTS = sp.HOSTS
LABELS = list(sp.LABELS) + [
    ({"automationId": "SettingsCommandSearchBox"}, "Search box"),
    ({"automationId": "CommandSearchTextBox"}, "Find a setting"),
    ({"automationId": "PermanentNavigationView"}, "Navigation pane"),
    ({"automationId": "PermanentNavigationViewBreadcrumbBar"}, "Breadcrumb"),
    ({"automationId": "SuggestionsList"}, "Search suggestions"),
    ({"automationId": "QueryButton"}, "Search"),
]
VALUES = list(sp.VALUES) + [
    {"automationId": "HomePage_Header_DeviceName"},
    {"automationId": "HomePage_DeviceCard_Title"},
]
IDENTITY = list(sp.IDENTITY) + [
    ({"automationId": "SuggestionsList"}, "suggestions"),
    ({"automationId": "SystemSettings_Personalize_Theme_Gallery_CapAtSix_GridView"}, "theme-gallery"),
    ({"automationId": "SystemSettings_Home_RecommendedSettings_EntryList_ItemsControl"}, "recommended"),
]
ENVIRONMENT_LISTS = [
    {"automationId": "SystemSettings_Home_RecommendedSettings_EntryList_ItemsControl"},
    {"automationId": "SystemSettings_Home_RecommendedSettings_ListView"},
]

NARROW_RECT = (240, 100, 720, 820)
COLLAPSE_LO = 640
COLLAPSE_HI = 1200

_m = {}


def _type_search(ctx, win, text):
    """Focus the Settings search box, clear it, and type `text`."""
    box = ctx.find(within=win, automationId="CommandSearchTextBox", depth=8, timeout=15)
    x, y, w, h = box.bounds
    ctx.click_at(x + w // 2, y + h // 2)
    time.sleep(0.4)
    ctx.keys("ctrl+a")
    time.sleep(0.2)
    ctx.keys("backspace")
    time.sleep(0.2)
    for ch in text:
        ctx.keys(ch)
        time.sleep(0.08)
    time.sleep(sp.SETTLE)
    return box


def _pane_state(ctx, win):
    """Return 'open' when the inline nav pane is visible, 'collapsed' when the toggle button is visible, else raise."""
    com_err = getattr(getattr(ctx, "live", None), "COMError", None)
    nav_open = False
    toggle_shown = False
    for el in sp._walk_descendants(win, com_error=com_err, max_depth=12):
        if el.control_type == "ListItem" and el.name == "System" and not el.offscreen and el.bounds[2] > 60:
            nav_open = True
        if el.automation_id == sp.NAV_TOGGLE_ID and not el.offscreen and el.bounds[2] > 0:
            toggle_shown = True
    if nav_open and not toggle_shown:
        return "open"
    if toggle_shown and not nav_open:
        return "collapsed"
    if nav_open:
        return "open"
    raise core.Incomplete("could not determine whether Settings navigation pane is open or collapsed")


def _measure_collapse_width(ctx, win):
    """Binary-search to adjacent pixels the exact actual window width where the nav pane collapses."""
    w_hi = sp.place(ctx, rect=(100, 80, COLLAPSE_HI, 820), win=win)
    if _pane_state(ctx, w_hi) != "open":
        raise core.Incomplete(f"navigation pane was not open at upper bound {w_hi.bounds[2]} px")
    w_lo = sp.place(ctx, rect=(100, 80, COLLAPSE_LO, 820), win=w_hi)
    if _pane_state(ctx, w_lo) != "collapsed":
        raise core.Incomplete(f"navigation pane was not collapsed at lower bound {w_lo.bounds[2]} px")

    lo_req, hi_req = COLLAPSE_LO, COLLAPSE_HI
    lo_actual = w_lo.bounds[2]
    cur = w_lo
    while hi_req - lo_req > 1:
        mid = (lo_req + hi_req) // 2
        cur = sp.place(ctx, rect=(100, 80, mid, 820), win=cur)
        if _pane_state(ctx, cur) == "open":
            hi_req = mid
        else:
            lo_req = mid
            lo_actual = cur.bounds[2]
    return lo_actual


def _open_frame(ctx):
    w, _ = sp.open_uri(ctx, "ms-settings:home", root_id=None, allow_home=True)
    _m["frame_window"] = w


def _root_frame(ctx):
    return sp.window(ctx)


def _open_subpage_metrics(ctx):
    """Open Display maximized to measure the content area max width and breadcrumb."""
    w, c = sp.open_uri(ctx, "ms-settings:display", marker="Brightness & color")
    widths = []
    com_err = getattr(getattr(ctx, "live", None), "COMError", None)
    for el in sp._walk_descendants(c, com_error=com_err, max_depth=8):
        if el.class_name == "NamedContainerAutomationPeer" and 400 <= el.bounds[2] <= 1400:
            widths.append(el.bounds[2])
    if widths:
        _m["content_max_width"] = max(widths)


def _root_display(ctx):
    return sp.window(ctx)


def _open_search_suggestions(ctx):
    w, _ = sp.open_uri(ctx, "ms-settings:home", root_id=None, allow_home=True)
    _type_search(ctx, w, "display")
    _m["suggest_root"] = ctx.find(within=w, automationId="SuggestionsList", depth=12, timeout=10)


def _root_search_suggestions(ctx):
    return _m["suggest_root"]


def _open_search_results(ctx):
    """Open Settings search results by clicking 'Show all results' in the suggestion popup."""
    w, _ = sp.open_uri(ctx, "ms-settings:home", root_id=None, allow_home=True)
    _type_search(ctx, w, "display")
    sugg = ctx.find(within=w, automationId="SuggestionsList", depth=12, timeout=10)
    com_err = getattr(getattr(ctx, "live", None), "COMError", None)
    show_all = next(
        (el for el in sp._walk_descendants(sugg, com_error=com_err, max_depth=6)
         if el.name and "show all results" in el.name.lower()),
        None,
    )
    if show_all is not None:
        x, y, bw, bh = show_all.bounds
        ctx.click_at(x + bw // 2, y + bh // 2)
    else:
        ctx.keys("enter")
    time.sleep(sp.SETTLE)
    _m["results_root"] = sp.content(ctx, win=sp.window(ctx))


def _root_search_results(ctx):
    return sp.content(ctx)


def _open_search_empty(ctx):
    w, _ = sp.open_uri(ctx, "ms-settings:home", root_id=None, allow_home=True)
    _type_search(ctx, w, "zxqvnonexistent")


def _root_search_empty(ctx):
    return sp.window(ctx)


def _open_narrow(ctx):
    w, _ = sp.open_uri(ctx, "ms-settings:display", marker="Brightness & color")
    _m["collapse_width"] = _measure_collapse_width(ctx, w)
    w_narrow = sp.place(ctx, rect=NARROW_RECT, win=w)
    if _pane_state(ctx, w_narrow) != "collapsed":
        raise core.Incomplete("narrow scene did not collapse navigation pane")


def _root_narrow(ctx):
    # Reacquire fresh window bounds after placement so the root and screenshot match NARROW_RECT.
    return sp.window(ctx)


def _close_any(ctx):
    sp.close(ctx)


SCENES = [
    dict(slug="frame", label="Settings frame and Home", kind="surface", open=_open_frame,
         root=_root_frame, close=_close_any, expand=False),
    dict(slug="subpage-frame", label="Settings sub-page frame (Display)", kind="state", open=_open_subpage_metrics,
         root=_root_display, close=_close_any, expand=False),
    dict(slug="search-suggestions", label="Settings search suggestions", kind="state", open=_open_search_suggestions,
         root=_root_search_suggestions, close=_close_any, expand=False),
    dict(slug="search-results", label="Settings search results", kind="state", open=_open_search_results,
         root=_root_search_results, close=_close_any, expand=False),
    dict(slug="search-no-results", label="Settings search no results", kind="state", open=_open_search_empty,
         root=_root_search_empty, close=_close_any, expand=False),
    dict(slug="narrow", label="Settings narrow layout", kind="state", open=_open_narrow,
         root=_root_narrow, close=_close_any, expand=False),
]


def METRICS(records):
    out = []
    if "content_max_width" in _m:
        out.append({
            "id": "frame.content-max-width",
            "parent": "frame",
            "kind": "metric",
            "label": "Content area maximum width",
            "order": 900,
            "measure": {"value": int(_m["content_max_width"]), "unit": "px", "scaling": "scales"},
            "behaviour": "Maximum width of a settings card column inside ItemsControlScrollViewer on a maximized 1920x1080 window.",
        })
    if "collapse_width" in _m:
        out.append({
            "id": "narrow.nav-collapse-width",
            "parent": "narrow",
            "kind": "metric",
            "label": "Navigation pane collapse width",
            "order": 901,
            "measure": {"value": int(_m["collapse_width"]), "unit": "px", "scaling": "scales"},
            "behaviour": "Exact actual window width (binary-searched to adjacent pixels) at or below which the left navigation pane collapses into the Open Navigation button and content reflows to full window width.",
        })
    return out


HAND = [
    # Page template controls and card-ending control forms for Settings Frame and Home.
    {
        "id": "frame.templates",
        "parent": "frame",
        "kind": "group",
        "label": "Page templates",
        "order": 910,
        "behaviour": "Shared Settings page layout templates used across every category and sub-page.",
    },
    {
        "id": "frame.templates.settings-card",
        "parent": "frame.templates",
        "kind": "control",
        "label": "Settings card",
        "order": 0,
        "behaviour": "Single-row rounded card with leading icon, title, optional description slot below the title, and right-aligned action control.",
    },
    {
        "id": "frame.templates.expander-card",
        "parent": "frame.templates",
        "kind": "control",
        "label": "Expander card",
        "order": 1,
        "behaviour": "Settings card with a trailing chevron button (ExpanderToggleButton) that expands stacked child setting rows below it.",
    },
    {
        "id": "frame.templates.group-heading",
        "parent": "frame.templates",
        "kind": "control",
        "label": "Group heading",
        "order": 2,
        "behaviour": "Body-strong section title placed above a contiguous stack of related settings cards.",
    },
    {
        "id": "frame.templates.footer-links",
        "parent": "frame.templates",
        "kind": "control",
        "label": "Page footer link list",
        "order": 3,
        "behaviour": "Stacked hyperlink list at the foot of a page for help, feedback, and auxiliary tools.",
    },
    {
        "id": "frame.templates.related-settings",
        "parent": "frame.templates",
        "kind": "control",
        "label": "Related settings block",
        "order": 4,
        "behaviour": "Group of navigation cards at the lower part of a page linking to related Settings pages or classic Control Panel dialogs.",
    },
    {
        "id": "frame.card-forms",
        "parent": "frame",
        "kind": "group",
        "label": "Card ending control forms",
        "order": 911,
        "behaviour": "Every interactive control form that can occupy the trailing slot of a Settings card or appear above a group.",
    },
    {
        "id": "frame.card-forms.toggle",
        "parent": "frame.card-forms",
        "kind": "control",
        "label": "Toggle switch with On or Off word",
        "order": 0,
        "controlType": "button",
        "behaviour": "Boolean switch at the right edge of a card paired with its On or Off status word to the left of the thumb.",
    },
    {
        "id": "frame.card-forms.combo-box",
        "parent": "frame.card-forms",
        "kind": "control",
        "label": "Combo box",
        "order": 1,
        "controlType": "combobox",
        "behaviour": "Drop-down list at the right edge of a card choosing one value from a fixed or enumerated list.",
    },
    {
        "id": "frame.card-forms.button",
        "parent": "frame.card-forms",
        "kind": "control",
        "label": "Action button",
        "order": 2,
        "controlType": "button",
        "behaviour": "Push button at the right edge of a card that triggers an immediate action or opens a modal dialog.",
    },
    {
        "id": "frame.card-forms.chevron",
        "parent": "frame.card-forms",
        "kind": "control",
        "label": "Chevron to sub-page",
        "order": 3,
        "controlType": "button",
        "behaviour": "Right-pointing chevron marking a clickable card that navigates deeper into a sub-page and pushes onto the breadcrumb.",
    },
    {
        "id": "frame.card-forms.slider",
        "parent": "frame.card-forms",
        "kind": "control",
        "label": "Slider",
        "order": 4,
        "controlType": "slider",
        "behaviour": "Horizontal range slider with value tooltip for continuous settings such as brightness, volume, or pointer speed.",
    },
    {
        "id": "frame.card-forms.radio-list",
        "parent": "frame.card-forms",
        "kind": "control",
        "label": "Radio list",
        "order": 5,
        "controlType": "radiobutton",
        "behaviour": "Mutually exclusive vertical radio button group inside an expanded card or sub-page.",
    },
    {
        "id": "frame.card-forms.link",
        "parent": "frame.card-forms",
        "kind": "control",
        "label": "Hyperlink",
        "order": 6,
        "controlType": "hyperlink",
        "behaviour": "Inline or footer hyperlink navigating to another Settings page, classic dialog, or external resource.",
    },
    {
        "id": "frame.card-forms.info-bar",
        "parent": "frame.card-forms",
        "kind": "control",
        "label": "Info bar above a group",
        "order": 7,
        "controlType": "group",
        "behaviour": "Full-width status or warning banner rendered above a settings group when a policy, restart, or prerequisite applies.",
    },
    {
        "id": "frame.deep-link",
        "parent": "frame",
        "kind": "gesture",
        "label": "Deep-link navigation and back history",
        "order": 912,
        "behaviour": "Launching an ms-settings:<page> URI opens Settings directly on that page with its category highlighted in the navigation pane and full breadcrumb trail; the Back button and Alt+Left walk back through visited pages in session history and disable at the initial entry.",
    },
]
