# GEMINI.md

This file is the workspace instruction pointer for Antigravity CLI (`agy`). Claude Code (`claude`) and Antigravity CLI are interchangeable writers governed by [`CLAUDE.md`](CLAUDE.md), and on any conflict `CLAUDE.md` wins.

## Read first

1. [`CLAUDE.md`](CLAUDE.md): the single source of truth for product doctrine, safety rules, review passes, testing rules, and commit/push discipline.
2. [`CLAUDE.md` "Two engines, one gate set"](CLAUDE.md#two-engines-one-gate-set): shared writer rules, lane boundaries, and Astra review routing ([`.conclave/reviewers.toml`](.conclave/reviewers.toml)).
3. [`AGENTS.md`](AGENTS.md) and [`docs/infrastructure/ai-system.md`](docs/infrastructure/ai-system.md) for the authority summary and ownership map.

## Shared Antigravity workspace wiring

- **Skills:** `.agents/skills.json` loads `.claude/skills/` directly (zero parallel skill tree).
- **Hooks:** `.agents/hooks.json` routes `SessionStart`, `PreInvocation`, `PreToolUse`, `PostToolUse`, `PostInvocation`, and `Stop` through `scripts/agy-hook-bridge.py` to the exact same `.claude/hooks/*.py` checks and state recorders Claude Code runs.
- **MCP servers:** `.agents/plugins/impossible-os-mcp/mcp_config.json` exposes `todo-graph` and `lsp-bridge` identically to `.mcp.json`.
- **Worker lanes:** the Claude runner (`scripts/run.sh`) is the Orchestrator on `main` (TODO-08 section 79); `scripts/lane.sh` and `scripts/lane-desktop.sh` launch 3 independent agy worker lanes (`model=gemini-pro-orchestrator-neon` / `Orchestrator (Neon)` matching `~/.gemini/antigravity-cli/settings.json`) (`lane-1`, `lane-2`, `lane-3`) communicating directly via `scripts/lane_bus.py`; see [the parallel lanes guide](docs/infrastructure/parallel-lanes.md).
- **Reviews and commits:** dispatch passes through `scripts/codex-dispatch.sh` (Astra only; never pass model or effort flags), and `.githooks/` + CI run the exact same tests and commit gates for both writers.
