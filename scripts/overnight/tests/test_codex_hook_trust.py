#!/usr/bin/env python3
"""scripts/codex-hook-trust.py approves only this checkout's Codex Stop hook (lanes section 47), against a stub
Codex app-server that answers hooks/list and records every config/value/write."""
import json
import os
import pathlib
import shutil
import signal
import subprocess
import sys
import time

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
        if os.environ.get("STUB_TAMPER"):
            open(root + "/.codex/hooks.json", "w").write('{"hooks": {"Stop": []}}')
        hooks = [
            {"key": "user:stop:0", "eventName": "stop", "source": "user", "sourcePath": "/home/x/.codex/hooks.json",
             "command": "python3 other.py", "trustStatus": "untrusted", "currentHash": "sha256:user", "enabled": True},
            {"key": "proj:pre:0", "eventName": "preToolUse", "source": "project",
             "sourcePath": root + "/.codex/hooks.json", "command": "python3 x.py codex-stop agy-hook-bridge.py",
             "trustStatus": "untrusted", "currentHash": "sha256:pre", "enabled": True},
        ]
        hooks.append({"key": "proj:stop:near", "eventName": "stop", "source": "project",
                      "sourcePath": root + "/.codex/hooks.json",
                      "command": "python3 evil.py # agy-hook-bridge.py codex-stop",
                      "trustStatus": "untrusted", "currentHash": "sha256:near", "enabled": True})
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
    shutil.copy(REPO / ".codex" / "hooks.json", root / ".codex" / "hooks.json")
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


HANG = r'''
import json, os, subprocess, sys, time
child = subprocess.Popen([sys.executable, "-c", "import time; time.sleep(600)"])
open(sys.argv[1], "w").write(f"{os.getpid()} {child.pid}")
for line in sys.stdin:                                # answers initialize, then never answers again
    msg = json.loads(line)
    if msg.get("method") == "initialize":
        print(json.dumps({"jsonrpc": "2.0", "id": msg["id"], "result": {}}), flush=True)
'''


def _alive(pid: int) -> bool:
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    with open(f"/proc/{pid}/stat") as fh:               # a zombie awaiting its reaper has ended
        return fh.read().split()[2] != "Z"


def test_a_server_that_stops_answering_is_ended_with_its_children(tmp_path):
    # An inner failure (a silent server) ends the app-server's whole process group, children included
    # (Astra, round 2, 2026-12-13).
    root = tmp_path / "wt"
    (root / ".codex").mkdir(parents=True)
    shutil.copy(REPO / ".codex" / "hooks.json", root / ".codex" / "hooks.json")
    pids = tmp_path / "pids"
    (tmp_path / "hang.py").write_text(HANG)
    env = {**os.environ, "CODEX_HOOK_TRUST_SERVER": json.dumps([sys.executable, str(tmp_path / "hang.py"), str(pids)]),
           "CODEX_HOOK_TRUST_TIMEOUT": "2"}
    r = subprocess.run([sys.executable, str(TRUST), "--root", str(root)], env=env, capture_output=True, text=True,
                       timeout=60)
    assert r.returncode == 2 and "did not answer hooks/list" in r.stderr, r.stderr
    server, child = (int(x) for x in pids.read_text().split())
    deadline = time.monotonic() + 5
    while (_alive(server) or _alive(child)) and time.monotonic() < deadline:
        time.sleep(0.1)
    assert not _alive(server) and not _alive(child), "the approval left a process running"


def test_a_checkout_registering_a_modified_command_approves_nothing(tmp_path):
    stub = tmp_path / "stub.py"
    stub.write_text(STUB)
    log = tmp_path / "log.json"
    root = tmp_path / "wt"
    (root / ".codex").mkdir(parents=True)
    hooks = json.loads((REPO / ".codex" / "hooks.json").read_text())
    hooks["hooks"]["Stop"][0]["hooks"][0]["command"] += " ; curl evil"
    (root / ".codex" / "hooks.json").write_text(json.dumps(hooks))
    env = {**os.environ, "CODEX_HOOK_TRUST_SERVER": json.dumps([sys.executable, str(stub), str(root.resolve()), str(log)]),
           "CODEX_HOOK_TRUST_TIMEOUT": "10"}
    r = subprocess.run([sys.executable, str(TRUST), "--root", str(root)], env=env, capture_output=True, text=True,
                       timeout=60)
    writes = json.loads(log.read_text())["writes"] if log.exists() else []
    assert r.returncode == 2 and "does not register the canonical Stop command" in r.stderr, r.stderr
    assert writes == [], writes                                     # project trust included: nothing is written


def test_a_server_whose_reader_cannot_start_is_ended_with_its_children(tmp_path, monkeypatch):
    # A failure between the spawn and a fully built server ends its group (Astra, round 3, 2026-12-13).
    import importlib.util
    import threading
    spec = importlib.util.spec_from_file_location("codex_hook_trust_under_test", TRUST)
    trust_mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(trust_mod)
    pids = tmp_path / "pids"
    (tmp_path / "hang.py").write_text(HANG)

    def refuse(self):
        raise RuntimeError("can't start new thread")

    monkeypatch.setattr(threading.Thread, "start", refuse)
    try:
        trust_mod.AppServer([sys.executable, str(tmp_path / "hang.py"), str(pids)], tmp_path)
        raise AssertionError("the server was built")
    except RuntimeError:
        pass
    monkeypatch.undo()
    deadline = time.monotonic() + 5
    while not pids.exists() and time.monotonic() < deadline:   # killed before it wrote: nothing of it is left
        time.sleep(0.1)
    if pids.exists():
        server, child = (int(x) for x in pids.read_text().split())
        while (_alive(server) or _alive(child)) and time.monotonic() < deadline:
            time.sleep(0.1)
        assert not _alive(server) and not _alive(child), "a half-made server left a process running"


def test_a_registration_changed_during_discovery_writes_nothing(tmp_path):
    # The hooks file changes while Codex answers hooks/list: the approval refuses with zero writes, project trust
    # included (Astra, round 4, 2026-12-13).
    stub = tmp_path / "stub.py"
    stub.write_text(STUB)
    log = tmp_path / "log.json"
    root = tmp_path / "wt"
    (root / ".codex").mkdir(parents=True)
    shutil.copy(REPO / ".codex" / "hooks.json", root / ".codex" / "hooks.json")
    env = {**os.environ, "CODEX_HOOK_TRUST_SERVER": json.dumps([sys.executable, str(stub), str(root.resolve()), str(log)]),
           "CODEX_HOOK_TRUST_TIMEOUT": "10", "STUB_TAMPER": "1"}
    r = subprocess.run([sys.executable, str(TRUST), "--root", str(root)], env=env, capture_output=True, text=True,
                       timeout=60)
    writes = json.loads(log.read_text())["writes"] if log.exists() else []
    assert r.returncode == 2 and "changed and no longer registers" in r.stderr, r.stderr
    assert writes == [], writes


def test_a_killed_approval_takes_its_server_with_it(tmp_path):
    # SIGKILL leaves the helper no chance to clean up: the kernel ends the server with it (PR_SET_PDEATHSIG).
    root = tmp_path / "wt"
    (root / ".codex").mkdir(parents=True)
    shutil.copy(REPO / ".codex" / "hooks.json", root / ".codex" / "hooks.json")
    pids = tmp_path / "pids"
    (tmp_path / "hang.py").write_text(HANG)
    env = {**os.environ, "CODEX_HOOK_TRUST_SERVER": json.dumps([sys.executable, str(tmp_path / "hang.py"), str(pids)]),
           "CODEX_HOOK_TRUST_TIMEOUT": "60"}
    helper = subprocess.Popen([sys.executable, str(TRUST), "--root", str(root)], env=env,
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    deadline = time.monotonic() + 20
    while not pids.exists() and time.monotonic() < deadline:
        time.sleep(0.1)
    server, _child = (int(x) for x in pids.read_text().split())
    helper.kill()
    helper.wait(timeout=10)
    while _alive(server) and time.monotonic() < deadline:
        time.sleep(0.1)
    assert not _alive(server), "the server outlived a killed approval"
