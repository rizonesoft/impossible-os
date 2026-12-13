#!/usr/bin/env python3
"""Tests for manual operator lanes 17 (Claude), 18 (Codex), and 19 (Gemini)."""
from __future__ import annotations

import importlib
import json
import os
import pathlib
import shutil
import subprocess
import sys

import pytest

SCRIPTS = pathlib.Path(__file__).resolve().parents[2]
ROOT = SCRIPTS.parent
sys.path.insert(0, str(SCRIPTS))
sys.path.insert(0, str(SCRIPTS / "watcher"))
sys.path.insert(0, str(SCRIPTS / "overnight" / "tests"))

lane_bus = importlib.import_module("lane_bus")
lane_registry = importlib.import_module("lane_registry")
lanes = importlib.import_module("lanes")
panes = importlib.import_module("panes")
record = importlib.import_module("record")
fl = importlib.import_module("test_four_lanes")

MANUAL_REG = """
[[entry]]
number = 17
name = "lane-17"
kind = "manual"
engine = "claude"
repository = "../impossible-os-lane-17"
session = "impossible-os-lane-17"

[[entry]]
number = 18
name = "lane-18"
kind = "manual"
engine = "codex"
repository = "../impossible-os-lane-18"
session = "impossible-os-lane-18"

[[entry]]
number = 19
name = "lane-19"
kind = "manual"
engine = "agy"
repository = "../impossible-os-lane-19"
session = "impossible-os-lane-19"
"""


def _git(cwd: pathlib.Path, *args: str, env: dict | None = None, check: bool = True) -> subprocess.CompletedProcess:
    return subprocess.run(
        ["git", "-C", str(cwd), *args],
        capture_output=True, text=True, timeout=20, env=env, check=check,
    )


def _make_repo(tmp_path: pathlib.Path) -> tuple[pathlib.Path, pathlib.Path, pathlib.Path, pathlib.Path]:
    """Create a bare origin, primary repo with registry + lanes.toml + hooks, manual worktree lane-17, and bus dir."""
    origin = tmp_path / "origin.git"
    _git(tmp_path, "init", "--bare", str(origin))
    primary = tmp_path / "primary"
    _git(tmp_path, "init", "-b", "main", str(primary))
    _git(primary, "config", "user.name", "Test Operator")
    _git(primary, "config", "user.email", "test@example.com")
    _git(primary, "remote", "add", "origin", str(origin))

    (primary / ".conclave").mkdir(parents=True, exist_ok=True)
    (primary / ".conclave" / "lanes.toml").write_text(fl.FOUR_LANE_MAP, encoding="utf-8")
    (primary / ".conclave" / "registry.toml").write_text(MANUAL_REG, encoding="utf-8")
    (primary / "todo" / "00-infrastructure").mkdir(parents=True, exist_ok=True)
    (primary / "todo" / "00-infrastructure" / "TODO-99-manual-test.md").write_text(
        "# TODO-99\n\n## 1. Sample manual task\n\nTouches `src/manual_demo.c`.\n",
        encoding="utf-8",
    )
    (primary / "src").mkdir(parents=True, exist_ok=True)
    (primary / "src" / "manual_demo.c").write_text("int demo(void) { return 0; }\n", encoding="utf-8")
    (primary / "src" / "other.c").write_text("int other(void) { return 0; }\n", encoding="utf-8")
    # Copy hooks and minimal scripts for pre-push verification.
    shutil.copytree(ROOT / ".githooks", primary / ".githooks")
    shutil.copytree(ROOT / "scripts" / "hooks", primary / "scripts" / "hooks")
    (primary / "scripts" / "overnight").mkdir(parents=True, exist_ok=True)
    for rel in ("scripts/lanes.py", "scripts/lane_registry.py", "scripts/lane_bus.py", "scripts/staged_dash_check.py", "scripts/bounded_run.py", "scripts/test-tooling.sh", "scripts/overnight/integrate.py"):
        shutil.copy2(ROOT / rel, primary / rel)
    _git(primary, "add", ".")
    _git(primary, "commit", "-m", "init")
    _git(primary, "push", "-u", "origin", "main")

    wt17 = tmp_path / "impossible-os-lane-17"
    _git(primary, "worktree", "add", "--detach", str(wt17), "HEAD")

    bus = tmp_path / "state"
    bus.mkdir()
    return primary, wt17, origin, bus


def test_registry_validates_manual_kind_fixed_engines_and_worktrees():
    entries = lane_registry.parse_registry(MANUAL_REG)
    assert [(e["number"], e["name"], e["kind"], e["engine"]) for e in entries] == [
        (17, "lane-17", "manual", "claude"),
        (18, "lane-18", "manual", "codex"),
        (19, "lane-19", "manual", "agy"),
    ]
    # Wrong engine for 17.
    with pytest.raises(lane_registry.RegistryError):
        lane_registry.parse_registry(MANUAL_REG.replace('engine = "claude"', 'engine = "codex"', 1))
    # Wrong worktree path for 17.
    with pytest.raises(lane_registry.RegistryError):
        lane_registry.parse_registry(MANUAL_REG.replace("../impossible-os-lane-17", "../other-17"))
    # Renamed manual entry (e.g., impersonating "main") is refused by parse_registry.
    with pytest.raises(lane_registry.RegistryError):
        lane_registry.parse_registry(MANUAL_REG.replace('name = "lane-17"', 'name = "main"', 1))
    # Manual kind on number 10 refused.
    with pytest.raises(lane_registry.RegistryError):
        lane_registry.parse_registry(
            '[[entry]]\nnumber = 10\nname = "lane-10"\nkind = "manual"\nengine = "claude"\n'
            'repository = "../impossible-os-lane-10"\nsession = "s"\n'
        )
    # Manual lane names are reserved against .conclave/lanes.toml.
    for n in (17, 18, 19):
        bad_map = fl.FOUR_LANE_MAP + (
            f'\n[lane.lane-{n}]\nengine = "agy"\nworktree = "../w{n}"\npaths = []\n'
            f'output = "commits"\nrole = "worker"\nbranch = "lane/lane-{n}"\n'
            'limits = { memory = "6G", cpu = "200%" }\n'
        )
        with pytest.raises(lanes.LaneError):
            lanes.parse_map(bad_map)


def test_watcher_identifies_manual_lanes_skips_alerts_and_steer_refuses(tmp_path, monkeypatch):
    root = tmp_path / "root"
    (root / ".conclave").mkdir(parents=True)
    (root / ".conclave" / "lanes.toml").write_text(fl.FOUR_LANE_MAP, encoding="utf-8")
    # Isolate all three manual entries onto private sockets so live operator manual lanes never interfere.
    sock17 = str(tmp_path / "manual-17.sock")
    sock18 = str(tmp_path / "manual-18.sock")
    sock19 = str(tmp_path / "manual-19.sock")
    isolated_reg = (
        MANUAL_REG
        .replace('session = "impossible-os-lane-17"', f'server = "{sock17}"\nsession = "impossible-os-lane-17"')
        .replace('session = "impossible-os-lane-18"', f'server = "{sock18}"\nsession = "impossible-os-lane-18"')
        .replace('session = "impossible-os-lane-19"', f'server = "{sock19}"\nsession = "impossible-os-lane-19"')
    )
    (root / ".conclave" / "registry.toml").write_text(isolated_reg, encoding="utf-8")

    for num, eng in ((17, "claude"), (18, "codex"), (19, "agy")):
        w_by_num, why = panes.identify(str(num), root)
        assert w_by_num is None and f"impossible-os-lane-{num}" in why
        w_by_name, why2 = panes.identify(f"lane-{num}", root)
        assert w_by_name is None and f"impossible-os-lane-{num}" in why2
    # Out-of-range number 20 is unregistered.
    with pytest.raises(panes.Unregistered):
        panes.identify("20", root)

    # record.pane_screens skips manual lanes so no park or idle alert is ever raised on them.
    def fake_sh(*cmd, **_kw):
        if "panes.py" in " ".join(cmd):
            return (
                "17\tlane-17\tmanual\tlive\t/tmp/s\t%1\n"
                "1\tlane-1\tlane\tlive\t/tmp/s\t%2\n"
            )
        return "captured-screen"
    monkeypatch.setattr(record, "sh", fake_sh)
    screens = record.pane_screens(root)
    assert list(screens.keys()) == ["lane-1"]

    # steer.sh refuses manual lanes by number and by name with exit 1, even when a manual tmux session is live.
    if shutil.which("tmux"):
        fake_node = tmp_path / "node"
        os.symlink(shutil.which("sleep"), fake_node)
        try:
            subprocess.run(
                ["tmux", "-S", sock17, "new-session", "-d", "-s", "impossible-os-lane-17", "--", str(fake_node), "60"],
                check=True, capture_output=True, timeout=10,
            )
            pane_id = subprocess.check_output(
                ["tmux", "-S", sock17, "list-panes", "-s", "-t", "=impossible-os-lane-17", "-F", "#{pane_id}"],
                text=True, timeout=10,
            ).split()[0]
            subprocess.run(
                ["tmux", "-S", sock17, "set-environment", "-t", "=impossible-os-lane-17", "IMPOSSIBLE_OS_WRITER_PANE", pane_id],
                check=True, capture_output=True, timeout=10,
            )
            env = {**os.environ, "WATCHER_ROOT": str(root)}
            for target in ("17", "lane-17"):
                r = subprocess.run(
                    ["bash", str(SCRIPTS / "watcher" / "steer.sh"), target, "[Watcher] test"],
                    capture_output=True, text=True, timeout=15, env=env,
                )
                assert r.returncode == 1, (target, r.returncode, r.stdout, r.stderr)
                assert "manual" in r.stderr.lower(), (target, r.stderr)
        finally:
            subprocess.run(["tmux", "-S", sock17, "kill-server"], capture_output=True, timeout=10)


@pytest.mark.skipif(shutil.which("tmux") is None, reason="tmux is not installed")
def test_session_start_admits_manual_lane_while_life_start_refuses(tmp_path, monkeypatch):
    primary, wt17, _origin, bus = _make_repo(tmp_path)
    # Also create an unrelated git repo to prove session-start refuses a wrong worktree.
    unrelated = tmp_path / "unrelated"
    _git(tmp_path, "init", "-b", "main", str(unrelated))

    sock = str(tmp_path / "manual.sock")
    monkeypatch.setattr(lanes, "LIFE_ROOT", primary)
    monkeypatch.setenv("XDG_STATE_HOME", str(bus))
    monkeypatch.setattr(lane_registry, "socket_of", lambda _srv="": sock)

    try:
        # start/stop refuse manual lanes (not in LIFE_LANES).
        assert lanes.lane_main(["start", "lane-17"]) == 2
        assert lanes.lane_main(["stop", "lane-17"]) == 2
        # Unrelated checkout path is refused by session-start.
        assert lanes.lane_main(["session-start", "lane-17", "lane-17", str(unrelated), "--", "sleep 60"]) == 2
        # Verified manual worktree succeeds and records IMPOSSIBLE_OS_WRITER_PANE.
        rc = lanes.lane_main(["session-start", "lane-17", "lane-17", str(wt17), "--", "sleep 60"])
        assert rc == 0
        # Wait briefly for tmux to finish chdir into wt17 before reattach check.
        import time
        for _ in range(30):
            cur_p = subprocess.check_output(
                ["tmux", "-S", sock, "display-message", "-p", "-t", "=impossible-os-lane-17", "#{pane_current_path}"],
                text=True, timeout=10,
            ).strip()
            if cur_p == str(wt17):
                break
            time.sleep(0.05)
        # Calling session-start again reports running (reattach).
        rc2 = lanes.lane_main(["session-start", "lane-17", "lane-17", str(wt17), "--", "sleep 60"])
        assert rc2 == 0
        # Kill session and recreate it pointing at an unrelated checkout; reattach must refuse.
        subprocess.run(["tmux", "-S", sock, "kill-session", "-t", "=impossible-os-lane-17"], check=True, timeout=10)
        subprocess.run(
            ["tmux", "-S", sock, "new-session", "-d", "-s", "impossible-os-lane-17", "-c", str(unrelated), "--", "sleep", "60"],
            check=True, timeout=10,
        )
        stale_pane = subprocess.check_output(
            ["tmux", "-S", sock, "list-panes", "-s", "-t", "=impossible-os-lane-17", "-F", "#{pane_id}"],
            text=True, timeout=10,
        ).split()[0]
        subprocess.run(
            ["tmux", "-S", sock, "set-environment", "-t", "=impossible-os-lane-17", "IMPOSSIBLE_OS_WRITER_PANE", stale_pane],
            check=True, timeout=10,
        )
        assert lanes.lane_main(["session-start", "lane-17", "lane-17", str(wt17), "--", "sleep 60"]) == 1
    finally:
        subprocess.run(["tmux", "-S", sock, "kill-server"], capture_output=True, timeout=10)


def test_manual_claim_allows_own_commit_blocks_others_and_reaps_when_dead(tmp_path, monkeypatch):
    primary, wt17, _origin, bus = _make_repo(tmp_path)
    monkeypatch.setenv("XDG_STATE_HOME", str(bus))
    # Exercise with the ACTUAL desktop-launcher environment variables set!
    monkeypatch.setenv("IMPOSSIBLE_OS_LANE", "lane-17")
    monkeypatch.setenv("IMPOSSIBLE_OS_LANE_ROLE", "manual")
    monkeypatch.chdir(wt17)

    # caller_identity recognizes manual launcher env as role=manual, lane=lane-17 (never worker).
    ident = lanes.caller_identity()
    assert ident["role"] == "manual" and ident["lane"] == "lane-17"

    # Claim section as lane-17 including an orchestrator-only path (helio.conf) from its verified manual worktree.
    ns = type("Args", (), {"lane": "lane-17", "todo": "todo/00-infrastructure/TODO-99-manual-test.md",
                           "section": 1, "paths": "src/manual_demo.c,helio.conf"})()
    assert lane_bus.cmd_claim_section(ns, primary) == 0

    # lane-17 can commit its own claimed files (including helio.conf) under launcher env.
    (wt17 / "src" / "manual_demo.c").write_text("int demo(void) { return 1; }\n", encoding="utf-8")
    _git(wt17, "add", "src/manual_demo.c")
    assert lanes.check_staged(wt17) == 0

    # main (primary, with manual env cleared) can still commit unrelated files (manual helio.conf claim does not poison bus)
    # and is blocked from touching lane-17's claimed file.
    monkeypatch.delenv("IMPOSSIBLE_OS_LANE", raising=False)
    monkeypatch.delenv("IMPOSSIBLE_OS_LANE_ROLE", raising=False)
    (primary / "src" / "other.c").write_text("int other(void) { return 9; }\n", encoding="utf-8")
    _git(primary, "add", "src/other.c")
    assert lanes.check_staged(primary) == 0
    _git(primary, "reset", "--hard", "HEAD")

    (primary / "src" / "manual_demo.c").write_text("int demo(void) { return 2; }\n", encoding="utf-8")
    _git(primary, "add", "src/manual_demo.c")
    assert lanes.check_staged(primary) == 1
    _git(primary, "reset", "--hard", "HEAD")

    # reap-stale preserves claim when session is absent and PID is missing, bool, or malformed.
    lane_map = lanes.working_map(primary)
    monkeypatch.setattr(
        lane_bus.lanes, "_tmux",
        lambda *_a, **_kw: subprocess.CompletedProcess(["tmux"], 1, "", "can't find session: impossible-os-lane-17"),
    )
    for bad_pid in (None, True, "1234", 0, 1, lanes.PID_MAX + 1, 2**40):
        with lanes.bus_lock():
            cd = lane_bus._load_claims()
            for c in cd["claims"].values():
                if bad_pid is None:
                    c.pop("pid", None)
                else:
                    c["pid"] = bad_pid
            lane_bus._atomic_write_json(lane_bus._claims_path(), cd)
        with lanes.bus_lock():
            cd = lane_bus._load_claims()
            assert not lane_bus._reap_stale_locked(lane_map, cd, apply=True), bad_pid
        assert lane_bus._load_claims()["claims"], bad_pid

    # reap-stale preserves claim when tmux liveness is uncertain even if pid is dead.
    with lanes.bus_lock():
        cd = lane_bus._load_claims()
        for c in cd["claims"].values():
            c["pid"] = 999999999
        lane_bus._atomic_write_json(lane_bus._claims_path(), cd)
    monkeypatch.setattr(
        lane_bus.lanes, "_tmux",
        lambda *_a, **_kw: subprocess.CompletedProcess(["tmux"], 1, "", "permission denied"),
    )
    with lanes.bus_lock():
        cd = lane_bus._load_claims()
        stale_uncertain = lane_bus._reap_stale_locked(lane_map, cd, apply=True)
    assert not stale_uncertain
    assert lane_bus._load_claims()["claims"]

    # reap-stale reaps claim when tmux positively confirms session absent AND pid is dead.
    monkeypatch.setattr(
        lane_bus.lanes, "_tmux",
        lambda *_a, **_kw: subprocess.CompletedProcess(["tmux"], 1, "", "can't find session: impossible-os-lane-17"),
    )
    with lanes.bus_lock():
        cd = lane_bus._load_claims()
        stale_dead = lane_bus._reap_stale_locked(lane_map, cd, apply=True)
    assert stale_dead and stale_dead[0]["state"] == "stale-manual-claim"
    assert not lane_bus._load_claims()["claims"]


    # Malformed claims (list claim, None/missing/list/dict owner, list/dict handoff_id) with matching ready/integrating/rolling-back handoffs
    # never crash ready reconciliation or worker reconciliation, never supersede the matching ready handoff, and never clear a live worker's lease.
    malformed_sec = "todo/00-infrastructure/TODO-99-manual-test.md \u00a71"
    lanes.beat("lane-1", os.getpid(), malformed_sec, leased_paths=["src/other.c"], section=malformed_sec, todo_file="todo/00-infrastructure/TODO-99-manual-test.md", status="waiting-integration")
    with lanes.bus_lock():
        cd = {
            "claims": {
                "broken-claim-a": {"state": "claimed", "owner": None},
                "broken-claim-b": {"state": "claimed"},
                "broken-claim-list-val": ["not-a-dict"],
                malformed_sec: {"state": "claimed", "owner": ["lane-1"], "handoff_id": "h-ready"},
                "broken-claim-list": {"state": "claimed", "owner": ["lane-17"], "handoff_id": "h-int"},
                "broken-claim-dict": {"state": "claimed", "owner": {"x": 1}, "handoff_id": "h-rb"},
                "broken-hid-list": {"state": "claimed", "owner": "lane-17", "handoff_id": ["h-int"]},
                "broken-hid-dict": {"state": "claimed", "owner": "lane-17", "handoff_id": {"x": 1}},
            }
        }
        ho = {
            "handoffs": {
                "h-ready": {"state": "ready", "lane": "lane-1", "todo_file": "todo/00-infrastructure/TODO-99-manual-test.md", "section": 1},
                "h-requeue": {"state": "integrating", "lane": "lane-1", "todo_file": "todo/00-infrastructure/TODO-99-manual-test.md", "section": 1, "requeue_intent": {"rollback": False}},
                "h-int": {"state": "integrating"},
                "h-rb": {"state": "rolling-back"},
            }
        }
        stale_bad = lane_bus._reap_stale_locked(lane_map, cd, apply=True, handoffs_data=ho)
    assert len(stale_bad) == 8 and all(s["state"] == "malformed-owner" for s in stale_bad)
    assert ho["handoffs"]["h-ready"]["state"] == "ready"
    assert ho["handoffs"]["h-requeue"]["requeue_intent"] == {"rollback": False}
    assert cd["claims"]["broken-claim-list"]["state"] == "claimed"
    assert cd["claims"]["broken-claim-dict"]["state"] == "claimed"
    st_w, rec_w = lanes.read_lane_record(lane_map, "lane-1")
    assert st_w == lanes.LIVE and rec_w["leased_paths"] == ["src/other.c"]
    lanes.clear("lane-1")

    # Contradictory manual=True on a mapped live worker (lane-1), even with section="" on its live record
    # and an interrupted integrating handoff, preserves both the malformed claim and the live worker lease.
    conflict_sec = "todo/00-infrastructure/TODO-99-manual-test.md \u00a72"
    lanes.beat("lane-1", os.getpid(), conflict_sec, leased_paths=["src/other.c"], section="", todo_file="todo/00-infrastructure/TODO-99-manual-test.md", status="working")
    with lanes.bus_lock():
        cd_conf = {
            "claims": {
                conflict_sec: {
                    "state": "claimed", "owner": "lane-1", "manual": True,
                    "session": "impossible-os-lane-1", "server": "", "pid": 999999999,
                },
                "todo/00-infrastructure/TODO-99-manual-test.md \u00a73": {
                    "state": "ready", "owner": "lane-1", "handoff_id": "h-int-mixed",
                },
            }
        }
        ho_conf = {"handoffs": {"h-int-mixed": {"state": "integrating", "lane": "lane-1"}}}
        stale_conf = lane_bus._reap_stale_locked(lane_map, cd_conf, apply=True, handoffs_data=ho_conf)
    assert any(s["state"] == "malformed-owner" for s in stale_conf)
    assert conflict_sec in cd_conf["claims"]
    st_c, rec_c = lanes.read_lane_record(lane_map, "lane-1")
    assert st_c == lanes.LIVE and rec_c["leased_paths"] == ["src/other.c"]
    # Empty claim key matching empty worker section also preserves live worker lease across rollback & integrate-begin,
    # and unowned malformed claim preserves live worker lease across ready reconnect and integrate-reject.
    with lanes.bus_lock():
        cd_empty_key = {
            "claims": {
                "": {"state": "claimed", "owner": "lane-17", "handoff_id": ["bad"]},
                "todo/00-infrastructure/TODO-99-manual-test.md \u00a74": {"state": "ready", "owner": "lane-1", "handoff_id": "h-rb-empty"},
            }
        }
        ho_empty = {"handoffs": {"h-rb-empty": {"state": "rolling-back", "lane": "lane-1"}}}
        lane_bus._reap_stale_locked(lane_map, cd_empty_key, apply=True, handoffs_data=ho_empty)
    st_e, rec_e = lanes.read_lane_record(lane_map, "lane-1")
    assert st_e == lanes.LIVE and rec_e["leased_paths"] == ["src/other.c"]
    with lanes.bus_lock():
        cd_unowned = {
            "claims": {
                "broken-unowned": ["not-a-dict"],
                "todo/00-infrastructure/TODO-99-manual-test.md \u00a75": {
                    "state": "claimed", "owner": "lane-1", "base_sha": "abc", "handoff_id": None, "leased_paths": ["src/new.c"],
                },
            }
        }
        ho_unowned = {
            "handoffs": {
                "h-rec": {
                    "state": "ready", "lane": "lane-1", "base_sha": "abc", "head_sha": "def",
                    "todo_file": "todo/00-infrastructure/TODO-99-manual-test.md", "section": 5, "leased_paths": ["src/new.c"],
                }
            }
        }
        lane_bus._reap_stale_locked(lane_map, cd_unowned, apply=True, handoffs_data=ho_unowned)
    st_u, rec_u = lanes.read_lane_record(lane_map, "lane-1")
    assert st_u == lanes.LIVE and rec_u["leased_paths"] == ["src/other.c"]
    # Null leased_paths on an active claim preserves live worker lease (classified malformed).
    with lanes.bus_lock():
        cd_null_lp = {
            "claims": {
                "todo/00-infrastructure/TODO-99-manual-test.md \u00a76": {
                    "state": "claimed", "owner": "lane-1", "leased_paths": None,
                }
            }
        }
        stale_nl = lane_bus._reap_stale_locked(lane_map, cd_null_lp, apply=True)
    assert any(s["state"] == "malformed-owner" for s in stale_nl)
    st_nl, rec_nl = lanes.read_lane_record(lane_map, "lane-1")
    assert st_nl == lanes.LIVE and rec_nl["leased_paths"] == ["src/other.c"]
    # Protected worker with expired heartbeat (OFF) and a separate stale claim does not have its record unlinked.
    rec_path = lanes.state_dir() / "lane-1.json"
    rec_data = json.loads(rec_path.read_text(encoding="utf-8"))
    rec_data["heartbeat"] = 1.0
    rec_path.write_text(json.dumps(rec_data), encoding="utf-8")
    with lanes.bus_lock():
        cd_off = {
            "claims": {
                conflict_sec: {"state": "claimed", "owner": "lane-1", "manual": True},
                "todo/00-infrastructure/TODO-99-manual-test.md \u00a77": {"state": "claimed", "owner": "lane-1", "leased_paths": ["src/z.c"]},
            }
        }
        lane_bus._reap_stale_locked(lane_map, cd_off, apply=True)
    assert rec_path.exists()
    lanes.clear("lane-1")
    # Ready-handoff reconnect when neither claim nor handoff supplies leased_paths preserves live worker lease.
    lanes.beat("lane-1", os.getpid(), conflict_sec, leased_paths=["src/other.c"], section=conflict_sec, todo_file="todo/00-infrastructure/TODO-99-manual-test.md", status="working")
    with lanes.bus_lock():
        cd_nolp = {
            "claims": {
                conflict_sec: {"state": "claimed", "owner": "lane-1", "base_sha": "aaa", "handoff_id": None}
            }
        }
        ho_nolp = {
            "handoffs": {
                "h-nolp": {"state": "ready", "lane": "lane-1", "base_sha": "aaa", "head_sha": "bbb",
                           "todo_file": "todo/00-infrastructure/TODO-99-manual-test.md", "section": 2}
            }
        }
        lane_bus._reap_stale_locked(lane_map, cd_nolp, apply=True, handoffs_data=ho_nolp)
    st_nlp, rec_nlp = lanes.read_lane_record(lane_map, "lane-1")
    assert st_nlp == lanes.LIVE and rec_nlp["leased_paths"] == ["src/other.c"]
    assert cd_nolp["claims"][conflict_sec]["leased_paths"] == ["src/other.c"]
    lanes.clear("lane-1")
    # Interrupted-integrate-reject preserves existing claim & worker lease when handoff omits leased_paths,
    # and refuses mutation when handoff has null/malformed leased_paths.
    lanes.beat("lane-1", os.getpid(), conflict_sec, leased_paths=["src/other.c"], section=conflict_sec, todo_file="todo/00-infrastructure/TODO-99-manual-test.md", status="working")
    with lanes.bus_lock():
        cd_rej = {"claims": {conflict_sec: {"state": "integrating", "owner": "main", "handoff_id": "h-rej-nolp", "leased_paths": ["src/other.c"]}}}
        ho_rej = {"handoffs": {"h-rej-nolp": {"state": "rejected", "lane": "lane-1", "todo_file": "todo/00-infrastructure/TODO-99-manual-test.md", "section": 2}}}
        lane_bus._reap_stale_locked(lane_map, cd_rej, apply=True, handoffs_data=ho_rej)
    assert cd_rej["claims"][conflict_sec]["leased_paths"] == ["src/other.c"]
    st_r, rec_r = lanes.read_lane_record(lane_map, "lane-1")
    assert st_r == lanes.LIVE and rec_r["leased_paths"] == ["src/other.c"]
    for bad_ho_lp in (None, [None]):
        with lanes.bus_lock():
            cd_rej_bad = {"claims": {conflict_sec: {"state": "integrating", "owner": "main", "handoff_id": "h-rej-bad", "leased_paths": ["src/other.c"]}}}
            ho_rej_bad = {"handoffs": {"h-rej-bad": {"state": "rejected", "lane": "lane-1", "todo_file": "todo/00-infrastructure/TODO-99-manual-test.md", "section": 2, "leased_paths": bad_ho_lp, "notified_at": None}}}
            st_rb = lane_bus._reap_stale_locked(lane_map, cd_rej_bad, apply=True, handoffs_data=ho_rej_bad)
        assert any(s["state"] == "malformed-handoff-lease" for s in st_rb)
        assert cd_rej_bad["claims"][conflict_sec]["state"] == "integrating"
        assert ho_rej_bad["handoffs"]["h-rej-bad"]["notified_at"] is None
        st_b, rec_b = lanes.read_lane_record(lane_map, "lane-1")
        assert st_b == lanes.LIVE and rec_b["leased_paths"] == ["src/other.c"]
    # Rejected handoff omitting leased_paths paired with a malformed (null leased_paths) integrating claim suppresses notification.
    with lanes.bus_lock():
        cd_rej_mc = {"claims": {conflict_sec: {"state": "integrating", "owner": "main", "handoff_id": "h-rej-mc", "leased_paths": None}}}
        ho_rej_mc = {"handoffs": {"h-rej-mc": {"state": "rejected", "lane": "lane-1", "todo_file": "todo/00-infrastructure/TODO-99-manual-test.md", "section": 2, "notified_at": None}}}
        lane_bus._reap_stale_locked(lane_map, cd_rej_mc, apply=True, handoffs_data=ho_rej_mc)
    assert ho_rej_mc["handoffs"]["h-rej-mc"]["notified_at"] is None
    # Interrupted rejected handoff with missing claim reconstructs claim (omitting leased_paths) and preserves live worker lease.
    with lanes.bus_lock():
        cd_rej_miss = {"claims": {}}
        ho_rej_miss = {"handoffs": {"h-rej-miss": {"state": "rejected", "lane": "lane-1", "todo_file": "todo/00-infrastructure/TODO-99-manual-test.md", "section": 2, "notified_at": None}}}
        lane_bus._reap_stale_locked(lane_map, cd_rej_miss, apply=True, handoffs_data=ho_rej_miss)
    assert conflict_sec in cd_rej_miss["claims"] and "leased_paths" not in cd_rej_miss["claims"][conflict_sec]
    st_rm, rec_rm = lanes.read_lane_record(lane_map, "lane-1")
    assert st_rm == lanes.LIVE and rec_rm["leased_paths"] == ["src/other.c"]
    # A subsequent worker heartbeat preserves the live lease when its reconstructed claim omits leased_paths.
    with lanes.bus_lock():
        lane_bus._atomic_write_json(lane_bus._claims_path(), cd_rej_miss)
    monkeypatch.chdir(primary)
    monkeypatch.delenv("IMPOSSIBLE_OS_LANE", raising=False)
    monkeypatch.delenv("IMPOSSIBLE_OS_LANE_ROLE", raising=False)
    beat_ns = type("Args", (), {"lane": "lane-1", "pid": os.getpid(), "task": "", "status": "", "branch": ""})()
    assert lane_bus.cmd_beat(beat_ns, primary) == 0
    st_hb, rec_hb = lanes.read_lane_record(lane_map, "lane-1")
    assert st_hb == lanes.LIVE and rec_hb["leased_paths"] == ["src/other.c"]
    assert "src/other.c" in lane_bus._other_reserved_paths(lane_map, cd_rej_miss, "lane-17")
    # hook-inbox succeeds on a reconstructed claim omitting leased_paths.
    assert lane_bus.cmd_hook_inbox(type("Args", (), {"lane": "lane-1", "json": True})(), primary) == 0
    # Expanding the reconstructed claim preserves src/other.c alongside the newly added path.
    exp_ns = type("Args", (), {"lane": "lane-1", "paths": "src/new.c"})()
    assert lane_bus.cmd_expand_lease(exp_ns, primary) == 0
    st_ex, rec_ex = lanes.read_lane_record(lane_map, "lane-1")
    assert st_ex == lanes.LIVE and set(rec_ex["leased_paths"]) == {"src/other.c", "src/new.c"}
    # Heartbeat after malformed-claim protection preserves the live worker's lease even when another owned claim exists.
    with lanes.bus_lock():
        lane_bus._atomic_write_json(
            lane_bus._claims_path(),
            {
                "claims": {
                    "broken-list": {"state": "claimed", "owner": ["lane-1"]},
                    "other-owned": {"state": "claimed", "owner": "lane-1", "leased_paths": ["src/only_new.c"]},
                }
            },
        )
    assert lane_bus.cmd_beat(beat_ns, primary) == 0
    st_mp, rec_mp = lanes.read_lane_record(lane_map, "lane-1")
    assert st_mp == lanes.LIVE and set(rec_mp["leased_paths"]) == {"src/other.c", "src/new.c"}
    # expand-lease and release refuse while malformed claims obscure ownership, preserving both original paths.
    with pytest.raises(lane_bus.BusError, match="malformed claims obscure ownership"):
        lane_bus.cmd_expand_lease(type("Args", (), {"lane": "lane-1", "paths": "src/more.c"})(), primary)
    with pytest.raises(lane_bus.BusError, match="malformed claims obscure ownership"):
        lane_bus.cmd_release(type("Args", (), {"lane": "lane-1", "force": False})(), primary)
    st_mp2, rec_mp2 = lanes.read_lane_record(lane_map, "lane-1")
    assert st_mp2 == lanes.LIVE and set(rec_mp2["leased_paths"]) == {"src/other.c", "src/new.c"}
    lanes.clear("lane-1")
    # Damaged leased_paths (None, [None], or non-list) in claims.json raises BusError in _other_reserved_paths (never AttributeError).
    for bad_lp in (None, [None], "not-a-list"):
        with pytest.raises(lane_bus.BusError, match="damaged leased_paths"):
            lane_bus._other_reserved_paths(
                lane_map, {"claims": {"bad-lp": {"state": "claimed", "owner": "lane-1", "leased_paths": bad_lp}}}, "lane-17"
            )
    assert lane_bus._other_reserved_paths(
        lane_map, {"claims": {"empty-lp": {"state": "claimed", "owner": "lane-1", "leased_paths": []}}}, "lane-17"
    ) == []
    with lanes.bus_lock():
        lane_bus._atomic_write_json(lane_bus._claims_path(), {"claims": {}})

    # Malformed session or server metadata (None/list/dict/invalid/NUL) preserves manual claims even with a dead PID.
    probe_meta_calls: list = []
    def meta_tmux(*_a, **_kw):
        probe_meta_calls.append(_a)
        return subprocess.CompletedProcess(["tmux"], 1, "", "can't find session: impossible-os-lane-17")
    monkeypatch.setattr(lane_bus.lanes, "_tmux", meta_tmux)
    for bad_meta in (
        {"session": ["impossible-os-lane-17"], "server": ""},
        {"session": "", "server": ""},
        {"session": "impossible-os-lane-17", "server": None},
        {"session": "impossible-os-lane-17", "server": ["bad"]},
        {"session": "impossible-os-lane-17", "server": "tcp://bad"},
        {"session": "impossible-os-lane-17", "server": "/tmp/bad\x00sock"},
    ):
        with lanes.bus_lock():
            cd_meta = {
                "claims": {
                    "manual-bad-meta": {"state": "claimed", "owner": "lane-17", "manual": True, "pid": 999999999, **bad_meta}
                }
            }
            assert not lane_bus._reap_stale_locked(lane_map, cd_meta, apply=True), bad_meta
        assert "manual-bad-meta" in cd_meta["claims"], bad_meta
    assert not probe_meta_calls

    # Multiple manual claims for the same session deduplicate tmux probes to 1 call with a bounded timeout.
    probe_calls: list[float] = []
    def counting_tmux(_sock, *_args, timeout=10.0):
        probe_calls.append(timeout)
        return subprocess.CompletedProcess(["tmux"], 125, "", "timeout")
    monkeypatch.setattr(lane_bus.lanes, "_tmux", counting_tmux)
    with lanes.bus_lock():
        cd_multi = {
            "claims": {
                f"multi-{i}": {"state": "claimed", "owner": "lane-17", "manual": True, "session": "impossible-os-lane-17", "pid": 999999999}
                for i in range(3)
            }
        }
        stale_multi = lane_bus._reap_stale_locked(lane_map, cd_multi, apply=True)
    assert not stale_multi and len(probe_calls) == 1 and probe_calls[0] <= 1.0

    # Release succeeds even when an unrelated malformed (list-valued) claim sits in claims.json, preserving it.
    monkeypatch.setenv("IMPOSSIBLE_OS_LANE", "lane-17")
    monkeypatch.setenv("IMPOSSIBLE_OS_LANE_ROLE", "manual")
    monkeypatch.chdir(wt17)
    assert lane_bus.cmd_claim_section(ns, primary) == 0
    with lanes.bus_lock():
        cd_rel = lane_bus._load_claims()
        cd_rel["claims"]["unrelated-malformed"] = ["not-a-dict"]
        lane_bus._atomic_write_json(lane_bus._claims_path(), cd_rel)
    active_cid = cd_rel["claims"][next(k for k in cd_rel["claims"] if k != "unrelated-malformed")]["claim_id"]
    with pytest.raises(lane_bus.BusError, match="requires --claim-id"):
        lane_bus.cmd_release(type("Args", (), {"lane": "lane-17", "force": False, "claim_id": ""})(), primary)
    with pytest.raises(lane_bus.BusError, match="not currently owned"):
        lane_bus.cmd_release(type("Args", (), {"lane": "lane-17", "force": False, "claim_id": "stale-old-id"})(), primary)
    rel_ns_ok = type("Args", (), {"lane": "lane-17", "force": False, "claim_id": active_cid})()
    assert lane_bus.cmd_release(rel_ns_ok, primary) == 0
    after_rel = lane_bus._load_claims()["claims"]
    assert list(after_rel.keys()) == ["unrelated-malformed"]
    # Clean up malformed entry before landed-handoff check.
    with lanes.bus_lock():
        lane_bus._atomic_write_json(lane_bus._claims_path(), {"claims": {}})

    # Landed handoff ahead of detached manual worktree refuses manual claim-section.
    (primary / "src" / "other.c").write_text("int other(void) { return 77; }\n", encoding="utf-8")
    _git(primary, "add", "src/other.c")
    _git(primary, "commit", "-m", "landed on main")
    landed_sha = _git(primary, "rev-parse", "HEAD").stdout.strip()
    with lanes.bus_lock():
        lane_bus._atomic_write_json(
            lane_bus._handoffs_path(),
            {"handoffs": {"h-landed": {"handoff_id": "h-landed", "state": "landed",
                                       "todo_file": "todo/00-infrastructure/TODO-99-manual-test.md",
                                       "section": 1, "main_sha": landed_sha}}},
        )
    with pytest.raises(lane_bus.BusError, match="landed at"):
        lane_bus.cmd_claim_section(ns, primary)

    # Cross-repo isolation: a lane-17 worktree from a DIFFERENT clone cannot claim or release on primary.
    other_dir = tmp_path / "other_clone"
    other_dir.mkdir()
    _other_primary, other_wt17, _, _ = _make_repo(other_dir)
    monkeypatch.chdir(other_wt17)
    monkeypatch.setenv("IMPOSSIBLE_OS_LANE", "lane-17")
    monkeypatch.setenv("IMPOSSIBLE_OS_LANE_ROLE", "manual")
    with pytest.raises(lane_bus.BusError, match="different repository"):
        lane_bus.cmd_claim_section(ns, primary)
    rel_ns = type("Args", (), {"lane": "lane-17", "force": False})()
    with pytest.raises(lane_bus.BusError, match="different repository"):
        lane_bus.cmd_release(rel_ns, primary)


def test_manual_push_requires_live_push_lock(tmp_path):
    import fcntl
    primary, wt17, _origin, bus = _make_repo(tmp_path)
    env = {
        **os.environ,
        "XDG_STATE_HOME": str(bus),
        "SKIP_PUSH_IDENTITY_CHECK": "1",
        "SKIP_CI_PARITY": "1",
        "IMPOSSIBLE_OS_LANE": "lane-17",
        "IMPOSSIBLE_OS_LANE_ROLE": "manual",
    }
    env.pop("IMPOSSIBLE_OS_PUSH_LOCK_HELD", None)
    env.pop("IMPOSSIBLE_OS_PUSH_LOCK_FD", None)

    # Verify caller-identity recognizes manual worktree + launcher env as role=manual, checkout_role=manual.
    ident = json.loads(subprocess.check_output(
        [sys.executable, str(primary / "scripts" / "lanes.py"), "caller-identity", str(wt17)],
        text=True, env=env,
    ))
    assert ident["role"] == "manual" and ident["lane"] == "lane-17"
    assert ident["checkout_role"] == "manual" and ident["checkout_lane"] == "lane-17"

    # Independently opened unlocked fd passed via pass_fds fails check-push-lock BOTH when another holder
    # holds push.lock AND when push.lock is unlocked (proving fdinfo never acquires a lock).
    lock_file = bus / "impossible-os" / "lanes" / "bus" / "push.lock"
    lock_file.parent.mkdir(parents=True, exist_ok=True)
    lock_file.touch()
    holder_fd = os.open(lock_file, os.O_RDWR)
    unlocked_fd = os.open(lock_file, os.O_RDONLY)
    try:
        fcntl.flock(holder_fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        r_spoof_busy = subprocess.run(
            [sys.executable, str(primary / "scripts" / "lanes.py"), "check-push-lock"],
            env={**env, "IMPOSSIBLE_OS_PUSH_LOCK_HELD": "1", "IMPOSSIBLE_OS_PUSH_LOCK_FD": str(unlocked_fd)},
            pass_fds=(unlocked_fd,), capture_output=True, text=True, timeout=10,
        )
        assert r_spoof_busy.returncode == 1
        fcntl.flock(holder_fd, fcntl.LOCK_UN)
        r_spoof_free = subprocess.run(
            [sys.executable, str(primary / "scripts" / "lanes.py"), "check-push-lock"],
            env={**env, "IMPOSSIBLE_OS_PUSH_LOCK_HELD": "1", "IMPOSSIBLE_OS_PUSH_LOCK_FD": str(unlocked_fd)},
            pass_fds=(unlocked_fd,), capture_output=True, text=True, timeout=10,
        )
        assert r_spoof_free.returncode == 1
    finally:
        os.close(unlocked_fd)
        os.close(holder_fd)

    # Real integrate.py push-lock passes check-push-lock.
    r_locked = subprocess.run(
        [
            sys.executable, str(ROOT / "scripts" / "overnight" / "integrate.py"),
            "push-lock", "--", sys.executable, str(primary / "scripts" / "lanes.py"), "check-push-lock",
        ],
        cwd=str(wt17), env=env, capture_output=True, text=True, timeout=20,
    )
    assert r_locked.returncode == 0, (r_locked.stdout, r_locked.stderr)

    # Exercise pre-push gate directly: unlocked push from manual worktree is blocked.
    (wt17 / "docs").mkdir(exist_ok=True)
    (wt17 / "docs" / "manual_note.md").write_text("Manual lane note.\n", encoding="utf-8")
    _git(wt17, "add", "docs/manual_note.md", env=env)
    _git(wt17, "commit", "-m", "manual edit", env=env)
    _git(primary, "config", "core.hooksPath", ".githooks", env=env)
    r_unlocked = _git(wt17, "push", "origin", "HEAD:main", env=env, check=False)
    assert r_unlocked.returncode != 0
    assert "push-lock" in (r_unlocked.stderr + r_unlocked.stdout)

    # Locked push through integrate.py push-lock succeeds all the way to origin/main.
    r_push_ok = subprocess.run(
        [
            sys.executable, str(ROOT / "scripts" / "overnight" / "integrate.py"),
            "push-lock", "--", "git", "-C", str(wt17), "push", "origin", "HEAD:main",
        ],
        cwd=str(wt17), env=env, capture_output=True, text=True, timeout=30,
    )
    assert r_push_ok.returncode == 0, (r_push_ok.stdout, r_push_ok.stderr)
    assert _git(wt17, "rev-parse", "HEAD").stdout.strip() == _git(_origin, "rev-parse", "main").stdout.strip()

    # Corrupted, empty, or older valid registry (omitting lane-17) refuses caller-identity & pre-push even with lane env vars absent.
    clean_env = {k: v for k, v in env.items() if k not in ("IMPOSSIBLE_OS_LANE", "IMPOSSIBLE_OS_LANE_ROLE")}
    for bad_reg in ("broken = [\n", "", '[[entry]]\nnumber = 10\nname = "mechanics"\nkind = "session"\nengine = "claude"\nrepository = "../m"\nsession = "s"\n'):
        (primary / ".conclave" / "registry.toml").write_text(bad_reg, encoding="utf-8")
        r_bad_reg = subprocess.run(
            [sys.executable, str(primary / "scripts" / "lanes.py"), "caller-identity", str(wt17)],
            env=clean_env, capture_output=True, text=True, timeout=10,
        )
        assert r_bad_reg.returncode != 0, bad_reg
        r_push_bad = _git(wt17, "push", "origin", "HEAD:main", env=clean_env, check=False)
        assert r_push_bad.returncode != 0, bad_reg
    # Missing scripts/lanes.py or .conclave/lanes.toml in manual worktree refuses unlocked push even with lane env cleared.
    (primary / ".conclave" / "registry.toml").write_text(MANUAL_REG, encoding="utf-8")
    for drop_rel in ("scripts/lanes.py", ".conclave/lanes.toml"):
        target_f = wt17 / drop_rel
        saved = target_f.read_bytes()
        try:
            target_f.unlink()
            r_missing = _git(wt17, "push", "origin", "HEAD:main", env=clean_env, check=False)
            assert r_missing.returncode != 0, drop_rel
            assert "cannot verify checkout lane identity" in (r_missing.stderr + r_missing.stdout)
        finally:
            target_f.write_bytes(saved)


def test_desktop_script_names_engines_and_icons_for_manual_lanes(tmp_path):
    script = ROOT / "scripts" / "lane-desktop.sh"
    out = subprocess.check_output(
        ["bash", "-lc", f'source "{script}"; for l in lane-17 lane-18 lane-19; do '
         'printf "%s|%s|%s\\n" "$(shortcut_name_for "$l")" "$(icon_name_for "$l")" "$(lane_engine "$l")"; done'],
        cwd=str(ROOT), text=True, timeout=15,
    ).strip().splitlines()
    assert out == [
        "Impossible OS Lane 17 Manual (Claude)|impossible-os-manual-lane-17.ico|claude",
        "Impossible OS Lane 18 Manual (Codex)|impossible-os-manual-lane-18.ico|codex",
        "Impossible OS Lane 19 Manual (Gemini)|impossible-os-manual-lane-19.ico|agy",
    ]
    if shutil.which("rsvg-convert"):
        icons_dir = tmp_path / "icons"
        subprocess.run(
            ["bash", "-lc", f'source "{script}"; SHORTCUT_LANES=(lane-17 lane-18 lane-19); make_lane_icons "{icons_dir}"'],
            cwd=str(ROOT), check=True, timeout=30,
        )
        for n in (17, 18, 19):
            ico = icons_dir / f"impossible-os-manual-lane-{n}.ico"
            assert ico.is_file() and ico.stat().st_size > 100


def test_reaper_and_requeue_preserve_recovered_lease_when_handoff_omits_leased_paths(tmp_path, monkeypatch):
    import copy
    import time
    import lane_bus

    xdg = tmp_path / "xdg"
    state = xdg / "impossible-os" / "lanes"
    state.mkdir(parents=True)
    (state / "bus").mkdir()
    monkeypatch.setenv("XDG_STATE_HOME", str(xdg))

    lane_map = {
        "stale_secs": 3600,
        "lanes": {
            "main": {"role": "orchestrator"},
            "lane-1": {"role": "worker", "paths": ["scripts/"]},
        },
        "orchestrator_only": [],
    }
    now = time.time()
    # Case 1: interrupted integrate-begin with leased_paths absent from both claim and handoff, present on worker record.
    (state / "lane-1.json").write_text(json.dumps({
        "lane": "lane-1", "pid": os.getpid(), "heartbeat": now, "task": "working",
        "leased_paths": ["scripts/foo.py"], "section": "todo/t.md \u00a71",
        "todo_file": "todo/t.md", "status": "waiting-integration",
    }), encoding="utf-8")
    claims_data = {"claims": {
        "todo/t.md \u00a71": {
            "owner": "lane-1", "todo_file": "todo/t.md", "section": 1,
            "state": "ready", "handoff_id": "ho-1", "updated_at": now,
        }
    }}
    handoffs_data = {"handoffs": {
        "ho-1": {
            "id": "ho-1", "lane": "lane-1", "todo_file": "todo/t.md", "section": 1,
            "state": "integrating", "head_sha": "abc123", "updated_at": now,
        }
    }}
    lane_bus._reap_stale_locked(lane_map, claims_data, apply=True, handoffs_data=handoffs_data)
    assert claims_data["claims"]["todo/t.md \u00a71"]["leased_paths"] == ["scripts/foo.py"]
    assert handoffs_data["handoffs"]["ho-1"]["leased_paths"] == ["scripts/foo.py"]
    assert claims_data["claims"]["todo/t.md \u00a71"]["state"] == "integrating"
    assert claims_data["claims"]["todo/t.md \u00a71"]["owner"] == lanes.MAIN

    # Case 2: _requeue_steps preserves claim lease when requeue_intent has empty lease and handoff omits leased_paths.
    handoff2 = {
        "id": "ho-2", "lane": "lane-1", "todo_file": "todo/t.md", "section": 2,
        "state": "integrating", "head_sha": "def456", "attempt": "runner-1",
        "requeue_intent": {"route": None, "defer_reason": None, "detail": "", "reason": "retry", "solo": False, "lease": [], "attempt": "runner-1", "at": now},
    }
    claims2 = {
        "todo/t.md \u00a72": {
            "owner": lanes.MAIN, "todo_file": "todo/t.md", "section": 2,
            "state": "integrating", "handoff_id": "ho-2", "leased_paths": ["scripts/bar.py"],
        }
    }
    lane_bus._requeue_steps(lane_map, "ho-2", handoff2, claims2)
    assert claims2["todo/t.md \u00a72"]["leased_paths"] == ["scripts/bar.py"]
    assert claims2["todo/t.md \u00a72"]["state"] == "ready"
    assert claims2["todo/t.md \u00a72"]["owner"] == "lane-1"
    wrec = json.loads((state / "lane-1.json").read_text(encoding="utf-8"))
    assert wrec["leased_paths"] == ["scripts/bar.py"]

    # Case 3: interrupted recovery fails on first durable write -> worker record keeps its lease and retry recovers it.
    (state / "lane-1.json").write_text(json.dumps({
        "lane": "lane-1", "pid": os.getpid(), "heartbeat": now, "task": "working",
        "leased_paths": ["scripts/survive.py"], "section": "todo/t.md \u00a73",
        "todo_file": "todo/t.md", "status": "waiting-integration",
    }), encoding="utf-8")
    claims3 = {"claims": {
        "todo/t.md \u00a73": {
            "owner": "lane-1", "todo_file": "todo/t.md", "section": 3,
            "state": "ready", "handoff_id": "ho-3", "updated_at": now,
        }
    }}
    handoffs3 = {"handoffs": {
        "ho-3": {
            "id": "ho-3", "lane": "lane-1", "todo_file": "todo/t.md", "section": 3,
            "state": "integrating", "head_sha": "abc123", "updated_at": now,
        }
    }}
    orig_write = lane_bus._atomic_write_json
    def _fail_once(path, data):
        raise OSError("simulated disk error")
    monkeypatch.setattr(lane_bus, "_atomic_write_json", _fail_once)
    with pytest.raises(OSError):
        lane_bus._reap_stale_locked(lane_map, copy.deepcopy(claims3), apply=True, handoffs_data=copy.deepcopy(handoffs3))
    wrec_after_fail = json.loads((state / "lane-1.json").read_text(encoding="utf-8"))
    assert wrec_after_fail["leased_paths"] == ["scripts/survive.py"]
    monkeypatch.setattr(lane_bus, "_atomic_write_json", orig_write)
    lane_bus._reap_stale_locked(lane_map, claims3, apply=True, handoffs_data=handoffs3)
    assert claims3["claims"]["todo/t.md \u00a73"]["leased_paths"] == ["scripts/survive.py"]
    assert handoffs3["handoffs"]["ho-3"]["leased_paths"] == ["scripts/survive.py"]

    # Case 4: empty legacy requeue_intent with paths only on worker record recovers them into claim and handoff.
    (state / "lane-1.json").write_text(json.dumps({
        "lane": "lane-1", "pid": os.getpid(), "heartbeat": now, "task": "working",
        "leased_paths": ["scripts/worker_only.py"], "section": "todo/t.md \u00a74",
        "todo_file": "todo/t.md", "status": "waiting-integration",
    }), encoding="utf-8")
    handoff4 = {
        "id": "ho-4", "lane": "lane-1", "todo_file": "todo/t.md", "section": 4,
        "state": "integrating", "head_sha": "def456", "attempt": "runner-1",
        "requeue_intent": {"route": None, "defer_reason": None, "detail": "", "reason": "retry", "solo": False, "lease": [], "attempt": "runner-1", "at": now},
    }
    claims4 = {
        "todo/t.md \u00a74": {
            "owner": lanes.MAIN, "todo_file": "todo/t.md", "section": 4,
            "state": "integrating", "handoff_id": "ho-4",
        }
    }
    lane_bus._requeue_steps(lane_map, "ho-4", handoff4, claims4)
    assert claims4["todo/t.md \u00a74"]["leased_paths"] == ["scripts/worker_only.py"]
    assert handoff4["leased_paths"] == ["scripts/worker_only.py"]


def test_stop_hook_exempts_manual_lanes_and_claims_size_limit(tmp_path, monkeypatch):
    import importlib.util
    import lane_bus

    xdg = tmp_path / "xdg"
    state = xdg / "impossible-os" / "lanes"
    (state / "bus").mkdir(parents=True)
    monkeypatch.setenv("XDG_STATE_HOME", str(xdg))

    spec = importlib.util.spec_from_file_location("agy_hook_bridge_test", ROOT / "scripts" / "agy-hook-bridge.py")
    bridge = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(bridge)
    monkeypatch.setattr(bridge, "_primary_lanes", lambda: lanes)

    # Active claims for manual lane-18 and mapped worker lane-1.
    common_dir = str(lanes._rev_path(lanes.LIFE_ROOT, "--path-format=absolute", "--git-common-dir").resolve())
    (state / "bus" / "repo.json").write_text(json.dumps({"common_dir": common_dir}), encoding="utf-8")
    (state / "bus" / "claims.json").write_text(json.dumps({"claims": {
        "todo/t.md \u00a71": {"owner": "lane-18", "manual": True, "state": "claimed", "todo_file": "todo/t.md", "section": 1, "leased_paths": ["scripts/a.py"]},
        "todo/t.md \u00a72": {"owner": "lane-1", "state": "claimed", "todo_file": "todo/t.md", "section": 2, "leased_paths": ["scripts/b.py"]},
    }}), encoding="utf-8")
    for manual in ("lane-17", "lane-18", "lane-19"):
        monkeypatch.setenv("IMPOSSIBLE_OS_LANE", manual)
        monkeypatch.delenv("IMPOSSIBLE_OS_CODEX_WRITER", raising=False)
        assert bridge._writer_hold_reason(str(ROOT)) is None
    monkeypatch.setenv("IMPOSSIBLE_OS_LANE", "lane-1")
    hold = bridge._writer_hold_reason(str(ROOT))
    assert hold is not None and "lane-1" in hold

    # _write_claims_checked refuses oversized claims.json and reserves 64 bytes per pending assign_notified_at.
    monkeypatch.setattr(lane_bus.lanes, "CLAIMS_MAX", 64)
    with pytest.raises(lane_bus.BusError, match="exceed"):
        lane_bus._write_claims_checked({"claims": {"k": {"owner": "lane-17", "leased_paths": ["x" * 100]}}})
    pending_doc = {"claims": {"k": {"owner": "lane-1", "assign_notified_at": None, "leased_paths": ["scripts/a.py"]}}}
    pending_len = len((json.dumps(pending_doc, indent=2, sort_keys=True) + "\n").encode("utf-8"))
    monkeypatch.setattr(lane_bus.lanes, "CLAIMS_MAX", pending_len + 32)
    with pytest.raises(lane_bus.BusError, match="exceed"):
        lane_bus._write_claims_checked(pending_doc)
    # Once assign_notified_at is populated with a timestamp, the write succeeds within the same limit.
    notified_doc = {"claims": {"k": {"owner": "lane-1", "assign_notified_at": 1700000000.123456, "leased_paths": ["scripts/a.py"]}}}
    lane_bus._write_claims_checked(notified_doc)
    assert "1700000000.123456" in (state / "bus" / "claims.json").read_text(encoding="utf-8")

    # Interrupted requeue recovery keeps requeue_intent durable if claims write fails, so retry finishes cleanly.
    monkeypatch.setattr(lane_bus.lanes, "CLAIMS_MAX", 1024 * 1024)
    now = 1700000000.0
    lane_map = {"stale_secs": 3600, "lanes": {"main": {"role": "orchestrator"}, "lane-1": {"role": "worker", "paths": ["scripts/"]}}, "orchestrator_only": []}
    claims_rq = {"claims": {"todo/t.md \u00a79": {"owner": lanes.MAIN, "todo_file": "todo/t.md", "section": 9, "state": "integrating", "handoff_id": "ho-9", "leased_paths": ["scripts/q.py"]}}}
    handoffs_rq = {"handoffs": {"ho-9": {"id": "ho-9", "lane": "lane-1", "todo_file": "todo/t.md", "section": 9, "state": "integrating", "head_sha": "abc999", "attempt": "runner-1", "requeue_intent": {"route": None, "defer_reason": None, "detail": "", "reason": "retry", "solo": False, "lease": ["scripts/q.py"], "attempt": "runner-1", "at": now}}}}
    (state / "bus" / "claims.json").write_text(json.dumps(claims_rq), encoding="utf-8")
    (state / "bus" / "handoffs.json").write_text(json.dumps(handoffs_rq), encoding="utf-8")
    orig_write = lane_bus._atomic_write_bytes
    def _fail_claims_write(path, raw):
        if path.name == "claims.json":
            raise OSError("simulated claims write failure")
        return orig_write(path, raw)
    monkeypatch.setattr(lane_bus, "_atomic_write_bytes", _fail_claims_write)
    with pytest.raises(OSError):
        lane_bus._reap_stale_locked(lane_map, json.loads((state / "bus" / "claims.json").read_text(encoding="utf-8")), apply=True, handoffs_data=json.loads((state / "bus" / "handoffs.json").read_text(encoding="utf-8")))
    ho_after_fail = json.loads((state / "bus" / "handoffs.json").read_text(encoding="utf-8"))["handoffs"]["ho-9"]
    assert "requeue_intent" in ho_after_fail and ho_after_fail["state"] == "integrating"
    monkeypatch.setattr(lane_bus, "_atomic_write_bytes", orig_write)
    claims_reload = json.loads((state / "bus" / "claims.json").read_text(encoding="utf-8"))
    handoffs_reload = json.loads((state / "bus" / "handoffs.json").read_text(encoding="utf-8"))
    lane_bus._reap_stale_locked(lane_map, claims_reload, apply=True, handoffs_data=handoffs_reload)
    assert claims_reload["claims"]["todo/t.md \u00a79"]["owner"] == "lane-1"
    assert claims_reload["claims"]["todo/t.md \u00a79"]["state"] == "ready"
    assert handoffs_reload["handoffs"]["ho-9"]["state"] == "ready"
    assert "requeue_intent" not in handoffs_reload["handoffs"]["ho-9"]

    # Capacity refusal before handoff write leaves both handoffs.json and claims.json unchanged so reap succeeds.
    pre_claims = json.loads((state / "bus" / "claims.json").read_text(encoding="utf-8"))
    pre_handoffs = json.loads((state / "bus" / "handoffs.json").read_text(encoding="utf-8"))
    pre_len = len((json.dumps(pre_claims, indent=2, sort_keys=True) + "\n").encode("utf-8"))
    monkeypatch.setattr(lane_bus.lanes, "CLAIMS_MAX", pre_len + 1)
    prospective = json.loads(json.dumps(pre_claims))
    prospective["claims"]["todo/t.md \u00a79"]["state"] = "integrating"
    prospective["claims"]["todo/t.md \u00a79"]["owner"] = lanes.MAIN
    with pytest.raises(lane_bus.BusError, match="exceed"):
        lane_bus._check_claims_capacity(prospective)
    assert json.loads((state / "bus" / "claims.json").read_text(encoding="utf-8")) == pre_claims
    assert json.loads((state / "bus" / "handoffs.json").read_text(encoding="utf-8")) == pre_handoffs
    assert lane_bus._reap_stale_locked(lane_map, pre_claims, apply=True, handoffs_data=pre_handoffs) == []

    # pending_ecosystem on a ready handoff is replayed by cmd_integrate_begin (including full dedupe reconstruction if ecosystem.json is empty).
    monkeypatch.setattr(lane_bus.lanes, "CLAIMS_MAX", 1024 * 1024)
    eco_path = state / "bus" / "ecosystem.json"
    eco_path.write_text(json.dumps({"requests": []}), encoding="utf-8")
    ho_eco = {
        "handoff_id": "ho-new", "lane": "lane-1", "todo_file": "todo/t.md", "section": 11,
        "state": "ready", "head_sha": "abc", "leased_paths": ["scripts/q.py"], "route": "main",
        "pending_ecosystem": [
            {"id": "req-old", "dedupe_key": "dk-dedupe", "handoff_id": "ho-new", "from_lane": "lane-1",
             "target": "heliograph", "kind": "request", "summary": "s", "details": {}, "state": "open",
             "created_at": 1700000000.0, "handled_at": None, "resolution": None},
            {"id": "req-fresh", "dedupe_key": "dk-fresh", "handoff_id": "ho-new", "from_lane": "lane-1",
             "target": "heliograph", "kind": "request", "summary": "s2", "details": {}, "state": "open",
             "created_at": 1700000001.0, "handled_at": None, "resolution": None},
        ],
    }
    (state / "bus" / "handoffs.json").write_text(json.dumps({"handoffs": {"ho-new": ho_eco}}), encoding="utf-8")
    (state / "bus" / "claims.json").write_text(json.dumps({"claims": {
        "todo/t.md \u00a711": {"owner": "lane-1", "todo_file": "todo/t.md", "section": 11,
                             "state": "ready", "handoff_id": "ho-new", "leased_paths": ["scripts/q.py"]},
    }}), encoding="utf-8")
    monkeypatch.setattr(lane_bus, "_load_map", lambda _r: lane_map)
    monkeypatch.setattr(lane_bus, "_assert_orchestrator_caller", lambda _r, _m: None)
    ib_args = type("Args", (), {"handoff_id": "ho-new", "attempt": "", "tree": "", "base_sha": ""})()
    assert lane_bus.cmd_integrate_begin(ib_args, ROOT) == 0
    ho_after = json.loads((state / "bus" / "handoffs.json").read_text(encoding="utf-8"))["handoffs"]["ho-new"]
    assert ho_after["state"] == "integrating" and "pending_ecosystem" not in ho_after
    eco_after = json.loads(eco_path.read_text(encoding="utf-8"))["requests"]
    by_dk = {r["dedupe_key"]: r for r in eco_after}
    assert by_dk["dk-dedupe"]["handoff_id"] == "ho-new" and by_dk["dk-dedupe"]["state"] == "open"
    assert by_dk["dk-fresh"]["id"] == "req-fresh" and by_dk["dk-fresh"]["state"] == "open"
    # Retry idempotency: re-applying the same pending_ecosystem produces exactly one request per dedupe key.
    eco_retry = json.loads(eco_path.read_text(encoding="utf-8"))
    lane_bus._apply_pending_ecosystem(ho_eco, eco_retry)
    assert len(eco_retry["requests"]) == 2
    # Legacy incomplete 3-field pending_ecosystem record is refused when ecosystem.json lacks the entry, preserving pending intent.
    eco_path.write_text(json.dumps({"requests": []}), encoding="utf-8")
    ho_legacy = {
        "handoff_id": "ho-leg", "lane": "lane-1", "todo_file": "todo/t.md", "section": 12,
        "state": "ready", "head_sha": "abc", "leased_paths": ["scripts/q.py"], "route": "main",
        "pending_ecosystem": [{"id": "req-old", "dedupe_key": "dk-missing", "handoff_id": "ho-leg"}],
    }
    (state / "bus" / "handoffs.json").write_text(json.dumps({"handoffs": {"ho-leg": ho_legacy}}), encoding="utf-8")
    (state / "bus" / "claims.json").write_text(json.dumps({"claims": {
        "todo/t.md \u00a712": {"owner": "lane-1", "todo_file": "todo/t.md", "section": 12,
                             "state": "ready", "handoff_id": "ho-leg", "leased_paths": ["scripts/q.py"]},
    }}), encoding="utf-8")
    ib_leg = type("Args", (), {"handoff_id": "ho-leg", "attempt": "", "tree": "", "base_sha": ""})()
    with pytest.raises(lane_bus.BusError, match="cannot reconstruct missing ecosystem request"):
        lane_bus.cmd_integrate_begin(ib_leg, ROOT)
    ho_leg_after = json.loads((state / "bus" / "handoffs.json").read_text(encoding="utf-8"))["handoffs"]["ho-leg"]
    assert ho_leg_after["state"] == "ready" and "pending_ecosystem" in ho_leg_after
    # Reaper with matching ready claim keeps handoff ready, preserves intent, and leaves shared eco_data untouched on mixed-batch failure.
    ho_mixed = {
        "handoff_id": "ho-leg", "lane": "lane-1", "todo_file": "todo/t.md", "section": 12,
        "state": "ready", "head_sha": "abc", "leased_paths": ["scripts/q.py"], "route": "main",
        "pending_ecosystem": [
            {"id": "req-ok", "dedupe_key": "dk-ok", "handoff_id": "ho-leg", "from_lane": "lane-1",
             "target": "heliograph", "kind": "request", "summary": "", "details": {}, "state": "open"},
            {"id": "req-bad", "dedupe_key": "dk-missing", "handoff_id": "ho-leg"},
        ],
    }
    mixed_claims = {"claims": {
        "todo/t.md \u00a712": {"owner": "lane-1", "todo_file": "todo/t.md", "section": 12,
                             "state": "ready", "handoff_id": "ho-leg", "leased_paths": ["scripts/q.py"]},
    }}
    shared_eco = {"requests": []}
    lane_bus._reap_stale_locked(lane_map, mixed_claims, apply=True, handoffs_data={"handoffs": {"ho-leg": ho_mixed}}, eco_data=shared_eco)
    assert ho_mixed["state"] == "ready" and "pending_ecosystem" in ho_mixed
    assert shared_eco["requests"] == []


@pytest.mark.parametrize("lane_name,engine,bin_name", [
    ("lane-17", "claude", "claude"),
    ("lane-18", "codex", "codex"),
    ("lane-19", "agy", "agy"),
])
def test_manual_launcher_admission_and_reattach_all_engines(tmp_path, monkeypatch, lane_name, engine, bin_name):
    real_tmux = shutil.which("tmux")
    if not real_tmux:
        pytest.skip("tmux not installed")
    primary, wt17, _wt1, _origin = _make_repo(tmp_path)
    wt = wt17 if lane_name == "lane-17" else tmp_path / f"impossible-os-{lane_name}"
    if not wt.exists():
        _git(primary, "worktree", "add", "--detach", str(wt), "HEAD")
    sock = tmp_path / f"{lane_name}.sock"
    reg_text = (
        f'[[entry]]\nnumber = {int(lane_name.split("-")[1])}\nname = "{lane_name}"\n'
        f'kind = "manual"\nengine = "{engine}"\nrepository = "../impossible-os-{lane_name}"\n'
        f'session = "{lane_name}"\nserver = "{sock}"\n'
    )
    (primary / ".conclave" / "registry.toml").write_text(reg_text, encoding="utf-8")
    fake_bin = tmp_path / "bin"
    fake_bin.mkdir(exist_ok=True)
    proof_file = tmp_path / f"engine-{lane_name}.txt"
    attach_log = tmp_path / f"attach-{lane_name}.txt"
    engine_exe = fake_bin / bin_name
    engine_exe.write_text(
        f'#!/usr/bin/env bash\nprintf "%s|%s|%s|%s\\n" "$(basename "$0")" "$(pwd -P)" "$IMPOSSIBLE_OS_LANE" "$IMPOSSIBLE_OS_LANE_ROLE" > "{proof_file}"\nexec sleep 30\n',
        encoding="utf-8",
    )
    engine_exe.chmod(0o755)
    # Shim tmux only to record the final interactive attach command while delegating all other commands to real tmux.
    tmux_shim = fake_bin / "tmux"
    tmux_shim.write_text(
        f'#!/usr/bin/env bash\nfor a in "$@"; do if [ "$a" = "attach-session" ]; then printf "%s\\n" "$*" >> "{attach_log}"; exit 0; fi; done\nexec "{real_tmux}" "$@"\n',
        encoding="utf-8",
    )
    tmux_shim.chmod(0o755)
    env = {**os.environ, "PATH": f"{fake_bin}:{os.environ.get('PATH', '')}", "XDG_STATE_HOME": str(tmp_path / "xdg")}
    script = ROOT / "scripts" / "lane-desktop.sh"
    try:
        for _attempt in range(2):
            r = subprocess.run(
                ["bash", "-c", f'source "{script}"; ROOT="{primary}"; start_manual_lane "{lane_name}"'],
                cwd=str(primary), env=env, capture_output=True, text=True, timeout=20,
            )
            assert r.returncode == 0, (r.stdout, r.stderr)
        # Wait briefly for the fake engine to write its proof file.
        import time as _t
        for _ in range(20):
            if proof_file.is_file() and proof_file.read_text(encoding="utf-8").strip():
                break
            _t.sleep(0.1)
        assert proof_file.read_text(encoding="utf-8").strip() == f"{bin_name}|{wt.resolve()}|{lane_name}|manual"
        pe = subprocess.check_output(
            [real_tmux, "-S", str(sock), "show-environment", "-t", f"={lane_name}", "IMPOSSIBLE_OS_WRITER_PANE"],
            env=env, text=True, timeout=10,
        ).strip()
        pane1 = pe.split("=", 1)[1]
        assert pane1.startswith("%"), pe
        attaches = attach_log.read_text(encoding="utf-8").strip().splitlines()
        assert len(attaches) == 2
        for line in attaches:
            assert f"select-window -t {pane1}" in line and f"select-pane -t {pane1}" in line and f"attach-session -t {pane1}" in line
    finally:
        subprocess.run([real_tmux, "-S", str(sock), "kill-server"], env=env, capture_output=True, timeout=10)
