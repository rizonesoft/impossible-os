#!/usr/bin/env python3
"""Starts a stopped runner of a listed project (Brand, Fonts, SDK, a program in development) for another project's open Heliograph request, and tells the operator.

A systemd user timer runs one pass every 3 minutes (`install`). It spends no model: it reads the Heliograph log.
The operator allowed this start on 2026-12-16, as the one exception to "a run starts only when the owner starts it":

- only for an open request from another project, 5 minutes old, never to resume a run that ended early: a checkout
  with unfinished work is reported and left alone;
- never beside a live session in that checkout (the launcher's own writer check decides, `codex-runner.sh free`);
- a Codex runner that is open but has nothing left to do, such as one that waits for another project's work, is woken:
  one line typed into its empty prompt, once a request, and never over a draft or into a turn (operator, 2026-12-17);
- one start a request. A start that fails, or a session that ends with the request open, is reported, not repeated;
- `.conclave/on-call.toml` switches each project's starts on or off. Waking an open session starts no run, so it is
  always on.

The runner starts with CODEX_RUNNER_ON_CALL=1, in a window the operator sees, works the open requests only, and is
stopped here once they are closed and the checkout is clean and pushed. A request that waits 2 hours is reported once,
whatever the reason.

  on_call.py tick | status | install | remove
"""
import datetime
import fcntl
import json
import os
import pathlib
import re
import signal
import subprocess
import sys
import tomllib

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import sessions  # noqa: E402

ROOT = pathlib.Path(__file__).resolve().parents[2]
CONFIG = ROOT / ".conclave/on-call.toml"
STATE = pathlib.Path(os.environ.get("XDG_STATE_HOME") or pathlib.Path.home() / ".local/state") / "impossible-on-call"
UNIT = "impossible-on-call"
SETTLE_MIN = 5                                         # a sender may still correct or withdraw a new request
WAIT_MIN = 120
LONG_MIN = 360
KEEP_DAYS = 30
IDLE = "\u203a Ask Codex to do anything"                # Codex draws this only in an empty prompt


def idle(screen):
    """Whether a Codex screen shows a finished turn and an empty prompt. A draft replaces the prompt's text."""
    rows = [row.strip() for row in screen.splitlines() if row.strip()]
    prompts = [row for row in rows if row.startswith("\u203a")]
    return bool(prompts) and prompts[-1] == IDLE and "esc to interrupt" not in screen


# The ordinary toast is gone in 5 seconds (operator, 2026-12-16: "displayed, but briefly"). One that needs the operator
# stays until it is dismissed; the others stay 25 seconds. Both remain in the notification list.
TOAST = """
$null=[Windows.UI.Notifications.ToastNotificationManager,Windows.UI.Notifications,ContentType=WindowsRuntime]
$null=[Windows.Data.Xml.Dom.XmlDocument,Windows.Data.Xml.Dom.XmlDocument,ContentType=WindowsRuntime]
$x=[Windows.Data.Xml.Dom.XmlDocument]::new()
$x.LoadXml('<toast><visual><binding template="ToastGeneric"><text/><text/></binding></visual></toast>')
$t=$x.GetElementsByTagName("text")
$null=$t.Item(0).AppendChild($x.CreateTextNode($env:T_TITLE)); $null=$t.Item(1).AppendChild($x.CreateTextNode($env:T_TEXT))
if ($env:T_STAY) {
  $x.DocumentElement.SetAttribute("scenario","reminder")
  $a=$x.CreateElement("action"); $a.SetAttribute("activationType","system"); $a.SetAttribute("arguments","dismiss"); $a.SetAttribute("content","")
  $l=$x.CreateElement("actions"); $null=$l.AppendChild($a); $null=$x.DocumentElement.AppendChild($l)
} else { $x.DocumentElement.SetAttribute("duration","long") }
$app="{1AC14E77-02E7-4E5D-B744-2EB1AE5198B7}\\WindowsPowerShell\\v1.0\\powershell.exe"
$n=[Windows.UI.Notifications.ToastNotificationManager]::CreateToastNotifier($app)
$n.Show([Windows.UI.Notifications.ToastNotification]::new($x))"""
POWERSHELL = "/mnt/c/Windows/System32/WindowsPowerShell/v1.0/powershell.exe"


def run(cmd, timeout=60, **kw):
    """(rc, output). A command that cannot run or runs over is a failure with its reason, never an exception. One that
    runs over is ended with everything it started: a git left behind would go on holding the launcher's lock."""
    try:
        proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                                stdin=subprocess.DEVNULL, start_new_session=True, **kw)
    except OSError as exc:
        return 124, f"{type(exc).__name__}: {exc}"
    try:
        out, _ = proc.communicate(timeout=timeout)
        return proc.returncode, out.strip()
    except subprocess.TimeoutExpired:
        os.killpg(proc.pid, signal.SIGKILL)
        proc.communicate()
        return 124, f"{cmd[0]} did not finish in {timeout} s"


def windows_env(**extra):
    """A background service has no WSL_INTEROP of its own: the newest live socket reaches Windows."""
    env = dict(os.environ, **extra)
    if "WSL_INTEROP" not in env:
        socks = sorted(pathlib.Path("/run/WSL").glob("*_interop"), key=lambda p: p.stat().st_mtime)
        if socks:
            env["WSL_INTEROP"] = str(socks[-1])
    return env


class World:
    """Everything outside this file, so the rules are tested without a runner, a message store or Windows."""

    def now(self):
        return datetime.datetime.now(datetime.timezone.utc)

    def requests(self, lane):
        rc, out = run(["helio", "log", "--as", lane, "--json"])
        if rc:
            raise RuntimeError(f"helio log for {lane} failed: {out[:200]}")
        return [m for m in json.loads(out)["messages"] if m.get("kind") == "request" and m.get("to") == lane
                and not str(m.get("from", lane)).startswith(lane)]

    def launcher(self, repo, verb, timeout=120):
        env = dict(os.environ, CODEX_RUNNER_ON_CALL="1")
        return run(["bash", "-l", str(repo / "scripts/codex-runner.sh"), verb], timeout, cwd=repo, env=env)

    def wake(self, session, text):
        """Type TEXT into the listed Codex session SESSION when it is idle: "sent", "busy", or why it cannot be."""
        here = pathlib.Path(__file__).resolve().parent
        names = [e["name"] for e in sessions.load(ROOT) if e["session"] == session and e["engine"] == "codex"
                 and e["kind"] == "session"]
        if not names:
            return f"{session} is not a listed runner"
        rc, out = run([sys.executable, str(here / "panes.py"), "--resolve", names[0]])
        if rc:
            return out[-160:]
        _, sock, _, pane, *_ = out.split("\t")
        rc, screen = run(["tmux", "-S", sock, "capture-pane", "-p", "-t", pane], 10)
        if rc or not idle(screen):
            return "busy" if not rc else screen[-160:]
        rc, out = run(["bash", str(here / "steer.sh"), names[0], text])
        return "sent" if rc == 0 or (rc == 3 and "typed and submitted" in out) else out[-160:]

    def unfinished(self, repo):
        """What an earlier run left in the checkout, or "" when it is clean and pushed."""
        if (repo / ".git/codex-runner-row").is_file() and (repo / ".git/codex-runner-row").stat().st_size:
            return "a row in progress"
        # A run's logbook is saved only now and then: one left behind is no unfinished work, its next runner commits it.
        rc, out = run(["git", "-C", str(repo), "status", "--porcelain", "--", ".", ":(exclude)docs/phase-runs"])
        if rc or out:
            return "uncommitted changes" if not rc else "a checkout git cannot read"
        rc, out = run(["git", "-C", str(repo), "rev-list", "-1", "HEAD", "--not", "origin/main"])
        return "unpushed commits" if out and not rc else "a checkout git cannot read" if rc else ""

    def window(self, name, repo):
        distro = os.environ.get("WSL_DISTRO_NAME") or "Ubuntu"
        rc, out = run([POWERSHELL, "-NoProfile", "-NonInteractive", "-Command",
                       'Start-Process (Join-Path $env:LOCALAPPDATA "Microsoft\\WindowsApps\\wt.exe") -ArgumentList $env:W_ARGS'],
                      env=windows_env(WSLENV="W_ARGS", W_ARGS=f'--title "{name} on call" wsl.exe -d {distro} --cd "{repo}" '
                                      '-- bash -l scripts/codex-runner.sh attach'))
        return "" if rc == 0 else out[:200]

    def tell(self, title, text, stay=True):
        print(f"{title}: {text}")
        rc, out = run([POWERSHELL, "-NoProfile", "-NonInteractive", "-Command", TOAST],
                      env=windows_env(WSLENV="T_TITLE:T_TEXT:T_STAY", T_TITLE=title, T_TEXT=text,
                                  T_STAY="1" if stay else ""))
        if rc:
            print(f"notification not shown: {out[:200]}", file=sys.stderr)
        return rc == 0


def load_config(path=CONFIG, root=ROOT):
    projects = tomllib.loads(path.read_text(encoding="utf-8")).get("project", [])
    for p in projects:
        if set(p) != {"name", "lane", "repository", "enabled"} or not isinstance(p["enabled"], bool):
            raise ValueError(f"{path}: a project needs name, lane, repository and enabled (true or false): {p}")
        p["path"] = (root / p["repository"]).resolve()
    return projects


def minutes(world, stamp):
    return (world.now() - datetime.datetime.fromisoformat(stamp.replace("Z", "+00:00"))).total_seconds() / 60


def line(reqs):
    first = f"{reqs[0]['from'].split('/')[-1]} asks: {reqs[0]['subject']}"
    return first if len(reqs) == 1 else f"{first} (and {len(reqs) - 1} more)"


def once(world, seen, key, title, text):
    """Tell the operator one thing once. A notification Windows did not take is tried again at the next pass."""
    if key not in seen and world.tell(title, text):
        seen[key] = world.now().isoformat()


def report_waits(world, p, state, reqs):
    """Every request that has waited long is named once, whatever else was said about another one."""
    for r in sorted(reqs, key=lambda r: r["time"]):
        if r["state"] == "open" and minutes(world, r["time"]) >= WAIT_MIN and f"left {r['id']}" not in state["told"]:
            once(world, state["told"], f"wait {r['id']}", f"{p['name']} has a request waiting", line([r]))


def follow(world, p, state, reqs):
    """A runner this service started: stop it when its requests are closed, report it when it cannot get there."""
    act, seen, name = state["active"][p["name"]], state["told"], p["name"]
    rc, out = world.launcher(p["path"], "status")
    if rc:
        act["done"] = 0
        once(world, seen, f"status {act['since']}", f"{name} on call", f"Its state could not be read: {out[:120]}")
        return
    alive = re.search(r"^session: alive \((.+)\)$", out, re.M)
    ours = "started: on call" in out
    act["other"] = 0 if ours or not alive else act.get("other", 0) + 1
    if act["other"] == 1:                              # one unread marker is no proof of another session
        act["done"] = 0
        return
    if not ours:                                       # gone, or the operator's own session has taken its place
        del state["active"][name]
        mine = [r for r in reqs if (r["id"] in act["ids"] and r["state"] in ("open", "taken"))
                or (r["id"] in state["tried"] and r["state"] == "taken")]
        world.tell(f"{name} on call", f"Its session ended with a request open. {line(mine)}. Start it yourself."
                   if mine else "Finished. The requests are closed.", stay=bool(mine))
        return
    # Its work is every open request and every one it took, also one whose own start failed earlier.
    left = [r for r in reqs if r["state"] == "open"
            or (r["state"] == "taken" and (r["id"] in act["ids"] or r.get("session") == alive[1]))]
    for r in left:
        state["tried"].setdefault(r["id"], world.now().isoformat())
        if r["id"] not in act["ids"]:
            act["ids"].append(r["id"])
    if left or world.unfinished(p["path"]):
        act["done"] = 0
        if minutes(world, act["since"]) > LONG_MIN:
            once(world, seen, f"long {act['since']}", f"{name} on call", "Still working after 6 hours."
                 + (f" {line(left)}" if left else ""))
        report_waits(world, p, state, reqs)
        return
    act["done"] += 1                                   # passes in a row: the runner may be about to write again
    if act["done"] < 2:
        return
    rc, out = world.launcher(p["path"], "stop")
    if rc:
        once(world, seen, f"stop {act['since']}", f"{name} on call", f"Finished, but could not be closed: {out[:120]}")
        return
    del state["active"][name]
    refused = [r for r in reqs if r["id"] in act["ids"] and r["state"] == "refused"]
    if refused:                                        # its answer says why; often it wants the operator's own word
        world.tell(f"{name} refused a request", f"{line(refused)}. Its window is closed; the reason is in Heliograph.")
    else:
        world.tell(f"{name} on call", f"Finished and closed: {len(act['ids'])} request(s) done.", stay=False)


def wake(world, p, state, fresh):
    """The project's runner is open. An idle one is told of the requests, once each; a busy one reads them itself."""
    rc, out = world.launcher(p["path"], "status")
    alive = re.search(r"^session: alive \((.+)\)$", out, re.M) if rc == 0 else None
    got = world.wake(alive[1], f"Open requests to {p['lane']} are waiting: {', '.join(r['id'] for r in fresh)}. Take them "
                     "as your runner prompt says, then go on with any row that is ready again.") if alive else ""
    if got == "sent":
        for r in fresh:
            state["tried"][r["id"]] = world.now().isoformat()
        state["save"]()
        world.tell(f"{p['name']} goes on", line(fresh), stay=False)
    elif got not in ("", "busy"):                      # it may be at work and read the request itself: no early alarm
        for r in (r for r in fresh if minutes(world, r["time"]) >= WAIT_MIN):
            once(world, state["told"], f"left {r['id']}", f"{p['name']} has a request waiting",
                 f"{line([r])}. Its open session could not be woken: {got}")


def consider(world, p, state, reqs):
    name, seen = p["name"], state["told"]
    waiting = sorted((r for r in reqs if r["state"] == "open" and minutes(world, r["time"]) >= SETTLE_MIN),
                     key=lambda r: r["time"])
    fresh = [r for r in waiting if r["id"] not in state["tried"]]
    if fresh:
        rc, _out = world.launcher(p["path"], "free")
        if rc:
            wake(world, p, state, fresh)
        elif p["enabled"]:
            left = world.unfinished(p["path"])
            if left:
                for r in fresh:
                    once(world, seen, f"left {r['id']}", f"{name} has a request waiting",
                         f"{line([r])}. Not started: the checkout has {left}. Start the runner yourself.")
                report_waits(world, p, state, waiting)
                return
            for r in fresh:
                state["tried"][r["id"]] = world.now().isoformat()
            state["save"]()                            # before the start: a crash here never starts it twice
            rc, out = world.launcher(p["path"], "start")
            if rc:
                world.tell(f"{name} could not start", f"{line(fresh)}. {out[-160:]}")
                return
            state["active"][name] = {"ids": [r["id"] for r in fresh], "since": world.now().isoformat(), "done": 0}
            state["save"]()
            bad = world.window(name, p["path"])
            world.tell(f"{name} started on call", line(fresh) + (". Its window did not open." if bad else ""), stay=bool(bad))
            return
    report_waits(world, p, state, waiting)


def tick(world, projects, state):
    lanes = {p["lane"] for p in projects}              # only these projects may ask for a start
    for p in projects:
        try:
            reqs = [r for r in world.requests(p["lane"]) if r["from"] in lanes]
            (follow if p["name"] in state["active"] else consider)(world, p, state, reqs)
        except Exception as exc:  # one project's fault never hides another's request
            print(f"{p['name']}: {type(exc).__name__}: {exc}", file=sys.stderr)
    old = world.now() - datetime.timedelta(days=KEEP_DAYS)
    open_ids = {i for a in state["active"].values() for i in a["ids"]}
    for part in ("told",):                             # `tried` is kept: an old request must never start a second run
        state[part] = {k: v for k, v in state[part].items()
                       if datetime.datetime.fromisoformat(v) > old or k.split()[-1] in open_ids}


def load_state(path):
    state = {"tried": {}, "told": {}, "active": {}}
    if path.exists():
        state.update(json.loads(path.read_text(encoding="utf-8")))     # a damaged file stops the pass: see main

    def save():
        tmp = path.with_suffix(".tmp")
        tmp.write_text(json.dumps({k: v for k, v in state.items() if k != "save"}, indent=1), encoding="utf-8")
        os.replace(tmp, path)
    state["save"] = save
    return state


def install():
    units = pathlib.Path.home() / ".config/systemd/user"
    units.mkdir(parents=True, exist_ok=True)
    (units / f"{UNIT}.service").write_text(
        "[Unit]\nDescription=Impossible: start a stopped runner for another project's request\n\n[Service]\nType=oneshot\n"
        # The tmux server a first start creates must outlive this pass.
        f"KillMode=process\nExecStart=/usr/bin/bash -lc 'exec python3 {ROOT}/scripts/watcher/on_call.py tick'\n")
    (units / f"{UNIT}.timer").write_text(
        "[Unit]\nDescription=Impossible: look for requests to stopped runners every 3 minutes\n\n[Timer]\n"
        "OnBootSec=3min\nOnUnitActiveSec=3min\nAccuracySec=30s\n\n[Install]\nWantedBy=timers.target\n")
    for cmd in (["daemon-reload"], ["enable", "--now", f"{UNIT}.timer"]):
        rc, out = run(["systemctl", "--user", *cmd])
        if rc:
            print(out, file=sys.stderr)
            return 1
    print(f"installed: {UNIT}.timer")
    return 0


def main(argv):
    verb = argv[0] if len(argv) == 1 else ""
    if verb == "install":
        return install()
    if verb == "remove":
        rc, out = run(["systemctl", "--user", "disable", "--now", f"{UNIT}.timer"])
        print(out or "removed")
        return rc
    if verb not in ("tick", "status"):
        print(__doc__.strip().splitlines()[-1].strip(), file=sys.stderr)
        return 2
    STATE.mkdir(parents=True, exist_ok=True)
    with open(STATE / "lock", "w") as lock:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | (fcntl.LOCK_NB if verb == "tick" else 0))
        except BlockingIOError:
            return 0                                   # the pass before this one is still at work
        state, world = load_state(STATE / "state.json"), World()
        projects = load_config()
        if verb == "status":
            for p in projects:
                n = sum(r["state"] == "open" for r in world.requests(p["lane"]))
                print(f"{p['name']}: {'on' if p['enabled'] else 'off'}, {n} open, "
                      f"{'on call now' if p['name'] in state['active'] else 'not on call'}")
            return 0
        tick(world, projects, state)
        state["save"]()
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
