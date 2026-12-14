#!/usr/bin/env python3
# PostToolUse Bash hook: when the just-completed Bash invocation
# created a `git commit` that touched any boot-path file, run the
# end-to-end boot smoke test (scripts/test-smoke.sh) and report
# the result via systemMessage.
#
# Extracted from .claude/settings.json inline-Python (TODO-08
# section 7). M1 design-review fix: detection no longer relies on
# `cmd.startswith("git commit")` -- it uses the same alias-aware
# classifier as section_commit_gate so wrapped commit invocations
# are detected correctly.
#
# Hook category: REMINDER. Not a wrap.sh candidate (same reason
# as post_commit_smoketest.py -- wrapped-commit detection requires
# the full classifier, not a substring prefilter).
import contextlib
import io
import json
import os
import subprocess
import sys
import time
from pathlib import Path

_HOOK_DIR = Path(__file__).resolve().parent
if str(_HOOK_DIR) not in sys.path:
    sys.path.insert(0, str(_HOOK_DIR))

# pylint: disable=wrong-import-position
import section_commit_gate as scg  # noqa: E402
import _postcommit_lock as pclock  # noqa: E402


# Any kernel or boot source can break the boot path.
#
# This was an ALLOWLIST of files judged able to break boot. That judgement is
# not maintainable, and it had live counterexamples in the tree: the quota
# pressure DPC runs during boot (its init is a Phase 2 step and the watchdog is
# already armed) yet src/kernel/quota/ was not listed, and the fork+exec frame
# handoff lives in task.c and syscall.c, also unlisted. Both are exactly the
# "cannot break boot" assumption the list encodes, and both were wrong.
#
# So the trigger is the whole product surface: any path that verify_tier.py
# classifies as product or boot (sources, headers, user code, the build and its
# scripts, shipped resources, and every path no rule names). The cost argument
# for an allowlist does not survive measurement either: a smoke run boots in
# ~2.7s on KVM against a 30s budget, which is nothing next to the section that
# produced the commit. The paths and the boot-path list live in verify_tier.py,
# the one list the integrator, the commit gate and the section manifest read.
# Docs, todo/ and the machinery (tooling) do not boot anything.


def _needs_smoke(changed: list[str], root: Path | None = None) -> bool:
    """Whether a commit's paths can change what boots: verify_tier's product or boot tier, by the classifier
    in the tree the commit landed in. A classifier that cannot be loaded counts every changed path as able
    to (fail-direction: a smoke run too many)."""
    paths = [f for f in changed if f]
    if not paths:
        return False
    vt = scg._tree_module(root or Path(__file__).resolve().parents[2], "verify_tier")
    if vt is None:
        return True
    try:
        return vt.classify(paths) in ("product", "boot")
    except Exception:
        return True


def _read_skip_prefix(root: str, parent: str) -> str:
    if not parent:
        return ""
    log_path = root + "/.claude/state/skip-log.jsonl"
    if not os.path.exists(log_path):
        return ""
    try:
        with open(log_path, "r", encoding="utf-8") as f:
            for line in reversed(f.readlines()):
                line = line.strip()
                if not line:
                    continue
                try:
                    rec = json.loads(line)
                except Exception:
                    continue
                if (rec.get("head_sha", "").startswith(parent[:12])
                        and rec.get("reason")):
                    return ("[SKIP_REVIEW_HOOK reason: "
                            + rec["reason"][:160] + "] ")
    except Exception:
        pass
    return ""


def main() -> int:
    try:
        d = json.load(sys.stdin)
    except Exception:
        return 0
    cmd = (d.get("tool_input", {}) or {}).get("command", "") or ""

    try:
        scg._ensure_crc()
        is_commit, _ = scg._bash_is_git_commit(cmd)
    except Exception:
        return 0
    if not is_commit:
        return 0

    # The trees this session's commits landed in, as git's own post-commit
    # hook recorded them: a commit made in another worktree must not start a
    # build in this one, and a refused commit starts nothing. One run per
    # tree, one message for the call.
    messages = []
    for root in scg.commit_landed_roots(d.get("session_id") or "", "smoketest-boot"):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            _for_tree(root)
        for line in out.getvalue().splitlines():
            try:
                text = json.loads(line).get("systemMessage")
            except (ValueError, AttributeError):
                continue
            if text:
                messages.append(text)
    if messages:
        print(json.dumps({"systemMessage": " | ".join(messages)}))
    return 0


def _head_parent(root: str) -> str | None:
    """HEAD's first parent, "" for a root commit, None when git cannot answer."""
    try:
        r = subprocess.run(["git", "rev-parse", "--verify", "-q", "HEAD^1"],
                           cwd=root, text=True, timeout=5, capture_output=True)
        if r.returncode == 0:
            return r.stdout.strip()
        probe = subprocess.run(["git", "rev-parse", "--verify", "-q", "HEAD"],
                               cwd=root, text=True, timeout=5, capture_output=True)
    except (subprocess.TimeoutExpired, OSError):
        return None
    return "" if probe.returncode == 0 else None


def _changed_paths(root: str, parent: str | None = None) -> list[str] | None:
    """The paths HEAD changed against its first parent `parent` (resolved here when not given; for a merge,
    everything it brought onto the branch, not only what its resolution touched), with both names of a
    rename (a file moved out of the boot tier still changed it). A root commit lists its own files. None
    when git cannot answer."""
    if parent is None:
        parent = _head_parent(root)
        if parent is None:
            return None
    try:
        if parent:
            cmd = ["git", "diff", "--no-renames", "--name-only", "-z", parent, "HEAD"]
        else:
            cmd = ["git", "show", "--no-renames", "--name-only", "-z", "--format=", "HEAD"]
        out = subprocess.check_output(cmd, cwd=root, text=True, timeout=5, stderr=subprocess.DEVNULL)
    except (subprocess.CalledProcessError, subprocess.TimeoutExpired, OSError):
        return None
    return [p for p in out.split("\x00") if p.strip()]


_RECEIPT_LOOKUP_CAP_SECS = 8.0
_SMOKE_FALLBACK_RESERVE_SECS = 35.0
# `pclock.run_with_group_timeout` can spend up to 10s in `_kill_and_reap` after the lookup timeout
# expires; reserve that teardown allowance up front so a stalled lookup + reaping can never eat
# into `_SMOKE_FALLBACK_RESERVE_SECS`.
_RECEIPT_REAP_ALLOWANCE_SECS = 10.0


def _receipt_lookup_budget() -> float:
    """Bounded wall-clock budget for the post-commit smoke-receipt lookup so a stalled git or
    toolchain probe (plus group reaping) never starves the fallback `test-smoke.sh` run. When the
    remaining shared deadline is at or below reserve + reap allowance, returns 0.0 to skip lookup."""
    raw_deadline = os.environ.get("IMPOSSIBLE_POSTCOMMIT_DEADLINE", "").strip()
    if not raw_deadline:
        return _RECEIPT_LOOKUP_CAP_SECS
    try:
        left = float(raw_deadline) - time.time()
    except ValueError:
        return _RECEIPT_LOOKUP_CAP_SECS
    usable = left - _SMOKE_FALLBACK_RESERVE_SECS - _RECEIPT_REAP_ALLOWANCE_SECS
    if usable <= 0.0:
        return 0.0
    return min(_RECEIPT_LOOKUP_CAP_SECS, usable)


def _run_smoke_receipt_check_sync(root: Path) -> str | None:
    """Synchronous body of the smoke-receipt check (runs inside a bounded worker subprocess)."""
    receipts = scg._tree_module(root, "receipts")
    if receipts is None:
        return None
    ctx = receipts.ReceiptContext(root) if hasattr(receipts, "ReceiptContext") else None
    try:
        unstaged = scg._unstaged_smoke_inputs(root, receipts, ctx=ctx)
        if unstaged is None or unstaged:
            return None
        ok, why = receipts.check_smoke(root, ctx=ctx) if ctx is not None else receipts.check_smoke(root)
        return why if ok else None
    except Exception:
        return None


def _try_smoke_receipt(root: Path) -> str | None:
    """Under the post-commit lock, check whether the current smoke receipt already covers this
    tree with the same content binding as step 16 (no unstaged smoke inputs + valid smoke receipt).
    Runs the entire lookup (module loading, git, Make, and receipt/image reads) inside a
    group-bounded subprocess so any stalled I/O is killed and reaped within `budget`, preserving
    the fallback smoke reserve."""
    budget = _receipt_lookup_budget()
    if budget <= 0.0:
        return None
    try:
        r = pclock.run_with_group_timeout(
            [sys.executable, str(Path(__file__).resolve()), "--check-receipt", str(root)],
            budget,
            env=os.environ.copy(),
        )
    except (subprocess.TimeoutExpired, OSError):
        return None
    if r.returncode != 0:
        return None
    for line in (r.stdout or "").splitlines():
        if line.startswith("HIT:"):
            return line[4:].strip()
    return None


def _for_tree(root: str) -> int:
    """Run this hook's suite in one tree whose HEAD this session just committed."""
    resolved = _head_parent(root)
    changed = None if resolved is None else _changed_paths(root, resolved)
    # Skipped only when the paths are known and classify below the boot tier: a commit whose paths git
    # could not list is smoked, since it may be a boot-path commit.
    if changed is not None and not _needs_smoke(changed, Path(root)):
        return 0
    parent = resolved or ""

    skip_prefix = _read_skip_prefix(root, parent)

    # Serialize against post_commit_smoketest.py and any other
    # post-commit hook touching build/.  Back-to-back commits stomp
    # each other's intermediate object directories without this lock.
    with pclock.try_acquire() as (acquired, _fd):
        if not acquired:
            head_short = ""
            try:
                head_short = subprocess.check_output(
                    ["git", "rev-parse", "--short", "HEAD"],
                    cwd=root, text=True, timeout=2,
                    stderr=subprocess.DEVNULL,
                ).strip()
            except Exception:
                pass
            return pclock.emit_deferred(
                skip_prefix + "[smoketest-boot]", head_short)

        reused = _try_smoke_receipt(Path(root))
        if reused is not None:
            print(json.dumps({
                "systemMessage": (skip_prefix
                                  + "[smoketest-boot] SMOKE RECEIPT HIT -- "
                                  + reused),
            }))
            return 0

        try:
            result = pclock.run_with_group_timeout(
                ["bash", root + "/scripts/test-smoke.sh"],
                60,
                env={**os.environ, "TIMEOUT_SEC": "30"},
            )
        except subprocess.TimeoutExpired as exc:
            # Process group already SIGKILL'd + reaped by
            # run_with_group_timeout before this except branch
            # runs, so the lock can release safely without
            # leaving QEMU descendants stomping build/.
            if exc.timeout is not None and exc.timeout <= 0:
                status_msg = (
                    "[smoketest-boot] SKIPPED (shared deadline exhausted)"
                    " -- rerun bash scripts/test-smoke.sh manually"
                )
            else:
                secs = max(1, round(float(exc.timeout))) if exc.timeout else 60
                status_msg = (
                    f"[smoketest-boot] TIMED OUT after {secs}s"
                    " -- rerun bash scripts/test-smoke.sh manually"
                )
            print(json.dumps({
                "systemMessage": skip_prefix + status_msg,
                "continue": True,
            }))
            return 0

    out = result.stdout or ""
    if result.returncode == 0 and "SMOKE TEST PASSED" in out:
        accel = "KVM" if "KVM acceleration enabled" in out else "TCG"
        print(json.dumps({
            "systemMessage": (skip_prefix
                              + "[smoketest-boot] SMOKE TEST PASSED "
                              "-- boot reached user shell ("
                              + accel + ")"),
        }))
    else:
        missing = [l.strip() for l in out.splitlines() if "MISSING:" in l]
        msg = missing[-1] if missing else "see build/smoke-test.stripped.log"
        print(json.dumps({
            "systemMessage": (skip_prefix
                              + "[smoketest-boot] SMOKE TEST FAILED -- "
                              + msg[:200]),
            "continue": True,
        }))
    return 0


if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[1] == "--check-receipt":
        hit = _run_smoke_receipt_check_sync(Path(sys.argv[2]))
        if hit is not None:
            print(f"HIT:{hit}")
            sys.exit(0)
        sys.exit(1)
    sys.exit(main())
