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

Every request names its key (`mechanics`, or `integrator` for the integrator's uses). A use with a route in
ROUTES also names its provider order, and acts only on an answer from a provider/model pair its own replay passed
on (`"pairs": {"<provider>/<model>": {"evidence": ..., "at": ...}}` beside the record): `ask()` returns an
Answer that says which pair served it and how it was asked, and `decide(..., answer=)` checks that pair is still
approved. A use with no route asks in the judge's default shape, the one its replay ran in.

Evidence is excerpts only. `lines_excerpt()` takes a line range and `excerpt()` a short text; both cap what they
carry, and `ask()` refuses a request whose excerpt is a whole file of the repository.
"""
from __future__ import annotations

import contextlib
import fcntl
import json
import os
import re
import select
import signal
import stat
import subprocess
import sys
import termios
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
        "park-matcher", "loop-detect", "narrow-scope", "pre-read", "culprit", "integration-read")
EXIT_OK, EXIT_SWITCHED = 0, 3
KEYS = ("mechanics", "integrator")
# A use's key and provider order, most preferred first (the judge falls over to the next pair when one fails).
# Effort is medium on every provider (the judge's own setting). A use listed here acts only on pairs its replay
# passed on, so the order is a preference and the replays are the permission; a use not listed asks in the
# judge's default shape (no provider list, the mechanics key), exactly as its replay ran.
ROUTES = {
    "pre-read": ("integrator", (("google", "gemini-4-neon"), ("openai", "gpt-6.3-astra"),
                                ("anthropic", "claude-sonnet-5-5"))),
    "culprit": ("integrator", (("anthropic", "claude-opus-5-5"), ("openai", "gpt-6.3-astra"))),
    "integration-read": ("integrator", (("google", "gemini-4-neon"), ("openai", "gpt-6.3-astra"),
                                        ("anthropic", "claude-sonnet-5-5"))),
}
SERVED_RE = re.compile(r"^judge: served by ([a-z]+/[A-Za-z0-9._-]+) \((?:api|cache)\)$", re.M)
CAPPED_RE = re.compile(r"^judge: daily spend cap reached(?![A-Za-z0-9_])", re.M)
OUTPUT_LIMIT = 1 << 20
JUDGE_ENV = ("PATH", "HOME", "USER", "LOGNAME", "LANG", "TMPDIR", "TZ", "XDG_CONFIG_HOME", "XDG_CACHE_HOME",
             "XDG_STATE_HOME", "XDG_RUNTIME_DIR", "SYSTEMROOT", "USERPROFILE", "APPDATA", "LOCALAPPDATA")


def _root(root=None) -> Path:
    return Path(root) if root is not None else ROOT


def route(use: str) -> tuple[str, tuple | None]:
    """(key, provider order or None) for a use: None means the judge's default shape."""
    return ROUTES.get(use, ("mechanics", None))


def pair_name(provider: str, model: str) -> str:
    return "%s/%s" % (provider, model)


class Answer(dict):
    """A judge answer, with where it came from. `served` is the provider/model the judge said answered ("" when
    it said nothing); `shape` is how it was asked: "default" (no provider list, the shape a use without a route
    replayed in), "approved" (only pairs the use's replay passed on), "report" (the route's whole order, for a use
    that may not act on any of it) or "pinned" (a list the caller fixed: the replay harness)."""

    def __init__(self, data, served: str = "", shape: str = "default"):
        super().__init__(data)
        self.served, self.shape = served, shape


def judge_path(root=None, environ=None) -> str:
    """The judge's path, or "" when none is set (every use is off)."""
    environ = os.environ if environ is None else environ
    local = _root(root) / LOCAL_TOML
    try:
        import tomllib
        value = (tomllib.loads(_read_regular(local).decode("utf-8")).get("mechanics") or {}).get("judge") or ""
        if isinstance(value, str) and value.strip():
            return os.path.expanduser(value.strip())
    except (OSError, ValueError, ImportError, UnicodeDecodeError):  # fail-direction: unreadable: environment, then off
        pass
    return os.path.expanduser(environ.get("CONCLAVE_JUDGE", "").strip())


def _read_regular(path) -> bytes:
    """The bytes of a regular file, opened without blocking. Anything else at the path (a FIFO, a device, a
    socket) raises OSError instead of waiting for a writer: every file this module reads on a caller's path is a
    plain file it or the repository wrote, so another kind of object there is treated as unreadable."""
    fd = os.open(path, os.O_RDONLY | os.O_NONBLOCK | os.O_NOCTTY | os.O_CLOEXEC)
    try:
        if not stat.S_ISREG(os.fstat(fd).st_mode):
            raise OSError(f"{path}: not a regular file")
        chunks = []
        while True:
            chunk = os.read(fd, 1 << 20)
            if not chunk:
                return b"".join(chunks)
            chunks.append(chunk)
    finally:
        os.close(fd)


def _replace_with(target, data: bytes) -> None:
    """Write data to target by replacing it: a new file made with O_EXCL in target's directory (mkstemp, so no
    existing path, FIFO or link, is ever opened), written through its own descriptor, then renamed over target."""
    import tempfile
    target = Path(target)
    fd, tmp = tempfile.mkstemp(prefix=f".{target.name}.", suffix=".part", dir=target.parent)
    try:
        with os.fdopen(fd, "wb") as fh:
            fh.write(data)
        os.replace(tmp, target)
    except BaseException:
        try:
            os.unlink(tmp)
        except OSError:
            pass                   # fail-direction: nothing to remove
        raise


@contextlib.contextmanager
def _record_lock(path):
    """The acting record's exclusive lock, on a lock file opened without blocking: anything but a regular file at
    the lock path (a FIFO, a device) fails at once instead of waiting before the lock is ever taken."""
    lock = path.with_suffix(".json.lock")
    fd = os.open(lock, os.O_RDWR | os.O_CREAT | os.O_NONBLOCK | os.O_NOCTTY | os.O_CLOEXEC, 0o644)
    try:
        if not stat.S_ISREG(os.fstat(fd).st_mode):
            raise OSError(f"{lock}: not a regular file")
        fcntl.flock(fd, fcntl.LOCK_EX)
        yield
    finally:
        os.close(fd)


def _read_text(path) -> str:
    """A regular file as text with universal newlines (CRLF and CR read as LF), as text-mode open() reads it."""
    return _read_regular(path).decode("utf-8", "replace").replace("\r\n", "\n").replace("\r", "\n")


def excerpt(source: str, text: str, limit: int = EXCERPT_CHARS) -> dict:
    """One excerpt: a short text named by its source. Longer text is cut, and the cut is marked."""
    text = text if len(text) <= limit else text[:limit - 20] + "\n[... cut ...]"
    return {"source": source[:200], "text": text}


def lines_excerpt(path: str, first: int, last: int, root=None, limit: int = EXCERPT_CHARS) -> dict | None:
    """Lines first..last (1-based, inclusive) of a repository file, or None when it cannot be read."""
    try:
        lines = _read_text(_root(root) / path).splitlines()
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
        full = _read_text(root / source)
    except (OSError, ValueError):
        return False
    # Both sides as lines_excerpt() sees a file: split at every splitlines() boundary (CRLF, CR, form feed, \x85,
    # U+2028, ...) and joined with LF, so no line-ending choice turns a whole file into "an excerpt".
    text, full = ("\n".join(t.splitlines()).strip() for t in (str(item.get("text", "")), full))
    return bool(full) and text == full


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


def _append_now(target: str, data: bytes, create: bool = False, regular_only: bool = False) -> None:
    """Append one record to `target` only if it can go at once; otherwise drop it. Every diagnostic and advisory
    log this module writes goes through here, because the caller is deadline-bound and a record is never worth a
    wait. The target is opened as a NEW open file with O_APPEND | O_NONBLOCK, so no flag of a descriptor someone
    else holds (O_SYNC, blocking mode) applies and no offset is shared: a readerless FIFO gives ENXIO, a full pipe
    EAGAIN, and both drop the record. A regular file takes the whole record as one page-cache append; anything else
    gets one write of at most PIPE_BUF (cut lines keep their newline), so a line is never interleaved.
    Boundary: a storage stall that blocks a page-cache append of a few hundred bytes blocks the reads every call
    already makes on the same filesystem first (the acting record, the approvals), so no deadline here can bound
    it, and handing records to a worker would lose the rows of short-lived callers, which exit at once."""
    flags = os.O_WRONLY | os.O_APPEND | os.O_NONBLOCK | os.O_NOCTTY | os.O_CLOEXEC | (os.O_CREAT if create else 0)
    try:
        fd = os.open(target, flags, 0o644)
    except OSError:  # fail-direction: a destination that cannot be opened at once gets no record, never a wait
        return
    try:
        regular = stat.S_ISREG(os.fstat(fd).st_mode)
        if regular_only and not regular:
            return                                    # a log path holding a FIFO or device is not a log
        if not regular and len(data) > select.PIPE_BUF:
            data = data[:select.PIPE_BUF - 1] + b"\n"   # a pipe: one atomic write, and the line still ends
        os.write(fd, data)
    except OSError:  # fail-direction: a full pipe (EAGAIN) drops the record, never a wait
        pass
    finally:
        os.close(fd)


def _say_without_blocking(line: str) -> None:
    """Write one diagnostic line to stderr only if it can go now. A descriptor stderr is reopened through
    /proc/self/fd (see _append_now); an in-memory stream (no descriptor) gets a plain write, which cannot block."""
    try:
        fd = sys.stderr.fileno()                    # no flush: a flush is itself a write that can block
    except (AttributeError, OSError, ValueError):
        try:
            sys.stderr.write(line)
        except (AttributeError, OSError, ValueError):  # fail-direction: no usable stderr means no note
            pass
        return
    _append_now(f"/proc/self/fd/{fd}", line.encode("utf-8", "replace"))


def _judge_missing(judge: str, root=None, deadline: float | None = None) -> None:
    """A judge that is configured but not there is a broken setting, not "off": every use silently falls back
    (2026-12-06 to 2026-12-08, after Conclave-SDK moved the judge into its private overlay). Say so on stderr
    each call, and tell the operator once a day per path. The note shares the caller's budget: with none left it
    is neither sent nor stamped, and a note helio did not take (a timeout, an error) is not stamped either, so a
    later call sends it."""
    if deadline is not None and deadline <= time.monotonic():
        return                     # no budget left: no line, no stamp read, no note; a later call does all three
    _say_without_blocking(f"mechanics: the configured judge {judge} does not exist; every use keeps its plain "
                          f"behaviour until {LOCAL_TOML} (or CONCLAVE_JUDGE) names the judge again\n")
    stamp = _root(root) / MISSING_STAMP
    now = time.time()
    try:
        last = json.loads(_read_regular(stamp).decode("utf-8"))
        if last.get("judge") == judge and 0 <= now - float(last.get("at", 0)) < MISSING_EVERY:
            return
    except (OSError, ValueError, TypeError, AttributeError):
        pass                       # fail-direction: no readable stamp means the note is sent, never suppressed
    left = 20.0 if deadline is None else min(20.0, deadline - time.monotonic())
    if left <= 0:
        return
    if not _tell_operator(f"mechanics judge: the configured judge {judge} does not exist; every use is falling "
                          "back", timeout=left):
        return
    if deadline is not None and deadline <= time.monotonic():
        return                     # the note used the rest: unstamped, a later call sends it again (loses nothing)
    try:
        stamp.parent.mkdir(parents=True, exist_ok=True)
        _replace_with(stamp, json.dumps({"judge": judge, "at": now}).encode("utf-8"))
    except OSError:
        pass                       # fail-direction: an unwritten stamp sends the note again, which loses nothing


TELL_ARGV = ["helio", "tell", "impossible/main"]   # `helio tell <to> <subject> < body`: a heads-up


def _tell_operator(line: str, timeout: float = 20) -> bool:
    """One Heliograph heads-up to the operator's session. Best effort: the line is made safe for an argument (no
    NUL, no control characters, at most 300 characters), it is both subject and body (helio refuses an empty
    body), it is keyed so a repeat sends nothing new, and no failure reaches the caller. True when helio took the
    note (exit 0). (Until 2026-12-08 this called `helio send`, a verb Heliograph never had, so no note was ever
    delivered and nothing said so.)"""
    line = "".join(c if c.isprintable() else " " for c in line)[:300]
    try:
        return subprocess.run([*TELL_ARGV, line, "--key", "mechanics:" + line, "--"], input=line.encode("utf-8"),
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=timeout,
                              check=False).returncode == 0
    except (OSError, subprocess.SubprocessError, ValueError):  # fail-direction: an unsent note loses nothing
        return False


class _TagLines:
    """The judge's protocol lines (`judge: served by ...`, `judge: daily spend cap reached ...`) wherever they fall in
    its standard error: the 4 KB excerpt keeps only the start, and a tag printed after long diagnostics must still
    be read. One framer decides what a line is, so the rules hold however the stream is split into reads:

    - A line ends at LF; one CR right before that LF belongs to the ending. A line cut off by EOF keeps every byte,
      so a CR there is content (and a tag carrying it does not parse). The last unterminated line counts only once
      close() says the stream reached EOF: a run stopped at its deadline mid-line reports its last whole claim.
    - LINE_MAX bounds the payload, after the ending is taken off; only the first LINE_MAX + 1 bytes are held.
    - A line is a serving claim when `judge: served by` is followed by anything but a word character (a space, a
      tab, a colon, nothing). The boundary is wide on purpose, the tag grammar strict: the LAST claim decides:
      it names a pair only when it is a whole well-formed tag, and an overlong or malformed one makes the pair
      unknown, never an earlier claim's. Other lines (`judge: served bytes: 72`) are diagnostics and change nothing.
    - A cap line is the cap phrase not followed by a word character (`reached_at` is a diagnostic), when it fits."""
    LINE_MAX = 512
    CLAIM_RE = re.compile(rb"judge: served by(?![A-Za-z0-9_])")
    # The lines the bulk scan hands to _end(): a possible claim or cap line, with the same boundary as CLAIM_RE and
    # CAPPED_RE (anything but a word character, or the end of the line), and nothing else.
    PROTOCOL_LINE_RE = re.compile(rb"^judge: (?:served by|daily spend cap reached)(?![A-Za-z0-9_])[^\n]*", re.M)

    def __init__(self):
        self.kinds = {}                          # "served" -> last claim's payload (b"" unknown); "capped" -> line
        self.closed = False                      # the stream reached EOF
        self._start()

    def close(self) -> None:
        self.closed = True

    def _start(self):
        self.head, self.n, self.last = bytearray(), 0, b""

    @property
    def lines(self):
        return list(self.kinds.values())

    def _end(self, by_lf: bool) -> None:
        plen = self.n - 1 if by_lf and self.last == b"\r" else self.n
        overlong = plen > self.LINE_MAX
        payload = bytes(self.head[:min(plen, self.LINE_MAX)])
        if self.CLAIM_RE.match(payload):
            self.kinds["served"] = b"" if overlong else payload
        elif not overlong and CAPPED_RE.match(payload.decode("utf-8", "replace")):
            self.kinds["capped"] = payload
        self._start()

    def _take(self, part: bytes) -> None:
        """Add bytes of the current line (no LF in them)."""
        if part:
            room = self.LINE_MAX + 1 - len(self.head)
            if room > 0:
                self.head += part[:room]
            self.n += len(part)
            self.last = part[-1:]

    def feed(self, chunk: bytes) -> None:
        """Only the line a read starts inside and the line it ends inside are framed byte by byte. The complete
        lines between them are scanned in C for `judge: ` lines alone: no other line can be a claim or a cap line,
        so skipping them is the same result at a cost that does not grow with how many diagnostic lines there are,
        prefixed `judge: ` diagnostics included."""
        first = chunk.find(b"\n")
        if first < 0:
            self._take(chunk)
            return
        self._take(chunk[:first])
        self._end(by_lf=True)
        last = chunk.rfind(b"\n")
        if last > first:
            middle = chunk[first + 1:last + 1]          # complete lines, each ending in LF
            for found in self.PROTOCOL_LINE_RE.finditer(middle):
                start, stop = found.span()              # stop is the LF's index
                self.head = bytearray(middle[start:min(stop, start + self.LINE_MAX + 1)])
                self.n, self.last = stop - start, middle[stop - 1:stop]
                self._end(by_lf=True)
        self._take(chunk[last + 1:])

    def result(self) -> tuple[str, bool]:
        """(the pair the last serving claim names or "", whether a cap line came), read only from protocol lines,
        never from the diagnostic excerpt."""
        if self.n and self.closed:
            self._end(by_lf=False)               # the last line, cut off by EOF
        line = self.kinds.get("served")
        found = SERVED_RE.fullmatch(line.decode("utf-8", "replace")) if line else None
        return (found.group(1) if found else ""), "capped" in self.kinds


def _run_judge(argv, request: bytes, cwd: str, env: dict, timeout: float, deadline: float | None = None,
               tags=None):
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
        # The caller may pass its own reader, so a run that fails (deadline, output limit) still says who served.
        tags = _TagLines() if tags is None else tags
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
                    if key.fileobj is proc.stderr:
                        tags.close()
                    sel.unregister(key.fileobj)
                    continue
                if key.fileobj is proc.stdout:
                    out += chunk
                    if len(out) > OUTPUT_LIMIT:
                        failed = True        # more than any answer: never read a prefix as the answer
                        break
                else:
                    tags.feed(chunk)
                    if len(err) < 4096:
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
                    # Only what was already buffered when the exit was seen: a writer outside the group that keeps
                    # refilling the pipe never extends the call. Past the budget, or once a signal is recorded,
                    # stop too: the cleanup path takes over.
                    try:
                        left_bytes = int.from_bytes(fcntl.ioctl(key.fileobj.fileno(), termios.FIONREAD, bytes(4)),
                                                    sys.byteorder)
                    except OSError:
                        left_bytes = 0
                    # stderr reads one byte more, so an EOF already there is seen (it finalizes the last tag line);
                    # stdout reads exactly what was buffered, so nothing written after the exit joins the answer.
                    if key.fileobj is proc.stderr:
                        left_bytes += 1
                    while left_bytes > 0 and time.monotonic() <= end and not got:
                        try:
                            chunk = os.read(key.fileobj.fileno(), min(65536, left_bytes))
                        except (BlockingIOError, OSError):
                            break
                        if not chunk:
                            if key.fileobj is proc.stderr:
                                tags.close()
                            break
                        left_bytes -= len(chunk)
                        if key.fileobj is proc.stdout:
                            out += chunk
                            if len(out) > OUTPUT_LIMIT:
                                failed = True
                                break
                        else:
                            tags.feed(chunk)
                            if len(err) < 4096:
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
                        result = (proc.returncode, bytes(out), err.decode("utf-8", "replace"), *tags.result())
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


def _read_answer(rc, data: bytes, schema: dict, accept):
    """The answer dict of a judge run, or None when the run did not give a whole, valid answer."""
    if len(data) > OUTPUT_LIMIT or rc not in (EXIT_OK, EXIT_SWITCHED):
        return None                       # more than any answer: never read a prefix as the answer
    try:
        answer = json.loads(data.decode("utf-8"))  # strict: a byte that is not UTF-8 is a broken answer
    except (UnicodeDecodeError, ValueError, RecursionError):   # nesting past the decoder's limit is broken too
        return None
    if not isinstance(answer, dict) or not _schema_ok(answer, schema):
        return None
    if accept is not None:
        try:
            if not accept(answer):
                return None
        except (KeyError, TypeError, ValueError, IndexError):
            return None
    return answer


def _log_judge(use: str, outcome: str, served: str, shape: str, root=None) -> None:
    """One decision-log line per judge call: what came of it and which pair answered. Best effort."""
    line = {"at": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()), "use": use, "judge": outcome,
            "served_by": served, "shape": shape}
    path = _root(root) / REPORT_LOG
    try:
        path.parent.mkdir(parents=True, exist_ok=True)
    except OSError:  # fail-direction: the record is advisory; the call's result already stands
        return
    _append_now(str(path), (json.dumps(line, sort_keys=True) + "\n").encode("utf-8"), create=True, regular_only=True)


def ask(use: str, question: str, evidence: list, schema: dict, root=None, timeout: int = DEFAULT_TIMEOUT,
        environ=None, model: str | None = None, accept=None, deadline: float | None = None,
        providers: list | None = None, log_as: str | None = None):
    """The judge's answer as an Answer (a dict), or None on any failure (the caller falls back). `accept(answer)` is
    the use's check of the WHOLE answer against what it asked (indices inside the request, one entry per item, names
    that are not blank); False makes the answer a failure exactly like a failed call, so no caller ever acts on part
    of an answer. `deadline` (time.monotonic()) is a budget the caller shares across several calls: the call never
    runs past it. `providers` fixes the provider list (the replay harness pins one pair); otherwise a routed use
    sends only the pairs its replay passed on, or its whole order while it acts on none. Every call that reaches the
    judge adds one line to the decision log: served (with the pair), capped (the judge's daily spend cap) or
    failed. An approved-shape answer whose pair is no longer approved when it returns is dropped (unapproved).
    `log_as` counts the call under another use than the one asked (a use deciding on another use's request).
    The deadline bounds the judge, its pipes and every wait on another process; it does not bound the storage the
    repository sits on: a small append to a regular log file is a synchronous page-cache write, so a filesystem
    stalled in writeback can still hold the call briefly (see _append_now). An answer received inside the budget
    is then validated and used even if validation ends after it: that is CPU work bounded by OUTPUT_LIMIT (about
    0.1 s for a 1 MiB answer), not a wait, and throwing away an answer already paid for helps no caller."""
    # One absolute end for the whole call: the judge, its fallback note and the missing-judge note all share it,
    # so a caller that passes only a relative timeout is never held past it.
    end = time.monotonic() + timeout
    deadline = end if deadline is None else min(deadline, end)
    why = check_request(use, question, evidence, schema, root)
    if why:
        raise ValueError("mechanics request refused: " + why)
    judge = judge_path(root, environ)
    if not judge:
        return None
    if not os.path.isfile(judge):
        _judge_missing(judge, root, deadline)
        return None
    key, order = route(use)
    request = {"use": use, "question": question, "evidence": evidence, "schema": schema,
               "repository": "impossible-os", "key": key}
    if model:
        request["model"] = model
    sent = set()                          # the pairs an approved-shape request offered the judge
    if providers is not None:
        request["providers"], shape = providers, "pinned"
    elif order is not None:
        passed = current_pairs(use, root)
        chosen = [pm for pm in order if pair_name(*pm) in passed]
        shape = "approved" if chosen else "report"
        request["providers"] = [{"provider": p, "model": m} for p, m in (chosen or order)]
        sent = {pair_name(*pm) for pm in chosen}
    else:
        shape = "default"
    # Only what the judge needs to run: it reads its own key from ~/.conclave/secrets/, so no credential the caller
    # holds (an alert URL the run exported, an API key) reaches it or its subscription fallback.
    source = os.environ if environ is None else environ
    env = {k: v for k, v in source.items() if k in JUDGE_ENV or k.startswith(("LC_", "CONCLAVE_JUDGE"))}
    if deadline is not None:
        timeout = min(timeout, deadline - time.monotonic())
        if timeout <= 0:
            return None                   # the caller's budget is spent: a failed call, so it keeps its behaviour
    tags = _TagLines()
    ran = _run_judge([sys.executable, judge, use], json.dumps(request).encode("utf-8"), str(_root(root)), env,
                     timeout, deadline=deadline, tags=tags)
    if ran is None:
        # No answer to use, but the pair the judge already named is kept on the log row.
        _log_judge(log_as or use, "failed", tags.result()[0], shape, root)
        return None
    rc, data, note, served, capped = ran
    answer = _read_answer(rc, data, schema, accept)
    if answer is None:
        _log_judge(log_as or use, "capped" if capped else "failed", served, shape, root)
        return None
    if shape == "approved" and (served not in sent or served not in current_pairs(use, root)):
        # The judge answered on a pair it was not sent, the pair was withdrawn while it answered, or it did not say
        # who answered: the use acts only on a sent pair its replay passed on, so the caller keeps its behaviour.
        _log_judge(log_as or use, "unapproved", served, shape, root)
        return None
    _log_judge(log_as or use, "served", served, shape, root)
    answer = Answer(answer, served, shape)
    if rc == EXIT_SWITCHED:
        # The note shares the caller's budget: with no time left it is skipped, and the valid answer still returns.
        left = 20.0 if deadline is None else min(20.0, deadline - time.monotonic())
        if left > 0:
            _tell_operator("mechanics judge: " + (note.strip().splitlines()
                                                  or ["moved to the subscription fallback"])[0], timeout=left)
    return answer


def acting_record(root=None) -> dict:
    try:
        data = json.loads(_read_regular(_root(root) / MECHANICS_JSON).decode("utf-8"))
    except (OSError, ValueError):  # fail-direction: no record means every use is report-only
        return {}
    uses = data.get("uses") if isinstance(data, dict) else None
    return uses if isinstance(uses, dict) else {}


def _entry(use: str, root=None, record=None) -> dict:
    entry = (acting_record(root) if record is None else record).get(use)
    return entry if isinstance(entry, dict) else {}


def default_approved(use: str, root=None, record=None) -> bool:
    """True when the use's replay in the judge's default shape is recorded as passed."""
    entry = _entry(use, root, record)
    return entry.get("replay") == "passed" and bool(entry.get("evidence"))


def approved_pairs(use: str, root=None, record=None) -> set:
    """The provider/model pairs the use's pinned replays passed on, each with its evidence."""
    pairs = _entry(use, root, record).get("pairs")
    if not isinstance(pairs, dict):
        return set()
    return {name for name, rec in pairs.items() if isinstance(rec, dict) and rec.get("evidence")}


def current_pairs(use: str, root=None, record=None) -> set:
    """The approved pairs that are on the use's route now: a pair a replay passed but the route has since dropped
    never serves the use."""
    order = route(use)[1] or ()
    return approved_pairs(use, root, record) & {pair_name(*pm) for pm in order}


def may_act(use: str, root=None, record=None) -> bool:
    """True only when the use's replay is recorded as passed in the shape it asks in: a routed use on at least one
    pair of its route, a use without a route in the judge's default shape."""
    order = route(use)[1]
    if order is None:
        return default_approved(use, root, record)
    return bool(current_pairs(use, root, record))


def acts_on(use: str, answer, root=None) -> bool:
    """Whether the use may act on this answer now. A routed use acts only on an approved-shape answer whose pair is
    still approved; a use without a route acts on a default-shape answer while its default replay stands. An answer
    asked any other way (the whole order while nothing was approved, a pinned replay) never acts."""
    routed = route(use)[1] is not None
    if not isinstance(answer, Answer):
        return False if routed else may_act(use, root)
    if answer.shape == "approved":
        return routed and bool(answer.served) and answer.served in current_pairs(use, root)
    if answer.shape == "default":
        return not routed and default_approved(use, root)
    return False


def _update_record(root, change) -> None:
    """Apply change(data) to .conclave/mechanics.json under its lock: the read, the change and the replace happen
    as one step, so concurrent writers never lose each other's entries."""
    path = _root(root) / MECHANICS_JSON
    path.parent.mkdir(parents=True, exist_ok=True)
    with _record_lock(path):
        try:
            data = json.loads(_read_regular(path).decode("utf-8"))   # a non-regular record fails at once
        except FileNotFoundError:
            data = {}
        if change(data) is False:
            return
        _replace_with(path, (json.dumps(data, indent=2, sort_keys=True) + "\n").encode("utf-8"))


def record_replay(use: str, evidence: str, at: str, root=None) -> None:
    """Record a passed replay (atomically), which lets the use act."""
    if use not in USES:
        raise ValueError("unknown use %r" % use)
    _update_record(root, lambda d: d.setdefault("uses", {}).setdefault(use, {}).update(
        {"replay": "passed", "evidence": evidence, "at": at}))


def _drop(uses: dict, use: str, pair: str | None) -> bool:
    """Remove one approval of a use (its default-shape replay, or one pair); True when the record changed. The
    use's entry goes when nothing approves it any more."""
    entry = uses.get(use)
    if not isinstance(entry, dict):
        return False
    if pair is None:
        changed = any(k in entry for k in ("replay", "evidence", "at"))
        for k in ("replay", "evidence", "at"):
            entry.pop(k, None)
    else:
        pairs = entry.get("pairs") if isinstance(entry.get("pairs"), dict) else {}
        changed = pairs.pop(pair, None) is not None
        if not pairs:
            entry.pop("pairs", None)
    if not entry:
        del uses[use]
    return changed


def withdraw_replay(use: str, root=None) -> None:
    """Remove a use's default-shape activation (its replay failed), under the record's lock; pairs its pinned
    replays passed on stay."""
    _update_record(root, lambda data: _drop(data.get("uses") or {}, use, None) or False)


def settle_replay(use: str, passed: bool, evidence_path, text: str, at: str, root=None,
                  pair: str | None = None) -> None:
    """A --record replay's outcome, under the record's lock (so of two concurrent records the later decides both),
    with the two writes ordered so an interruption between them leaves only the safe state. A pass writes its
    evidence and then records the use: stopped between, the old activation names evidence that now says passed. A
    failure withdraws the use and then writes its evidence: stopped between, the use is report-only beside the old
    evidence. Neither order can leave an activation beside evidence that says failed. `pair` settles one
    provider/model approval of the use (a pinned replay, with its own evidence file) and leaves every other
    approval of the use as it is."""
    import fcntl
    if use not in USES:
        raise ValueError("unknown use %r" % use)
    base = _root(root)
    evidence_path = Path(evidence_path)
    rel = evidence_path.resolve().relative_to(base.resolve()).as_posix()
    path = base / MECHANICS_JSON
    path.parent.mkdir(parents=True, exist_ok=True)

    def replace(target, body):
        _replace_with(target, body.encode("utf-8"))

    with _record_lock(path):
        try:
            data = json.loads(_read_regular(path).decode("utf-8"))   # a non-regular record fails at once
        except FileNotFoundError:
            data = {}
        uses = data.setdefault("uses", {})
        if passed:
            replace(evidence_path, text)
            entry = uses.setdefault(use, {})
            if pair is None:
                entry.update({"replay": "passed", "evidence": rel, "at": at})
            else:
                entry.setdefault("pairs", {})[pair] = {"evidence": rel, "at": at}
            replace(path, json.dumps(data, indent=2, sort_keys=True) + "\n")
        else:
            if _drop(uses, use, pair):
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
    except OSError:  # fail-direction: the record is advisory; the decision already stands
        return
    _append_now(str(path), (json.dumps(line, sort_keys=True, default=str) + "\n").encode("utf-8"),
                create=True, regular_only=True)


def report_only(use: str, action: str, detail=None, root=None, log=None) -> None:
    """Log what a use would have done (acted: false). `log` names another file (the review gates keep theirs in
    the reviews directory, outside every review candidate)."""
    _log_decision(use, action, False, detail, root, log)


def decide(use: str, action: str, detail=None, root=None, log=None, answer=None) -> bool:
    """True when the use may act on `action`. Every decision is logged with `acted`, so whether a use is active,
    and what it did, can be read back (`mechanics.py --status`). `answer` is the judge answer the action rests on:
    a routed use acts only when it is given and its pair is still approved (acts_on); a decision about a routed
    use with no answer never acts."""
    acted = acts_on(use, answer, root) if answer is not None or route(use)[1] is not None else may_act(use, root)
    if isinstance(answer, Answer) and answer.served:
        detail = {**(detail if isinstance(detail, dict) else {"detail": detail} if detail is not None else {}),
                  "served_by": answer.served}
    _log_decision(use, action, acted, detail, root, log)
    return acted


def status(root=None, extra_logs=()) -> dict:
    """{use: {"acts": bool, "acted": n, "report_only": n, "last": time}} from the acting record and the logs."""
    record = acting_record(root)                 # one snapshot for every use's flag
    out = {u: {"acts": may_act(u, root, record), "acted": 0, "report_only": 0, "last": None} for u in USES}
    for path in [_root(root) / REPORT_LOG, *extra_logs]:
        try:
            fd = os.open(path, os.O_RDONLY | os.O_NONBLOCK | os.O_NOCTTY | os.O_CLOEXEC)
        except OSError:
            continue
        try:
            regular = stat.S_ISREG(os.fstat(fd).st_mode)
        except OSError:
            regular = False
        if not regular:                          # a FIFO, device or directory at a log path is not a log
            os.close(fd)
            continue
        with os.fdopen(fd, encoding="utf-8", errors="replace") as handle:   # streamed: one row in memory
            for line in handle:
                _count(out, line)
    return out


def _count(out: dict, line: str) -> None:
    """Count one log row into status()'s table."""
    try:
        e = json.loads(line)
    except ValueError:
        return
    u = out.get(e.get("use")) if isinstance(e, dict) else None
    if u is None:
        return
    if "judge" in e:
        # A judge call, not a decision: counted per outcome and pair, never as acted or report-only.
        tally = u.setdefault("judge", {})
        name = "%s %s" % (e["judge"], e.get("served_by") or "-")
        tally[name] = tally.get(name, 0) + 1
        return
    u["acted" if e.get("acted") else "report_only"] += 1
    u["last"] = max(filter(None, [u["last"], e.get("at")]), default=None)


if __name__ == "__main__":
    if sys.argv[1:] == ["--status"]:
        # The reviews directory the dispatcher used: CODEX_REVIEWS_DIR when set (as codex-dispatch.sh reads it).
        reviews = Path(os.environ.get("CODEX_REVIEWS_DIR") or ROOT / ".claude" / "overnight" / "reviews")
        reviews = (reviews if reviews.is_absolute() else ROOT / reviews) / "mechanics-report.jsonl"
        print(json.dumps(status(extra_logs=[reviews]), indent=1, sort_keys=True))
        sys.exit(0)
    sys.stderr.write("usage: mechanics.py --status\n")
    sys.exit(2)
