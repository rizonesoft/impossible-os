#!/usr/bin/env python3
"""Antigravity CLI hook bridge for Impossible OS.

Translates Antigravity lifecycle payloads (camelCase stdin/stdout contracts
from `.agents/hooks.json`) into Claude Code hook payloads so Antigravity CLI
(`agy`) and Claude Code (`claude`) run the exact same `.claude/hooks/*.py`
gates, state recorders, post-commit smoketest triggers, and unattended Stop
guards with zero duplicated hook logic.
"""
from __future__ import annotations

import contextlib
import fcntl
import json
import os
import re
import signal
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from typing import Any

SCRIPT_REPO = Path(__file__).resolve().parents[1]
_PRE_TOOL_BUDGET_S = 90.0
_STOP_BUDGET_S = 45.0
_CONV_ID_RE = re.compile(r"^[A-Za-z0-9_-]{8,64}$")
_PIPELINE_SKILLS = frozenset({
    "implement-todo-section",
    "implement-ssdt-range",
    "review-todo-section",
    "quality-review-section",
    "create-todo",
    "complete-todo-file",
})
_DOMAIN_QUALITY_PATHS = ("src/", "include/kernel/", "user/")
_MAX_SPOOL = 16          # messages delivered per invocation
_SPOOL_HARD_CAP = 500    # pending messages kept before the oldest are dropped (announced)


def _git_layout(start: Path) -> tuple[Path | None, str]:
    """The checkout holding `start` and its git common dir, found by reading `.git` files the way git
    does (a linked worktree's `.git` file names its gitdir, whose `commondir` names the shared one).
    No subprocess and no git, so checkout discovery never spends a hook's time budget."""
    try:
        cur = Path(os.path.realpath(str(start)))
    except OSError:
        return None, ""
    for top in (cur, *cur.parents):
        dot = top / ".git"
        try:
            if dot.is_dir():
                gitdir = dot
            elif dot.is_file():
                text = dot.read_text(encoding="utf-8").strip()
                if not text.startswith("gitdir:"):
                    return None, ""
                gitdir = Path(text[len("gitdir:"):].strip())
                gitdir = gitdir if gitdir.is_absolute() else top / gitdir
            else:
                continue
            common = gitdir
            commondir = gitdir / "commondir"
            if commondir.is_file():
                rel = Path(commondir.read_text(encoding="utf-8").strip())
                common = rel if rel.is_absolute() else gitdir / rel
            return top, os.path.realpath(str(common))
        except (OSError, UnicodeDecodeError):
            return None, ""
    return None, ""


_OWN_COMMON_DIR = _git_layout(SCRIPT_REPO)[1]


def _safe_conv_id(conv_id: object) -> str:
    s = str(conv_id or "").strip()
    return s if _CONV_ID_RE.fullmatch(s) else ""


def _existing_dir(path_str: object, base_dir: Path) -> str | None:
    if not isinstance(path_str, str) or not path_str.strip():
        return None
    p = Path(path_str.strip())
    if not p.is_absolute():
        p = base_dir / p
    if p.is_dir():
        return str(p)
    for parent in p.parents:
        if parent.is_dir():
            return str(parent)
    return None


def _base_dir_from_payload(payload: dict[str, Any]) -> Path:
    cwd_val = payload.get("cwd")
    if isinstance(cwd_val, str) and cwd_val.strip() and os.path.isdir(cwd_val.strip()):
        return Path(cwd_val.strip())
    wps = payload.get("workspacePaths")
    if isinstance(wps, list):
        for w in wps:
            if isinstance(w, str) and w.strip() and os.path.isdir(w.strip()):
                return Path(w.strip())
    return SCRIPT_REPO


def _resolve_root(payload: dict[str, Any]) -> Path:
    """Resolve the active checkout root (supporting linked worktrees of this repo)."""
    base_dir = _base_dir_from_payload(payload)
    real_script_repo = Path(os.path.realpath(str(SCRIPT_REPO)))
    candidates: list[str] = []
    tc = payload.get("toolCall")
    if isinstance(tc, dict) and isinstance(tc.get("args"), dict):
        args = tc["args"]
        cwd_arg = _existing_dir(args.get("Cwd"), base_dir)
        if cwd_arg:
            candidates.append(cwd_arg)
        for key in ("Path", "TargetFile", "AbsolutePath", "SearchPath", "SearchDirectory"):
            d = _existing_dir(args.get(key), base_dir)
            if d:
                candidates.append(d)
    cwd = payload.get("cwd")
    if isinstance(cwd, str) and cwd.strip():
        candidates.append(cwd.strip())
    wps = payload.get("workspacePaths")
    if isinstance(wps, list):
        for w in wps:
            if isinstance(w, str) and w.strip():
                candidates.append(w.strip())
    for cand in candidates:
        if not os.path.isdir(cand):
            continue
        top, common = _git_layout(Path(cand))
        if top is None or not (top / ".claude" / "hooks").is_dir():
            continue
        if _OWN_COMMON_DIR:
            if common != _OWN_COMMON_DIR:
                continue
        elif Path(os.path.realpath(str(top))) != real_script_repo:
            continue
        return top
    return SCRIPT_REPO


def _read_stdin_json() -> tuple[dict[str, Any], str]:
    try:
        raw = sys.stdin.read()
    except Exception as exc:
        return {}, f"unreadable stdin: {exc}"
    if not raw or not raw.strip():
        return {}, "empty stdin payload"
    try:
        data = json.loads(raw)
    except Exception as exc:
        return {}, f"invalid JSON payload: {exc}"
    if not isinstance(data, dict):
        return {}, "payload must be a JSON object"
    return data, ""


def _is_under_trusted_skill_root(real_file: Path, root: Path) -> bool:
    home = Path.home()
    for base in (
        root / ".claude" / "skills",
        SCRIPT_REPO / ".claude" / "skills",
        home / ".gemini" / "skills",
        home / ".gemini" / "antigravity-cli" / "builtin" / "skills",
        home / ".gemini" / "config" / "plugins",
        home / ".agents" / "skills",
        home / ".claude" / "skills",
        home / ".claude" / "plugins",
    ):
        try:
            trusted = Path(os.path.realpath(str(base)))
        except OSError:
            continue
        try:
            real_file.relative_to(trusted)
            return True
        except ValueError:
            continue
    return False


def _detect_skill_on_read(path_str: str, root: Path, base: dict[str, Any]) -> dict[str, Any] | None:
    """Detect reads of SKILL.md files under trusted skill roots."""
    if not path_str:
        return None
    p = Path(path_str)
    if not p.is_absolute():
        p = Path(str(base.get("cwd") or root)) / p
    try:
        real = Path(os.path.realpath(str(p)))
    except Exception:
        return None
    if real.name != "SKILL.md":
        return None
    for candidate_root in (root, SCRIPT_REPO):
        try:
            skills_dir = Path(os.path.realpath(str(candidate_root / ".claude" / "skills")))
        except Exception:
            continue
        if real.parent.parent == skills_dir:
            skill_name = real.parent.name
            if skill_name:
                return {**base, "tool_name": "Skill", "tool_input": {"skill": skill_name}}
    if real.parent.name == "receiving-code-review" and _is_under_trusted_skill_root(real, root):
        return {**base, "tool_name": "Skill", "tool_input": {"skill": "superpowers:receiving-code-review"}}
    return None


def _file_arg(raw_args: dict[str, Any]) -> str:
    for key in ("Path", "TargetFile", "AbsolutePath"):
        val = raw_args.get(key)
        if isinstance(val, str) and val:
            return val
    return ""


def _effective_cwd(payload: dict[str, Any], root: Path) -> str:
    raw = payload.get("cwd")
    cand = raw.strip() if isinstance(raw, str) and raw.strip() else str(_base_dir_from_payload(payload))
    try:
        real_root = Path(os.path.realpath(str(root)))
        real_cand = Path(os.path.realpath(cand))
        real_cand.relative_to(real_root)
        return cand
    except (OSError, ValueError):
        return str(root)


def _resolve_file_path(path_val: str, base_cwd: str) -> str:
    if not path_val:
        return ""
    p = Path(path_val)
    return path_val if p.is_absolute() else str(Path(base_cwd) / p)


def _extract_tool_response(payload: dict[str, Any]) -> Any:
    for key in ("toolResponse", "toolResult", "response", "output"):
        if key in payload and payload[key] is not None:
            return payload[key]
    return None


def _agent_input_from_dict(entry: dict[str, Any]) -> dict[str, Any]:
    return {
        "subagent_type": str(entry.get("TypeName") or entry.get("SubagentType") or ""),
        "description": str(entry.get("Role") or ""),
        "prompt": str(entry.get("Prompt") or ""),
    }


def translate_extra_agents(payload: dict[str, Any], root: Path) -> list[dict[str, Any]]:
    """Return additional Claude `Agent` payloads when `invoke_subagent` carries `Subagents[1:]`."""
    tc = payload.get("toolCall")
    if not isinstance(tc, dict) or tc.get("name") != "invoke_subagent":
        return []
    raw_args = tc.get("args")
    if not isinstance(raw_args, dict):
        return []
    subs = raw_args.get("Subagents")
    if not isinstance(subs, list) or len(subs) <= 1:
        return []
    conv_id = str(payload.get("conversationId") or "")
    transcript = str(payload.get("transcriptPath") or "")
    cwd = _effective_cwd(payload, root)
    tool_use_id = str(tc.get("id") or "")
    tool_resp = _extract_tool_response(payload)
    out: list[dict[str, Any]] = []
    for entry in subs[1:]:
        if not isinstance(entry, dict):
            continue
        item: dict[str, Any] = {
            "session_id": conv_id,
            "transcript_path": transcript,
            "cwd": cwd,
            "tool_use_id": tool_use_id,
            "tool_name": "Agent",
            "tool_input": _agent_input_from_dict(entry),
        }
        if tool_resp is not None:
            item["tool_response"] = tool_resp
        if "error" in payload:
            item["error"] = payload["error"]
        out.append(item)
    return out


def translate_tool_payload(payload: dict[str, Any], root: Path) -> tuple[dict[str, Any], dict[str, Any] | None]:
    """Translate an Antigravity PreToolUse/PostToolUse payload into Claude Code's schema."""
    conv_id = str(payload.get("conversationId") or "")
    transcript = str(payload.get("transcriptPath") or "")
    cwd = _effective_cwd(payload, root)
    base: dict[str, Any] = {
        "session_id": conv_id,
        "transcript_path": transcript,
        "cwd": cwd,
    }
    tc = payload.get("toolCall")
    if not isinstance(tc, dict):
        tc = {}
    raw_name = str(tc.get("name") or "")
    raw_args = tc.get("args")
    if not isinstance(raw_args, dict):
        raw_args = {}
    tool_use_id = str(tc.get("id") or "")
    base["tool_use_id"] = tool_use_id

    skill_payload: dict[str, Any] | None = None
    if raw_name == "run_command":
        cmd_cwd = raw_args.get("Cwd")
        if isinstance(cmd_cwd, str) and cmd_cwd.strip():
            p = Path(cmd_cwd.strip())
            if not p.is_absolute():
                p = Path(cwd) / p
            base["cwd"] = str(p)
        tool_name = "Bash"
        tool_input: dict[str, Any] = {"command": str(raw_args.get("CommandLine") or "")}
    elif raw_name == "edit_file":
        tool_name = "Edit"
        tool_input = {
            "file_path": _resolve_file_path(_file_arg(raw_args), base["cwd"]),
            "old_string": str(raw_args.get("Target") or ""),
            "new_string": str(raw_args.get("Replacement") or ""),
            # Antigravity's edit_file replaces all matches without a replace_all flag;
            # setting replace_all=True lets edit_preflight catch 0-match stale edits
            # without emitting unfixable ambiguity blocks.
            "replace_all": True,
        }
    elif raw_name == "replace_file_content":
        tool_name = "Edit"
        tool_input = {
            "file_path": _resolve_file_path(_file_arg(raw_args), base["cwd"]),
            "old_string": str(raw_args.get("TargetContent") or ""),
            "new_string": str(raw_args.get("ReplacementContent") or ""),
            "replace_all": bool(raw_args.get("AllowMultiple", False)),
        }
    elif raw_name == "multi_replace_file_content":
        tool_name = "MultiEdit"
        raw_chunks = raw_args.get("ReplacementChunks")
        edits: list[dict[str, Any]] = []
        if isinstance(raw_chunks, list):
            for chunk in raw_chunks:
                if isinstance(chunk, dict):
                    edits.append({
                        "old_string": str(chunk.get("TargetContent") or ""),
                        "new_string": str(chunk.get("ReplacementContent") or ""),
                    })
        tool_input = {
            "file_path": _resolve_file_path(_file_arg(raw_args), base["cwd"]),
            "edits": edits,
        }
    elif raw_name in ("write_file", "write_to_file"):
        tool_name = "Write"
        content = raw_args.get("Content")
        if content is None:
            content = raw_args.get("CodeContent")
        tool_input = {
            "file_path": _resolve_file_path(_file_arg(raw_args), base["cwd"]),
            "content": str(content or ""),
        }
    elif raw_name in ("read_file", "view_file"):
        tool_name = "Read"
        path_val = _resolve_file_path(_file_arg(raw_args), base["cwd"])
        tool_input = {"file_path": path_val}
        start = raw_args.get("StartLine")
        end = raw_args.get("EndLine")
        if isinstance(start, int) and not isinstance(start, bool):
            tool_input["offset"] = start
        if isinstance(start, int) and isinstance(end, int) and end >= start:
            tool_input["limit"] = (end - start) + 1
        skill_payload = _detect_skill_on_read(path_val, root, base)
    elif raw_name == "ask_question":
        tool_name = "AskUserQuestion"
        tool_input = {"questions": raw_args.get("questions") or []}
    elif raw_name == "invoke_subagent":
        tool_name = "Agent"
        subs = raw_args.get("Subagents")
        if isinstance(subs, list) and subs and isinstance(subs[0], dict):
            tool_input = _agent_input_from_dict(subs[0])
        else:
            tool_input = _agent_input_from_dict(raw_args)
    elif raw_name == "grep_search":
        tool_name = "Grep"
        tool_input = {
            "pattern": str(raw_args.get("Query") or ""),
            "path": _resolve_file_path(str(raw_args.get("SearchPath") or ""), base["cwd"]),
        }
    elif raw_name == "find_by_name":
        tool_name = "Glob"
        tool_input = {
            "pattern": str(raw_args.get("Pattern") or ""),
            "path": _resolve_file_path(str(raw_args.get("SearchDirectory") or ""), base["cwd"]),
        }
    else:
        tool_name = raw_name
        tool_input = dict(raw_args)

    translated: dict[str, Any] = {**base, "tool_name": tool_name, "tool_input": tool_input}
    tool_resp = _extract_tool_response(payload)
    if tool_resp is not None:
        translated["tool_response"] = tool_resp
    if "error" in payload:
        translated["error"] = payload["error"]
    return translated, skill_payload


def _hook_file(root: Path, rel: str) -> Path | None:
    for base in (root, SCRIPT_REPO):
        candidate = base / ".claude" / "hooks" / rel
        if candidate.is_file():
            return candidate
    return None


def _group_alive(pgid: int) -> bool:
    try:
        os.killpg(pgid, 0)
    except ProcessLookupError:
        return False
    except PermissionError:
        return True                      # someone is still in it
    return True


def _stop_hook_group(proc: subprocess.Popen) -> None:
    """Stop a timed-out hook and everything it started: TERM to its process group, then KILL to the
    group if any member is still there after the grace (judged by the group, not by the leader alone,
    since a child that ignores TERM can outlive it), then reap the leader."""
    for sig in (signal.SIGTERM, signal.SIGKILL):
        with contextlib.suppress(ProcessLookupError, PermissionError):   # the group already ended
            os.killpg(proc.pid, sig)
        end = time.monotonic() + 2.0
        while time.monotonic() < end and _group_alive(proc.pid):
            with contextlib.suppress(subprocess.TimeoutExpired):
                proc.communicate(timeout=0.1)
        if not _group_alive(proc.pid):
            break
    with contextlib.suppress(subprocess.TimeoutExpired):
        proc.communicate(timeout=1.0)


def _run_hook(
    root: Path,
    hook_rel: str,
    args: list[str],
    stdin_payload: dict[str, Any],
    timeout: int = 10,
    blocking: bool = False,
    extra_env: dict[str, str] | None = None,
    report_errors: bool = False,
) -> tuple[int, str, str]:
    hook_path = _hook_file(root, hook_rel)
    if hook_path is None:
        if blocking:
            return (2, "", f"[agy-hook-bridge] BLOCK: required hook missing: {hook_rel}")
        if report_errors:
            return (1, "", f"[agy-hook-bridge] hook missing: {hook_rel}")
        return (0, "", "")
    env = dict(os.environ)
    env["CLAUDE_PROJECT_DIR"] = str(root)
    if extra_env:
        env.update(extra_env)
    proc = None
    try:
        proc = subprocess.Popen(
            [sys.executable, str(hook_path), *args],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            cwd=str(root),
            env=env,
            text=True,
            # LIFECYCLE-WAIVER: a hook in its own group so a timeout stops it and its children as one;
            # the bridge supervises and reaps it (_stop_hook_group), nothing outlives the hook call.
            start_new_session=True,
            creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0),
        )
        out, err = proc.communicate(input=json.dumps(stdin_payload), timeout=timeout)
        return (proc.returncode, out or "", err or "")
    except subprocess.TimeoutExpired:
        if proc is not None:
            _stop_hook_group(proc)
        if blocking:
            return (2, "", f"[agy-hook-bridge] BLOCK: required hook timed out: {hook_rel}")
        if report_errors:
            return (1, "", f"[agy-hook-bridge] hook timed out: {hook_rel}")
        return (0, "", "")
    except Exception as exc:
        if blocking:
            return (2, "", f"[agy-hook-bridge] BLOCK: required hook failed ({hook_rel}: {exc})")
        if report_errors:
            return (1, "", f"[agy-hook-bridge] hook failed ({hook_rel}: {exc})")
        return (0, "", "")


def _parse_json_objects(raw: str) -> list[dict[str, Any]]:
    out: list[dict[str, Any]] = []
    text = (raw or "").strip()
    if not text:
        return out
    try:
        obj = json.loads(text)
        if isinstance(obj, dict):
            return [obj]
    except ValueError:
        pass
    for line in text.splitlines():
        s = line.strip()
        if not s.startswith("{"):
            continue
        try:
            obj = json.loads(s)
            if isinstance(obj, dict):
                out.append(obj)
        except ValueError:
            continue
    return out


def _extract_messages(
    stdout: str,
    stderr: str,
    *,
    include_stderr: bool = False,
    include_plain_stdout: bool = False,
) -> list[str]:
    msgs: list[str] = []
    for obj in _parse_json_objects(stdout):
        for key in ("systemMessage", "additionalContext", "reason"):
            val = obj.get(key)
            if isinstance(val, str) and val.strip():
                msgs.append(val.strip())
        hso = obj.get("hookSpecificOutput")
        if isinstance(hso, dict):
            for key in ("additionalContext", "permissionDecisionReason"):
                val = hso.get(key)
                if isinstance(val, str) and val.strip():
                    msgs.append(val.strip())
    if include_plain_stdout and not msgs:
        plain = (stdout or "").strip()
        if plain and not plain.startswith("{"):
            msgs.append(plain)
    if include_stderr and not msgs and (stderr or "").strip():
        msgs.append(stderr.strip())
    return msgs


def _block_reason(
    rc: int,
    stdout: str,
    stderr: str,
    *,
    blocking: bool = False,
    hook_name: str = "",
) -> str | None:
    if rc == 2:
        msgs = _extract_messages(stdout, stderr, include_stderr=True)
        return "\n".join(msgs) if msgs else "blocked by repository hook"
    for obj in _parse_json_objects(stdout):
        if obj.get("decision") == "block" or obj.get("continue") is False:
            reason = obj.get("reason") or obj.get("stopReason") or stderr.strip()
            return str(reason or "blocked by repository hook")
        hso = obj.get("hookSpecificOutput")
        if isinstance(hso, dict) and hso.get("permissionDecision") == "deny":
            reason = hso.get("permissionDecisionReason") or obj.get("reason") or stderr.strip()
            return str(reason or "blocked by repository hook")
    if rc != 0 and blocking:
        msgs = _extract_messages(stdout, stderr, include_stderr=True)
        detail = "\n".join(msgs) if msgs else f"exit status {rc}"
        label = hook_name or "hook"
        return f"[agy-hook-bridge] BLOCK: required hook {label} failed ({detail})"
    return None


def _primary_repo_root(root: Path) -> Path:
    common = _git_layout(root)[1]
    if common:
        p = Path(common)
        if p.name == ".git" and p.parent.is_dir():
            return p.parent
    return root


def _spool_base_dir(root: Path) -> Path:
    sdir = str(os.environ.get("IMPOSSIBLE_OS_LANE_SESSION_DIR") or "").strip()
    if sdir:
        return Path(sdir)
    return _primary_repo_root(root) / ".claude" / "state"


def _spool_path(root: Path, conv_id: str) -> Path | None:
    safe = _safe_conv_id(conv_id)
    if not safe:
        return None
    return _spool_base_dir(root) / f"agy-pending-{safe}.jsonl"


@contextlib.contextmanager
def _spool_lock(sp: Path):
    sp.parent.mkdir(parents=True, exist_ok=True)
    lock_path = sp.with_suffix(".lock")
    fd = os.open(lock_path, os.O_CREAT | os.O_RDWR | os.O_CLOEXEC, 0o600)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX)
        yield
    finally:
        try:
            fcntl.flock(fd, fcntl.LOCK_UN)
        finally:
            os.close(fd)


# Failures of the bridge's own persistence; main() reports them and exits 1 after emitting its output.
_FAILURES: list[str] = []
# Spool acknowledgements to run only once the output carrying their messages has been written.
_AFTER_EMIT: list[Any] = []


def _append_spool(root: Path, conv_id: str, messages: list[str]) -> bool:
    if not messages:
        return True
    sp = _spool_path(root, conv_id)
    if sp is None:
        return True
    try:
        with _spool_lock(sp):
            existing: list[str] = []
            if sp.exists():
                existing = [ln for ln in sp.read_text(encoding="utf-8").splitlines() if ln.strip()]
            combined = existing + [json.dumps({"systemMessage": m}) for m in messages if m]
            # Nothing undelivered is evicted to make room: delivery takes _MAX_SPOOL at a time and
            # leaves the rest pending. Only a runaway past _SPOOL_HARD_CAP drops the oldest, and says so.
            if len(combined) > _SPOOL_HARD_CAP:
                dropped = len(combined) - (_SPOOL_HARD_CAP - 1)
                note = json.dumps({"systemMessage": f"[agy-hook-bridge] {dropped} older pending message(s) were dropped (spool over {_SPOOL_HARD_CAP})"})
                combined = [note, *combined[-(_SPOOL_HARD_CAP - 1):]]
            _atomic_write(sp, "\n".join(combined) + "\n")
    except Exception as exc:
        _FAILURES.append(f"spool write failed ({sp}): {exc}")
        return False
    return True


def _take_spool(root: Path, conv_id: str) -> list[str]:
    """Read the pending messages without removing them. They are removed by _ack_spool, which main()
    runs only after the output carrying them has been written, so a failed delivery leaves them pending."""
    sp = _spool_path(root, conv_id)
    if sp is None:
        return []
    try:
        with _spool_lock(sp):
            raw = sp.read_text(encoding="utf-8") if sp.exists() else ""
    except OSError:
        return []
    taken = [ln for ln in raw.splitlines() if ln.strip()][:_MAX_SPOOL]   # the rest wait for the next delivery
    msgs: list[str] = []
    for line in taken:
        try:
            m = json.loads(line).get("systemMessage")
        except (ValueError, AttributeError):
            continue
        if isinstance(m, str) and m.strip():
            msgs.append(m.strip())
    if taken:
        _AFTER_EMIT.append(lambda: _ack_spool(sp, taken))
    return msgs


def _ack_spool(sp: Path, taken: list[str]) -> None:
    """Remove the delivered lines, keeping anything appended since they were read."""
    try:
        with _spool_lock(sp):
            raw = sp.read_text(encoding="utf-8") if sp.exists() else ""
            left = [ln for ln in raw.splitlines() if ln.strip()]
            for line in taken:
                if line in left:
                    left.remove(line)
            if left:
                _atomic_write(sp, "\n".join(left) + "\n")
            else:
                sp.unlink(missing_ok=True)
    except Exception as exc:
        _FAILURES.append(f"spool acknowledgement failed ({sp}): {exc}")


def _atomic_write(path: Path, text: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp_name = tempfile.mkstemp(dir=str(path.parent), prefix=f".{path.name}.", suffix=".tmp")
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as fh:
            fh.write(text)
        os.replace(tmp_name, path)
    except Exception:
        try:
            os.unlink(tmp_name)
        except OSError:
            pass
        raise


def _to_inject_steps(messages: list[str]) -> dict[str, Any]:
    if not messages:
        return {}
    return {
        "injectSteps": [
            {"systemMessage": {"systemMessage": msg}}
            for msg in messages
            if msg
        ]
    }


def _dedupe(items: list[str]) -> list[str]:
    seen: set[str] = set()
    out: list[str] = []
    for item in items:
        if item and item not in seen:
            seen.add(item)
            out.append(item)
    return out


def _lane() -> str:
    """The lane this session runs as: IMPOSSIBLE_OS_LANE, which lane.sh sets in the session environment
    at launch. Unset means main. No subprocess and no git, so it costs no hook budget."""
    return os.environ.get("IMPOSSIBLE_OS_LANE", "").strip() or "main"


def _is_worker_context(_root: Path | None = None) -> bool:
    return _lane() != "main"


def _run_lane_bus_cmd(bus_script: Path, repo_root: str, *args: str, timeout: float = 2.0) -> tuple[int, str]:
    proc = None
    try:
        proc = subprocess.Popen(
            [sys.executable, str(bus_script), "--repo-root", repo_root, *args],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
            cwd=repo_root,
            text=True,
            creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0),
        )
        out, _err = proc.communicate(timeout=max(0.2, timeout))
        return proc.returncode, (out or "").strip()
    except Exception:
        if proc is not None and proc.poll() is None:
            proc.kill()
        return 1, ""


def _lane_inbox_message(
    root: Path,
    conv_id: str = "",
    *,
    initial: bool = True,
    deadline: float | None = None,
) -> str:
    """Poll direct local bus inbox for the current lane (initial summary or mid-slice delta)."""
    lane = _lane()
    bus_script = root / "scripts" / "lane_bus.py"
    if not bus_script.is_file():
        bus_script = SCRIPT_REPO / "scripts" / "lane_bus.py"
    if not bus_script.is_file():
        return ""
    if deadline is not None and (deadline - time.monotonic()) <= 0.3:
        return ""
    cmd_timeout = 2.0 if deadline is None else min(2.0, max(0.2, deadline - time.monotonic()))
    repo_root = str(os.environ.get("IMPOSSIBLE_OS_PRIMARY_ROOT") or _primary_repo_root(root))
    safe = _safe_conv_id(conv_id) or "default"
    seen_path = _spool_base_dir(root) / f"agy-seen-bus-{safe}-{lane}.json"

    if initial:
        rc_hi, hi_out = _run_lane_bus_cmd(bus_script, repo_root, "hook-inbox", lane, "--json", timeout=cmd_timeout)
        if rc_hi != 0 or not hi_out:
            return ""
        try:
            snap = json.loads(hi_out)
        except ValueError:
            return hi_out
        text = str(snap.get("text") or "").strip()
        msg_ids = [str(x) for x in snap.get("msg_ids", []) if x]
        ho_ids = [str(x) for x in snap.get("handoff_ids", []) if x]
        if text and (msg_ids or ho_ids):
            _AFTER_EMIT.append(lambda: _mark_seen(seen_path, msg_ids, ho_ids))
        return text

    rc_poll, poll_out = _run_lane_bus_cmd(bus_script, repo_root, "poll", lane, "--json")
    if rc_poll != 0 or not poll_out:
        return ""
    try:
        data = json.loads(poll_out)
    except ValueError:
        return ""

    with _spool_lock(seen_path):
        prev = {"messages": [], "handoffs": []}
        if seen_path.exists():
            raw_seen = seen_path.read_text(encoding="utf-8").strip()
            if raw_seen:
                try:
                    prev = json.loads(raw_seen)
                except ValueError:
                    prev = {"messages": [], "handoffs": []}
        seen_m_set = set(prev.get("messages", []))
        seen_h_set = set(prev.get("handoffs", []))
        new_msgs = [m for m in data.get("messages", []) if m.get("id") and m["id"] not in seen_m_set]
        new_ready = [h for h in data.get("ready_handoffs", []) if h.get("handoff_id") and h["handoff_id"] not in seen_h_set]
        rendered_ready = new_ready[:5]
        rendered_msgs = new_msgs[:5]
        if not rendered_msgs and not rendered_ready:
            return ""
        lines: list[str] = []
        for h in rendered_ready:
            lines.append(
                f"[lane-bus] NEW ready handoff {h['handoff_id']} ({h.get('lane')}: {h.get('todo_file')} \u00a7{h.get('section')})"
            )
        for m in rendered_msgs:
            payload = m.get("payload") if isinstance(m.get("payload"), dict) else {}
            detail = str(payload.get("summary") or payload.get("resolution") or payload.get("reason") or payload.get("main_sha") or "").strip()
            snippet = f": {detail[:80]}" if detail else ""
            lines.append(
                f"[lane-bus] NEW {m.get('kind')} from {m.get('from')}{snippet} (`python3 scripts/lane_bus.py poll {lane} --ack`)"
            )
        new_m = [m["id"] for m in rendered_msgs]
        new_h = [h["handoff_id"] for h in rendered_ready]
    _AFTER_EMIT.append(lambda: _mark_seen(seen_path, new_m, new_h))
    return "\n".join(lines)


def _mark_seen(seen_path: Path, msg_ids: list[str], ho_ids: list[str]) -> None:
    """Record delivered inbox IDs. Run by main() only after the output carrying them was written, so a
    failed delivery shows the same notifications again on the next invocation."""
    try:
        with _spool_lock(seen_path):
            prev: dict = {}
            if seen_path.exists():
                try:
                    prev = json.loads(seen_path.read_text(encoding="utf-8") or "{}")
                except ValueError:
                    prev = {}
            seen_m = list(dict.fromkeys([*prev.get("messages", []), *msg_ids]))[-500:]
            seen_h = list(dict.fromkeys([*prev.get("handoffs", []), *ho_ids]))[-500:]
            _atomic_write(seen_path, json.dumps({"messages": seen_m, "handoffs": seen_h}))
    except OSError as exc:
        _FAILURES.append(f"inbox seen-state write failed ({seen_path}): {exc}")


def _inbox_hooks_for_lane(root: Path | None = None) -> tuple[tuple[str, list[str]], ...]:
    """Worker lanes communicate directly on the local bus; only main reads cross-repo Heliograph."""
    if _is_worker_context(root or SCRIPT_REPO):
        return ()
    return (("heliograph_inbox.py", []),)


def handle_session_start(
    payload: dict[str, Any], root: Path, *, deadline: float | None = None,
) -> dict[str, Any]:
    conv_id = _safe_conv_id(payload.get("conversationId"))
    transcript = payload.get("transcriptPath")
    if os.environ.get("OVERNIGHT_SEQUENCER_RUN") == "1" and conv_id:
        try:
            if os.environ.get("IMPOSSIBLE_OS_LANE_SESSION") != "1":
                _atomic_write(root / ".claude" / "state" / "run-session-id", conv_id + "\n")
                if isinstance(transcript, str) and transcript.strip():
                    _atomic_write(
                        root / ".claude" / "state" / "run-transcript-path",
                        transcript.strip() + "\n",
                    )
            lane_sdir = str(os.environ.get("IMPOSSIBLE_OS_LANE_SESSION_DIR") or "").strip()
            if lane_sdir:
                sdir = Path(lane_sdir)
                _atomic_write(sdir / "session-id", conv_id + "\n")
                if isinstance(transcript, str) and transcript.strip():
                    _atomic_write(sdir / "transcript-path", transcript.strip() + "\n")
        except Exception as exc:
            _FAILURES.append(f"session state write failed: {exc}")

    claude_payload: dict[str, Any] = {
        "session_id": str(payload.get("conversationId") or ""),
        "transcript_path": str(transcript or ""),
        "cwd": _effective_cwd(payload, root),
    }
    if isinstance(payload.get("source"), str) and payload.get("source"):
        claude_payload["source"] = payload["source"]

    messages: list[str] = []
    start_deadline = deadline if deadline is not None else (
        time.monotonic() + float(os.environ.get("AGY_SESSION_START_BUDGET_SECS", "12"))
    )
    emit_reserve = 1.5
    work_deadline = start_deadline - emit_reserve
    inbox_hooks: tuple[tuple[str, list[str]], ...] = () if _is_worker_context() else (("heliograph_inbox.py", []),)
    for hook, args in (
        ("session_brief_inject.py", []),
        ("session_start.py", []),
        ("overnight_guard.py", ["session-start"]),
        *inbox_hooks,
    ):
        rem = start_deadline - time.monotonic() - emit_reserve
        if rem <= 0.5:
            break
        _rc, out, err = _run_hook(
            root, hook, args, claude_payload, timeout=max(1, int(min(5, rem))),
        )
        messages.extend(_extract_messages(
            out, err,
            include_stderr=(hook == "overnight_guard.py"),
            include_plain_stdout=(hook == "heliograph_inbox.py"),
        ))
    poll_deadline = start_deadline - emit_reserve
    if poll_deadline - time.monotonic() > 0.5:
        lane_msg = _lane_inbox_message(
            root, conv_id, initial=True, deadline=poll_deadline,
        )
        if lane_msg:
            messages.append(lane_msg)
    return _to_inject_steps(_dedupe(messages))


def _pre_tool_specs(tool_name: str, tool_input: dict[str, Any]) -> list[tuple[str, list[str], int, bool]]:
    if tool_name in ("Edit", "Write", "MultiEdit"):
        fp = str(tool_input.get("file_path") or "")
        specs: list[tuple[str, list[str], int, bool]] = []
        if any(seg in fp for seg in _DOMAIN_QUALITY_PATHS):
            specs.append(("domain_quality_router.py", [], 5, False))
        specs.extend([
            ("unicode_dash_block.py", [], 5, True),
            ("numeric_todo_shorthand.py", [], 5, True),
            ("scope_gap_marker.py", [], 5, True),
            ("test_side_effect_ban.py", [], 5, True),
            ("bare_section_refs.py", [], 5, True),
            ("citation_block.py", [], 5, True),
            ("notes_bloat_check.py", [], 5, True),
            ("todo_item_line_length.py", [], 5, True),
            ("commit_msg_backtick_block.py", [], 5, True),
            ("optout_env_prefix_block.py", [], 5, True),
            ("todo_wrap_reminder.py", [], 5, False),
            ("run_phase_guard.py", ["pretool"], 5, True),
        ])
        if tool_name == "Edit":
            specs.append(("edit_preflight.py", [], 10, True))
        return specs
    if tool_name == "Bash":
        return [
            ("artifact_pipe_guard.py", [], 5, True),
            ("runner_bash_guard.py", [], 10, True),
            ("accepted_xref_block.py", [], 10, True),
            ("codex_model_flag_block.py", [], 5, True),
            ("section_commit_gate.py", [], 10, True),
            ("cd_prefix_reminder.py", [], 5, False),
            ("codex_dispatch_bg_reminder.py", [], 5, False),
            ("attended_repair_guard.py", [], 5, True),
            ("run_phase_guard.py", ["pretool"], 5, True),
        ]
    if tool_name == "AskUserQuestion":
        return [("run_phase_guard.py", ["pretool"], 5, True)]
    if tool_name == "Agent":
        return [
            ("agent_result_cache.py", ["pre"], 30, True),
            ("inflight_race_guard.py", [], 5, True),
            ("run_phase_guard.py", ["pretool"], 5, True),
        ]
    if tool_name == "Skill":
        skill_name = str(tool_input.get("skill") or "")
        specs = []
        if skill_name in _PIPELINE_SKILLS:
            specs.append(("skill_pipeline_reminder.py", [], 5, False))
        specs.append(("overnight_plugin_skill_block.py", [], 5, True))
        specs.append(("run_phase_guard.py", ["pretool"], 5, True))
        return specs
    return []


def handle_pre_tool(payload: dict[str, Any], root: Path) -> dict[str, Any]:
    tc = payload.get("toolCall")
    if not isinstance(tc, dict) or not str(tc.get("name") or "").strip():
        return {"decision": "deny", "reason": "[agy-hook-bridge] BLOCK: missing toolCall.name in PreToolUse payload"}
    translated, skill_payload = translate_tool_payload(payload, root)
    runs: list[tuple[dict[str, Any], tuple[str, list[str], int, bool]]] = []
    for spec in _pre_tool_specs(translated["tool_name"], translated["tool_input"]):
        runs.append((translated, spec))
    for extra_agent in translate_extra_agents(payload, root):
        for spec in _pre_tool_specs("Agent", extra_agent["tool_input"]):
            runs.append((extra_agent, spec))
    if skill_payload is not None:
        for spec in _pre_tool_specs("Skill", skill_payload["tool_input"]):
            runs.append((skill_payload, spec))

    deadline = time.monotonic() + _PRE_TOOL_BUDGET_S
    conv_id = str(payload.get("conversationId") or "")
    messages: list[str] = []
    for sub_payload, (hook, args, timeout, blocking) in runs:
        remaining = deadline - time.monotonic()
        if remaining <= 0.5:
            if blocking:
                return {"decision": "deny", "reason": f"[agy-hook-bridge] BLOCK: PreToolUse budget exceeded before {hook}"}
            continue
        effective_timeout = max(1, min(timeout, int(remaining)))
        rc, out, err = _run_hook(root, hook, args, sub_payload, timeout=effective_timeout, blocking=blocking)
        blocked = _block_reason(rc, out, err, blocking=blocking, hook_name=hook)
        if blocked is not None:
            return {"decision": "deny", "reason": blocked}
        messages.extend(_extract_messages(out, err))
    _append_spool(root, conv_id, _dedupe(messages))
    return {"decision": "allow"}


def _post_tool_specs(tool_name: str, tool_input: dict[str, Any]) -> list[tuple[str, list[str], int]]:
    specs: list[tuple[str, list[str], int]] = [("tool_history_writer.py", [], 5)]
    if tool_name == "Bash":
        cmd = str(tool_input.get("command") or "")
        specs.extend([
            ("codex_review_completed.py", [], 5),
            ("skill_step_observer.py", [], 5),
            ("inline_churn_monitor.py", [], 5),
            ("verify_cadence_reminder.py", [], 5),
            ("xref_dispatch_reminder.py", [], 5),
        ])
        if "adversarial-review" in cmd:
            specs.append(("codex_review_reception_reminder.py", [], 5))
    elif tool_name in ("Edit", "Write", "MultiEdit"):
        fp = str(tool_input.get("file_path") or "")
        specs.append(("skill_step_observer.py", [], 5))
        if "todo" in fp:
            specs.append(("todo_edit_reminder.py", [], 5))
        specs.extend([
            ("todo_format_check.py", [], 5),
            ("todo_graph_auto_rewrite.py", [], 20),
            ("test_message_uniqueness.py", [], 5),
            ("test_pending_reminder.py", [], 5),
            ("scope_gap_dedup_check.py", [], 5),
            ("accepted_xref_warn.py", [], 5),
        ])
        if "src/kernel/test/" in fp:
            specs.insert(2, ("test_wiring_reminder.py", [], 5))
        if ".claude/skills/" in fp:
            specs.append(("skill_claudemd_sync_reminder.py", [], 5))
    elif tool_name == "Read":
        specs.extend([
            ("slice_read_reminder.py", [], 5),
            ("read_offload_reminder.py", [], 5),
            ("inline_churn_monitor.py", [], 5),
            ("verify_cadence_reminder.py", [], 5),
            ("inflight_race_guard.py", [], 5),
            ("xref_dispatch_reminder.py", [], 5),
        ])
    elif tool_name == "Grep":
        specs.extend([
            ("inline_churn_monitor.py", [], 5),
            ("verify_cadence_reminder.py", [], 5),
            ("inflight_race_guard.py", [], 5),
            ("xref_dispatch_reminder.py", [], 5),
        ])
    elif tool_name == "Glob":
        specs.extend([
            ("inline_churn_monitor.py", [], 5),
            ("verify_cadence_reminder.py", [], 5),
            ("xref_dispatch_reminder.py", [], 5),
        ])
    elif tool_name == "Agent":
        specs.extend([
            ("inline_churn_monitor.py", [], 5),
            ("verify_cadence_reminder.py", [], 5),
            ("agent_dispatch_recorder.py", [], 5),
            ("agent_result_cache.py", ["post"], 30),
        ])
    elif tool_name == "Skill":
        specs = [
            ("codex_review_completed.py", [], 5),
            ("skill_step_observer.py", [], 5),
        ]
    return specs


def handle_post_tool(payload: dict[str, Any], root: Path) -> dict[str, Any]:
    translated, skill_payload = translate_tool_payload(payload, root)
    messages: list[str] = []
    conv_id = str(payload.get("conversationId") or "")
    if payload.get("error"):
        _rc, out, err = _run_hook(root, "tool_history_writer.py", [], translated, timeout=5)
        messages.extend(_extract_messages(out, err))
        if translated.get("tool_name") in ("Edit", "MultiEdit"):
            failure_payload = {
                **translated,
                "hook_event_name": "PostToolUseFailure",
                "tool_error": payload["error"],
            }
            _rc, out, err = _run_hook(root, "edit_retry_reminder.py", [], failure_payload, timeout=5)
            messages.extend(_extract_messages(out, err))
        _append_spool(root, conv_id, _dedupe(messages))
        return {}
    # Bound the entire PostToolUse batch under one monotonic deadline inside the 60s outer hook timeout,
    # running all required non-cache hooks across the batch before spending remaining budget on optional cache hooks.
    batch_deadline = time.monotonic() + float(os.environ.get("AGY_POST_TOOL_BUDGET_SECS", "50"))
    flush_reserve = 3.0

    work_items: list[tuple[list[tuple[str, list[str], int]], dict[str, Any]]] = [
        (_post_tool_specs(translated["tool_name"], translated["tool_input"]), translated),
    ]
    for extra_agent in translate_extra_agents(payload, root):
        work_items.append((_post_tool_specs("Agent", extra_agent["tool_input"]), extra_agent))
    if skill_payload is not None:
        work_items.append((_post_tool_specs("Skill", skill_payload["tool_input"]), skill_payload))

    dispatch_steps: list[tuple[str, list[str], int, dict[str, Any]]] = []
    required_steps: list[tuple[str, list[str], int, dict[str, Any]]] = []
    optional_steps: list[tuple[str, list[str], int, dict[str, Any]]] = []
    for specs, hook_payload in work_items:
        for hook, args, timeout in specs:
            if hook == "agent_dispatch_recorder.py":
                dispatch_steps.append((hook, args, timeout, hook_payload))
            elif hook == "agent_result_cache.py":
                optional_steps.append((hook, args, timeout, hook_payload))
            else:
                required_steps.append((hook, args, timeout, hook_payload))

    # Required: every agent dispatch record, written first in one recorder call and never skipped for
    # budget (the recorder's own timeout bounds it). Everything after runs only in the time left.
    if dispatch_steps:
        batch_types = [
            str((hp.get("tool_input") or {}).get("subagent_type") or "").strip()
            for _h, _a, _t, hp in dispatch_steps
        ]
        batch_types = [t for t in batch_types if t]
        rec_payload = dict(dispatch_steps[0][3])
        if batch_types:
            rec_payload["subagent_types"] = batch_types
        rc, out, err = _run_hook(
            root, "agent_dispatch_recorder.py", [], rec_payload, timeout=10, report_errors=True,
        )
        messages.extend(_extract_messages(out, err, include_stderr=(rc != 0)))
        if rc != 0:
            label = ",".join(batch_types) or "agent"
            messages.append(f"[agy-hook-bridge] agent_dispatch_recorder failed for {label} (rc={rc})")
            _FAILURES.append(f"agent_dispatch_recorder failed for {label} (rc={rc})")

    for hook, args, timeout, hook_payload in required_steps + optional_steps:
        remaining = batch_deadline - time.monotonic() - flush_reserve
        if remaining <= 0.5:
            break
        if hook == "agent_result_cache.py" and remaining < 5.0:
            continue
        step_timeout = max(1, int(min(timeout, remaining)))
        _rc, out, err = _run_hook(root, hook, args, hook_payload, timeout=step_timeout)
        messages.extend(_extract_messages(out, err))
    _append_spool(root, conv_id, _dedupe(messages))
    return {}


def handle_post_tool_commit(payload: dict[str, Any], root: Path) -> dict[str, Any]:
    if payload.get("error"):
        return {}
    if _is_worker_context(root):
        return {}
    translated, _skill = translate_tool_payload(payload, root)
    if translated.get("tool_name") != "Bash":
        return {}
    messages: list[str] = []
    # Bound each multi-worktree smoke hook with an internal IMPOSSIBLE_POSTCOMMIT_DEADLINE
    # below its hard wait, and terminate cleanly first on timeout so `_postcommit_lock`
    # always reaps its child process group before releasing the flock.
    for hook, budget, hard_timeout in (
        ("post_commit_smoketest.py", 260.0, 280),
        ("post_commit_smoketest_boot.py", 260.0, 280),
    ):
        deadline_env = {"IMPOSSIBLE_POSTCOMMIT_DEADLINE": f"{time.time() + budget:.3f}"}
        _rc, out, err = _run_hook(
            root, hook, [], translated, timeout=hard_timeout, extra_env=deadline_env,
        )
        messages.extend(_extract_messages(out, err))
    conv_id = str(payload.get("conversationId") or "")
    _append_spool(root, conv_id, _dedupe(messages))
    return {}


def handle_pre_invocation(
    payload: dict[str, Any], root: Path, *, deadline: float | None = None,
) -> dict[str, Any]:
    conv_id = str(payload.get("conversationId") or "")
    pre_deadline = deadline if deadline is not None else (
        time.monotonic() + float(os.environ.get("AGY_PRE_INVOCATION_BUDGET_SECS", "12"))
    )
    emit_reserve = 1.5
    work_deadline = pre_deadline - emit_reserve
    hook_messages: list[str] = []
    last_input = payload.get("lastUserInput")
    if payload.get("invocationNum") == 0 and isinstance(last_input, str) and last_input.strip():
        prompt_payload = {
            "prompt": last_input,
            "session_id": conv_id,
            "cwd": _effective_cwd(payload, root),
        }
        inbox_hooks: tuple[tuple[str, list[str]], ...] = () if _is_worker_context() else (("heliograph_inbox.py", []),)
        for hook, args in (
            ("user_prompt_doctrine.py", []),
            ("interactive_offload_router.py", []),
            ("overnight_guard.py", ["prompt"]),
            *inbox_hooks,
        ):
            rem = work_deadline - time.monotonic()
            if rem <= 0.5:
                break
            _rc, out, err = _run_hook(root, hook, args, prompt_payload, timeout=max(1, int(min(5, rem))))
            hook_messages.extend(_extract_messages(
                out, err,
                include_stderr=(hook == "overnight_guard.py"),
                include_plain_stdout=(hook == "heliograph_inbox.py"),
            ))
        if work_deadline - time.monotonic() > 0.5:
            lane_msg = _lane_inbox_message(
                root, conv_id, initial=True, deadline=work_deadline,
            )
            if lane_msg:
                hook_messages.append(lane_msg)
    elif work_deadline - time.monotonic() > 0.5:
        delta_msg = _lane_inbox_message(
            root, conv_id, initial=False, deadline=work_deadline,
        )
        if delta_msg:
            hook_messages.append(delta_msg)
    # Drain spooled messages AFTER potentially slow hooks/polling so queued messages
    # are never lost if the harness terminates the bridge before it returns.
    messages = _take_spool(root, conv_id)
    messages.extend(hook_messages)
    return _to_inject_steps(_dedupe(messages))


def handle_post_invocation(payload: dict[str, Any], root: Path) -> dict[str, Any]:
    conv_id = str(payload.get("conversationId") or "")
    messages = _take_spool(root, conv_id)
    return _to_inject_steps(_dedupe(messages))


def _git_lines(cwd: str, *args: str, deadline: float | None = None) -> list[str] | None:
    left = 10.0 if deadline is None else min(10.0, deadline - time.monotonic())
    if left <= 0.5:
        return None                                  # no budget left: the read fails, and a failed read holds nothing
    try:
        r = subprocess.run(["git", "-C", cwd, *args], capture_output=True, text=True, timeout=left)
    except (OSError, subprocess.TimeoutExpired):
        return None
    return r.stdout.splitlines() if r.returncode == 0 else None


def _primary_lanes():
    """The lane library of the primary checkout, loaded from its own file: its LIFE_ROOT names the stop journal and
    the bus owner, so a writer in a linked worktree reads the primary repository's state, never its worktree's
    (Astra, round 2, 2026-12-13). The launcher passes IMPOSSIBLE_OS_PRIMARY_ROOT to every lane writer."""
    import importlib.util  # noqa: PLC0415
    root = Path(os.environ.get("IMPOSSIBLE_OS_PRIMARY_ROOT") or "")
    if not root.is_absolute() or not (root / "scripts" / "lanes.py").is_file():
        raise RuntimeError("IMPOSSIBLE_OS_PRIMARY_ROOT does not name the primary checkout")
    name = "impossible_os_primary_lanes"
    if name in sys.modules:
        return sys.modules[name]
    spec = importlib.util.spec_from_file_location(name, root / "scripts" / "lanes.py")
    mod = importlib.util.module_from_spec(spec)
    sys.modules[name] = mod
    spec.loader.exec_module(mod)
    return mod


def _writer_hold_reason(cwd: str, deadline: float | None = None) -> str | None:
    """Why an unattended writer may not stop yet, from the work it still holds (lanes section 47), or None.

    The run's guards hold only the session armed as the run; a worker lane and a standalone Codex writer were allowed
    to stop with work left, and only the heartbeat's idle nudge brought them back (Astra, plan pass, 2026-12-13). A
    lane writer (IMPOSSIBLE_OS_LANE, never main) is held while it holds a section it can still work on (claimed or
    assigned), never while a stop of its lane is pending or recorded. A standalone writer (IMPOSSIBLE_OS_CODEX_WRITER,
    set by its launcher) is held while its checkout has uncommitted work or commits origin lacks. An operator's
    session carries neither and is never held, and a read that fails or finds damaged state holds nothing: the guard
    must never trap a writer on a fault it cannot clear."""
    lane = os.environ.get("IMPOSSIBLE_OS_LANE", "")
    if lane and lane != "main":
        try:
            lanes = _primary_lanes()
            if lane in getattr(lanes, "MANUAL_LANE_NAMES", ()):
                return None
            if lanes.stop_pending(lane):
                return None
            held = lanes.actionable_claims(lane)
        except Exception:  # noqa: BLE001  fail-direction: an unreadable lane state holds nothing
            return None
        if held:
            return (f"[lane-stop] {lane} still holds {', '.join(held)}: finish it and hand it off, or release the "
                    "claim, before you stop. Then poll the bus and claim the next row.")
        return None
    writer = os.environ.get("IMPOSSIBLE_OS_CODEX_WRITER", "")
    if not writer:
        return None
    left = []
    dirty = _git_lines(cwd, "status", "--porcelain", deadline=deadline)
    if dirty:
        left.append(f"{len(dirty)} uncommitted change(s)")
    ahead = _git_lines(cwd, "rev-list", "--count", "HEAD", "--not", "--remotes=origin", deadline=deadline)
    if ahead and ahead[0].strip().isdigit() and int(ahead[0]) > 0:
        left.append(f"{int(ahead[0])} commit(s) not on origin")
    if left:
        return (f"[writer-stop] {writer} has work left: {', '.join(left)}. Finish and push it, then take the next "
                "row. Stop only at plan exhaustion or the halt class.")
    return None


def _stop_reason(claude_payload: dict[str, Any], root: Path, cancelled: bool, run_only: bool = False) -> str | None:
    """Why this stop is held, or None when it is allowed: the one decision every engine's Stop hook reaches.

    `stop_audit.py` records the stop first; an operator's cancel is never held; then `overnight_guard.py stop` and
    `run_phase_guard.py stop` decide, all inside one budget, exactly as Claude Code's own Stop hooks do."""
    deadline = time.monotonic() + _STOP_BUDGET_S
    audit_rem = deadline - time.monotonic()
    # stop_audit.py reads a Claude Code transcript; a Codex transcript is another format, so Codex's hook skips it
    # (Astra, performance pass, 2026-12-13: it rescanned the whole transcript at every Codex turn for nothing).
    if not run_only and audit_rem > 0.5:
        _run_hook(root, "stop_audit.py", [], claude_payload, timeout=max(1, min(10, int(audit_rem))))
    if cancelled:
        return None
    # With RUN_ONLY (Codex's hook) the run's guards judge only the unattended run's own sessions: one the run started
    # carries OVERNIGHT_SEQUENCER_RUN=1, and an operator's Codex session in the same checkout is never held by the
    # run's state (Astra, plan pass, 2026-12-13: overnight_guard reads checkout-wide state without asking whose session
    # it is). Antigravity's hook keeps its fail-closed contract unchanged.
    # A read-only Astra pass a writer started (codex-dispatch.sh marks it) is never held, by any guard: it inherits
    # the writer's run markers, and holding it would starve the writer of the verdict it waits for.
    if run_only and (os.environ.get("IMPOSSIBLE_OS_REVIEWER") == "1"
                     or os.environ.get("CODEX_REVIEWER_DISPATCH") == "1"):   # every review route exports this
        return None
    if run_only and os.environ.get("OVERNIGHT_SEQUENCER_RUN") != "1":
        return _writer_hold_reason(str(claude_payload.get("cwd") or root), deadline)
    for hook, args, timeout in (
        ("overnight_guard.py", ["stop"], 5),
        ("run_phase_guard.py", ["stop"], 10),
    ):
        remaining = deadline - time.monotonic()
        if remaining <= 0.5:
            return f"[agy-hook-bridge] BLOCK: Stop budget exceeded before {hook}"
        effective_timeout = max(1, min(timeout, int(remaining)))
        rc, out, err = _run_hook(root, hook, args, claude_payload, timeout=effective_timeout, blocking=True)
        reason = _block_reason(rc, out, err, blocking=True, hook_name=hook)
        if reason is not None:
            return reason
    return _writer_hold_reason(str(claude_payload.get("cwd") or root), deadline)


def handle_stop(payload: dict[str, Any], root: Path) -> dict[str, Any]:
    """Antigravity's Stop hook: held with `{"decision": "continue"}`."""
    claude_payload = {
        "session_id": str(payload.get("conversationId") or ""),
        "transcript_path": str(payload.get("transcriptPath") or ""),
        "cwd": _effective_cwd(payload, root),
    }
    reason = _stop_reason(claude_payload, root, payload.get("terminationReason") == "USER_CANCELED")
    return {"decision": "continue", "reason": reason} if reason is not None else {"decision": "allow"}


def handle_codex_stop(payload: dict[str, Any], root: Path) -> dict[str, Any]:
    """Codex's Stop hook (`.codex/hooks.json`): Codex sends Claude Code's payload (`session_id`, `transcript_path`,
    `cwd`) and is held with `{"decision": "block"}`; an allowed stop answers `{}`. Lanes section 47 (2026-12-13):
    a Codex session had no Stop hook, so Codex lanes stopped with work left."""
    claude_payload = {
        "session_id": str(payload.get("session_id") or ""),
        "transcript_path": str(payload.get("transcript_path") or ""),
        "cwd": _effective_cwd(payload, root),
    }
    reason = _stop_reason(claude_payload, root, cancelled=False, run_only=True)
    return {"decision": "block", "reason": reason} if reason is not None else {}

def _selftest() -> int:
    em = chr(0x2014)
    translated, skill = translate_tool_payload(
        {
            "conversationId": "0a1b2c3d-test-conv",
            "toolCall": {"id": "t1", "name": "edit_file", "args": {"Path": "a.c", "Target": "x", "Replacement": "y"}},
        },
        SCRIPT_REPO,
    )
    assert translated["tool_name"] == "Edit" and translated["tool_input"]["replace_all"] is True and skill is None
    res = handle_pre_tool(
        {
            "conversationId": "0a1b2c3d-test-conv",
            "toolCall": {
                "id": "t2",
                "name": "edit_file",
                "args": {"Path": "README.md", "Target": "old", "Replacement": f"a {em} b"},
            },
        },
        SCRIPT_REPO,
    )
    assert res["decision"] == "deny" and "U+2014" in res["reason"], res
    res_codex = handle_pre_tool(
        {
            "conversationId": "0a1b2c3d-test-conv",
            "toolCall": {"id": "t3", "name": "run_command", "args": {"CommandLine": "codex exec --model x review"}},
        },
        SCRIPT_REPO,
    )
    assert res_codex["decision"] == "deny" and "codex-flag-block" in res_codex["reason"], res_codex
    prev_lane = os.environ.get("IMPOSSIBLE_OS_LANE")
    try:
        os.environ["IMPOSSIBLE_OS_LANE"] = "lane-2"
        assert _inbox_hooks_for_lane() == ()
        os.environ.pop("IMPOSSIBLE_OS_LANE")
        assert _lane() == "main" and _inbox_hooks_for_lane() == (("heliograph_inbox.py", []),)
    finally:
        if prev_lane is None:
            os.environ.pop("IMPOSSIBLE_OS_LANE", None)
        else:
            os.environ["IMPOSSIBLE_OS_LANE"] = prev_lane
    print("agy-hook-bridge selftest OK")
    return 0


def main(argv: list[str]) -> int:
    if "--selftest" in argv:
        return _selftest()
    cmd = argv[0] if argv else ""
    handlers = {
        "session-start": handle_session_start,
        "pre-tool": handle_pre_tool,
        "post-tool": handle_post_tool,
        "post-tool-commit": handle_post_tool_commit,
        "pre-invocation": handle_pre_invocation,
        "post-invocation": handle_post_invocation,
        "stop": handle_stop,
        "codex-stop": handle_codex_stop,
    }
    budget_env = {"session-start": "AGY_SESSION_START_BUDGET_SECS", "pre-invocation": "AGY_PRE_INVOCATION_BUDGET_SECS"}
    deadline = time.monotonic() + float(os.environ.get(budget_env.get(cmd, ""), "12"))
    fn = handlers.get(cmd)
    if fn is None:
        print(f"usage: {Path(__file__).name} <{'|'.join(handlers)}|--selftest>", file=sys.stderr)
        return 2
    payload, stdin_err = _read_stdin_json()
    if stdin_err:
        if cmd == "pre-tool":
            print(json.dumps({"decision": "deny", "reason": f"[agy-hook-bridge] BLOCK: malformed hook stdin ({stdin_err})"}))
            return 0
        if cmd == "stop":
            print(json.dumps({"decision": "continue", "reason": f"[agy-hook-bridge] BLOCK: malformed hook stdin ({stdin_err})"}))
            return 0
        if cmd == "codex-stop":
            print(json.dumps({"decision": "block", "reason": f"[agy-hook-bridge] BLOCK: malformed hook stdin ({stdin_err})"}))
            return 0
    root = _resolve_root(payload)
    if cmd in ("session-start", "pre-invocation"):
        out = fn(payload, root, deadline=deadline)
    else:
        out = fn(payload, root)
    try:
        print(json.dumps(out), flush=True)
    except OSError as exc:
        print(f"[agy-hook-bridge] output not delivered, pending messages kept: {exc}", file=sys.stderr)
        return 1
    for ack in _AFTER_EMIT:
        ack()
    if _FAILURES:
        for failure in _FAILURES:
            print(f"[agy-hook-bridge] {failure}", file=sys.stderr)
        return 1
    return 0

if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
