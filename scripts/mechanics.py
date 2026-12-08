#!/usr/bin/env python3
"""The shared caller for the smart mechanics: one narrow question to the Conclave judge, a script decides.

    from mechanics import ask, may_act, report_only, excerpt, lines_excerpt

The judge (Conclave-SDK `global/mechanics/judge.py`) is called by path, named by `[mechanics] judge` in
`.conclave/local.toml` (per machine, untracked) or else the CONCLAVE_JUDGE environment variable. An empty or
missing path turns every use off: `ask()` returns None and the caller keeps its behaviour without the judge.

The judge advises and never reviews: nothing here writes a review receipt, touches the reviews manifest or
counts toward a pass cap. Every failure (no judge, a non-zero exit other than 3, a timeout, output that is not
JSON or does not match the schema) returns None. Exit 3 means the judge answered from the subscription fallback
for the first time; the answer is used and the operator is told once through Heliograph.

A use acts only once `.conclave/mechanics.json` records its replay as passed
(`{"uses": {"<use>": {"replay": "passed", "evidence": "...", "at": "YYYY-MM-DD"}}}`); until then the caller
logs what it would have done with `report_only()` and changes nothing.

Evidence is excerpts only. `lines_excerpt()` takes a line range and `excerpt()` a short text; both cap what they
carry, and `ask()` refuses a request whose excerpt is a whole file of the repository.
"""
from __future__ import annotations

import json
import os
import signal
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
MECHANICS_JSON = ".conclave/mechanics.json"
LOCAL_TOML = ".conclave/local.toml"
REPORT_LOG = ".claude/state/mechanics-report.jsonl"
DEFAULT_TIMEOUT = 420          # the judge's own API limit is 300 s, its subscription fallback 600 s
EXCERPT_CHARS = 6000           # below the judge's 8000-character excerpt limit
MAX_EXCERPTS = 40
USES = ("one-pass", "design-gate", "spiral-detector", "smart-exit", "review-scope", "duplicate-section",
        "park-matcher", "loop-detect", "narrow-scope")
EXIT_OK, EXIT_SWITCHED = 0, 3
OUTPUT_LIMIT = 1 << 20
JUDGE_ENV = ("PATH", "HOME", "USER", "LOGNAME", "LANG", "TMPDIR", "TZ", "XDG_CONFIG_HOME", "XDG_CACHE_HOME",
             "XDG_STATE_HOME", "XDG_RUNTIME_DIR", "SYSTEMROOT", "USERPROFILE", "APPDATA", "LOCALAPPDATA")


def _root(root=None) -> Path:
    return Path(root) if root is not None else ROOT


def judge_path(root=None, environ=None) -> str:
    """The judge's path, or "" when none is set (every use is off)."""
    environ = os.environ if environ is None else environ
    local = _root(root) / LOCAL_TOML
    try:
        import tomllib
        with open(local, "rb") as fh:
            value = (tomllib.load(fh).get("mechanics") or {}).get("judge") or ""
        if isinstance(value, str) and value.strip():
            return os.path.expanduser(value.strip())
    except (OSError, ValueError, ImportError):  # fail-direction: no readable setting means the environment, then off
        pass
    return os.path.expanduser(environ.get("CONCLAVE_JUDGE", "").strip())


def excerpt(source: str, text: str, limit: int = EXCERPT_CHARS) -> dict:
    """One excerpt: a short text named by its source. Longer text is cut, and the cut is marked."""
    text = text if len(text) <= limit else text[:limit - 20] + "\n[... cut ...]"
    return {"source": source[:200], "text": text}


def lines_excerpt(path: str, first: int, last: int, root=None, limit: int = EXCERPT_CHARS) -> dict | None:
    """Lines first..last (1-based, inclusive) of a repository file, or None when it cannot be read."""
    try:
        with open(_root(root) / path, encoding="utf-8", errors="replace") as fh:
            lines = fh.read().splitlines()
    except OSError:
        return None
    first, last = max(1, first), min(len(lines), last)
    if first > last:
        return None
    return excerpt("%s:%d-%d" % (path, first, last), "\n".join(lines[first - 1:last]), limit)


def _whole_file(item: dict, root: Path) -> bool:
    """True when an excerpt carries an entire repository file, however short."""
    source = str(item.get("source", "")).split(":", 1)[0]
    if not source:
        return False
    try:
        full = (root / source).read_text(encoding="utf-8", errors="replace")
    except (OSError, ValueError):
        return False
    return bool(full.strip()) and item.get("text", "").strip() == full.strip()


def check_request(use: str, question: str, evidence: list, schema: dict, root=None) -> str | None:
    """Why this request may not be sent, or None. A caller bug, never a judge failure."""
    if use not in USES:
        return "unknown use %r" % use
    if not question or not isinstance(schema, dict):
        return "a request needs a question and a schema"
    if len(evidence) > MAX_EXCERPTS:
        return "%d excerpts (at most %d)" % (len(evidence), MAX_EXCERPTS)
    for item in evidence:
        if not isinstance(item, dict) or set(item) != {"source", "text"}:
            return "an excerpt is {source, text}"
        if len(item["text"]) > EXCERPT_CHARS:
            return "excerpt %s is over %d characters" % (item["source"], EXCERPT_CHARS)
        if _whole_file(item, _root(root)):
            return "excerpt %s is a whole file" % item["source"]
    return None


def _schema_ok(value, schema) -> bool:
    """A small JSON Schema check for the shapes the uses ask for: object, array, string, integer, boolean, null,
    enum, required and additionalProperties false. The judge validates too; this keeps a caller honest when the
    judge path points at something else."""
    kind = schema.get("type")
    kinds = kind if isinstance(kind, list) else [kind] if kind else []
    checks = {"object": lambda v: isinstance(v, dict), "array": lambda v: isinstance(v, list),
              "string": lambda v: isinstance(v, str),
              "integer": lambda v: isinstance(v, int) and not isinstance(v, bool),
              "boolean": lambda v: isinstance(v, bool), "null": lambda v: v is None}
    if kinds and not any(checks.get(k, lambda v: False)(value) for k in kinds):
        return False
    if "enum" in schema and value not in schema["enum"]:
        return False
    if isinstance(value, dict):
        props = schema.get("properties", {})
        if any(k not in value for k in schema.get("required", [])):
            return False
        if schema.get("additionalProperties") is False and any(k not in props for k in value):
            return False
        return all(_schema_ok(v, props[k]) for k, v in value.items() if k in props)
    if isinstance(value, list) and "items" in schema:
        return all(_schema_ok(v, schema["items"]) for v in value)
    return True


MISSING_STAMP = ".claude/state/mechanics-judge-missing.json"
MISSING_EVERY = 24 * 3600     # seconds between two notes about the same missing judge


def _judge_missing(judge: str, root=None, deadline: float | None = None) -> None:
    """A judge that is configured but not there is a broken setting, not "off": every use silently falls back
    (2026-12-06 to 2026-12-08, after Conclave-SDK moved the judge into its private overlay). Say so on stderr
    each call, and tell the operator once a day per path. The note shares the caller's budget: with none left it
    is neither sent nor stamped, so a later call sends it."""
    print(f"mechanics: the configured judge {judge} does not exist; every use keeps its plain behaviour until "
          f"{LOCAL_TOML} (or CONCLAVE_JUDGE) names the judge again", file=sys.stderr)
    stamp = _root(root) / MISSING_STAMP
    now = time.time()
    try:
        last = json.loads(stamp.read_text(encoding="utf-8"))
        if last.get("judge") == judge and 0 <= now - float(last.get("at", 0)) < MISSING_EVERY:
            return
    except (OSError, ValueError, TypeError, AttributeError):
        pass                       # fail-direction: no readable stamp means the note is sent, never suppressed
    left = 20.0 if deadline is None else min(20.0, deadline - time.monotonic())
    if left <= 0:
        return
    _tell_operator(f"mechanics judge: the configured judge {judge} does not exist; every use is falling back",
                   timeout=left)
    try:
        stamp.parent.mkdir(parents=True, exist_ok=True)
        stamp.write_text(json.dumps({"judge": judge, "at": now}), encoding="utf-8")
    except OSError:
        pass                       # fail-direction: an unwritten stamp sends the note again, which loses nothing


TELL_ARGV = ["helio", "tell", "impossible/main"]   # `helio tell <to> <subject> < body`: a heads-up


def _tell_operator(line: str, timeout: float = 20) -> None:
    """One Heliograph heads-up to the operator's session. Best effort: the line is made safe for an argument (no
    NUL, no control characters, at most 300 characters), it is both subject and body (helio refuses an empty
    body), it is keyed so a repeat sends nothing new, and no failure reaches the caller. (Until 2026-12-08 this
    called `helio send`, a verb Heliograph never had, so no note was ever delivered and nothing said so.)"""
    line = "".join(c if c.isprintable() else " " for c in line)[:300]
    try:
        subprocess.run([*TELL_ARGV, line, "--key", "mechanics:" + line, "--"], input=line.encode("utf-8"),
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=timeout, check=False)
    except (OSError, subprocess.SubprocessError, ValueError):  # fail-direction: an unsent note loses nothing
        pass


def _run_judge(argv, request: bytes, cwd: str, env: dict, timeout: float, deadline: float | None = None):
    """(exit code, stdout bytes, first 4 KB of stderr) of one judge run, or None. Both streams are drained through
    pipes while it runs and nothing is written to disk: stdout past OUTPUT_LIMIT, or the deadline, kills the judge's
    whole process group at once (no answer is that long), and stderr past its first 4 KB is read and dropped.

    Nothing the judge starts outlives the call. The judge runs in its own session, so a caller that died outright
    on a signal would leave it running with nothing enforcing its deadline. While the judge runs, a SIGTERM at its
    default disposition and Python's default SIGINT handler are replaced by handlers that only record the signal:
    they never raise, so no point in this function can be cut short (an earlier design raised from the handler and
    left a window at every boundary of the cleanup). The wait loop sees the record within a fifth of a second and
    leaves through the cleanup, which kills and reaps the group; then the caller's handlers are restored and the
    signal delivered again, so the caller ends exactly as it would have. A caller with its own handlers keeps them
    (it owns its unwinding), and only the main thread can install handlers at all."""
    import select
    import selectors
    import threading
    # The budget is fixed before anything is started (the caller's absolute deadline when it has one), so the time
    # a launch takes counts against it.
    end = min(time.monotonic() + timeout, deadline) if deadline is not None else time.monotonic() + timeout
    got = []
    saved = {}
    if threading.current_thread() is threading.main_thread():
        for signo, default in ((signal.SIGTERM, signal.SIG_DFL), (signal.SIGINT, signal.default_int_handler)):
            if signal.getsignal(signo) is default:
                saved[signo] = default
                signal.signal(signo, lambda n, _f: got.append(n))

    def finish():
        for signo, handler in saved.items():
            signal.signal(signo, handler)
        if signal.SIGINT in got:
            raise KeyboardInterrupt
        if signal.SIGTERM in got:
            os.kill(os.getpid(), signal.SIGTERM)    # the default again: the caller ends as it was told to
    try:
        proc = subprocess.Popen(argv, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                cwd=cwd, env=env, start_new_session=True)  # deadline: timeout below
    except OSError:
        finish()
        return None

    def kill():
        try:
            os.killpg(proc.pid, signal.SIGKILL)  # the judge and its claude -p child, not only the judge
        except OSError:
            pass
        proc.wait()
    sel, result, exit_fd = None, None, None
    try:
        out, err, pending = bytearray(), bytearray(), memoryview(request)
        sel = selectors.DefaultSelector()
        # The judge's exit is one of the events waited on (a pidfd, where there is one), so it wakes the wait at
        # once even while a worker it started holds every pipe open and no EOF can come.
        try:
            exit_fd = os.pidfd_open(proc.pid)
            sel.register(exit_fd, selectors.EVENT_READ)
        except (AttributeError, OSError):
            exit_fd = None
        for stream in (proc.stdout, proc.stderr):
            os.set_blocking(stream.fileno(), False)
            sel.register(stream, selectors.EVENT_READ)
        os.set_blocking(proc.stdin.fileno(), False)
        sel.register(proc.stdin, selectors.EVENT_WRITE)
        failed = False
        while any(k.fileobj != exit_fd for k in sel.get_map().values()) and not got:
            left = end - time.monotonic()
            if left <= 0:
                failed = True
                break
            for key, _ in sel.select(min(left, 0.2)):
                if key.fileobj == exit_fd:
                    continue                 # the judge exited: handled below, after this round of reads
                if key.fileobj is proc.stdin:
                    try:
                        n = os.write(proc.stdin.fileno(), pending[:65536])
                    except BlockingIOError:
                        continue
                    except OSError:              # the judge closed its input: what it says is still read
                        n = len(pending)
                    pending = pending[n:]
                    if not pending:
                        sel.unregister(proc.stdin)
                        proc.stdin.close()
                    continue
                try:
                    chunk = os.read(key.fileobj.fileno(), 65536)
                except BlockingIOError:
                    continue
                if not chunk:
                    sel.unregister(key.fileobj)
                    continue
                if key.fileobj is proc.stdout:
                    out += chunk
                    if len(out) > OUTPUT_LIMIT:
                        failed = True        # more than any answer: never read a prefix as the answer
                        break
                elif len(err) < 4096:
                    err += chunk[:4096 - len(err)]
            if failed:
                break
            if proc.poll() is not None and any(k.fileobj != exit_fd for k in sel.get_map().values()):
                # The judge has exited but something it started still holds a pipe open: stop its group (so no EOF
                # wait is needed), take what is already buffered (still under OUTPUT_LIMIT), and judge its status.
                try:
                    os.killpg(proc.pid, signal.SIGKILL)
                except OSError:
                    pass
                for key in list(sel.get_map().values()):
                    if key.fileobj is proc.stdin or key.fileobj == exit_fd:
                        continue
                    while True:
                        try:
                            chunk = os.read(key.fileobj.fileno(), 65536)
                        except (BlockingIOError, OSError):
                            break
                        if not chunk:
                            break
                        if key.fileobj is proc.stdout:
                            out += chunk
                            if len(out) > OUTPUT_LIMIT:
                                failed = True
                                break
                        elif len(err) < 4096:
                            err += chunk[:4096 - len(err)]
                break
        if not failed and not got:
            # The pipes are closed; the exit counts only if it is seen inside the budget (each wait is capped at
            # what is left of it), so an answer from a judge that finished late never drives the caller.
            # The exit is awaited on the pidfd where there is one, so it is seen the moment it happens, not at the
            # next of a series of short sleeps (which could overrun the budget and drop an answer given in time).
            while not got:
                if proc.poll() is not None:
                    if time.monotonic() <= end:
                        result = (proc.returncode, bytes(out), err.decode("utf-8", "replace"))
                    break
                left = end - time.monotonic()
                if left <= 0:
                    break
                if exit_fd is not None:
                    select.select([exit_fd], [], [], min(left, 0.2))
                else:
                    time.sleep(min(0.01, left))
    finally:
        # However this ends (an answer, a limit, the deadline, a recorded signal, or an exception), nothing the
        # judge started outlives it: its whole process group is killed even when the leader has already exited,
        # since a worker it left behind can still hold the output pipe (the group id stays reserved while any
        # member lives).
        kill()
        if sel is not None:
            sel.close()
        if exit_fd is not None:
            os.close(exit_fd)
        for stream in (proc.stdin, proc.stdout, proc.stderr):
            try:
                stream.close()
            except OSError:
                pass
        finish()        # last: the caller's handlers are back before anything it sent is delivered again
    return result


def ask(use: str, question: str, evidence: list, schema: dict, root=None, timeout: int = DEFAULT_TIMEOUT,
        environ=None, model: str | None = None, accept=None, deadline: float | None = None):
    """The judge's answer as a dict, or None on any failure (the caller falls back). `accept(answer)` is the use's
    check of the WHOLE answer against what it asked (indices inside the request, one entry per item, names that
    are not blank); False makes the answer a failure exactly like a failed call, so no caller ever acts on part of
    an answer. `deadline` (time.monotonic()) is a budget the caller shares across several calls: the call never runs
    past it."""
    why = check_request(use, question, evidence, schema, root)
    if why:
        raise ValueError("mechanics request refused: " + why)
    judge = judge_path(root, environ)
    if not judge:
        return None
    if not os.path.isfile(judge):
        _judge_missing(judge, root, deadline)
        return None
    request = {"use": use, "question": question, "evidence": evidence, "schema": schema,
               "repository": "impossible-os"}
    if model:
        request["model"] = model
    # Only what the judge needs to run: it reads its own key from ~/.conclave/secrets/, so no credential the caller
    # holds (an alert URL the run exported, an API key) reaches it or its subscription fallback.
    source = os.environ if environ is None else environ
    env = {k: v for k, v in source.items() if k in JUDGE_ENV or k.startswith(("LC_", "CONCLAVE_JUDGE"))}
    if deadline is not None:
        timeout = min(timeout, deadline - time.monotonic())
        if timeout <= 0:
            return None                   # the caller's budget is spent: a failed call, so it keeps its behaviour
    ran = _run_judge([sys.executable, judge, use], json.dumps(request).encode("utf-8"), str(_root(root)), env,
                     timeout, deadline=deadline)
    if ran is None:
        return None
    rc, data, note = ran
    if len(data) > OUTPUT_LIMIT:
        return None                       # more than any answer: never read a prefix as the answer
    try:
        raw = data.decode("utf-8")        # strict: a byte that is not UTF-8 is a broken answer, not a character
    except UnicodeDecodeError:
        return None
    if rc not in (EXIT_OK, EXIT_SWITCHED):
        return None
    try:
        answer = json.loads(raw)
    except ValueError:
        return None
    if not isinstance(answer, dict) or not _schema_ok(answer, schema):
        return None
    if accept is not None:
        try:
            if not accept(answer):
                return None
        except (KeyError, TypeError, ValueError, IndexError):
            return None
    if rc == EXIT_SWITCHED:
        # The note shares the caller's budget: with no time left it is skipped, and the valid answer still returns.
        left = 20.0 if deadline is None else min(20.0, deadline - time.monotonic())
        if left > 0:
            _tell_operator("mechanics judge: " + (note.strip().splitlines()
                                                  or ["moved to the subscription fallback"])[0], timeout=left)
    return answer


def acting_record(root=None) -> dict:
    try:
        data = json.loads((_root(root) / MECHANICS_JSON).read_text(encoding="utf-8"))
    except (OSError, ValueError):  # fail-direction: no record means every use is report-only
        return {}
    uses = data.get("uses") if isinstance(data, dict) else None
    return uses if isinstance(uses, dict) else {}


def may_act(use: str, root=None) -> bool:
    """True only when the use's replay is recorded as passed."""
    entry = acting_record(root).get(use)
    return isinstance(entry, dict) and entry.get("replay") == "passed" and bool(entry.get("evidence"))


def _update_record(root, change) -> None:
    """Apply change(data) to .conclave/mechanics.json under its lock: the read, the change and the replace happen
    as one step, so concurrent writers never lose each other's entries."""
    import fcntl
    path = _root(root) / MECHANICS_JSON
    path.parent.mkdir(parents=True, exist_ok=True)
    with open(path.with_suffix(".json.lock"), "a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        try:
            data = json.loads(path.read_text(encoding="utf-8"))
        except FileNotFoundError:
            data = {}
        if change(data) is False:
            return
        tmp = path.with_suffix(".json.tmp%d" % os.getpid())
        tmp.write_text(json.dumps(data, indent=2, sort_keys=True) + "\n", encoding="utf-8")
        os.replace(tmp, path)


def record_replay(use: str, evidence: str, at: str, root=None) -> None:
    """Record a passed replay (atomically), which lets the use act."""
    if use not in USES:
        raise ValueError("unknown use %r" % use)
    _update_record(root, lambda d: d.setdefault("uses", {}).__setitem__(
        use, {"replay": "passed", "evidence": evidence, "at": at}))


def withdraw_replay(use: str, root=None) -> None:
    """Remove a use's activation (its replay failed), under the record's lock; the use is report-only after."""
    def change(data):
        if use not in (data.get("uses") or {}):
            return False
        del data["uses"][use]
    _update_record(root, change)


def settle_replay(use: str, passed: bool, evidence_path, text: str, at: str, root=None) -> None:
    """A --record replay's outcome, under the record's lock (so of two concurrent records the later decides both),
    with the two writes ordered so an interruption between them leaves only the safe state. A pass writes its
    evidence and then records the use: stopped between, the old activation names evidence that now says passed. A
    failure withdraws the use and then writes its evidence: stopped between, the use is report-only beside the old
    evidence. Neither order can leave an activation beside evidence that says failed."""
    import fcntl
    if use not in USES:
        raise ValueError("unknown use %r" % use)
    base = _root(root)
    evidence_path = Path(evidence_path)
    rel = evidence_path.resolve().relative_to(base.resolve()).as_posix()
    path = base / MECHANICS_JSON
    path.parent.mkdir(parents=True, exist_ok=True)

    def replace(target, body):
        tmp = target.with_suffix(".tmp%d" % os.getpid())
        tmp.write_text(body, encoding="utf-8")
        os.replace(tmp, target)

    with open(path.with_suffix(".json.lock"), "a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        try:
            data = json.loads(path.read_text(encoding="utf-8"))
        except FileNotFoundError:
            data = {}
        uses = data.setdefault("uses", {})
        if passed:
            replace(evidence_path, text)
            uses[use] = {"replay": "passed", "evidence": rel, "at": at}
            replace(path, json.dumps(data, indent=2, sort_keys=True) + "\n")
        else:
            if use in uses:
                del uses[use]
                replace(path, json.dumps(data, indent=2, sort_keys=True) + "\n")
            replace(evidence_path, text)


def _log_decision(use: str, action: str, acted: bool, detail=None, root=None, log=None) -> None:
    """One line per decision a use reaches, acted or report-only. Best effort: a log that cannot be written
    changes nothing."""
    line = {"at": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()), "use": use, "action": action, "acted": acted}
    if detail is not None:
        line["detail"] = detail
    path = Path(log) if log else _root(root) / REPORT_LOG
    try:
        path.parent.mkdir(parents=True, exist_ok=True)
        with open(path, "a", encoding="utf-8") as fh:
            fh.write(json.dumps(line, sort_keys=True, default=str) + "\n")
    except OSError:  # fail-direction: the record is advisory; the decision already stands
        pass


def report_only(use: str, action: str, detail=None, root=None, log=None) -> None:
    """Log what a use would have done (acted: false). `log` names another file (the review gates keep theirs in
    the reviews directory, outside every review candidate)."""
    _log_decision(use, action, False, detail, root, log)


def decide(use: str, action: str, detail=None, root=None, log=None) -> bool:
    """True when the use may act on `action`. Every decision is logged with `acted`, so whether a use is active,
    and what it did, can be read back (`mechanics.py --status`)."""
    acted = may_act(use, root)
    _log_decision(use, action, acted, detail, root, log)
    return acted


def status(root=None, extra_logs=()) -> dict:
    """{use: {"acts": bool, "acted": n, "report_only": n, "last": time}} from the acting record and the logs."""
    out = {u: {"acts": may_act(u, root), "acted": 0, "report_only": 0, "last": None} for u in USES}
    for path in [_root(root) / REPORT_LOG, *extra_logs]:
        try:
            lines = Path(path).read_text(encoding="utf-8").splitlines()
        except OSError:
            continue
        for line in lines:
            try:
                e = json.loads(line)
            except ValueError:
                continue
            u = out.get(e.get("use"))
            if u is None:
                continue
            u["acted" if e.get("acted") else "report_only"] += 1
            u["last"] = max(filter(None, [u["last"], e.get("at")]), default=None)
    return out


if __name__ == "__main__":
    if sys.argv[1:] == ["--status"]:
        # The reviews directory the dispatcher used: CODEX_REVIEWS_DIR when set (as codex-dispatch.sh reads it).
        reviews = Path(os.environ.get("CODEX_REVIEWS_DIR") or ROOT / ".claude" / "overnight" / "reviews")
        reviews = (reviews if reviews.is_absolute() else ROOT / reviews) / "mechanics-report.jsonl"
        print(json.dumps(status(extra_logs=[reviews]), indent=1, sort_keys=True))
        sys.exit(0)
    sys.stderr.write("usage: mechanics.py --status\n")
    sys.exit(2)
