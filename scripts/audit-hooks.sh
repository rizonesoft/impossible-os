#!/usr/bin/env bash
# ============================================================================
# audit-hooks.sh -- cross-check hook system for drift.
#
# Compares five sources of truth:
#   1. Files on disk under .claude/hooks/
#   2. Rows in .claude/hooks/MANIFEST.md
#   3. Hook command paths in .claude/settings.json
#   4. Plugin-side hooks under ~/.claude/plugins/cache/*/hooks/hooks.json
#      (cross-checked against the per-plugin `### <name>@<marketplace>`
#      subsections of MANIFEST.md)
#   5. Antigravity hook wiring in .agents/hooks.json and
#      scripts/agy-hook-bridge.py (cross-checked against shared events in
#      .claude/settings.json)
#
# Reports:
#   - Hook file present in dir but not in MANIFEST.md
#   - MANIFEST.md row pointing at a missing file
#   - settings.json command referencing a non-existent hook
#   - settings.json command referencing a hook absent from MANIFEST.md
#   - BLOCK hook whose file lacks a sys.exit(2) / return 2 path despite
#     containing stderr.write (allowlist: top-of-file `# block-via:
#     permissionDecision` comment)
#   - Installed plugin lacking a matching MANIFEST subsection heading
#   - Plugin event not enumerated in its MANIFEST subsection
#
# Usage:
#   bash scripts/audit-hooks.sh             Full audit, human-readable output
#   bash scripts/audit-hooks.sh --quiet     Only summary line + non-zero on drift
#
# Exit codes:
#   0 = no drift
#   1 = drift detected
# ============================================================================

set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
export REPO_ROOT

QUIET=0
case "${1:-}" in
    -h|--help)
        sed -n '2,32p' "$0"
        exit 0
        ;;
    -q|--quiet)
        QUIET=1
        ;;
esac

HOOKS_DIR="$REPO_ROOT/.claude/hooks"
MANIFEST="$HOOKS_DIR/MANIFEST.md"
SETTINGS="$REPO_ROOT/.claude/settings.json"

DRIFT=0
DRIFT_LINES=()

log() {
    [ "$QUIET" = "0" ] && echo "$@"
}

drift() {
    DRIFT=$((DRIFT + 1))
    DRIFT_LINES+=("$1")
    [ "$QUIET" = "0" ] && echo "  DRIFT  $1"
}

if [ ! -f "$MANIFEST" ]; then
    echo "FATAL: MANIFEST.md missing at $MANIFEST" >&2
    exit 1
fi
if [ ! -f "$SETTINGS" ]; then
    echo "FATAL: settings.json missing at $SETTINGS" >&2
    exit 1
fi

log "=== audit-hooks.sh ==="
log "  hooks dir: $HOOKS_DIR"
log "  manifest:  $MANIFEST"
log "  settings:  $SETTINGS"
log ""

# ----------------------------------------------------------------------------
# Check 1: every file in .claude/hooks/ has a manifest row.
# ----------------------------------------------------------------------------
log "--- check 1: files-in-dir vs manifest ---"
while IFS= read -r f; do
    base="$(basename "$f")"
    case "$base" in
        __pycache__|README*|MANIFEST.md) continue ;;
        # Underscore-prefixed files are shared helper modules
        # (Python private-module convention), not standalone hooks.
        # Examples: _review_kind.py -- shared classifier consumed by
        # skill_step_map and skill_step_observer. Skip; manifest rows
        # describe hook-as-hook.
        _*) continue ;;
    esac
    if ! grep -qF "\`.claude/hooks/$base\`" "$MANIFEST"; then
        drift "hook file present but not in MANIFEST.md: $base"
    fi
done < <(find "$HOOKS_DIR" -maxdepth 1 -type f \( -name "*.py" -o -name "*.sh" \) | sort)

# ----------------------------------------------------------------------------
# Check 2: every manifest row points at an existing file.
# ----------------------------------------------------------------------------
log "--- check 2: manifest rows vs files-in-dir ---"
while IFS= read -r ref; do
    rel="${ref//\`/}"
    if [ ! -f "$REPO_ROOT/$rel" ]; then
        drift "MANIFEST.md row references missing file: $rel"
    fi
done < <(grep -oE '`\.claude/hooks/[A-Za-z0-9_./-]+`' "$MANIFEST" | sort -u)

# ----------------------------------------------------------------------------
# Check 3: every settings.json hook command references an existing hook,
# and that hook is enumerated in MANIFEST.md.
# ----------------------------------------------------------------------------
log "--- check 3: settings.json commands vs manifest ---"
PY_OUT="$(python3 - <<'PY' 2>&1
import json, os, re
root = os.environ.get("REPO_ROOT", ".")
try:
    with open(os.path.join(root, ".claude/settings.json")) as f:
        cfg = json.load(f)
except Exception as e:
    print(f"DRIFT::settings.json parse error: {e}")
    raise SystemExit(0)
with open(os.path.join(root, ".claude/hooks/MANIFEST.md")) as f:
    manifest_text = f.read()

def walk(node):
    if isinstance(node, dict):
        if "command" in node and isinstance(node["command"], str):
            yield node["command"]
        for v in node.values():
            yield from walk(v)
    elif isinstance(node, list):
        for v in node:
            yield from walk(v)

hook_re = re.compile(r"\.claude/hooks/([A-Za-z0-9_.-]+\.(?:py|sh))")
seen = set()
for cmd in walk(cfg):
    for hit in hook_re.findall(cmd):
        rel = f".claude/hooks/{hit}"
        if rel in seen:
            continue
        seen.add(rel)
        if not os.path.exists(os.path.join(root, rel)):
            print(f"DRIFT::settings.json references missing hook file: {rel}")
            continue
        if f"`{rel}`" not in manifest_text:
            print(f"DRIFT::settings.json references hook not in MANIFEST.md: {rel}")
PY
)"
while IFS= read -r line; do
    case "$line" in
        DRIFT::*) drift "${line#DRIFT::}" ;;
    esac
done <<<"$PY_OUT"

# ----------------------------------------------------------------------------
# Check 4: every BLOCK hook's file uses sys.exit(2) / return 2 somewhere.
# Allowlist: hooks declaring `# block-via: permissionDecision` in top 5 lines.
# ----------------------------------------------------------------------------
log "--- check 4: BLOCK hook exit codes ---"
for f in "$HOOKS_DIR"/*.py; do
    [ -f "$f" ] || continue
    base="$(basename "$f")"
    if ! grep -q "stderr\.write" "$f"; then
        continue
    fi
    if head -5 "$f" | grep -qE "block-via: (permissionDecision|warning-only)"; then
        continue
    fi
    if ! grep -qE "(sys\.exit\(2\)|return 2)" "$f"; then
        drift "BLOCK hook missing sys.exit(2) / return 2: $base"
    fi
done

# ----------------------------------------------------------------------------
# Check 5: plugin-side hooks enumerated in MANIFEST.md.
# Strict mode: each installed plugin must have a `### <name>@<mkt>`
# subsection heading. If the plugin ships hooks.json, every event name
# in that file must appear in the subsection block.
# ----------------------------------------------------------------------------
log "--- check 5: plugin-side hooks ---"
PLUGINS_INDEX="$HOME/.claude/plugins/installed_plugins.json"
if [ -f "$PLUGINS_INDEX" ]; then
    PLUGIN_OUT="$(python3 - <<'PY' 2>&1
import json, os, re
home = os.path.expanduser("~/.claude/plugins")
index = os.path.join(home, "installed_plugins.json")
manifest = os.path.join(os.environ.get("REPO_ROOT", "."), ".claude/hooks/MANIFEST.md")
with open(manifest) as f:
    mtext = f.read()
try:
    with open(index) as f:
        data = json.load(f)
except Exception:
    raise SystemExit(0)

plugins = data.get("plugins", {}) if isinstance(data, dict) else {}

# Manifest convention: each installed plugin gets a subsection heading
# `### <name>@<marketplace>` (optionally backticked, optionally followed
# by version text). The @-form is unique by definition; substring on the
# bare plugin name can false-pass when one plugin's name is a substring
# of another.
heading_re = re.compile(r'^###\s+`?([A-Za-z0-9_.-]+@[A-Za-z0-9_.-]+)`?', re.MULTILINE)
manifest_headings = set(heading_re.findall(mtext))

for full_id, instances in plugins.items():
    if not isinstance(instances, list) or not instances:
        continue
    inst = instances[0]
    install_path = inst.get("installPath", "") if isinstance(inst, dict) else ""
    hooks_json = os.path.join(install_path, "hooks", "hooks.json") if install_path else ""
    has_hooks = bool(hooks_json) and os.path.exists(hooks_json)

    if full_id not in manifest_headings:
        if has_hooks:
            print(f"DRIFT::plugin {full_id} ships hooks/hooks.json but no '### {full_id}' heading in MANIFEST.md")
        else:
            print(f"DRIFT::installed plugin {full_id} has no '### {full_id}' heading in MANIFEST.md (add a 'no hooks shipped' subsection)")
        continue

    if not has_hooks:
        continue

    try:
        with open(hooks_json) as f:
            hooks_cfg = json.load(f)
    except Exception:
        print(f"DRIFT::plugin {full_id} hooks.json failed to parse: {hooks_json}")
        continue
    events = list((hooks_cfg.get("hooks", {}) or {}).keys())

    # Extract the subsection block: from this heading to next ### or end.
    pattern = r'^###\s+`?' + re.escape(full_id) + r'`?[^\n]*\n(.*?)(?=^###\s|\Z)'
    m = re.search(pattern, mtext, re.MULTILINE | re.DOTALL)
    block = m.group(1) if m else ""
    for ev in events:
        if ev not in block:
            print(f"DRIFT::plugin {full_id} event {ev} not enumerated in its MANIFEST.md subsection")
PY
)"
    while IFS= read -r line; do
        case "$line" in
            DRIFT::*) drift "${line#DRIFT::}" ;;
        esac
    done <<<"$PLUGIN_OUT"
else
    log "  (no plugin index at $PLUGINS_INDEX -- skipping)"
fi

# ----------------------------------------------------------------------------
# Check 6: Antigravity hook-bridge parity (.agents/hooks.json + bridge vs
# .claude/settings.json shared events).
# ----------------------------------------------------------------------------
log "--- check 6: Antigravity hook-bridge parity ---"
AGY_HOOKS="$REPO_ROOT/.agents/hooks.json"
AGY_BRIDGE="$REPO_ROOT/scripts/agy-hook-bridge.py"
if [ ! -f "$AGY_HOOKS" ]; then
    drift "Antigravity hooks file missing: .agents/hooks.json"
elif [ ! -f "$AGY_BRIDGE" ]; then
    drift "Antigravity hook bridge missing: scripts/agy-hook-bridge.py"
else
    AGY_RC=0
    AGY_OUT="$(python3 - <<'PY' 2>&1
import ast, json, os, re

root = os.environ.get("REPO_ROOT", ".")
with open(os.path.join(root, ".claude/settings.json"), encoding="utf-8") as f:
    settings = json.load(f)
with open(os.path.join(root, ".claude/hooks/MANIFEST.md"), encoding="utf-8") as f:
    manifest_text = f.read()
try:
    with open(os.path.join(root, ".agents/hooks.json"), encoding="utf-8") as f:
        agy_cfg = json.load(f)
except Exception as exc:
    print(f"DRIFT::.agents/hooks.json parse error: {exc}")
    raise SystemExit(0)
with open(os.path.join(root, "scripts/agy-hook-bridge.py"), encoding="utf-8") as f:
    bridge_text = f.read()

def walk_cmds(node):
    if isinstance(node, dict):
        if isinstance(node.get("command"), str):
            yield node["command"]
        for v in node.values():
            yield from walk_cmds(v)
    elif isinstance(node, list):
        for v in node:
            yield from walk_cmds(v)

cmds = list(walk_cmds(agy_cfg))
if not cmds:
    print("DRIFT::.agents/hooks.json defines no hook commands")
for cmd in cmds:
    if "scripts/agy-hook-bridge.py" not in cmd:
        print(f"DRIFT::.agents/hooks.json command does not invoke scripts/agy-hook-bridge.py: {cmd}")

expected_events = {
    "SessionStart": {"scripts/agy-hook-bridge.py session-start"},
    "PreInvocation": {"scripts/agy-hook-bridge.py pre-invocation"},
    "PreToolUse": {"scripts/agy-hook-bridge.py pre-tool"},
    "PostToolUse": {"scripts/agy-hook-bridge.py post-tool", "scripts/agy-hook-bridge.py post-tool-commit"},
    "PostInvocation": {"scripts/agy-hook-bridge.py post-invocation"},
    "Stop": {"scripts/agy-hook-bridge.py stop"},
}
agy_hooks_map = agy_cfg.get("impossible-os-hooks")
if not isinstance(agy_hooks_map, dict):
    print("DRIFT::.agents/hooks.json missing 'impossible-os-hooks' object")
else:
    missing_evs = sorted(set(expected_events) - set(agy_hooks_map))
    extra_evs = sorted(set(agy_hooks_map) - set(expected_events))
    for ev in missing_evs:
        print(f"DRIFT::.agents/hooks.json missing required event key: {ev}")
    for ev in extra_evs:
        print(f"DRIFT::.agents/hooks.json unexpected event key: {ev}")
    cmd_re = re.compile(r"python3[ \t]+(?:\.\./)?scripts/agy-hook-bridge\.py[ \t]+([a-z-]+)")
    for ev, req_cmds in expected_events.items():
        if ev not in agy_hooks_map:
            continue
        found_cmds = set()
        for cmd in walk_cmds(agy_hooks_map[ev]):
            m = cmd_re.fullmatch(cmd.strip(" \t"))
            if m:
                found_cmds.add(f"scripts/agy-hook-bridge.py {m.group(1)}")
            else:
                print(f"DRIFT::.agents/hooks.json {ev} malformed bridge command: {cmd!r}")
        for miss in sorted(req_cmds - found_cmds):
            print(f"DRIFT::.agents/hooks.json {ev} missing bridge invocation: {miss}")
        for extra in sorted(found_cmds - req_cmds):
            print(f"DRIFT::.agents/hooks.json {ev} unexpected bridge invocation: {extra}")

hook_re = re.compile(r"\.claude/hooks/([A-Za-z0-9_.-]+\.(?:py|sh))")
settings_by_event = {}
settings_all = set()
for ev, blocks in (settings.get("hooks") or {}).items():
    ev_hooks = set()
    for cmd in walk_cmds(blocks):
        for hit in hook_re.findall(cmd):
            if hit == "wrap.sh":
                continue
            settings_all.add(hit)
            ev_hooks.add(hit)
    settings_by_event[ev] = ev_hooks

tree = ast.parse(bridge_text, filename="scripts/agy-hook-bridge.py")
func_hooks = {}
hook_str_re = re.compile(r"^[A-Za-z0-9_.-]+\.(?:py|sh)$")
func_calls = {}
for node in ast.walk(tree):
    if isinstance(node, ast.FunctionDef):
        found = set()
        for sub in ast.walk(node):
            if isinstance(sub, ast.Constant) and isinstance(sub.value, str) and hook_str_re.match(sub.value):
                if sub.value != "agy-hook-bridge.py":
                    found.add(sub.value)
        func_hooks[node.name] = found
        func_calls[node.name] = {sub.func.id for sub in ast.walk(node)
                                 if isinstance(sub, ast.Call) and isinstance(sub.func, ast.Name)}

event_func_map = {
    "SessionStart": ("handle_session_start",),
    "UserPromptSubmit": ("handle_pre_invocation",),
    "PreToolUse": ("_pre_tool_specs",),
    "PostToolUse": ("_post_tool_specs", "handle_post_tool", "handle_post_tool_commit"),
    "PostToolUseFailure": ("handle_post_tool",),
    "Stop": ("handle_stop",),
}

# A Claude hook whose job the bridge does natively, named with the bridge function that does it. It counts
# for an event only when that event's own handler calls the function, so removing the call from one handler
# brings that event's drift back.
bridge_native = {
    "lane_bus_inbox.py": "_lane_inbox_message",   # the bus inbox for every lane, main included
}

bridge_hooks = set()
for ev, fn_names in event_func_map.items():
    ev_bridge = set()
    for fn in fn_names:
        ev_bridge.update(func_hooks.get(fn, set()))
        # A hook run by a helper the handler calls is reached by that handler (lanes section 47: the Stop hooks
        # moved into _stop_reason, which the agy and the Codex Stop handlers both call). One level only, so a
        # helper the handler no longer calls brings the drift back.
        for callee in func_calls.get(fn, set()):
            if callee.startswith("_"):
                ev_bridge.update(func_hooks.get(callee, set()) & settings_by_event.get(ev, set()))
    ev_bridge.update(h for h, native in bridge_native.items()
                     if any(native in func_calls.get(fn, set()) for fn in fn_names))
    bridge_hooks.update(ev_bridge)
    for h in sorted(settings_by_event.get(ev, set()) - ev_bridge):
        print(f"DRIFT::{ev} hook in .claude/settings.json missing from bridge ({', '.join(fn_names)}): {h}")

# Verify Read/Grep/Glob PostToolUse coverage (including inflight_race_guard on Read and Grep).
post_specs = func_hooks.get("_post_tool_specs", set())
for required in ("inflight_race_guard.py", "inline_churn_monitor.py", "verify_cadence_reminder.py", "xref_dispatch_reminder.py"):
    if required not in post_specs:
        print(f"DRIFT::_post_tool_specs missing required PostToolUse hook: {required}")
for required_tool in ('tool_name == "Grep"', 'tool_name == "Glob"', 'tool_name == "Read"'):
    if required_tool not in bridge_text:
        print(f"DRIFT::_post_tool_specs missing PostToolUse route for {required_tool}")

for h in sorted(bridge_hooks):
    if not os.path.isfile(os.path.join(root, ".claude/hooks", h)):
        print(f"DRIFT::scripts/agy-hook-bridge.py references missing hook file: .claude/hooks/{h}")
    elif f"`.claude/hooks/{h}`" not in manifest_text:
        print(f"DRIFT::scripts/agy-hook-bridge.py hook missing from MANIFEST.md: .claude/hooks/{h}")
    elif h not in settings_all:
        print(f"DRIFT::scripts/agy-hook-bridge.py hook not wired in .claude/settings.json: {h}")
PY
)" || AGY_RC=$?
    if [ "$AGY_RC" -ne 0 ]; then
        drift "Antigravity hook-bridge audit python check exited non-zero ($AGY_RC): $AGY_OUT"
    fi
    while IFS= read -r line; do
        case "$line" in
            DRIFT::*) drift "${line#DRIFT::}" ;;
        esac
    done <<<"$AGY_OUT"
fi

# ----------------------------------------------------------------------------
# Summary
# ----------------------------------------------------------------------------
log ""
if [ "$DRIFT" = "0" ]; then
    echo "audit-hooks.sh: PASS (no drift)"
    exit 0
else
    echo "audit-hooks.sh: FAIL ($DRIFT drift item(s))"
    if [ "$QUIET" = "1" ]; then
        for d in "${DRIFT_LINES[@]}"; do
            echo "  - $d"
        done
    fi
    exit 1
fi
