#!/usr/bin/env python3
"""Host unit tests for settings_page.py and scoped --baseline-pages checking.

Owner: todo/08-graphics-ui/TODO-17-win11-parity-inventory.md section 10.
Runs on Linux without Windows or the reference VM.
"""
import importlib.util
import json
import pathlib
import sys
import tempfile
import unittest

REPO = pathlib.Path(__file__).resolve().parents[3]
INVENTORY_DIR = REPO / "scripts" / "inventory"
SHARED_DIR = INVENTORY_DIR / "surfaces" / "shared"
SCHEMA_PATH = REPO / "docs" / "design" / "inventory" / "schema.json"
SETTINGS_BASELINE = REPO / "docs" / "design" / "inventory" / "settings" / "baseline.json"

sys.path.insert(0, str(INVENTORY_DIR))
sys.path.insert(0, str(SHARED_DIR))


def _load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    sys.modules[name] = mod
    spec.loader.exec_module(mod)
    return mod


check_inv = _load("check_inventory", INVENTORY_DIR / "check-inventory.py")
settings_page = _load("settings_page", SHARED_DIR / "settings_page.py")


class TestSettingsPageHelpers(unittest.TestCase):
    def test_normalize_uri_accepts_valid_forms(self):
        self.assertEqual(settings_page.normalize_uri("display"), "ms-settings:display")
        self.assertEqual(settings_page.normalize_uri("ms-settings:display"), "ms-settings:display")
        self.assertEqual(settings_page.normalize_uri("ms-settings:network-proxy"), "ms-settings:network-proxy")
        self.assertEqual(settings_page.normalize_uri("ms-settings:"), "ms-settings:")
        self.assertEqual(settings_page.normalize_uri("  ms-settings:home  "), "ms-settings:home")

    def test_normalize_uri_rejects_invalid_and_injection(self):
        for bad in ("", "   ", "display; calc", "ms-settings:foo'bar", "ms-settings:a/b", "ms-settings:a b"):
            with self.subTest(uri=bad):
                with self.assertRaises(ValueError):
                    settings_page.normalize_uri(bad)

    def test_section10_pages_are_disjoint_and_present_in_baseline(self):
        all_pages = settings_page.section10_pages()
        self.assertEqual(len(all_pages), len(set(all_pages)), "duplicate page ID across Section 10 groups")
        self.assertGreater(len(all_pages), 40)

        baseline_pages = set()
        with SETTINGS_BASELINE.open(encoding="utf-8") as fh:
            for idx, line in enumerate(fh):
                if idx == 0:
                    continue
                row = json.loads(line)
                baseline_pages.update(row.get("pages") or [])
        missing = sorted(set(all_pages) - baseline_pages)
        self.assertEqual(missing, [], f"Section 10 pages not in settings/baseline.json: {missing}")

    def test_page_scene_contract(self):
        scene = settings_page.page_scene("display", "Display", "display", count=True)
        self.assertEqual(scene["slug"], "display")
        self.assertEqual(scene["label"], "Display")
        self.assertEqual(scene["kind"], "page")
        self.assertTrue(scene["count"])
        self.assertTrue(callable(scene["open"]))
        self.assertTrue(callable(scene["root"]))
        self.assertTrue(callable(scene["close"]))
        self.assertFalse(scene["expand"])

    def test_stateful_walker_rejects_home_redirect_and_com_failure(self):
        core = settings_page.core

        class FakeCOMError(RuntimeError):
            pass

        class FakeEl:
            def __init__(self, *, name="", aid="", cls="", ct="Group", bounds=(0, 0, 100, 40),
                         offscreen=False, enabled=True, kids=(), fail_children=False):
                self.name = name
                self.automation_id = aid
                self.class_name = cls
                self.control_type = ct
                self.bounds = bounds
                self.offscreen = offscreen
                self.enabled = enabled
                self._kids = list(kids)
                self._fail = fail_children
                self.el = type("Raw", (), {"CurrentNativeWindowHandle": 42})()

            def children(self):
                if self._fail:
                    raise FakeCOMError("provider disconnected")
                return list(self._kids)

        # 1. _walk_descendants must raise core.Incomplete on COMError, never return empty.
        broken = FakeEl(name="Root", fail_children=True)
        with self.assertRaises(core.Incomplete):
            list(settings_page._walk_descendants(broken, com_error=FakeCOMError))

        # 2. _has_home_redirect detects Home-exclusive controls (not Personalization's shared theme gallery).
        home_win = FakeEl(name="Settings", kids=[
            FakeEl(aid="SystemSettings_Home_RecommendedSettings_EntryList_ItemsControl", bounds=(0, 0, 200, 120)),
        ])
        self.assertTrue(settings_page._has_home_redirect(home_win, com_error=FakeCOMError))

        pers_win = FakeEl(name="Settings", kids=[
            FakeEl(aid="SystemSettings_Personalize_Theme_Gallery_CapAtSix_GridView", bounds=(0, 0, 200, 120)),
        ])
        self.assertFalse(settings_page._has_home_redirect(pers_win, com_error=FakeCOMError))

        # 3. select_combo_option refuses a disabled ComboBox instead of silently succeeding.
        disabled_combo = FakeEl(name="Choose your mode", ct="ComboBox", enabled=False)
        with self.assertRaises(core.Incomplete):
            settings_page.select_combo_option(object(), disabled_combo, "Custom")

        # 4. open_uri rejects a Home redirect for a non-Home URI and reacquires post-place window.
        class FakeCtx:
            live = type("Live", (), {"COMError": FakeCOMError})()

            def __init__(self, wins):
                self._wins = list(wins)
                self.calls = 0

            def powershell(self, _cmd):
                return ""

            def click_at(self, _x, _y):
                pass

            def find_window(self, **_kw):
                idx = min(self.calls, len(self._wins) - 1)
                self.calls += 1
                return self._wins[idx]

            def find(self, within=None, **_kw):
                return within

        orig_user32 = settings_page.user32
        orig_sleep = settings_page.time.sleep
        try:
            settings_page.user32 = type(
                "U32", (),
                {"ShowWindow": staticmethod(lambda *a: True),
                 "SetWindowPos": staticmethod(lambda *a: True),
                 "SetForegroundWindow": staticmethod(lambda *a: True),
                 "PostMessageW": staticmethod(lambda *a: True)},
            )()
            settings_page.time.sleep = lambda _s: None

            # Home redirect raises core.Incomplete
            ctx_redir = FakeCtx([home_win, home_win])
            with self.assertRaises(core.Incomplete):
                settings_page.open_uri(ctx_redir, "ms-settings:network-ethernet", root_id=None)

            # Successful navigation reacquires post-place bounds
            stale = FakeEl(name="Settings", bounds=(0, 0, 1920, 1080), kids=[FakeEl(name="Display")])
            resized = FakeEl(name="Settings", bounds=(240, 100, 720, 820), kids=[FakeEl(name="Display")])
            ctx_ok = FakeCtx([stale, resized, resized])
            w_out, _ = settings_page.open_uri(ctx_ok, "ms-settings:display", rect=(240, 100, 720, 820), root_id=None)
            self.assertEqual(w_out.bounds, (240, 100, 720, 820))

            # 5. Full page_scene lifecycle: open -> combo collection -> root -> close;
            #    plus failing ComboBox read propagates core.Incomplete and still presses esc.
            keys_sent = []
            closed_windows = []

            class SceneCtx(FakeCtx):
                def expand_only(self, _el):
                    pass

                def keys(self, k):
                    keys_sent.append(k)

                def gone(self, **_kw):
                    closed_windows.append(True)

            good_combo = FakeEl(
                name="Repeat style",
                aid="RepeatCombo",
                ct="ComboBox",
                kids=[FakeEl(name="Daily", ct="ListItem"), FakeEl(name="Weekly", ct="ListItem")],
            )
            page_win = FakeEl(name="Settings", bounds=(0, 0, 1920, 1032), kids=[good_combo])
            combos = {}
            sc = settings_page.page_scene("notif", "Notifications", "notifications", root_id=None, combos_out=combos)
            ctx_sc = SceneCtx([page_win])
            sc["open"](ctx_sc)
            self.assertEqual(combos["notif"], [("RepeatCombo", "Repeat style", ["Daily", "Weekly"])])
            self.assertEqual(sc["root"](ctx_sc).bounds, (0, 0, 1920, 1032))
            self.assertIn("esc", keys_sent)
            sc["close"](ctx_sc)
            self.assertTrue(closed_windows)

            # Failing ComboBox read raises core.Incomplete AND cleans up with esc.
            keys_sent.clear()
            bad_combo = FakeEl(name="Broken combo", aid="BrokenCombo", ct="ComboBox", fail_children=True)
            bad_win = FakeEl(name="Settings", kids=[bad_combo])
            with self.assertRaises(core.Incomplete):
                settings_page.read_enabled_combo_choices(SceneCtx([bad_win]), bad_win)
            self.assertIn("esc", keys_sent)

            # 6. Intermediate scroll viewport: a ComboBox visible ONLY at pct==50 survives scroll_to_end.
            scroll_pct = {"v": 0.0}
            mid_combo = FakeEl(
                name="Mid-page option",
                aid="MidCombo",
                ct="ComboBox",
                kids=[FakeEl(name="Alpha", ct="ListItem"), FakeEl(name="Beta", ct="ListItem")],
            )

            class ScrollEl(FakeEl):
                def children(self):
                    return [mid_combo] if 40.0 <= scroll_pct["v"] <= 60.0 else []

            scroll_root = ScrollEl(name="Content")
            orig_scroll = settings_page._try_scroll_percent
            try:
                def fake_scroll(_el, pct, com_error=None):
                    scroll_pct["v"] = float(pct)
                    return True

                settings_page._try_scroll_percent = fake_scroll
                collected = settings_page.scroll_to_end(
                    SceneCtx([scroll_root]),
                    scroll_root,
                    expand=False,
                    steps=4,
                    return_to_top=True,
                    collect_combos=True,
                )
            finally:
                settings_page._try_scroll_percent = orig_scroll
            self.assertEqual(scroll_pct["v"], 0.0)
            self.assertEqual(collected, [("MidCombo", "Mid-page option", ["Alpha", "Beta"])])
            # Verify record production retains MidCombo and attaches Alpha & Beta even when MidCombo is absent from top viewport.
            top_only_records = [{"id": "win11.settings.tall-page", "kind": "page", "label": "Tall", "itemCount": 0}]
            emitted = settings_page.combo_choice_records(top_only_records, {"tall-page": collected})
            self.assertEqual([r["id"] for r in emitted], [
                "tall-page.midcombo",
                "tall-page.midcombo.choice-alpha",
                "tall-page.midcombo.choice-beta",
            ])
            self.assertEqual(emitted[0]["controlType"], "combobox")
            self.assertEqual(top_only_records[0]["itemCount"], 1)

            # 7. capture-ui.mask_rgb redacts the target rectangle and leaves outside pixels untouched.
            cap_ui = _load("capture_ui_test", INVENTORY_DIR / "capture-ui.py")
            raw_rgb = bytes([10, 20, 30] * (4 * 4))
            masked = cap_ui.mask_rgb(raw_rgb, 4, 4, [(1, 1, 2, 2)], colour=(243, 243, 243))
            self.assertEqual(masked[0:3], bytes([10, 20, 30]))
            self.assertEqual(masked[(1 * 4 + 1) * 3:(1 * 4 + 1) * 3 + 3], bytes([243, 243, 243]))
            self.assertEqual(masked[(2 * 4 + 2) * 3:(2 * 4 + 2) * 3 + 3], bytes([243, 243, 243]))
            self.assertEqual(masked[(3 * 4 + 3) * 3:(3 * 4 + 3) * 3 + 3], bytes([10, 20, 30]))

            # 8. find_mask_boxes masks only the left text strip of RenamePC_EntityItem, leaving Rename button intact.
            rename_card = FakeEl(
                aid="SystemSettings_PCSystem_RenamePC_EntityItem",
                bounds=(285, 213, 1000, 69),
            )
            sqmid = FakeEl(aid="SystemSettings_PCSystem_SQMID_ValueTextBlock", bounds=(400, 350, 260, 19))
            about_root = FakeEl(name="About", kids=[rename_card, sqmid])
            boxes = settings_page.find_mask_boxes(SceneCtx([about_root]), about_root)
            self.assertEqual(boxes, [(285, 213, 360, 34), (400, 350, 260, 19)])

            # 9. Delayed two-page navigation via after_open must wait for dest_marker before scanning,
            # never bleed parent ComboBoxes onto the destination subpage, and raise core.Incomplete on timeout.
            parent_combo = FakeEl(
                name="Scale",
                aid="SystemSettings_Display_Scaling_ItemSizeOverride_ComboBox",
                ct="ComboBox",
                kids=[FakeEl(name="100% (Recommended)", ct="ListItem")],
            )
            child_combo = FakeEl(
                name="Choose a refresh rate",
                aid="SystemSettings_Display_RefreshRate_ComboBox",
                ct="ComboBox",
                kids=[FakeEl(name="60 Hz", ct="ListItem")],
            )
            parent_content = FakeEl(name="Display", aid=settings_page.CONTENT_ID, kids=[parent_combo])
            child_content = FakeEl(
                name="Advanced display",
                aid=settings_page.CONTENT_ID,
                kids=[FakeEl(name="Display information", ct="Group"), child_combo],
            )
            page_state = {"cur": parent_content, "clicked": False, "polls": 0}

            class DelayedNavCtx(SceneCtx):
                def find(self, within=None, **kw):
                    if kw.get("name") == "Display information":
                        # Parent stays queryable until the destination marker appears.
                        if not page_state["clicked"]:
                            raise core.Incomplete("dest_marker not present before click")
                        page_state["polls"] += 1
                        if page_state["polls"] < 2:
                            # Simulate Settings still transitioning, then landing on the subpage.
                            page_state["cur"] = child_content
                        return FakeEl(name="Display information", ct="Group")
                    if kw.get("name") == "Never appears":
                        raise core.Incomplete("transition timed out waiting for destination marker")
                    return page_state["cur"]

                def find_window(self, **_kw):
                    return page_state["cur"]

            combos_nav = {}

            def _delayed_nav(_ctx, _w, _c):
                # Do NOT switch page_state["cur"] synchronously; parent remains queryable until dest_marker poll.
                page_state["clicked"] = True

            nav_scene = settings_page.page_scene(
                "system-1-display-advanced",
                "Advanced display",
                "ms-settings:display",
                dest_marker="Display information",
                after_open=_delayed_nav,
                root_fn=lambda _ctx, _s: page_state["cur"],
                combos_out=combos_nav,
            )
            nav_scene["open"](DelayedNavCtx([parent_content]))
            self.assertGreaterEqual(page_state["polls"], 1)
            self.assertEqual(
                combos_nav["system-1-display-advanced"],
                [("SystemSettings_Display_RefreshRate_ComboBox", "Choose a refresh rate", ["60 Hz"])],
            )
            dest_records = [{"id": "win11.settings.system-1-display-advanced", "kind": "page", "label": "Advanced display", "itemCount": 0}]
            emitted_dest = settings_page.combo_choice_records(dest_records, combos_nav)
            self.assertFalse(any("scaling" in r["id"] for r in emitted_dest))
            self.assertEqual(dest_records[0]["itemCount"], 1)

            # Transition timeout when dest_marker never appears must raise core.Incomplete.
            page_state.update({"cur": parent_content, "clicked": False, "polls": 0})
            timeout_combos = {}
            timeout_scene = settings_page.page_scene(
                "system-1-display-advanced",
                "Advanced display",
                "ms-settings:display",
                dest_marker="Never appears",
                after_open=_delayed_nav,
                root_fn=lambda _ctx, _s: page_state["cur"],
                combos_out=timeout_combos,
            )
            with self.assertRaises(core.Incomplete):
                timeout_scene["open"](DelayedNavCtx([parent_content]))
            self.assertEqual(timeout_combos, {})

            # 10. skip_subtrees prunes ENVIRONMENT_LISTS containers so per-app ComboBoxes are never collected.
            env_list = FakeEl(
                name="Custom settings for applications",
                aid="SystemSettings_AdvancedGraphics_AppList_ListView",
                ct="List",
                kids=[
                    FakeEl(
                        name="GPU preference",
                        aid="SystemSettings_AdvancedGraphics_AppList2_Item_GpuPreferenceComboBox",
                        ct="ComboBox",
                        kids=[FakeEl(name="Power Saving (Microsoft Basic Render Driver)", ct="ListItem")],
                    )
                ],
            )
            filter_combo = FakeEl(
                name="Filter by:",
                aid="FilterByCombo",
                ct="ComboBox",
                kids=[FakeEl(name="All apps", ct="ListItem")],
            )
            gfx_root = FakeEl(name="Graphics", kids=[filter_combo, env_list])
            gfx_combos = settings_page.read_enabled_combo_choices(
                SceneCtx([gfx_root]),
                gfx_root,
                skip_subtrees=[{"automationId": "SystemSettings_AdvancedGraphics_AppList_ListView"}],
            )
            self.assertEqual(gfx_combos, [("FilterByCombo", "Filter by:", ["All apps"])])

            # 11. ENVIRONMENT_LISTS on hardware device ComboBoxes suppresses arbitrary device children while keeping controlType='combobox'.
            core_mod = _load("capture_core_env_combo", INVENTORY_DIR / "capture_core.py")
            tree = {
                "name": "Sound",
                "controlType": "Pane",
                "automationId": "ItemsControlScrollViewer",
                "bounds": [0, 0, 800, 600],
                "children": [
                    {
                        "name": "Output device",
                        "controlType": "ComboBox",
                        "automationId": "SystemSettings_Audio_OutputList_ComboBox",
                        "bounds": [10, 10, 240, 32],
                        "children": [
                            {"name": "Speakers (Realtek High Definition Audio)", "controlType": "ListItem", "bounds": [10, 10, 200, 24]},
                        ],
                    },
                    {
                        "name": "Select a display to view or change its settings",
                        "controlType": "ComboBox",
                        "automationId": "SystemSettings_Display_AdvancedDisplaySettingsTargetSelectionAllTargets_ComboBox",
                        "bounds": [10, 60, 240, 32],
                        "children": [
                            {"name": "Display 2: Dell U2720Q", "controlType": "ListItem", "bounds": [10, 60, 200, 24]},
                        ],
                    },
                ],
            }
            env_specs = [
                {"automationId": "SystemSettings_Audio_OutputList_ComboBox"},
                {"automationId": "SystemSettings_Display_AdvancedDisplaySettingsTargetSelectionAllTargets_ComboBox"},
            ]
            cap = core_mod.walk(
                core_mod.FixtureElement(tree),
                surface="settings",
                build="26300.9974",
                profile="fhd-100",
                session="console",
                root_slug="system-1-sound",
                root_label="Sound",
                root_kind="page",
                environment_lists=env_specs,
                expand=False,
            )
            self.assertNotIn("realtek", json.dumps(cap.records).lower())
            self.assertNotIn("dell", json.dumps(cap.records).lower())
            combos_out = [r for r in cap.records if r.get("uiaId") in {
                "SystemSettings_Audio_OutputList_ComboBox",
                "SystemSettings_Display_AdvancedDisplaySettingsTargetSelectionAllTargets_ComboBox",
            }]
            self.assertEqual([r["controlType"] for r in combos_out], ["combobox", "combobox"])
            dumped = core_mod.dump(core_mod.FixtureElement(tree), environment_lists=env_specs, expand=False)
            self.assertNotIn("realtek", json.dumps(dumped).lower())
            self.assertNotIn("dell", json.dumps(dumped).lower())

            # 12. Advanced display monitor and adapter names must produce identical IDs and labels across different hardware.
            sys1_mod = _load("test_sys1_adv_display", INVENTORY_DIR / "surfaces" / "settings-system-1.py")

            def _adv_tree(monitor_name, adapter_text):
                return {
                    "name": "Advanced display",
                    "controlType": "Pane",
                    "automationId": "ItemsControlScrollViewer",
                    "bounds": [0, 0, 1200, 600],
                    "children": [
                        {
                            "name": "Display information",
                            "controlType": "Group",
                            "className": "NamedContainerAutomationPeer",
                            "bounds": [20, 20, 900, 300],
                            "children": [
                                {
                                    "name": monitor_name,
                                    "controlType": "Group",
                                    "className": "NamedContainerAutomationPeer",
                                    "bounds": [20, 40, 900, 260],
                                    "children": [
                                        {
                                            "name": adapter_text,
                                            "controlType": "Text",
                                            "className": "TextBlock",
                                            "bounds": [40, 50, 300, 20],
                                        },
                                        {
                                            "name": "Desktop mode",
                                            "controlType": "Text",
                                            "automationId": "SystemSettings_Display_AdvancedDisplaySettingsMonitorDetailsInfoAllTargets_DescriptionTextBlock",
                                            "className": "TextBlock",
                                            "bounds": [40, 80, 120, 20],
                                        },
                                        {
                                            "name": "Bit depth",
                                            "controlType": "Text",
                                            "automationId": "SystemSettings_Display_AdvancedDisplaySettingsMonitorDetailsInfoAllTargets_DescriptionTextBlock",
                                            "className": "TextBlock",
                                            "bounds": [40, 110, 120, 20],
                                        },
                                    ],
                                },
                            ],
                        },
                    ],
                }

            cap_a = core_mod.walk(
                core_mod.FixtureElement(_adv_tree("HyperVMonitor", "Display 1: Connected to Microsoft Hyper-V Video")),
                surface="settings",
                build="26300.9974",
                profile="fhd-100",
                session="console",
                root_slug="system-1-display-advanced",
                root_label="Advanced display",
                root_kind="page",
                identity=sys1_mod.ADV_DISPLAY_IDENTITY,
                values=sys1_mod.ADV_DISPLAY_VALUES,
                labels=sys1_mod.ADV_DISPLAY_LABELS,
                expand=False,
            )
            cap_b = core_mod.walk(
                core_mod.FixtureElement(_adv_tree("Dell U2720Q", "Display 2: Connected to NVIDIA GeForce RTX 4090")),
                surface="settings",
                build="26300.9974",
                profile="fhd-100",
                session="console",
                root_slug="system-1-display-advanced",
                root_label="Advanced display",
                root_kind="page",
                identity=sys1_mod.ADV_DISPLAY_IDENTITY,
                values=sys1_mod.ADV_DISPLAY_VALUES,
                labels=sys1_mod.ADV_DISPLAY_LABELS,
                expand=False,
            )
            self.assertEqual([r["id"] for r in cap_a.records], [r["id"] for r in cap_b.records])
            self.assertEqual([r["label"] for r in cap_a.records], [r["label"] for r in cap_b.records])
            self.assertNotIn("hyperv", json.dumps(cap_a.records).lower())
            self.assertNotIn("nvidia", json.dumps(cap_b.records).lower())
            self.assertIn(
                "win11.settings.system-1-display-advanced.display-information.selected-display.desktop-mode-label",
                [r["id"] for r in cap_a.records],
            )

            # 13. AutoPlay option_filter keeps invariant OS actions and excludes registered application handlers.
            dev_mod = _load("test_dev_autoplay", INVENTORY_DIR / "surfaces" / "settings-devices.py")
            autoplay_combo = FakeEl(
                name="Memory card",
                aid="SystemSettings_Autoplay_CameraStorageHandler_ComboBox",
                ct="ComboBox",
                kids=[
                    FakeEl(name="Play (Windows Media Player)", ct="ListItem"),
                    FakeEl(name="Play (VLC media player)", ct="ListItem"),
                    FakeEl(name="Take no action", ct="ListItem"),
                    FakeEl(name="Open folder to view files (File Explorer)", ct="ListItem"),
                    FakeEl(name="Ask me every time", ct="ListItem"),
                ],
            )
            autoplay_root = FakeEl(name="AutoPlay", kids=[autoplay_combo])
            autoplay_choices = settings_page.read_enabled_combo_choices(
                SceneCtx([autoplay_root]),
                autoplay_root,
                option_filter=dev_mod.filter_autoplay_option,
            )
            self.assertEqual(
                autoplay_choices,
                [(
                    "SystemSettings_Autoplay_CameraStorageHandler_ComboBox",
                    "Memory card",
                    ["Take no action", "Open folder to view files (File Explorer)", "Ask me every time"],
                )],
            )
            self.assertNotIn("vlc", json.dumps(autoplay_choices).lower())
            self.assertNotIn("media player", json.dumps(autoplay_choices).lower())

            # 14. Add a device destination transition must fail with core.Incomplete if the chooser stays visible.
            chooser_only = FakeEl(
                name="Add a device",
                cls="ApplicationFrameWindow",
                kids=[
                    FakeEl(
                        aid="DevicesFlowFrame",
                        kids=[
                            FakeEl(name="Add a device", aid="ChooseDeviceTypeHeading", ct="Text"),
                            FakeEl(name="Bluetooth", aid="BluetoothDevicesButton", ct="Button"),
                        ],
                    )
                ],
            )
            stuck_win = FakeEl(name="Settings", kids=[chooser_only])

            class StuckChooserCtx(SceneCtx):
                def find_window(self, **_kw):
                    return stuck_win

                def find(self, within=None, **kw):
                    if kw.get("className") == "ApplicationFrameWindow":
                        return chooser_only
                    if kw.get("automationId") == "BluetoothDevicesButton":
                        return FakeEl(name="Bluetooth", aid="BluetoothDevicesButton", ct="Button")
                    return chooser_only

            orig_open_dlg = dev_mod._open_add_device_dialog
            orig_dev_sleep = dev_mod.time.sleep
            dev_mod._open_add_device_dialog = lambda _ctx: dev_mod._dlg.__setitem__("win", chooser_only)
            dev_mod.time.sleep = lambda _s: None
            try:
                with self.assertRaises(dev_mod.core.Incomplete):
                    dev_mod._open_add_device_kind(StuckChooserCtx([stuck_win]), "BluetoothDevicesButton", timeout=0.05)
            finally:
                dev_mod._open_add_device_dialog = orig_open_dlg
                dev_mod.time.sleep = orig_dev_sleep

            # 15. Personalization > Fonts page frame produces identical IDs across different installed-font sets.
            pers_mod = _load("test_pers_fonts", INVENTORY_DIR / "surfaces" / "settings-personalization.py")

            def _fonts_tree(count_text, font_cards):
                return {
                    "name": "Fonts",
                    "controlType": "Pane",
                    "bounds": [0, 0, 1200, 800],
                    "children": [
                        {
                            "name": "Available fonts",
                            "controlType": "Group",
                            "className": "NamedContainerAutomationPeer",
                            "bounds": [20, 20, 900, 400],
                            "children": [
                                {
                                    "name": "Type here to search",
                                    "controlType": "Edit",
                                    "automationId": "SystemSettings_Personalize_Font_Family_List_Searcher_DisplayStringValue",
                                    "className": "TextBox",
                                    "bounds": [20, 40, 280, 32],
                                },
                                {
                                    "name": "Filter by:",
                                    "controlType": "ComboBox",
                                    "className": "ComboBox",
                                    "bounds": [320, 40, 200, 32],
                                },
                                {
                                    "name": count_text,
                                    "controlType": "Text",
                                    "className": "TextBlock",
                                    "bounds": [540, 46, 100, 20],
                                },
                                *[
                                    {"name": fc, "controlType": "Button", "className": "Button", "bounds": [20, 90 + i * 60, 200, 50]}
                                    for i, fc in enumerate(font_cards)
                                ],
                            ],
                        },
                    ],
                }

            fonts_a = core_mod.walk(
                core_mod.FixtureElement(_fonts_tree("74 fonts found", ["Arial, 5 font faces", "Bahnschrift, 15 font faces"])),
                surface="settings",
                build="26300.9974",
                profile="fhd-100",
                session="console",
                root_slug="personalization-fonts",
                root_label="Fonts",
                root_kind="page",
                identity=pers_mod.IDENTITY,
                values=pers_mod.VALUES,
                labels=pers_mod.LABELS,
                omit=pers_mod.FONTS_PAGE_OMIT,
                expand=False,
            )
            fonts_b = core_mod.walk(
                core_mod.FixtureElement(_fonts_tree("120 fonts found", ["Inter, 9 font faces", "MonoOne, 1 font face"])),
                surface="settings",
                build="26300.9974",
                profile="fhd-100",
                session="console",
                root_slug="personalization-fonts",
                root_label="Fonts",
                root_kind="page",
                identity=pers_mod.IDENTITY,
                values=pers_mod.VALUES,
                labels=pers_mod.LABELS,
                omit=pers_mod.FONTS_PAGE_OMIT,
                expand=False,
            )
            self.assertEqual([r["id"] for r in fonts_a.records], [r["id"] for r in fonts_b.records])
            self.assertEqual([r["label"] for r in fonts_a.records], [r["label"] for r in fonts_b.records])
            self.assertIn(
                "win11.settings.personalization-fonts.available-fonts.available-fonts-count",
                [r["id"] for r in fonts_a.records],
            )
            self.assertNotIn("arial", json.dumps(fonts_a.records).lower())
            self.assertNotIn("inter", json.dumps(fonts_b.records).lower())

            # 16. Disks & volumes excludes SystemSettings_Storage_Disks_Collection_ListView rows across disk models.
            def _disks_tree(disk_label, model_name):
                return {
                    "name": "Disks & volumes",
                    "controlType": "Pane",
                    "automationId": "ItemsControlScrollViewer",
                    "bounds": [0, 0, 1200, 800],
                    "children": [
                        {
                            "name": "Disks",
                            "controlType": "List",
                            "automationId": "SystemSettings_Storage_Disks_Collection_ListView",
                            "bounds": [20, 40, 900, 300],
                            "children": [
                                {"name": f"{disk_label} ({model_name})", "controlType": "ListItem", "bounds": [20, 50, 880, 60]},
                            ],
                        },
                    ],
                }

            disks_a = core_mod.walk(
                core_mod.FixtureElement(_disks_tree("Disk 0", "Msft Virtual Disk")),
                surface="settings",
                build="26300.9974",
                profile="fhd-100",
                session="console",
                root_slug="system-1-disks-volumes",
                root_label="Disks & volumes",
                root_kind="page",
                environment_lists=sys1_mod.ENVIRONMENT_LISTS,
                expand=False,
            )
            disks_b = core_mod.walk(
                core_mod.FixtureElement(_disks_tree("Disk 3", "Samsung SSD 990 PRO")),
                surface="settings",
                build="26300.9974",
                profile="fhd-100",
                session="console",
                root_slug="system-1-disks-volumes",
                root_label="Disks & volumes",
                root_kind="page",
                environment_lists=sys1_mod.ENVIRONMENT_LISTS,
                expand=False,
            )
            self.assertEqual([r["id"] for r in disks_a.records], [r["id"] for r in disks_b.records])
            self.assertNotIn("msft", json.dumps(disks_a.records).lower())
            self.assertNotIn("samsung", json.dumps(disks_b.records).lower())

            # 17. Printer Rename and Pause actions produce identical IDs across different PRINTENUM instance GUIDs.
            def _printer_tree(guid):
                return {
                    "name": "Additional printer settings",
                    "controlType": "Group",
                    "bounds": [0, 0, 1000, 200],
                    "children": [
                        {
                            "name": "Rename",
                            "controlType": "Button",
                            "automationId": f"SWD\\PRINTENUM\\{{{guid}}}_Button",
                            "bounds": [10, 10, 100, 32],
                        },
                        {
                            "name": "Pause",
                            "controlType": "Button",
                            "automationId": f"SWD\\PRINTENUM\\{{{guid}}}_Button",
                            "bounds": [10, 60, 100, 32],
                        },
                    ],
                }

            prn_a = core_mod.walk(
                core_mod.FixtureElement(_printer_tree("ECB9A605-C6D6-470C-AE3A-A055EE703245")),
                surface="settings",
                build="26300.9974",
                profile="fhd-100",
                session="console",
                root_slug="devices-printer-detail",
                root_label="Printer detail",
                root_kind="page",
                identity=dev_mod.IDENTITY,
                expand=False,
            )
            prn_b = core_mod.walk(
                core_mod.FixtureElement(_printer_tree("11111111-2222-3333-4444-555555555555")),
                surface="settings",
                build="26300.9974",
                profile="fhd-100",
                session="console",
                root_slug="devices-printer-detail",
                root_label="Printer detail",
                root_kind="page",
                identity=dev_mod.IDENTITY,
                expand=False,
            )
            self.assertEqual([r["id"] for r in prn_a.records], [r["id"] for r in prn_b.records])
            self.assertEqual(
                [r["id"] for r in prn_a.records[1:]],
                [
                    "win11.settings.devices-printer-detail.rename-printer",
                    "win11.settings.devices-printer-detail.pause-printer",
                ],
            )

            # 18. About summary cards and RenamePC device-model subtitle produce identical IDs and labels across VM and bare-metal fixtures.
            sys2_mod = _load("test_sys2_about", INVENTORY_DIR / "surfaces" / "settings-system-2.py")

            def _about_tree(storage_sz, storage_used, gpu_vram, gpu_name, ram_sz, cpu_name, cpu_ghz, model_subtitle):
                return {
                    "name": "About",
                    "controlType": "Pane",
                    "automationId": "ItemsControlScrollViewer",
                    "bounds": [0, 0, 1200, 800],
                    "children": [
                        {
                            "name": "",
                            "controlType": "List",
                            "className": "GridView",
                            "bounds": [20, 20, 900, 180],
                            "children": [
                                {
                                    "name": f"Storage {storage_sz}",
                                    "controlType": "ListItem",
                                    "className": "GridViewItem",
                                    "bounds": [20, 20, 200, 150],
                                    "children": [
                                        {"name": "Storage", "controlType": "Text", "automationId": "TopcardTitleText", "className": "TextBlock", "bounds": [30, 30, 100, 20]},
                                        {"name": storage_sz, "controlType": "Text", "className": "TextBlock", "bounds": [30, 60, 100, 20]},
                                        {"name": storage_used, "controlType": "Text", "className": "TextBlock", "bounds": [30, 120, 160, 20]},
                                    ],
                                },
                                {
                                    "name": f"Graphics Card {gpu_vram}",
                                    "controlType": "ListItem",
                                    "className": "GridViewItem",
                                    "bounds": [240, 20, 200, 150],
                                    "children": [
                                        {"name": "Graphics Card", "controlType": "Text", "automationId": "TopcardTitleText", "className": "TextBlock", "bounds": [250, 30, 100, 20]},
                                        {"name": gpu_vram, "controlType": "Text", "className": "TextBlock", "bounds": [250, 60, 100, 20]},
                                        {"name": gpu_name, "controlType": "Text", "className": "TextBlock", "bounds": [250, 120, 160, 20]},
                                    ],
                                },
                                {
                                    "name": f"Installed RAM {ram_sz}",
                                    "controlType": "ListItem",
                                    "className": "GridViewItem",
                                    "bounds": [460, 20, 200, 150],
                                    "children": [
                                        {"name": "Installed RAM", "controlType": "Text", "automationId": "TopcardTitleText", "className": "TextBlock", "bounds": [470, 30, 100, 20]},
                                        {"name": ram_sz, "controlType": "Text", "className": "TextBlock", "bounds": [470, 60, 100, 20]},
                                        {"name": "3.89 GB usable", "controlType": "Text", "className": "TextBlock", "bounds": [470, 120, 160, 20]},
                                    ],
                                },
                                {
                                    "name": f"Processor {cpu_name}",
                                    "controlType": "ListItem",
                                    "className": "GridViewItem",
                                    "bounds": [680, 20, 200, 150],
                                    "children": [
                                        {"name": "Processor", "controlType": "Text", "automationId": "TopcardTitleText", "className": "TextBlock", "bounds": [690, 30, 100, 20]},
                                        {"name": cpu_name, "controlType": "Text", "className": "TextBlock", "bounds": [690, 60, 160, 40]},
                                        {"name": cpu_ghz, "controlType": "Text", "className": "TextBlock", "bounds": [690, 120, 100, 20]},
                                    ],
                                },
                            ],
                        },
                        {
                            "name": "IOS-REF",
                            "controlType": "Group",
                            "automationId": "SystemSettings_PCSystem_RenamePC_EntityItem",
                            "className": "NamedContainerAutomationPeer",
                            "bounds": [20, 210, 900, 70],
                            "children": [
                                {"name": model_subtitle, "controlType": "Text", "className": "TextBlock", "bounds": [30, 245, 200, 16]},
                                {"name": "Rename this PC", "controlType": "Button", "automationId": "SystemSettings_PCSystem_RenamePC_Button", "className": "Button", "bounds": [760, 225, 130, 32]},
                            ],
                        },
                    ],
                }

            about_a = core_mod.walk(
                core_mod.FixtureElement(_about_tree(
                    "80 GB", "18 GB of 80 GB used", "No dedicated VRAM", "No GPU installed",
                    "4.00 GB", "11th Gen Intel(R) Core(TM) i5-11600K @ 3.90GHz", "3.91 GHz", "Virtual Machine",
                )),
                surface="settings",
                build="26300.9974",
                profile="fhd-100",
                session="console",
                root_slug="system-2-about",
                root_label="About",
                root_kind="page",
                identity=sys2_mod.ABOUT_IDENTITY,
                values=sys2_mod.ABOUT_VALUES,
                labels=sys2_mod.ABOUT_LABELS,
                expand=False,
            )
            about_b = core_mod.walk(
                core_mod.FixtureElement(_about_tree(
                    "2 TB", "742 GB of 2 TB used", "24 GB", "NVIDIA GeForce RTX 4090",
                    "64.0 GB", "AMD Ryzen 9 9950X 16-Core Processor", "4.30 GHz", "ThinkPad X1 Carbon Gen 12",
                )),
                surface="settings",
                build="26300.9974",
                profile="fhd-100",
                session="console",
                root_slug="system-2-about",
                root_label="About",
                root_kind="page",
                identity=sys2_mod.ABOUT_IDENTITY,
                values=sys2_mod.ABOUT_VALUES,
                labels=sys2_mod.ABOUT_LABELS,
                expand=False,
            )
            self.assertEqual([r["id"] for r in about_a.records], [r["id"] for r in about_b.records])
            self.assertEqual([r["label"] for r in about_a.records], [r["label"] for r in about_b.records])
            self.assertNotIn("intel", json.dumps(about_a.records).lower())
            self.assertNotIn("ryzen", json.dumps(about_b.records).lower())
            self.assertNotIn("virtual-machine", json.dumps(about_a.records).lower())
            self.assertNotIn("thinkpad", json.dumps(about_b.records).lower())
            model_rec = next(r for r in about_a.records if r["id"].endswith(".device-model"))
            self.assertEqual(model_rec["label"], "Device model")

            # 19. Desktop Icon Settings neutralizes the local username across accounts, and dual-display Taskbar excludes tray apps.
            def _desktop_icons_tree(username):
                return {
                    "name": "Desktop Icon Settings",
                    "controlType": "Window",
                    "bounds": [0, 0, 400, 450],
                    "children": [
                        {
                            "name": "",
                            "controlType": "List",
                            "automationId": "30068",
                            "className": "SysListView32",
                            "bounds": [20, 170, 350, 160],
                            "children": [
                                {"name": "This PC", "controlType": "ListItem", "bounds": [30, 175, 70, 50]},
                                {"name": username, "controlType": "ListItem", "bounds": [105, 175, 70, 50]},
                                {"name": "Network", "controlType": "ListItem", "bounds": [180, 175, 70, 50]},
                            ],
                        },
                    ],
                }

            icons_a = core_mod.walk(
                core_mod.FixtureElement(_desktop_icons_tree("ref")),
                surface="settings",
                build="26300.9974",
                profile="fhd-100",
                session="console",
                root_slug="personalization-desktop-icons-dialog",
                root_label="Desktop Icon Settings",
                root_kind="dialog",
                identity=pers_mod.DESKTOP_ICONS_IDENTITY,
                values=pers_mod.DESKTOP_ICONS_VALUES,
                labels=pers_mod.DESKTOP_ICONS_LABELS,
                expand=False,
            )
            icons_b = core_mod.walk(
                core_mod.FixtureElement(_desktop_icons_tree("alice")),
                surface="settings",
                build="26300.9974",
                profile="fhd-100",
                session="console",
                root_slug="personalization-desktop-icons-dialog",
                root_label="Desktop Icon Settings",
                root_kind="dialog",
                identity=pers_mod.DESKTOP_ICONS_IDENTITY,
                values=pers_mod.DESKTOP_ICONS_VALUES,
                labels=pers_mod.DESKTOP_ICONS_LABELS,
                expand=False,
            )
            self.assertEqual([r["id"] for r in icons_a.records], [r["id"] for r in icons_b.records])
            self.assertEqual([r["label"] for r in icons_a.records], [r["label"] for r in icons_b.records])
            self.assertNotIn("alice", json.dumps(icons_b.records).lower())
            self.assertIn(
                "win11.settings.personalization-desktop-icons-dialog.syslistview32.user-files-icon",
                [r["id"] for r in icons_a.records],
            )
            dual_mod = _load("test_dual_tray", INVENTORY_DIR / "surfaces" / "settings-system-1-dual.py")
            tray_tree = {
                "name": "Taskbar",
                "controlType": "Pane",
                "bounds": [0, 0, 1200, 800],
                "children": [
                    {
                        "name": "",
                        "controlType": "List",
                        "className": "ListView",
                        "bounds": [20, 200, 800, 120],
                        "children": [
                            {"name": "Microsoft OneDrive", "controlType": "ListItem", "bounds": [20, 210, 780, 50]},
                        ],
                    },
                ],
            }
            dual_cap = core_mod.walk(
                core_mod.FixtureElement(tray_tree),
                surface="settings",
                build="26300.9974",
                profile="dual-100-150",
                session="console",
                root_slug="taskbar-behaviors-dual",
                root_label="Taskbar behaviors with multiple displays",
                root_kind="page",
                environment_lists=dual_mod.ENVIRONMENT_LISTS,
                labels=dual_mod.LABELS,
                expand=False,
            )
            self.assertNotIn("onedrive", json.dumps(dual_cap.records).lower())
            self.assertEqual(dual_cap.records[-1]["label"], "Other system tray icons list")

            # 20. Account UserName child produces identical ID and neutral label across signed-in accounts.
            def _acct_tree(username):
                return {
                    "name": "Settings",
                    "controlType": "Window",
                    "bounds": [0, 0, 1200, 800],
                    "children": [
                        {
                            "name": f"{username} Local Account",
                            "controlType": "Button",
                            "automationId": settings_page.ACCOUNT_ID,
                            "bounds": [10, 50, 280, 70],
                            "children": [
                                {"name": username, "controlType": "Text", "automationId": "UserName", "className": "TextBlock", "bounds": [90, 70, 80, 19]},
                            ],
                        },
                    ],
                }

            acct_a = core_mod.walk(
                core_mod.FixtureElement(_acct_tree("ref")),
                surface="settings",
                build="26300.9974",
                profile="fhd-100",
                session="console",
                root_slug="frame",
                root_label="Settings frame",
                root_kind="surface",
                identity=settings_page.IDENTITY,
                values=settings_page.VALUES,
                labels=settings_page.LABELS,
                expand=False,
            )
            acct_b = core_mod.walk(
                core_mod.FixtureElement(_acct_tree("alice")),
                surface="settings",
                build="26300.9974",
                profile="fhd-100",
                session="console",
                root_slug="frame",
                root_label="Settings frame",
                root_kind="surface",
                identity=settings_page.IDENTITY,
                values=settings_page.VALUES,
                labels=settings_page.LABELS,
                expand=False,
            )
            self.assertEqual([r["id"] for r in acct_a.records], [r["id"] for r in acct_b.records])
            self.assertEqual([r["label"] for r in acct_a.records], [r["label"] for r in acct_b.records])
            self.assertEqual(acct_a.records[-1]["label"], "Signed-in user name")
            self.assertNotIn("alice", json.dumps(acct_b.records).lower())
        finally:
            settings_page.user32 = orig_user32
            settings_page.time.sleep = orig_sleep

    def test_all_settings_surface_modules_import_and_author_cleanly(self):
        core = _load("capture_core", INVENTORY_DIR / "capture_core.py")
        surfaces_dir = INVENTORY_DIR / "surfaces"
        mods = sorted(surfaces_dir.glob("settings-*.py"))
        self.assertGreaterEqual(len(mods), 6)
        for path in mods:
            with self.subTest(module=path.name):
                mod = _load(f"test_mod_{path.stem.replace('-', '_')}", path)
                self.assertEqual(mod.SURFACE, "settings")
                self.assertTrue(mod.SCENES)
                hand = getattr(mod, "HAND", ())
                if hand:
                    out = core.authored(hand, surface=mod.SURFACE, build="26300.9974", source="hand",
                                        profile="fhd-100", session="console")
                    self.assertEqual(len(out), len(hand))


class TestScopedBaselinePages(unittest.TestCase):
    def _make_tree(self, tmp, *, records, absent_rows=()):
        root = pathlib.Path(tmp) / "inventory"
        (root / "settings").mkdir(parents=True)
        (root / "schema.json").write_text(SCHEMA_PATH.read_text(encoding="utf-8"), encoding="utf-8")
        (root / "reference.json").write_text(
            json.dumps({"edition": "Professional", "displayVersion": "26H2", "build": "26300.9974"}),
            encoding="utf-8",
        )
        baseline_lines = [
            json.dumps({"baseline": "settings", "owner": "settings", "source": "test", "build": "26300.9974"}),
            json.dumps({"id": "AAA_Proxy_Automatic_Config_Group", "pages": ["SettingsPageNetworkProxy"]}),
            json.dumps({"id": "AAA_Proxy_Manual_Config_Group", "pages": ["SettingsPageNetworkProxy"]}),
            json.dumps({"id": "AAA_Section11_Apps_Row", "pages": ["SettingsPageInstalledApps"]}),
        ]
        (root / "settings" / "baseline.json").write_text("\n".join(baseline_lines) + "\n", encoding="utf-8")
        if records:
            (root / "settings" / "network.json").write_text(
                "\n".join(json.dumps(r) for r in records) + "\n", encoding="utf-8"
            )
        if absent_rows:
            rows_md = "\n".join(
                f"| `settings` | `{row}` | {build} | {reason} |" for row, build, reason in absent_rows
            )
            ref_md = (
                "# Reference\n\n## Which baseline rows are absent?\n\n"
                "| Baseline | Row | Build | Reason |\n"
                "| --- | --- | --- | --- |\n"
                f"{rows_md}\n"
            )
            (root / "REFERENCE.md").write_text(ref_md, encoding="utf-8")
        return root

    def _rec(self, rid, label, order, *, baseline_id=None, captured_from="26300.9974", parent=None, kind="group"):
        obj = {
            "id": rid,
            "surface": "settings",
            "kind": kind,
            "label": label,
            "order": order,
            "source": f"uia:{captured_from}",
            "capturedFrom": captured_from,
            "disposition": "build",
        }
        if parent is not None:
            obj["parent"] = parent
        if baseline_id is not None:
            obj["baselineId"] = baseline_id
        return obj

    def test_catches_omitted_in_scope_row_and_allows_section11_open(self):
        with tempfile.TemporaryDirectory() as tmp:
            recs = [
                self._rec("win11.settings.proxy", "Proxy", 0, kind="page"),
                self._rec(
                    "win11.settings.proxy.manual",
                    "Manual proxy setup",
                    0,
                    parent="win11.settings.proxy",
                    baseline_id="settings:AAA_Proxy_Manual_Config_Group",
                ),
            ]
            root = self._make_tree(tmp, records=recs)
            _, _, errors, _ = check_inv.check(
                root,
                surface="settings",
                baseline_pages={"settings": {"SettingsPageNetworkProxy"}},
            )
            rules = [(e["rule"], e["message"]) for e in errors]
            self.assertEqual(len(rules), 1)
            self.assertEqual(rules[0][0], "baseline-unmatched")
            self.assertIn("AAA_Proxy_Automatic_Config_Group", rules[0][1])

    def test_passes_when_in_scope_rows_matched_or_absent_while_section11_open(self):
        with tempfile.TemporaryDirectory() as tmp:
            recs = [
                self._rec("win11.settings.proxy", "Proxy", 0, kind="page"),
                self._rec(
                    "win11.settings.proxy.auto",
                    "Automatic proxy setup",
                    0,
                    parent="win11.settings.proxy",
                    baseline_id="settings:AAA_Proxy_Automatic_Config_Group",
                ),
            ]
            root = self._make_tree(
                tmp,
                records=recs,
                absent_rows=[("AAA_Proxy_Manual_Config_Group", "26300.9974", "Absent in fixture")],
            )
            _, _, errors, _ = check_inv.check(
                root,
                surface="settings",
                baseline_pages={"settings": {"SettingsPageNetworkProxy"}},
            )
            self.assertEqual(errors, [])

    def test_stale_match_from_older_build_still_fails_scoped_check(self):
        with tempfile.TemporaryDirectory() as tmp:
            recs = [
                self._rec("win11.settings.proxy", "Proxy", 0, kind="page"),
                self._rec(
                    "win11.settings.proxy.auto",
                    "Automatic proxy setup",
                    0,
                    parent="win11.settings.proxy",
                    baseline_id="settings:AAA_Proxy_Automatic_Config_Group",
                    captured_from="26300.9711",
                ),
                self._rec(
                    "win11.settings.proxy.manual",
                    "Manual proxy setup",
                    1,
                    parent="win11.settings.proxy",
                    baseline_id="settings:AAA_Proxy_Manual_Config_Group",
                ),
            ]
            root = self._make_tree(tmp, records=recs)
            _, _, errors, _ = check_inv.check(
                root,
                surface="settings",
                baseline_pages={"settings": {"SettingsPageNetworkProxy"}},
            )
            self.assertEqual(len(errors), 1)
            self.assertEqual(errors[0]["rule"], "baseline-unmatched")
            self.assertIn("AAA_Proxy_Automatic_Config_Group", errors[0]["message"])

    def test_unknown_page_id_is_rejected(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = self._make_tree(tmp, records=[])
            _, _, errors, _ = check_inv.check(
                root,
                surface="settings",
                baseline_pages={"settings": {"SettingsPageDoesNotExist"}},
            )
            self.assertEqual(len(errors), 1)
            self.assertEqual(errors[0]["rule"], "baseline-page-unknown")

    def test_cli_rejects_malformed_baseline_pages_spec(self):
        rc = check_inv.main(["--surface", "settings", "--baseline-pages", "malformed"])
        self.assertEqual(rc, 2)


if __name__ == "__main__":
    unittest.main()
