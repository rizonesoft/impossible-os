#!/usr/bin/env python3
"""The watcher steers and reads each writer through the pane its own record names (scripts/watcher/panes.py).

Astra, 2026-12-02 (bootloader recovery section round reviews): steer.sh took the first pane running claude/node/agy in
the run session and check.sh captured the selected pane on the default tmux server, so an operator split, a
dead writer pane, or a run on a custom socket beside a same-named default session sent a steer to the wrong
process (logged as delivered) or hid the writer's output. Every tmux server here is private to the test and
killed at teardown.
"""
from __future__ import annotations

import os
import pathlib
import shutil
import subprocess
import sys

import pytest

SCRIPTS = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(SCRIPTS / "watcher"))
import panes  # noqa: E402  the watcher directory is put on the path just above

pytestmark = pytest.mark.skipif(shutil.which("tmux") is None, reason="tmux is not installed")


@pytest.fixture
def servers(tmp_path):
    """make(name) -> socket path of a fresh private tmux server; every server is killed at teardown."""
    made = []
    bin_dir = tmp_path / "bin"
    bin_dir.mkdir()
    for name in ("node", "agy"):                       # a process whose name tmux reports as a writer
        os.symlink(shutil.which("sleep"), bin_dir / name)

    def make(name):
        sock = str(tmp_path / f"{name}.sock")
        made.append(sock)
        return sock
    make.bin = bin_dir
    try:
        yield make
    finally:
        for sock in made:
            subprocess.run(["tmux", "-S", sock, "kill-server"], capture_output=True, timeout=10)


def _tmux(sock, *args):
    return subprocess.run(["tmux", "-S", sock, *args], capture_output=True, text=True, timeout=10, check=True).stdout


def _session(sock, session, cmd):
    _tmux(sock, "new-session", "-d", "-s", session, "-x", "80", "-y", "20", "--", *cmd)
    return _tmux(sock, "list-panes", "-s", "-t", f"={session}", "-F", "#{pane_id}").split()[0]


def _split(sock, session, cmd):
    return _tmux(sock, "split-window", "-d", "-P", "-F", "#{pane_id}", "-t", f"={session}:", "--", *cmd).strip()


def _wait_cmd(sock, pane, want):
    import time
    for _ in range(50):
        out = _tmux(sock, "display-message", "-p", "-t", pane, "#{pane_current_command}").strip()
        if out == want:
            return
        time.sleep(0.1)
    raise AssertionError(f"{pane} never ran {want}")


def _run_root(tmp_path, sock, session, pane=None):
    root = tmp_path / "root"
    (root / ".claude/state").mkdir(parents=True, exist_ok=True)
    (root / ".claude/state/run-identity").write_text(f"{sock}\n{session}\nimpossible-os-heartbeat\n")
    if pane:
        _tmux(sock, "set-environment", "-t", f"={session}", "IMPOSSIBLE_OS_WRITER_PANE", pane)
    return root


def test_main_takes_the_recorded_writer_not_the_first_writer_looking_pane(tmp_path, servers):
    sock = servers("run")
    node = str(servers.bin / "node")
    first = _session(sock, "impossible-os-run", [node, "600"])     # an operator's own claude/node split, first
    writer = _split(sock, "impossible-os-run", [node, "600"])
    _wait_cmd(sock, writer, "node")
    root = _run_root(tmp_path, sock, "impossible-os-run", writer)
    got, why = panes.resolve_main(root)
    assert why == "" and got == (sock, "impossible-os-run", writer), (got, why)
    assert writer != first


def test_main_refuses_a_recorded_pane_that_is_gone_or_not_the_writer(tmp_path, servers):
    sock = servers("run")
    node = str(servers.bin / "node")
    writer = _session(sock, "impossible-os-run", [node, "600"])
    split = _split(sock, "impossible-os-run", ["sleep", "600"])   # the operator's split, a shell-ish process
    _wait_cmd(sock, split, "sleep")
    root = _run_root(tmp_path, sock, "impossible-os-run", split)
    got, why = panes.resolve_main(root)
    assert got is None and "not a writer" in why, (got, why)
    _tmux(sock, "set-environment", "-t", "=impossible-os-run", "IMPOSSIBLE_OS_WRITER_PANE", "%9999")
    got, why = panes.resolve_main(root)
    assert got is None and "not in session" in why, (got, why)
    _tmux(sock, "set-environment", "-t", "=impossible-os-run", "IMPOSSIBLE_OS_WRITER_PANE", writer)
    assert panes.resolve_main(root)[0] == (sock, "impossible-os-run", writer)


def test_a_custom_socket_run_beside_a_same_named_default_session(tmp_path, servers):
    decoy = servers("default")
    real = servers("custom")
    node = str(servers.bin / "node")
    _session(decoy, "impossible-os-run", [node, "600"])            # same name on another server
    writer = _session(real, "impossible-os-run", [node, "600"])
    _wait_cmd(real, writer, "node")
    root = _run_root(tmp_path, real, "impossible-os-run", writer)
    assert panes.resolve_main(root)[0] == (real, "impossible-os-run", writer)


def test_a_lane_resolves_from_its_lifecycle_record(tmp_path, servers, monkeypatch):
    sock = servers("lanes")
    agy = str(servers.bin / "agy")
    writer = _session(sock, "impossible-os-lane-2-x", [agy, "600"])
    _split(sock, "impossible-os-lane-2-x", [agy, "600"])           # a second writer-looking pane
    _wait_cmd(sock, writer, "agy")
    life = {"writer": {"socket": sock, "session": "impossible-os-lane-2-x", "pane": writer}}
    monkeypatch.setattr(panes.lanes, "read_life", lambda lane: (life if lane == "lane-2" else {}, False))
    assert panes.resolve_lane("lane-2")[0] == (sock, "impossible-os-lane-2-x", writer)
    got, why = panes.resolve_lane("lane-5")
    assert got is None and "no recorded writer" in why


def test_steer_and_check_use_the_resolver():
    steer = (SCRIPTS / "watcher/steer.sh").read_text()
    check = (SCRIPTS / "watcher/check.sh").read_text()
    assert 'python3 "$HERE/panes.py" --resolve "$T"' in steer and "awk '$2 ~ /^(claude|node|agy)$/" not in steer
    assert 'python3 "$HERE/panes.py" --status' in check and "/tmp/tmux-$(id -u)/default" not in check


RULE = "─" * 40


def test_box_state_reads_the_whole_input_box():
    """2026-12-12: the steer stayed typed in main's input box for 25 minutes and was logged as delivered."""
    msg = "[Watcher] move the backend fixes out"
    held = "\n".join(["\u25cf Running a build", RULE, "\u276f [Watcher] move the backend", "  fixes out", RULE, "  OS"])
    assert panes.box_state(held, msg) == panes.HELD                                   # wrapped, whole text
    assert panes.box_state("\n".join([RULE, "\u276f ", RULE]), msg) == panes.EMPTY
    assert panes.box_state("\n".join([msg, "\u25cf Taking it", RULE, "\u276f ", RULE]), msg) == panes.EMPTY
    # As Claude Code draws it: a no-break space after the prompt mark (2026-12-15: no wrapped steer to main was sent).
    assert panes.box_state(held.replace("\u276f ", "\u276f\u00a0"), msg) == panes.HELD
    assert panes.box_state(held.replace("\u276f ", "\u276f\u00a0").replace("move the", "move\u00a0the"), msg) == panes.OTHER
    for other in ("\u276f [Watcher] move the backend fixes out to lane 16",          # same head, other ending
                  "\u276f [Watcher] move the back",                                  # truncated
                  "\u276f my draft [Watcher] move the backend fixes out",            # joined an operator's draft
                  "\u276f 1. Yes"):                                                  # a menu
        assert panes.box_state("\n".join([RULE, other, RULE]), msg) == panes.OTHER, other
    assert panes.box_state("no box drawn here", msg) == panes.UNREADABLE
    lanes12 = "[Watcher] inspect lane-1 2"
    assert panes.box_state("\n".join([RULE, "\u276f [Watcher] inspect lane-12", RULE]), lanes12) == panes.OTHER
    # A row reaching the box's edge (RULE is 40 wide) may be cut inside a word or wrapped at a space: never a match.
    long = "[Watcher] check aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa done"
    cut = "\u276f " + long[:38]
    assert len(cut) == 40
    assert panes.box_state("\n".join([RULE, cut, "  " + long[38:], RULE]), long) == panes.OTHER
    full = "\u276f [Watcher] please check progress lane-1"
    full = full + " " * 0
    edge = "\n".join([RULE, full[:40], "  " + full[40:] + "2" if len(full) > 40 else "  2", RULE])
    for steer in ("[Watcher] please check progress lane-12", "[Watcher] please check progress lane-1 2"):
        if len(full) >= 37:
            assert panes.box_state(edge, steer) == panes.OTHER, steer
    # The same screen never acknowledges two different steers: "inspect lane-1" over "2" is "lane-1 2" only.
    screen = "\n".join([RULE, "\u276f [Watcher] inspect lane-1", "  2", RULE])
    assert panes.box_state(screen, lanes12) == panes.HELD
    assert panes.box_state(screen, "[Watcher] inspect lane-12") == panes.OTHER
    quoted = '[Watcher] use "a  b"'                                                   # repeated spaces count
    assert panes.box_state("\n".join([RULE, '\u276f [Watcher] use "a  b"', RULE]), quoted) == panes.HELD
    assert panes.box_state("\n".join([RULE, '\u276f [Watcher] use "a b"', RULE]), quoted) == panes.OTHER
    assert panes.box_state("\n".join([RULE, "  [Watcher] an older steer in the transcript", RULE]), msg) == panes.UNREADABLE


def test_box_cli_prints_a_state_word():
    def run(screen):
        return subprocess.run([sys.executable, str(SCRIPTS / "watcher" / "panes.py"), "--box", "[Watcher] x"],
                              input=screen, text=True, capture_output=True, timeout=10).stdout.strip()
    assert run(f"{RULE}\n\u276f [Watcher] x\n{RULE}\n") == "held"
    assert run(f"{RULE}\n\u276f \n{RULE}\n") == "empty"
    assert run("a dialog, no input box\n") == "unreadable"


def _registry_root(tmp_path, entries):
    """A primary checkout with a lane map (main, lanes 1 to 3) and a registry of ENTRIES (the lane registry)."""
    sys.path.insert(0, str(SCRIPTS / "overnight" / "tests"))
    import test_four_lanes as fl
    root = tmp_path / "root"
    (root / ".conclave").mkdir(parents=True, exist_ok=True)
    (root / ".claude/state").mkdir(parents=True, exist_ok=True)
    (root / ".conclave/lanes.toml").write_text(fl.FOUR_LANE_MAP)
    (root / ".conclave/registry.toml").write_text("".join(
        "[[entry]]\n" + "".join(f'{k} = {v!r}\n'.replace("'", '"') if isinstance(v, str) else f"{k} = {v}\n"
                                for k, v in e.items()) + "\n" for e in entries))
    return root


def test_a_registered_session_resolves_its_recorded_writer_not_an_operator_split(tmp_path, servers):
    sock = servers("reg")
    node = str(servers.bin / "node")
    writer = _session(sock, "impossible-os-mechanics", [node, "600"])
    split = _split(sock, "impossible-os-mechanics", [node, "600"])        # an operator's split running a writer
    _wait_cmd(sock, writer, "node")
    _wait_cmd(sock, split, "node")
    root = _registry_root(tmp_path, [{"number": 10, "name": "mechanics", "kind": "session", "engine": "claude",
                                      "repository": "../m", "session": "impossible-os-mechanics", "server": sock}])
    got, why = panes.resolve("mechanics", root)
    assert got is None and "recorded no writer pane" in why                 # nothing recorded: never a guess
    _tmux(sock, "set-environment", "-t", "=impossible-os-mechanics", "IMPOSSIBLE_OS_WRITER_PANE", writer)
    assert panes.resolve("mechanics", root)[0] == (sock, "impossible-os-mechanics", writer)
    assert panes.resolve("10", root)[0] == (sock, "impossible-os-mechanics", writer)


def test_a_campaign_resolves_on_its_own_server_by_its_run_record(tmp_path, servers):
    named, default = servers("conclave-unattended"), servers("default")
    node = str(servers.bin / "node")
    _session(default, "impossible-brand-run", [node, "600"])             # a same-named decoy on another server
    writer = _session(named, "impossible-brand-run", [node, "600"])
    split = _split(named, "impossible-brand-run", [node, "600"])          # an operator split: the record decides
    _wait_cmd(named, writer, "node")
    _wait_cmd(named, split, "node")
    pid = int(_tmux(named, "display-message", "-p", "-t", writer, "#{pane_pid}").strip())
    root = _registry_root(tmp_path, [{"number": 16, "name": "brand", "kind": "campaign", "engine": "claude",
                                      "repository": "../brand", "session": "impossible-brand-run", "server": named}])
    got, why = panes.resolve("brand", root)
    assert got is None and "no run record" in why
    (tmp_path / "brand/build").mkdir(parents=True)
    (tmp_path / "brand/build/unattended-launch.json").write_text(
        f'{{"tmux_session": "impossible-brand-run", "pid": {pid}}}')
    assert panes.resolve("brand", root)[0] == (named, "impossible-brand-run", writer)
    assert panes.socket_path("-L conclave-unattended").endswith("/conclave-unattended")


def test_a_target_the_registry_does_not_know_is_refused(tmp_path, monkeypatch, capsys):
    root = _registry_root(tmp_path, [])
    monkeypatch.setattr(panes, "_root", lambda: root)
    assert panes.main(["nosuch"]) == 2 and "not main, a lane" in capsys.readouterr().err
    steer = (SCRIPTS / "watcher/steer.sh").read_text()
    assert '[ "$rc" -eq 2 ] && { echo "$T is not a registered target; not delivered" >&2; exit 2; }' in steer


def test_a_number_with_two_live_writers_is_refused(tmp_path, servers, monkeypatch):
    sock = servers("two")
    agy, node = str(servers.bin / "agy"), str(servers.bin / "node")
    lane = _session(sock, "impossible-os-lane-2-x", [agy, "600"])
    other = _session(sock, "impossible-os-lane-2-codex", [node, "600"])
    _wait_cmd(sock, lane, "agy")
    _wait_cmd(sock, other, "node")
    _tmux(sock, "set-environment", "-t", "=impossible-os-lane-2-codex", "IMPOSSIBLE_OS_WRITER_PANE", other)
    life = {"writer": {"socket": sock, "session": "impossible-os-lane-2-x", "pane": lane}}
    monkeypatch.setattr(panes.lanes, "read_life", lambda ln: (life if ln == "lane-2" else {}, False))
    root = _registry_root(tmp_path, [{"number": 2, "name": "lane-2-codex", "kind": "session", "engine": "codex",
                                      "repository": "../c", "session": "impossible-os-lane-2-codex", "server": sock}])
    got, why = panes.resolve("2", root)
    assert got is None and "2 live writers" in why


def test_the_status_rows_show_every_number_with_no_live_writer(tmp_path, monkeypatch):
    root = _registry_root(tmp_path, [{"number": 15, "name": "sdk", "kind": "campaign", "engine": "claude",
                                      "repository": "../sdk", "session": "impossible-sdk-run"}])
    monkeypatch.setattr(panes.lanes, "read_life", lambda ln: ({}, False))
    rows = {r[0]: r for r in panes.status_rows(root)}
    assert set(rows) >= {"main", *map(str, range(1, 17))}
    assert rows["11"][3] == "retired" and rows["4"][3] == "retired" and rows["9"][3] == "missing"
    assert rows["15"][1] == "sdk" and rows["15"][3].startswith(("stopped", "unresolved"))


def _campaign_fixture(tmp_path, servers):
    sock = servers("camp")
    node = str(servers.bin / "node")
    writer = _session(sock, "impossible-brand-run", [node, "600"])
    _wait_cmd(sock, writer, "node")
    pid = int(_tmux(sock, "display-message", "-p", "-t", writer, "#{pane_pid}").strip())
    root = _registry_root(tmp_path, [{"number": 16, "name": "brand", "kind": "campaign", "engine": "claude",
                                      "repository": "../brand", "session": "impossible-brand-run", "server": sock}])
    (tmp_path / "brand/build").mkdir(parents=True)
    return sock, writer, pid, root, tmp_path / "brand/build"


def test_a_damaged_or_mismatched_campaign_record_never_reads_as_stopped_or_picks_a_pane(tmp_path, servers):
    sock, writer, pid, root, build = _campaign_fixture(tmp_path, servers)
    (build / "unattended-launch.json").write_text("{")                                   # damaged
    got, why = panes.resolve("brand", root)
    assert got is None and "cannot be trusted" in why and "is running" in why
    (build / "unattended-launch.json").write_text(
        f'{{"session": "run-a", "tmux_session": "impossible-brand-run", "pid": {pid}, "agent": "agy"}}')
    (build / "unattended-run.json").write_text(
        '{"session": "run-b", "tmux_session": "impossible-brand-run", "pgid": 1, "agent": "agy"}')
    got, why = panes.resolve("brand", root)
    assert got is None and "different runs" in why                                      # two generations
    (build / "unattended-run.json").write_text(
        '{"session": "run-a", "tmux_session": "impossible-brand-run", "agent": "agy", "tmux_socket": "/nowhere"}')
    got, why = panes.resolve("brand", root)
    assert got is None and "names socket /nowhere" in why
    (build / "unattended-run.json").write_text(
        '{"session": "run-a", "tmux_session": "impossible-brand-run", "agent": "agy", "started": "T2"}')
    got, why = panes.resolve("brand", root)
    assert got is None and "different runs" in why                                      # a resume: a new start
    (build / "unattended-run.json").write_text(
        f'{{"session": "run-a", "tmux_session": "impossible-brand-run", "agent": "agy", "pgid": {pid + 1}}}')
    got, why = panes.resolve("brand", root)
    assert got is None and "different processes" in why                                 # pid and process group differ
    (build / "unattended-run.json").write_text('{"session": "run-a", "tmux_session": "impossible-brand-run", "agent": "agy"}')
    ident, _ = panes.identify("brand", root)
    assert ident["pane"] == writer and ident["engine"] == "agy"                         # the live engine, not the registry's


def test_a_named_writer_sharing_its_number_with_another_live_writer_is_refused(tmp_path, servers, monkeypatch):
    sock = servers("named")
    agy, node = str(servers.bin / "agy"), str(servers.bin / "node")
    lane = _session(sock, "impossible-os-lane-2-x", [agy, "600"])
    other = _session(sock, "impossible-os-lane-2-codex", [node, "600"])
    _wait_cmd(sock, lane, "agy")
    _wait_cmd(sock, other, "node")
    _tmux(sock, "set-environment", "-t", "=impossible-os-lane-2-codex", "IMPOSSIBLE_OS_WRITER_PANE", other)
    life = {"writer": {"socket": sock, "session": "impossible-os-lane-2-x", "pane": lane}}
    monkeypatch.setattr(panes.lanes, "read_life", lambda ln: (life if ln == "lane-2" else {}, False))
    root = _registry_root(tmp_path, [{"number": 2, "name": "lane-2-codex", "kind": "session", "engine": "codex",
                                      "repository": "../c", "session": "impossible-os-lane-2-codex", "server": sock}])
    for target in ("lane-2-codex", "lane-2"):
        got, why = panes.resolve(target, root)
        assert got is None and "2 live writers" in why


def test_the_main_engine_is_the_one_the_run_was_started_with(tmp_path):
    root = tmp_path / "r"
    (root / ".claude/state").mkdir(parents=True)
    assert panes.main_engine(root) == ""                         # no record: unknown, so delivery is unverified
    (root / ".claude/state/run-engine").write_text("agy\n")
    assert panes.main_engine(root) == "agy"
    (root / ".claude/state/run-engine").write_text("gpt\n")
    assert panes.main_engine(root) == ""


def test_status_keeps_a_missing_row_beside_a_surviving_writer(tmp_path, monkeypatch):
    # Number 4 stands in for a number the lane map must define (the shipped rule requires only 1 to 3, which the
    # fixture map has): its lane is gone while a registered session still holds the number.
    monkeypatch.setattr(panes.lane_registry, "REQUIRED_IN_MAP", (1, 2, 3, 4))
    root = _registry_root(tmp_path, [{"number": 4, "name": "lane-4-codex", "kind": "session", "engine": "codex",
                                      "repository": "../c", "session": "s4"}])
    monkeypatch.setattr(panes.lanes, "read_life", lambda ln: ({}, False))
    rows = [r for r in panes.status_rows(root) if r[0] == "4"]
    assert ("4", "-", "-", "missing", "", "") in rows and any(r[1] == "lane-4-codex" for r in rows)


def _steer_env(tmp_path, root):
    return {**os.environ, "WATCHER_ROOT": str(root), "PATH": f"{tmp_path / 'bin'}:{os.environ['PATH']}"}


def test_steer_refuses_an_unregistered_target_and_reports_a_codex_steer_unverified(tmp_path, servers):
    sock = servers("steer")
    shutil.copy(shutil.which("sleep"), servers.bin / "codex")
    writer = _session(sock, "lane-9-codex", [str(servers.bin / "codex"), "600"])
    _wait_cmd(sock, writer, "codex")
    _tmux(sock, "set-environment", "-t", "=lane-9-codex", "IMPOSSIBLE_OS_WRITER_PANE", writer)
    root = _registry_root(tmp_path, [{"number": 9, "name": "w9", "kind": "session", "engine": "codex",
                                      "repository": "../c", "session": "lane-9-codex", "server": sock}])
    steer = str(SCRIPTS / "watcher/steer.sh")
    r = subprocess.run(["bash", steer, "nosuch", "hello"], env=_steer_env(tmp_path, root), capture_output=True,
                       text=True, timeout=60)
    assert r.returncode == 2 and "not a registered target" in r.stderr, r.stderr
    r = subprocess.run(["bash", steer, "9", "hello"], env=_steer_env(tmp_path, root), capture_output=True,
                       text=True, timeout=60)
    assert r.returncode == 3 and "unverified" in r.stderr, r.stderr + r.stdout
    log = (root / ".claude/overnight/watcher/steering.log").read_text()
    assert "w9: (typed, unverified) hello" in log


FAKE_BOX = """import os, sys, tty
R = {rule!r}
tty.setraw(0)
buf = ""
def draw():
    sys.stdout.write("\\x1b[2J\\x1b[H" + R + "\\r\\n" + "\\u276f " + buf + "\\r\\n" + R + "\\r\\n")
    sys.stdout.flush()
draw()
while True:
    c = os.read(0, 1).decode(errors="ignore")
    buf = "" if c in "\\r\\n" else buf + c
    draw()
"""
FAKE_BOX_THEN_MENU = """import os, sys, tty
R = {rule!r}
tty.setraw(0)
buf = ""
def draw(body):
    sys.stdout.write("\\x1b[2J\\x1b[H" + body)
    sys.stdout.flush()
draw(R + "\\r\\n\\u276f \\r\\n" + R + "\\r\\n")
while True:
    c = os.read(0, 1).decode(errors="ignore")
    if c in "\\r\\n":
        draw("Thinking... (no input box drawn)\\r\\n")      # a redraw that hides the box after Enter
    else:
        buf += c
        draw(R + "\\r\\n\\u276f " + buf + "\\r\\n" + R + "\\r\\n")
"""
FAKE_BOX_SLOW = FAKE_BOX.replace('buf = "" if c in "\\r\\n" else buf + c',
                                 'ignored = globals().get("ignored", 0)\n'
                                 '    if c in "\\r\\n" and not ignored:\n'
                                 '        globals()["ignored"] = 1\n'
                                 '        continue\n'
                                 '    buf = "" if c in "\\r\\n" else buf + c', 1)    # the first Enter is ignored
FAKE_BOX_TO_MENU = FAKE_BOX.replace('buf = "" if c in "\\r\\n" else buf + c',
                                    'buf = "1. Yes" if c in "\\r\\n" else buf + c', 1)  # Enter opens a menu
FAKE_BOX_STUCK = FAKE_BOX.replace('buf = "" if c in "\\r\\n" else buf + c',
                                  'buf = buf if c in "\\r\\n" else buf + c', 1)    # busy: Enter never clears it
FAKE_BOX_DRAFT = FAKE_BOX.replace('buf = ""', 'buf = "my own draft"', 1)
FAKE_BOX_TRUNCATING = FAKE_BOX.replace('else buf + c', 'else (buf + c)[:12]', 1)   # keeps only part of the steer
FAKE_MENU = """import os, sys, tty
tty.setraw(0)
sys.stdout.write({rule!r} + "\\r\\n\\u276f 1. Yes\\r\\n  2. No\\r\\n" + {rule!r} + "\\r\\n")
sys.stdout.flush()
while True:
    os.read(0, 1)
"""


def _fake_claude(tmp_path, sock, source, session="w10"):
    fake = tmp_path / f"fake_{session}.py"
    fake.write_text(source.format(rule=RULE))
    writer = _session(sock, session, ["bash", "-c", f"exec -a claude {sys.executable} {fake}"])
    _wait_cmd(sock, writer, "claude")
    _tmux(sock, "set-environment", "-t", f"={session}", "IMPOSSIBLE_OS_WRITER_PANE", writer)
    return _registry_root(tmp_path, [{"number": 10, "name": "mechanics", "kind": "session", "engine": "claude",
                                      "repository": "../m", "session": session, "server": sock}])


def _steer(tmp_path, root, target="mechanics"):
    return subprocess.run(["bash", str(SCRIPTS / "watcher/steer.sh"), target, "hello"],
                          env=_steer_env(tmp_path, root), capture_output=True, text=True, timeout=60)


def test_steer_to_a_claude_writer_is_delivered_when_seen_in_its_box_then_gone(tmp_path, servers):
    root = _fake_claude(tmp_path, servers("steerc"), FAKE_BOX)
    r = _steer(tmp_path, root)
    assert r.returncode == 0 and "delivered to mechanics" in r.stdout, r.stderr + r.stdout
    assert "mechanics: hello" in (root / ".claude/overnight/watcher/steering.log").read_text()


def test_steer_into_a_claude_selection_menu_types_nothing(tmp_path, servers):
    root = _fake_claude(tmp_path, servers("steerm"), FAKE_MENU)
    r = _steer(tmp_path, root)
    assert r.returncode == 1 and "nothing typed" in r.stderr, r.stderr + r.stdout   # the menu is not an empty box
    assert not (root / ".claude/overnight/watcher/steering.log").exists()


def test_a_tmux_that_cannot_be_asked_reads_unresolved_never_stopped(tmp_path, monkeypatch):
    shut = tmp_path / "shut"
    shut.mkdir(mode=0o000)                           # a socket directory tmux cannot enter: not proof of absence
    try:
        root = _registry_root(tmp_path, [{"number": 10, "name": "mechanics", "kind": "session", "engine": "claude",
                                          "repository": "../m", "session": "s10", "server": str(shut / "s.sock")}])
        monkeypatch.setattr(panes.lanes, "read_life", lambda ln: ({}, False))
        row = next(r for r in panes.status_rows(root) if r[1] == "mechanics")
        assert row[3].startswith("unresolved: cannot tell"), row
    finally:
        shut.chmod(0o700)


def test_a_damaged_lane_record_reads_unresolved(tmp_path, monkeypatch):
    root = _registry_root(tmp_path, [])
    monkeypatch.setattr(panes.lanes, "read_life", lambda ln: ({}, ln == "lane-2"))
    row = next(r for r in panes.status_rows(root) if r[1] == "lane-2")
    assert row[3].startswith("unresolved: cannot tell"), row


def test_a_writer_is_not_steered_while_its_number_s_other_writer_cannot_be_read(tmp_path, servers, monkeypatch):
    sock = servers("compete")
    agy = str(servers.bin / "agy")
    lane = _session(sock, "impossible-os-lane-2-x", [agy, "600"])
    _wait_cmd(sock, lane, "agy")
    shut = tmp_path / "shut"
    shut.mkdir(mode=0o000)                           # lane 2's Codex session sits where tmux cannot be asked
    try:
        life = {"writer": {"socket": sock, "session": "impossible-os-lane-2-x", "pane": lane}}
        monkeypatch.setattr(panes.lanes, "read_life", lambda ln: (life if ln == "lane-2" else {}, False))
        root = _registry_root(tmp_path, [{"number": 2, "name": "lane-2-codex", "kind": "session", "engine": "codex",
                                          "repository": "../c", "session": "c2", "server": str(shut / "s.sock")}])
        for target in ("2", "lane-2"):
            got, why = panes.resolve(target, root)
            assert got is None and "other writer cannot be read" in why, why
    finally:
        shut.chmod(0o700)


def test_a_box_that_cannot_be_read_after_enter_is_unverified(tmp_path, servers):
    root = _fake_claude(tmp_path, servers("steerr"), FAKE_BOX_THEN_MENU)
    r = _steer(tmp_path, root)
    assert r.returncode == 3 and "submitted, unverified" in r.stderr, r.stderr + r.stdout
    assert "mechanics: (submitted, unverified) hello" in (root / ".claude/overnight/watcher/steering.log").read_text()


def test_bad_campaign_fields_never_crash_the_digest_or_pick_a_pane(tmp_path, servers):
    sock, writer, pid, root, build = _campaign_fixture(tmp_path, servers)
    for bad in ('["agy"]', '{"x": 1}'):
        (build / "unattended-launch.json").write_text(
            f'{{"session": "r", "tmux_session": "impossible-brand-run", "pid": {pid}, "agent": {bad}}}')
        rows = panes.status_rows(root)                                    # never raises
        assert len([r for r in rows if r[0] != "main"]) >= 16
        ident, _ = panes.identify("brand", root)
        assert ident is None or ident["engine"] == ""
    for bad in ('"1"', "true", "-5"):
        (build / "unattended-launch.json").write_text(
            f'{{"session": "r", "tmux_session": "impossible-brand-run", "pid": {pid}}}')
        (build / "unattended-run.json").write_text(
            f'{{"session": "r", "tmux_session": "impossible-brand-run", "pgid": {bad}}}')
        got, why = panes.resolve("brand", root)
        assert got is None and "invalid pgid" in why, why
    (build / "unattended-run.json").unlink()


def test_an_uncertain_or_starting_lane_writer_reads_unresolved(tmp_path, monkeypatch):
    root = _registry_root(tmp_path, [])
    records = {"lane-2": {"writer_uncertain": True}, "lane-3": {"writer": {"socket": "/s", "session": "x"}}}
    monkeypatch.setattr(panes.lanes, "read_life", lambda ln: (records.get(ln, {}), False))
    rows = {r[1]: r for r in panes.status_rows(root)}
    assert rows["lane-2"][3].startswith("unresolved: cannot tell"), rows["lane-2"]
    assert rows["lane-3"][3].startswith("unresolved: cannot tell"), rows["lane-3"]
    assert rows["lane-1"][3].startswith("stopped"), rows["lane-1"]


def test_a_damaged_or_blocking_main_record_never_hides_the_numbered_rows(tmp_path, monkeypatch):
    import time
    root = _registry_root(tmp_path, [])
    monkeypatch.setattr(panes.lanes, "read_life", lambda ln: ({}, False))
    ident = root / ".claude/state/run-identity"
    ident.write_text("/tmp/s\x00ck\nimpossible-os-run\n")
    rows = panes.status_rows(root)
    assert rows[0][3].startswith("unresolved") and len(rows) >= 17
    ident.unlink()
    os.mkfifo(ident)                                  # a FIFO at the record's path: read without blocking
    t = time.monotonic()
    rows = panes.status_rows(root)
    assert time.monotonic() - t < 10 and rows[0][3].startswith("unresolved")


def test_a_null_process_field_is_refused_not_ignored(tmp_path, servers):
    sock, writer, pid, root, build = _campaign_fixture(tmp_path, servers)
    for claim_pid, marker_pgid in ((pid, "null"), ("null", pid)):
        (build / "unattended-launch.json").write_text(
            f'{{"session": "r", "tmux_session": "impossible-brand-run", "pid": {claim_pid}}}')
        (build / "unattended-run.json").write_text(
            f'{{"session": "r", "tmux_session": "impossible-brand-run", "pgid": {marker_pgid}}}')
        got, why = panes.resolve("brand", root)
        assert got is None and "invalid" in why, why


def _shim(tmp_path, fail_from):
    """A tmux on PATH that logs send-keys and fails every capture-pane from the FAIL_FROM-th on (1-based)."""
    shim = tmp_path / "shim"
    shim.mkdir()
    real = shutil.which("tmux")
    (shim / "tmux").write_text(
        "#!/bin/sh\n"
        f'case " $* " in *" send-keys "*) echo "$*" >> "{tmp_path}/keys.log" ;; esac\n'
        f'case " $* " in *" capture-pane "*) n=$(($(cat "{tmp_path}/captures" 2>/dev/null || echo 0) + 1)); '
        f'echo $n > "{tmp_path}/captures"; [ "$n" -ge {fail_from} ] && exit 1 ;; esac\n'
        f'exec "{real}" "$@"\n')
    (shim / "tmux").chmod(0o755)
    return shim


def test_a_failed_capture_is_not_delivered(tmp_path, servers):
    for fail_from, enters in ((1, 0), (2, 0)):        # before typing, once typed: nothing went in
        case = tmp_path / f"c{fail_from}"
        case.mkdir()
        root = _fake_claude(case, servers(f"steerf{fail_from}"), FAKE_BOX, session=f"w{fail_from}")
        env = {**_steer_env(tmp_path, root), "PATH": f"{_shim(case, fail_from)}:{tmp_path / 'bin'}:{os.environ['PATH']}"}
        r = subprocess.run(["bash", str(SCRIPTS / "watcher/steer.sh"), "mechanics", "hello"], env=env,
                           capture_output=True, text=True, timeout=60)
        assert r.returncode == 1 and "not delivered" in r.stderr, r.stderr + r.stdout
        keys = (case / "keys.log").read_text().splitlines() if (case / "keys.log").exists() else []
        assert sum(k.rstrip().endswith("Enter") for k in keys) == enters, keys
        assert not (root / ".claude/overnight/watcher/steering.log").exists()


def test_a_run_identity_run_sh_would_reject_is_not_main(tmp_path, servers):
    sock = servers("ident")
    node = str(servers.bin / "node")
    writer = _session(sock, "impossible-os-mechanics", [node, "600"])
    _wait_cmd(sock, writer, "node")
    _tmux(sock, "set-environment", "-t", "=impossible-os-mechanics", "IMPOSSIBLE_OS_WRITER_PANE", writer)
    root = tmp_path / "r"
    (root / ".claude/state").mkdir(parents=True)
    (root / ".claude/state/run-identity").write_text(f"{sock}\nimpossible-os-mechanics\n")   # two lines: truncated
    got, why = panes.resolve_main(root)
    assert got is None and "no run identity" in why
    (root / ".claude/state/run-identity").write_text(f"{sock}\nimpossible-os-mechanics\nimpossible-os-heartbeat\n")
    assert panes.resolve_main(root)[0] == (sock, "impossible-os-mechanics", writer)


def test_a_box_holding_an_operator_s_draft_gets_nothing_typed(tmp_path, servers):
    root = _fake_claude(tmp_path, servers("steerdr"), FAKE_BOX_DRAFT)
    r = _steer(tmp_path, root)
    assert r.returncode == 1 and "nothing typed" in r.stderr, r.stderr + r.stdout
    assert not (root / ".claude/overnight/watcher/steering.log").exists()


def test_a_steer_that_does_not_land_whole_is_left_unsubmitted(tmp_path, servers):
    root = _fake_claude(tmp_path, servers("steert"), FAKE_BOX_TRUNCATING)
    r = _steer(tmp_path, root)
    assert r.returncode == 3 and "left unsubmitted" in r.stderr, r.stderr + r.stdout
    assert "mechanics: (typed, not submitted) hello" in (root / ".claude/overnight/watcher/steering.log").read_text()


def test_a_box_check_that_crashes_after_enter_is_submitted_unverified(tmp_path, servers):
    root = _fake_claude(tmp_path, servers("steerv"), FAKE_BOX)
    shim = tmp_path / "pyshim"
    shim.mkdir()
    real = shutil.which("python3")
    (shim / "python3").write_text(                  # the third --box check (after Enter) dies as an import error would
        "#!/bin/sh\n"
        f'case " $* " in *" --box "*) n=$(($(cat "{tmp_path}/checks" 2>/dev/null || echo 0) + 1)); '
        f'echo $n > "{tmp_path}/checks"; [ "$n" -ge 3 ] && {{ echo Traceback >&2; exit 1; }} ;; esac\n'
        f'exec "{real}" "$@"\n')
    (shim / "python3").chmod(0o755)
    env = {**_steer_env(tmp_path, root), "PATH": f"{shim}:{tmp_path / 'bin'}:{os.environ['PATH']}"}
    r = subprocess.run(["bash", str(SCRIPTS / "watcher/steer.sh"), "mechanics", "hello"], env=env,
                       capture_output=True, text=True, timeout=60)
    assert r.returncode == 3 and "submitted, unverified" in r.stderr, r.stderr + r.stdout   # an Enter went in
    assert "mechanics: (submitted, unverified) hello" in (root / ".claude/overnight/watcher/steering.log").read_text()


def _keys(case):
    log = case / "keys.log"
    return log.read_text().splitlines() if log.exists() else []


def test_enter_is_pressed_again_only_while_the_box_still_holds_the_steer(tmp_path, servers):
    for source, code, enters in ((FAKE_BOX_SLOW, 0, 2), (FAKE_BOX_TO_MENU, 3, 1)):
        case = tmp_path / f"e{enters}"
        case.mkdir()
        root = _fake_claude(case, servers(f"steere{enters}"), source, session=f"e{enters}")
        env = {**_steer_env(tmp_path, root), "PATH": f"{_shim(case, 99)}:{tmp_path / 'bin'}:{os.environ['PATH']}"}
        r = subprocess.run(["bash", str(SCRIPTS / "watcher/steer.sh"), "mechanics", "hello"], env=env,
                           capture_output=True, text=True, timeout=60)
        assert r.returncode == code, r.stderr + r.stdout
        assert sum(k.rstrip().endswith("Enter") for k in _keys(case)) == enters, _keys(case)


def test_an_antigravity_writer_gets_alt_m_and_codex_does_not(tmp_path, servers):
    for engine, name in (("agy", "agy"), ("codex", "codex")):
        case = tmp_path / engine
        case.mkdir()
        sock = servers(f"eng{engine}")
        exe = case / name
        shutil.copy(shutil.which("sleep"), exe)
        writer = _session(sock, f"s-{engine}", [str(exe), "600"])
        _wait_cmd(sock, writer, name)
        _tmux(sock, "set-environment", "-t", f"=s-{engine}", "IMPOSSIBLE_OS_WRITER_PANE", writer)
        root = _registry_root(case, [{"number": 9, "name": "w9", "kind": "session", "engine": engine,
                                      "repository": "../c", "session": f"s-{engine}", "server": sock}])
        env = {**_steer_env(tmp_path, root), "PATH": f"{_shim(case, 99)}:{tmp_path / 'bin'}:{os.environ['PATH']}"}
        r = subprocess.run(["bash", str(SCRIPTS / "watcher/steer.sh"), "w9", "hello"], env=env,
                           capture_output=True, text=True, timeout=60)
        assert r.returncode == 3, r.stderr + r.stdout
        sent = [k.split()[-1] for k in _keys(case)]
        assert sent[-2:] == (["Enter", "M-m"] if engine == "agy" else sent[-2:]) and ("M-m" in sent) == (engine == "agy"), sent


def test_two_steers_to_one_writer_never_interleave(tmp_path, servers):
    sock = servers("conc")
    exe = tmp_path / "codex"
    shutil.copy(shutil.which("sleep"), exe)
    writer = _session(sock, "s-c", [str(exe), "600"])
    _wait_cmd(sock, writer, "codex")
    _tmux(sock, "set-environment", "-t", "=s-c", "IMPOSSIBLE_OS_WRITER_PANE", writer)
    root = _registry_root(tmp_path, [{"number": 9, "name": "w9", "kind": "session", "engine": "codex",
                                      "repository": "../c", "session": "s-c", "server": sock}])
    env = {**_steer_env(tmp_path, root), "PATH": f"{_shim(tmp_path, 99)}:{tmp_path / 'bin'}:{os.environ['PATH']}"}
    procs = [subprocess.Popen(["bash", str(SCRIPTS / "watcher/steer.sh"), t, f"steer-{t}"], env=env,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) for t in ("w9", "9")]
    for p in procs:
        p.wait(timeout=90)
    keys = [k.split()[-1] for k in _keys(tmp_path)]
    assert [p.returncode for p in procs] == [3, 3], [p.stderr.read() for p in procs]
    assert keys == [keys[0], "Enter", keys[2], "Enter"] and {keys[0], keys[2]} == {"steer-w9", "steer-9"}, keys


AGY_CAMPAIGN = {"agent": "agy", "session": "r", "tmux_session": "impossible-brand-run"}


def test_an_antigravity_campaign_steer_ends_with_alt_m_and_fails_without_it(tmp_path, servers):
    import json as _json
    sock = servers("campagy")
    exe = tmp_path / "agy"
    shutil.copy(shutil.which("sleep"), exe)
    writer = _session(sock, "impossible-brand-run", [str(exe), "600"])
    _wait_cmd(sock, writer, "agy")
    pid = int(_tmux(sock, "display-message", "-p", "-t", writer, "#{pane_pid}").strip())
    root = _registry_root(tmp_path, [{"number": 16, "name": "brand", "kind": "campaign", "engine": "claude",
                                      "repository": "../brand", "session": "impossible-brand-run", "server": sock}])
    (tmp_path / "brand/build").mkdir(parents=True)
    (tmp_path / "brand/build/unattended-launch.json").write_text(_json.dumps({**AGY_CAMPAIGN, "pid": pid}))
    (tmp_path / "brand/build/unattended-run.json").write_text(_json.dumps({**AGY_CAMPAIGN, "pgid": os.getpgid(pid)}))
    for fail, code in (("", 3), ("M-m", 1)):
        case = tmp_path / f"k{code}"
        case.mkdir()
        shim = _shim(case, 99)
        if fail:                                      # the shim fails the send-keys that carries Alt+M
            text = (shim / "tmux").read_text().replace(
                'exec "', 'case " $* " in *" M-m "*) exit 1 ;; esac\nexec "', 1)
            (shim / "tmux").write_text(text)
        log = root / ".claude/overnight/watcher/steering.log"
        before = log.read_text() if log.exists() else ""
        env = {**_steer_env(tmp_path, root), "PATH": f"{shim}:{tmp_path / 'bin'}:{os.environ['PATH']}"}
        r = subprocess.run(["bash", str(SCRIPTS / "watcher/steer.sh"), "brand", "hello"], env=env,
                           capture_output=True, text=True, timeout=60)
        assert r.returncode == code, r.stderr + r.stdout
        sent = [k.split()[-1] for k in _keys(case)]
        assert sent == ["hello", "Enter", "M-m"], sent                 # in order; the failing case's Alt+M was tried
        if not fail:
            assert "brand: (typed, unverified) hello" in log.read_text()
        else:
            assert (log.read_text() if log.exists() else "") == before


def test_a_steer_ending_in_a_semicolon_reaches_the_pane_whole(tmp_path, servers):
    sock = servers("semi")
    writer = _session(sock, "s-c", ["bash", "-c", "exec -a codex cat"])
    _wait_cmd(sock, writer, "codex")
    _tmux(sock, "set-environment", "-t", "=s-c", "IMPOSSIBLE_OS_WRITER_PANE", writer)
    root = _registry_root(tmp_path, [{"number": 9, "name": "w9", "kind": "session", "engine": "codex",
                                      "repository": "../c", "session": "s-c", "server": sock}])
    r = subprocess.run(["bash", str(SCRIPTS / "watcher/steer.sh"), "w9", "use a\\;;"], env=_steer_env(tmp_path, root),
                       capture_output=True, text=True, timeout=60)
    assert r.returncode == 3, r.stderr + r.stdout
    assert "[Watcher] use a\\;;" in _tmux(sock, "capture-pane", "-p", "-t", writer), _tmux(sock, "capture-pane", "-p", "-t", writer)


def test_a_stalled_server_ends_the_delivery_and_frees_the_lock(tmp_path, servers):
    import time
    root = _fake_claude(tmp_path, servers("stall"), FAKE_BOX)
    shim = tmp_path / "stallshim"
    shim.mkdir()
    real = shutil.which("tmux")
    (shim / "tmux").write_text(f'#!/bin/sh\ncase " $* " in *" capture-pane "*) exec sleep 600 ;; esac\nexec "{real}" "$@"\n')
    (shim / "tmux").chmod(0o755)
    env = {**_steer_env(tmp_path, root), "PATH": f"{shim}:{tmp_path / 'bin'}:{os.environ['PATH']}",
           "STEER_DEADLINE_SECS": "3"}
    t = time.monotonic()
    r = subprocess.run(["bash", str(SCRIPTS / "watcher/steer.sh"), "mechanics", "hello"], env=env,
                       capture_output=True, text=True, timeout=60)
    assert r.returncode == 1 and time.monotonic() - t < 20, (r.stderr, time.monotonic() - t)
    import fcntl
    with open(root / ".claude/overnight/watcher/locks/steer-mechanics.lock", "w") as fh:
        fcntl.flock(fh, fcntl.LOCK_EX | fcntl.LOCK_NB)                 # free again


def test_one_stalled_server_costs_one_timeout_per_snapshot(tmp_path, monkeypatch):
    sock = str(tmp_path / "stalled.sock")
    root = _registry_root(tmp_path, [
        {"number": 9, "name": "a", "kind": "session", "engine": "codex", "repository": "../a", "session": "sa", "server": sock},
        {"number": 10, "name": "b", "kind": "session", "engine": "codex", "repository": "../b", "session": "sb", "server": sock}])
    monkeypatch.setattr(panes.lanes, "read_life", lambda ln: ({}, False))
    calls = []
    real = subprocess.run

    def fake_run(cmd, *a, **kw):
        if cmd[:3] == ["tmux", "-S", sock]:
            calls.append(cmd)
            raise subprocess.TimeoutExpired(cmd, 10)
        return real(cmd, *a, **kw)
    monkeypatch.setattr(panes.subprocess, "run", fake_run)
    rows = {r[1]: r for r in panes.status_rows(root)}
    assert len(calls) == 1, calls
    assert rows["a"][3].startswith("unresolved") and rows["b"][3].startswith("unresolved")
    assert panes._STALLED is None                                     # steering probes stay fresh


def test_a_hung_resolver_ends_the_steer_at_the_delivery_deadline(tmp_path, servers):
    import time
    root = _fake_claude(tmp_path, servers("hungres"), FAKE_BOX)
    shim = tmp_path / "resshim"
    shim.mkdir()
    real = shutil.which("python3")
    (shim / "python3").write_text(f'#!/bin/sh\ncase " $* " in *" --resolve "*) exec sleep 600 ;; esac\nexec "{real}" "$@"\n')
    (shim / "python3").chmod(0o755)
    env = {**_steer_env(tmp_path, root), "PATH": f"{shim}:{tmp_path / 'bin'}:{os.environ['PATH']}",
           "STEER_DEADLINE_SECS": "3"}
    t = time.monotonic()
    r = subprocess.run(["bash", str(SCRIPTS / "watcher/steer.sh"), "mechanics", "hello"], env=env,
                       capture_output=True, text=True, timeout=60)
    assert r.returncode == 1 and "deadline" in r.stderr and time.monotonic() - t < 15, (r.stderr, time.monotonic() - t)


def test_the_default_listing_asks_a_stalled_server_once_and_a_later_stall_unseats_a_live_row(tmp_path, monkeypatch, capsys):
    sock = str(tmp_path / "stalled.sock")
    root = _registry_root(tmp_path, [
        {"number": 9, "name": "a", "kind": "session", "engine": "codex", "repository": "../a", "session": "sa", "server": sock},
        {"number": 10, "name": "b", "kind": "session", "engine": "codex", "repository": "../b", "session": "sb", "server": sock}])
    monkeypatch.setattr(panes, "_root", lambda: root)
    monkeypatch.setattr(panes.lanes, "read_life", lambda ln: ({}, False))
    calls = []
    real = subprocess.run

    def fake_run(cmd, *a, **kw):
        if cmd[:3] == ["tmux", "-S", sock]:
            calls.append(cmd)
            raise subprocess.TimeoutExpired(cmd, 10)
        return real(cmd, *a, **kw)
    monkeypatch.setattr(panes.subprocess, "run", fake_run)
    panes.main([])
    assert len(calls) == 1 and panes._STALLED is None, calls
    # A row that resolved live before its server stalled is reported unresolved, not handed to check.sh to capture.
    monkeypatch.setattr(panes, "_status_rows", lambda r: (panes._STALLED.add(sock),
                                                           [("9", "a", "session", "live", sock, "%1")])[1])
    assert panes.status_rows(root)[0][3].startswith("unresolved: tmux on")


def test_a_listing_reads_the_registry_and_each_writer_once(tmp_path, monkeypatch):
    root = _registry_root(tmp_path, [{"number": 5, "name": "lane-5-codex", "kind": "session", "engine": "codex",
                                      "repository": "../c", "session": "c5", "server": str(tmp_path / "s.sock")}])
    monkeypatch.setattr(panes, "_root", lambda: root)
    monkeypatch.setattr(panes.lanes, "read_life", lambda ln: ({}, False))
    loads, resolved = [], []
    real_rows, real_writer = panes.lane_registry.rows, panes._resolve_writer
    monkeypatch.setattr(panes.lane_registry, "rows", lambda r: loads.append(1) or real_rows(r))
    monkeypatch.setattr(panes, "_resolve_writer", lambda w, r: resolved.append(w["name"]) or real_writer(w, r))
    panes.main([])
    assert len(loads) == 1 and len(resolved) == len(set(resolved)), (len(loads), resolved)
    assert panes._SNAP is None and panes._STALLED is None


def test_a_capture_that_fails_after_enter_is_submitted_unverified(tmp_path, servers):
    root = _fake_claude(tmp_path, servers("steerafter"), FAKE_BOX)
    env = {**_steer_env(tmp_path, root), "PATH": f"{_shim(tmp_path, 3)}:{tmp_path / 'bin'}:{os.environ['PATH']}"}
    r = subprocess.run(["bash", str(SCRIPTS / "watcher/steer.sh"), "mechanics", "hello"], env=env,
                       capture_output=True, text=True, timeout=60)
    assert r.returncode == 3 and "submitted, unverified" in r.stderr, r.stderr + r.stdout
    assert sum(k.rstrip().endswith("Enter") for k in _keys(tmp_path)) == 1
    assert "mechanics: (submitted, unverified) hello" in (root / ".claude/overnight/watcher/steering.log").read_text()


def test_wide_characters_count_as_two_columns_at_the_box_edge():
    wide = "\u6f22" * 14                                                # 28 columns, 14 characters
    row = "\u276f " + wide + " lane-1"                                  # reaches the 40-column edge only in columns
    assert panes._cols(row) >= 37 and len(row) < 37
    screen = "\n".join([RULE, row, "  2", RULE])
    for steer in (wide + " lane-12", wide + " lane-1 2"):
        assert panes.box_state(screen, steer) == panes.OTHER, steer


def test_enter_retries_that_run_out_are_submitted_unverified(tmp_path, servers):
    root = _fake_claude(tmp_path, servers("stuck"), FAKE_BOX_STUCK)
    r = _steer(tmp_path, root)
    assert r.returncode == 3 and "submitted, unverified" in r.stderr, r.stderr + r.stdout
    assert "mechanics: (submitted, unverified) hello" in (root / ".claude/overnight/watcher/steering.log").read_text()


def test_every_digest_row_ends_even_for_a_blank_live_pane(tmp_path, servers):
    sock = servers("blank")
    pane = _session(sock, "blank", ["sleep", "600"])                   # a live pane with nothing on its screen
    rows = f"10\tmechanics\tsession\tlive\t{sock}\t{pane}\n11\t-\t-\tretired\t\t\n"
    r = subprocess.run(["bash", str(SCRIPTS / "watcher/digest-rows.sh")], input=rows, capture_output=True,
                       text=True, timeout=60)
    assert r.stdout.splitlines() == ["10 mechanics: (no text on screen)", "11 - (-): retired"], r.stdout


def test_a_digest_row_shows_the_lines_above_the_last(tmp_path, servers):
    """2026-12-14: lane-14's last line said "blocking wait" while the line above said why; the digest shows both."""
    sock = servers("tail")
    pane = _session(sock, "tail", ["bash", "-c", "printf 'one\\ntwo\\nthree\\nwhy it waits\\nblocking wait\\n'; sleep 600"])
    rows = f"14\tlane-14\tlane\tlive\t{sock}\t{pane}\n"
    import time
    time.sleep(1)
    r = subprocess.run(["bash", str(SCRIPTS / "watcher/digest-rows.sh")], input=rows, capture_output=True,
                       text=True, timeout=60)
    assert r.stdout.splitlines() == ["14 lane-14: blocking wait", "    | two", "    | three", "    | why it waits"], r.stdout


def test_a_wrapped_row_with_any_non_ascii_character_never_matches():
    row = "❯ " + "".join(chr(c) for c in range(0x3248, 0x3250)) + " check lane-1"
    screen = "\n".join([RULE, row, "  2", RULE])
    for steer in (row[2:] + "2", row[2:] + " 2"):
        assert panes.box_state(screen, steer) == panes.OTHER, steer
    one_row = "\n".join([RULE, "❯ café lane-12", RULE])                 # one row: no wrap to doubt
    assert panes.box_state(one_row, "café lane-12") == panes.HELD


def test_a_steer_stopped_after_its_enter_records_submitted_unverified(tmp_path, servers):
    import signal
    import time
    root = _fake_claude(tmp_path, servers("sigterm"), FAKE_BOX_STUCK)
    env = {**_steer_env(tmp_path, root), "PATH": f"{_shim(tmp_path, 99)}:{tmp_path / 'bin'}:{os.environ['PATH']}"}
    p = subprocess.Popen(["bash", str(SCRIPTS / "watcher/steer.sh"), "mechanics", "hello"], env=env,
                         stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    try:
        for _ in range(200):
            if any(k.rstrip().endswith("Enter") for k in _keys(tmp_path)):
                break
            time.sleep(0.05)
        p.send_signal(signal.SIGTERM)
        _, err = p.communicate(timeout=30)
    finally:
        if p.poll() is None:
            p.kill()
    assert p.returncode == 3 and "submitted, unverified" in err, (p.returncode, err)
    assert "mechanics: (submitted, unverified) hello" in (root / ".claude/overnight/watcher/steering.log").read_text()


def _stop_during(tmp_path, servers, source, slow_enter_from, label):
    """Run a steer whose Enter number SLOW_ENTER_FROM (1-based) hangs in flight, stop it there, return (rc, err, log)."""
    import signal
    import time
    root = _fake_claude(tmp_path, servers(label), source)
    shim = tmp_path / "slowshim"
    shim.mkdir()
    real = shutil.which("tmux")
    (shim / "tmux").write_text(
        "#!/bin/sh\n"
        f'case " $* " in *" Enter "*) n=$(($(cat "{tmp_path}/enters" 2>/dev/null || echo 0) + 1)); '
        f'echo $n > "{tmp_path}/enters"; [ "$n" -ge {slow_enter_from} ] && exec sleep 30 ;; esac\n'
        f'exec "{real}" "$@"\n')
    (shim / "tmux").chmod(0o755)
    env = {**_steer_env(tmp_path, root), "PATH": f"{shim}:{tmp_path / 'bin'}:{os.environ['PATH']}"}
    p = subprocess.Popen(["bash", str(SCRIPTS / "watcher/steer.sh"), "mechanics", "hello there"], env=env,
                         stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    try:
        for _ in range(300):
            if (tmp_path / "enters").exists() and int((tmp_path / "enters").read_text() or 0) >= slow_enter_from:
                break
            time.sleep(0.05)
        time.sleep(0.3)
        p.send_signal(signal.SIGTERM)
        _, err = p.communicate(timeout=60)
    finally:
        if p.poll() is None:
            p.kill()
    log = root / ".claude/overnight/watcher/steering.log"
    return p.returncode, err, log.read_text() if log.exists() else ""


def test_a_steer_stopped_inside_its_first_enter_records_its_own_text(tmp_path, servers):
    rc, err, log = _stop_during(tmp_path, servers, FAKE_BOX_STUCK, 1, "inflight")
    assert rc == 3 and log.splitlines()[-1].endswith("mechanics: (submitted, unverified) hello there"), (rc, err, log)


def test_a_steer_stopped_inside_a_retry_records_its_own_text(tmp_path, servers):
    rc, err, log = _stop_during(tmp_path, servers, FAKE_BOX_STUCK, 2, "retry")
    assert rc == 3 and log.splitlines()[-1].endswith("mechanics: (submitted, unverified) hello there"), (rc, err, log)


def test_a_fifo_at_the_steering_log_never_holds_the_steer_or_its_lock(tmp_path, servers):
    import fcntl
    import time
    root = _fake_claude(tmp_path, servers("logfifo"), FAKE_BOX)
    (root / ".claude/overnight/watcher").mkdir(parents=True, exist_ok=True)
    os.mkfifo(root / ".claude/overnight/watcher/steering.log")
    t = time.monotonic()
    r = _steer(tmp_path, root)
    assert r.returncode == 0 and "not a regular file" in r.stderr and time.monotonic() - t < 30, r.stderr
    with open(root / ".claude/overnight/watcher/locks/steer-mechanics.lock", "w") as fh:
        fcntl.flock(fh, fcntl.LOCK_EX | fcntl.LOCK_NB)


def test_a_fifo_swapped_in_with_a_reader_never_blocks_the_steer_log(tmp_path, servers):
    """A FIFO that has a reader opens fine without blocking; the opened descriptor is not a regular file, so nothing
    is written to it, and a full pipe can never hold the steer."""
    import time
    root = _fake_claude(tmp_path, servers("logswap"), FAKE_BOX)
    d = root / ".claude/overnight/watcher"
    d.mkdir(parents=True, exist_ok=True)
    os.mkfifo(d / "steering.log")
    reader = os.open(d / "steering.log", os.O_RDONLY | os.O_NONBLOCK)              # a reader that never reads
    try:
        t = time.monotonic()
        r = _steer(tmp_path, root)
        assert r.returncode == 0 and "not a regular file" in r.stderr and time.monotonic() - t < 30, r.stderr
        assert os.read(reader, 4096) == b""                                          # nothing went into the pipe
    finally:
        os.close(reader)


def test_a_stop_steer_to_main_is_refused_unless_the_operator_named_main(tmp_path):
    steer = str(SCRIPTS / "watcher/steer.sh")
    env = {**os.environ, "WATCHER_ROOT": str(tmp_path)}
    env.pop("STEER_OPERATOR_NAMED", None)
    r = subprocess.run(["bash", steer, "main", "Finish section 43, take no next section, then stop."], env=env,
                       capture_output=True, text=True, timeout=60)
    assert r.returncode == 1 and "needs the operator to have named main" in r.stderr, r.stderr
    r = subprocess.run(["bash", steer, "main", "Finish section 43, take no next section, then stop."],
                       env={**env, "STEER_OPERATOR_NAMED": "main"}, capture_output=True, text=True, timeout=60)
    assert "needs the operator to have named main" not in r.stderr
    r = subprocess.run(["bash", steer, "main", "Stop patching cases: replace the mechanism."], env=env,
                       capture_output=True, text=True, timeout=60)
    assert "needs the operator to have named main" not in r.stderr        # an ordinary steer is never refused


def test_a_stopped_campaign_on_a_live_server_reads_as_not_running(tmp_path, servers):
    # The server answers, the campaign's session is not on it: that is a stopped writer, never "cannot tell".
    sock = servers("camp")
    _session(sock, "something-else", [str(servers.bin / "node"), "600"])
    root = _registry_root(tmp_path, [{"number": 16, "name": "brand", "kind": "campaign", "engine": "claude",
                                      "repository": "../brand", "session": "impossible-brand-run", "server": sock}])
    got, why = panes.resolve("brand", root)
    assert got is None and "not running" in why and "cannot tell" not in why, why


def test_identify_reports_recorded_engine_after_map_flip(tmp_path, servers, monkeypatch):
    """When .conclave/lanes.toml flips lane 5's engine while the writer stays armed on its earlier engine,
    panes.identify reports the recorded running engine, not the new map engine."""
    sock = servers("l5eng")
    agy = str(servers.bin / "agy")
    pane = _session(sock, "impossible-os-lane-5-x", [agy, "600"])
    _wait_cmd(sock, pane, "agy")
    root = tmp_path / "repo"
    (root / ".conclave").mkdir(parents=True)
    (root / ".conclave/lanes.toml").write_text(
        'stale_secs = 180\ngenerated = ["COUNT.md", "README.md"]\n'
        '[lane.main]\nengine = "claude"\nmodel = "session"\nworktree = "."\npaths = []\noutput = "commits"\n'
        'role = "orchestrator"\nbranch = "main"\nlimits = {}\n'
        '[lane.lane-5]\nengine = "codex"\nmodels = { agy = "gemini-4-neon-medium", codex = "gpt-6.3-astra" }\n'
        'effort = "medium"\nworktree = "../w5"\npaths = []\noutput = "commits"\nrole = "worker"\n'
        'branch = "lane/lane-5"\nhelper = true\npile = ["spawned-by:*"]\nlimits = {}\n'
    )
    (root / ".conclave/registry.toml").write_text("")
    life = {"root": str(root), "armed": True, "engine": "agy", "model": "gemini-4-neon-medium",
            "writer": {"token": "t", "socket": sock, "session": "impossible-os-lane-5-x", "pane": pane}}
    monkeypatch.setattr(panes.lanes, "read_life", lambda lane: (life if lane == "lane-5" else {}, False))
    ident, why = panes.identify("lane-5", str(root))
    assert ident is not None and not why, why
    assert ident["engine"] == "agy" and ident["pane"] == pane, ident
