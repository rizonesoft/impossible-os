#!/usr/bin/env python3
"""Starts a stopped runner of a listed project (Brand, Fonts, SDK, a program in development) for another project's open Heliograph request, and tells the operator.

A systemd user timer runs one pass every 3 minutes (`install`). It spends no model: it reads the Heliograph log.
The operator allowed this start on 2026-12-16, as the one exception to "a run starts only when the owner starts it":

- only for an open request from another project, 5 minutes old, never to resume a run that ended early: a checkout
  with unfinished work is reported and left alone;
- never beside a live session in that checkout (the launcher's own writer check decides, `codex-runner.sh free`);
- it starts Gemini (Neon, medium), or Claude when Gemini has less than 20% of its usage left, or Codex when Claude has
  (operator, 2026-12-17; usage_left.py). When Codex has less too, nothing starts and Oliver gets one message
  through Cadence; the request is tried again at every pass, so it starts when a limit resets;
- a runner is always seen: it starts inside a window (on_call_window.sh), so no window means no runner, and a window that
  was closed while its runner works is opened again;
- a runner that is open stays the operator's: it is never replaced. One with nothing left to do, such as one that waits
  for another project's work, is woken where it is, whatever its engine: one line typed into its empty prompt, once a
  request, never over a draft or into a turn. With less than 20% of its usage left it is not, and Oliver says so;
- Codex has no such floor until the end of 2026-12-26 (operator, 2026-12-19);
- until the end of 2026-12-28 Claude goes first, then Gemini, then Codex (operator, 2026-12-22); the floors stay;
- one start a request. A start that fails, or a session that ends with the request open, is reported, not repeated;
- `.conclave/on-call.toml` switches each project on or off, and a project counts from the moment it is on, with nothing
  shipped yet. One that is off and has shipped nothing is left in peace. Its first run switches it on (operator,
  2026-12-16): the pass that sees its own session open writes `enabled = true` and asks the SDK for its current version.

An on-call runner works the open requests only, and is stopped here once they are closed and the checkout is clean and
pushed. A request that waits 6 hours is reported once, whatever the reason, unless its id stands in the roadmap of the
project it was sent to: that one is planned, and needs nobody (2026-12-23).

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
import panes  # noqa: E402
import sessions  # noqa: E402
import usage_left  # noqa: E402

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parents[1]
CONFIG = ROOT / ".conclave/on-call.toml"
STATE = pathlib.Path(os.environ.get("XDG_STATE_HOME") or pathlib.Path.home() / ".local/state") / "impossible-on-call"
UNIT = "impossible-on-call"
SETTLE_MIN = 5                                         # a sender may still correct or withdraw a new request
WAIT_MIN = 360                                         # the watcher is told after an hour and removes the cause; this long, it could not
LONG_MIN = 360
KEEP_DAYS = 30
WAITS = ("wait", "left")                               # the keys of a notification about a request nobody has taken
STARTING_MIN = 240                                     # a campaign checks its project first, in its window: Brand for hours
SDK = "impossible/apps"
WATCHER = "impossible/watcher"                         # its requests wake an open runner and never start a stopped one
LEAST = 20                                             # percent of its usage a runner must have left to be started
# No floor until then, in the operator's own time (operator, 2026-12-19, Telegram: "for the next week, please ignore the 20% for
# Codex limit"; past its limit Codex runs on credits he holds for it). It ends by itself.
NO_FLOOR = {"codex": datetime.datetime(2026, 12, 27, tzinfo=datetime.timezone(datetime.timedelta(hours=2)))}
ORDER = ("agy", "claude", "codex")             # Codex last: it costs the most, and every review needs it
# Another order until then (operator, 2026-12-22, to Oliver: "For the next week, let's start impossible projects in
# Claude"). It ends by itself, and ORDER holds again.
DATED_ORDER = (datetime.datetime(2026, 12, 29, tzinfo=datetime.timezone(datetime.timedelta(hours=2))),
               ("claude", "agy", "codex"))
LABEL = {"agy": "Gemini", "codex": "Codex", "claude": "Claude"}
CADENCE = pathlib.Path.home() / "cadence/bin/cadence"
# Each tool's prompt with nothing typed: Codex and Antigravity draw a hint there.
EMPTY = {"codex": ("\u203a Ask Codex to do anything",), "claude": ("\u276f",),
         "agy": (">", "> Auto mode: edits & safe commands auto-approved (shift+tab to cycle)")}


def idle(screen, engine):
    """Whether a runner's screen shows a finished turn, an empty prompt and nothing of its own still running (its
    timer aside). A draft, a menu or a working turn is never idle."""
    rows = [row.replace("\u00a0", " ").strip() for row in screen.splitlines() if row.strip()]
    prompts = [row for row in rows if row.startswith(EMPTY[engine][0][0])]
    if not prompts or prompts[-1] not in EMPTY[engine] or re.search(r"esc to (interrupt|cancel)", screen):
        return False
    if engine == "codex":
        return True
    tail = rows[-14:]
    if engine == "agy":
        return any("? for shortcuts" in row for row in tail) and not any(
            row.startswith("\u25cf [") and row.endswith("running") and "] cron " not in row for row in tail)
    return not re.search(r"\d+ shells? (still running)?|background tasks? still running", "\n".join(tail))


# The ordinary toast is gone in 5 seconds (operator, 2026-12-16: "displayed, but briefly"). One that needs the operator
# stays until it is dismissed, and nothing else is shown (operator, 2026-12-20).
TOAST = """
$null=[Windows.UI.Notifications.ToastNotificationManager,Windows.UI.Notifications,ContentType=WindowsRuntime]
$null=[Windows.Data.Xml.Dom.XmlDocument,Windows.Data.Xml.Dom.XmlDocument,ContentType=WindowsRuntime]
$x=[Windows.Data.Xml.Dom.XmlDocument]::new()
$x.LoadXml('<toast><visual><binding template="ToastGeneric"><text/><text/></binding></visual></toast>')
$t=$x.GetElementsByTagName("text")
$null=$t.Item(0).AppendChild($x.CreateTextNode($env:T_TITLE)); $null=$t.Item(1).AppendChild($x.CreateTextNode($env:T_TEXT))
$x.DocumentElement.SetAttribute("scenario","reminder")
$a=$x.CreateElement("action"); $a.SetAttribute("activationType","system"); $a.SetAttribute("arguments","dismiss"); $a.SetAttribute("content","")
$l=$x.CreateElement("actions"); $null=$l.AppendChild($a); $null=$x.DocumentElement.AppendChild($l)
$app="{1AC14E77-02E7-4E5D-B744-2EB1AE5198B7}\\WindowsPowerShell\\v1.0\\powershell.exe"
$n=[Windows.UI.Notifications.ToastNotificationManager]::CreateToastNotifier($app)
$m=[Windows.UI.Notifications.ToastNotification]::new($x)
if ($env:T_TAG) { $m.Tag=$env:T_TAG; $m.Group="requests" }
$n.Show($m)"""
# Takes a request's notification off the screen and out of the list, once somebody has taken the request.
CLEAR = """
$null=[Windows.UI.Notifications.ToastNotificationManager,Windows.UI.Notifications,ContentType=WindowsRuntime]
$app="{1AC14E77-02E7-4E5D-B744-2EB1AE5198B7}\\WindowsPowerShell\\v1.0\\powershell.exe"
foreach ($tag in $env:T_TAG.Split(",")) { [Windows.UI.Notifications.ToastNotificationManager]::History.Remove($tag,"requests",$app) }"""
POWERSHELL = "/mnt/c/Windows/System32/WindowsPowerShell/v1.0/powershell.exe"
# A Windows program started through a socket gets the environment of the session that owns it, and a window hands its Path
# to the next one: on 2026-12-23 two on-call windows had only Windows Terminal's folder. The registry holds the full Path.
FULL_PATH = ('$env:Path = [Environment]::GetEnvironmentVariable("Path", "Machine") + ";" + '
             '[Environment]::GetEnvironmentVariable("Path", "User"); ')


def run(cmd, timeout=60, text_in=None, **kw):
    """(rc, output). A command that cannot run or runs over is a failure with its reason, never an exception. One that
    runs over is ended with everything it started: a git left behind would go on holding the launcher's lock."""
    try:
        proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                                stdin=subprocess.PIPE if text_in is not None else subprocess.DEVNULL,
                                start_new_session=True, **kw)
    except OSError as exc:
        return 124, f"{type(exc).__name__}: {exc}"
    try:
        out, _ = proc.communicate(text_in, timeout=timeout)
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
    names = runs = None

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

    def usage(self):
        return usage_left.left()

    def status(self, repo, engine):
        """(rc, text) as `codex-runner.sh status` prints it: `session: alive (NAME)`, and `started: on call` when it is
        the one this service started. A campaign says so by the run id its window wrote down."""
        if engine == "codex":
            return self.launcher(repo, "status")
        rc, out = run([sys.executable, "scripts/unattended-run.py", "status"], cwd=repo)
        live = re.search(r"^run: live \(tmux session (.+)\)$", out, re.M)
        if rc or not live:
            return rc, "session: dead" if not rc else out
        mark = repo / ".git/on-call-session"
        ours = mark.is_file() and mark.read_text() == self.birth(live[1])
        return 0, f"session: alive ({live[1]})" + ("\nstarted: on call" if ours else "")

    def tmux(self, session, *ask):
        """The answer of the tmux server that has SESSION: a project's runs live on the default one or the kit's."""
        for where in (["-S", f"/tmp/tmux-{os.getuid()}/default"], ["-L", "conclave-unattended"]):
            rc, out = run(["tmux", *where, *ask, "-t", f"={session}"], 10)
            if rc == 0:
                return out
        return None

    def own_session(self, repo):
        """Whether one of REPO's own listed runs is open, by its tmux session's name; read once a pass for all projects."""
        if self.names is None:
            listed = [((ROOT / e["repository"]).resolve(), sessions.socket_of(e.get("server", "")), e["session"])
                      for e in sessions.load(ROOT) if e["kind"] in ("session", "campaign") and e.get("session")]
            self.names = {(server, n) for server in {s for _at, s, _n in listed}
                          for n in run(["tmux", "-S", server, "ls", "-F", "#{session_name}"], 10)[1].splitlines()}
            self.runs = listed
        return any(at == repo and (server, name) in self.names for at, server, name in self.runs)

    def ask_sdk(self, p):
        rc, out = run(["helio", "ask", SDK, f"{p['name']} has begun: send it the current SDK version", "--as", WATCHER],
                      text_in=f"The first run of {p['name']} is open, so its on-call is switched on. Send {p['lane']} an adopt "
                              "request for the newest SDK commit with a green Build, and every later one it needs.\n")
        if rc:
            print(f"The SDK was not asked for {p['name']}: {out[-200:]}", file=sys.stderr)
        return rc == 0

    def switch_on(self, name, path=None, dry=False):
        """Writes `enabled = true` in the block of NAME, and nothing else. DRY only proves that it can."""
        path = path or CONFIG
        text = path.read_text(encoding="utf-8")
        new, n = re.subn(rf'(^name = "{re.escape(name)}"[^\n]*\n(?:(?!\[\[).*\n)*?enabled = )false\b', r"\1true", text, flags=re.M)
        if n != 1 or not next(p for p in tomllib.loads(new)["project"] if p["name"] == name)["enabled"]:
            raise ValueError(f"{path}: no single switched-off block for {name}")
        if not dry:
            tmp = path.with_suffix(".tmp")
            tmp.write_text(new, encoding="utf-8")
            os.replace(tmp, path)

    def birth(self, session):
        """When SESSION was made. A run the operator resumes keeps its conversation, never its tmux session."""
        rows = self.tmux(session, "list-panes", "-s", "-F", "#{session_id} #{session_created}")
        return rows.splitlines()[0] if rows else "gone"

    def mark(self, repo):
        """The window that started a campaign notes which session is this service's own."""
        rc, out = run([sys.executable, "scripts/unattended-run.py", "status"], cwd=repo)
        live = re.search(r"^run: live \(tmux session (.+)\)$", out, re.M)
        if not rc and live:
            (repo / ".git/on-call-session").write_text(self.birth(live[1]))

    def stop(self, repo, engine):
        if engine == "codex":
            return self.launcher(repo, "stop")
        return run([sys.executable, "scripts/unattended-run.py", "stop"], 300, cwd=repo)

    def starting(self, repo, engine):
        """Whether the window may still be bringing the runner up: it takes the note away when it fails."""
        return (repo / ".git/on-call").exists()

    def start_said(self, repo):
        """Why the window's start failed, from what it kept (.git/on-call-start.log): its FAIL and refusal lines, short.
        "" when it kept nothing, as a Codex start does. The window is closed by the time anyone reads the notice."""
        try:
            lines = (repo / ".git/on-call-start.log").read_text(errors="replace").splitlines()
        except OSError:
            return ""
        # Each line keeps its head, where the check names itself: a cut from the end read "L check build" (2026-12-17).
        why = [ln.strip()[:140] for ln in lines if ln.startswith(("FAIL ", "start: "))]
        return " ".join(why)[:300]

    def note(self, repo, ids):
        """The one start the next window is good for."""
        self.forget(repo)
        (repo / ".git/on-call").write_text("\n".join(ids) + "\n")

    def forget(self, repo):
        for name in ("on-call", "on-call-used", "on-call-session"):
            (repo / ".git" / name).unlink(missing_ok=True)

    def seen(self, session):
        """Whether a window shows SESSION. One that cannot be asked is taken as shown: no second window on a doubt."""
        return self.tmux(session, "list-clients") != ""

    def open_runner(self, repo):
        """(session, engine, name, socket, pane) of the runner that is open in REPO, None when there is none this list
        knows, or why it cannot be told."""
        for entry in sessions.load(ROOT):
            if (ROOT / entry["repository"]).resolve() != repo or entry["kind"] not in ("session", "campaign"):
                continue
            rc, out = run([sys.executable, str(HERE / "panes.py"), "--resolve", entry["name"]])
            if rc == 0:
                name, sock, session, pane, _, engine = out.split("\t")
                return session, engine, name, sock, pane
            if "not running" not in out and "no run record" not in out:
                return out[-160:]
        return None

    def idle(self, runner):
        """"idle", "busy", or why it cannot be told."""
        rc, screen = run(["tmux", "-S", runner[3], "capture-pane", "-e", "-p", "-t", runner[4]], 10)
        # Only Claude Code's dim text is a suggestion; the other two draw a hint that EMPTY knows, dim or not.
        screen = panes.typed_only(screen) if runner[1] == "claude" else re.sub(r"\x1b\[[\d;:]*[A-Za-z]", "", screen)
        return screen[-160:] if rc else "idle" if idle(screen, runner[1]) else "busy"

    def type(self, runner, text):
        """Type TEXT into the runner's empty prompt: "" or why it did not go. The prompt is read again right before:
        the operator may have begun to type while the usage was asked."""
        if self.idle(runner) != "idle":
            return "busy"
        rc, out = run(["bash", str(HERE / "steer.sh"), runner[2], text])
        return "" if rc == 0 or (rc == 3 and "submitted" in out and "left unsubmitted" not in out) else out[-160:]

    def interrupted(self, repo):
        """A campaign that ended without its stop: the next start would take up its conversation, so it is not ours."""
        return "a run that ended early" if (repo / "build/unattended-run.json").exists() else ""

    def begun(self, repo):
        """Whether the project has shipped a section: a ticked row in its own plan. No plan to read says yes, so a request to
        a project that moved or broke is still told."""
        try:
            return bool(re.search(r"^\s*[|-] *\[x\]", (repo / "todo/implementation-plan.md").read_text(encoding="utf-8"), re.M))
        except (OSError, ValueError):                  # ValueError: a file that is not UTF-8
            return True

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

    def planned(self, repo, ident):
        """True when the request stands in the project's roadmap on main, here or on GitHub: its `Requested-by:` line. A
        roadmap git cannot read plans nothing, so the request is still reported."""
        for ref in ("refs/heads/main", "refs/remotes/origin/main"):      # a tag named main is not the branch
            if run(["git", "-C", str(repo), "grep", "-qwF", "-e", ident, ref, "--", "todo"])[0] == 0:
                return True
        return False

    def diverged(self, repo):
        """True when origin/main has commits this checkout lacks: a runner's push would be refused until they are merged.
        GitHub is asked first, for the copy of origin/main here may be old; when it cannot be, that copy answers."""
        run(["git", "-C", str(repo), "fetch", "-q", "origin", "main"], 60)
        rc, out = run(["git", "-C", str(repo), "rev-list", "-1", "origin/main", "--not", "HEAD"])
        return not rc and bool(out)

    def window(self, name, repo, engine, start=False):
        """Open a window that starts the runner or shows the one at work. "" or why it did not open."""
        distro = os.environ.get("WSL_DISTRO_NAME") or "Ubuntu"
        what = f'"{HERE}/on_call_window.sh" {engine}' if start else "scripts/codex-runner.sh attach"
        shell = f"bash -l {what}" if start or engine == "codex" else "python3 scripts/unattended-run.py attach"
        rc, out = run([POWERSHELL, "-NoProfile", "-NonInteractive", "-Command",
                       FULL_PATH + 'Start-Process (Join-Path $env:LOCALAPPDATA "Microsoft\\WindowsApps\\wt.exe") -ArgumentList $env:W_ARGS '
                       '-ErrorAction Stop'],
                      env=windows_env(WSLENV="W_ARGS", W_ARGS=f'--title "{name} on call ({LABEL[engine]})" wsl.exe -d {distro} '
                                      f'--cd "{repo}" -- {shell}'))
        return "" if rc == 0 else out[:200] or "Windows did not open it"

    def oliver(self, subject, text):
        """One message to Oliver Grant through Cadence, which holds the credentials. He settles it or tells the operator; an
        email beside it told the operator twice (2026-12-20)."""
        rc, out = run([str(CADENCE), "telegram", "say", "--from", "oliver-grant", f"{subject}\n\n{text}"], 90,
                      cwd=CADENCE.parents[1])
        if rc:
            print(f"The message to Oliver did not go: {out[-200:]}", file=sys.stderr)
        return rc == 0

    def clear(self, ids):
        return not run([POWERSHELL, "-NoProfile", "-NonInteractive", "-Command", CLEAR],
                       env=windows_env(WSLENV="T_TAG", T_TAG=",".join(ids)))[0]

    def tell(self, title, text, stay=True, tag=""):
        print(f"{title}: {text}")
        if not stay:                                   # it needs nobody: the journal has it, the operator is left in peace
            return True
        rc, out = run([POWERSHELL, "-NoProfile", "-NonInteractive", "-Command", TOAST],
                      env=windows_env(WSLENV="T_TITLE:T_TEXT:T_TAG", T_TITLE=title, T_TEXT=text, T_TAG=tag))
        if rc:
            print(f"notification not shown: {out[:200]}", file=sys.stderr)
        # The operator is often away from the screen: Oliver gets it too, and settles it or passes it on (operator, 2026-12-20).
        sent = self.oliver(title, text)
        return rc == 0 or sent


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
    kind, _, ident = key.partition(" ")
    if key not in seen and world.tell(title, text, tag=ident if kind in WAITS else ""):
        seen[key] = world.now().isoformat()


def clear_answered(world, state, waiting):
    """A "has a request waiting" that nobody has to read any more goes by itself: on 2026-12-19 three of them stood on the
    operator's screen for hours after the requests were done, and they asked whether they were."""
    over = [k for k in state["told"] if k.split()[0] in WAITS and k.split()[-1] not in waiting
            and k not in state["cleared"]]             # by notice, not by request: one can be shown a second time
    if over and world.clear(list(dict.fromkeys(k.split()[-1] for k in over))):
        state["cleared"] = sorted({*state["cleared"], *over})


def only_planned(world, p):
    """A project that is switched off and has shipped nothing: nobody works there, so a request to it waits for its first run
    and needs nobody now. On 2026-12-23 the operator got a notification that Notepad, only a plan, had a request waiting."""
    return not p["enabled"] and not world.begun(p["path"])


def switch_on_begun(world, p):
    """The first run of a planned project switches it on. One that has shipped and is off was switched off on purpose, and
    stays off. The SDK is asked before the switch is written: a pass that cannot ask changes nothing, and the next one tries
    again. That the switch can be written is proved before that, or each pass would ask the SDK anew."""
    if not (only_planned(world, p) and world.own_session(p["path"])):
        return
    world.switch_on(p["name"], dry=True)
    if world.ask_sdk(p):
        world.switch_on(p["name"])
        p["enabled"] = True
        print(f"{p['name']}: its first run is open, so it is switched on in {CONFIG.name}")


def unplanned(world, p, reqs):
    """The requests nobody has put in the roadmap. One that stands there is answered: on 2026-12-23 "OS has a request waiting"
    stood on the operator's screen for seven hours after the run had planned it, and they asked twice whether it needed them."""
    return [r for r in reqs if not world.planned(p["path"], r["id"])]


def report_waits(world, p, state, reqs):
    """Every request that has waited long and is not planned is named once, whatever else was said about another one."""
    for r in sorted(reqs, key=lambda r: r["time"]):
        if r["state"] == "open" and minutes(world, r["time"]) >= WAIT_MIN and f"left {r['id']}" not in state["told"] \
                and f"wait {r['id']}" not in state["told"] and unplanned(world, p, [r]):
            once(world, state["told"], f"wait {r['id']}", f"{p['name']} has a request waiting", line([r]))


def nudge(world, p, state, act, waiting):
    """A request that came while the on-call runner was already done: it waits at an empty prompt to be closed. It is
    told once, when it is idle; a busy one is asked again at the next pass."""
    new = [r for r in waiting if r["id"] not in act.setdefault("knows", list(act["ids"]))]
    runner = world.open_runner(p["path"]) if new else None
    if not isinstance(runner, tuple) or world.idle(runner) != "idle":
        return
    usage = world.usage()
    if low(usage, runner[1], world.now()):
        return out_of_usage(world, p, state, new, usage, runner[1])
    if not world.type(runner, f"One more open request to {p['lane']} came in: {', '.join(r['id'] for r in new)}. Take it "
                              "too, still on call."):
        act["knows"] += [r["id"] for r in new]


def follow(world, p, state, reqs):
    """A runner this service started: stop it when its requests are closed, report it when it cannot get there."""
    act, seen, name = state["active"][p["name"]], state["told"], p["name"]
    engine = act.get("engine", "codex")
    rc, out = world.status(p["path"], engine)
    if rc:
        act["done"] = 0
        once(world, seen, f"status {act['since']}", f"{name} on call", f"Its state could not be read: {out[:120]}")
        return
    alive = re.search(r"^session: alive \((.+)\)$", out, re.M)
    ours = "started: on call" in out
    if not alive and not act.get("up") and minutes(world, act["since"]) < (10 if engine == "codex" else STARTING_MIN) \
            and world.starting(p["path"], engine):
        act["done"] = 0                                # its window is still checking the build, in plain sight
        return
    settled, act["up"] = act.get("up"), act.get("up") or ours
    act["other"] = 0 if ours or not alive else act.get("other", 0) + 1
    if act["other"] == 1:                              # one unread marker is no proof of another session
        act["done"] = 0
        return
    if not ours:                                       # gone, or the operator's own session has taken its place
        del state["active"][name]
        world.forget(p["path"])
        if alive:                                      # it has the request: there is nothing to start or to report
            return
        mine = [r for r in reqs if (r["id"] in act["ids"] and r["state"] in ("open", "taken"))
                or (r["id"] in state["tried"] and r["state"] == "taken")]
        said = "" if act.get("up") else world.start_said(p["path"])
        how = "Its session ended" if act.get("up") else f"It did not start ({said})," if said else \
            "It did not start, its window says why,"
        world.tell(f"{name} on call", f"{how} with a request open. {line(mine)}. Start it yourself."
                   if mine else "Finished. The requests are closed.", stay=bool(mine))
        return
    if world.seen(alive[1]):
        act["windows"] = 0
    elif settled and act.get("windows", 0) < 3:        # nothing runs unseen (operator, 2026-12-17)
        act["windows"] = act.get("windows", 0) + 1     # one that opens and shows nothing is not opened for ever
        bad = world.window(name, p["path"], engine)
        if bad or act["windows"] == 3:
            once(world, seen, f"unseen {act['since']}", f"{name} runs without a window",
                 f"It could not be opened: {bad or 'three windows opened and showed nothing'}. Its Watch shortcut shows it.")
    # Its work is every open request and every one it took, also one whose own start failed earlier.
    nudge(world, p, state, act, [r for r in reqs if r["state"] == "open"])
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
    rc, out = world.stop(p["path"], engine)
    if rc:
        once(world, seen, f"stop {act['since']}", f"{name} on call", f"Finished, but could not be closed: {out[:120]}")
        return
    del state["active"][name]
    world.forget(p["path"])                            # its start is spent, whatever engine ran it (Brand, 2026-12-17)
    refused = [r for r in reqs if r["id"] in act["ids"] and r["state"] == "refused"]
    if refused:                                        # its answer says why; often it wants the operator's own word
        world.tell(f"{name} refused a request", f"{line(refused)}. Its window is closed; the reason is in Heliograph.")
    else:
        world.tell(f"{name} on call", f"Finished and closed: {len(act['ids'])} request(s) done.", stay=False)


def least(engine, now):
    return 0 if engine in NO_FLOOR and now < NO_FLOOR[engine] else LEAST


def low(usage, engine, now):
    return usage[engine][0] is not None and usage[engine][0] < least(engine, now)


def order(now):
    until, first = DATED_ORDER
    return first if now < until else ORDER


def choose(usage, now):
    """The first runner in the operator's order with enough of its usage left, or None."""
    return next((e for e in order(now) if usage[e][0] is not None and usage[e][0] >= least(e, now)), None)


def out_of_usage(world, p, state, reqs, usage, open_engine=None):
    """Nothing may start. Oliver is told, once a request; a message that failed is tried
    again at the next passes, three times at most."""
    figures = ", ".join(f"{LABEL[e]} {usage[e][0]:.0f}% left" if usage[e][0] is not None else f"{LABEL[e]} could not be read"
                        for e in order(world.now()))
    new = [r for r in reqs if f"asked {r['id']}" not in state["told"]]
    if new:                                            # a later request is its own message, with its own name in it
        state["told"].update({f"asked {r['id']}": world.now().isoformat() for r in new})
        state["batches"].append([r["id"] for r in new])
    for ids in state["batches"]:
        batch = [r for r in reqs if r["id"] in ids]
        if batch:
            say_waiting(world, p, state, batch, figures, open_engine)


def say_waiting(world, p, state, reqs, figures, open_engine):
    asked = "\n".join(f"{r['from'].split('/')[-1]} asks: {r['subject']}" for r in reqs)
    subject = f"{p['name']} is waiting: no runner has enough usage left"
    text = (f"{p['name']} has a request waiting and was not started, because no runner has {LEAST}% of its usage left: {figures}."
            f"\n\n{asked}\n\nIt starts by itself when one of the limits resets. To start it now, use its "
            "shortcut on the desktop.")
    if open_engine:
        subject = f"{p['name']} is waiting: its open {LABEL[open_engine]} window has too little usage left"
        text = (f"{p['name']} has a request waiting. Its open {LABEL[open_engine]} window was left alone, because it has less than "
                f"{LEAST}% of its usage left: {figures}.\n\n{asked}\n\nClose that window's session and a "
                "runner with enough usage starts by itself, or go on in it yourself.")
    new = [r for r in reqs if f"telegram {r['id']}" not in state["told"]]
    if not new:
        return
    tries = f"telegram try {new[0]['id']}"
    state["tries"][tries] = state["tries"].get(tries, 0) + 1
    if world.oliver(subject, text) or state["tries"][tries] >= 3:
        state["told"].update({f"telegram {r['id']}": world.now().isoformat() for r in new})


def begin(world, p, state, fresh, engine):
    """Start ENGINE for the requests, in a window."""
    name, ids = p["name"], [r["id"] for r in fresh]
    for ident in ids:
        state["tried"][ident] = world.now().isoformat()
    state["active"][name] = {"ids": ids, "since": world.now().isoformat(), "done": 0, "engine": engine}
    state["save"]()                                    # before the start: a crash here never starts it twice
    world.note(p["path"], ids)
    bad = world.window(name, p["path"], engine, True)
    if bad:
        world.forget(p["path"])
        del state["active"][name]
        world.tell(f"{name} could not start", f"{line(fresh)}. Its window did not open: {bad}")
        return
    world.tell(f"{name} started on call with {LABEL[engine]}", line(fresh), stay=False)


def beside(world, p, state, fresh):
    """A runner is open, and it stays. One at work reads the requests itself; an idle one is told of them, once each."""
    runner = world.open_runner(p["path"])
    if runner is None:
        return
    got = runner if isinstance(runner, str) else world.idle(runner)
    if got == "busy":
        return
    if got == "idle":
        usage, engine = world.usage(), runner[1]
        if low(usage, engine, world.now()):
            return out_of_usage(world, p, state, fresh, usage, engine)
        shown = world.seen(runner[0])
        if not shown and f"window {fresh[0]['id']}" not in state["told"]:      # it would work unseen: a window first
            state["told"][f"window {fresh[0]['id']}"] = world.now().isoformat()
            world.window(p["name"], p["path"], engine)
            return
        got = "no window shows it" if not shown else world.type(runner, f"Open requests to {p['lane']} are waiting: {', '.join(r['id'] for r in fresh)}. Take "
                         "them as your runner prompt says, then go on with any row that is ready again.")
        if not got:
            for r in fresh:
                state["tried"][r["id"]] = world.now().isoformat()
            state["save"]()
            world.tell(f"{p['name']} goes on", line(fresh), stay=False)
            return
        if got == "busy":
            return
    for r in unplanned(world, p, [r for r in fresh if minutes(world, r["time"]) >= WAIT_MIN]):     # no early alarm: it may be at work
        once(world, state["told"], f"left {r['id']}", f"{p['name']} has a request waiting",
             f"{line([r])}. Its open session could not be woken: {got}")


def consider(world, p, state, reqs):
    if only_planned(world, p):                         # nothing is started, woken or told
        return
    name, seen = p["name"], state["told"]
    waiting = sorted((r for r in reqs if r["state"] == "open" and minutes(world, r["time"]) >= SETTLE_MIN),
                     key=lambda r: r["time"])
    fresh = [r for r in waiting if r["id"] not in state["tried"]]
    if fresh:
        rc, _out = world.launcher(p["path"], "free")
        if rc:
            beside(world, p, state, fresh)
        elif p["enabled"] and (fresh := [r for r in fresh if r["from"] != WATCHER]):
            left = world.unfinished(p["path"]) or world.interrupted(p["path"])
            usage = {} if left else world.usage()
            if left:
                late = unplanned(world, p, [r for r in fresh if minutes(world, r["time"]) >= WAIT_MIN
                                            and f"left {r['id']}" not in seen])
                todo = f"the checkout has {left}. " + (
                    "Its main lacks commits of origin/main: merge them and push before a runner starts."
                    if late and world.diverged(p["path"]) else "Start the runner yourself.")
                for r in late:
                    once(world, seen, f"left {r['id']}", f"{name} has a request waiting",
                         f"{line([r])}. Not started: {todo}")
            elif choose(usage, world.now()) is None:
                out_of_usage(world, p, state, fresh, usage)
            else:
                return begin(world, p, state, fresh, choose(usage, world.now()))
    report_waits(world, p, state, [r for r in waiting if r["from"] != WATCHER])      # it follows its own


def tick(world, projects, state):
    lanes = {p["lane"] for p in projects}              # only these projects may ask for a start, and the watcher for a wake
    waiting, read = set(), True
    for p in projects:
        try:
            switch_on_begun(world, p)
            reqs = [r for r in world.requests(p["lane"]) if r["from"] in lanes or r["from"] == WATCHER]
            (follow if p["name"] in state["active"] else consider)(world, p, state, reqs)
            if not only_planned(world, p):             # a notification it got before this rule is taken off the screen
                shown = [r for r in reqs if r["state"] == "open" and any(f"{k} {r['id']}" in state["told"] for k in WAITS)]
                waiting |= {r["id"] for r in unplanned(world, p, shown)}
        except Exception as exc:  # one project's fault never hides another's request
            read = False                               # its requests may still wait: nothing is taken off this pass
            print(f"{p['name']}: {type(exc).__name__}: {exc}", file=sys.stderr)
    if read:
        clear_answered(world, state, waiting)
    old = world.now() - datetime.timedelta(days=KEEP_DAYS)
    open_ids = {i for a in state["active"].values() for i in a["ids"]}
    for part in ("told",):                             # `tried` is kept: an old request must never start a second run
        state[part] = {k: v for k, v in state[part].items()
                       if datetime.datetime.fromisoformat(v) > old or k.split()[-1] in open_ids}
    state["cleared"] = [i for i in state["cleared"] if any(k.endswith(i) for k in state["told"])]


def load_state(path):
    state = {"tried": {}, "told": {}, "active": {}, "tries": {}, "batches": [], "cleared": []}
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
    if verb == "mark":
        World().mark(pathlib.Path.cwd())
        return 0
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
