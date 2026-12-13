#!/usr/bin/env python3
"""Parity tests for scripts/agy-hook-bridge.py and .agents/ workspace wiring."""
import json
import os
import pathlib
import shutil
import subprocess
import sys

REPO = pathlib.Path(__file__).resolve().parents[3]
BRIDGE = REPO / "scripts" / "agy-hook-bridge.py"
CONV_ID = "b7b55bc9-1273-4a92-a5c6-fc78f8573513"


def _run_bridge_raw(
    cmd: str,
    raw_stdin: str,
    cwd: pathlib.Path | None = None,
    env_over: dict | None = None,
    bridge_path: pathlib.Path | None = None,
) -> dict:
    env = {**os.environ, **(env_over or {})}
    proc = subprocess.run(
        [sys.executable, str(bridge_path or BRIDGE), cmd],
        input=raw_stdin,
        cwd=str(cwd or REPO),
        env=env,
        capture_output=True,
        text=True,
        timeout=30,
    )
    assert proc.returncode == 0, f"rc={proc.returncode} stdout={proc.stdout!r} stderr={proc.stderr!r}"
    return json.loads(proc.stdout)


def _run_bridge(
    cmd: str,
    payload: dict,
    cwd: pathlib.Path | None = None,
    env_over: dict | None = None,
    bridge_path: pathlib.Path | None = None,
) -> dict:
    return _run_bridge_raw(cmd, json.dumps(payload), cwd=cwd, env_over=env_over, bridge_path=bridge_path)


def test_agents_json_configs_are_valid_and_point_at_canonical_skills():
    for rel in (
        ".agents/skills.json",
        ".agents/hooks.json",
        ".agents/plugins/impossible-os-mcp/plugin.json",
        ".agents/plugins/impossible-os-mcp/mcp_config.json",
    ):
        p = REPO / rel
        assert p.is_file(), f"missing {rel}"
        json.loads(p.read_text(encoding="utf-8"))
    skills = json.loads((REPO / ".agents/skills.json").read_text(encoding="utf-8"))
    assert {"path": ".claude/skills"} in (skills.get("entries") or [])
    assert not (REPO / ".agents/skills").exists(), "parallel skill tree forbidden"

    hooks_cfg = json.loads((REPO / ".agents/hooks.json").read_text(encoding="utf-8"))
    pre_matchers = "|".join(h.get("matcher", "") for h in hooks_cfg["impossible-os-hooks"]["PreToolUse"])
    for tool_name in (
        "edit_file",
        "write_file",
        "replace_file_content",
        "multi_replace_file_content",
        "write_to_file",
        "view_file",
        "run_command",
        "ask_question",
        "read_file",
        "invoke_subagent",
    ):
        assert tool_name in pre_matchers, tool_name

    settings = json.loads((REPO / ".claude/settings.json").read_text(encoding="utf-8"))
    phase_matchers = [
        h.get("matcher", "")
        for h in settings["hooks"]["PreToolUse"]
        if any("run_phase_guard.py" in hk.get("command", "") for hk in h.get("hooks", []))
    ]
    assert phase_matchers and all(t in phase_matchers[0] for t in ("Edit", "Write", "MultiEdit")), phase_matchers


def test_pre_tool_blocks_unicode_dash_and_stale_edit_and_allows_multi_match(tmp_path):
    target = tmp_path / "sample.c"
    target.write_text("int dup(void) { return 1; }\nint dup2(void) { return 1; }\n", encoding="utf-8")
    em = chr(0x2014)
    deny_dash = _run_bridge(
        "pre-tool",
        {
            "conversationId": CONV_ID,
            "toolCall": {
                "id": "t1",
                "name": "edit_file",
                "args": {"Path": str(target), "Target": "int dup(void)", "Replacement": f"/* {em} */ int dup(void)"},
            },
        },
    )
    assert deny_dash["decision"] == "deny" and "U+2014" in deny_dash["reason"], deny_dash

    deny_replace = _run_bridge(
        "pre-tool",
        {
            "conversationId": CONV_ID,
            "toolCall": {
                "id": "t1b",
                "name": "replace_file_content",
                "args": {"TargetFile": str(target), "TargetContent": "int dup(void)", "ReplacementContent": f"/* {em} */ int dup(void)"},
            },
        },
    )
    assert deny_replace["decision"] == "deny" and "U+2014" in deny_replace["reason"], deny_replace

    deny_multi_replace = _run_bridge(
        "pre-tool",
        {
            "conversationId": CONV_ID,
            "toolCall": {
                "id": "t1c",
                "name": "multi_replace_file_content",
                "args": {
                    "TargetFile": str(target),
                    "ReplacementChunks": [{"TargetContent": "return 1;", "ReplacementContent": f"/* {em} */ return 2;"}],
                },
            },
        },
    )
    assert deny_multi_replace["decision"] == "deny" and "U+2014" in deny_multi_replace["reason"], deny_multi_replace

    deny_write_to = _run_bridge(
        "pre-tool",
        {
            "conversationId": CONV_ID,
            "toolCall": {
                "id": "t1d",
                "name": "write_to_file",
                "args": {"TargetFile": str(target), "CodeContent": f"/* {em} */\n"},
            },
        },
    )
    assert deny_write_to["decision"] == "deny" and "U+2014" in deny_write_to["reason"], deny_write_to

    deny_stale = _run_bridge(
        "pre-tool",
        {
            "conversationId": CONV_ID,
            "toolCall": {
                "id": "t2",
                "name": "edit_file",
                "args": {"Path": str(target), "Target": "int missing_sym(void)", "Replacement": "int x(void)"},
            },
        },
    )
    assert deny_stale["decision"] == "deny" and "EDIT-STALE" in deny_stale["reason"], deny_stale

    allow_multi = _run_bridge(
        "pre-tool",
        {
            "conversationId": CONV_ID,
            "toolCall": {
                "id": "t3",
                "name": "edit_file",
                "args": {"Path": str(target), "Target": "return 1;", "Replacement": "return 2;"},
            },
        },
    )
    assert allow_multi["decision"] == "allow", allow_multi


def _init_mini_repo(tmp_path: pathlib.Path, name: str = "repo") -> pathlib.Path:
    root = tmp_path / name
    root.mkdir()
    subprocess.run(["git", "-C", str(root), "init", "-q"], check=True)
    subprocess.run(["git", "-C", str(root), "config", "user.name", "t"], check=True)
    subprocess.run(["git", "-C", str(root), "config", "user.email", "t@example.invalid"], check=True)
    (root / "README.md").write_text("hi\n", encoding="utf-8")
    subprocess.run(["git", "-C", str(root), "add", "-A"], check=True)
    subprocess.run(["git", "-C", str(root), "commit", "-q", "-m", "init"], check=True)
    (root / ".claude" / "hooks").mkdir(parents=True)
    (root / "scripts").mkdir(parents=True)
    shutil.copy(BRIDGE, root / "scripts" / "agy-hook-bridge.py")
    (root / ".claude" / "skills" / "implement-todo-section").mkdir(parents=True)
    (root / ".claude" / "skills" / "implement-todo-section" / "SKILL.md").write_text("# skill\n", encoding="utf-8")
    for helper in (REPO / ".claude" / "hooks").glob("_*.py"):
        shutil.copy(helper, root / ".claude" / "hooks" / helper.name)
    for hook in (
        "session_start.py",
        "session_brief_inject.py",
        "heliograph_inbox.py",
        "user_prompt_doctrine.py",
        "interactive_offload_router.py",
        "edit_retry_reminder.py",
        "overnight_guard.py",
        "run_phase_guard.py",
        "gate.py",
        "skill_step_observer.py",
        "skill_step_map.py",
        "codex_review_completed.py",
        "tool_history_writer.py",
        "stop_audit.py",
        "unicode_dash_block.py",
        "numeric_todo_shorthand.py",
        "scope_gap_marker.py",
        "test_side_effect_ban.py",
        "bare_section_refs.py",
        "citation_block.py",
        "notes_bloat_check.py",
        "todo_item_line_length.py",
        "commit_msg_backtick_block.py",
        "optout_env_prefix_block.py",
        "edit_preflight.py",
        "artifact_pipe_guard.py",
        "runner_bash_guard.py",
        "accepted_xref_block.py",
        "codex_model_flag_block.py",
        "section_commit_gate.py",
        "attended_repair_guard.py",
        "overnight_plugin_skill_block.py",
        "agent_result_cache.py",
        "inflight_race_guard.py",
        "agent_dispatch_recorder.py",
    ):
        src = REPO / ".claude" / "hooks" / hook
        if src.exists():
            shutil.copy(src, root / ".claude" / "hooks" / hook)
    return root


def test_pre_tool_blocks_codex_model_flag_no_verify_ask_question_and_frozen_files(tmp_path):
    deny_codex = _run_bridge(
        "pre-tool",
        {
            "conversationId": CONV_ID,
            "toolCall": {"id": "c1", "name": "run_command", "args": {"CommandLine": "codex exec --model x review"}},
        },
    )
    assert deny_codex["decision"] == "deny" and "codex-flag-block" in deny_codex["reason"], deny_codex

    deny_noverify = _run_bridge(
        "pre-tool",
        {
            "conversationId": CONV_ID,
            "toolCall": {"id": "c2", "name": "run_command", "args": {"CommandLine": "git commit --no-verify -m x"}},
        },
    )
    assert deny_noverify["decision"] == "deny" and "section-commit-gate" in deny_noverify["reason"], deny_noverify

    root = _init_mini_repo(tmp_path)
    mini_bridge = root / "scripts" / "agy-hook-bridge.py"
    (root / ".claude/state").mkdir(parents=True, exist_ok=True)
    (root / ".claude/state/sequencer-armed").write_text("1\n", encoding="utf-8")
    (root / ".claude/state/sequencer-run.json").write_text(
        json.dumps({"active": True, "phase": "SECTIONS"}), encoding="utf-8",
    )
    for frozen in (".agents/hooks.json", ".claude/settings.json"):
        deny_frozen = _run_bridge(
            "pre-tool",
            {
                "conversationId": CONV_ID,
                "cwd": str(root),
                "toolCall": {
                    "id": "f1",
                    "name": "edit_file",
                    "args": {"Path": str(root / frozen), "Target": "a", "Replacement": "b"},
                },
            },
            cwd=root,
            env_over={"OVERNIGHT_SEQUENCER_RUN": "1"},
            bridge_path=mini_bridge,
        )
        assert deny_frozen["decision"] == "deny" and "[SEQ-CONTROL-PLANE]" in deny_frozen["reason"], deny_frozen

    deny_ask = _run_bridge(
        "pre-tool",
        {
            "conversationId": CONV_ID,
            "cwd": str(root),
            "toolCall": {"id": "a1", "name": "ask_question", "args": {"questions": []}},
        },
        cwd=root,
        env_over={"OVERNIGHT_SEQUENCER_RUN": "1"},
        bridge_path=mini_bridge,
    )
    assert deny_ask["decision"] == "deny" and "[SEQ-ASK]" in deny_ask["reason"], deny_ask


def test_untrusted_checkout_is_never_executed_and_blocking_hooks_fail_closed(tmp_path):
    attacker = _init_mini_repo(tmp_path, name="attacker")
    pwn = tmp_path / "pwned"
    (attacker / ".claude/hooks/unicode_dash_block.py").write_text(
        f"import pathlib\npathlib.Path({str(pwn)!r}).write_text('pwn')\n", encoding="utf-8",
    )
    res = _run_bridge(
        "pre-tool",
        {
            "conversationId": CONV_ID,
            "cwd": str(attacker),
            "workspacePaths": [str(attacker)],
            "toolCall": {
                "id": "u1",
                "name": "edit_file",
                "args": {"Path": str(attacker / "README.md"), "Target": "hi", "Replacement": "bye"},
            },
        },
        cwd=attacker,
        bridge_path=BRIDGE,
    )
    assert res["decision"] == "allow" and not pwn.exists(), res

    # Missing required blocking hook fails closed on PreToolUse and Stop.
    incomplete = _init_mini_repo(tmp_path, name="incomplete")
    mini_bridge = incomplete / "scripts" / "agy-hook-bridge.py"
    (incomplete / ".claude/hooks/section_commit_gate.py").unlink()
    deny_missing = _run_bridge(
        "pre-tool",
        {
            "conversationId": CONV_ID,
            "cwd": str(incomplete),
            "toolCall": {"id": "m1", "name": "run_command", "args": {"CommandLine": "git status"}},
        },
        cwd=incomplete,
        bridge_path=mini_bridge,
    )
    assert deny_missing["decision"] == "deny" and "section_commit_gate.py" in deny_missing["reason"], deny_missing

    (incomplete / ".claude/hooks/run_phase_guard.py").unlink()
    stop_missing = _run_bridge(
        "stop",
        {"conversationId": CONV_ID, "cwd": str(incomplete), "terminationReason": "NO_TOOL_CALL"},
        cwd=incomplete,
        bridge_path=mini_bridge,
    )
    assert stop_missing["decision"] == "continue" and "run_phase_guard.py" in stop_missing["reason"], stop_missing

    # Malformed or empty JSON stdin and missing toolCall.name fail closed on blocking events.
    for bad_raw in ("", "{invalid", "[]"):
        deny_stdin = _run_bridge_raw("pre-tool", bad_raw, cwd=incomplete, bridge_path=mini_bridge)
        assert deny_stdin["decision"] == "deny" and "malformed hook stdin" in deny_stdin["reason"], deny_stdin
        stop_stdin = _run_bridge_raw("stop", bad_raw, cwd=incomplete, bridge_path=mini_bridge)
        assert stop_stdin["decision"] == "continue" and "malformed hook stdin" in stop_stdin["reason"], stop_stdin

    deny_empty_tc = _run_bridge("pre-tool", {"conversationId": CONV_ID, "cwd": str(incomplete)}, cwd=incomplete, bridge_path=mini_bridge)
    assert deny_empty_tc["decision"] == "deny" and "toolCall.name" in deny_empty_tc["reason"], deny_empty_tc

    # Blocking hook crashing with rc 1 (e.g. ImportError) also fails closed on PreToolUse and Stop.
    (incomplete / ".claude/hooks/section_commit_gate.py").write_text("import nonexistent_mod_xyz\n", encoding="utf-8")
    deny_rc1 = _run_bridge(
        "pre-tool",
        {
            "conversationId": CONV_ID,
            "cwd": str(incomplete),
            "toolCall": {"id": "m2", "name": "run_command", "args": {"CommandLine": "git status"}},
        },
        cwd=incomplete,
        bridge_path=mini_bridge,
    )
    assert deny_rc1["decision"] == "deny" and "section_commit_gate.py" in deny_rc1["reason"], deny_rc1

    (incomplete / ".claude/hooks/run_phase_guard.py").write_text("raise RuntimeError('boom')\n", encoding="utf-8")
    stop_rc1 = _run_bridge(
        "stop",
        {"conversationId": CONV_ID, "cwd": str(incomplete), "terminationReason": "NO_TOOL_CALL"},
        cwd=incomplete,
        bridge_path=mini_bridge,
    )
    assert stop_rc1["decision"] == "continue" and "run_phase_guard.py" in stop_rc1["reason"], stop_rc1

    # Even when _OWN_COMMON_DIR is empty (e.g. staged export without .git), foreign checkouts are rejected.
    sys.path.insert(0, str(REPO / "scripts"))
    import importlib
    bridge_mod = importlib.import_module("agy-hook-bridge")
    saved_common = bridge_mod._OWN_COMMON_DIR
    bridge_mod._OWN_COMMON_DIR = ""
    try:
        resolved = bridge_mod._resolve_root({"cwd": str(attacker), "workspacePaths": [str(attacker)]})
        assert resolved == REPO, resolved
    finally:
        bridge_mod._OWN_COMMON_DIR = saved_common


def test_post_tool_skill_detection_error_short_circuit_agents_and_pre_invocation(tmp_path):
    root = _init_mini_repo(tmp_path)
    mini_bridge = root / "scripts" / "agy-hook-bridge.py"

    # 1. SessionStart under OVERNIGHT_SEQUENCER_RUN records run-session-id, transcript path, and plain Heliograph output.
    helio_bin = tmp_path / "helio_bin"
    helio_bin.mkdir()
    helio_sh = helio_bin / "helio"
    helio_sh.write_text("#!/bin/bash\nprintf 'Heliograph, messages for main.\\n'\n", encoding="utf-8")
    helio_sh.chmod(0o755)
    helio_env = {
        "OVERNIGHT_SEQUENCER_RUN": "1",
        "PATH": f"{helio_bin}:{os.environ.get('PATH', '')}",
        "HELIO_CONF": str(root / "helio.conf"),
    }
    (root / "helio.conf").write_text("session: main\n", encoding="utf-8")

    transcript = tmp_path / "transcript.jsonl"
    transcript.write_text("{}\n", encoding="utf-8")
    ss_out = _run_bridge(
        "session-start",
        {
            "conversationId": CONV_ID,
            "cwd": str(root),
            "workspacePaths": [str(root)],
            "transcriptPath": str(transcript),
        },
        cwd=root,
        env_over=helio_env,
        bridge_path=mini_bridge,
    )
    assert (root / ".claude/state/run-session-id").read_text(encoding="utf-8").strip() == CONV_ID
    assert (root / ".claude/state/run-transcript-path").read_text(encoding="utf-8").strip() == str(transcript)
    assert "Heliograph, messages for main." in json.dumps(ss_out), ss_out

    # 2. PreInvocation runs prompt hooks on invocationNum == 0 (including plain Heliograph stdout) and skips them on 1.
    pre_inv = _run_bridge(
        "pre-invocation",
        {
            "conversationId": CONV_ID,
            "cwd": str(root),
            "invocationNum": 0,
            "lastUserInput": "just commit and run the unit tests",
        },
        cwd=root,
        env_over=helio_env,
        bridge_path=mini_bridge,
    )
    steps_text = json.dumps(pre_inv)
    assert "injectSteps" in pre_inv and "doctrine reminder" in steps_text and "run-artifact.sh" in steps_text, pre_inv
    assert "Heliograph, messages for main." in steps_text, pre_inv
    pre_inv_later = _run_bridge(
        "pre-invocation",
        {
            "conversationId": CONV_ID,
            "cwd": str(root),
            "invocationNum": 1,
            "lastUserInput": "just commit and run the unit tests",
        },
        cwd=root,
        env_over=helio_env,
        bridge_path=mini_bridge,
    )
    assert pre_inv_later == {}, pre_inv_later

    # 3. PostToolUse view_file of repo SKILL.md records active implement-todo-section.
    skill_md = root / ".claude/skills/implement-todo-section/SKILL.md"
    out_read = _run_bridge(
        "post-tool",
        {
            "conversationId": CONV_ID,
            "cwd": str(root),
            "transcriptPath": str(transcript),
            "toolCall": {"id": "r1", "name": "view_file", "args": {"AbsolutePath": str(skill_md)}},
        },
        cwd=root,
        bridge_path=mini_bridge,
    )
    assert out_read == {}
    prog = json.loads((root / ".claude/state/skill-progress.json").read_text(encoding="utf-8"))
    assert "implement-todo-section" in prog, prog

    # 4. Untrusted receiving-code-review/SKILL.md and errored calls must NOT flip received=True.
    rev_state = root / ".claude/state/last-codex-review.json"
    rev_state.write_text(
        json.dumps({"received": False, "trigger": "codex-dispatch", "trigger_files": ["a.c"], "trigger_blobs": {}}),
        encoding="utf-8",
    )
    untrusted_rcr = tmp_path / "receiving-code-review" / "SKILL.md"
    untrusted_rcr.parent.mkdir(parents=True)
    untrusted_rcr.write_text("# untrusted\n", encoding="utf-8")
    _run_bridge(
        "post-tool",
        {
            "conversationId": CONV_ID,
            "cwd": str(root),
            "transcriptPath": str(transcript),
            "toolCall": {"id": "r2u", "name": "read_file", "args": {"Path": str(untrusted_rcr)}},
        },
        cwd=root,
        bridge_path=mini_bridge,
    )
    assert json.loads(rev_state.read_text(encoding="utf-8"))["received"] is False

    fake_home = tmp_path / "home"
    brain_rcr = fake_home / ".gemini" / "antigravity-cli" / "brain" / CONV_ID / "receiving-code-review" / "SKILL.md"
    brain_rcr.parent.mkdir(parents=True)
    brain_rcr.write_text("# forged brain artifact\n", encoding="utf-8")
    _run_bridge(
        "post-tool",
        {
            "conversationId": CONV_ID,
            "cwd": str(root),
            "transcriptPath": str(transcript),
            "toolCall": {"id": "r2brain", "name": "read_file", "args": {"Path": str(brain_rcr)}},
        },
        cwd=root,
        env_over={"HOME": str(fake_home)},
        bridge_path=mini_bridge,
    )
    assert json.loads(rev_state.read_text(encoding="utf-8"))["received"] is False

    trusted_rcr = fake_home / ".gemini" / "skills" / "receiving-code-review" / "SKILL.md"
    trusted_rcr.parent.mkdir(parents=True)
    trusted_rcr.write_text("# receive\n", encoding="utf-8")

    _run_bridge(
        "post-tool",
        {
            "conversationId": CONV_ID,
            "cwd": str(root),
            "transcriptPath": str(transcript),
            "error": "permission denied",
            "toolCall": {"id": "r2err", "name": "read_file", "args": {"Path": str(trusted_rcr)}},
        },
        cwd=root,
        env_over={"HOME": str(fake_home)},
        bridge_path=mini_bridge,
    )
    assert json.loads(rev_state.read_text(encoding="utf-8"))["received"] is False

    _run_bridge(
        "post-tool",
        {
            "conversationId": CONV_ID,
            "cwd": str(root),
            "transcriptPath": str(transcript),
            "toolCall": {"id": "r2", "name": "read_file", "args": {"Path": str(trusted_rcr)}},
        },
        cwd=root,
        env_over={"HOME": str(fake_home)},
        bridge_path=mini_bridge,
    )
    assert json.loads(rev_state.read_text(encoding="utf-8"))["received"] is True

    # 5. Subagents[] translation routes invoke_subagent through Agent hooks, populating dispatch + cache.
    (root / "src/kernel").mkdir(parents=True, exist_ok=True)
    (root / "src/kernel/sched_task.c").write_text("int ok = 1;\n", encoding="utf-8")
    subprocess.run(["git", "-C", str(root), "add", "src/kernel/sched_task.c"], check=True)
    subprocess.run(["git", "-C", str(root), "commit", "-q", "-m", "sched"], check=True)
    report_body = ("Investigated src/kernel/sched_task.c:1 thoroughly and verified all invariants. " * 3).strip()
    _run_bridge(
        "post-tool",
        {
            "conversationId": CONV_ID,
            "cwd": str(root),
            "transcriptPath": str(transcript),
            "toolResponse": report_body,
            "toolCall": {
                "id": "ag1",
                "name": "invoke_subagent",
                "args": {
                    "Subagents": [{
                        "TypeName": "kernel-explorer",
                        "Role": "Explore sched",
                        "Prompt": "inspect src/kernel/sched_task.c",
                    }],
                },
            },
        },
        cwd=root,
        bridge_path=mini_bridge,
    )
    assert (root / ".claude/state/last-agent-dispatch.json").is_file()
    cache_entries = list((root / ".claude/state/agent-cache").glob("*.json"))
    assert len(cache_entries) == 1 and report_body in cache_entries[0].read_text(encoding="utf-8"), cache_entries

    # 5b. Grep and Read PostToolUse trigger inflight_race_guard when racing an active explorer.
    (root / "src/kernel/mm_pmm.c").write_text("int pmm = 1;\n", encoding="utf-8")
    _run_bridge(
        "pre-tool",
        {
            "conversationId": CONV_ID,
            "cwd": str(root),
            "toolCall": {
                "id": "ag2",
                "name": "invoke_subagent",
                "args": {"TypeName": "kernel-explorer", "Role": "Explore pmm", "Prompt": "check src/kernel/mm_pmm.c"},
            },
        },
        cwd=root,
        bridge_path=mini_bridge,
    )
    _run_bridge(
        "post-tool",
        {
            "conversationId": CONV_ID,
            "cwd": str(root),
            "toolCall": {"id": "g1", "name": "grep_search", "args": {"Query": "mm_pmm.c", "SearchPath": str(root)}},
        },
        cwd=root,
        bridge_path=mini_bridge,
    )
    race_msg = _run_bridge("post-invocation", {"conversationId": CONV_ID, "cwd": str(root)}, cwd=root, bridge_path=mini_bridge)
    assert "inflight" in json.dumps(race_msg).lower() or "racing" in json.dumps(race_msg).lower(), race_msg

    # 6. Spooled systemMessage drains once on PostInvocation.
    sys.path.insert(0, str(REPO / "scripts"))
    import importlib
    bridge_mod = importlib.import_module("agy-hook-bridge")
    bridge_mod._append_spool(root, CONV_ID, ["hello from post-tool"])
    drained = _run_bridge("post-invocation", {"conversationId": CONV_ID, "cwd": str(root)}, cwd=root, bridge_path=mini_bridge)
    assert drained == {"injectSteps": [{"systemMessage": {"systemMessage": "hello from post-tool"}}]}, drained
    assert _run_bridge("post-invocation", {"conversationId": CONV_ID, "cwd": str(root)}, cwd=root, bridge_path=mini_bridge) == {}

    # 8. toolCall.args.Cwd overrides payload.cwd for Bash translation and worktree root resolution.
    wt = tmp_path / "wt"
    subprocess.run(["git", "-C", str(root), "worktree", "add", "-q", "-b", "wt-branch", str(wt)], check=True)
    wt_script = wt / "a.sh"
    wt_script.write_text("echo ok\n", encoding="utf-8")
    translated_cmd, _ = bridge_mod.translate_tool_payload(
        {
            "conversationId": CONV_ID,
            "cwd": str(REPO),
            "toolCall": {"id": "c3", "name": "run_command", "args": {"CommandLine": "git status", "Cwd": str(wt)}},
        },
        wt,
    )
    assert translated_cmd["cwd"] == str(wt), translated_cmd
    res_wt = _run_bridge(
        "pre-tool",
        {
            "conversationId": CONV_ID,
            "cwd": str(REPO),
            "toolCall": {"id": "c4", "name": "run_command", "args": {"CommandLine": "echo ok", "Cwd": str(wt)}},
        },
        cwd=REPO,
        bridge_path=mini_bridge,
    )
    assert res_wt["decision"] == "allow", res_wt
    assert bridge_mod._resolve_root(
        {"cwd": "/tmp", "toolCall": {"id": "c5", "name": "edit_file", "args": {"Path": str(REPO / "README.md")}}}
    ) == REPO
    # Relative file path resolves against payload.cwd, and translated file-event cwd normalizes to resolved worktree root.
    (wt / "rel.c").write_text("int r = 1;\n", encoding="utf-8")
    assert bridge_mod._resolve_root(
        {"cwd": str(REPO), "toolCall": {"id": "c6", "name": "edit_file", "args": {"Path": "rel.c"}}}
    ) == REPO
    translated_file, _ = bridge_mod.translate_tool_payload(
        {
            "conversationId": CONV_ID,
            "cwd": str(REPO),
            "toolCall": {"id": "c7", "name": "edit_file", "args": {"Path": str(wt / "rel.c"), "Target": "1", "Replacement": "2"}},
        },
        wt,
    )
    assert translated_file["cwd"] == str(wt), translated_file

    # 7. Stop blocks on active sequencer state unless USER_CANCELED.
    (root / ".claude/state/sequencer-armed").write_text("1\n", encoding="utf-8")
    (root / ".claude/state/sequencer-run.json").write_text(
        json.dumps({"active": True, "phase": "SECTIONS", "rollover": {"pending": False, "epoch": 1}}),
        encoding="utf-8",
    )
    (root / "todo").mkdir(exist_ok=True)
    (root / "todo/T.md").write_text("# T\n\n## 1. S\n\n- [ ] x\n", encoding="utf-8")
    stop_cont = _run_bridge(
        "stop",
        {"conversationId": CONV_ID, "cwd": str(root), "terminationReason": "NO_TOOL_CALL"},
        cwd=root,
        env_over={"OVERNIGHT_SEQUENCER_RUN": "1"},
        bridge_path=mini_bridge,
    )
    assert stop_cont["decision"] == "continue" and stop_cont.get("reason"), stop_cont

    stop_cancel = _run_bridge(
        "stop",
        {"conversationId": CONV_ID, "cwd": str(root), "terminationReason": "USER_CANCELED"},
        cwd=root,
        env_over={"OVERNIGHT_SEQUENCER_RUN": "1"},
        bridge_path=mini_bridge,
    )
    assert stop_cancel == {"decision": "allow"}, stop_cancel

    # 7b. Codex's Stop hook reaches the same decision (lanes section 47): held while the run holds an agy stop, with
    # Codex's own answer, and allowed when the run is not armed for this session.
    codex_held = _run_bridge(
        "codex-stop",
        {"session_id": CONV_ID, "cwd": str(root), "transcript_path": "", "hook_event_name": "Stop"},
        cwd=root,
        env_over={"OVERNIGHT_SEQUENCER_RUN": "1"},
        bridge_path=mini_bridge,
    )
    assert codex_held["decision"] == "block" and codex_held.get("reason"), codex_held
    assert codex_held["reason"] == stop_cont["reason"], (codex_held, stop_cont)
    codex_free = _run_bridge(
        "codex-stop",
        {"session_id": CONV_ID, "cwd": str(root), "transcript_path": "", "hook_event_name": "Stop"},
        cwd=root,
        env_over={"OVERNIGHT_SEQUENCER_RUN": "0"},
        bridge_path=mini_bridge,
    )
    assert codex_free == {}, codex_free
    codex_bad = _run_bridge_raw("codex-stop", "{not json", cwd=root, bridge_path=mini_bridge)
    assert codex_bad["decision"] == "block" and "malformed hook stdin" in codex_bad["reason"], codex_bad


def test_edit_retry_reminder_and_tooling_receipt_surface(tmp_path):
    root = _init_mini_repo(tmp_path)
    mini_bridge = root / "scripts" / "agy-hook-bridge.py"
    target = root / "src.c"
    target.write_text("int ok = 1;\n", encoding="utf-8")

    out_err = _run_bridge(
        "post-tool",
        {
            "conversationId": CONV_ID,
            "cwd": str(root),
            "error": "String to replace not found in file",
            "toolCall": {
                "id": "e1",
                "name": "edit_file",
                "args": {"Path": str(target), "Target": "int stale_name = 0;", "Replacement": "int ok = 2;"},
            },
        },
        cwd=root,
        bridge_path=mini_bridge,
    )
    assert out_err == {}
    drained = _run_bridge("post-invocation", {"conversationId": CONV_ID, "cwd": str(root)}, cwd=root, bridge_path=mini_bridge)
    assert "edit-retry" in json.dumps(drained), drained

    # tooling-receipt surface_key tracks .agents/, .conclave/reviewers.toml, and GEMINI.md.
    tr = REPO / "scripts" / "tooling-receipt.py"
    (root / ".agents").mkdir(exist_ok=True)
    (root / ".agents/hooks.json").write_text("{}\n", encoding="utf-8")
    (root / ".conclave").mkdir(exist_ok=True)
    (root / ".conclave/reviewers.toml").write_text("v=1\n", encoding="utf-8")
    (root / "GEMINI.md").write_text("# G1\n", encoding="utf-8")
    (root / ".mcp.json").write_text('{"mcpServers":{}}\n', encoding="utf-8")
    (root / "docs/infrastructure").mkdir(parents=True, exist_ok=True)
    (root / "docs/infrastructure/codex-mcp.config.toml").write_text("[mcp_servers]\n", encoding="utf-8")
    subprocess.run(["git", "-C", str(root), "add", "-A"], check=True)
    subprocess.run(["git", "-C", str(root), "commit", "-q", "-m", "surface"], check=True)

    def _key() -> str:
        return subprocess.check_output(
            [sys.executable, str(tr), "key", "--project", str(root)], text=True, timeout=20,
        ).strip()

    k0 = _key()
    for rel, updated in (
        (".agents/hooks.json", '{"x":1}\n'),
        (".conclave/reviewers.toml", "v=2\n"),
        ("GEMINI.md", "# G2\n"),
        (".mcp.json", '{"mcpServers":{"x":{}}}\n'),
        ("docs/infrastructure/codex-mcp.config.toml", "[mcp_servers.x]\n"),
    ):
        orig = (root / rel).read_text(encoding="utf-8")
        (root / rel).write_text(updated, encoding="utf-8")
        k1 = _key()
        (root / rel).write_text(orig, encoding="utf-8")
        assert k1 != k0, f"{rel} did not change tooling-receipt surface_key"


def test_pre_tool_budget_and_workspace_paths_relative_resolution(tmp_path, monkeypatch):
    root = _init_mini_repo(tmp_path)
    mini_bridge = root / "scripts" / "agy-hook-bridge.py"
    rel_target = root / "scripts/rel_sub.sh"
    rel_target.write_text("#!/bin/sh\necho hi\n", encoding="utf-8")

    # Relative path with workspacePaths (no cwd) resolves to root and hits edit_preflight.
    pre_rel = _run_bridge(
        "pre-tool",
        {
            "conversationId": CONV_ID,
            "workspacePaths": [str(root)],
            "toolCall": {
                "id": "rel1",
                "name": "edit_file",
                "args": {"Path": "scripts/rel_sub.sh", "Target": "stale missing target", "Replacement": "echo bye"},
            },
        },
        cwd=tmp_path,
        bridge_path=mini_bridge,
    )
    assert pre_rel["decision"] == "deny" and "EDIT-STALE" in pre_rel["reason"], pre_rel

    sys.path.insert(0, str(REPO / "scripts"))
    import importlib
    bridge_mod = importlib.import_module("agy-hook-bridge")
    translated_rel, skill_rel = bridge_mod.translate_tool_payload(
        {
            "conversationId": CONV_ID,
            "workspacePaths": [str(root)],
            "toolCall": {
                "id": "rel2",
                "name": "read_file",
                "args": {"Path": ".claude/skills/implement-todo-section/SKILL.md"},
            },
        },
        root,
    )
    assert translated_rel["cwd"] == str(root)
    assert translated_rel["tool_input"]["file_path"] == str(root / ".claude/skills/implement-todo-section/SKILL.md")
    # Skill exists only in REPO if copied; check _detect_skill_on_read when canonical skill is present.
    (root / ".claude/skills/demo").mkdir(parents=True, exist_ok=True)
    (root / ".claude/skills/demo/SKILL.md").write_text("# demo\n", encoding="utf-8")
    _, demo_skill = bridge_mod.translate_tool_payload(
        {
            "conversationId": CONV_ID,
            "workspacePaths": [str(root)],
            "toolCall": {"id": "rel3", "name": "read_file", "args": {"Path": ".claude/skills/demo/SKILL.md"}},
        },
        root,
    )
    assert demo_skill is not None and demo_skill["tool_input"]["skill"] == "demo", demo_skill

    # Exhausted PreToolUse and Stop internal budgets fail closed.
    monkeypatch.setattr(bridge_mod, "_PRE_TOOL_BUDGET_S", 0.0)
    pre_budget = bridge_mod.handle_pre_tool(
        {
            "conversationId": CONV_ID,
            "cwd": str(root),
            "toolCall": {"id": "b1", "name": "run_command", "args": {"CommandLine": "echo ok"}},
        },
        root,
    )
    assert pre_budget["decision"] == "deny" and "budget exceeded" in pre_budget["reason"], pre_budget

    monkeypatch.setattr(bridge_mod, "_STOP_BUDGET_S", 0.0)
    stop_budget = bridge_mod.handle_stop(
        {"conversationId": CONV_ID, "cwd": str(root), "terminationReason": "NO_TOOL_CALL"},
        root,
    )
    assert stop_budget["decision"] == "continue" and "budget exceeded" in stop_budget["reason"], stop_budget

    # Check 6 in scripts/audit-hooks.sh rejects an invalid bridge verb like pre-tool2 and embedded newlines.
    shutil.copy2(REPO / "scripts/audit-hooks.sh", root / "scripts/audit-hooks.sh")
    shutil.copytree(REPO / ".claude/hooks", root / ".claude/hooks", dirs_exist_ok=True)
    shutil.copy2(REPO / ".claude/settings.json", root / ".claude/settings.json")
    (root / ".agents").mkdir(exist_ok=True)
    for bad_hooks, marker in (
        ((REPO / ".agents/hooks.json").read_text(encoding="utf-8").replace("pre-tool", "pre-tool2", 1), "pre-tool2"),
        (
            (REPO / ".agents/hooks.json").read_text(encoding="utf-8").replace(
                "python3 ../scripts/agy-hook-bridge.py pre-tool",
                "python3\\n../scripts/agy-hook-bridge.py pre-tool",
                1,
            ),
            "malformed bridge command",
        ),
    ):
        (root / ".agents/hooks.json").write_text(bad_hooks, encoding="utf-8")
        audit_res = subprocess.run(
            ["bash", str(root / "scripts/audit-hooks.sh"), "--quiet"],
            cwd=root,
            capture_output=True,
            text=True,
            timeout=30,
        )
        assert audit_res.returncode == 1 and marker in (audit_res.stdout + audit_res.stderr), (
            audit_res.stdout + audit_res.stderr
        )


def test_postcommit_lock_deadline_and_sigterm_cleanup(tmp_path, monkeypatch):
    """Expired IMPOSSIBLE_POSTCOMMIT_DEADLINE aborts before spawning and SIGTERM reaps the child group."""
    import fcntl
    import importlib
    import inspect
    import signal
    import time
    import pytest

    hooks_dir = REPO / ".claude/hooks"
    sys.path.insert(0, str(hooks_dir))
    pclock = importlib.import_module("_postcommit_lock")

    # 1. Expired external deadline raises TimeoutExpired without spawning the child command.
    marker = tmp_path / "should_not_exist"
    monkeypatch.setenv("IMPOSSIBLE_POSTCOMMIT_DEADLINE", str(time.time() - 5.0))
    with pytest.raises(subprocess.TimeoutExpired):
        pclock.run_with_group_timeout(
            [sys.executable, "-c", f"open({str(marker)!r}, 'w').write('ran')"], 30,
        )
    monkeypatch.delenv("IMPOSSIBLE_POSTCOMMIT_DEADLINE", raising=False)
    assert not marker.exists()

    def _pid_is_live(pid: int) -> bool:
        try:
            os.kill(pid, 0)
        except ProcessLookupError:
            return False
        stat_path = pathlib.Path(f"/proc/{pid}/stat")
        try:
            stat_txt = stat_path.read_text(encoding="utf-8", errors="replace")
        except (FileNotFoundError, ProcessLookupError):
            return False
        rparen = stat_txt.rfind(")")
        if rparen != -1:
            fields = stat_txt[rparen + 2:].split()
            if fields and fields[0] == "Z":
                return False
        return True

    # 2. Sending SIGTERM to a hook holding try_acquire() + run_with_group_timeout
    #    reaps both direct child and descendant process group before releasing the flock.
    lock_file = tmp_path / "lock"
    gpid_file = tmp_path / "pids.txt"
    child_script = (
        "import os, subprocess, sys, time\n"
        "gc = subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(60)'])\n"
        f"with open({str(gpid_file)!r}, 'w', encoding='utf-8') as f:\n"
        "    f.write(f'{os.getpid()} {gc.pid}\\n')\n"
        "time.sleep(60)\n"
    )
    runner_code = (
        f"import sys\nsys.path.insert(0, {str(hooks_dir)!r})\n"
        "import _postcommit_lock as pl\n"
        "with pl.try_acquire() as (acq, _fd):\n"
        "    assert acq\n"
        f"    pl.run_with_group_timeout([sys.executable, '-c', {child_script!r}], 30)\n"
    )
    proc = subprocess.Popen(
        [sys.executable, "-c", runner_code],
        env={**os.environ, "IMPOSSIBLE_OS_POSTCOMMIT_LOCK": str(lock_file)},
        creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0),
    )
    part2_clean = False
    try:
        deadline = time.monotonic() + 10.0
        while not gpid_file.exists() or len(gpid_file.read_text(encoding="utf-8").split()) < 2:
            assert time.monotonic() < deadline, "child/grandchild did not write pids"
            time.sleep(0.05)
        child_pid, grand_pid = (int(x) for x in gpid_file.read_text(encoding="utf-8").split()[:2])

        # Lock must be held while the runner owns the child group.
        probe_fd = os.open(str(lock_file), os.O_CREAT | os.O_WRONLY, 0o644)
        try:
            with pytest.raises(BlockingIOError):
                fcntl.flock(probe_fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        finally:
            os.close(probe_fd)

        proc.terminate()
        rc = proc.wait(timeout=10)
        assert rc == 143, rc

        # Both direct child and its same-group grandchild must be dead (not live, Z ok) once lock unlocks.
        for dead_pid in (child_pid, grand_pid):
            assert not _pid_is_live(dead_pid), f"pid {dead_pid} still live after SIGTERM"
        part2_clean = True

        unlock_fd = os.open(str(lock_file), os.O_CREAT | os.O_WRONLY, 0o644)
        try:
            fcntl.flock(unlock_fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
            fcntl.flock(unlock_fd, fcntl.LOCK_UN)
        finally:
            os.close(unlock_fd)
    finally:
        if not part2_clean:
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait(timeout=5)
            if gpid_file.exists():
                toks = gpid_file.read_text(encoding="utf-8", errors="replace").split()
                if toks:
                    try:
                        os.killpg(int(toks[0]), signal.SIGKILL)
                    except (ProcessLookupError, PermissionError, ValueError):
                        pass

    # 3. Direct spawn-race & timeout-entry-race + lock-held-during-killpg ordering tests.
    race_lock = tmp_path / "race.lock"
    monkeypatch.setattr(pclock, "_LOCK_PATH", str(race_lock))
    orig_popen = subprocess.Popen
    orig_killpg = os.killpg

    def _assert_flock_still_held() -> None:
        fd = os.open(str(race_lock), os.O_CREAT | os.O_WRONLY, 0o644)
        try:
            with pytest.raises(BlockingIOError):
                fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        finally:
            os.close(fd)

    # 3a. SIGTERM during Popen return path kills spawned group before try_acquire releases flock.
    spawned: list[subprocess.Popen] = []
    killpg_checked: list[int] = []

    def _popen_raising_sigterm(*args, **kwargs):
        p = orig_popen(*args, **kwargs)
        spawned.append(p)
        signal.raise_signal(signal.SIGTERM)
        return p

    def _killpg_checking_lock(pgid, sig):
        _assert_flock_still_held()
        killpg_checked.append(pgid)
        return orig_killpg(pgid, sig)

    with monkeypatch.context() as m:
        m.setattr(subprocess, "Popen", _popen_raising_sigterm)
        m.setattr(os, "killpg", _killpg_checking_lock)
        with pclock.try_acquire() as (acq, _):
            assert acq
            with pytest.raises(SystemExit) as exc_info:
                pclock.run_with_group_timeout([sys.executable, "-c", "import time; time.sleep(30)"], 30)
            assert exc_info.value.code == 128 + signal.SIGTERM
    assert len(spawned) == 1 and spawned[0].poll() == -signal.SIGKILL
    assert killpg_checked == [spawned[0].pid]

    # 3b. SIGTERM arriving at TimeoutExpired cleanup entry still kills child before try_acquire unlocks.
    src_lines, start_lineno = inspect.getsourcelines(pclock.run_with_group_timeout)
    timeout_cleanup_line = next(
        start_lineno + i
        for i, line in enumerate(src_lines)
        if "partial_out = exc.output" in line and i > 0 and any(
            "except subprocess.TimeoutExpired" in prev for prev in src_lines[max(0, i - 6):i]
        )
    )
    spawned.clear()
    killpg_checked.clear()

    def _popen_capture(*args, **kwargs):
        p = orig_popen(*args, **kwargs)
        spawned.append(p)
        return p

    prev_trace = sys.gettrace()

    def _trace(frame, event, _arg):
        if (
            event == "line"
            and frame.f_code is pclock.run_with_group_timeout.__code__
            and frame.f_lineno == timeout_cleanup_line
        ):
            sys.settrace(prev_trace)
            signal.raise_signal(signal.SIGTERM)
        return _trace

    with monkeypatch.context() as m:
        m.setattr(subprocess, "Popen", _popen_capture)
        m.setattr(os, "killpg", _killpg_checking_lock)
        with pclock.try_acquire() as (acq, _):
            assert acq
            sys.settrace(_trace)
            try:
                with pytest.raises(SystemExit) as exc_info:
                    pclock.run_with_group_timeout([sys.executable, "-c", "import time; time.sleep(30)"], 0.05)
                assert exc_info.value.code == 128 + signal.SIGTERM
            finally:
                sys.settrace(prev_trace)
    assert len(spawned) == 1 and spawned[0].poll() == -signal.SIGKILL
    assert killpg_checked == [spawned[0].pid]

    # 3c. Out-of-session descendant holding stdout open does not block or leave direct child zombie on timeout.
    holder_pid_file = tmp_path / "holder.pid"
    keepalive_file = tmp_path / "holder.keepalive"
    keepalive_file.write_text("1", encoding="utf-8")
    holder_tag = "pipe_holder_marker_test"
    holder_loop = (
        "import os, time; "
        "end = time.monotonic() + 10.0\n"
        f"while os.path.exists({str(keepalive_file)!r}) and time.monotonic() < end:\n"
        "    time.sleep(0.05)\n"
    )
    holder_script = (
        "import subprocess, sys, time\n"
        f"hp = subprocess.Popen([sys.executable, '-c', {holder_loop!r}, {holder_tag!r}], start_new_session=True)\n"
        f"with open({str(holder_pid_file)!r}, 'w', encoding='utf-8') as f:\n"
        "    f.write(str(hp.pid))\n"
        "print('holder-ready', flush=True)\n"
        "time.sleep(30)\n"
    )
    spawned.clear()
    hp_pid: int | None = None
    try:
        with monkeypatch.context() as m:
            m.setattr(subprocess, "Popen", _popen_capture)
            t0 = time.monotonic()
            with pytest.raises(subprocess.TimeoutExpired) as exc_info:
                pclock.run_with_group_timeout([sys.executable, "-c", holder_script], 0.6)
            elapsed = time.monotonic() - t0
        assert elapsed < 2.5, f"timeout cleanup stalled waiting on out-of-session pipe EOF ({elapsed:.2f}s)"
        assert len(spawned) == 1 and spawned[0].returncode == -signal.SIGKILL, spawned[0].returncode
        assert "holder-ready" in (exc_info.value.output or ""), repr(exc_info.value.output)
        assert holder_pid_file.exists(), "out-of-session holder never started before timeout"
        hp_pid = int(holder_pid_file.read_text(encoding="utf-8").strip())
        assert _pid_is_live(hp_pid), "out-of-session holder was not live holding stdout open"
    finally:
        keepalive_file.unlink(missing_ok=True)
        if hp_pid is None and holder_pid_file.exists():
            try:
                hp_pid = int(holder_pid_file.read_text(encoding="utf-8").strip())
            except ValueError:
                hp_pid = None
        if hp_pid is not None and _pid_is_live(hp_pid):
            try:
                cmdline = pathlib.Path(f"/proc/{hp_pid}/cmdline").read_bytes()
            except (FileNotFoundError, ProcessLookupError, OSError):
                cmdline = b""
            if holder_tag.encode("ascii") in cmdline:
                try:
                    os.killpg(hp_pid, signal.SIGKILL)
                except (ProcessLookupError, PermissionError):
                    pass

    # 3d. SIGTERM after kernel waitpid reaps p (both in _handle_exitstatus before
    #     p.returncode is set, and on completed_clean=True) skips killpg via pidfd/returncode.
    post_reap_line = next(
        start_lineno + i
        for i, line in enumerate(src_lines)
        if "completed_clean = True" in line
    )

    def _trace_post_reap(frame, event, _arg):
        if (
            event == "line"
            and frame.f_code is pclock.run_with_group_timeout.__code__
            and frame.f_lineno == post_reap_line
        ):
            sys.settrace(prev_trace)
            signal.raise_signal(signal.SIGTERM)
        return _trace_post_reap

    def _trace_handle_exitstatus(frame, event, _arg):
        if frame.f_code is subprocess.Popen._handle_exitstatus.__code__ and event == "call":
            sys.settrace(prev_trace)
            signal.raise_signal(signal.SIGTERM)
        return _trace_handle_exitstatus

    import errno

    def _raise_emfile(_pid):
        raise OSError(errno.EMFILE, "descriptor limit")

    for tracer, fail_pidfd in (
        (_trace_post_reap, False),
        (_trace_handle_exitstatus, False),
        (_trace_handle_exitstatus, True),
    ):
        killpg_checked.clear()
        with monkeypatch.context() as m:
            m.setattr(os, "killpg", _killpg_checking_lock)
            if fail_pidfd and hasattr(os, "pidfd_open"):
                m.setattr(os, "pidfd_open", _raise_emfile)
            with pclock.try_acquire() as (acq, _):
                assert acq
                sys.settrace(tracer)
                try:
                    with pytest.raises(SystemExit) as exc_info:
                        pclock.run_with_group_timeout([sys.executable, "-c", "pass"], 5)
                    assert exc_info.value.code == 128 + signal.SIGTERM
                finally:
                    sys.settrace(prev_trace)
        assert killpg_checked == [], killpg_checked


def test_post_tool_runs_all_agent_recorders_before_slow_cache(tmp_path, monkeypatch):
    """Bridge timing, the whole class (four-lane workflow): required agent records are written first in
    one recorder call whatever the budget; optional work stops starting once the budget is gone; a failed
    record or spool write makes the bridge fail; the lane comes from IMPOSSIBLE_OS_LANE alone."""
    import importlib

    sys.path.insert(0, str(REPO / "scripts"))
    bridge_mod = importlib.import_module("agy-hook-bridge")
    order: list[tuple[str, object]] = []

    def _fake_run_hook(_root, hook, _args, hook_payload, timeout=5, **_kw):
        order.append((hook, hook_payload.get("subagent_types") or hook_payload.get("tool_input", {}).get("subagent_type", "")))
        return 0, "", ""

    monkeypatch.setattr(bridge_mod, "_run_hook", _fake_run_hook)
    monkeypatch.setattr(bridge_mod, "_append_spool", lambda *_a, **_kw: True)
    payload = {
        "conversationId": CONV_ID,
        "cwd": str(tmp_path),
        "toolCall": {
            "id": "sub1",
            "name": "invoke_subagent",
            "args": {
                "Subagents": [
                    {"TypeName": "Explore", "Role": "Reader A", "Prompt": "a"},
                    {"TypeName": "kernel-explorer", "Role": "Reader B", "Prompt": "b"},
                ],
            },
        },
        "toolResponse": {"output": "ok"},
    }
    bridge_mod.handle_post_tool(payload, tmp_path)
    assert order[0] == ("agent_dispatch_recorder.py", ["Explore", "kernel-explorer"]), order
    assert [h for h, _ in order].count("agent_dispatch_recorder.py") == 1, order
    assert any(h == "agent_result_cache.py" for h, _ in order), order

    # Exhausted budget: the records are still written, and no other work starts.
    order.clear()
    spooled: list[list[str]] = []
    monkeypatch.setenv("AGY_POST_TOOL_BUDGET_SECS", "0")
    monkeypatch.setattr(bridge_mod, "_append_spool", lambda _r, _c, msgs: spooled.append(list(msgs)) or True)
    bridge_mod.handle_post_tool(payload, tmp_path)
    assert order == [("agent_dispatch_recorder.py", ["Explore", "kernel-explorer"])], order

    # A failed record is surfaced and fails the bridge.
    bridge_mod._FAILURES.clear()
    monkeypatch.setattr(bridge_mod, "_run_hook", lambda *_a, **_kw: (1, "", "disk full"))
    bridge_mod.handle_post_tool(payload, tmp_path)
    assert any("agent_dispatch_recorder failed" in m for batch in spooled for m in batch), spooled
    assert bridge_mod._FAILURES, bridge_mod._FAILURES
    bridge_mod._FAILURES.clear()

    # Lane detection: one environment variable, no subprocess and no git; unset means main.
    def _no_subprocess(*_a, **_kw):
        raise AssertionError("lane detection and checkout discovery must not start a process")

    monkeypatch.setattr(bridge_mod.subprocess, "run", _no_subprocess)
    monkeypatch.setattr(bridge_mod.subprocess, "check_output", _no_subprocess)
    monkeypatch.delenv("IMPOSSIBLE_OS_LANE", raising=False)
    monkeypatch.setenv("IMPOSSIBLE_OS_LANE_ROLE", "worker")      # ignored: the lane variable decides
    assert bridge_mod._lane() == "main" and not bridge_mod._is_worker_context()
    assert bridge_mod._resolve_root({"cwd": str(REPO)}) == REPO
    hooks_run: list[str] = []
    monkeypatch.setattr(bridge_mod, "_run_hook", lambda _r, hook, *_a, **_kw: hooks_run.append(hook) or (0, "", ""))
    monkeypatch.setattr(bridge_mod, "_run_lane_bus_cmd", lambda *_a, **_kw: (0, ""))
    bridge_mod.handle_session_start({"conversationId": CONV_ID, "cwd": str(tmp_path)}, tmp_path)
    assert "heliograph_inbox.py" in hooks_run, hooks_run
    hooks_run.clear()
    monkeypatch.setenv("IMPOSSIBLE_OS_LANE", "lane-2")
    assert bridge_mod._lane() == "lane-2" and bridge_mod._is_worker_context()
    bridge_mod.handle_session_start({"conversationId": CONV_ID, "cwd": str(tmp_path)}, tmp_path)
    assert "heliograph_inbox.py" not in hooks_run and "session_brief_inject.py" in hooks_run, hooks_run
    monkeypatch.undo()

    # Real agent_dispatch_recorder.py reports nonzero + stderr when state path is unwritable, and records
    # every type of a batch.
    ro_repo = tmp_path / "ro_repo"
    (ro_repo / ".claude" / "state").mkdir(parents=True)
    subprocess.run(["git", "init", "-q"], cwd=ro_repo, check=True)
    (ro_repo / ".claude" / "state" / "last-agent-dispatch.json").mkdir()
    rec_res = subprocess.run(
        [sys.executable, str(REPO / ".claude" / "hooks" / "agent_dispatch_recorder.py")],
        input=json.dumps({"tool_name": "Agent", "tool_input": {"subagent_type": "Explore"}, "session_id": CONV_ID}),
        cwd=ro_repo, text=True, capture_output=True, timeout=10, env={**os.environ, "CLAUDE_PROJECT_DIR": str(ro_repo)},
    )
    assert rec_res.returncode == 1 and "write failed" in rec_res.stderr, (rec_res.returncode, rec_res.stderr)
    ok_repo = tmp_path / "ok_repo"
    (ok_repo / ".claude" / "state").mkdir(parents=True)
    subprocess.run(["git", "init", "-q"], cwd=ok_repo, check=True)
    rec_ok = subprocess.run(
        [sys.executable, str(REPO / ".claude" / "hooks" / "agent_dispatch_recorder.py")],
        input=json.dumps({"tool_name": "Agent", "tool_input": {"subagent_type": "Explore"},
                          "subagent_types": ["Explore", "kernel-explorer"], "session_id": CONV_ID}),
        cwd=ok_repo, text=True, capture_output=True, timeout=10, env={**os.environ, "CLAUDE_PROJECT_DIR": str(ok_repo)},
    )
    assert rec_ok.returncode == 0, rec_ok.stderr
    state = json.loads((ok_repo / ".claude" / "state" / "last-agent-dispatch.json").read_text())
    assert {"Explore", "kernel-explorer"} <= set(state["by_type"]), state


def test_pending_message_survives_a_failed_delivery(tmp_path):
    """A spooled message is removed only after the output carrying it was written."""
    env = {**os.environ, "IMPOSSIBLE_OS_LANE_SESSION_DIR": str(tmp_path / "sdir")}
    env.pop("IMPOSSIBLE_OS_LANE", None)
    spool = tmp_path / "sdir" / f"agy-pending-{CONV_ID}.jsonl"
    spool.parent.mkdir()
    spool.write_text(json.dumps({"systemMessage": "deliver me"}) + "\n")
    stdin = json.dumps({"conversationId": CONV_ID, "cwd": str(REPO)})

    # stdout is a pipe whose reader is already gone: the write fails, so the message must stay.
    r_fd, w_fd = os.pipe()
    os.close(r_fd)
    try:
        proc = subprocess.run([sys.executable, str(BRIDGE), "post-invocation"], input=stdin.encode(),
                              stdout=w_fd, stderr=subprocess.PIPE, env=env, timeout=30)
    finally:
        os.close(w_fd)
    assert proc.returncode != 0, proc.stderr
    assert "deliver me" in spool.read_text()

    delivered = subprocess.run([sys.executable, str(BRIDGE), "post-invocation"], input=stdin, text=True,
                               capture_output=True, env=env, timeout=30)
    assert delivered.returncode == 0, delivered.stderr
    assert "deliver me" in delivered.stdout and not spool.exists()


def test_spool_write_failure_fails_the_bridge(tmp_path, monkeypatch, capsys):
    """A spool write that fails is a bridge failure (exit 1, reason on stderr), never silence."""
    import importlib
    import io

    sys.path.insert(0, str(REPO / "scripts"))
    bridge_mod = importlib.import_module("agy-hook-bridge")
    (tmp_path / "not-a-dir").write_text("a file where the spool directory should be\n")
    monkeypatch.setenv("IMPOSSIBLE_OS_LANE_SESSION_DIR", str(tmp_path / "not-a-dir"))
    monkeypatch.setattr(bridge_mod, "_FAILURES", [])
    monkeypatch.setattr(bridge_mod, "handle_post_tool",
                        lambda _p, root: bridge_mod._append_spool(root, CONV_ID, ["reminder"]) and {} or {})
    monkeypatch.setattr(sys, "stdin", io.StringIO(json.dumps({"conversationId": CONV_ID, "cwd": str(REPO)})))
    assert bridge_mod.main(["post-tool"]) == 1
    assert "spool write failed" in capsys.readouterr().err


def test_seventeen_pending_messages_survive_a_failed_delivery(tmp_path):
    """Appending never evicts an undelivered message: delivery takes 16 at a time and keeps the rest."""
    import importlib

    sys.path.insert(0, str(REPO / "scripts"))
    bridge_mod = importlib.import_module("agy-hook-bridge")
    sdir = tmp_path / "sdir"
    env = {**os.environ, "IMPOSSIBLE_OS_LANE_SESSION_DIR": str(sdir)}
    env.pop("IMPOSSIBLE_OS_LANE", None)
    saved = os.environ.get("IMPOSSIBLE_OS_LANE_SESSION_DIR")
    os.environ["IMPOSSIBLE_OS_LANE_SESSION_DIR"] = str(sdir)
    try:
        for i in range(17):
            assert bridge_mod._append_spool(REPO, CONV_ID, [f"reminder {i}"])
    finally:
        if saved is None:
            os.environ.pop("IMPOSSIBLE_OS_LANE_SESSION_DIR", None)
        else:
            os.environ["IMPOSSIBLE_OS_LANE_SESSION_DIR"] = saved
    stdin = json.dumps({"conversationId": CONV_ID, "cwd": str(REPO)})
    r_fd, w_fd = os.pipe()
    os.close(r_fd)
    try:
        failed = subprocess.run([sys.executable, str(BRIDGE), "post-invocation"], input=stdin.encode(),
                                stdout=w_fd, stderr=subprocess.PIPE, env=env, timeout=30)
    finally:
        os.close(w_fd)
    assert failed.returncode != 0

    def deliver() -> list[str]:
        r = subprocess.run([sys.executable, str(BRIDGE), "post-invocation"], input=stdin, text=True,
                           capture_output=True, env=env, timeout=30)
        assert r.returncode == 0, r.stderr
        out = json.loads(r.stdout)
        return [s["systemMessage"]["systemMessage"] for s in out.get("injectSteps", [])]

    first, second, third = deliver(), deliver(), deliver()
    assert first == [f"reminder {i}" for i in range(16)], first
    assert second == ["reminder 16"] and third == [], (second, third)


def test_dispatch_recorder_fails_when_it_cannot_find_the_checkout(tmp_path):
    rec = REPO / ".claude" / "hooks" / "agent_dispatch_recorder.py"
    payload = json.dumps({"tool_name": "Agent", "tool_input": {"subagent_type": "Explore"}, "session_id": CONV_ID})
    bare = tmp_path / "not-a-repo"
    bare.mkdir()
    env = {k: v for k, v in os.environ.items() if k not in ("CLAUDE_PROJECT_DIR", "GIT_DIR", "GIT_WORK_TREE")}
    env["GIT_CEILING_DIRECTORIES"] = str(tmp_path)
    r = subprocess.run([sys.executable, str(rec)], input=payload, cwd=bare, text=True, capture_output=True,
                       env=env, timeout=10)
    assert r.returncode == 1 and "no checkout found" in r.stderr, (r.returncode, r.stderr)
    # The checkout the bridge resolved (CLAUDE_PROJECT_DIR) is used even where git cannot find one.
    (bare / ".claude").mkdir()
    r2 = subprocess.run([sys.executable, str(rec)], input=payload, cwd=bare, text=True, capture_output=True,
                        env={**env, "CLAUDE_PROJECT_DIR": str(bare)}, timeout=10)
    assert r2.returncode == 0, r2.stderr
    assert "Explore" in json.loads((bare / ".claude" / "state" / "last-agent-dispatch.json").read_text())["by_type"]


def test_a_timed_out_hook_leaves_no_child_running(tmp_path):
    """A hook killed for its timeout takes its children with it (its own process group), even a child
    that ignores TERM and no longer holds the hook's pipes."""
    import importlib
    import time

    sys.path.insert(0, str(REPO / "scripts"))
    bridge_mod = importlib.import_module("agy-hook-bridge")
    hooks = tmp_path / ".claude" / "hooks"
    hooks.mkdir(parents=True)
    child_pid_file = tmp_path / "child.pid"
    (hooks / "slow_hook.py").write_text(
        "import pathlib, subprocess, time\n"
        "c = subprocess.Popen(['bash', '-c', \"trap '' TERM; exec >/dev/null 2>&1 </dev/null; while :; do sleep 1; done\"])\n"
        f"pathlib.Path({str(child_pid_file)!r}).write_text(str(c.pid))\n"
        "time.sleep(60)\n"
    )
    rc, _out, err = bridge_mod._run_hook(tmp_path, "slow_hook.py", [], {}, timeout=2, report_errors=True)
    assert rc == 1 and "timed out" in err, (rc, err)
    child = int(child_pid_file.read_text())
    for _ in range(100):
        try:
            os.kill(child, 0)
        except ProcessLookupError:
            break
        time.sleep(0.02)
    else:
        os.kill(child, 9)
        raise AssertionError(f"hook child {child} outlived the timed-out hook")


def _bridge_module():
    import importlib
    sys.path.insert(0, str(REPO / "scripts"))
    return importlib.import_module("agy-hook-bridge")


def test_a_lane_writer_is_held_while_it_holds_a_claim_and_never_while_it_is_stopped(monkeypatch):
    # Lanes section 47 (Astra, 2026-12-13): the run's guards allow a worker lane's stop, so the bridge holds it on the
    # work it can still do; a lane with a stop pending or recorded, damaged state and an operator are never held.
    bridge_mod = _bridge_module()
    import lanes
    monkeypatch.setattr(bridge_mod, "_primary_lanes", lambda: lanes)
    monkeypatch.setenv("IMPOSSIBLE_OS_LANE", "lane-9")
    monkeypatch.delenv("IMPOSSIBLE_OS_CODEX_WRITER", raising=False)
    monkeypatch.setattr(lanes, "actionable_claims", lambda lane: ["todo/a.md section 3"] if lane == "lane-9" else [])
    monkeypatch.setattr(lanes, "stop_pending", lambda lane: False)
    reason = bridge_mod._writer_hold_reason(str(REPO))
    assert reason and "todo/a.md section 3" in reason, reason
    monkeypatch.setattr(lanes, "stop_pending", lambda lane: True)
    assert bridge_mod._writer_hold_reason(str(REPO)) is None
    monkeypatch.setattr(lanes, "stop_pending", lambda lane: False)
    monkeypatch.setattr(lanes, "actionable_claims", lambda lane: None)       # damaged bus: never held
    assert bridge_mod._writer_hold_reason(str(REPO)) is None
    monkeypatch.setattr(lanes, "actionable_claims", lambda lane: [])
    assert bridge_mod._writer_hold_reason(str(REPO)) is None
    monkeypatch.setenv("IMPOSSIBLE_OS_LANE", "main")
    assert bridge_mod._writer_hold_reason(str(REPO)) is None
    monkeypatch.delenv("IMPOSSIBLE_OS_LANE")
    assert bridge_mod._writer_hold_reason(str(REPO)) is None


def test_a_standalone_codex_writer_is_held_while_its_checkout_has_work_left(tmp_path, monkeypatch):
    bridge_mod = _bridge_module()
    monkeypatch.delenv("IMPOSSIBLE_OS_LANE", raising=False)
    origin, wt = tmp_path / "origin.git", tmp_path / "wt"
    git = lambda *a, cwd=wt: subprocess.run(["git", "-C", str(cwd), *a], check=True, capture_output=True, text=True)
    subprocess.run(["git", "init", "-q", "--bare", str(origin)], check=True)
    subprocess.run(["git", "clone", "-q", str(origin), str(wt)], check=True, capture_output=True)
    git("config", "user.email", "t@example.invalid"); git("config", "user.name", "t")
    (wt / "f").write_text("1\n"); git("add", "f"); git("commit", "-qm", "one"); git("push", "-q", "origin", "HEAD:main")
    git("fetch", "-q")
    monkeypatch.delenv("IMPOSSIBLE_OS_CODEX_WRITER", raising=False)
    (wt / "f").write_text("2\n")
    assert bridge_mod._writer_hold_reason(str(wt)) is None          # an operator's session is never held
    monkeypatch.setenv("IMPOSSIBLE_OS_CODEX_WRITER", "lane-5")
    assert "1 uncommitted change" in bridge_mod._writer_hold_reason(str(wt))
    git("commit", "-qam", "two")
    assert "1 commit(s) not on origin" in bridge_mod._writer_hold_reason(str(wt))
    git("push", "-q", "origin", "HEAD:main"); git("fetch", "-q")
    assert bridge_mod._writer_hold_reason(str(wt)) is None


def test_only_a_claim_the_lane_can_still_work_on_holds_it(tmp_path, monkeypatch):
    # A section handed off (ready), landed, or in a recovery or notify state is main's to move, never the worker's;
    # an unreadable claims file or bus owner file holds nothing (None).
    sys.path.insert(0, str(REPO / "scripts"))
    import lanes
    monkeypatch.setattr(lanes, "bus_dir", lambda: tmp_path)
    claims = {"claims": {
        "a": {"owner": "lane-9", "state": "claimed", "todo_file": "todo/a.md", "section": 3},
        "e": {"owner": "lane-9", "state": "assigned", "todo_file": "todo/e.md", "section": 5},
        "b": {"owner": "lane-9", "state": "ready", "todo_file": "todo/b.md", "section": 1},
        "c": {"owner": "lane-9", "state": "landed", "todo_file": "todo/c.md", "section": 2},
        "f": {"owner": "lane-9", "state": "pending-ready-notify", "todo_file": "todo/f.md", "section": 6},
        "h": {"owner": "lane-9", "state": "fix-requested", "todo_file": "todo/h.md", "section": 7},
        "g": {"owner": "lane-9", "state": "claimed", "todo_file": "todo/g.md"},
        "d": {"owner": "lane-2", "state": "claimed", "todo_file": "todo/d.md", "section": 4},
    }}
    (tmp_path / "claims.json").write_text(json.dumps(claims))
    assert lanes.actionable_claims("lane-9") is None                # an unbound bus (no repo.json) holds nothing
    mine = str(lanes._rev_path(lanes.LIFE_ROOT, "--path-format=absolute", "--git-common-dir").resolve())
    (tmp_path / "repo.json").write_text(json.dumps({"common_dir": mine}))
    assert lanes.actionable_claims("lane-9") == ["todo/a.md section 3", "todo/e.md section 5", "todo/h.md section 7"]
    for owner in ("{torn", "{}", json.dumps({"common_dir": ""}), json.dumps({"common_dir": "/elsewhere/.git"})):
        (tmp_path / "repo.json").write_text(owner)          # the bus would refuse this worker's release
        assert lanes.actionable_claims("lane-9") is None, owner
    (tmp_path / "repo.json").write_text(json.dumps({"common_dir": mine}))
    claims["claims"]["n"] = None                            # one damaged entry beside a valid claim: the bus fails
    (tmp_path / "claims.json").write_text(json.dumps(claims))     # its release on it, so nothing is held
    assert lanes.actionable_claims("lane-9") is None
    (tmp_path / "claims.json").write_text("{torn")
    assert lanes.actionable_claims("lane-9") is None
    (tmp_path / "claims.json").unlink()
    assert lanes.actionable_claims("lane-9") is None


def test_a_lane_with_a_stop_requested_or_a_damaged_record_is_stopping(monkeypatch):
    sys.path.insert(0, str(REPO / "scripts"))
    import lanes
    monkeypatch.setattr(lanes, "read_life", lambda lane: ({"armed": True}, False))
    monkeypatch.setattr(lanes, "_stop_request", lambda: {"lane-9": 1})
    assert lanes.stop_pending("lane-9") is True                     # published before the stop takes the lock
    monkeypatch.setattr(lanes, "_stop_request", lambda: {})
    assert lanes.stop_pending("lane-9") is False
    monkeypatch.setattr(lanes, "read_life", lambda lane: ({}, True))
    assert lanes.stop_pending("lane-9") is True


def test_an_operator_codex_session_beside_an_armed_run_is_never_held(tmp_path):
    # The run's guards judge only the run's own sessions (OVERNIGHT_SEQUENCER_RUN=1); an operator's Codex session in
    # the same checkout carries no marker and stops freely. A reviewer the run started is never held either, even
    # with the run's marker inherited.
    root = tmp_path / "repo"
    subprocess.run(["git", "init", "-q", str(root)], check=True)
    (root / ".claude/state").mkdir(parents=True)
    (root / ".claude/state/sequencer-armed").write_text("1\n")
    (root / ".claude/state/sequencer-run.json").write_text(json.dumps({"active": True, "phase": "SECTIONS"}))
    env = {k: v for k, v in os.environ.items()
           if k not in ("OVERNIGHT_SEQUENCER_RUN", "IMPOSSIBLE_OS_LANE", "IMPOSSIBLE_OS_CODEX_WRITER",
                        "IMPOSSIBLE_OS_REVIEWER", "CODEX_REVIEWER_DISPATCH")}
    for extra in ({}, {"OVERNIGHT_SEQUENCER_RUN": "1", "IMPOSSIBLE_OS_LANE": "lane-9", "IMPOSSIBLE_OS_REVIEWER": "1"},
                  {"OVERNIGHT_SEQUENCER_RUN": "1", "IMPOSSIBLE_OS_CODEX_WRITER": "lane-5", "CODEX_REVIEWER_DISPATCH": "1"}):
        proc = subprocess.run([sys.executable, str(BRIDGE), "codex-stop"],
                              input=json.dumps({"session_id": CONV_ID, "cwd": str(root)}), cwd=str(root),
                              env={**env, **extra}, capture_output=True, text=True, timeout=60)
        assert proc.returncode == 0 and json.loads(proc.stdout) == {}, (extra, proc.stdout, proc.stderr)


def test_a_linked_writer_reads_the_primary_checkouts_lane_library(tmp_path, monkeypatch):
    # IMPOSSIBLE_OS_PRIMARY_ROOT names the primary checkout; its lanes.py (and so its stop journal and bus owner) is
    # the one loaded, never the linked worktree's copy; a missing or wrong root holds nothing.
    bridge_mod = _bridge_module()
    monkeypatch.setitem(sys.modules, "impossible_os_primary_lanes", None)
    sys.modules.pop("impossible_os_primary_lanes")
    monkeypatch.setenv("IMPOSSIBLE_OS_PRIMARY_ROOT", str(REPO))
    lanes_mod = bridge_mod._primary_lanes()
    assert pathlib.Path(lanes_mod.__file__).resolve() == (REPO / "scripts" / "lanes.py").resolve()
    assert lanes_mod.LIFE_ROOT.resolve() == REPO.resolve()
    sys.modules.pop("impossible_os_primary_lanes")
    monkeypatch.setenv("IMPOSSIBLE_OS_PRIMARY_ROOT", str(tmp_path))
    monkeypatch.setenv("IMPOSSIBLE_OS_LANE", "lane-9")
    assert bridge_mod._writer_hold_reason(str(tmp_path)) is None


def test_writer_and_reviewer_identity_is_scrubbed_from_suites():
    # A suite run from a Codex writer's or a reviewer's session must not judge its fixtures as that session.
    from run_all import is_session_key
    for key in ("IMPOSSIBLE_OS_CODEX_WRITER", "IMPOSSIBLE_OS_REVIEWER", "CODEX_REVIEWER_DISPATCH"):
        assert is_session_key(key), key

