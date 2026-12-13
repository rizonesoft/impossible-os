#!/usr/bin/env python3
"""A stand-in tmux for the lane lifecycle tests: one fake server per FAKE_TMUX_DIR.

Panes are real processes (each in its own session, carrying the -e environment plus TMUX and TMUX_PANE),
so the lifecycle reads real /proc entries, environments and start times. State is a JSON file under a
lock. Supported: set-option, set-environment, new-session, has-session, list-sessions, show-environment, kill-session,
list-panes, list-clients, send-keys, display-message, attach, with -S/-L and ';' command chains (one
server whatever the socket; FAKE_TMUX_REFUSE_SOCKET names one it answers with a permission error; FAKE_TMUX_KEYS_LOG records
send-keys, FAKE_TMUX_FAIL_KEY fails the one naming that key, FAKE_TMUX_FAIL_VERB fails every command of
those verbs, comma-separated; FAKE_TMUX_LOSE_REPLY does them but loses their reply). A
session ends when its last pane process ends, unless FAKE_TMUX_REMAIN=1 (remain-on-exit). Every pane PID is
logged in FAKE_TMUX_DIR/pids, so the test reaps every process group it caused.
"""
import fcntl
import json
import os
import signal
import subprocess
import sys
from pathlib import Path

D = Path(os.environ["FAKE_TMUX_DIR"])
SOCK = str(D / "default.sock")


def alive(pid: int) -> bool:
    try:
        st = Path(f"/proc/{pid}/stat").read_text().rsplit(") ", 1)[1].split()[0]
    except (OSError, IndexError):
        return False
    return st not in ("Z", "X")


def load() -> dict:
    try:
        return json.loads((D / "state.json").read_text())
    except (OSError, ValueError):
        return {"sessions": {}, "next": 1}


def prune(state: dict) -> None:
    if os.environ.get("FAKE_TMUX_REMAIN") == "1":
        return
    for name in [n for n, s in state["sessions"].items() if not any(alive(p["pid"]) for p in s["panes"])]:
        del state["sessions"][name]


def _comm(pid: int) -> str:
    """A pane's current command, as tmux reports it: its process's name (a lane's pane execs its writer in place)."""
    try:
        return Path(f"/proc/{pid}/comm").read_text().strip()
    except OSError:
        return ""


def target(args: list[str]) -> str:
    t = args[args.index("-t") + 1] if "-t" in args else ""
    return t.lstrip("=").rstrip(":")


def fmt(text: str, values: dict) -> str:
    for k, v in values.items():
        text = text.replace("#{" + k + "}", str(v))
    return text


def run(cmd: list[str], state: dict) -> int:
    verb, args = cmd[0], cmd[1:]
    if verb in (os.environ.get("FAKE_TMUX_FAIL_VERB") or "").split(","):   # fail these commands, as tmux errors would
        print(f"{verb} failed", file=sys.stderr)
        return 1
    with open(D / "calls.log", "a") as fh:
        fh.write(" ".join(cmd) + "\n")
    prune(state)
    sessions = state["sessions"]
    if verb == "set-option":
        return 0
    if verb == "new-session":
        name = args[args.index("-s") + 1]
        if name in sessions or os.environ.get("FAKE_TMUX_FAIL_NEW") and os.environ["FAKE_TMUX_FAIL_NEW"] in name:
            print(f"duplicate session: {name}", file=sys.stderr)
            return 1
        env_vars, i, cwd = {}, 0, os.getcwd()
        while i < len(args) and args[i] != "--":
            if args[i] == "-e":
                k, _, v = args[i + 1].partition("=")
                env_vars[k] = v
                i += 2
            elif args[i] == "-c":
                cwd = args[i + 1]
                i += 2
            elif args[i] in ("-s", "-x", "-y", "-F", "-n"):
                i += 2
            else:
                i += 1
        command = args[i + 1:] if i < len(args) else ["sleep", "600"]
        pane_id = f"%{state['next']}"
        state["next"] += 1
        # As tmux does: a pane gets the server's environment (fixed when the server started) plus -e,
        # never the calling client's (so a test's fault injection stays with the command it targets).
        env = {**state["server_env"], **env_vars, "TMUX": f"{SOCK},4242,${state['next']}", "TMUX_PANE": pane_id}
        env.pop("FAKE_TMUX_FAIL_NEW", None)
        p = subprocess.Popen(command, env=env, cwd=cwd, start_new_session=True,
                             stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        sessions[name] = {"env": env_vars, "panes": [{"id": pane_id, "pid": p.pid}], "path": cwd}
        with open(D / "pids", "a") as fh:
            fh.write(f"{p.pid}\n")
        if "-P" in args:
            print(fmt(args[args.index("-F") + 1] if "-F" in args else "#{session_name}:",
                      {"pane_id": pane_id, "pane_pid": p.pid, "socket_path": SOCK, "session_name": name}))
        return 0
    if verb == "has-session":
        if target(args) in sessions:
            return 0
        print(f"can't find session: {target(args)}", file=sys.stderr)   # what tmux says
        return 1
    if verb == "list-sessions":
        if not sessions:
            print("no server running on " + SOCK, file=sys.stderr)
            return 1
        f = args[args.index("-F") + 1] if "-F" in args else "#{session_name}"
        for n in sessions:
            print(fmt(f, {"session_name": n}))
        return 0
    if verb == "set-environment":                   # set-environment -t SESSION NAME VALUE
        s = sessions.get(target(args))
        if s is None:
            print(f"can't find session: {target(args)}", file=sys.stderr)
            return 1
        rest = [a for i, a in enumerate(args) if a not in ("-t", "-F") and (i == 0 or args[i - 1] != "-t")]
        value = rest[1]
        if "-F" in args:                             # -F expands formats, as tmux does: the session's own pane here
            value = fmt(value, {"pane_id": s["panes"][0]["id"]})
        s["env"][rest[0]] = value
        return 0
    if verb == "show-environment":
        s = sessions.get(target(args))
        if s is None:
            print(f"can't find session: {target(args)}", file=sys.stderr)
            return 1
        names = [a for a in args if not a.startswith("-") and a != args[args.index("-t") + 1]] if "-t" in args else []
        for k, v in s["env"].items():
            if not names or k in names:
                print(f"{k}={v}")
        return 0
    if verb == "kill-session":
        s = sessions.pop(target(args), None)
        if s is None:
            print(f"can't find session: {target(args)}", file=sys.stderr)
            return 1
        for p in s["panes"]:
            for sig in (signal.SIGHUP, signal.SIGKILL):
                try:
                    os.killpg(p["pid"], sig)
                except (ProcessLookupError, PermissionError):
                    pass                      # the pane already exited, as tmux's kill-session also accepts
        return 0
    if verb == "list-panes":
        s = sessions.get(target(args))
        if s is None:
            print(f"can't find session: {target(args)}", file=sys.stderr)
            return 1
        f = args[args.index("-F") + 1] if "-F" in args else "#{pane_id}"
        for p in s["panes"]:
            comm = _comm(p["pid"])
            print(fmt(f, {"pane_id": p["id"], "pane_pid": p["pid"], "pane_dead": 0 if alive(p["pid"]) else 1,
                          "pane_current_command": comm}))
        return 0
    if verb == "list-clients":
        if os.environ.get("FAKE_TMUX_CLIENTS_FAIL"):
            return 1
        print(os.environ.get("FAKE_TMUX_CLIENTS", ""))
        return 0
    if verb == "display-message":
        s = sessions.get(target(args))
        if s is None:
            return 1
        print(fmt(args[-1], {"session_path": s.get("path", ""), "session_name": target(args)}))
        return 0
    if verb == "send-keys":                          # FAKE_TMUX_KEYS_LOG records them; FAKE_TMUX_FAIL_KEY fails one
        keys = [a for i, a in enumerate(args) if a not in ("-t", "-l", "--") and (i == 0 or args[i - 1] != "-t")]
        if os.environ.get("FAKE_TMUX_FAIL_KEY") and os.environ["FAKE_TMUX_FAIL_KEY"] in keys:
            print("send-keys failed", file=sys.stderr)
            return 1
        if os.environ.get("FAKE_TMUX_KEYS_LOG"):
            with open(os.environ["FAKE_TMUX_KEYS_LOG"], "a") as fh:
                fh.write(f"{target(args)}\t{' '.join(keys)}\n")
        return 0
    if verb in ("attach", "attach-session"):
        return 0
    return 0


def main(argv: list[str]) -> int:
    while argv and argv[0] in ("-S", "-L"):
        if argv[1] == os.environ.get("FAKE_TMUX_REFUSE_SOCKET"):   # a socket tmux cannot reach: not "absent"
            print(f"error connecting to {argv[1]} (Permission denied)", file=sys.stderr)
            return 1
        argv = argv[2:]
    # tmux 3.6 refuses a client command past its message size (about 16 KiB of arguments): "command too long".
    if sum(len(a.encode()) + 1 for a in argv) > 16000:
        print("command too long", file=sys.stderr)
        return 1
    D.mkdir(parents=True, exist_ok=True)
    Path(SOCK).touch()
    with open(D / "state.lock", "w") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        state = load()
        state.setdefault("server_env", {k: v for k, v in os.environ.items() if not k.startswith("LANE_LIFE_")})
        rc, cmd = 0, []
        # FAKE_TMUX_LOSE_REPLY names verbs whose work is done but whose reply never arrives (a client timed out).
        lose = bool(argv) and argv[0] in (os.environ.get("FAKE_TMUX_LOSE_REPLY") or "").split(",")
        real_out = sys.stdout
        if lose:
            sys.stdout = open(os.devnull, "w")
        for a in [*argv, ";"]:
            if a == ";":
                if cmd:
                    rc = run(cmd, state)
                    if rc:
                        break
                cmd = []
            else:
                cmd.append(a)
        if lose:
            sys.stdout.close()
            sys.stdout = real_out
            print("lost connection to server", file=sys.stderr)
            rc = 1
        prune(state)
        tmp = D / f"state.json.{os.getpid()}"
        tmp.write_text(json.dumps(state))
        os.replace(tmp, D / "state.json")           # whole or not at all: tests read it without the lock
    return rc


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
