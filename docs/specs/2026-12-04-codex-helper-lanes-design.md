# Codex Astra writes on helper lanes 4, 5 and 6, Gemini reviews them

> Operator, 2026-12-04. Status: design, built under [Codex Astra writes on helper lanes 4, 5 and 6](../../todo/00-infrastructure/TODO-08-automation-hardening.md#97-codex-astra-writes-on-helper-lanes-4-5-and-6-gemini-reviews-them).

## What changes

Two of the optional helper lanes change writer:

| Lane | Pile | Writer | Reviewer |
|---|---|---|---|
| lane-4 | kernel, boot and memory upkeep (`spawned-by:` 01, 02, 03) | Codex, GPT-6.2 Astra, medium | Gemini 4 Neon |
| lane-5 | review debt (every `spawned-by:` follow-up) | Codex, GPT-6.2 Astra, medium | Gemini 4 Neon |
| lane-6 | drivers and storage upkeep (`spawned-by:` 04, 05) | Codex, GPT-6.2 Astra, medium | Gemini 4 Neon |
| lane-7, 8 | docs and site, parity inventory | Gemini 4 Neon (`agy`), unchanged | Astra, unchanged |

Lanes 1 to 3 and main are unchanged. Lane-5 joins Astra too (operator, 2026-12-04): Astra understands the intent of the findings it wrote, and its fixes are reviewed by Gemini, so writer and reviewer still differ. The risk that it patches each finding the way it was phrased is the fix-the-fix spiral the spiral detector and the watcher watch for.

## Why

Astra has been the strongest model on this codebase's correctness-critical code: it found the defects behind every kernel and boot review chain. Upkeep of kernel, boot, memory, driver and storage follow-ups is that kind of work. A writer never reviews its own work, so a section Astra writes is reviewed by Gemini 4 Neon, the model the other lanes already run.

## The rule: the reviewer follows the writer

A section's reviewer is chosen by the engine of the lane that owns its claim on the lane bus: `codex` lanes get Gemini, every other lane (and main's own sections) gets Astra. The same rule holds when main integrates a lane-4, lane-5 or lane-6 handoff, so Astra never reviews code Astra wrote, on any pass.

Gemini's effort (operator, 2026-12-04): `medium` for round and completion passes, `low` for plan and performance passes, and `medium` for every pass on a kernel or boot section (the same deep-path set `.conclave/reviewers.toml` uses for Astra).

## Parts

1. **Lane map.** `.conclave/lanes.toml`: lane-4, lane-5 and lane-6 take `engine = "codex"`, `model = "gpt-6.2-astra"`, `effort = "medium"`.
2. **Codex writer engine.** `scripts/lanes.py` launches a `codex` lane as an interactive Codex session in the lane's pane: `codex -m <model> -c model_reasoning_effort=<effort> -s danger-full-access -a never -C <worktree> <prompt>`, the trust an `agy` lane runs with (`workspace-write` would refuse the linked worktree's commits into the primary `.git` and the review passes' network). Codex reads `AGENTS.md`, which points it at `CLAUDE.md`. Codex has no harness-hook bridge, so the lane prompt has it poll the lane bus itself; the git hooks, the lane check and every `.githooks/` gate apply as for any writer.
3. **Gemini reviewer route.** `scripts/codex-dispatch.sh` asks the bus for the section's claim owner; when its engine is `codex` it runs the pass through `agy --print` on Gemini 4 Neon at the effort above, writes the same receipt shape with `reviewer = "gemini-4-neon"`, and the stamp gate accepts a pass from the reviewer the rule names.
4. **Policy.** `CLAUDE.md` and the AI-system doc say Codex writes on lanes 4, 5 and 6 as an operator-started writer, like `agy`; `[SEQ-CODEX-WRITE]` still blocks a Claude session from dispatching a Codex write.
5. **Shortcuts.** A lane's bottom-right badge is drawn in its engine's colour: OpenAI green (`#10A37F`) for a Codex lane, Gemini blue for an `agy` lane, so lanes 4, 5 and 6 show at a glance that Astra writes them.

## Limits

A Codex lane starts fresh after a crash (no `codex resume` of a lane session yet). The Gemini reviewer was removed on 2026-11-15 because a pass took about 14 minutes; its passes here are limited to lanes 4, 5 and 6, and their time is recorded on each receipt.
