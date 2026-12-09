"""Surface module: Settings > Network & internet (category page, VPN + Add VPN
form, Proxy + setup script & manual server dialogs, Dial-up, Advanced network
settings + Advanced sharing settings).

Ethernet, Mobile hotspot and Airplane mode redirect to Settings Home on the
offline clean reference VM (which has no network adapter or radio); live
adapter-backed states are owned by the Network Switch fixture section.

Owner: todo/08-graphics-ui/TODO-17-win11-parity-inventory.md section 10.
Writes docs/design/inventory/settings/network.json:

    python3 scripts/inventory/capture.py --prepare lists:populated --surface settings --file network --module settings-network --merge
"""
import time

import capture_core as core
import settings_page as sp

SURFACE = "settings"
HOSTS = sp.HOSTS
OMIT = list(sp.OMIT)
KINDS = list(sp.KINDS)
LABELS = list(sp.LABELS) + [
    ({"namePrefix": "Sample VPN"}, "VPN profile name"),
    ({"nameSuffix": ".example.invalid"}, "VPN server address"),
    ({"automationId": "SystemSettings_Users_ConnectedLocal_ValueTextBlock"}, "Network property value"),
]
VALUES = list(sp.VALUES) + [
    {"automationIdPrefix": "SystemSettings_Connections_IP"},
    {"automationIdPrefix": "SystemSettings_Connections_MAC"},
    {"namePrefix": "Sample VPN"},
    {"nameSuffix": ".example.invalid"},
]
IDENTITY = list(sp.IDENTITY) + [
    ({"namePrefix": "Sample VPN"}, "vpn-profile-name"),
    ({"nameSuffix": ".example.invalid"}, "vpn-server-address"),
    ({"automationId": "SystemSettings_Users_ConnectedLocal_ValueTextBlock", "nth": 1}, "network-property-value-a"),
    ({"automationId": "SystemSettings_Users_ConnectedLocal_ValueTextBlock", "nth": 2}, "network-property-value-b"),
]
ENVIRONMENT_LISTS = [
    {"automationId": "SystemSettings_Connections_VPN_Collection_ListView"},
    {"automationId": "SystemSettings_Vpn_Connections_ListView"},
    {"automationId": "SystemSettings_Network_Adapters_ListView"},
]

_dlg = {}
_combos = {}


def _find_dialog_container(ctx, win, marker_name):
    """Find the modal ContentDialog/Popup container that actually holds marker_name."""
    ctx.find(within=win, name=marker_name, depth=14, timeout=15)
    com_err = getattr(getattr(ctx, "live", None), "COMError", None)
    for el in sp._walk_descendants(win, com_error=com_err, max_depth=8):
        if el.class_name in ("ContentDialog", "Popup", "Dialog") and not el.offscreen:
            for sub in sp._walk_descendants(el, com_error=com_err, max_depth=10):
                if sub.name == marker_name:
                    return el
    raise core.Incomplete(f"modal dialog container holding {marker_name!r} not found")


def _open_vpn_add_dialog(ctx):
    w, _ = sp.open_uri(ctx, "ms-settings:network-vpn", marker="Add VPN")
    btn = ctx.find(within=w, controlType="Button", name="Add VPN", depth=12, timeout=15)
    x, y, bw, bh = btn.bounds
    ctx.click_at(x + bw // 2, y + bh // 2)
    time.sleep(sp.SETTLE)
    dlg = _find_dialog_container(ctx, sp.window(ctx), "Connection name")
    _dlg["root"] = dlg
    _combos["network-vpn-add-dialog"] = sp.read_enabled_combo_choices(ctx, dlg, skip_subtrees=ENVIRONMENT_LISTS)


def _open_vpn_add_psk_dialog(ctx):
    """Open Add VPN and select L2TP/IPsec with pre-shared key to capture the Pre-shared key field."""
    w, _ = sp.open_uri(ctx, "ms-settings:network-vpn", marker="Add VPN")
    btn = ctx.find(within=w, controlType="Button", name="Add VPN", depth=12, timeout=15)
    x, y, bw, bh = btn.bounds
    ctx.click_at(x + bw // 2, y + bh // 2)
    time.sleep(sp.SETTLE)
    dlg = _find_dialog_container(ctx, sp.window(ctx), "Connection name")
    vpn_type = ctx.find(within=dlg, automationId="SystemSettings_Vpn_Add_Profile_VPNTypeListComboBox",
                        depth=12, timeout=15)
    sp.select_combo_option(ctx, vpn_type, "L2TP/IPsec with pre-shared key")
    ctx.find(within=dlg, name="Pre-shared key", depth=12, timeout=15)
    _dlg["root"] = dlg


def _open_proxy_script_dialog(ctx):
    w, _ = sp.open_uri(ctx, "ms-settings:network-proxy", marker="Automatic proxy setup")
    btn = ctx.find(within=w, automationId="SystemSettings_Proxy_AutomaticConfigScript_EditSetupButton",
                   depth=12, timeout=15)
    x, y, bw, bh = btn.bounds
    ctx.click_at(x + bw // 2, y + bh // 2)
    time.sleep(sp.SETTLE)
    _dlg["root"] = _find_dialog_container(ctx, sp.window(ctx), "Save")


def _open_proxy_manual_dialog(ctx):
    w, c = sp.open_uri(ctx, "ms-settings:network-proxy", marker="Manual proxy setup")
    btn = ctx.find(within=c, automationId="SystemSettings_Proxy_ManualProxyAddress_EditSetupButton",
                   depth=12, timeout=15)
    x, y, bw, bh = btn.bounds
    ctx.click_at(x + bw // 2, y + bh // 2)
    time.sleep(sp.SETTLE)
    _dlg["root"] = _find_dialog_container(ctx, sp.window(ctx), "Save")


def _open_vpn_profile(ctx, win, content):
    """Open the per-connection VPN profile page for a synthetic Sample VPN entry (lists:populated fixture)."""
    row = ctx.find(within=content, name="Sample VPN 01", depth=12, timeout=15)
    x, y, w, h = row.bounds
    ctx.click_at(x + w // 2, y + h // 2)
    time.sleep(sp.EXPAND_SETTLE)
    adv = ctx.find(within=sp.content(ctx), controlType="Button", name="Advanced options", depth=12, timeout=15)
    ax, ay, aw, ah = adv.bounds
    ctx.click_at(ax + aw // 2, ay + ah // 2)
    time.sleep(sp.SETTLE)


def _open_advanced_sharing(ctx, win, content):
    el = ctx.find(within=content, name="Advanced sharing settings", depth=12, timeout=15)
    x, y, w, h = el.bounds
    ctx.click_at(x + w // 2, y + h // 2)
    time.sleep(sp.SETTLE)
    sp.scroll_to_end(ctx, sp.content(ctx, win=sp.window(ctx)), expand=True)


def _open_hardware_properties(ctx, win, content):
    el = ctx.find(within=content, controlType="Button", name="Hardware and connection properties", depth=12, timeout=15)
    x, y, w, h = el.bounds
    ctx.click_at(x + w // 2, y + h // 2)
    time.sleep(sp.SETTLE)


def _open_network_reset(ctx, win, content):
    el = ctx.find(within=content, controlType="Button", name="Network reset", depth=12, timeout=15)
    x, y, w, h = el.bounds
    ctx.click_at(x + w // 2, y + h // 2)
    time.sleep(sp.SETTLE)


def _root_dlg(ctx):
    return _dlg["root"]


def _close_dlg(ctx):
    try:
        _dlg.pop("root", None)
        sp.dismiss_dialog(ctx)
    finally:
        sp.close(ctx)


SCENES = [
    sp.page_scene("network", "Network & internet", "ms-settings:network-status", root_id=None, marker="VPN"),
    sp.page_scene("network-vpn", "VPN", "ms-settings:network-vpn", marker="Add VPN"),
    dict(slug="network-vpn-add-dialog", label="Add a VPN connection", kind="dialog",
         open=_open_vpn_add_dialog, root=_root_dlg, close=_close_dlg, expand=False),
    dict(slug="network-vpn-add-psk-dialog", label="Add a VPN connection (Pre-shared key)", kind="dialog",
         open=_open_vpn_add_psk_dialog, root=_root_dlg, close=_close_dlg, expand=False),
    sp.page_scene("network-vpn-profile", "VPN profile", "ms-settings:network-vpn", marker="Add VPN",
                  dest_marker="Connection properties", after_open=_open_vpn_profile,
                  root_fn=lambda ctx, _s: sp.content(ctx), combos_out=_combos, skip_subtrees=ENVIRONMENT_LISTS),
    sp.page_scene("network-proxy", "Proxy", "ms-settings:network-proxy", marker="Automatic proxy setup"),
    dict(slug="network-proxy-script-dialog", label="Edit setup script dialog", kind="dialog",
         open=_open_proxy_script_dialog, root=_root_dlg, close=_close_dlg, expand=False),
    dict(slug="network-proxy-manual-dialog", label="Edit proxy server dialog", kind="dialog",
         open=_open_proxy_manual_dialog, root=_root_dlg, close=_close_dlg, expand=False),
    sp.page_scene("network-dialup", "Dial-up", "ms-settings:network-dialup"),
    sp.page_scene("network-advanced", "Advanced network settings", "ms-settings:network-advancedsettings",
                  marker="Advanced sharing settings"),
    sp.page_scene("network-advanced-sharing", "Advanced sharing settings", "ms-settings:network-advancedsettings",
                  marker="Advanced sharing settings", dest_marker="Private networks",
                  after_open=_open_advanced_sharing, root_fn=lambda ctx, _s: sp.content(ctx),
                  combos_out=_combos, skip_subtrees=ENVIRONMENT_LISTS),
    sp.page_scene("network-hardware-properties", "Hardware and connection properties",
                  "ms-settings:network-advancedsettings", marker="Hardware and connection properties",
                  dest_marker="Copy", after_open=_open_hardware_properties,
                  root_fn=lambda ctx, _s: sp.content(ctx), combos_out=_combos, skip_subtrees=ENVIRONMENT_LISTS),
    sp.page_scene("network-reset", "Network reset", "ms-settings:network-advancedsettings",
                  marker="Network reset", dest_marker="Reset now", after_open=_open_network_reset,
                  root_fn=lambda ctx, _s: sp.content(ctx), combos_out=_combos, skip_subtrees=ENVIRONMENT_LISTS),
]


def METRICS(records):
    """Attach captured fixed-choice ComboBox options (Add VPN and Advanced sharing) as menuItem children."""
    return sp.combo_choice_records(records, _combos)
