#!/usr/bin/env python3
"""Approve this checkout's Codex Stop hook through Codex's own app-server (lanes section 47).

Codex runs a project's `.codex/hooks.json` only once each hook is approved: the approval is a `trusted_hash` under
`hooks.state` in the user's `config.toml`, which the interactive client writes when its operator says yes. Codex's
app-server offers the same step to any client: `hooks/list` returns each hook's `key`, `currentHash` and
`trustStatus` (`trusted`, `untrusted`, `modified`), and `config/value/write` records the hash. This script does that
for one hook only, the Stop hook whose command runs `scripts/agy-hook-bridge.py codex-stop` from the checkout's own
`.codex/hooks.json`, so a Codex lane is held like every other lane without a person at the keyboard. It never
approves another hook, and Codex computes every hash. Adapted from Impossible Brand's `scripts/codex-hook-trust.py`
(2026-12-13), with its Windows job-object code removed: this repository runs on Linux and WSL only.

    python3 scripts/codex-hook-trust.py [--root DIR]          # approve the Stop hook when it is not trusted
    python3 scripts/codex-hook-trust.py [--root DIR] --check  # report only: exit 0 when trusted, 1 when not

Exit 2 when Codex is not installed, its app-server does not answer within 30 seconds, or the checkout has no such
hook. `CODEX_HOOK_TRUST_SERVER`, a JSON list of strings, names another server command (tests use a stub);
`CODEX_HOOK_TRUST_TIMEOUT` the seconds to wait for each answer.
"""
from __future__ import annotations

import json
import os
from pathlib import Path
import queue
import shutil
import signal
import subprocess
import sys
import threading
import time

ROOT = Path(__file__).resolve().parents[1]
# The one command the hook may run: the bridge's Codex stop from the checkout's own top level. Only a project Stop
# hook running exactly this is approved, whatever else a hooks file holds (Astra, round 2, 2026-12-13).
CANONICAL = 'python3 "$(git rev-parse --show-toplevel)/scripts/agy-hook-bridge.py" codex-stop'
TIMEOUT = float(os.environ.get("CODEX_HOOK_TRUST_TIMEOUT") or 30.0)
# The whole approval's budget: every answer waits at most what is left of it, so the helper ends on its own before a
# caller's bound (lanes.py gives it 25 s) and never needs killing mid-write.
TOTAL = float(os.environ.get("CODEX_HOOK_TRUST_TOTAL") or 20.0)
_END = time.monotonic() + TOTAL


class TrustError(Exception):
    """A refusal the command line prints as one line and exit 2."""


def _server_command() -> list[str]:
    override = os.environ.get("CODEX_HOOK_TRUST_SERVER")
    if override:
        try:
            command = json.loads(override)
        except ValueError:
            command = None
        if not (isinstance(command, list) and command and all(isinstance(part, str) for part in command)):
            raise TrustError("CODEX_HOOK_TRUST_SERVER must be a JSON list of strings (the server command)")
        return command
    codex = shutil.which("codex")
    if codex is None:
        raise TrustError("codex is not installed (not on PATH)")
    return [codex, "app-server"]


def _die_with_parent() -> None:
    """In the server's child, before exec: the kernel kills it when this helper dies, however the helper dies
    (SIGKILL included), so no interruption can orphan it (prctl PR_SET_PDEATHSIG, Linux)."""
    import ctypes  # noqa: PLC0415
    ctypes.CDLL(None, use_errno=True).prctl(1, signal.SIGKILL)   # PR_SET_PDEATHSIG = 1


class AppServer:
    """`codex app-server` over stdio: one JSON-RPC object a line, in a process group of its own that close() ends
    whole, children included, on every exit: an answer, a refusal, a timeout, an interruption (main() turns SIGTERM,
    SIGINT and SIGHUP into an exit that runs it)."""

    def __init__(self, command: list[str], cwd: Path):
        self.replies: queue.Queue = queue.Queue()
        self.next_id = 0
        # The server dies with this helper whatever ends it (Astra, rounds 3 and 4, 2026-12-13: every in-process
        # cleanup left a window an interruption could land in), and close() ends its whole group on every normal path.
        self.proc = subprocess.Popen(command, cwd=str(cwd), stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     stderr=subprocess.DEVNULL, text=True, encoding="utf-8", start_new_session=True,
                                     preexec_fn=_die_with_parent)
        try:
            threading.Thread(target=self._read, daemon=True).start()
        except BaseException:
            self.close()
            raise

    def _read(self) -> None:
        assert self.proc.stdout is not None
        for line in self.proc.stdout:
            try:
                message = json.loads(line)
            except ValueError:
                continue
            if isinstance(message, dict) and "id" in message:
                self.replies.put(message)

    def call(self, method: str, params: dict) -> dict:
        self.next_id += 1
        assert self.proc.stdin is not None
        self.proc.stdin.write(json.dumps({"jsonrpc": "2.0", "id": self.next_id, "method": method, "params": params}) + "\n")
        self.proc.stdin.flush()
        while True:
            wait = min(TIMEOUT, _END - time.monotonic())
            if wait <= 0:
                raise TrustError(f"the approval ran out of its {TOTAL:.0f} s before {method} was answered")
            try:
                message = self.replies.get(timeout=wait)
            except queue.Empty:
                raise TrustError(f"codex app-server did not answer {method} within {wait:.0f} seconds") from None
            if message.get("id") != self.next_id:
                continue
            if "error" in message:
                raise TrustError(f"codex app-server refused {method}: {message['error']}")
            return message.get("result") or {}

    def notify(self, method: str) -> None:
        assert self.proc.stdin is not None
        self.proc.stdin.write(json.dumps({"jsonrpc": "2.0", "method": method}) + "\n")
        self.proc.stdin.flush()

    def close(self) -> None:
        """End the server's whole process group, whether or not its first process is still running."""
        try:
            os.killpg(self.proc.pid, signal.SIGKILL)
        except ProcessLookupError:  # every process in the group has ended already
            pass
        for pipe in (self.proc.stdin, self.proc.stdout):
            if pipe is not None:
                try:
                    pipe.close()
                except OSError:  # a pipe whose far end died mid-write is closed all the same
                    pass
        try:
            self.proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            print(f"codex-hook-trust: app-server {self.proc.pid} still running after kill", file=sys.stderr)


def _session(root: Path):
    server = AppServer(_server_command(), root)
    try:
        server.call("initialize", {"clientInfo": {"name": "impossible-os-codex-hook-trust", "version": "1"}})
        server.notify("initialized")
    except BaseException:
        server.close()
        raise
    return server


def _same_file(a: str, b: Path) -> bool:
    try:
        return os.path.realpath(a) == os.path.realpath(str(b))
    except (OSError, ValueError):
        return False


def registered(root: Path) -> bool:
    """Whether the checkout's own `.codex/hooks.json` registers the canonical command as a Stop hook."""
    try:
        data = json.loads((root / ".codex" / "hooks.json").read_text(encoding="utf-8"))
        return any(h.get("command") == CANONICAL for g in data["hooks"]["Stop"] for h in g["hooks"])
    except (OSError, ValueError, KeyError, TypeError, AttributeError):
        return False


def stop_hooks(listing: dict, root: Path) -> list[dict]:
    """This checkout's Codex Stop hooks among a `hooks/list` answer: project Stop hooks from its own
    `.codex/hooks.json` whose command is exactly CANONICAL, which that file must register too."""
    hook_file = root / ".codex" / "hooks.json"
    if not registered(root):
        raise TrustError(f"{hook_file} changed and no longer registers the canonical Stop command: {CANONICAL}")
    found = []
    for entry in listing.get("data", []):
        for hook in entry.get("hooks", []):
            if (hook.get("source") == "project" and hook.get("eventName") == "stop"
                    and _same_file(str(hook.get("sourcePath", "")), hook_file)
                    and hook.get("command") == CANONICAL):
                found.append(hook)
    return found


def _list(root: Path) -> list[dict]:
    server = _session(root)
    try:
        return stop_hooks(server.call("hooks/list", {"cwds": [str(root)]}), root)
    finally:
        server.close()


def _write(root: Path, key_path: str, value: dict) -> None:
    if not registered(root):                 # checked again at every write: the file may change during discovery
        raise TrustError(f"{root / '.codex' / 'hooks.json'} changed and no longer registers the canonical Stop "
                         f"command: {CANONICAL}")
    server = _session(root)
    try:
        server.call("config/value/write", {"keyPath": key_path, "mergeStrategy": "upsert", "value": value})
    finally:
        server.close()


def trust(root: Path = ROOT, check: bool = False) -> list[dict]:
    """Each Stop hook's key, its trust status before, and whether it was approved now. Codex lists a project's hooks
    only once the project is trusted (`projects.<path>.trust_level`), so a project whose hooks are not listed is
    trusted first, as the interactive client does when its operator says yes."""
    root = Path(root).resolve()
    if not (root / ".codex" / "hooks.json").is_file():
        raise TrustError(f"{root / '.codex' / 'hooks.json'} does not exist")
    # Checked before anything is written: a checkout whose hooks file does not register exactly the canonical command
    # is refused with no change to Codex's config, project trust included (Astra, round 3, 2026-12-13).
    if not registered(root):
        raise TrustError(f"{root / '.codex' / 'hooks.json'} does not register the canonical Stop command: {CANONICAL}")
    hooks = _list(root)
    if not hooks and not check:
        _write(root, "projects", {str(root): {"trust_level": "trusted"}})
        hooks = _list(root)
    if not hooks:
        raise TrustError("Codex lists no Stop hook running agy-hook-bridge.py codex-stop for this checkout; "
                         "the project may not be trusted in Codex yet")
    results = []
    for hook in hooks:
        status = str(hook.get("trustStatus"))
        enabled = hook.get("enabled", True) is not False
        approved = False
        # A hook the operator disabled in Codex stays disabled: the choice is theirs. It is reported, never re-enabled.
        if status != "trusted" and enabled and not check:
            _write(root, "hooks.state", {hook["key"]: {"trusted_hash": hook["currentHash"]}})
            approved = True
        results.append({"key": hook["key"], "status": status, "enabled": enabled, "approved": approved})
    return results


def _exit_on_signal(signum, frame):  # noqa: ARG001  (the signal handler's signature)
    raise SystemExit(128 + signum)          # unwinds through close(); a server it misses dies with this process


def main(argv: list[str]) -> int:
    for sig in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
        signal.signal(sig, _exit_on_signal)
    args = list(argv)
    root = ROOT
    if "--root" in args:
        i = args.index("--root")
        if i + 1 >= len(args):
            print(__doc__.split("\n\n")[2], file=sys.stderr)
            return 2
        root = Path(args[i + 1])
        del args[i:i + 2]
    check = args == ["--check"]
    if args and not check:
        print(__doc__.split("\n\n")[2], file=sys.stderr)
        return 2
    try:
        results = trust(root, check=check)
    except (TrustError, OSError) as error:
        print(f"codex-hook-trust: {error}", file=sys.stderr)
        return 2
    for result in results:
        word = "approved" if result["approved"] else result["status"]
        if not result["enabled"]:
            word += ", disabled in Codex"
        print(f"codex-hook-trust: {word}: {result['key']}")
    if any(not r["enabled"] for r in results) or (check and any(r["status"] != "trusted" for r in results)):
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
