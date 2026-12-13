#!/usr/bin/env python3
"""scripts/codex-hook-trust.py approves only this checkout's Codex Stop hook (lanes section 47), against a stub
Codex app-server that answers hooks/list and records every config/value/write."""
import json
import os
import pathlib
import subprocess
import sys

REPO = pathlib.Path(__file__).resolve().parents[3]
TRUST = REPO / "scripts" / "codex-hook-trust.py"

STUB = r'''
import json, os, sys
root, log = sys.argv[1], sys.argv[2]
state = json.load(open(log)) if os.path.exists(log) else {"writes": [], "trusted": False}
def save(): json.dump(state, open(log, "w"))
for line in sys.stdin:
    msg = json.loads(line)
    if "id" not in msg: continue
    m, p = msg["method"], msg.get("params") or {}
    if m == "initialize": res = {}
    elif m == "hooks/list":
        hooks = [
            {"key": "user:stop:0", "eventName": "stop", "source": "user", "sourcePath": "/home/x/.codex/hooks.json",
             "command": "python3 other.py", "trustStatus": "untrusted", "currentHash": "sha256:user", "enabled": True},
            {"key": "proj:pre:0", "eventName": "preToolUse", "source": "project",
             "sourcePath": root + "/.codex/hooks.json", "command": "python3 x.py codex-stop agy-hook-bridge.py",
             "trustStatus": "untrusted", "currentHash": "sha256:pre", "enabled": True},
        ]
        if state["trusted"]:
            hooks.append({"key": "proj:stop:0", "eventName": "stop", "source": "project",
                          "sourcePath": root + "/.codex/hooks.json",
                          "command": 'python3 "$(git rev-parse --show-toplevel)/scripts/agy-hook-bridge.py" codex-stop',
                          "trustStatus": "untrusted", "currentHash": "sha256:stop", "enabled": True})
        res = {"data": [{"cwd": root, "hooks": hooks}]}
    elif m == "config/value/write":
        state["writes"].append(p)
        if p["keyPath"] == "projects": state["trusted"] = True
        save(); res = {}
    else: res = {}
    print(json.dumps({"jsonrpc": "2.0", "id": msg["id"], "result": res}), flush=True)
'''


def _run(tmp_path, *args):
    stub = tmp_path / "stub.py"
    stub.write_text(STUB)
    log = tmp_path / "log.json"
    root = tmp_path / "wt"
    (root / ".codex").mkdir(parents=True, exist_ok=True)
    (root / ".codex" / "hooks.json").write_text("{}")
    env = {**os.environ, "CODEX_HOOK_TRUST_SERVER": json.dumps([sys.executable, str(stub), str(root.resolve()), str(log)]),
           "CODEX_HOOK_TRUST_TIMEOUT": "10"}
    r = subprocess.run([sys.executable, str(TRUST), "--root", str(root), *args], env=env, capture_output=True,
                       text=True, timeout=60)
    writes = json.loads(log.read_text())["writes"] if log.exists() else []
    return r, writes, root.resolve()


def test_it_trusts_the_project_then_approves_only_the_codex_stop_hook(tmp_path):
    r, writes, root = _run(tmp_path)
    assert r.returncode == 0, r.stderr
    assert "approved: proj:stop:0" in r.stdout
    assert writes == [
        {"keyPath": "projects", "mergeStrategy": "upsert", "value": {str(root): {"trust_level": "trusted"}}},
        {"keyPath": "hooks.state", "mergeStrategy": "upsert", "value": {"proj:stop:0": {"trusted_hash": "sha256:stop"}}},
    ]


def test_check_writes_nothing_and_fails_while_the_hook_is_not_listed(tmp_path):
    r, writes, _ = _run(tmp_path, "--check")
    assert r.returncode == 2 and "lists no Stop hook" in r.stderr
    assert writes == []


def test_a_checkout_without_the_hook_file_is_refused(tmp_path):
    env = {**os.environ, "CODEX_HOOK_TRUST_SERVER": json.dumps([sys.executable, "-c", "pass"])}
    r = subprocess.run([sys.executable, str(TRUST), "--root", str(tmp_path)], env=env, capture_output=True,
                       text=True, timeout=60)
    assert r.returncode == 2 and "does not exist" in r.stderr


def test_a_codex_lane_launch_records_the_approval_and_never_refuses_the_start(monkeypatch, capsys):
    sys.path.insert(0, str(REPO / "scripts"))
    import lanes

    def refused(*a, **kw):
        raise lanes.LifeError("the Codex hook approval did not finish within this command's deadline", 2)

    life: dict = {}
    monkeypatch.setattr(lanes, "_run_bounded", refused)
    lanes._trust_codex_stop_hook(pathlib.Path("/tmp/wt"), life)
    assert life["codex_stop_hook"]["ok"] is False and "deadline" in life["codex_stop_hook"]["outcome"]
    assert "Codex Stop hook is not approved" in capsys.readouterr().err
    assert lanes._valid_life(life) == (life, False)     # the record keeps it: no rebuild

    monkeypatch.setattr(lanes, "_run_bounded", lambda *a, **kw: subprocess.CompletedProcess(
        a[0], 0, "codex-hook-trust: approved: proj:stop:0\n", ""))
    lanes._trust_codex_stop_hook(pathlib.Path("/tmp/wt"), life)
    assert life["codex_stop_hook"]["ok"] is True and life["codex_stop_hook"]["outcome"].endswith("proj:stop:0")
