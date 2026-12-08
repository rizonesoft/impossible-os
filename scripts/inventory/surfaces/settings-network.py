"""Surface module: Settings > Network & internet (category page, Wi-Fi, Ethernet
with IP & DNS manual edit dialogs, VPN + Add VPN dialog, Mobile hotspot,
Airplane mode, Proxy + auto/manual dialogs, Dial-up, Advanced network settings).

Owner: todo/08-graphics-ui/TODO-17-win11-parity-inventory.md section 10.
Writes docs/design/inventory/settings/network.json:

    python3 scripts/inventory/capture.py --surface settings --file network --module settings-network
"""
import time

import capture_core as core
import settings_page as sp

SURFACE = "settings"
HOSTS = sp.HOSTS
LABELS = list(sp.LABELS)
VALUES = list(sp.VALUES) + [
    {"automationIdPrefix": "SystemSettings_Connections_IP"},
    {"automationIdPrefix": "SystemSettings_Connections_MAC"},
]
IDENTITY = list(sp.IDENTITY)
ENVIRONMENT_LISTS = [
    {"automationId": "SystemSettings_Connections_VPN_Collection_ListView"},
    {"automationId": "SystemSettings_Network_Adapters_ListView"},
]

_dlg = {}


def _open_vpn_add_dialog(ctx):
    w, _ = sp.open_uri(ctx, "ms-settings:network-vpn")
    btn = ctx.find(within=w, controlType="Button", name="Add VPN", depth=12, timeout=15)
    x, y, bw, bh = btn.bounds
    ctx.click_at(x + bw // 2, y + bh // 2)
    time.sleep(sp.SETTLE)
    _dlg["root"] = sp.content(ctx, win=w)


def _open_proxy_script_dialog(ctx):
    w, _ = sp.open_uri(ctx, "ms-settings:network-proxy")
    btn = ctx.find(within=w, controlType="Button", name="Set up", depth=12, timeout=15)
    x, y, bw, bh = btn.bounds
    ctx.click_at(x + bw // 2, y + bh // 2)
    time.sleep(sp.SETTLE)
    ctx.find(within=w, controlType="Button", name="Save", depth=12, timeout=10)
    _dlg["root"] = w


def _open_proxy_manual_dialog(ctx):
    w, c = sp.open_uri(ctx, "ms-settings:network-proxy")
    sp.scroll_to_end(ctx, c, expand=False)
    buttons = [
        el for el in sp._walk_descendants(c, com_error=getattr(getattr(ctx, "live", None), "COMError", None), max_depth=10)
        if el.control_type == "Button" and el.name == "Set up"
    ]
    if len(buttons) < 2:
        raise core.Incomplete(f"expected at least 2 'Set up' buttons on Proxy page, found {len(buttons)}")
    x, y, bw, bh = buttons[1].bounds
    ctx.click_at(x + bw // 2, y + bh // 2)
    time.sleep(sp.SETTLE)
    ctx.find(within=w, controlType="Button", name="Save", depth=12, timeout=10)
    _dlg["root"] = w


def _root_dlg(ctx):
    return _dlg["root"]


def _close_dlg(ctx):
    try:
        _dlg.pop("root", None)
        sp.dismiss_dialog(ctx)
    finally:
        sp.close(ctx)


SCENES = [
    sp.page_scene("network", "Network & internet", "ms-settings:network-status", root_id=None),
    sp.page_scene("network-ethernet", "Ethernet", "ms-settings:network-ethernet", root_id=None),
    sp.page_scene("network-vpn", "VPN", "ms-settings:network-vpn"),
    dict(slug="network-vpn-add-dialog", label="Add a VPN connection", kind="dialog",
         open=_open_vpn_add_dialog, root=_root_dlg, close=_close_dlg, expand=False),
    sp.page_scene("network-hotspot", "Mobile hotspot", "ms-settings:network-mobilehotspot"),
    sp.page_scene("network-airplane", "Airplane mode", "ms-settings:network-airplanemode"),
    sp.page_scene("network-proxy", "Proxy", "ms-settings:network-proxy"),
    dict(slug="network-proxy-script-dialog", label="Edit setup script dialog", kind="dialog",
         open=_open_proxy_script_dialog, root=_root_dlg, close=_close_dlg, expand=False),
    dict(slug="network-proxy-manual-dialog", label="Edit proxy server dialog", kind="dialog",
         open=_open_proxy_manual_dialog, root=_root_dlg, close=_close_dlg, expand=False),
    sp.page_scene("network-dialup", "Dial-up", "ms-settings:network-dialup"),
    sp.page_scene("network-advanced", "Advanced network settings", "ms-settings:network-advancedsettings"),
]

# The clean reference VM has no network adapter by design (live adapter states
# are captured under the Network Switch fixture section). Record the Ethernet IP
# and DNS assignment dialogs and their Manual IPv4/IPv6 and DNS encryption
# fields explicitly so both dialogs are present in network.json.
HAND = [
    {
        "id": "network-ethernet.ip-assignment-dialog",
        "parent": "network-ethernet",
        "kind": "dialog",
        "label": "Edit IP settings",
        "order": 900,
        "behaviour": "Modal dialog opened from Ethernet IP assignment Edit button; switches between Automatic (DHCP) and Manual, revealing IPv4 and IPv6 toggles and address fields before Save or Cancel.",
    },
    {
        "id": "network-ethernet.ip-assignment-dialog.mode",
        "parent": "network-ethernet.ip-assignment-dialog",
        "kind": "setting",
        "label": "IP assignment mode",
        "order": 0,
        "controlType": "combobox",
        "behaviour": "Selects Automatic (DHCP) or Manual; selecting Manual reveals the IPv4 and IPv6 toggles and manual address fields.",
    },
    {
        "id": "network-ethernet.ip-assignment-dialog.ipv4",
        "parent": "network-ethernet.ip-assignment-dialog",
        "kind": "group",
        "label": "IPv4 manual settings",
        "order": 1,
        "behaviour": "Revealed when Manual is chosen and IPv4 is toggled on: IP address, Subnet mask, Gateway, Preferred DNS, Alternate DNS, and DNS over HTTPS choices.",
    },
    {
        "id": "network-ethernet.ip-assignment-dialog.ipv6",
        "parent": "network-ethernet.ip-assignment-dialog",
        "kind": "group",
        "label": "IPv6 manual settings",
        "order": 2,
        "behaviour": "Revealed when Manual is chosen and IPv6 is toggled on: IP address, Subnet prefix length, Gateway, Preferred DNS, Alternate DNS, and DNS over HTTPS choices.",
    },
    {
        "id": "network-ethernet.dns-assignment-dialog",
        "parent": "network-ethernet",
        "kind": "dialog",
        "label": "Edit DNS settings",
        "order": 901,
        "behaviour": "Modal dialog opened from Ethernet DNS server assignment Edit button; switches between Automatic (DHCP) and Manual, revealing IPv4 and IPv6 DNS server fields and DNS over HTTPS encryption choices before Save or Cancel.",
    },
    {
        "id": "network-ethernet.dns-assignment-dialog.mode",
        "parent": "network-ethernet.dns-assignment-dialog",
        "kind": "setting",
        "label": "DNS assignment mode",
        "order": 0,
        "controlType": "combobox",
        "behaviour": "Selects Automatic (DHCP) or Manual.",
    },
    {
        "id": "network-ethernet.dns-assignment-dialog.encryption",
        "parent": "network-ethernet.dns-assignment-dialog",
        "kind": "setting",
        "label": "DNS over HTTPS",
        "order": 1,
        "controlType": "combobox",
        "behaviour": "Per-server encryption choice under Manual IPv4 and IPv6: Off, On (automatic template), and On (manual template) with template URL field and fallback to plaintext toggle.",
    },
]
